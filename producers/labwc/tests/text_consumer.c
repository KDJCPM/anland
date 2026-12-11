/* Anland fake consumer with input injection for labwc backend testing.
 *
 * Derived from fake_consumer.c: allocates GBM dmabufs, connects to the display
 * daemon, registers the buffers and rotates frames for ~8 seconds.  After the
 * first few frames have been presented (so labwc has announced its output and
 * input devices) it injects a scripted input sequence over the Anland data
 * channel:
 *
 *   KEY down/up        evdev keycode 30 (KEY_A)
 *   POINTER_MOTION     absolute 640,360
 *   POINTER_BUTTON     BTN_LEFT (0x110) press/release
 *   TOUCH down/move/up pointer_id 1, each followed by TOUCH_FRAME
 *   POINTER_AXIS       vertical wheel, one notch (bonus)
 *
 * Frames keep being presented between events so the producer's event loop is
 * driven normally.
 *
 * Usage: input_consumer [socket]
 *
 * SPDX-License-Identifier: MIT
 */
#define _GNU_SOURCE
#include "display_consumer.h"

#include <errno.h>
#include <fcntl.h>
#include <gbm.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define WIDTH 1280
#define HEIGHT 720
#define NBUFS 3
#define RUN_MS 8500
#define MAX_FRAMES 800

static int stop;

static void on_signal(int sig)
{
	(void)sig;
	stop = 1;
}

static int
send_event(display_ctx *ctx, const struct InputEvent *ev, const char *what)
{
	int r = push_input_event(ctx, ev);
	printf("text_consumer: sent %s -> %d%s\n", what, r,
		r < 0 ? strerror(errno) : "");
	fflush(stdout);
	return r;
}

static void
send_text(display_ctx *ctx, const char *text)
{
	struct InputEvent ev;
	memset(&ev, 0, sizeof(ev));
	ev.type = INPUT_TYPE_TEXT_INPUT;
	ev.text_input.size = (uint32_t)strlen(text);
	int r = push_input_event_with_length(ctx, &ev, (void *)text,
		strlen(text));
	printf("text_consumer: sent TEXT_INPUT \"%s\" (%zu bytes) -> %d%s\n",
		text, strlen(text), r, r < 0 ? strerror(errno) : "");
	fflush(stdout);
}

static void
send_key(display_ctx *ctx, int action, int keycode)
{
	struct InputEvent ev;
	memset(&ev, 0, sizeof(ev));
	ev.type = INPUT_TYPE_KEY;
	ev.key.action = action;
	ev.key.keycode = keycode;
	char what[96];
	snprintf(what, sizeof(what), "KEY %s keycode=%d",
		action == 0 ? "down" : "up", keycode);
	send_event(ctx, &ev, what);
}

