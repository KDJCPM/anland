/*
 * Minimal libinput header shim for the Termux-native labwc build.
 *
 * Termux has no libinput package (wlroots is built without the libinput
 * backend), and labwc-termux.patch compiles out every libinput call.  The
 * configuration parser still references libinput's enum constants, so provide
 * the type names and values it needs without linking libinput.
 */
#ifndef LIBINPUT_H
#define LIBINPUT_H

struct libinput;
struct libinput_device;
struct libinput_device_group;

enum libinput_config_tap_state {
	LIBINPUT_CONFIG_TAP_DISABLED = 0,
	LIBINPUT_CONFIG_TAP_ENABLED = 1,
};

enum libinput_config_tap_button_map {
	LIBINPUT_CONFIG_TAP_MAP_LRM = 0,
	LIBINPUT_CONFIG_TAP_MAP_LMR = 1,
};

enum libinput_config_drag_state {
	LIBINPUT_CONFIG_DRAG_DISABLED = 0,
	LIBINPUT_CONFIG_DRAG_ENABLED = 1,
};

enum libinput_config_drag_lock_state {
	LIBINPUT_CONFIG_DRAG_LOCK_DISABLED = 0,
	LIBINPUT_CONFIG_DRAG_LOCK_ENABLED = 1,
};

enum libinput_config_accel_profile {
	LIBINPUT_CONFIG_ACCEL_PROFILE_NONE = 0,
	LIBINPUT_CONFIG_ACCEL_PROFILE_FLAT = 1,
	LIBINPUT_CONFIG_ACCEL_PROFILE_ADAPTIVE = 2,
};

enum libinput_config_click_method {
	LIBINPUT_CONFIG_CLICK_METHOD_NONE = 0,
	LIBINPUT_CONFIG_CLICK_METHOD_BUTTON_AREAS = 1,
	LIBINPUT_CONFIG_CLICK_METHOD_CLICKFINGER = 2,
};

enum libinput_config_middle_emulation_state {
	LIBINPUT_CONFIG_MIDDLE_EMULATION_DISABLED = 0,
	LIBINPUT_CONFIG_MIDDLE_EMULATION_ENABLED = 1,
};

enum libinput_config_dwt_state {
	LIBINPUT_CONFIG_DWT_DISABLED = 0,
	LIBINPUT_CONFIG_DWT_ENABLED = 1,
};

enum libinput_config_send_events_mode {
	LIBINPUT_CONFIG_SEND_EVENTS_ENABLED = 0,
	LIBINPUT_CONFIG_SEND_EVENTS_DISABLED = 1,
	LIBINPUT_CONFIG_SEND_EVENTS_DISABLED_ON_EXTERNAL_MOUSE = 2,
};

#endif /* LIBINPUT_H */
