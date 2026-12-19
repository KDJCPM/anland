/*
 * Internal declarations for the Anland backend for labwc.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef LABWC_ANLAND_INTERNAL_H
#define LABWC_ANLAND_INTERNAL_H
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "anland.h"

#ifdef HAVE_ANLAND

#include "text.h"

#include "labwc.h"

#include <anland_audio.h>
#include <anland_de_backend.h>
#include <anland_device.h>
#include <protocol.h>

#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/backend/interface.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/interfaces/wlr_pointer.h>
#include <wlr/interfaces/wlr_touch.h>
#include <wlr/render/swapchain.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_tablet_tool.h>
#include <wlr/util/log.h>

#define ANLAND_RECONNECT_MS 200
#define ANLAND_CONTROLS_MS 16
#define ANLAND_DISPLAY_HANDSHAKE_MS 5000
#define ANLAND_INPUT_PRESSED_MAX 64
#define ANLAND_INPUT_PAYLOAD_MAX ANLAND_DEVICE_MAX_PAYLOAD_SIZE
#define ANLAND_CLIPBOARD_MIME_UTF8 "text/plain;charset=utf-8"
#define ANLAND_CLIPBOARD_MIME_TEXT "text/plain"
#define ANLAND_CLIPBOARD_TRANSFER_TIMEOUT_MS 1000

struct anland_backend;
struct anland_clipboard_read;
struct anland_clipboard_write;

struct anland_buffer {
	struct wlr_buffer base;
	struct wlr_dmabuf_attributes attrs;
	bool submitted; /* native lock held until the consumer releases it */
	/* CPU mapping for the pixman/static renderer (lazy mmap of the dmabuf). */
	void *map;
	size_t map_size;
	uint32_t sync_flags;
};

struct anland_touch_point {
	uint32_t remote_id;
	int32_t local_id;
	bool active;
};

struct anland_output {
	struct wlr_output base;
	struct anland_backend *backend;
	struct wl_list link;
	anland_de_backend *de;
	anland_device *device; /* borrowed from de */
	struct screen_info mode;
	uint64_t layer;
	struct wlr_swapchain *swapchain;
	struct anland_buffer *buffers[ANLAND_DEVICE_MAX_BUFS];
	uint64_t active_commit;
	uint32_t active_seq;
	uint64_t generation;
	uint32_t buffer_count;
	struct wlr_pointer pointer;
	struct wlr_touch touch;
	struct wl_event_source *data_source, *ready_source, *fence_source;
	struct wl_event_source *scene_source, *frame_timer, *pump_timer;
	struct wl_event_source *lifecycle_timer;
	uint32_t pressed_buttons[ANLAND_INPUT_PRESSED_MAX], button_count;
	uint32_t pressed_keys[ANLAND_INPUT_PRESSED_MAX], key_count;
	struct anland_touch_point touches[ANLAND_INPUT_PRESSED_MAX];
	uint32_t touch_count;
	bool announced, initialized, session_lost;
	anland_device_input_t input_resource;
	char *input_payload;
	size_t input_payload_size;
	uint32_t input_payload_type;
};

struct anland_backend {
	struct wlr_backend base;
	struct wl_event_loop *loop;
	struct server *server;
	struct wl_list outputs;
	struct anland_output primary;
	char *socket_path;
	int drm_fd;
	struct wlr_keyboard keyboard;
	struct labwc_anland_text *text;
	struct wl_event_source *controls_timer;
	struct wl_event_source *reconnect_timer;
	struct wl_event_source *flush_timer;
	struct wl_listener selection_listener;
	struct wl_listener focus_change;
	bool selection_listener_set;
	bool focus_listener_set;
	bool destroying;
	bool started;
	bool audio_started;
	pid_t active_scheduling_pid;
	bool capture_mouse_sent, capture_mouse_known;
	struct anland_clipboard_read *clipboard_read;
	struct wl_list clipboard_writes;
};

extern const struct wlr_keyboard_impl labwc_private_keyboard_impl;
extern const struct wlr_pointer_impl labwc_private_pointer_impl;
extern const struct wlr_touch_impl labwc_private_touch_impl;
extern const struct wlr_output_impl labwc_private_output_impl;

/* anland.c */
struct wlr_output *labwc_anland_input_output(struct wlr_input_device *device);
uint32_t labwc_anland_now_msec(void);
void labwc_anland_drop_session(struct anland_output *output);
void labwc_anland_arm_frame(struct anland_output *output);
void labwc_anland_retry_pump(struct anland_output *output);
void labwc_anland_dispatch_scene(struct anland_output *output);
int labwc_anland_handle_scene(int fd, uint32_t mask, void *data);
int labwc_anland_handle_ready(int fd, uint32_t mask, void *data);
void labwc_anland_cleanup_output(struct anland_output *output);
bool labwc_anland_import_buffers(struct anland_output *output);
void labwc_anland_drop_buffers(struct anland_output *output);
bool labwc_anland_release_buffer(struct anland_output *output, uint64_t id,
		int fence);
void labwc_anland_set_refresh(struct anland_output *output, uint32_t refresh_mhz);
bool labwc_anland_activate_output(struct anland_output *output);
void labwc_anland_send_frame_result(struct anland_output *output, uint32_t seq,
		bool presented);
void labwc_anland_sync_scheduling(struct anland_backend *backend, bool force);

/* input.c */
int labwc_anland_handle_input(int fd, uint32_t mask, void *data);
void labwc_anland_reset_input(struct anland_output *output);
void labwc_anland_clear_input_payload(struct anland_output *output);
void labwc_anland_handle_focus_change(struct wl_listener *listener, void *data);
bool labwc_anland_touch_is(struct wlr_touch *touch);

/* clipboard.c */
void labwc_anland_cancel_clipboard_read(struct anland_backend *backend);
void labwc_anland_clear_clipboard_writes(struct anland_backend *backend);
void labwc_anland_clear_output_messages(struct anland_backend *backend);
void labwc_anland_set_clipboard_from_consumer(struct anland_backend *backend,
		const char *payload, size_t size);
void labwc_anland_handle_seat_set_selection(struct wl_listener *listener,
		void *data);

#endif /* HAVE_ANLAND */

#endif /* LABWC_ANLAND_INTERNAL_H */
