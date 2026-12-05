/*
 * obs-region-capture - keep the OBS canvas/output resolution in sync with the
 *                      selected region.
 *
 * Copyright (C) 2026 obs-region-capture contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Why this exists
 * ---------------
 * A source only occupies part of the OBS canvas. With a 4K canvas and a
 * 1720x980 region the recording would be 4K with the region sitting in it and
 * the rest filled with black. Users of a region-capture tool expect the
 * recording to *be* the region, so we offer (default on, can be turned off)
 * to resize the canvas and the output resolution to the region size.
 *
 * How it is done
 * --------------
 * The profile configuration returned by obs_frontend_get_profile_config() is
 * the very same object the frontend keeps as its activeConfiguration, and
 * obs_frontend_reset_video() re-reads BaseCX/BaseCY/OutputCX/OutputCY from it
 * and re-initialises the video pipeline (OBSBasic::ResetVideo()), including
 * ResizePreview() and the CanvasResized/OutputResized signals.
 *
 * The frontend API is resolved with GetProcAddress() at runtime: a normal OBS
 * installation ships obs-frontend-api.dll but no import library, and this
 * keeps the plugin independent of a specific OBS build.
 *
 * Safety notes
 * ------------
 * - obs_reset_video() only re-creates the graphics context when there is none
 *   (libobs/obs.c) and is refused while an output is active, so existing
 *   gs_texrender_t/duplicator objects stay valid.
 * - Scene items that use this source are normalised to fill the canvas
 *   (position 0,0 / scale 1,1 / top-left / no bounds). Without that the item
 *   could sit outside the newly shrunk canvas and the output would be black.
 *   **That normalisation must happen AFTER the video reset** - see the long
 *   comment on normalize_scene_items().
 * - Everything here must run on the UI thread.
 */

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <string.h>

#include <obs-module.h>
#include <util/base.h>
#include <util/config-file.h>

#include "region-capture.h"

#define LOG_PREFIX "[region capture] "

/* ------------------------------------------------------------------------- */
/* Frontend API, resolved at runtime                                         */
/* ------------------------------------------------------------------------- */

typedef config_t *(*fn_get_profile_config)(void);
typedef void (*fn_reset_video)(void);
typedef obs_source_t *(*fn_get_current_scene)(void);
typedef void (*fn_save_project)(void);

static fn_get_profile_config p_get_profile_config;
static fn_reset_video p_reset_video;
static fn_get_current_scene p_get_current_scene;
static fn_save_project p_save_project;
static bool api_resolved;

static void resolve_frontend_api(void)
{
	HMODULE mod;

	if (api_resolved)
		return;
	api_resolved = true;

	mod = GetModuleHandleA("obs-frontend-api.dll");
	if (!mod)
		mod = LoadLibraryA("obs-frontend-api.dll");
	if (!mod) {
		blog(LOG_WARNING, LOG_PREFIX "obs-frontend-api.dll not loaded; canvas sync disabled");
		return;
	}

	/* GetProcAddress twice: the first form keeps MSVC quiet about casting a
	 * function pointer through void*, the second is the portable spelling. */
	p_get_profile_config = (fn_get_profile_config)GetProcAddress(mod, "obs_frontend_get_profile_config");
	p_reset_video = (fn_reset_video)GetProcAddress(mod, "obs_frontend_reset_video");
	p_get_current_scene = (fn_get_current_scene)GetProcAddress(mod, "obs_frontend_get_current_scene");
	p_save_project = (fn_save_project)GetProcAddress(mod, "obs_frontend_save");

	if (!p_get_profile_config || !p_reset_video)
		blog(LOG_WARNING, LOG_PREFIX "frontend API incomplete; canvas sync disabled");
}

/* Writes the scene collection to disk right away.
 *
 * libobs keeps source settings in memory only - the collection is
 * re-serialised when something explicitly saves it, on scene-collection
 * switch, or on exit. Applying a region therefore used to survive the
 * session but not an OBS crash, and the user only saw the values again
 * after re-opening the dialog. Saving after every committed edit makes the
 * change durable the moment it is confirmed. */
void region_canvas_save_project(void)
{
	resolve_frontend_api();
	if (p_save_project)
		p_save_project();
}

/* ------------------------------------------------------------------------- */
/* Scene item normalisation                                                  */
/* ------------------------------------------------------------------------- */

