/*
 * obs-region-capture - green-frame region capture source for OBS Studio
 *
 * Copyright (C) 2026 obs-region-capture contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Design notes
 * ------------
 * - The source registers as an OBS_SOURCE_TYPE_INPUT with id
 *   "region_capture".
 * - Screen capture is delegated to private built-in "monitor_capture" child
 *   sources (the same pipeline as OBS's own Display Capture, including DXGI
 *   acceleration and cursor capture). A region that spans several monitors
 *   gets one child per monitor ("slot"); video_render() crops each child to
 *   its part of the region and blits the pieces into place, so the output is
 *   one seamless picture.
 * - The green selection overlay is a Qt window on top of the desktop, closed
 *   before capture resumes - the frame itself can therefore never appear in
 *   the output.
 * - All region coordinates are stored in virtual-desktop PHYSICAL pixels,
 *   the same coordinate space EnumDisplayMonitors() reports (OBS runs
 *   per-monitor DPI aware, so this matches the capture pipeline exactly).
 * - The properties panel of a source cannot host custom layouts (libobs
 *   renders every property on its own row), so all controls live in the Qt
 *   settings dialog opened from a single properties button.
 */

#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <obs-module.h>
#include <util/base.h>
#include <util/dstr.h>

#include "region-capture.h"

/* Module macros must come before any use of obs_module_text(). */
OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE(REGION_CAPTURE_MODULE, "en-US")

/* clang-format off */

#define TEXT_SOURCE_NAME        obs_module_text("RegionCapture")
#define TEXT_OPEN_SETTINGS      obs_module_text("OpenSettings")
#define TEXT_REGION_INFO        obs_module_text("RegionInfo")
#define TEXT_HOTKEY_SELECT      obs_module_text("Hotkey.SelectRegion")

/* clang-format on */

#define LOG_PREFIX "[region capture] "

/* How often (seconds) video_tick() re-checks the monitor layout so display
 * hot-plug moves monitors back into place without a settings change. */
#define RESCAN_INTERVAL 2.0f

/* ------------------------------------------------------------------------- */
/* Monitor enumeration                                                       */
/* ------------------------------------------------------------------------- */

struct mon_desc {
	int32_t x, y;
	uint32_t cx, cy;
	char monitor_id[256];
	bool primary;
};

struct mon_enum_ctx {
	struct mon_desc *out;
	int max;
	int count;
};

static BOOL CALLBACK mon_enum_cb(HMONITOR handle, HDC hdc, LPRECT rect, LPARAM param)
{
	struct mon_enum_ctx *ctx = (struct mon_enum_ctx *)param;
	struct mon_desc d;

	UNUSED_PARAMETER(hdc);

	if (ctx->count >= ctx->max)
		return FALSE;

	memset(&d, 0, sizeof(d));
	d.x = rect->left;
	d.y = rect->top;
	d.cx = (uint32_t)(rect->right - rect->left);
	d.cy = (uint32_t)(rect->bottom - rect->top);

	/* Capture the device interface path so it can be fed to the internal
	 * "monitor_capture" child source, which on OBS 30+ keys its capture by
	 * the "monitor_id" string setting (not by an integer index). Mirrors
	 * win-capture's own logic. */
	MONITORINFOEXA mi;
	mi.cbSize = sizeof(mi);
	if (GetMonitorInfoA(handle, (LPMONITORINFO)&mi)) {
		DISPLAY_DEVICEA device;

		device.cb = sizeof(device);
		if (EnumDisplayDevicesA(mi.szDevice, 0, &device, EDD_GET_DEVICE_INTERFACE_NAME))
			snprintf(d.monitor_id, sizeof(d.monitor_id), "%s", device.DeviceID);
		else
			snprintf(d.monitor_id, sizeof(d.monitor_id), "%s", mi.szDevice);

		d.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
	}

	if (d.monitor_id[0] == '\0')
		snprintf(d.monitor_id, sizeof(d.monitor_id), "display-%d", ctx->count);

	ctx->out[ctx->count++] = d;
	return TRUE;
}

