/* Anland output backend for Lws.
 *
 * Lws keeps its CPU canvas (RGBA, 0xAABBGGRR in memory order).  This backend
 * connects to the Anland display daemon as a producer, imports the Android
 * consumer's dmabuf set, copies each rendered canvas frame into the selected
 * consumer buffer and signals the consumer on the dedicated fence channel.
 *
 * The Anland protocol is implemented by the canonical libdisplay_producer
 * sources copied next to this file (display_producer.c, socket_utils.c).
 * Input and clipboard events are translated into the normal Lws seat/data
 * device APIs, so clients cannot tell whether they run on DRM, nested Wayland
 * or Anland.
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "lws.h"

#include "backend.h"
#include "display_producer.h"

#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/* Android bionic headers do not always ship <linux/dma-buf.h>; use the
 * kernel UAPI definitions when available and a minimal local fallback
 * otherwise so the same backend builds on Debian and Termux. */
#if defined(__has_include)
#if __has_include(<linux/dma-buf.h>)
#include <linux/dma-buf.h>
#define ANLAND_HAVE_DMA_BUF_H 1
#endif
#endif
#ifndef ANLAND_HAVE_DMA_BUF_H
#include <sys/ioctl.h>
struct dma_buf_sync {
  uint64_t flags;
};
#define DMA_BUF_SYNC_READ (1ULL << 0)
#define DMA_BUF_SYNC_WRITE (2ULL << 0)
#define DMA_BUF_SYNC_START (0ULL << 2)
#define DMA_BUF_SYNC_END (1ULL << 2)
#define DMA_BUF_IOCTL_SYNC _IOW('b', 0, struct dma_buf_sync)
#endif

#define ANLAND_RECONNECT_MS 200
#define ANLAND_RETRY_POLL_MS 20
#define ANLAND_FLUSH_MS 10
#define ANLAND_DEFAULT_WAIT_MS 15000
#define ANLAND_MAX_BUFS 8

struct anland_buffer {
  int fd;
  struct buf_info info;
  void *map;
  size_t map_size;
};

struct anland_pending_payload {
  bool active;
  uint32_t type;
  size_t size;
  char *data;
};

struct lws_anland_state {
  struct lws_backend *backend;
  struct lws *lws;
  char *socket_path;
  display_ctx *ctx;

  int width;
  int height;
  uint32_t screen_format;
  uint32_t refresh_mhz;

  struct anland_buffer buffers[ANLAND_MAX_BUFS];
  int buffer_count;
  int target_idx;
  bool target_pending;

  bool session_lost;
  bool quitting;
  bool attached;

  struct wl_event_source *data_source;
  struct wl_event_source *ready_source;
  struct wl_event_source *retry_timer;
  struct wl_event_source *flush_timer;

  struct anland_pending_payload pending_payload;
  bool pending_resource_fds;

  bool geometry_change;
};

static int64_t anland_now_ms(void) { return lws_now_ms(); }

/* Anland's screen_info.format and buf_info.format use Android HAL pixel
 * format values, not DRM fourccs (see libdisplay_producer/anland_device.c):
 *   1 = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM (RGBA_8888)
 *   2 = AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM (RGBX_8888)
 *   5 = AHARDWAREBUFFER_FORMAT_B8G8R8A8_UNORM (BGRA_8888)
 *   7 = AHARDWAREBUFFER_FORMAT_B8G8R8X8_UNORM (BGRX_8888)
 *  43 = AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM (HDR, rejected: Lws's canvas
 *       is 8-bit RGBA and cannot represent a 10-bit consumer surface).
 */
#define ANLAND_HAL_RGBA8888 1u
#define ANLAND_HAL_RGBX8888 2u
#define ANLAND_HAL_BGRA8888 5u
#define ANLAND_HAL_BGRX8888 7u

static bool anland_format_supported(uint32_t format) {
  switch (format) {
  case ANLAND_HAL_RGBA8888:
  case ANLAND_HAL_RGBX8888:
  case ANLAND_HAL_BGRA8888:
  case ANLAND_HAL_BGRX8888:
    return true;
  default:
    return false;
  }
}