/* obs_reset_video() aligns the *output* resolution before it builds the video
 * pipeline (libobs/obs.c:1542): width to a multiple of 4, height to a
 * multiple of 2. The base (canvas) resolution is left alone. We have to
 * predict that, otherwise obs_get_video_info() can never report back the
 * numbers we just asked for, the "already the right size" shortcut never
 * matches, and every single call tears the video pipeline down again for
 * nothing - each of those resets blanks the preview and re-fits it. */
#define ALIGN_OUT_W(v) ((v) & 0xFFFFFFFCu)
#define ALIGN_OUT_H(v) ((v) & 0xFFFFFFFEu)

/* Context for fix_item_cb: the source to look for plus the phase tag that
 * ends up in the log line, so a "1:1" that was measured at the WRONG canvas
 * size can never be mistaken for a correct one. */
struct fix_ctx {
	obs_source_t *target;
	const char *when;
};

/* Makes the item that shows ctx->target fill the whole canvas. Enumerating
 * stops at the first match per scene level; groups are searched recursively. */
static bool fix_item_cb(obs_scene_t *scene, obs_sceneitem_t *item, void *param)
{
	struct fix_ctx *ctx = (struct fix_ctx *)param;
	struct obs_transform_info info;
	struct vec2 pos;
	struct vec2 scale;

	UNUSED_PARAMETER(scene);

	if (obs_sceneitem_get_source(item) != ctx->target) {
		if (obs_sceneitem_is_group(item)) {
			obs_scene_t *group = obs_sceneitem_group_get_scene(item);

			if (group)
				obs_scene_enum_items(group, fix_item_cb, param);
		}
		return true;
	}

	vec2_set(&pos, 0.0f, 0.0f);
	vec2_set(&scale, 1.0f, 1.0f);

	obs_sceneitem_set_bounds_type(item, OBS_BOUNDS_NONE);
	obs_sceneitem_set_alignment(item, OBS_ALIGN_TOP | OBS_ALIGN_LEFT);
	obs_sceneitem_set_scale(item, &scale);
	obs_sceneitem_set_pos(item, &pos);

	/* get_info2() reports canvas pixels, i.e. what actually ends up on
	 * screen - log it so a wrong transform shows up in the log instead of
	 * only as "the picture no longer follows my region". */
	obs_sceneitem_get_info2(item, &info);
	blog(LOG_INFO, LOG_PREFIX "scene item normalised (%s): pos=(%.1f,%.1f) scale=(%.4f,%.4f)",
	     ctx->when, info.pos.x, info.pos.y, info.scale.x, info.scale.y);

	return false; /* found it */
}

/* Brings the scene item that shows `source` back to "fills the canvas".
 *
 * TIMING MATTERS - this must be called *after* the video reset.
 *
 * Since OBS 32 a scene collection may store item transforms *relative* to the
 * canvas (obs->data.private_data "AbsoluteCoordinates" == false). In that mode
 *
 *   obs_sceneitem_set_scale(item, v)  ->  item->scale = v * scale_ref.y / canvas.y
 *   rendering                        ->  scale      = item->scale * canvas.y / scale_ref.y
 *
 * where scale_ref is the canvas size the item was created with and canvas is
 * the *current* main canvas (obs-scene.c: item_relative_scale()/item_canvas_scale(),
 * get_scene_dimensions()). The two conversions cancel only when both happen at
 * the same canvas size.
 *
 * Writing 1:1 while the canvas is still the OLD size bakes the height ratio of
 * old/new canvas into the item forever: going from a 2308x1248 region back to a
 * 3840x2160 one leaves item->scale at 2160/1248 = 1.73, so afterwards the
 * captured picture is 1.73x too big and the image overflows the canvas - the
 * exact "the content no longer follows my region" symptom.
 *
 * Running it once the canvas has taken its new size makes the round trip exact
 * (1 * ref/new * new/ref == 1).
 *
 * @param when  short tag for the log, so both passes are distinguishable
 * @return false when there is no current scene / the item was not found
 */