static int enum_monitors(struct mon_desc *out, int max)
{
	struct mon_enum_ctx ctx;

	memset(&ctx, 0, sizeof(ctx));
	ctx.out = out;
	ctx.max = max;

	EnumDisplayMonitors(NULL, NULL, mon_enum_cb, (LPARAM)&ctx);
	return ctx.count;
}

static int primary_index(const struct mon_desc *mons, int n)
{
	for (int i = 0; i < n; i++)
		if (mons[i].primary)
			return i;
	return 0;
}

static bool rects_overlap(int32_t ax, int32_t ay, uint32_t aw, uint32_t ah, int32_t bx, int32_t by,
			  uint32_t bw, uint32_t bh)
{
	if (aw == 0 || ah == 0 || bw == 0 || bh == 0)
		return false;

	return (ax < bx + (int32_t)bw) && (bx < ax + (int32_t)aw) &&
	       (ay < by + (int32_t)bh) && (by < ay + (int32_t)ah);
}

/* --- Public helpers used by the Qt dialog -------------------------------- */

int region_capture_enum_monitors(struct region_monitor_info *out, int max)
{
	struct mon_desc mons[REGION_MAX_MONITORS];
	int n, cnt;

	if (!out || max <= 0)
		return 0;

	n = enum_monitors(mons, REGION_MAX_MONITORS);
	cnt = n < max ? n : max;

	for (int i = 0; i < cnt; i++) {
		out[i].index = i;
		out[i].x = mons[i].x;
		out[i].y = mons[i].y;
		out[i].cx = mons[i].cx;
		out[i].cy = mons[i].cy;
		out[i].primary = mons[i].primary;
	}

	return cnt;
}

bool region_capture_monitor_rect(int index, int32_t *x, int32_t *y, uint32_t *cx, uint32_t *cy,
				 bool *primary)
{
	struct mon_desc mons[REGION_MAX_MONITORS];
	int n = enum_monitors(mons, REGION_MAX_MONITORS);

	if (index < 0 || index >= n)
		return false;

	if (x)
		*x = mons[index].x;
	if (y)
		*y = mons[index].y;
	if (cx)
		*cx = mons[index].cx;
	if (cy)
		*cy = mons[index].cy;
	if (primary)
		*primary = mons[index].primary;

	return true;
}

void region_capture_default_region(int *monitor_index, int32_t *x, int32_t *y, uint32_t *width,
				   uint32_t *height)
{
	struct mon_desc mons[REGION_MAX_MONITORS];
	int n = enum_monitors(mons, REGION_MAX_MONITORS);
	int idx = primary_index(mons, n);

	if (n > 0) {
		if (monitor_index)
			*monitor_index = idx;
		if (x)
			*x = mons[idx].x;
		if (y)
			*y = mons[idx].y;
		if (width)
			*width = mons[idx].cx;
		if (height)
			*height = mons[idx].cy;
		return;
	}

	if (monitor_index)
		*monitor_index = 0;
	if (x)
		*x = 0;
	if (y)
		*y = 0;
	if (width)
		*width = 1280;
	if (height)
		*height = 720;
}

/* ------------------------------------------------------------------------- */
/* Capture monitors (one private monitor_capture per monitor)                   */
/* ------------------------------------------------------------------------- */

static void destroy_monitor(struct region_capture *rc, struct monitor_slot *slot)
{
	if (slot->source && slot->attached) {
		obs_source_remove_active_child(rc->source, slot->source);
		slot->attached = false;
	}

	if (slot->source) {
		obs_source_release(slot->source);
		slot->source = NULL;
	}

	if (slot->texrender) {
		obs_enter_graphics();
		gs_texrender_destroy(slot->texrender);
		obs_leave_graphics();
		slot->texrender = NULL;
	}

	slot->tex_w = slot->tex_h = 0;
	slot->monitor_id[0] = '\0';
}

