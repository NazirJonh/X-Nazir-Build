/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup edsculpt
 *
 * Pixel-writer for the 2D Image Editor Curve Patch session. Replaces the dab-replay path
 * (`paint_2d_stroke()`) that `paint_image_curve_patch.cc` used before this module existed --
 * see `.MyTaskAndDoc/Paint-Curve-in-Sculpt-Mode/2026-08-20-image-curve-patch-rasterizer-spec.md`
 * for the full design and the reasoning behind every non-obvious choice below.
 */

#pragma once

#include "BLI_map.hh"
#include "BLI_math_vector_types.hh"

#include "BKE_curve_patch.hh"

#include "paint_image_written_bounds.hh"

namespace blender {

namespace ocio {
class ColorSpace;
}  // namespace ocio

struct bContext;
struct Brush;
struct Image;
struct Paint;

namespace ed::sculpt_paint {

struct CurvePatchItem;
struct ImageCurvePatchSession;

/* -------------------------------------------------------------------- */
/** \name Public entry points
 * \{ */

/**
 * Rebuild every patch's geometry (and its `control_curve` / `params`) from the session's
 * canonical UV curves (`session.uv_curves`, index-parallel to `doc.patches`). Call after every
 * edit to a curve and on every live-parameter change (spec §6.4). The anchor path carries exactly
 * one patch; a layer path rebuilds every curve of the row's container.
 */
void image_curve_patch_geometry_rebuild(bContext *C, ImageCurvePatchSession &session);

/**
 * Resolve \a item's patch parameters for the current brush state: refresh the frozen radius from
 * the live Size slider (session-level ratio for the anchor path, the curve's own `radius_per_size`
 * for a layer session), then overlay every brush-driven field on top of the frozen ones.
 *
 * Shared by #image_curve_patch_geometry_rebuild() and the live-brush watchdog in
 * `paint_image_curve_patch.hh`, which compares the result against the last stamped one. The two
 * MUST resolve identically -- a second copy of this expression would make the watchdog either
 * miss changes or re-stamp forever.
 */
bke::CurvePatchParams image_curve_patch_params_resolve(ImageCurvePatchSession &session,
                                                       const Paint &paint,
                                                       const Brush &brush,
                                                       CurvePatchItem &item);

/**
 * Rasterize every patch's geometry into the canvas, in document order (a later patch composites
 * over an earlier one). Assumes the caller already restored tiles to the anchor state (spec §7.3)
 * -- this function reads FROM the tiles' original pixels, it does not restore them itself.
 *
 * When \a r_written is not null, the pixels the blend actually stored in the session's reference
 * image are merged into it, in that image's own pixel space. That is the rectangle the commit
 * crops a cropped Stack Layers row down to (#image_curve_patch_target_is_crop_space names the
 * images whose bounds are in the row's crop space).
 *
 * \a r_patch_written, when not null, is CLEARED at entry and then receives the same rectangles
 * split per patch: keyed by #CurvePatchItem::curve_id when assigned, else by the patch's index in
 * `session.doc.patches`. Clearing makes a reused map behave exactly like a fresh local one, so a
 * caller cannot fold a previous draw's islands into this one. The overall union stays the union of
 * these islands plus nothing else -- the crop lifecycle uses the split to build islands instead of
 * one bounding box.
 */
void image_curve_patch_raster_draw(bContext *C,
                                   ImageCurvePatchSession &session,
                                   WrittenBounds *r_written = nullptr,
                                   Map<int, WrittenBounds> *r_patch_written = nullptr);

/**
 * Commit-time draw: rebuild with `final_quality = true`, then draw. The caller is responsible for
 * restoring tiles to the anchor state before calling this and for closing the undo step after
 * (spec §10). \a r_written receives the written bounds exactly as in #image_curve_patch_raster_draw.
 * \a r_patch_written is cleared at entry and receives the per-patch split, exactly as in
 * #image_curve_patch_raster_draw.
 */
void image_curve_patch_raster_draw_final(bContext *C,
                                         ImageCurvePatchSession &session,
                                         WrittenBounds *r_written = nullptr,
                                         Map<int, WrittenBounds> *r_patch_written = nullptr);

/* \} */

/* -------------------------------------------------------------------- */
/** \name Pure helpers (exposed for unit testing -- spec §14.2, §14.3)
 * \{ */

/**
 * Whether \a target's written pixels describe the row's crop rectangle: only the session's
 * reference image carries the row's map pixels, and only a single-tile (non-UDIM) map has one
 * coordinate space -- a tiled map's written bounds are tile-local (see
 * #curve_patch_layer_content_crop, which refuses a tiled row anyway).
 */
bool image_curve_patch_target_is_crop_space(const Image *session_image, const Image &target);

/** UV -> pixel space of the reference tile (spec §4.1, §4.2). */
float2 image_curve_patch_uv_to_ref_px(const float2 &uv,
                                      const float2 &ref_tile_uv_origin,
                                      const int2 &ref_tile_resolution);

/** Inverse of #image_curve_patch_uv_to_ref_px. */
float2 image_curve_patch_ref_px_to_uv(const float2 &ref_px,
                                      const float2 &ref_tile_uv_origin,
                                      const int2 &ref_tile_resolution);

/**
 * Float-buffer `src` for `IMB_blend_color_float()`: premultiplied, scene-linear (spec §7.5).
 * `alpha` must already be `|sample.value| * sample.tex_color.a`, clamped to [0, 1].
 */
float4 image_curve_patch_blend_src_float(const float3 &brush_color_linear, float alpha);

/**
 * Byte-buffer `src` for `IMB_blend_color_byte()`: straight alpha, converted to
 * `byte_colorspace` (spec §7.5). `alpha` must already be `|sample.value| * sample.tex_color.a`,
 * clamped to [0, 1]. `byte_colorspace` may be null (no conversion).
 */
void image_curve_patch_blend_src_byte(const float3 &brush_color_linear,
                                      float alpha,
                                      const ocio::ColorSpace *byte_colorspace,
                                      uchar r_src[4]);

/* \} */

}  // namespace ed::sculpt_paint
}  // namespace blender
