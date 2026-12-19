/*
 * Anland backend for labwc.
 *
 * The Anland display protocol lets a Linux compositor render a desktop into
 * consumer-owned dmabufs that an Android app presents.  This backend exposes
 * the Anland display as a regular wlroots backend (one output plus
 * keyboard/pointer/touch input) so labwc does not need a DRM master and runs
 * inside a container on top of the Android GPU stack.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#ifndef LABWC_ANLAND_H
#define LABWC_ANLAND_H

#include <stdbool.h>

struct server;
struct wlr_backend;
struct wlr_output;
struct wlr_swapchain;

#ifdef HAVE_ANLAND

/* Create the Anland backend inside `server`.  `socket_path` is
 * $ANLAND_SOCKET (the daemon socket).  Returns NULL when the daemon
 * connection could not be established. */
struct wlr_backend *labwc_anland_backend_create(struct server *server,
		const char *socket_path);

/* True when the output was created by this backend. */
bool labwc_anland_output_is(struct wlr_output *output);

/* The consumer-backed external swapchain of an Anland output, or NULL.  The
 * scene renderer must render into these buffers instead of allocating its
 * own. */
struct wlr_swapchain *labwc_anland_output_swapchain(struct wlr_output *output);

#else /* !HAVE_ANLAND */

static inline struct wlr_backend *labwc_anland_backend_create(
		struct server *server, const char *socket_path) {
	(void)server;
	(void)socket_path;
	return NULL;
}

static inline bool labwc_anland_output_is(struct wlr_output *output) {
	(void)output;
	return false;
}

static inline struct wlr_swapchain *labwc_anland_output_swapchain(
		struct wlr_output *output) {
	(void)output;
	return NULL;
}

#endif /* HAVE_ANLAND */

#endif /* LABWC_ANLAND_H */