static bool create_monitor(struct region_capture *rc, const struct mon_desc *desc)
{
	struct monitor_slot *slot;
	obs_data_t *settings;
	char name[64];

	if (rc->monitor_count >= REGION_MAX_MONITORS)
		return false;

	slot = &rc->monitors[rc->monitor_count];
	memset(slot, 0, sizeof(*slot));

	snprintf(slot->monitor_id, sizeof(slot->monitor_id), "%s", desc->monitor_id);
	slot->x = desc->x;
	slot->y = desc->y;
	slot->cx = desc->cx;
	slot->cy = desc->cy;

	settings = obs_data_create();
	/* OBS 30+ "monitor_capture" keys its capture by the "monitor_id"
	 * device-interface string; "method" 0 = METHOD_AUTO. */
	obs_data_set_string(settings, "monitor_id", slot->monitor_id);
	obs_data_set_bool(settings, "capture_cursor", rc->capture_cursor);
	obs_data_set_int(settings, "method", 0);

	snprintf(name, sizeof(name), "region_capture_internal_%d", rc->monitor_count);
	slot->source = obs_source_create_private("monitor_capture", name, settings);
	obs_data_release(settings);

	if (!slot->source) {
		blog(LOG_ERROR, LOG_PREFIX "failed to create capture source for monitor %s",
		     slot->monitor_id);
		slot->monitor_id[0] = '\0';
		return false;
	}

	/* obs_source_add_active_child() only takes effect while THIS source has
	 * show_refs > 0, so it can never work from create(). If the source is
	 * already on air we attach right away, otherwise region_show() does. */
	if (obs_source_showing(rc->source))
		slot->attached = obs_source_add_active_child(rc->source, slot->source);

	rc->monitor_count++;
	return true;
}

/* Makes the slot set match "the monitors the region currently overlaps".
 * Slots are only rebuilt when the monitor set actually changes: every
 * obs_source_update() on a monitor_capture child tears down its DXGI
 * duplicator (capture freezes ~1s), so a rebuild must stay rare. */
static void sync_monitors(struct region_capture *rc)
{
	struct mon_desc mons[REGION_MAX_MONITORS];
	char need[REGION_MAX_MONITORS][256];
	int need_n = 0;
	int n;
	bool same;

	n = enum_monitors(mons, REGION_MAX_MONITORS);

	for (int i = 0; i < n; i++) {
		if (rects_overlap(rc->x, rc->y, rc->width, rc->height, mons[i].x, mons[i].y, mons[i].cx,
				  mons[i].cy))
			snprintf(need[need_n++], sizeof(need[0]), "%s", mons[i].monitor_id);
	}

	same = (need_n == rc->monitor_count);
	for (int i = 0; i < need_n && same; i++) {
		bool found = false;

		for (int j = 0; j < rc->monitor_count; j++) {
			if (strcmp(rc->monitors[j].monitor_id, need[i]) == 0) {
				found = true;
				break;
			}
		}
		if (!found)
			same = false;
	}

	if (!same) {
		for (int i = 0; i < rc->monitor_count; i++)
			destroy_monitor(rc, &rc->monitors[i]);
		rc->monitor_count = 0;

		for (int i = 0; i < need_n; i++) {
			for (int j = 0; j < n; j++) {
				if (strcmp(mons[j].monitor_id, need[i]) == 0) {
					create_monitor(rc, &mons[j]);
					break;
				}
			}
		}

		blog(LOG_INFO, LOG_PREFIX "region covers %d monitor(s), %d capture slot(s)", need_n,
		     rc->monitor_count);
		return;
	}

	/* Same monitors - just refresh geometry (a display may have moved or
	 * been resized since the last scan). */
	for (int i = 0; i < rc->monitor_count; i++) {
		for (int j = 0; j < n; j++) {
			if (strcmp(rc->monitors[i].monitor_id, mons[j].monitor_id) == 0) {
				rc->monitors[i].x = mons[j].x;
				rc->monitors[i].y = mons[j].y;
				rc->monitors[i].cx = mons[j].cx;
				rc->monitors[i].cy = mons[j].cy;
				break;
			}
		}
	}
}

static void sync_monitor_cursor(struct region_capture *rc)
{
	for (int i = 0; i < rc->monitor_count; i++) {
		struct monitor_slot *slot = &rc->monitors[i];
		obs_data_t *settings;

		if (!slot->source)
			continue;

		settings = obs_data_create();
		obs_data_set_string(settings, "monitor_id", slot->monitor_id);
		obs_data_set_bool(settings, "capture_cursor", rc->capture_cursor);
		obs_data_set_int(settings, "method", 0);
		obs_source_update(slot->source, settings);
		obs_data_release(settings);
	}
}

