/*
 * Input translation for the Anland backend.
 *
 * The consumer sends evdev-like events over the data channel. They are
 * translated into wlr_keyboard / wlr_pointer / wlr_touch events exactly as a
 * real input device would, so labwc's seat and keybinding code stays
 * untouched.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include "internal.h"

#ifdef HAVE_ANLAND

#include <math.h>

/* wlroots < 0.18 uses its own axis enums and has no relative_direction. */
#ifdef WLR_ANLAND_PRE_018
#define ANLAND_AXIS_SOURCE_WHEEL WLR_AXIS_SOURCE_WHEEL
#define ANLAND_AXIS_VERTICAL WLR_AXIS_ORIENTATION_VERTICAL
#define ANLAND_AXIS_HORIZONTAL WLR_AXIS_ORIENTATION_HORIZONTAL
#else
#define ANLAND_AXIS_SOURCE_WHEEL WL_POINTER_AXIS_SOURCE_WHEEL
#define ANLAND_AXIS_VERTICAL WL_POINTER_AXIS_VERTICAL_SCROLL
#define ANLAND_AXIS_HORIZONTAL WL_POINTER_AXIS_HORIZONTAL_SCROLL
#endif

const struct wlr_keyboard_impl labwc_private_keyboard_impl = {
	.name = "anland-keyboard",
};
const struct wlr_pointer_impl labwc_private_pointer_impl = {
	.name = "anland-pointer",
};
const struct wlr_touch_impl labwc_private_touch_impl = {
	.name = "anland-touch",
};

uint32_t labwc_anland_now_msec(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)(ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL);
}

static double normalized(float value, uint32_t extent) {
	if (extent == 0 || isnan(value) || value <= 0) {
		return 0;
	}
	if (value >= extent) {
		return (double)(extent - 1) / extent;
	}
	return value / extent;
}

static void emit_pointer_frame(struct anland_output *output) {
	wl_signal_emit_mutable(&output->pointer.events.frame, &output->pointer);
}

void labwc_anland_clear_input_payload(struct anland_output *output) {
	free(output->input_payload);
	output->input_payload = NULL;
	output->input_payload_size = 0;
	output->input_payload_type = 0;
	output->input_resource = (anland_device_input_t){0};
}

static uint32_t pressed_index(const uint32_t *ids, uint32_t count,
		uint32_t id) {
	for (uint32_t i = 0; i < count; ++i) {
		if (ids[i] == id) {
			return i;
		}
	}
	return count;
}

static int update_pressed(uint32_t *ids, uint32_t *count, uint32_t id,
		bool down) {
	uint32_t index = pressed_index(ids, *count, id);
	if (index < *count) {
		if (down) {
			return 0;
		}
		ids[index] = ids[--*count];
		return 1;
	}
	if (!down) {
		return 0;
	}
	if (*count == ANLAND_INPUT_PRESSED_MAX) {
		return -1;
	}
	ids[(*count)++] = id;
	return 1;
}

static bool emit_key(struct anland_output *output, uint32_t time,
		uint32_t key, bool down) {
	struct anland_backend *backend = output->backend;
	struct wlr_keyboard_key_event event = {
		.time_msec = time,
		.keycode = key,
		.update_state = true,
		.state = down ? WL_KEYBOARD_KEY_STATE_PRESSED :
			WL_KEYBOARD_KEY_STATE_RELEASED,
	};
	return labwc_anland_text_handle_key(backend->text,
		&backend->keyboard, &event);
}

static void release_key(struct anland_output *output, uint32_t time,
		uint32_t key) {
	if (emit_key(output, time, key, false)) {
		return;
	}
	struct anland_backend *backend = output->backend;
	labwc_anland_text_reset(backend->text);
	struct wlr_keyboard_key_event event = {
		.time_msec = time,
		.keycode = key,
		.update_state = true,
		.state = WL_KEYBOARD_KEY_STATE_RELEASED,
	};
	wlr_keyboard_notify_key(&backend->keyboard, &event);
}

static void emit_button(struct anland_output *output, uint32_t time,
		uint32_t button, bool down) {
	struct wlr_pointer_button_event event = {
		.pointer = &output->pointer,
		.time_msec = time,
		.button = button,
		.state = down ? WL_POINTER_BUTTON_STATE_PRESSED :
			WL_POINTER_BUTTON_STATE_RELEASED,
	};
	wl_signal_emit_mutable(&output->pointer.events.button, &event);
	emit_pointer_frame(output);
}

