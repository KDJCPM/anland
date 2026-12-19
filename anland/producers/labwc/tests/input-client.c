/* Minimal Wayland input-test client for the labwc "Anland" backend.
 *
 * Connects to the compositor's Wayland socket, creates an xdg_toplevel with
 * app_id "anland-input-test", maps it (shm buffer) and maximises it so that
 * absolute pointer/touch coordinates anywhere on the 1280x720 output hit the
 * surface.  Prints one clearly tagged line per received input event:
 *
 *   EVENT KEY       kbd   keycode=<n> state=<pressed|released> serial=<n>
 *   EVENT KEYBOARD  kbd   enter/leave ...
 *   EVENT POINTER   ptr   enter/motion/button/axis ...
 *   EVENT TOUCH     touch down/motion/up ...
 *
 * At the end prints a RESULT summary line and exits 0 iff at least one event of
 * each of the three classes (keyboard/pointer/touch) was observed.
 *
 * Usage: input-client [run-seconds]
 *
 * SPDX-License-Identifier: MIT
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/types.h>

#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include "xdg-shell-client-protocol.h"

#define WIN_W 1280
#define WIN_H 720

static struct wl_display *display;
static struct wl_registry *registry;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_seat *seat;
static struct xdg_wm_base *wm_base;

static struct wl_surface *surface;
static struct xdg_surface *xdg_surface;
static struct xdg_toplevel *xdg_toplevel;
static struct wl_buffer *buffer;
static struct wl_keyboard *keyboard;
static struct wl_pointer *pointer;
static struct wl_touch *touch;

static int mapped;
static int key_count, ptr_count, touch_count;
static struct xkb_context *xkb_ctx;
static struct xkb_keymap *xkb_keymap;
static struct xkb_state *xkb_state;
static int kbd_enter_count;
static int want_kbd_evt, want_ptr_evt, want_touch_evt;

static void
die(const char *msg)
{
	fprintf(stderr, "INPUT-CLIENT: %s: %s\n", msg, strerror(errno));
	exit(2);
}

/* ------------------------------ shm buffer ------------------------------ */

static struct wl_buffer *
make_buffer(int w, int h)
{
	int stride = w * 4;
	int size = stride * h;
	int fd = memfd_create("anland-input-test-shm", MFD_CLOEXEC);
	if (fd < 0)
		die("memfd_create");
	if (ftruncate(fd, size) < 0)
		die("ftruncate shm");
	uint32_t *pix = mmap(NULL, size, PROT_READ | PROT_WRITE,
		MAP_SHARED, fd, 0);
	if (pix == MAP_FAILED)
		die("mmap shm");
	/* Opaque dark blue so the surface is visibly mapped. */
	for (int i = 0; i < w * h; i++)
		pix[i] = 0xff202040;
	munmap(pix, size);

	struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
	struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, w, h,
		stride, WL_SHM_FORMAT_XRGB8888);
	wl_shm_pool_destroy(pool);
	close(fd);
	return buf;
}

/* ------------------------------ xdg shell ------------------------------- */