/* ------------------------------------------------------------------------- */
/* Hotkey                                                                    */
/* ------------------------------------------------------------------------- */

static void ui_open_selector_task(void *param)
{
	region_capture_show_selector((struct region_capture *)param, true);
}

static void region_hotkey_cb(void *data, obs_hotkey_id id, obs_hotkey_t *hotkey, bool pressed)
{
	struct region_capture *rc = data;

	UNUSED_PARAMETER(id);
	UNUSED_PARAMETER(hotkey);

	if (!pressed)
		return;

	/* Hotkey callbacks run on an OBS thread - the Qt selector must be
	 * opened from the UI thread. */
	obs_queue_task(OBS_TASK_UI, ui_open_selector_task, rc, false);
}

/* ------------------------------------------------------------------------- */
/* State / settings                                                          */
/* ------------------------------------------------------------------------- */

/* Clamps a monitor index to the currently attached monitor count. */
static int clamp_monitor_index(int index)
{
	struct mon_desc mons[REGION_MAX_MONITORS];
	int n = enum_monitors(mons, REGION_MAX_MONITORS);

	if (n <= 0)
		return 0;
	if (index < 0)
		return 0;
	if (index >= n)
		return n - 1;
	return index;
}

static void region_defaults(obs_data_t *settings);

static void load_state_from_settings(struct region_capture *rc, obs_data_t *settings)
{
	long long v;

	/* Make sure every key exists so the reads below always see a value
	 * (libobs may hand us a settings object without our defaults). */
	region_defaults(settings);

	rc->monitor_index = clamp_monitor_index((int)obs_data_get_int(settings, "monitor"));

	v = obs_data_get_int(settings, "region_x");
	rc->x = (int32_t)(v < INT32_MIN ? INT32_MIN : (v > INT32_MAX ? INT32_MAX : v));
	v = obs_data_get_int(settings, "region_y");
	rc->y = (int32_t)(v < INT32_MIN ? INT32_MIN : (v > INT32_MAX ? INT32_MAX : v));
	v = obs_data_get_int(settings, "region_width");
	rc->width = (uint32_t)(v < 0 ? 0 : (v > INT32_MAX ? INT32_MAX : v));
	v = obs_data_get_int(settings, "region_height");
	rc->height = (uint32_t)(v < 0 ? 0 : (v > INT32_MAX ? INT32_MAX : v));

	rc->capture_cursor = obs_data_get_bool(settings, "capture_cursor");
	rc->sync_canvas = obs_data_get_bool(settings, "sync_canvas");
}

static void update_info_text(struct region_capture *rc, obs_data_t *settings)
{
	struct mon_desc mons[REGION_MAX_MONITORS];
	int n = enum_monitors(mons, REGION_MAX_MONITORS);
	char buf[512];
	int off = 0;

	off += snprintf(buf + off, sizeof(buf) - (size_t)off, "X=%ld  Y=%ld  W=%lu  H=%lu",
			(long)rc->x, (long)rc->y, (unsigned long)rc->width,
			(unsigned long)rc->height);

	if (n > 0 && rc->monitor_index < n) {
		off += snprintf(buf + off, sizeof(buf) - (size_t)off, "   |   %s %d (%lux%lu)",
				obs_module_text("Monitor"), rc->monitor_index + 1,
				(unsigned long)mons[rc->monitor_index].cx,
				(unsigned long)mons[rc->monitor_index].cy);
	}

	if (rc->monitor_count > 1)
		snprintf(buf + off, sizeof(buf) - (size_t)off, "   |   %d monitors", rc->monitor_count);

	obs_data_set_string(settings, "region_info", buf);
}