static pid_t focused_client_pid(struct server *server) {
	struct wlr_surface *surface = server->seat.seat ?
		server->seat.seat->keyboard_state.focused_surface : NULL;
	pid_t pid = 0;
	uid_t uid = 0;
	gid_t gid = 0;
	if (surface && surface->resource) {
		struct wl_client *client = wl_resource_get_client(surface->resource);
		if (client) {
			wl_client_get_credentials(client, &pid, &uid, &gid);
		}
	}
	return pid > 0 ? pid : getpid();
}

void labwc_anland_sync_scheduling(struct anland_backend *backend, bool force) {
	if (!backend || !backend->primary.device || backend->destroying) {
		return;
	}
	pid_t wanted = focused_client_pid(backend->server);
	if (!force && wanted == backend->active_scheduling_pid) {
		return;
	}
	if (!force && !backend->primary.session_lost &&
			anland_device_is_connected(backend->primary.device) &&
			backend->active_scheduling_pid > 0) {
		if (anland_device_scheduling(backend->primary.device,
				backend->active_scheduling_pid,
				ANLAND_DEVICE_SCHED_FLAG_SETTREE) != 0) {
			wlr_log(WLR_ERROR,
				"anland: failed to restore previous scheduling target");
			return;
		}
	}
	if (!backend->primary.session_lost &&
			anland_device_is_connected(backend->primary.device) &&
			anland_device_scheduling(backend->primary.device, wanted,
			ANLAND_DEVICE_SCHED_FLAG_SETTREE |
			ANLAND_DEVICE_SCHED_FLAG_ON) != 0) {
		backend->active_scheduling_pid = 0;
		wlr_log(WLR_ERROR, "anland: failed to promote focused process");
		return;
	}
	if (!backend->primary.session_lost &&
			anland_device_is_connected(backend->primary.device)) {
		backend->active_scheduling_pid = wanted;
	}
}

void labwc_anland_handle_focus_change(struct wl_listener *listener,
		void *data) {
	(void)data;
	struct anland_backend *backend =
		wl_container_of(listener, backend, focus_change);
	labwc_anland_sync_scheduling(backend, false);
}

void labwc_anland_reset_input(struct anland_output *output) {
	if (!output->announced) {
		return;
	}
	uint32_t time = labwc_anland_now_msec();
	while (output->key_count) {
		uint32_t id = output->pressed_keys[--output->key_count];
		release_key(output, time, id);
	}
	while (output->button_count) {
		uint32_t id = output->pressed_buttons[--output->button_count];
		emit_button(output, time, id, false);
	}
	bool touches = output->touch_count != 0;
	for (uint32_t slot = 0; slot < ANLAND_INPUT_PRESSED_MAX; ++slot) {
		if (!output->touches[slot].active) {
			continue;
		}
		struct wlr_touch_cancel_event event = {
			.touch = &output->touch,
			.time_msec = time,
			.touch_id = output->touches[slot].local_id,
		};
		wl_signal_emit_mutable(&output->touch.events.cancel, &event);
		output->touches[slot].active = false;
	}
	output->touch_count = 0;
	if (touches) {
		wl_signal_emit_mutable(&output->touch.events.frame,
			&output->touch);
	}
}

static bool handle_touch(struct anland_output *output,
		const anland_device_input_t *event, uint32_t time) {
	uint32_t id = (uint32_t)event->touch.pointer_id;
	struct anland_touch_point *point = NULL, *available = NULL;
	for (uint32_t i = 0; i < ANLAND_INPUT_PRESSED_MAX; ++i) {
		struct anland_touch_point *candidate = &output->touches[i];
		if (candidate->active && candidate->remote_id == id) {
			point = candidate;
			break;
		}
		if (!candidate->active && !available) {
			available = candidate;
		}
	}
	double x = normalized(event->touch.x, output->mode.width);
	double y = normalized(event->touch.y, output->mode.height);
	switch (event->touch.action) {
	case ANLAND_DEVICE_ACTION_DOWN: {
		if (point) {
			return true;
		}
		if (!available) {
			return false;
		}
		ptrdiff_t slot = available - output->touches;
		*available = (struct anland_touch_point){
			.active = true,
			.remote_id = id,
			.local_id = slot,
		};
		++output->touch_count;
		struct wlr_touch_down_event e = {
			.touch = &output->touch,
			.time_msec = time,
			.touch_id = available->local_id,
			.x = x,
			.y = y,
		};
		wl_signal_emit_mutable(&output->touch.events.down, &e);
		break;
	}
	case ANLAND_DEVICE_ACTION_MOVE: {
		if (!point) {
			return true;
		}
		struct wlr_touch_motion_event e = {
			.touch = &output->touch,
			.time_msec = time,
			.touch_id = point->local_id,
			.x = x,
			.y = y,
		};
		wl_signal_emit_mutable(&output->touch.events.motion, &e);
		break;
	}
	case ANLAND_DEVICE_ACTION_UP: {
		if (!point) {
			return true;
		}
		struct wlr_touch_up_event e = {
			.touch = &output->touch,
			.time_msec = time,
			.touch_id = point->local_id,
		};
		point->active = false;
		--output->touch_count;
		wl_signal_emit_mutable(&output->touch.events.up, &e);
		break;
	}
	}
	return true;
}

