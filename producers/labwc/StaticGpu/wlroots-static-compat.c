/*
 * wlroots stubs/compat helpers for the fully static labwc build.
 *
 * The static build compiles wlroots with the pixman renderer only and without
 * the DRM/libinput/session backends.  labwc nevertheless references a few
 * symbols from those feature areas (DRM lease manager, VT switching, backend
 * type checks); provide benign fallbacks so the same labwc source links
 * unchanged.  None of these are reachable in an Anland session.
 *
 * Android/Termux containers usually do not mount the POSIX shared-memory
 * filesystem that musl's shm_open() expects (/dev/shm).  wlroots calls
 * shm_open() for the XKB keymap (wlr_keyboard.c) and the linux-dmabuf feedback
 * table, so the old static binary failed with
 * "Failed to allocate shm file for keymap" and then crashed.  Override
 * shm_open()/shm_unlink() with a private file-backed implementation under the
 * runtime/tmp directory; the file is created with 0600, unlinked immediately
 * by the caller, and only reached through the returned fd.
 */
#define _GNU_SOURCE
#include <stdbool.h>
#include <stddef.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/drm.h>
#include <wlr/backend/session.h>
#include <wlr/types/wlr_drm_lease_v1.h>
#include <wlr/types/wlr_output.h>

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

bool wlr_output_is_drm(struct wlr_output *output) {
	(void)output;
	return false;
}

bool wlr_backend_is_drm(struct wlr_backend *backend) {
	(void)backend;
	return false;
}

bool wlr_session_change_vt(struct wlr_session *session, unsigned vt) {
	(void)session;
	(void)vt;
	return false;
}

struct wlr_drm_lease_v1_manager *wlr_drm_lease_v1_manager_create(
		struct wl_display *display, struct wlr_backend *backend) {
	(void)display;
	(void)backend;
	return NULL;
}

bool wlr_drm_lease_v1_manager_offer_output(
		struct wlr_drm_lease_v1_manager *manager, struct wlr_output *output) {
	(void)manager;
	(void)output;
	return false;
}

void wlr_drm_lease_v1_manager_withdraw_output(
		struct wlr_drm_lease_v1_manager *manager, struct wlr_output *output) {
	(void)manager;
	(void)output;
}

struct wlr_drm_lease_v1 *wlr_drm_lease_request_v1_grant(
		struct wlr_drm_lease_request_v1 *request) {
	(void)request;
	return NULL;
}

void wlr_drm_lease_request_v1_reject(
		struct wlr_drm_lease_request_v1 *request) {
	(void)request;
}

void wlr_drm_lease_v1_revoke(struct wlr_drm_lease_v1 *lease) {
	(void)lease;
}

/* ---- file-backed POSIX shm for environments without /dev/shm ------------ */

static const char *static_shm_dir(void) {
	const char *dir = getenv("TMPDIR");
	if (dir && *dir && access(dir, W_OK | X_OK) == 0) {
		return dir;
	}
	dir = getenv("XDG_RUNTIME_DIR");
	if (dir && *dir && access(dir, W_OK | X_OK) == 0) {
		return dir;
	}
	if (access("/tmp", W_OK | X_OK) == 0) {
		return "/tmp";
	}
	if (access("/data/local/tmp", W_OK | X_OK) == 0) {
		return "/data/local/tmp";
	}
	return ".";
}

static bool static_shm_path(const char *name, char *path, size_t cap) {
	if (!name) {
		errno = EINVAL;
		return false;
	}
	while (*name == '/') {
		name++;
	}
	if (!*name || strchr(name, '/')) {
		errno = EINVAL;
		return false;
	}
	int n = snprintf(path, cap, "%s/%s", static_shm_dir(), name);
	if (n < 0 || (size_t)n >= cap) {
		errno = ENAMETOOLONG;
		return false;
	}
	return true;
}

int shm_open(const char *name, int oflag, mode_t mode) {
	char path[PATH_MAX];
	if (!static_shm_path(name, path, sizeof(path))) {
		return -1;
	}
	return open(path, oflag | O_CLOEXEC | O_NOFOLLOW, mode);
}

int shm_unlink(const char *name) {
	char path[PATH_MAX];
	if (!static_shm_path(name, path, sizeof(path))) {
		return -1;
	}
	return unlink(path);
}