static bool anland_format_opaque(uint32_t format) {
  return format == ANLAND_HAL_RGBX8888 || format == ANLAND_HAL_BGRX8888;
}

static bool anland_format_swap(uint32_t format) {
  /* Lws canvas bytes are R,G,B,A.  BGRA_8888/BGRX_8888 store B,G,R,(X) in
   * memory, so red and blue have to be exchanged. */
  return format == ANLAND_HAL_BGRA8888 || format == ANLAND_HAL_BGRX8888;
}

static void anland_dma_sync(int fd, uint32_t flags) {
  struct dma_buf_sync sync;
  memset(&sync, 0, sizeof(sync));
  sync.flags = flags;
  if (ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) < 0) {
    /* Old/limited drivers may not implement explicit sync; the mmap data is
     * still coherent enough for the CPU copy path. */
  }
}

static int anland_export_fence(int fd) {
#if defined(ANLAND_HAVE_DMA_BUF_H) && defined(DMA_BUF_IOCTL_EXPORT_SYNC_FILE) && \
    defined(DMA_BUF_SYNC_WRITE)
  struct dma_buf_export_sync_file sync;
  memset(&sync, 0, sizeof(sync));
  sync.flags = DMA_BUF_SYNC_WRITE;
  sync.fd = -1;
  if (ioctl(fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &sync) == 0 && sync.fd >= 0)
    return sync.fd;
#else
  (void)fd;
#endif
  return -1;
}

static void anland_drop_buffers(struct lws_anland_state *state) {
  for (int i = 0; i < ANLAND_MAX_BUFS; i++) {
    struct anland_buffer *b = &state->buffers[i];
    if (b->map && b->map != MAP_FAILED)
      munmap(b->map, b->map_size);
    if (b->fd >= 0)
      close(b->fd);
    memset(b, 0, sizeof(*b));
    b->fd = -1;
  }
  state->buffer_count = 0;
  state->target_idx = -1;
  state->target_pending = false;
}

static void anland_free_pending_input(struct lws_anland_state *state) {
  free(state->pending_payload.data);
  memset(&state->pending_payload, 0, sizeof(state->pending_payload));
  state->pending_resource_fds = false;
}

static void anland_detach_sources(struct lws_anland_state *state) {
  if (state->data_source) {
    wl_event_source_remove(state->data_source);
    state->data_source = NULL;
  }
  if (state->ready_source) {
    wl_event_source_remove(state->ready_source);
    state->ready_source = NULL;
  }
}

static void anland_session_pre_release(void *data) {
  struct lws_anland_state *state = data;
  if (!state)
    return;
  /* The producer is about to close the consumer-owned fds.  Detach our event
   * sources first and drop the mappings/duplicates we made for this session. */
  state->session_lost = true;
  anland_detach_sources(state);
  anland_drop_buffers(state);
  anland_free_pending_input(state);
}

static void anland_session_fallback(void *data) {
  struct lws_anland_state *state = data;
  if (!state)
    return;
  state->session_lost = true;
  if (state->retry_timer && !state->quitting)
    wl_event_source_timer_update(state->retry_timer, 1);
}

static void anland_handle_loss(struct lws_anland_state *state) {
  if (!state || state->quitting)
    return;
  if (!state->session_lost) {
    state->session_lost = true;
    anland_detach_sources(state);
    anland_drop_buffers(state);
    anland_free_pending_input(state);
  }
  if (state->ctx && !is_fallback(state->ctx))
    force_fallback(state->ctx);
  if (state->retry_timer)
    wl_event_source_timer_update(state->retry_timer, 1);
}

