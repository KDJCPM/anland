/*
 * Committed-text input for the Anland backend.
 *
 * The Android consumer can send Unicode text (from the on-screen keyboard).
 * Wayland has no compositor-side text injection API, so the text is delivered
 * through a temporary private keyboard whose keymap maps one keycode per
 * character, exactly like gamescope's local keyboard fallback.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef LABWC_ANLAND_TEXT_H
#define LABWC_ANLAND_TEXT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct wl_event_loop;
struct wlr_keyboard;
struct wlr_keyboard_key_event;
struct wlr_seat;

struct labwc_anland_text;

struct labwc_anland_text *labwc_anland_text_create(struct wl_event_loop *loop,
		struct wlr_seat *seat);
void labwc_anland_text_destroy(struct labwc_anland_text *text);

/* Cancel queued commits (focus change, grab, session loss). */
void labwc_anland_text_reset(struct labwc_anland_text *text);

/* Forward a hardware key event through the queue so ordering is preserved.
 * Returns true when the event was consumed (queued or delivered). */
bool labwc_anland_text_handle_key(struct labwc_anland_text *text,
		struct wlr_keyboard *keyboard,
		const struct wlr_keyboard_key_event *event);

/* Queue committed UTF-8 text for delivery to the focused surface. */
bool labwc_anland_text_submit(struct labwc_anland_text *text,
		const char *utf8, size_t length);

#endif /* LABWC_ANLAND_TEXT_H */