static void region_defaults(obs_data_t *settings)
{
	int idx;
	int32_t x, y;
	uint32_t w, h;

	/* Single source of truth for "the default preset", shared with the
	 * "restore default preset" button in the settings dialog. */
	region_capture_default_region(&idx, &x, &y, &w, &h);

	obs_data_set_default_int(settings, "monitor", idx);
	obs_data_set_default_int(settings, "region_x", x);
	obs_data_set_default_int(settings, "region_y", y);
	obs_data_set_default_int(settings, "region_width", (long long)w);
	obs_data_set_default_int(settings, "region_height", (long long)h);

	obs_data_set_default_bool(settings, "capture_cursor", true);

	/* Resize the canvas/output to the region so the recording is exactly the
	 * region (no black borders). See region-canvas.c. */
	obs_data_set_default_bool(settings, "sync_canvas", true);
}

/* ------------------------------------------------------------------------- */
/* obs_source_info callbacks                                                 */
/* ------------------------------------------------------------------------- */

static const char *region_getname(void *type_data)
{
	UNUSED_PARAMETER(type_data);
	return TEXT_SOURCE_NAME;
}

static void *region_create(obs_data_t *settings, obs_source_t *source)
{
	struct region_capture *rc;

	rc = bzalloc(sizeof(*rc));
	rc->source = source;
	rc->hotkey_id = OBS_INVALID_HOTKEY_ID;

	rc->hotkey_id = obs_hotkey_register_source(source, "RegionCapture.SelectRegion",
						   TEXT_HOTKEY_SELECT, region_hotkey_cb, rc);
	if (rc->hotkey_id == OBS_INVALID_HOTKEY_ID)
		blog(LOG_WARNING, LOG_PREFIX "failed to register hotkey");

	/* Initialize capture state immediately from the loaded settings:
	 * libobs does NOT fire the .update callback when a source is created
	 * from a scene collection, so create() is the only place that sees
	 * these values before the first frame is rendered. */
	load_state_from_settings(rc, settings);
	sync_monitors(rc);
	update_info_text(rc, settings);

	blog(LOG_INFO, LOG_PREFIX "created: monitor=%d region=(%ld,%ld %lux%lu) cursor=%d slots=%d",
	     rc->monitor_index, (long)rc->x, (long)rc->y, (unsigned long)rc->width,
	     (unsigned long)rc->height, (int)rc->capture_cursor, rc->monitor_count);

	return rc;
}

static void region_destroy(void *data)
{
	struct region_capture *rc = data;

	/* The settings dialog edits this struct through a plain pointer, so it
	 * must not outlive it. This runs on OBS's destruction task thread; the
	 * helper only raises a flag and asks the UI thread to close the window
	 * (see region_capture_close_settings). */
	region_capture_close_settings();

	for (int i = 0; i < rc->monitor_count; i++)
		destroy_monitor(rc, &rc->monitors[i]);
	rc->monitor_count = 0;

	bfree(rc);
}

static uint32_t region_get_width(void *data)
{
	struct region_capture *rc = data;
	return rc->width;
}

static uint32_t region_get_height(void *data)
{
	struct region_capture *rc = data;
	return rc->height;
}

static void region_update(void *data, obs_data_t *settings)
{
	struct region_capture *rc = data;
	bool cursor_changed;

	cursor_changed = (rc->capture_cursor != obs_data_get_bool(settings, "capture_cursor"));

	load_state_from_settings(rc, settings);
	sync_monitors(rc);
	if (cursor_changed)
		sync_monitor_cursor(rc);

	update_info_text(rc, settings);

	blog(LOG_INFO, LOG_PREFIX "updated: monitor=%d region=(%ld,%ld %lux%lu) cursor=%d monitors=%d",
	     rc->monitor_index, (long)rc->x, (long)rc->y, (unsigned long)rc->width,
	     (unsigned long)rc->height, (int)rc->capture_cursor, rc->monitor_count);
}

static void region_show(void *data)
{
	struct region_capture *rc = data;

	/* On air: attaching the children here makes their tick run so the
	 * duplicators actually capture. */
	for (int i = 0; i < rc->monitor_count; i++) {
		struct monitor_slot *slot = &rc->monitors[i];

		if (slot->source && !slot->attached)
			slot->attached = obs_source_add_active_child(rc->source, slot->source);
	}
}

static void region_hide(void *data)
{
	struct region_capture *rc = data;

	for (int i = 0; i < rc->monitor_count; i++) {
		struct monitor_slot *slot = &rc->monitors[i];

		if (slot->source && slot->attached) {
			obs_source_remove_active_child(rc->source, slot->source);
			slot->attached = false;
		}
	}
}