static bool anland_import_session(struct lws_anland_state *state) {
  if (!state || !state->ctx)
    return false;
  uint32_t width = 0, height = 0, format = 0, refresh = 0;
  if (get_screen_info(state->ctx, &width, &height, &format, &refresh) < 0 ||
      !width || !height || width > 16384 || height > 16384) {
    fprintf(stderr, "lws: anland: invalid screen geometry %ux%u\n", width,
            height);
    return false;
  }
  if (state->width && state->height &&
      ((int)width != state->width || (int)height != state->height)) {
    fprintf(stderr,
            "lws: anland: consumer geometry changed from %dx%d to %ux%u; "
            "restart Lws to use the new mode\n",
            state->width, state->height, width, height);
    state->geometry_change = true;
    if (state->lws)
      lws_request_exit(state->lws, 1);
    return false;
  }

  int count = get_buf_count(state->ctx);
  if (count <= 0 || count > ANLAND_MAX_BUFS) {
    fprintf(stderr, "lws: anland: consumer offered %d buffers\n", count);
    return false;
  }
  anland_drop_buffers(state);
  for (int i = 0; i < count; i++) {
    struct buf_info info;
    memset(&info, 0, sizeof(info));
    if (get_dmabuf_info_at(state->ctx, i, &info) < 0 ||
        info.width != width || info.height != height || !info.stride ||
        !anland_format_supported(info.format) ||
        (info.modifier != (uint64_t)DRM_FORMAT_MOD_LINEAR &&
         info.modifier != (uint64_t)DRM_FORMAT_MOD_INVALID)) {
      fprintf(stderr,
              "lws: anland: unsupported consumer buffer %d (%ux%u HAL "
              "format=%u mod=0x%llx stride=%u); supported: RGBA_8888(1), "
              "RGBX_8888(2), BGRA_8888(5), BGRX_8888(7); for format 43 "
              "(R10G10B10A2/HDR) disable HDR in the Anland app\n",
              i, info.width, info.height, info.format,
              (unsigned long long)info.modifier, info.stride);
      goto fail;
    }
    if (info.stride < (uint64_t)width * 4u ||
        info.offset % 4u != 0 || info.stride % 4u != 0) {
      fprintf(stderr, "lws: anland: buffer %d has invalid stride/offset\n", i);
      goto fail;
    }
    int fd = get_dmabuf_fd_at(state->ctx, i);
    if (fd < 0) {
      fprintf(stderr, "lws: anland: buffer %d has no dmabuf fd\n", i);
      goto fail;
    }
    int dupfd = dup(fd);
    if (dupfd < 0) {
      fprintf(stderr, "lws: anland: dup(buffer %d): %s\n", i, strerror(errno));
      goto fail;
    }
    size_t map_size = (size_t)info.offset + (size_t)info.stride * info.height;
    void *map = mmap(NULL, map_size, PROT_READ | PROT_WRITE, MAP_SHARED, dupfd,
                     0);
    if (map == MAP_FAILED) {
      fprintf(stderr, "lws: anland: mmap(buffer %d): %s\n", i,
              strerror(errno));
      close(dupfd);
      goto fail;
    }
    state->buffers[i].fd = dupfd;
    state->buffers[i].info = info;
    state->buffers[i].map = map;
    state->buffers[i].map_size = map_size;
    state->buffer_count = i + 1;
  }
  state->width = (int)width;
  state->height = (int)height;
  state->screen_format = format;
  state->refresh_mhz = refresh;
  state->target_idx = -1;
  state->target_pending = false;
  return true;

fail:
  anland_drop_buffers(state);
  return false;
}

/* ---- frame presentation ------------------------------------------------- */