static bool normalize_scene_items(obs_source_t *source, const char *when)
{
	struct fix_ctx ctx;
	obs_source_t *scene_source;
	obs_scene_t *scene;
	bool done = false;

	if (!p_get_current_scene)
		return false;

	/* obs_frontend_get_current_scene() hands back a NEW reference - it is
	 * NOT borrowed. Failing to release it pins the scene for the rest of
	 * the process lifetime, and that is not merely a leak:
	 *
	 *   obs_free_data() force-destroys whatever is still sitting in the
	 *   source tables ("N source(s) were remaining") in *hash order*,
	 *   ignoring reference counts. A scene that is still pinned here
	 *   keeps its items alive, so the scene and the sources its items
	 *   point at are both still in the tables. If such a source is
	 *   destroyed before the scene, obs_sceneitem_release() ->
	 *   obs_source_release() then touches memory that
	 *   obs_source_destroy_defer() has already bfree()'d:
	 *
	 *       obs_source_release            <- access violation
	 *       obs_sceneitem_release
	 *       scene_destroy
	 *       obs_source_destroy_defer
	 *
	 *   i.e. OBS crashes on exit - but only after a region change was ever
	 *   applied, because that is the only path that gets here. */
	scene_source = p_get_current_scene();
	if (!scene_source)
		return false;

	scene = obs_scene_from_source(scene_source);
	if (scene) {
		ctx.target = source;
		ctx.when = when;
		obs_scene_enum_items(scene, fix_item_cb, &ctx);
		done = true;
	}

	obs_source_release(scene_source);
	return done;
}

/* ------------------------------------------------------------------------- */
/* Public entry point                                                        */
/* ------------------------------------------------------------------------- */

/* Returns true when the canvas was actually changed. */
bool region_canvas_sync_to_region(struct region_capture *rc)
{
	struct obs_video_info ovi;
	config_t *cfg;
	uint32_t w, h, ow, oh;

	if (!rc || !rc->source || !rc->sync_canvas)
		return false;

	w = rc->width;
	h = rc->height;
	if (w < REGION_MIN_SIZE || h < REGION_MIN_SIZE)
		return false;

	/* What OBS will actually end up with (see ALIGN_OUT_*). */
	ow = ALIGN_OUT_W(w);
	oh = ALIGN_OUT_H(h);

	resolve_frontend_api();
	if (!p_get_profile_config || !p_reset_video)
		return false;

	/* Already the right size? Nothing to do - a video reset is expensive:
	 * it tears the video pipeline down and blanks/re-fits the preview. */
	if (obs_get_video_info(&ovi) && ovi.base_width == w && ovi.base_height == h &&
	    ovi.output_width == ow && ovi.output_height == oh)
		return false;

	cfg = p_get_profile_config();
	if (!cfg) {
		blog(LOG_WARNING, LOG_PREFIX "no profile config; cannot resize canvas");
		return false;
	}

	/* Best effort only: the canvas still has its old size, so this pass is
	 * not authoritative (see normalize_scene_items). It just makes sure the
	 * item is not left on a wildly wrong transform if the reset below is
	 * refused. */
	normalize_scene_items(rc->source, "pre-reset");

	/* Base resolution stays as requested; only the output is aligned, so
	 * write the aligned values for the output to keep the profile, the
	 * scene collection and the running pipeline consistent. */
	config_set_uint(cfg, "Video", "BaseCX", w);
	config_set_uint(cfg, "Video", "BaseCY", h);
	config_set_uint(cfg, "Video", "OutputCX", ow);
	config_set_uint(cfg, "Video", "OutputCY", oh);
	config_save_safe(cfg, "tmp", NULL);

	blog(LOG_INFO, LOG_PREFIX "canvas/output resolution -> %ux%u (output %ux%u)", w, h, ow, oh);
	p_reset_video();

	/* Verify: obs_reset_video refuses to run while an output is active. */
	if (obs_get_video_info(&ovi) && (ovi.base_width != w || ovi.base_height != h)) {
		blog(LOG_WARNING,
		     LOG_PREFIX
		     "canvas is still %ux%u - OBS refuses to change resolution while "
		     "recording/streaming is active; it will apply after the output stops",
		     ovi.base_width, ovi.base_height);
		return false;
	}

	/* The authoritative pass: the canvas now has its final size, so "1:1"
	 * really means 1:1 even on collections that keep item transforms
	 * relative to the canvas. */
	normalize_scene_items(rc->source, "post-reset");

	return true;
}