static void region_video_tick(void *data, float seconds)
{
	struct region_capture *rc = data;

	/* Cheap rescan so display hot-plug/resize is picked up without a
	 * settings change (sync_monitors() is idempotent and only rebuilds monitors
	 * when the monitor set itself changed). */
	rc->rescan_accum += seconds;
	if (rc->rescan_accum >= RESCAN_INTERVAL) {
		rc->rescan_accum = 0.0f;
		sync_monitors(rc);
	}
}

static void region_video_render(void *data, gs_effect_t *effect)
{
	struct region_capture *rc = data;
	gs_effect_t *default_effect;

	UNUSED_PARAMETER(effect);

	if (rc->selecting)
		return; /* green-frame overlay open: capture is paused */
	if (rc->width == 0 || rc->height == 0 || rc->monitor_count == 0)
		return;

	default_effect = obs_get_base_effect(OBS_EFFECT_DEFAULT);

	for (int i = 0; i < rc->monitor_count; i++) {
		struct monitor_slot *slot = &rc->monitors[i];
		gs_texture_t *tex;
		uint32_t sw, sh, iw, ih;
		int32_t ix, iy, ix2, iy2, ox, oy;

		if (!slot->source)
			continue;

		sw = obs_source_get_width(slot->source);
		sh = obs_source_get_height(slot->source);
		if (sw == 0 || sh == 0)
			continue;

		/* Intersection of the selected region and this monitor,
		 * in virtual-desktop coordinates. */
		ix = rc->x > slot->x ? rc->x : slot->x;
		iy = rc->y > slot->y ? rc->y : slot->y;
		ix2 = (rc->x + (int32_t)rc->width) < (slot->x + (int32_t)slot->cx)
			      ? (rc->x + (int32_t)rc->width)
			      : (slot->x + (int32_t)slot->cx);
		iy2 = (rc->y + (int32_t)rc->height) < (slot->y + (int32_t)slot->cy)
			      ? (rc->y + (int32_t)rc->height)
			      : (slot->y + (int32_t)slot->cy);
		if (ix2 <= ix || iy2 <= iy)
			continue;

		iw = (uint32_t)(ix2 - ix);
		ih = (uint32_t)(iy2 - iy);

		/* Crop offset inside the captured monitor. */
		ox = ix - slot->x;
		oy = iy - slot->y;
		if (ox < 0)
			ox = 0;
		if (oy < 0)
			oy = 0;
		if ((uint32_t)ox >= sw || (uint32_t)oy >= sh)
			continue;
		if ((uint32_t)ox + iw > sw)
			iw = sw - (uint32_t)ox;
		if ((uint32_t)oy + ih > sh)
			ih = sh - (uint32_t)oy;
		if (iw == 0 || ih == 0)
			continue;

		if (!slot->texrender || slot->tex_w != iw || slot->tex_h != ih) {
			if (slot->texrender) {
				gs_texrender_destroy(slot->texrender);
				slot->texrender = NULL;
			}
			slot->texrender = gs_texrender_create(GS_RGBA, GS_ZS_NONE);
			if (!slot->texrender)
				continue;
			slot->tex_w = iw;
			slot->tex_h = ih;
		}

		gs_texrender_reset(slot->texrender);
		if (!gs_texrender_begin(slot->texrender, iw, ih))
			continue;

		/* Shifted projection = crop: only this monitor's share of the
		 * region is rasterized into the slot's texture. */
		gs_ortho((float)ox, (float)(ox + (int32_t)iw), (float)oy, (float)(oy + (int32_t)ih),
			 -100.0f, 100.0f);
		obs_source_video_render(slot->source);

		gs_texrender_end(slot->texrender);

		tex = gs_texrender_get_texture(slot->texrender);
		if (!tex)
			continue;

		/* Place the piece at its position inside the region. */
		while (gs_effect_loop(default_effect, "Draw"))
			obs_source_draw(tex, ix - rc->x, iy - rc->y, iw, ih, false);
	}
}