static bool anland_copy_frame(struct lws_anland_state *state,
                              const uint32_t *pixels, int width, int height,
                              int stride) {
  if (!state || !pixels || state->target_pending == false)
    return true;
  int idx = state->target_idx;
  if (idx < 0 || idx >= state->buffer_count) {
    anland_handle_loss(state);
    return false;
  }
  struct anland_buffer *b = &state->buffers[idx];
  if (!b->map || width != state->width || height != state->height) {
    anland_handle_loss(state);
    return false;
  }
  const int copy_w = width < (int)b->info.width ? width : (int)b->info.width;
  const int copy_h = height < (int)b->info.height ? height : (int)b->info.height;
  const bool swap = anland_format_swap(b->info.format);
  const bool opaque = anland_format_opaque(b->info.format);

  anland_dma_sync(b->fd, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
  for (int y = 0; y < copy_h; y++) {
    const uint32_t *src = pixels + (size_t)y * (size_t)stride;
    uint32_t *dst = (uint32_t *)((char *)b->map + b->info.offset +
                                 (size_t)y * (size_t)b->info.stride);
    if (swap) {
      for (int x = 0; x < copy_w; x++) {
        uint32_t c = src[x];
        c = (c & 0xff00ff00u) | ((c & 0xffu) << 16) |
            ((c >> 16) & 0xffu);
        if (opaque)
          c |= 0xff000000u;
        dst[x] = c;
      }
    } else if (opaque) {
      for (int x = 0; x < copy_w; x++)
        dst[x] = src[x] | 0xff000000u;
    } else {
      memcpy(dst, src, (size_t)copy_w * sizeof(uint32_t));
    }
  }
  anland_dma_sync(b->fd, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);

  int fence = anland_export_fence(b->fd);
  if (fence >= 0)
    set_render_fence(state->ctx, fence);
  state->target_pending = false;
  state->target_idx = -1;
  if (trigger_refresh(state->ctx) < 0) {
    anland_handle_loss(state);
    return false;
  }
  return true;
}

static bool anland_present(struct lws_backend *backend, const uint32_t *pixels,
                           int width, int height, int stride) {
  struct lws_anland_state *state =
      backend && backend->ctx ? (struct lws_anland_state *)backend->ctx : NULL;
  if (!state || !state->ctx || state->session_lost)
    return true;
  if (!state->target_pending)
    return true;
  return anland_copy_frame(state, pixels, width, height, stride);
}

/* ---- target readiness ---------------------------------------------------- */

static bool anland_take_target(struct lws_anland_state *state) {
  if (!state || !state->ctx || state->session_lost)
    return false;
  int rc = poll_buffer_ready(state->ctx, 0);
  if (rc < 0) {
    anland_handle_loss(state);
    return false;
  }
  if (rc == 0)
    return false;
  int ready_fd = get_buffer_ready_fd(state->ctx);
  if (ready_fd >= 0) {
    uint64_t value = 0;
    ssize_t n = read(ready_fd, &value, sizeof(value));
    if (n < 0 && errno != EAGAIN && errno != EINTR) {
      anland_handle_loss(state);
      return false;
    }
  }
  int idx = get_selected_idx_raw(state->ctx);
  if (idx < 0 || idx >= state->buffer_count) {
    fprintf(stderr, "lws: anland: invalid selected buffer index %d\n", idx);
    anland_handle_loss(state);
    return false;
  }
  state->target_idx = idx;
  state->target_pending = true;
  return true;
}

static int anland_handle_ready(int fd, uint32_t mask, void *data) {
  (void)fd;
  struct lws_anland_state *state = data;
  if (!state || state->quitting)
    return 0;
  if (mask & (WL_EVENT_ERROR | WL_EVENT_HANGUP)) {
    anland_handle_loss(state);
    return 0;
  }
  if (state->session_lost)
    return 0;
  if (!anland_take_target(state))
    return 0;
  if (state->lws && state->target_pending)
    lws_repaint_now(state->lws);
  return 0;
}

/* ---- input and clipboard ------------------------------------------------- */

static void anland_handle_key(struct lws_anland_state *state,
                              const struct InputEvent *ev) {
  if (!state->lws)
    return;
  bool pressed = ev->key.action == INPUT_ACTION_DOWN;
  lws_input_key(state->lws, (uint32_t)ev->key.keycode, pressed);
}

static void anland_handle_touch(struct lws_anland_state *state,
                                const struct InputEvent *ev) {
  if (!state->lws)
    return;
  const int32_t id = ev->touch.pointer_id;
  double x = ev->touch.x;
  double y = ev->touch.y;
  switch (ev->touch.action) {
  case INPUT_ACTION_DOWN:
    lws_input_touch_down(state->lws, id, x, y);
    break;
  case INPUT_ACTION_MOVE:
    lws_input_touch_motion(state->lws, id, x, y);
    break;
  case INPUT_ACTION_UP:
    lws_input_touch_up(state->lws, id);
    break;
  default:
    break;
  }
}

static void anland_handle_pointer_motion(struct lws_anland_state *state,
                                         const struct InputEvent *ev,
                                         bool relative) {
  if (!state->lws)
    return;
  if (relative || ev->type == INPUT_TYPE_POINTER_RELATIVE ||
      lws_pointer_ext_locked(state->lws)) {
    lws_input_pointer_motion(state->lws, ev->pointer_motion.dx,
                             ev->pointer_motion.dy);
  } else {
    lws_input_pointer_motion_abs(state->lws, ev->pointer_motion.x,
                                 ev->pointer_motion.y);
  }
}

static void anland_handle_pointer_axis(struct lws_anland_state *state,
                                       const struct InputEvent *ev) {
  if (!state->lws || ev->pointer_axis.axis != 0)
    return; /* Lws exposes a vertical scroll axis only. */
  double delta = ev->pointer_axis.value;
  if (delta == 0.0 && ev->pointer_axis.discrete != 0)
    delta = (double)ev->pointer_axis.discrete * 15.0;
  if (delta != 0.0)
    lws_input_pointer_axis(state->lws, delta);
}

static int anland_clipboard_write(struct lws_anland_state *state,
                                  const char *data, size_t size) {
  if (!state || !state->ctx || state->session_lost || !data || size == 0)
    return 0;
  if (queue_clipboard(state->ctx, data, size) < 0) {
    if (!is_fallback(state->ctx))
      anland_handle_loss(state);
    return -1;
  }
  int rc = flush_queued_output(state->ctx);
  if (rc < 0) {
    anland_handle_loss(state);
    return -1;
  }
  if (rc > 0 && state->flush_timer)
    wl_event_source_timer_update(state->flush_timer, ANLAND_FLUSH_MS);
  return 0;
}

static void anland_clipboard_changed(void *userdata, const char *text,
                                     size_t size) {
  struct lws_anland_state *state = userdata;
  if (!state || !text || size == 0)
    return;
  (void)anland_clipboard_write(state, text, size);
}

static int anland_flush_cb(void *data) {
  struct lws_anland_state *state = data;
  if (!state || !state->ctx || state->session_lost || state->quitting)
    return 0;
  int rc = flush_queued_output(state->ctx);
  if (rc < 0) {
    anland_handle_loss(state);
    return 0;
  }
  if (rc > 0 && state->flush_timer)
    wl_event_source_timer_update(state->flush_timer, ANLAND_FLUSH_MS);
  return 0;
}

static void anland_process_event(struct lws_anland_state *state,
                                 const struct InputEvent *ev) {
  if (!state->lws)
    return;
  switch (ev->type) {
  case INPUT_TYPE_KEY:
    anland_handle_key(state, ev);
    break;
  case INPUT_TYPE_POINTER_MOTION:
    anland_handle_pointer_motion(state, ev, false);
    break;
  case INPUT_TYPE_POINTER_RELATIVE:
    anland_handle_pointer_motion(state, ev, true);
    break;
  case INPUT_TYPE_POINTER_BUTTON:
    lws_input_pointer_button(state->lws, ev->pointer_button.button,
                             ev->pointer_button.pressed != 0);
    break;
  case INPUT_TYPE_POINTER_AXIS:
    anland_handle_pointer_axis(state, ev);
    break;
  case INPUT_TYPE_TOUCH:
    anland_handle_touch(state, ev);
    break;
  case INPUT_TYPE_DISPLAY_REFRESH:
    if (ev->display.refresh_mhz)
      state->refresh_mhz = ev->display.refresh_mhz;
    break;
  default:
    /* TOUCH_FRAME, DISPLAY_EVENT, tablet, ACTION (HDR controls), text input
     * etc. have no Lws-side equivalent. */
    break;
  }
}

static bool anland_try_drain_payload(struct lws_anland_state *state) {
  struct anland_pending_payload *pending = &state->pending_payload;
  if (!pending->active || !state->ctx)
    return false;
  int rc = poll_input_event_extend_data(state->ctx, pending->data, pending->size,
                                        0);
  if (rc < 0) {
    anland_handle_loss(state);
    return false;
  }
  if (rc == 0)
    return false;
  pending->active = false;
  if (pending->type == INPUT_TYPE_CLIPBOARD && state->lws && pending->size > 0) {
    (void)lws_clipboard_set_text(state->lws, pending->data, pending->size);
  }
  /* TEXT_INPUT is drained but not forwarded: Lws has no text-input/IME
   * protocol.  Keeping the stream framing intact is what matters here. */
  free(pending->data);
  memset(pending, 0, sizeof(*pending));
  return true;
}

static bool anland_try_drain_resource_fds(struct lws_anland_state *state) {
  if (!state->pending_resource_fds || !state->ctx)
    return false;
  int fds[64];
  int count = 0;
  int rc = poll_input_event_extend_fds(state->ctx, fds, 64, &count, 0);
  if (rc < 0) {
    anland_handle_loss(state);
    return false;
  }
  if (rc == 0)
    return false;
  state->pending_resource_fds = false;
  for (int i = 0; i < count; i++)
    close(fds[i]);
  return true;
}

static int anland_handle_data(int fd, uint32_t mask, void *data) {
  (void)fd;
  struct lws_anland_state *state = data;
  if (!state || state->quitting)
    return 0;
  if (mask & (WL_EVENT_ERROR | WL_EVENT_HANGUP)) {
    anland_handle_loss(state);
    return 0;
  }
  if (state->session_lost)
    return 0;
  if (state->pending_payload.active && !anland_try_drain_payload(state))
    return 0;
  if (state->pending_resource_fds && !anland_try_drain_resource_fds(state))
    return 0;

  for (;;) {
    if (state->session_lost || !state->ctx)
      break;
    struct InputEvent ev;
    memset(&ev, 0, sizeof(ev));
    int rc = poll_input_event(state->ctx, &ev, 0);
    if (rc < 0) {
      anland_handle_loss(state);
      break;
    }
    if (rc == 0)
      break;
    switch (ev.type) {
    case INPUT_TYPE_CLIPBOARD:
    case INPUT_TYPE_TEXT_INPUT: {
      size_t size = ev.type == INPUT_TYPE_CLIPBOARD ? ev.clipboard.size
                                                     : ev.text_input.size;
      if (size == 0)
        break;
      char *payload = malloc(size);
      if (!payload) {
        fprintf(stderr, "lws: anland: out of memory for input payload (%zu)\n",
                size);
        anland_handle_loss(state);
        return 0;
      }
      state->pending_payload.active = true;
      state->pending_payload.type = ev.type;
      state->pending_payload.size = size;
      state->pending_payload.data = payload;
      if (!anland_try_drain_payload(state))
        return 0;
      break;
    }
    case INPUT_TYPE_RESOURCE:
      if (ev.resource.fdnum > 0) {
        state->pending_resource_fds = true;
        if (!anland_try_drain_resource_fds(state))
          return 0;
      }
      break;
    default:
      anland_process_event(state, &ev);
      break;
    }
  }
  return 0;
}

/* ---- reconnect and lifecycle --------------------------------------------- */

static bool anland_attach_sources(struct lws_anland_state *state) {
  if (!state || !state->ctx || !state->lws)
    return false;
  int data_fd = get_data_fd(state->ctx);
  int ready_fd = get_buffer_ready_fd(state->ctx);
  if (data_fd < 0 || ready_fd < 0)
    return false;
  int flags = fcntl(data_fd, F_GETFL);
  if (flags < 0 || fcntl(data_fd, F_SETFL, flags | O_NONBLOCK) < 0)
    return false;
  flags = fcntl(ready_fd, F_GETFL);
  if (flags >= 0)
    (void)fcntl(ready_fd, F_SETFL, flags | O_NONBLOCK);
  state->data_source = wl_event_loop_add_fd(state->lws->loop, data_fd,
                                             WL_EVENT_READABLE,
                                             anland_handle_data, state);
  state->ready_source = wl_event_loop_add_fd(state->lws->loop, ready_fd,
                                              WL_EVENT_READABLE,
                                              anland_handle_ready, state);
  if (!state->data_source || !state->ready_source) {
    anland_detach_sources(state);
    return false;
  }
  return true;
}

static bool anland_connect_ctx(struct lws_anland_state *state) {
  if (state->ctx)
    return true;
  display_ctx *ctx = NULL;
  if (connect_to_deamon_deferred(&ctx, state->socket_path) != 0 || !ctx)
    return false;
  set_pre_release_callback(ctx, anland_session_pre_release, state);
  set_fallback_callback(ctx, anland_session_fallback, state);
  state->ctx = ctx;
  return true;
}

static int anland_retry_cb(void *data) {
  struct lws_anland_state *state = data;
  if (!state || state->quitting || !state->lws)
    return 0;
  if (state->geometry_change)
    return 0;
  if (!anland_connect_ctx(state)) {
    if (state->retry_timer)
      wl_event_source_timer_update(state->retry_timer, ANLAND_RECONNECT_MS);
    return 0;
  }
  if (state->ctx && !is_daemon_alive(state->ctx)) {
    display_ctx *old = state->ctx;
    state->ctx = NULL;
    disconnect(old);
    if (state->retry_timer)
      wl_event_source_timer_update(state->retry_timer, ANLAND_RECONNECT_MS);
    return 0;
  }
  if (state->ctx && !is_fallback(state->ctx))
    return 0; /* already live; a duplicate timer is harmless */

  int rc = try_exit_fallback(state->ctx);
  if (rc == 0) {
    if (!anland_import_session(state)) {
      if (state->geometry_change)
        return 0;
      if (state->ctx && !is_fallback(state->ctx))
        force_fallback(state->ctx);
      if (state->retry_timer)
        wl_event_source_timer_update(state->retry_timer, ANLAND_RECONNECT_MS);
      return 0;
    }
    state->session_lost = false;
    state->geometry_change = false;
    if (!anland_attach_sources(state)) {
      fprintf(stderr, "lws: anland: cannot attach consumer event sources\n");
      anland_handle_loss(state);
      return 0;
    }
    /* A consumer may have selected a target before the reconnect completed. */
    if (anland_take_target(state))
      lws_schedule_repaint(state->lws);
    return 0;
  }
  if (errno != EAGAIN && !is_daemon_alive(state->ctx)) {
    display_ctx *old = state->ctx;
    state->ctx = NULL;
    disconnect(old);
  }
  if (state->retry_timer)
    wl_event_source_timer_update(state->retry_timer, ANLAND_RECONNECT_MS);
  return 0;
}

static bool anland_attach(struct lws_backend *backend, struct lws *lws) {
  struct lws_anland_state *state =
      backend && backend->ctx ? (struct lws_anland_state *)backend->ctx : NULL;
  if (!state || !lws)
    return false;
  state->lws = lws;
  lws_clipboard_set_listener(lws, anland_clipboard_changed, state);
  state->flush_timer = wl_event_loop_add_timer(lws->loop, anland_flush_cb, state);
  state->retry_timer = wl_event_loop_add_timer(lws->loop, anland_retry_cb, state);
  if (!state->retry_timer || !state->flush_timer ||
      !anland_attach_sources(state)) {
    fprintf(stderr, "lws: anland: cannot register event loop sources\n");
    return false;
  }
  state->attached = true;
  if (anland_take_target(state))
    lws_schedule_repaint(lws);
  return true;
}

static void anland_detach(struct lws_backend *backend) {
  struct lws_anland_state *state =
      backend && backend->ctx ? (struct lws_anland_state *)backend->ctx : NULL;
  if (!state)
    return;
  state->quitting = true;
  if (state->lws) {
    lws_clipboard_set_listener(state->lws, NULL, NULL);
    state->lws = NULL;
  }
  anland_detach_sources(state);
  if (state->retry_timer) {
    wl_event_source_remove(state->retry_timer);
    state->retry_timer = NULL;
  }
  if (state->flush_timer) {
    wl_event_source_remove(state->flush_timer);
    state->flush_timer = NULL;
  }
  anland_drop_buffers(state);
  anland_free_pending_input(state);
  state->attached = false;
}

static void anland_destroy(struct lws_backend *backend) {
  struct lws_anland_state *state =
      backend && backend->ctx ? (struct lws_anland_state *)backend->ctx : NULL;
  if (!state)
    return;
  if (state->ctx) {
    display_ctx *ctx = state->ctx;
    state->ctx = NULL;
    disconnect(ctx);
  }
  anland_drop_buffers(state);
  anland_free_pending_input(state);
  free(state->socket_path);
  free(state);
  backend->ctx = NULL;
}

static const char *anland_socket_path(const struct lws_config *config) {
  const char *path = config && config->anland_socket ? config->anland_socket
                                                     : NULL;
  if (path && *path)
    return path;
  path = getenv("ANLAND_SOCKET");
  if (path && *path)
    return path;
  return "/run/display.sock";
}

static int anland_wait_timeout_ms(void) {
  const char *env = getenv("LWS_ANLAND_WAIT_MS");
  if (!env || !*env)
    return ANLAND_DEFAULT_WAIT_MS;
  char *end = NULL;
  errno = 0;
  long value = strtol(env, &end, 10);
  if (errno || !end || *end || value < 1 || value > 300000)
    return ANLAND_DEFAULT_WAIT_MS;
  return (int)value;
}

bool lws_anland_backend_open(struct lws_backend *backend,
                             const struct lws_config *config) {
  if (!backend || !config)
    return false;
  struct lws_anland_state *state = calloc(1, sizeof(*state));
  if (!state)
    return false;
  state->backend = backend;
  state->target_idx = -1;
  for (int i = 0; i < ANLAND_MAX_BUFS; i++)
    state->buffers[i].fd = -1;
  const char *path = anland_socket_path(config);
  state->socket_path = strdup(path);
  if (!state->socket_path) {
    free(state);
    return false;
  }

  int timeout = anland_wait_timeout_ms();
  int64_t deadline = anland_now_ms() + timeout;
  bool ready = false;
  while (anland_now_ms() < deadline) {
    if (!anland_connect_ctx(state)) {
      usleep(50 * 1000);
      continue;
    }
    int rc = try_exit_fallback(state->ctx);
    if (rc == 0) {
      ready = true;
      break;
    }
    if (rc < 0 && errno == EAGAIN) {
      usleep(ANLAND_RETRY_POLL_MS * 1000);
      continue;
    }
    /* Stale daemon / protocol failure: start the control connection over. */
    display_ctx *old = state->ctx;
    state->ctx = NULL;
    disconnect(old);
    usleep(100 * 1000);
  }
  if (!ready || !state->ctx) {
    fprintf(stderr,
            "lws: anland: no consumer on %s within %d ms (start the Anland "
            "display daemon and Android consumer first)\n",
            state->socket_path, timeout);
    if (state->ctx)
      disconnect(state->ctx);
    free(state->socket_path);
    free(state);
    return false;
  }
  if (!anland_import_session(state)) {
    fprintf(stderr,
            "lws: anland: cannot import the consumer's dmabuf set; Lws needs "
            "CPU-mappable linear 8-bit consumer buffers (HAL RGBA_8888/"
            "RGBX_8888/BGRA_8888/BGRX_8888); disable HDR in the Anland app\n");
    disconnect(state->ctx);
    free(state->socket_path);
    free(state);
    return false;
  }

  backend->name = "anland";
  backend->ctx = state;
  backend->width = state->width;
  backend->height = state->height;
  backend->fd = -1;
  backend->attach = anland_attach;
  backend->detach = anland_detach;
  backend->present = anland_present;
  backend->destroy = anland_destroy;
  backend->dmabuf_supported = false;
  return true;
}