static void
xdg_wm_base_ping(void *data, struct xdg_wm_base *base, uint32_t serial)
{
	(void)data;
	xdg_wm_base_pong(base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {
	.ping = xdg_wm_base_ping,
};

static void
xdg_surface_configure(void *data, struct xdg_surface *s, uint32_t serial)
{
	(void)data;
	xdg_surface_ack_configure(s, serial);
	if (!mapped) {
		buffer = make_buffer(WIN_W, WIN_H);
		if (!buffer) {
			fprintf(stderr, "INPUT-CLIENT: no buffer\n");
			exit(2);
		}
		wl_surface_attach(surface, buffer, 0, 0);
		wl_surface_damage_buffer(surface, 0, 0, WIN_W, WIN_H);
		wl_surface_commit(surface);
		mapped = 1;
		printf("INPUT-CLIENT: mapped surface=%p\n", (void *)surface);
		fflush(stdout);
	}
}

static const struct xdg_surface_listener xdg_surface_listener = {
	.configure = xdg_surface_configure,
};

static void
xdg_toplevel_configure(void *data, struct xdg_toplevel *t, int32_t w,
	int32_t h, struct wl_array *states)
{
	(void)data; (void)t; (void)states;
	printf("INPUT-CLIENT: toplevel configure %dx%d\n", w, h);
	fflush(stdout);
}

static void
xdg_toplevel_close(void *data, struct xdg_toplevel *t)
{
	(void)data; (void)t;
	printf("INPUT-CLIENT: toplevel close\n");
	fflush(stdout);
}

static void
xdg_toplevel_configure_bounds(void *data, struct xdg_toplevel *t,
	int32_t w, int32_t h)
{
	(void)data; (void)t; (void)w; (void)h;
}

static void
xdg_toplevel_wm_capabilities(void *data, struct xdg_toplevel *t,
	struct wl_array *caps)
{
	(void)data; (void)t; (void)caps;
}

static const struct xdg_toplevel_listener xdg_toplevel_listener = {
	.configure = xdg_toplevel_configure,
	.close = xdg_toplevel_close,
	.configure_bounds = xdg_toplevel_configure_bounds,
	.wm_capabilities = xdg_toplevel_wm_capabilities,
};

/* ------------------------------- keyboard ------------------------------- */

static void
kbd_keymap(void *data, struct wl_keyboard *kbd, uint32_t format, int32_t fd,
	uint32_t size)
{
	(void)data; (void)kbd;
	printf("EVENT KEYBOARD  kbd   keymap format=%u size=%u\n", format, size);
	fflush(stdout);
	if (format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 && size > 0) {
		char *map = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
		if (map != MAP_FAILED) {
			if (!xkb_ctx)
				xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
			xkb_keymap = xkb_keymap_new_from_string(xkb_ctx, map,
				XKB_KEYMAP_FORMAT_TEXT_V1,
				XKB_KEYMAP_COMPILE_NO_FLAGS);
			munmap(map, size);
			if (xkb_keymap)
				xkb_state = xkb_state_new(xkb_keymap);
		}
	}
	close(fd);
}

static void
kbd_enter(void *data, struct wl_keyboard *kbd, uint32_t serial,
	struct wl_surface *surf, struct wl_array *keys)
{
	(void)data; (void)kbd; (void)surf; (void)keys;
	kbd_enter_count++;
	printf("EVENT KEYBOARD  kbd   enter serial=%u\n", serial);
	fflush(stdout);
}

static void
kbd_leave(void *data, struct wl_keyboard *kbd, uint32_t serial,
	struct wl_surface *surf)
{
	(void)data; (void)kbd; (void)surf;
	printf("EVENT KEYBOARD  kbd   leave serial=%u\n", serial);
	fflush(stdout);
}

static void
kbd_key(void *data, struct wl_keyboard *kbd, uint32_t serial, uint32_t time,
	uint32_t key, uint32_t state)
{
	(void)data; (void)kbd;
	/*
	 * wl_keyboard.key carries the platform (evdev) keycode: per the Wayland
	 * spec, clients add 8 to get the XKB keycode used to index the keymap.
	 */
	uint32_t xkb_keycode = key + 8;
	char symname[64] = "?";
	char utf8[16] = "?";
	xkb_keysym_t sym = XKB_KEY_NoSymbol;
	key_count++;
	want_kbd_evt = 1;
	if (xkb_state) {
		sym = xkb_state_key_get_one_sym(xkb_state, xkb_keycode);
		xkb_keysym_get_name(sym, symname, sizeof(symname));
		if (xkb_keysym_to_utf8(sym, utf8, sizeof(utf8)) < 0)
			snprintf(utf8, sizeof(utf8), "?");
	}
	printf("EVENT KEY       kbd   keycode=%u xkb_keycode=%u state=%s "
		"serial=%u time=%u keysym=%s (0x%x) utf8=\"%s\"\n",
		key, xkb_keycode, state == WL_KEYBOARD_KEY_STATE_PRESSED ?
		"pressed" : "released", serial, time, symname, (unsigned)sym,
		utf8);
	if (xkb_state) {
		enum xkb_key_direction dir =
			state == WL_KEYBOARD_KEY_STATE_PRESSED ?
			XKB_KEY_DOWN : XKB_KEY_UP;
		xkb_state_update_key(xkb_state, xkb_keycode, dir);
	}
	fflush(stdout);
}

static void
kbd_modifiers(void *data, struct wl_keyboard *kbd, uint32_t serial,
	uint32_t dep, uint32_t lat, uint32_t lock, uint32_t grp)
{
	(void)data; (void)kbd; (void)serial; (void)dep; (void)lat; (void)lock;
	(void)grp;
}

static void
kbd_repeat_info(void *data, struct wl_keyboard *kbd, int32_t rate, int32_t delay)
{
	(void)data; (void)kbd; (void)rate; (void)delay;
}

static const struct wl_keyboard_listener keyboard_listener = {
	.keymap = kbd_keymap,
	.enter = kbd_enter,
	.leave = kbd_leave,
	.key = kbd_key,
	.modifiers = kbd_modifiers,
	.repeat_info = kbd_repeat_info,
};

/* -------------------------------- pointer ------------------------------- */

static void
ptr_enter(void *data, struct wl_pointer *p, uint32_t serial,
	struct wl_surface *surf, wl_fixed_t sx, wl_fixed_t sy)
{
	(void)data; (void)p; (void)surf;
	printf("EVENT POINTER   ptr   enter serial=%u x=%.2f y=%.2f\n",
		serial, wl_fixed_to_double(sx), wl_fixed_to_double(sy));
	fflush(stdout);
}

static void
ptr_leave(void *data, struct wl_pointer *p, uint32_t serial,
	struct wl_surface *surf)
{
	(void)data; (void)p; (void)surf;
	printf("EVENT POINTER   ptr   leave serial=%u\n", serial);
	fflush(stdout);
}

static void
ptr_motion(void *data, struct wl_pointer *p, uint32_t time, wl_fixed_t sx,
	wl_fixed_t sy)
{
	(void)data; (void)p;
	ptr_count++;
	want_ptr_evt = 1;
	printf("EVENT POINTER   ptr   motion time=%u x=%.2f y=%.2f\n",
		time, wl_fixed_to_double(sx), wl_fixed_to_double(sy));
	fflush(stdout);
}

static void
ptr_button(void *data, struct wl_pointer *p, uint32_t serial, uint32_t time,
	uint32_t button, uint32_t state)
{
	(void)data; (void)p;
	ptr_count++;
	want_ptr_evt = 1;
	printf("EVENT POINTER   ptr   button=0x%x state=%s serial=%u time=%u\n",
		button, state == WL_POINTER_BUTTON_STATE_PRESSED ? "pressed" :
		"released", serial, time);
	fflush(stdout);
}

static void
ptr_axis(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis,
	wl_fixed_t value)
{
	(void)data; (void)p;
	ptr_count++;
	want_ptr_evt = 1;
	printf("EVENT POINTER   ptr   axis=%u value=%.2f time=%u\n",
		axis, wl_fixed_to_double(value), time);
	fflush(stdout);
}

static void
ptr_frame(void *data, struct wl_pointer *p)
{
	(void)data; (void)p;
}

static void
ptr_axis_source(void *data, struct wl_pointer *p, uint32_t source)
{
	(void)data; (void)p; (void)source;
}

static void
ptr_axis_stop(void *data, struct wl_pointer *p, uint32_t time, uint32_t axis)
{
	(void)data; (void)p; (void)time; (void)axis;
}

static void
ptr_axis_discrete(void *data, struct wl_pointer *p, uint32_t axis,
	int32_t discrete)
{
	(void)data; (void)p; (void)axis; (void)discrete;
}

static void
ptr_axis_value120(void *data, struct wl_pointer *p, uint32_t axis,
	int32_t value120)
{
	(void)data; (void)p; (void)axis; (void)value120;
}

static void
ptr_axis_relative_direction(void *data, struct wl_pointer *p, uint32_t axis,
	uint32_t direction)
{
	(void)data; (void)p; (void)axis; (void)direction;
}

static const struct wl_pointer_listener pointer_listener = {
	.enter = ptr_enter,
	.leave = ptr_leave,
	.motion = ptr_motion,
	.button = ptr_button,
	.axis = ptr_axis,
	.frame = ptr_frame,
	.axis_source = ptr_axis_source,
	.axis_stop = ptr_axis_stop,
	.axis_discrete = ptr_axis_discrete,
	.axis_value120 = ptr_axis_value120,
	.axis_relative_direction = ptr_axis_relative_direction,
};

/* --------------------------------- touch -------------------------------- */

static void
touch_down(void *data, struct wl_touch *t, uint32_t serial, uint32_t time,
	struct wl_surface *surf, int32_t id, wl_fixed_t x, wl_fixed_t y)
{
	(void)data; (void)t; (void)surf;
	touch_count++;
	want_touch_evt = 1;
	printf("EVENT TOUCH     touch down id=%d x=%.2f y=%.2f serial=%u time=%u\n",
		id, wl_fixed_to_double(x), wl_fixed_to_double(y), serial, time);
	fflush(stdout);
}

static void
touch_up(void *data, struct wl_touch *t, uint32_t serial, uint32_t time,
	int32_t id)
{
	(void)data; (void)t;
	touch_count++;
	want_touch_evt = 1;
	printf("EVENT TOUCH     touch up id=%d serial=%u time=%u\n", id, serial,
		time);
	fflush(stdout);
}

static void
touch_motion(void *data, struct wl_touch *t, uint32_t time, int32_t id,
	wl_fixed_t x, wl_fixed_t y)
{
	(void)data; (void)t;
	touch_count++;
	want_touch_evt = 1;
	printf("EVENT TOUCH     touch motion id=%d x=%.2f y=%.2f time=%u\n", id,
		wl_fixed_to_double(x), wl_fixed_to_double(y), time);
	fflush(stdout);
}

static void
touch_frame(void *data, struct wl_touch *t)
{
	(void)data; (void)t;
}

static void
touch_cancel(void *data, struct wl_touch *t)
{
	(void)data; (void)t;
	printf("EVENT TOUCH     touch cancel\n");
	fflush(stdout);
}

static void
touch_shape(void *data, struct wl_touch *t, int32_t id, wl_fixed_t major,
	wl_fixed_t minor)
{
	(void)data; (void)t; (void)id; (void)major; (void)minor;
}

static void
touch_orientation(void *data, struct wl_touch *t, int32_t id,
	wl_fixed_t orientation)
{
	(void)data; (void)t; (void)id; (void)orientation;
}

static const struct wl_touch_listener touch_listener = {
	.down = touch_down,
	.up = touch_up,
	.motion = touch_motion,
	.frame = touch_frame,
	.cancel = touch_cancel,
	.shape = touch_shape,
	.orientation = touch_orientation,
};

/* --------------------------------- seat --------------------------------- */

static void
seat_capabilities(void *data, struct wl_seat *s, uint32_t caps)
{
	(void)data;
	if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !keyboard) {
		keyboard = wl_seat_get_keyboard(s);
		wl_keyboard_add_listener(keyboard, &keyboard_listener, NULL);
		printf("INPUT-CLIENT: seat keyboard acquired\n");
	}
	if ((caps & WL_SEAT_CAPABILITY_POINTER) && !pointer) {
		pointer = wl_seat_get_pointer(s);
		wl_pointer_add_listener(pointer, &pointer_listener, NULL);
		printf("INPUT-CLIENT: seat pointer acquired\n");
	}
	if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !touch) {
		touch = wl_seat_get_touch(s);
		wl_touch_add_listener(touch, &touch_listener, NULL);
		printf("INPUT-CLIENT: seat touch acquired\n");
	}
	fflush(stdout);
}