static void region_save(void *data, obs_data_t *settings)
{
	struct region_capture *rc = data;
	obs_data_array_t *array = obs_hotkey_save(rc->hotkey_id);

	obs_data_set_array(settings, "hotkey_select_region", array);
	obs_data_array_release(array);
}

static void region_load(void *data, obs_data_t *settings)
{
	struct region_capture *rc = data;
	obs_data_array_t *array = obs_data_get_array(settings, "hotkey_select_region");

	obs_hotkey_load(rc->hotkey_id, array);
	obs_data_array_release(array);
}

/* ------------------------------------------------------------------------- */
/* Properties                                                                */
/* ------------------------------------------------------------------------- */

static bool btn_settings_cb(obs_properties_t *props, obs_property_t *property, void *data)
{
	struct region_capture *rc = data;

	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(property);

	/* Properties button callbacks run on the UI thread. */
	region_capture_open_settings(rc);
	return true; /* refresh the info text */
}

static obs_properties_t *region_get_properties(void *data)
{
	struct region_capture *rc = data;
	obs_properties_t *props = obs_properties_create();

	/* libobs lays every property out on its own row and offers no way for
	 * a plugin to build a custom layout, so the whole UI (buttons,
	 * monitor, width/height, X/Y) lives in the Qt settings dialog. */
	obs_properties_add_button2(props, "btn_settings", TEXT_OPEN_SETTINGS, btn_settings_cb, rc);
	obs_properties_add_text(props, "region_info", TEXT_REGION_INFO, OBS_TEXT_INFO);

	/* Double-clicking the source (or adding it) opens this properties
	 * window; swap it for our own dialog right away so the user never has
	 * to press the button. */
	region_capture_request_auto_open(rc);

	return props;
}

/* ------------------------------------------------------------------------- */
/* Selection / settings application (called from the Qt UI thread)           */
/* ------------------------------------------------------------------------- */

/* Pushes rc's current state into the source's own settings. The properties
 * dialog holds the very same obs_data_t (obs_source_get_settings() is a
 * reference, not a copy), so writing here keeps the OBS UI in sync and the
 * scene collection saves the new values. */
static void persist_state(struct region_capture *rc)
{
	obs_data_t *settings = obs_source_get_settings(rc->source);

	obs_data_set_int(settings, "monitor", rc->monitor_index);
	obs_data_set_int(settings, "region_x", rc->x);
	obs_data_set_int(settings, "region_y", rc->y);
	obs_data_set_int(settings, "region_width", (long long)rc->width);
	obs_data_set_int(settings, "region_height", (long long)rc->height);
	obs_data_set_bool(settings, "capture_cursor", rc->capture_cursor);
	obs_data_set_bool(settings, "sync_canvas", rc->sync_canvas);

	obs_source_update(rc->source, settings);
	obs_data_release(settings);

	obs_source_update_properties(rc->source);
}