/* The public library owns partial socket reads, framing checks and deadlines.
 * This adapter owns the completed payload and its wlroots translation. */
static bool drain_input_payload(struct anland_output *output) {
	int rc = anland_device_read_input(output->device, output->input_payload,
		output->input_payload_size, 0);
	if (rc < 0) {
		labwc_anland_drop_session(output);
		return false;
	}
	if (rc <= 0) {
		return false;
	}
	struct anland_backend *backend = output->backend;
	output->input_payload[output->input_payload_size] = '\0';
	if (output->input_payload_type == ANLAND_DEVICE_IN_TEXT_INPUT) {
		if (!labwc_anland_text_submit(backend->text,
				output->input_payload,
				output->input_payload_size)) {
			wlr_log(WLR_DEBUG,
				"anland: text input not queued (%zu bytes)",
				output->input_payload_size);
		}
	} else {
		labwc_anland_set_clipboard_from_consumer(backend,
			output->input_payload, output->input_payload_size);
	}
	labwc_anland_clear_input_payload(output);
	return true;
}

static bool drain_input_fds(struct anland_output *output) {
	const anland_device_input_t event = output->input_resource;
	int fds[64], count = 0;
	if (event.resource.fdnum) {
		int rc = anland_device_read_fds(output->device, fds, 64, &count, 0);
		if (rc < 0) {
			labwc_anland_drop_session(output);
		}
		if (rc <= 0) {
			return false;
		}
	}
	output->input_resource = (anland_device_input_t){0};
	/* Services (camera/display) are not used by this backend. */
	for (int i = 0; i < count; ++i) {
		close(fds[i]);
	}
	return !output->session_lost;
}

static void handle_pointer_motion(struct anland_output *output,
		const anland_device_input_t *event, uint32_t time) {
	if (event->type == ANLAND_DEVICE_IN_POINTER_RELATIVE ||
			(output->backend->server->seat.current_constraint &&
			output->backend->server->seat.current_constraint->type ==
			WLR_POINTER_CONSTRAINT_V1_LOCKED)) {
		struct wlr_pointer_motion_event e = {
			.pointer = &output->pointer,
			.time_msec = time,
			.delta_x = event->pointer_motion.dx,
			.delta_y = event->pointer_motion.dy,
			.unaccel_dx = event->pointer_motion.dx,
			.unaccel_dy = event->pointer_motion.dy,
		};
		wl_signal_emit_mutable(&output->pointer.events.motion, &e);
	} else {
		struct wlr_pointer_motion_absolute_event e = {
			.pointer = &output->pointer,
			.time_msec = time,
			.x = normalized(event->pointer_motion.x,
				output->mode.width),
			.y = normalized(event->pointer_motion.y,
				output->mode.height),
		};
		wl_signal_emit_mutable(
			&output->pointer.events.motion_absolute, &e);
	}
	emit_pointer_frame(output);
}

