/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * Paint-curve point operations, as pure operations over a #PaintCurve's embedded
 * #blender::bke::CurvesGeometry. No context, no undo, no UI: everything a caller outside the
 * editors module needs to read and mutate paint-curve points (today the RNA layer, so that
 * makesrna does not depend on editors for these).
 *
 * Editor-level access (picking, projection, operators, undo) lives in
 * `editors/sculpt_paint/paint_curve_geometry.hh`; those helpers build on the primitives declared
 * here rather than the other way around. The geometry-level primitives themselves are declared in
 * `BKE_paint_curve_geometry.hh`, the shared blenkernel/editors layer.
 */

#pragma once

#include "BLI_math_vector_types.hh"
#include "BLI_span.hh"

namespace blender {

/* Forward-declared in this namespace on purpose: `DNA_brush_types.h` defines `blender::PaintCurve`,
 * so a global `struct PaintCurve;` would bind these declarations to `::PaintCurve` in any
 * translation unit that includes this header before the DNA one. */
struct PaintCurve;

/* -------------------------------------------------------------------- */
/** \name Data-block Queries
 * \{ */

/** Clamp/validate the active spline index against the data-block's current topology. */
int paintcurve_active_curve_get(const PaintCurve *pc);

/** \} */

/* -------------------------------------------------------------------- */
/** \name PaintCurve Point Operations
 *
 * One control point of a paint curve, addressed by its GLOBAL point index: points of every spline
 * in storage order, the same index #BKE_paint_curve_point_add returns. The reads answer the
 * per-attribute default on an index they cannot resolve (callers may query freely); the writes and
 * the topology edits answer false (or -1) for one, so a script can tell a typo'd index from a hit.
 * None of these opens an undo step: a Python (RNA) mutation records none by itself -- only
 * operator and UI-button invocations create undo steps, never a script call -- so the operators
 * wrap these edits in undo steps when they need one. None of them needs a context.
 * \{ */

/**
 * Append one control point at the end of the active spline, starting a spline when the geometry is
 * empty, and return its point index.
 *
 * `radius` follows this codebase's paint-curve convention, where 1.0 means "full brush size" --
 * NOT #blender::bke::CurvesGeometry::radius()'s hair-oriented 0.01 default.
 *
 * The point gets AUTO bezier handles, unlike the ALIGN ones an interactive click leaves: a click
 * is the first half of a gesture that drags the handle out next, while a caller here supplies
 * positions and nothing else.
 */
int BKE_paint_curve_point_add(struct PaintCurve *pc, const float position[3], float radius);

/** Drop every point and spline, leaving an empty but initialized geometry. */
void BKE_paint_curve_clear(struct PaintCurve *pc);

/**
 * Replace the whole geometry with a single bezier spline built from `positions`.
 *
 * The batch counterpart of #BKE_paint_curve_point_add, which recomputes the auto handles of the
 * whole curve on every call -- building an N-point curve with it costs N full recomputes. This one
 * recomputes once.
 *
 * `radii` is either empty, in which case every point gets 1.0, or the same length as `positions`.
 * The value follows this codebase's paint-curve convention, where 1.0 means "full brush size" and
 * NOT #blender::bke::CurvesGeometry::radius()'s hair-oriented 0.01 default.
 *
 * Points get AUTO handles, for the reason #BKE_paint_curve_point_add gives: a caller that supplies
 * positions and nothing else has no handles to place, and ALIGNED ones sitting on top of their
 * points would make the curve a polyline.
 *
 * Replaces EVERYTHING, splines and point attributes alike -- a paint curve holding several
 * splines cannot be rebuilt spline by spline through this call.
 */
void BKE_paint_curve_points_set(struct PaintCurve *pc,
                                Span<float3> positions,
                                Span<float> radii,
                                bool cyclic);

/** Radius of one control point, in this codebase's paint-curve convention (1.0 = full brush size,
 * NOT #blender::bke::CurvesGeometry::radius()'s hair-oriented 0.01 default). An absent radius
 * attribute reads as #PAINT_CURVE_RADIUS_DEFAULT (1.0), the same value the `points[i].radius` RNA
 * property and the interactive `paintcurve_get_point_radius()` answer. Returns that default when
 * the curve or the index cannot be resolved. */
float BKE_paint_curve_point_radius_get(const struct PaintCurve *pc, int index);

/** Write the radius, clamped to non-negative. False when the curve or the index cannot be
 * resolved. Same tag the radius slide performs (`paint_curve_slide.cc`). */
bool BKE_paint_curve_point_radius_set(struct PaintCurve *pc, int index, float radius);

/**
 * Per-point opacity multiplier in [0, 1] (`paintcurve_opacity`); 1.0 when the attribute is absent
 * or the curve or the index cannot be resolved. Interpolated along the curve and applied on top of
 * the curve-wide opacity in both Ribbon and Stamps modes.
 */
float BKE_paint_curve_point_opacity_get(const struct PaintCurve *pc, int index);

/** Write the opacity, clamped to [0, 1]; creates the attribute lazily. False when the curve or the
 * index cannot be resolved. */
bool BKE_paint_curve_point_opacity_set(struct PaintCurve *pc, int index, float opacity);

/**
 * Per-point opacity falloff, as a multiple of the curve's width
 * (`paintcurve_point_opacity_falloff`); 1.0 when the attribute is absent or the curve or the index
 * cannot be resolved. This is the arc-length reach of THIS control point's opacity influence.
 */
float BKE_paint_curve_point_opacity_falloff_get(const struct PaintCurve *pc, int index);

/** Write the falloff, clamped to [0, 100]; creates the attribute lazily. False when the curve or
 * the index cannot be resolved. */
bool BKE_paint_curve_point_opacity_falloff_set(struct PaintCurve *pc, int index, float falloff);

/**
 * Insert a control point at the global point index `index`, on the spline that owns that point,
 * at the point's own local offset. An index at or past the end (or on an empty geometry) appends
 * to the active spline, starting one when the geometry is empty -- the behavior of
 * #BKE_paint_curve_point_add. A negative index is refused (-1).
 *
 * Returns the GLOBAL index the point was placed at, which the caller cannot derive afterwards:
 * the insert shifts every later point by one, and the appended case takes the old point count.
 * The per-point look attributes (strength, angle, texture, opacity, falloff) are interpolated or
 * reset from the new point's neighbors by the shared insert path, and the point gets AUTO handles
 * for the reason
 * #BKE_paint_curve_point_add gives. `radius` follows the paint-curve convention above and
 * is clamped to non-negative.
 *
 * \param restamp: materialize the stable stamp seed before the shift (the default), so every
 * surviving point keeps its randomization. False skips #paintcurve_geom_stamp_seed_ensure, for a
 * caller applying many mutations in one pass that materializes it once up front instead.
 */
int BKE_paint_curve_point_insert(struct PaintCurve *pc,
                                 int index,
                                 const float position[3],
                                 float radius,
                                 bool restamp = true);

/**
 * Remove the control point at the global point index `index`. The spline the point sat on may
 * dissolve into its neighbors the same way the interactive Delete does
 * (#paintcurve_geometry_remove_points drops the splines that became empty), and the active-spline
 * cursor is re-clamped against the new topology.
 *
 * Refused -- returning false -- when the curve or the index cannot be resolved, and when the curve
 * holds only two points: one that cannot give up a point and still describe a stroke is not
 * truncated.
 *
 * \param restamp: materialize the stable stamp seed before the removal (the default), so every
 * surviving point keeps its randomization. False skips #paintcurve_geom_stamp_seed_ensure, for a
 * caller applying many mutations in one pass that materializes it once up front instead.
 */
bool BKE_paint_curve_point_remove(struct PaintCurve *pc, int index, bool restamp = true);

/** \} */

/* -------------------------------------------------------------------- */
/** \name Post-Edit Update
 * \{ */

/**
 * Recompute what a control-point edit invalidates: the auto/aligned bezier handles. Call after
 * changing point positions from outside the paint-curve operators; those recompute for
 * themselves. A no-op when the handle position attributes were never created.
 *
 * Pushes no undo step: only operator and UI-button invocations create undo steps, never a script
 * call, so #ED_paintcurve_undo_push_begin through the operators is the only way a paint-curve edit
 * becomes undoable.
 */
void BKE_paint_curve_update_after_edit(struct PaintCurve *pc);

/** \} */

}  // namespace blender
