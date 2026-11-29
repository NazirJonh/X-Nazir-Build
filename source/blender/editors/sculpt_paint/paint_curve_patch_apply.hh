/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/** \file
 * \ingroup edsculpt
 *
 * Applying a Curve Patch in one shot, without the modal editor and without a stroke: the path the
 * Python API is built on.
 *
 * Everything the interactive path measures from user input is passed in instead. That is the whole
 * difference between the two -- the session, the sampler, the effects and the undo step are shared
 * verbatim with `SCULPT_OT_curve_patch_edit`, because the interactive path was found to lack no
 * architecture for this, only values.
 */

#include "BLI_math_vector_types.hh"
#include "BLI_rect.h"
#include "BLI_span.hh"
#include "BLI_vector.hh"

#include "paint_curve_patch_effect.hh"

namespace blender {
struct Brush;
struct Paint;
struct ReportList;
struct Sculpt;
struct StrokeCache;
struct wmOperatorType;
}  // namespace blender

namespace blender::bke {
class CurvesGeometry;
struct CurvePatchParams;
}  // namespace blender::bke

namespace blender::ed::sculpt_paint {

/**
 * Make a brush safe to evaluate outside a stroke.
 *
 * Two things a live `PaintStroke` does that nothing else does:
 * - It builds the brush's `CurveMapping` tables. They are lazy, and only interactive paths
 *   (`paint_cursor.cc`, `wm_operators.cc`, stroke init) ever call `BKE_curvemapping_init()`.
 *   Reading them unbuilt asserts in debug and reads through null in release.
 * - It sets `PaintRuntime::overlap_factor`, which `brush_strength()` multiplies by. Left at its
 *   default 0.0f it produces a zero-amplitude patch with no diagnostic of any kind, in every build
 *   configuration -- which is why this is a separate, named step rather than two lines buried in
 *   #curve_patch_apply.
 */
void curve_patch_prepare_brush_for_headless(Paint &paint, Brush &brush);

/**
 * The stroke measurements a headless apply has to supply, because no stroke took them.
 *
 * Deliberately does NOT carry the patch's radius or its projection plane: both live in
 * `bke::CurvePatchParams` (`radius`, `plane_normal`), which #curve_patch_apply takes as well, and
 * requiring them twice would create two sources of truth for the same geometry. Everything else a
 * `StrokeCache` holds either has a usable default or is derived inside -- `scale` from the object
 * matrix, `overlap_factor` from the brush's spacing, `location`/`radius` from the curve's own
 * bounding sphere once the re-stamp starts.
 */
struct CurvePatchApplyInput {
  /** Object-space center of the patch. Only the tiling origin and the average-stroke-position
   * bookkeeping read it: the re-stamp overwrites `StrokeCache::location` with the control curve's
   * own encompassing sphere before any element is sampled. */
  float3 location = float3(0.0f);
  /** Object-space view direction, read only by the node query of a TUBE-falloff brush. */
  float3 view_normal = float3(0.0f, 0.0f, 1.0f);
  /** No tablet in a script: the strength multiplier a stroke would have read from pressure. */
  float pressure = 1.0f;
  /**
   * The patch stamps a mask Curve Patch: no stamp texture is sampled, and the brush's Mask slot
   * supplies the coverage. The caller knows the role of the row it aims at; the apply must not
   * infer it from the material's global active marker, or a script that applies a content patch
   * while a mask item is selected would silently lose its stamp texture.
   */
  bool stamp_textures_disabled = false;
};

/**
 * Stand in for the `StrokeCache` an interactive patch inherits from its anchor stroke. Only the
 * fields the Curve Patch re-stamp and the symmetry machinery actually read are set; everything
 * else keeps the defaults `StrokeCache`'s own member initializers give it. Shared by the headless
 * apply path and the Stack Layers session entry (`curve_patch_start_from_layer`), which both start
 * a patch outside a stroke.
 */
void curve_patch_apply_cache_init(StrokeCache &cache,
                                  Object &ob,
                                  Sculpt &sd,
                                  Brush &brush,
                                  PaintModeSettings &paint_mode_settings,
                                  const bke::CurvePatchParams &params,
                                  CurvePatchEffectType effect_type,
                                  const CurvePatchApplyInput &input);

/**
 * The outcome of a one-shot apply, as the passive re-stamp (the object-source refresh) needs to
 * see it: the difference between "not now" and "not ever" decides whether the row stays pending
 * (retried on the next refresh or session end) or stops asking.
 */
enum class CurvePatchApplyStatus {
  /** The patch was built, stamped and committed. */
  Done,
  /**
   * The object's sculpt slots are occupied by a live session or stroke that will end on its own
   * (only reachable for a non-passive caller: the passive Image path swaps the slots in and out
   * for the duration of its synchronous stamp instead).
   */
  Blocked,
  /** Refused for good as things stand: no usable brush, no geometry, unsupported topology. */
  Unsupported,
};

/**
 * #curve_patch_apply with the outcome as a status. The two exist side by side because the public
 * entry is the script/operator API (a bool and a report answer "why did this fail"), while the
 * passive re-stamp drives a retry off the temporary/permanent distinction.
 *
 * For a caller with `record_undo == false` and the Image effect -- the passive re-stamp's shape,
 * and nothing else -- this function goes beyond what the interactive paths require:
 * - An object without a Sculpt session gets one for the duration of the call (the precedent is
 *   vertex paint's `init_session()`), so a stamp host outside Sculpt Mode works; the session and
 *   its PBVH are freed again when the call returns.
 * - An object whose sculpt slots are occupied by another session's patch gets them swapped out
 *   for the duration of the synchronous stamp and restored afterwards: the stamp runs against
 *   its own freshly built `StrokeCache` and its own published `CurvePatchSession`, the live
 *   session's cache object and session pointer are untouched, and the swap window holds no
 *   redraws, no events and no undo pushes (`record_undo == false`), so nothing of the live
 *   session reads the stand-in state.
 *
 * \param r_written_px: when non-null, receives the exclusive pixel rectangle the final re-stamp
 * wrote on the canvas (empty `{0, 0, 0, 0}` when it wrote none or the effect writes no pixels).
 * Reserved for the headless/union-copy paths and the tests; the passive re-stamp below reads
 * \a r_patch_px instead.
 * \param r_patch_px: when non-null, receives the per-patch written rectangles of the final
 * re-stamp (see #CurvePatchEffect::patch_bounds), empty when the effect tracks none or wrote no
 * pixel. The passive re-stamp uses these to store the row's content as independent islands instead
 * of one union rectangle; \a r_written_px and it describe the same re-stamp.
 */
CurvePatchApplyStatus curve_patch_apply_with_status(const Scene &scene,
                                                    const Depsgraph &depsgraph,
                                                    Object &ob,
                                                    Sculpt &sd,
                                                    PaintModeSettings &paint_mode_settings,
                                                    Span<bke::CurvesGeometry> control_curves,
                                                    Span<bke::CurvePatchParams> params,
                                                    CurvePatchEffectType effect_type,
                                                    const CurvePatchApplyInput &input,
                                                    ReportList *reports,
                                                    bool record_undo = true,
                                                    rcti *r_written_px = nullptr,
                                                    Vector<rcti> *r_patch_px = nullptr);

/**
 * Apply a Curve Patch to an object, without a modal editor and without a stroke.
 *
 * Does NOT open an undo transaction of its own: the caller's operator is responsible for that
 * through `OPTYPE_UNDO`. `ReliefEffect::push_position_step()` parks its step for exactly that
 * caller (see `paint_curve_patch_effect_relief.cc`), and a transaction opened here would collide
 * with it.
 *
 * Each of `control_curves` is copied, in the active object's space, and must already carry its
 * bezier handle positions -- build them with #curve_patch_control_curve_from_points when starting
 * from raw points. `params` runs parallel to it, one entry per curve, because a patch freezes the
 * brush values its own curve was drawn with. Several curves are stamped one after another within
 * each symmetry pass and blend through the same accumulator the passes themselves use.
 * Relief overlapping patches average rather than stack; Color/Image average the mix factor
 * and the last item's brush RGB wins. TODO(I10): that split is an undecided product policy,
 * documented on #curve_patch_blend_across_passes -- do not "fix" it here.
 * The brush the patch is stamped with is the active one of `sd.paint`, because that is the one the
 * symmetry machinery (`do_symmetrical_brush_actions()`) reads regardless of what a caller passes.
 *
 * Returns false, with the reason in `reports` when that is non-null, whenever the object cannot
 * take a patch: no sculpt session, no Paint BVH, Dynamic Topology, a stroke already in flight, a
 * degenerate curve, or a brush the chosen effect cannot be built for.
 *
 * \param record_undo: the Image effect records its per-tile "before" pixels into the global image
 * undo step it opens for the session (`session_undo_begin()`). A one-shot apply that is an undo
 * step of its own (the operator, a script) keeps that. A rebuild the caller rolls back with its
 * OWN undo step (the object-source refresh's passive re-stamp, which follows the memfile step the
 * commit pushed) passes false: with the step never opened, no tiles are pushed and the
 * destructor closes nothing, so the refresh leaves no trace in the undo history.
 */
bool curve_patch_apply(const Scene &scene,
                       const Depsgraph &depsgraph,
                       Object &ob,
                       Sculpt &sd,
                       PaintModeSettings &paint_mode_settings,
                       Span<bke::CurvesGeometry> control_curves,
                       Span<bke::CurvePatchParams> params,
                       CurvePatchEffectType effect_type,
                       const CurvePatchApplyInput &input,
                       ReportList *reports,
                       bool record_undo = true);

/** Defined in `paint_curve_patch_apply.cc`. The thin operator wrapper around #curve_patch_apply:
 * resolves the control curve from a `PaintCurve`, freezes the brush's parameters and fills
 * #CurvePatchApplyInput with defaults derived from the curve itself. */
void SCULPT_OT_curve_patch_apply(wmOperatorType *ot);

}  // namespace blender::ed::sculpt_paint