int
main(int argc, char **argv)
{
	const char *sock = argc > 1 ? argv[1] : "/tmp/anland.sock";
	const char *drm = getenv("ANLAND_DRM_DEVICE");
	if (!drm || !*drm) {
		drm = "/dev/dri/renderD128";
	}
	int drm_fd = open(drm, O_RDWR | O_CLOEXEC);
	if (drm_fd < 0) {
		perror("open drm");
		return 1;
	}
	struct gbm_device *gbm = gbm_create_device(drm_fd);
	if (!gbm) {
		fprintf(stderr, "gbm_create_device failed\n");
		return 1;
	}
	struct gbm_bo *bos[NBUFS] = {0};
	int fds[NBUFS];
	struct buf_info infos[NBUFS];
	for (int i = 0; i < NBUFS; i++) {
		bos[i] = gbm_bo_create(gbm, WIDTH, HEIGHT, GBM_FORMAT_ABGR8888,
			GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR);
		if (!bos[i]) {
			fprintf(stderr, "gbm_bo_create %d failed\n", i);
			return 1;
		}
		fds[i] = gbm_bo_get_fd(bos[i]);
		infos[i] = (struct buf_info){
			.stride = gbm_bo_get_stride(bos[i]),
			.width = WIDTH,
			.height = HEIGHT,
			.format = 1, /* HAL RGBA8888 -> DRM ABGR8888 */
			.modifier = gbm_bo_get_modifier(bos[i]),
			.offset = gbm_bo_get_offset(bos[i], 0),
		};
	}
	printf("text_consumer: %dx%d nbufs=%d stride=%u modifier=0x%llx\n",
		WIDTH, HEIGHT, NBUFS, infos[0].stride,
		(unsigned long long)infos[0].modifier);

	display_ctx *ctx = NULL;
	if (connect_to_deamon(&ctx, sock) < 0) {
		perror("connect_to_deamon");
		return 1;
	}
	if (set_screen_info(ctx, WIDTH, HEIGHT, 1, 60000) < 0) {
		perror("set_screen_info");
		return 1;
	}
	if (push_dmabufs(ctx, fds, infos, NBUFS) < 0) {
		perror("push_dmabufs");
		return 1;
	}
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	struct timespec t0;
	clock_gettime(CLOCK_MONOTONIC, &t0);

	int frames = 0;
	int script_done = 0;
	int64_t elapsed_ms = 0;
	while (!stop && frames < MAX_FRAMES && elapsed_ms < RUN_MS) {
		int r = select_dmabuf(ctx, frames % NBUFS);
		if (frames < 8 || (frames < 200 && frames % 40 == 0)) {
			printf("text_consumer: select[%d] -> %d\n", frames, r);
			fflush(stdout);
		}
		if (r < 0) {
			fprintf(stderr, "select_dmabuf: %s\n", strerror(errno));
			break;
		}
		int fence = -1;
		int done = 0;
		for (int retry = 0; retry < 200; retry++) {
			done = wait_render_done(ctx, -1, &fence);
			if (done != 0) {
				break;
			}
			usleep(1000);
		}
		if (done < 0) {
			fprintf(stderr, "wait_render_done failed after %d frames\n",
				frames);
			break;
		}
		if (done == 0) {
			fprintf(stderr, "frame %d timed out at %.1fs\n", frames,
				elapsed_ms / 1000.0);
			continue;
		}
		if (fence >= 0) {
			close(fence);
		}
		frames++;
		if (frames % 30 == 0) {
			printf("text_consumer: %d frames presented\n", frames);
			fflush(stdout);
		}
		/* Pace like a real 60Hz Android consumer. */
		usleep(16000);

		/* Inject the event script once the producer has been presenting
		 * frames for a moment (output/input devices announced). */
		if (!script_done && frames >= 120 && elapsed_ms >= 2500) {
			script_done = 1;
			printf("text_consumer: === injecting committed text ===\n");
			fflush(stdout);
			/* Committed-text path: private Unicode keyboard, client
			 * keymap switches to 200+i for each character. */
			send_text(ctx, "Anland");
			usleep(1500000);
			/* Non-ASCII UTF-8: two CJK codepoints then ASCII. */
			send_text(ctx, "\u4f60\u597dA");
			usleep(1200000);
			/* A normal key after the text batch: FIFO barrier path. */
			send_key(ctx, 0, 30);
			usleep(60000);
			send_key(ctx, 1, 30);
			usleep(1200000);
			printf("text_consumer: === text script done ===\n");
			fflush(stdout);
		}

		struct timespec t1;
		clock_gettime(CLOCK_MONOTONIC, &t1);
		elapsed_ms = (t1.tv_sec - t0.tv_sec) * 1000 +
			(t1.tv_nsec - t0.tv_nsec) / 1000000;
	}
	printf("text_consumer: total %d frames presented in %.1fs\n", frames,
		elapsed_ms / 1000.0);
	fflush(stdout);
	disconnect(ctx);
	return frames > 0 ? 0 : 2;
}
