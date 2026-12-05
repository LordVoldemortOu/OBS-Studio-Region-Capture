/*
 * obs-region-capture - green-frame region capture source for OBS Studio
 *
 * Copyright (C) 2026 obs-region-capture contributors
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program. If not, see <https://www.gnu.org/licenses/>.
 */

#pragma once

#include <obs.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define REGION_CAPTURE_SOURCE_ID "region_capture"
#define REGION_CAPTURE_MODULE "obs-region-capture"

/* Upper bound for the number of monitors captured at the same time. */
#define REGION_MAX_MONITORS 16

/* Smallest selectable region, in physical pixels. */
#define REGION_MIN_SIZE 8

/* One captured monitor: a private built-in "monitor_capture" source plus a
 * texture renderer used to crop it. A region that spans several monitors
 * gets one slot per monitor; render() crops each of them to its part of the
 * region and blits the pieces into place, so the result is a single,
 * seamless picture. */
struct monitor_slot {
	obs_source_t *source;
	gs_texrender_t *texrender;
	uint32_t tex_w, tex_h;

	/* Device interface path (EnumDisplayDevicesA with
	 * EDD_GET_DEVICE_INTERFACE_NAME), fed to "monitor_capture" as its
	 * "monitor_id" string setting. Also serves as the slot identity. */
	char monitor_id[256];

	/* Monitor rectangle in virtual-desktop PHYSICAL pixels. */
	int32_t x, y;
	uint32_t cx, cy;

	/* True while this slot is attached as an active child of the
	 * region source (see region_show/region_hide). */
	bool attached;
};

struct region_capture {
	obs_source_t *source;

	struct monitor_slot monitors[REGION_MAX_MONITORS];
	int monitor_count;

	/* Anchor monitor: the one containing the region centre. Drives the
	 * monitor dropdown and the "reset to full monitor" preset. */
	int monitor_index;

	/* Selected region in virtual-desktop PHYSICAL pixels (the same
	 * coordinate space EnumDisplayMonitors() reports). It may span
	 * multiple monitors. */
	int32_t x, y;
	uint32_t width, height;

	bool capture_cursor;

	/* Keep OBS's canvas and output resolution in sync with the region size,
	 * so the recorded video is exactly the region instead of the region
	 * sitting inside a larger (black-filled) canvas. Default: on. */
	bool sync_canvas;

	/* True while the fullscreen green-frame overlay is open.
	 * video_render() draws nothing in this state so the overlay can
	 * never appear in a recording. */
	bool selecting;

	/* Accumulator for the periodic monitor rescan in video_tick(). */
	float rescan_accum;

	obs_hotkey_id hotkey_id;
};

/* Info about one monitor, exposed for the Qt settings dialog. */
struct region_monitor_info {
	int index;
	int32_t x, y;
	uint32_t cx, cy;
	bool primary;
};

/* ---------------------------------------------------------------------------
 * Bridge to the Qt UI (region-selector.cpp / region-settings-dialog.cpp).
 * All of these must be called from the UI thread.
 * ------------------------------------------------------------------------- */

/**
 * Enumerates monitors in EnumDisplayMonitors() order.
 * @return number of entries written (0 on failure).
 */
int region_capture_enum_monitors(struct region_monitor_info *out, int max);

/**
 * Reads a single monitor's geometry (physical px, virtual desktop).
 * @return false when the index is out of range.
 */
bool region_capture_monitor_rect(int index, int32_t *x, int32_t *y, uint32_t *cx, uint32_t *cy,
				 bool *primary);

/**
 * Reports the built-in preset: the primary monitor's full extent. This is the
 * same region a brand new source starts with (see get_defaults()), so the
 * "restore default preset" button in the settings dialog can never drift away
 * from the actual default. Any out parameter may be NULL.
 */
void region_capture_default_region(int *monitor_index, int32_t *x, int32_t *y, uint32_t *width,
				   uint32_t *height);

/**
 * Opens the fullscreen green-frame overlay.
 *
 * Confirm with a left double-click, cancel with the right mouse button.
 *
 * @param rc            plugin instance
 * @param keep_current  true  -> preselect the currently saved region so it
 *                             can be adjusted ("选择区域")
 *                      false -> start with an empty selection ("重新选择")
 * @return true if the user confirmed a region (settings were updated).
 */
bool region_capture_show_selector(struct region_capture *rc, bool keep_current);

/**
 * Applies a confirmed selection (called by the selector on the UI thread).
 * Coordinates are virtual-desktop physical pixels and may span several
 * monitors; the anchor monitor is derived from the region centre.
 */
void region_capture_apply_selection(struct region_capture *rc, int32_t x, int32_t y, uint32_t width,
				    uint32_t height);

/**
 * Writes a complete region/monitor/cursor state into the source's own
 * settings and pushes it live (used by the Qt settings dialog).
 */
void region_capture_apply_settings(struct region_capture *rc, int monitor_index, int32_t x, int32_t y,
				   uint32_t width, uint32_t height, bool capture_cursor,
				   bool sync_canvas);

/**
 * Opens the custom Qt settings dialog (region-settings-dialog.cpp).
 * Must be called from the UI thread.
 */
void region_capture_open_settings(struct region_capture *rc);

/**
 * Called from get_properties(): when OBS is opening this source's properties
 * window (double-click, "Properties", or right after adding the source), the
 * window is hidden and the custom settings dialog is shown instead.
 */
void region_capture_request_auto_open(struct region_capture *rc);

/**
 * Closes the custom settings dialog, if one is open.
 *
 * Must be called before the struct region_capture this dialog edits goes
 * away (see region_destroy): the dialog holds that pointer directly. The call
 * hops onto the UI thread, so it is safe from the destruction task thread.
 */
void region_capture_close_settings(void);

/**
 * Resizes the OBS canvas + output resolution to the current region so the
 * recording is the region itself (no black borders). Does nothing when the
 * "sync canvas" option is off or the size already matches.
 *
 * @return true when the canvas was actually changed.
 */
bool region_canvas_sync_to_region(struct region_capture *rc);

/**
 * Writes the current scene collection to disk immediately
 * (obs_frontend_save() -> OBSBasic::SaveProject()).
 *
 * libobs only keeps the source settings in memory: the scene collection is
 * re-serialised on exit or when the user saves it by hand. A region change
 * that is not followed by a save therefore survives the session but not a
 * crash, so every committed edit goes through here.
 */
void region_canvas_save_project(void);

#ifdef __cplusplus
}
#endif
