/*
 * wlroots stubs for the fully static labwc build.
 *
 * The static build compiles wlroots with the pixman renderer only and without
 * the DRM/libinput/session backends.  labwc nevertheless references a few
 * symbols from those feature areas (DRM lease manager, VT switching, backend
 * type checks); provide benign fallbacks so the same labwc source links
 * unchanged.  None of these are reachable in an Anland session.
 */
#include <stdbool.h>
#include <stddef.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/drm.h>
#include <wlr/backend/session.h>
#include <wlr/types/wlr_drm_lease_v1.h>
#include <wlr/types/wlr_output.h>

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