void region_capture_apply_selection(struct region_capture *rc, int32_t x, int32_t y, uint32_t width,
				    uint32_t height)
{
	struct mon_desc mons[REGION_MAX_MONITORS];
	int n;

	if (!rc || !rc->source)
		return;

	if (width < REGION_MIN_SIZE)
		width = REGION_MIN_SIZE;
	if (height < REGION_MIN_SIZE)
		height = REGION_MIN_SIZE;

	/* A selection may legitimately span several monitors, so the only
	 * clamp applied here is to the virtual desktop as a whole. */
	n = enum_monitors(mons, REGION_MAX_MONITORS);
	if (n > 0) {
		int32_t left = mons[0].x, top = mons[0].y;
		int32_t right = mons[0].x + (int32_t)mons[0].cx;
		int32_t bottom = mons[0].y + (int32_t)mons[0].cy;

		for (int i = 1; i < n; i++) {
			if (mons[i].x < left)
				left = mons[i].x;
			if (mons[i].y < top)
				top = mons[i].y;
			if (mons[i].x + (int32_t)mons[i].cx > right)
				right = mons[i].x + (int32_t)mons[i].cx;
			if (mons[i].y + (int32_t)mons[i].cy > bottom)
				bottom = mons[i].y + (int32_t)mons[i].cy;
		}

		if (x < left)
			x = left;
		if (y < top)
			y = top;
		if (x > right - REGION_MIN_SIZE)
			x = right - REGION_MIN_SIZE;
		if (y > bottom - REGION_MIN_SIZE)
			y = bottom - REGION_MIN_SIZE;
		if (x + (int32_t)width > right)
			width = (uint32_t)(right - x);
		if (y + (int32_t)height > bottom)
			height = (uint32_t)(bottom - y);
	}

	rc->x = x;
	rc->y = y;
	rc->width = width;
	rc->height = height;

	/* Anchor monitor = the one containing the region centre. */
	for (int i = 0; i < n; i++) {
		int32_t cx = x + (int32_t)(width / 2);
		int32_t cy = y + (int32_t)(height / 2);

		if (cx >= mons[i].x && cx < mons[i].x + (int32_t)mons[i].cx && cy >= mons[i].y &&
		    cy < mons[i].y + (int32_t)mons[i].cy) {
			rc->monitor_index = i;
			break;
		}
	}

	persist_state(rc);

	/* The canvas/transform fix-up has to happen AFTER persist_state():
	 * obs_source_update() re-enters region_update() (deferred to the next
	 * video tick) and the scene item normalisation must not race with it. */
	if (region_canvas_sync_to_region(rc))
		blog(LOG_INFO, LOG_PREFIX "canvas synced to the confirmed region");

	/* Confirming the green frame is a discrete, deliberate action, so the
	 * scene collection is written to disk in the same breath - otherwise
	 * libobs would only re-serialise it on exit. */
	region_canvas_save_project();

	blog(LOG_INFO, LOG_PREFIX "region applied: anchor=%d (%ld,%ld %lux%lu)", rc->monitor_index,
	     (long)rc->x, (long)rc->y, (unsigned long)rc->width, (unsigned long)rc->height);
}

void region_capture_apply_settings(struct region_capture *rc, int monitor_index, int32_t x, int32_t y,
				   uint32_t width, uint32_t height, bool capture_cursor,
				   bool sync_canvas)
{
	if (!rc || !rc->source)
		return;

	rc->monitor_index = clamp_monitor_index(monitor_index);
	rc->x = x;
	rc->y = y;
	rc->width = width < REGION_MIN_SIZE ? REGION_MIN_SIZE : width;
	rc->height = height < REGION_MIN_SIZE ? REGION_MIN_SIZE : height;
	rc->capture_cursor = capture_cursor;
	rc->sync_canvas = sync_canvas;

	persist_state(rc);
	region_canvas_sync_to_region(rc);

	/* Every edit the dialog commits (spin boxes are debounced, the buttons
	 * are discrete) is written to the scene collection immediately - the
	 * user never has to press anything for the change to survive. */
	region_canvas_save_project();
}

/* ------------------------------------------------------------------------- */
/* Module registration                                                       */
/* ------------------------------------------------------------------------- */

struct obs_source_info region_capture_info = {
	.id = REGION_CAPTURE_SOURCE_ID,
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_DO_NOT_DUPLICATE |
			OBS_SOURCE_SRGB,
	.get_name = region_getname,
	.create = region_create,
	.destroy = region_destroy,
	.get_width = region_get_width,
	.get_height = region_get_height,
	.get_defaults = region_defaults,
	.get_properties = region_get_properties,
	.update = region_update,
	.video_tick = region_video_tick,
	.video_render = region_video_render,
	.show = region_show,
	.hide = region_hide,
	.save = region_save,
	.load = region_load,
	.icon_type = OBS_ICON_TYPE_DESKTOP_CAPTURE,
};

bool obs_module_load(void)
{
	blog(LOG_INFO, LOG_PREFIX "plugin loading (linked against libobs %d.%d.%d)",
	     LIBOBS_API_MAJOR_VER, LIBOBS_API_MINOR_VER, LIBOBS_API_PATCH_VER);
	obs_register_source(&region_capture_info);
	blog(LOG_INFO, LOG_PREFIX "source \"" REGION_CAPTURE_SOURCE_ID "\" registered");
	return true;
}

void obs_module_unload(void)
{
	blog(LOG_INFO, LOG_PREFIX "plugin unloaded");
}