int labwc_anland_handle_input(int fd, uint32_t mask, void *data) {
	(void)fd;
	struct anland_output *output = data;
	if (mask & (WL_EVENT_ERROR | WL_EVENT_HANGUP)) {
		goto lost;
	}
	if (output->session_lost) {
		return 0;
	}
	if (output->input_payload && !drain_input_payload(output)) {
		return 0;
	}
	if (output->input_resource.resource.fdnum && !drain_input_fds(output)) {
		return 0;
	}
	anland_device_input_t ev;
	int ret;
	while ((ret = anland_device_poll_input(output->device, &ev, 0)) > 0) {
		uint32_t time = labwc_anland_now_msec();
		switch (ev.type) {
		case ANLAND_DEVICE_IN_KEY: {
			if (!output->announced) {
				break;
			}
			uint32_t key = ev.key.keycode;
			if (ev.key.action == ANLAND_DEVICE_ACTION_DOWN) {
				if (update_pressed(output->pressed_keys,
						&output->key_count, key, true) < 0) {
					goto lost;
				}
				if (!emit_key(output, time, key, true)) {
					goto lost;
				}
			} else if (update_pressed(output->pressed_keys,
					&output->key_count, key, false) > 0) {
				release_key(output, time, key);
			}
			break;
		}
		case ANLAND_DEVICE_IN_PTR_MOTION:
		case ANLAND_DEVICE_IN_POINTER_RELATIVE:
			if (output->announced) {
				handle_pointer_motion(output, &ev, time);
			}
			break;
		case ANLAND_DEVICE_IN_PTR_BUTTON: {
			if (!output->announced) {
				break;
			}
			uint32_t button = ev.pointer_button.button;
			if (ev.pointer_button.pressed) {
				int changed = update_pressed(
					output->pressed_buttons,
					&output->button_count, button, true);
				if (changed < 0) {
					goto lost;
				}
				if (changed) {
					emit_button(output, time, button, true);
				}
			} else if (update_pressed(output->pressed_buttons,
					&output->button_count, button, false) >
					0) {
				emit_button(output, time, button, false);
			}
			break;
		}
		case ANLAND_DEVICE_IN_PTR_AXIS: {
			if (!output->announced) {
				break;
			}
			struct wlr_pointer_axis_event e = {
				.pointer = &output->pointer,
				.time_msec = time,
				.source = ANLAND_AXIS_SOURCE_WHEEL,
				.orientation = ev.pointer_axis.axis == 0 ?
					ANLAND_AXIS_VERTICAL :
					ANLAND_AXIS_HORIZONTAL,
#ifndef WLR_ANLAND_PRE_018
				.relative_direction =
					WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL,
#endif
				.delta = ev.pointer_axis.value,
				.delta_discrete = ev.pointer_axis.discrete *
					WLR_POINTER_AXIS_DISCRETE_STEP,
			};
			wl_signal_emit_mutable(&output->pointer.events.axis, &e);
			emit_pointer_frame(output);
			break;
		}
		case ANLAND_DEVICE_IN_TOUCH:
			if (output->announced &&
					!handle_touch(output, &ev, time)) {
				goto lost;
			}
			break;
		case ANLAND_DEVICE_IN_TOUCH_FRAME:
			if (output->announced) {
				wl_signal_emit_mutable(&output->touch.events.frame,
					&output->touch);
			}
			break;
		case ANLAND_DEVICE_IN_DISPLAY_REFRESH:
			labwc_anland_set_refresh(output, ev.display.refresh_mhz);
			break;
		case ANLAND_DEVICE_IN_CLIPBOARD:
		case ANLAND_DEVICE_IN_TEXT_INPUT: {
			size_t size = ev.type == ANLAND_DEVICE_IN_CLIPBOARD ?
				ev.clipboard.size : ev.text_input.size;
			if (size > ANLAND_INPUT_PAYLOAD_MAX || !size) {
				break;
			}
			output->input_payload = malloc(size + 1);
			if (!output->input_payload) {
				goto lost;
			}
			output->input_payload_size = size;
			output->input_payload_type = ev.type;
			if (!drain_input_payload(output)) {
				return 0;
			}
			break;
		}
		case ANLAND_DEVICE_IN_RESOURCE:
		case ANLAND_DEVICE_IN_RESOURCE_INVALID:
			if (ev.resource.fdnum > 64) {
				goto lost;
			}
			output->input_resource = ev;
			if (!drain_input_fds(output)) {
				return 0;
			}
			break;
		case ANLAND_DEVICE_IN_DISPLAY_EVENT:
			break;
		default:
			break;
		}
		if (!anland_device_is_connected(output->device)) {
			goto lost;
		}
	}
	if (ret >= 0) {
		return 0;
	}
lost:
	labwc_anland_drop_session(output);
	return 0;
}

struct wlr_output *labwc_anland_input_output(struct wlr_input_device *device) {
	switch (device->type) {
	case WLR_INPUT_DEVICE_POINTER: {
		struct wlr_pointer *pointer = wlr_pointer_from_input_device(device);
		if (pointer->impl != &labwc_private_pointer_impl) {
			return NULL;
		}
		struct anland_output *output =
			wl_container_of(pointer, output, pointer);
		return &output->base;
	}
	case WLR_INPUT_DEVICE_TOUCH: {
		struct wlr_touch *touch = wlr_touch_from_input_device(device);
		if (!labwc_anland_touch_is(touch)) {
			return NULL;
		}
		struct anland_output *output =
			wl_container_of(touch, output, touch);
		return &output->base;
	}
	default:
		return NULL;
	}
}

bool labwc_anland_touch_is(struct wlr_touch *touch) {
	return touch && touch->impl == &labwc_private_touch_impl;
}

#endif /* HAVE_ANLAND */