static void
seat_name(void *data, struct wl_seat *s, const char *name)
{
	(void)data; (void)s;
	printf("INPUT-CLIENT: seat name=%s\n", name);
	fflush(stdout);
}

static const struct wl_seat_listener seat_listener = {
	.capabilities = seat_capabilities,
	.name = seat_name,
};

/* ------------------------------- registry ------------------------------- */

static void
registry_global(void *data, struct wl_registry *reg, uint32_t name,
	const char *interface, uint32_t version)
{
	(void)data;
	if (!strcmp(interface, wl_compositor_interface.name)) {
		compositor = wl_registry_bind(reg, name,
			&wl_compositor_interface, version < 4 ? version : 4);
	} else if (!strcmp(interface, wl_shm_interface.name)) {
		shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
	} else if (!strcmp(interface, wl_seat_interface.name)) {
		seat = wl_registry_bind(reg, name, &wl_seat_interface,
			version < 7 ? version : 7);
		wl_seat_add_listener(seat, &seat_listener, NULL);
	} else if (!strcmp(interface, xdg_wm_base_interface.name)) {
		wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, 1);
		xdg_wm_base_add_listener(wm_base, &wm_base_listener, NULL);
	}
}

static void
registry_global_remove(void *data, struct wl_registry *reg, uint32_t name)
{
	(void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener registry_listener = {
	.global = registry_global,
	.global_remove = registry_global_remove,
};

int
main(int argc, char **argv)
{
	int run_secs = argc > 1 ? atoi(argv[1]) : 25;
	if (run_secs <= 0)
		run_secs = 25;

	setvbuf(stdout, NULL, _IOLBF, 0);

	display = wl_display_connect(NULL);
	if (!display) {
		fprintf(stderr, "INPUT-CLIENT: cannot connect to Wayland display "
			"(WAYLAND_DISPLAY=%s)\n",
			getenv("WAYLAND_DISPLAY") ? getenv("WAYLAND_DISPLAY") : "?");
		return 2;
	}
	printf("INPUT-CLIENT: connected to %s\n",
		getenv("WAYLAND_DISPLAY") ? getenv("WAYLAND_DISPLAY") : "?");
	fflush(stdout);

	registry = wl_display_get_registry(display);
	wl_registry_add_listener(registry, &registry_listener, NULL);
	wl_display_roundtrip(display);
	wl_display_roundtrip(display);

	if (!compositor || !shm || !wm_base || !seat) {
		fprintf(stderr, "INPUT-CLIENT: missing globals compositor=%p shm=%p "
			"wm_base=%p seat=%p\n", (void *)compositor, (void *)shm,
			(void *)wm_base, (void *)seat);
		return 2;
	}

	surface = wl_compositor_create_surface(compositor);
	xdg_surface = xdg_wm_base_get_xdg_surface(wm_base, surface);
	xdg_surface_add_listener(xdg_surface, &xdg_surface_listener, NULL);
	xdg_toplevel = xdg_surface_get_toplevel(xdg_surface);
	xdg_toplevel_add_listener(xdg_toplevel, &xdg_toplevel_listener, NULL);
	xdg_toplevel_set_app_id(xdg_toplevel, "anland-input-test");
	xdg_toplevel_set_title(xdg_toplevel, "Anland Input Test");
	/* Full-screen-ish coverage: maximise so absolute pointer/touch coords
	 * anywhere on the output land on this surface. */
	xdg_toplevel_set_maximized(xdg_toplevel);
	wl_surface_commit(surface);
	wl_display_roundtrip(display);

	printf("INPUT-CLIENT: ready (run %ds)\n", run_secs);
	fflush(stdout);

	struct timespec start, now;
	clock_gettime(CLOCK_MONOTONIC, &start);
	for (;;) {
		clock_gettime(CLOCK_MONOTONIC, &now);
		long elapsed_ms = (now.tv_sec - start.tv_sec) * 1000 +
			(now.tv_nsec - start.tv_nsec) / 1000000;
		if (elapsed_ms >= run_secs * 1000L)
			break;

		while (wl_display_prepare_read(display) != 0) {
			if (wl_display_dispatch_pending(display) < 0)
				goto out;
		}
		wl_display_flush(display);
		struct pollfd pfd = {
			.fd = wl_display_get_fd(display),
			.events = POLLIN,
		};
		int pr = poll(&pfd, 1, 100);
		if (pr > 0 && (pfd.revents & POLLIN)) {
			if (wl_display_read_events(display) < 0)
				goto out;
			if (wl_display_dispatch_pending(display) < 0)
				goto out;
		} else {
			wl_display_cancel_read(display);
		}
	}

out:
	printf("INPUT-CLIENT: RESULT keyboard=%s pointer=%s touch=%s "
		"(kbd_enter=%d key_events=%d ptr_events=%d touch_events=%d)\n",
		want_kbd_evt ? "YES" : "NO",
		want_ptr_evt ? "YES" : "NO",
		want_touch_evt ? "YES" : "NO",
		kbd_enter_count, key_count, ptr_count, touch_count);
	fflush(stdout);

	if (keyboard)
		wl_keyboard_destroy(keyboard);
	if (pointer)
		wl_pointer_destroy(pointer);
	if (touch)
		wl_touch_destroy(touch);
	if (xdg_toplevel)
		xdg_toplevel_destroy(xdg_toplevel);
	if (xdg_surface)
		xdg_surface_destroy(xdg_surface);
	if (surface)
		wl_surface_destroy(surface);
	if (buffer)
		wl_buffer_destroy(buffer);
	if (wm_base)
		xdg_wm_base_destroy(wm_base);
	if (seat)
		wl_seat_destroy(seat);
	if (shm)
		wl_shm_destroy(shm);
	if (compositor)
		wl_compositor_destroy(compositor);
	if (registry)
		wl_registry_destroy(registry);
	wl_display_disconnect(display);

	return (want_kbd_evt && want_ptr_evt && want_touch_evt) ? 0 : 1;
}
