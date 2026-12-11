/* Minimal Anland test consumer: allocates dmabufs with GBM, registers them
 * with the display daemon and rotates frames.  Prints how many frames the
 * producer presented.  Intended for labwc-anland integration testing. */
#define _GNU_SOURCE
#include "display_consumer.h"

#include <errno.h>
#include <fcntl.h>
#include <gbm.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define WIDTH 1280
#define HEIGHT 720
#define NBUFS 3
#define FRAMES 90

static int stop;

static void on_signal(int sig) {
	(void)sig;
	stop = 1;
}

int main(int argc, char **argv) {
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
	printf("consumer: %dx%d nbufs=%d stride=%u modifier=0x%llx\n",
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

	int frames = 0;
	for (int i = 0; i < FRAMES && !stop; i++) {
		int r = select_dmabuf(ctx, i % NBUFS);
		if (i < 8 || (i < 200 && i % 40 == 0)) {
			printf("consumer: select[%d] -> %d\n", i, r);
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
		if (i < 8 || done < 0) {
			printf("consumer: wait[%d] -> %d fence=%d\n", i, done,
				fence);
			fflush(stdout);
		}
		if (done < 0) {
			fprintf(stderr, "wait_render_done failed after %d frames\n",
				frames);
			break;
		}
		if (done == 0) {
			fprintf(stderr, "frame %d timed out\n", i);
			continue;
		}
		if (fence >= 0) {
			close(fence);
		}
		frames++;
		if (frames % 30 == 0) {
			printf("consumer: %d frames presented\n", frames);
			fflush(stdout);
		}
		usleep(16000);
	}
	printf("consumer: total %d frames presented\n", frames);
	disconnect(ctx);
	return frames > 0 ? 0 : 2;
}
