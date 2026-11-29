/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * Geometry-level paint-curve API behind the data-block operations in `BKE_paint_curve.hh`:
 * validity queries, the insert/remove primitives, selection and the Curve Patch per-point stamp
 * attributes. These are the shared primitives blenkernel, the editors module and their tests build
 * on; `BKE_paint_curve.hh` is the small data-block facade the RNA layer calls.
 *
 * Kept in a public blenkernel header (not under `intern/`) because the editors module owns the
 * interactive paths on top of them. The `paintcurve_*` names reflect that they operate on a bare
 * #blender::bke::CurvesGeometry rather than on a `PaintCurve` data-block; only the
 * `BKE_paint_curve_*` operations take the data-block.
 */

#pragma once

#include <cstdint>

#include "BLI_index_mask.hh"
#include "BLI_math_vector_types.hh"
#include "BLI_span.hh"
#include "BLI_string_ref.hh"

#include "DNA_curves_types.h"

namespace blender {

namespace bke {
class CurvesGeometry;
}

/* The packed selection flags of one paint-curve point (bit 0 = left handle, bit 1 = point, bit 2 =
 * right handle), in the order #paintcurve_geom_get_selection returns them -- see the per-point
 * selection helpers below. */
inline constexpr uint8_t PAINT_CURVE_SEL_HANDLE_LEFT = 0x01;
inline constexpr uint8_t PAINT_CURVE_SEL_POINT = 0x02;
inline constexpr uint8_t PAINT_CURVE_SEL_HANDLE_RIGHT = 0x04;
inline constexpr uint8_t PAINT_CURVE_SEL_ALL = PAINT_CURVE_SEL_HANDLE_LEFT |
                                               PAINT_CURVE_SEL_POINT |
                                               PAINT_CURVE_SEL_HANDLE_RIGHT;

/**
 * Paint-curve radius convention: 1.0 means "full brush size". A curve without a `radius` attribute
 * reads as this value everywhere (BKE, editors and RNA) -- NOT as the hair-oriented 0.01 default
 * of #blender::bke::CurvesGeometry::radius().
 */
inline constexpr float PAINT_CURVE_RADIUS_DEFAULT = 1.0f;

/* -------------------------------------------------------------------- */
/** \name Geometry Validity & Queries
 * \{ */

/**
 * True when the embedded #CurvesGeometry was placement-new'd. Zeroed DNA memory leaves
 * `runtime` null — accessing attributes in that state is undefined behaviour.
 */
bool paintcurve_geometry_runtime_is_initialized(const bke::CurvesGeometry &geom);
/**
 * True when the embedded geometry is allocated and holds at least one point, i.e. its attribute
 * accessors are safe to call. Centralizes the `runtime != nullptr && points_num() > 0` guard.
 */
bool paintcurve_geometry_is_valid(const bke::CurvesGeometry &geom);
/**
 * Index of the spline that owns point `point_index`, or -1 if out of range. Operates directly on
 * `geom` so it can be reused without a PaintCurve data-block (e.g. for a standalone control curve).
 */
int paintcurve_curve_of_point_from_geometry(const bke::CurvesGeometry &geom, int point_index);
/** Append `point_num` bezier points as a NEW spline; returns new spline index (or -1). */
int paintcurve_geometry_add_spline(bke::CurvesGeometry &geom, int point_num);
/**
 * Surface normal captured when the point was placed, in the active object's space.
 * Returns `(0, 0, 1)` for points that predate the attribute.
 */
float3 paintcurve_geom_get_surface_normal(const bke::CurvesGeometry &geom, int point_index);
/** Store the surface normal for `point_index`; `normal` is normalized on write. */
void paintcurve_geom_set_surface_normal(bke::CurvesGeometry &geom, int point_index, float3 normal);
/** Initialize `geom` as an empty-or-one-spline bezier paint curve with `point_num` points. */
void paintcurve_geometry_init_bezier(bke::CurvesGeometry &geom, int point_num);
/**
 * The per-point `radius` attribute, materialized with the paint-curve default (1.0 = full brush
 * size) when absent. Never exposes #blender::bke::CurvesGeometry::radius_for_write()'s
 * hair-oriented 0.01 default, which would silently shrink a paint curve on its first point edit.
 */
MutableSpan<float> paintcurve_geom_radius_for_write(bke::CurvesGeometry &geom);
/**
 * Radius of one point under the paint-curve convention. An absent attribute, an empty geometry or
 * an out-of-range index answers #PAINT_CURVE_RADIUS_DEFAULT, so callers never see the hair-oriented
 * 0.01 default of #blender::bke::CurvesGeometry::radius().
 */
float paintcurve_geom_radius_get(const bke::CurvesGeometry &geom, int index);
/**
 * Replace `geom` with one bezier spline built from `positions`, in one pass: paint-curve
 * resolution, AUTO handle types, materialized handle positions, and the recomputed auto/aligned
 * handles. `radii` is either empty (every point gets #PAINT_CURVE_RADIUS_DEFAULT) or the same
 * length as `positions`; negative values are clamped. `cyclic` closes the spline into a loop.
 *
 * The shared batch builder behind the RNA `points_set()` and the Curve Patch session's
 * `curve_patch_control_curve_from_points()`; rebuilding an N-point curve point by point costs N
 * full handle recomputes, this one recomputes once.
 */
void paintcurve_geometry_points_set(bke::CurvesGeometry &geom,
                                    Span<float3> positions,
                                    Span<float> radii,
                                    bool cyclic);

/** \} */

/* -------------------------------------------------------------------- */
/** \name Point Insert & Remove Primitives
 * \{ */

/**
 * Handle-type rule for the boundary handle a newly inserted point attaches to, matching
 * #subdivide_curves.cc: AUTO or ALIGNED becomes ALIGNED, VECTOR or FREE keeps its type.
 */
int8_t paintcurve_aligned_or_free_handle_type(int8_t handle_type);
/** Handle-type rule applied to the neighbor a new point attaches to. */
enum class PaintCurveJunctionMode {
  /** Leave the neighbor's handle type unchanged. */
  None,
  /** #paintcurve_aligned_or_free_handle_type on the neighbor's current type. */
  AlignedOrFree,
  /** Force the neighbor's handle to #BEZIER_HANDLE_VECTOR. */
  Vector,
};
/**
 * Everything #paintcurve_geometry_insert_point_at needs besides the geometry itself. The defaults
 * describe the fresh-placement state the append paths write: zero-length ALIGNED handles collapsed
 * onto the position, radius 1.0, no neighbor fixups, selection on the control point.
 */
struct PaintCurvePointInsertParams {
  /** Spline that gains the point. The -1 default makes a partially-filled params value fail the
   * shared primitive's validation instead of silently inserting into spline zero. */
  int owner_curve = -1;
  /** Pre-insert global index of the new point, inside the owner spline's range (an index at the
   * owner's end appends to the owner, whatever splines follow it). -1 is likewise refused. */
  int global_index = -1;
  /** New point's position. */
  float3 position = float3(0.0f);
  /** New point's surface normal, stored as #paintcurve_geom_set_surface_normal does. */
  float3 surface_normal = float3(0.0f, 0.0f, 1.0f);
  /** New point's handle positions; null collapses the handle onto #position. */
  const float3 *handle_position_left = nullptr;
  const float3 *handle_position_right = nullptr;
  /** New point's handle types. */
  int8_t handle_type_left = BEZIER_HANDLE_ALIGN;
  int8_t handle_type_right = BEZIER_HANDLE_ALIGN;
  /** New point's radius. */
  float radius = 1.0f;
  /** PRE-insert global indices of the neighbors bracketing the insertion (-1 = none). They feed
   * the stamp attribute interpolation below, and name the points the junction rules apply to: the
   * previous one never shifts, the next one shifts by one with the insertion when it sits at or
   * past it (the wrap-around neighbor of a cyclic spline's closing segment does not). */
  int prev_point_index = -1;
  int next_point_index = -1;
  /** Fraction from #prev_point_index toward #next_point_index for the stamp attributes. */
  float stamp_t = 0.5f;
  /** Handle-type rules for the neighbors' handles facing the new point. */
  PaintCurveJunctionMode prev_junction = PaintCurveJunctionMode::None;
  PaintCurveJunctionMode next_junction = PaintCurveJunctionMode::None;
  /** When set, the neighbors' outer handle positions take these values (the de Casteljau split
   * results the segment insert computes) instead of being left to the recompute below. */
  const float3 *prev_right_handle_position = nullptr;
  const float3 *next_left_handle_position = nullptr;
  /** Selection bits stored on the new point after every other point's selection is cleared. */
  uint8_t new_point_selection = PAINT_CURVE_SEL_POINT;
  /** Materialize the stable stamp seed before the shift (the default), so the insert preserves
   * every surviving point's randomization. A caller applying many topology edits with the seed
   * work disabled passes false and materializes it once up front instead. */
  bool stamp_seed_ensure = true;
};
/**
 * Insert ONE control point into the owner spline: resize by one, shift the offsets of the splines
 * after the owner, shift every per-point attribute to make room at #params.global_index, write the
 * new point from \a params, apply the junction rules and handle overrides to the neighbors, clear
 * selection and select the new point, then recompute the bezier handles. The single owner of that
 * machinery for the existing-spline add path (#paintcurve_geometry_add_point), the editor module's
 * segment insert and the `BKE_paint_curve_*` point API.
 *
 * Returns the global index of the new point (== #params.global_index), or -1 when the geometry,
 * the owner spline or the index cannot be resolved.
 */
int paintcurve_geometry_insert_point_at(bke::CurvesGeometry &geom,
                                        const PaintCurvePointInsertParams &params);
/**
 * Append one control point to the spline `active_curve` names (or start a spline when
 * `create_new_spline` is set), at the local offset `add_index` names. Advances `add_index` within
 * the spline for the next placement, exactly like the interactive click path does. An existing
 * spline goes through #paintcurve_geometry_insert_point_at; the new-spline case has no point to
 * shift around and writes the fresh placement state directly.
 */
void paintcurve_geometry_add_point(bke::CurvesGeometry &geom,
                                   float3 co,
                                   float3 surface_normal,
                                   bool create_new_spline,
                                   int &active_curve,
                                   int &add_index,
                                   bool stamp_seed_ensure = true);
/**
 * Remove selected points (mask over all points), dropping any spline left empty, then run the
 * post-removal fixup (#paintcurve_geometry_after_remove_points).
 *
 * Materializes the stable stamp seed first so the surviving points keep their draws; a caller
 * applying many topology edits with the seed work disabled passes false and materializes it once
 * up front instead.
 */
void paintcurve_geometry_remove_points(bke::CurvesGeometry &geom,
                                       const IndexMask &points_to_remove,
                                       bool stamp_seed_ensure = true);
/**
 * The fixup #paintcurve_geometry_remove_points ends with: recompute the bezier handles and tag the
 * topology as changed. Exposed for callers that removed points by another route (and for tests);
 * the shared removal primitive already applies it.
 */
void paintcurve_geometry_after_remove_points(bke::CurvesGeometry &geom);

/** \} */

/* -------------------------------------------------------------------- */
/** \name Per-Point Selection Attributes
 *
 * Selection lives in the three attributes every other curves editor uses -- `.selection` for the
 * control point, `.selection_handle_left` / `.selection_handle_right` for the two Bezier handles
 * -- so `ed::curves` operators, Transform and the overlay all read the same data as this module.
 * The packed `uint8_t` these helpers take and return (bit 0 = left, bit 1 = point, bit 2 = right)
 * is a call-site convenience over those three, not a storage format.
 *
 * \note The curves convention is that a MISSING selection attribute means everything is selected
 * (`lookup_or_default(..., true)`; `select_all(SEL_SELECT)` removes the attributes outright). A
 * paint curve starts with nothing selected, which is the opposite -- so
 * #paintcurve_geometry_init_bezier writes an explicit all-false selection rather than leaving the
 * attributes absent. Both readers then agree in every state, including the one `select_all` leaves
 * behind.
 * \{ */

/** The three attributes in packed-bit order. */
Span<StringRef> paintcurve_selection_attribute_names();
uint8_t paintcurve_geom_get_selection(const bke::CurvesGeometry &geom, int point_index);
void paintcurve_geom_set_selection(bke::CurvesGeometry &geom, int point_index, uint8_t flags);
void paintcurve_geom_set_all_selection(bke::CurvesGeometry &geom, uint8_t flags);
bool paintcurve_geom_any_selected(const bke::CurvesGeometry &geom);

/** \} */

/* -------------------------------------------------------------------- */
/** \name Curve Patch Per-Point Stamp Attributes
 *
 * The per-point stamp overrides the POINTS stamp layout reads (#CURVE_PATCH_ATTR_STAMP_STRENGTH,
 * #CURVE_PATCH_ATTR_STAMP_ANGLE, #CURVE_PATCH_ATTR_STAMP_TEXTURE). A missing attribute reads as
 * its documented default -- that is what keeps curves authored before these existed working --
 * and each is created lazily, filled with its default, on the first write.
 * \{ */

/** Per-point stamp strength multiplier in [0, 1]; 1.0 when the attribute is absent. */
float paintcurve_geom_stamp_strength_get(const bke::CurvesGeometry &geom, int point_index);
void paintcurve_geom_stamp_strength_set(bke::CurvesGeometry &geom,
                                        int point_index,
                                        float strength);
/** Per-point stamp rotation in radians, normalized to (-PI, PI]; 0.0 when absent. Only consumed
 * while the brush's Random Rotation is off. */
float paintcurve_geom_stamp_angle_get(const bke::CurvesGeometry &geom, int point_index);
void paintcurve_geom_stamp_angle_set(bke::CurvesGeometry &geom,
                                     int point_index,
                                     float angle);
/** Per-point texture slot index into the brush's Curve Patch texture list; -1 = Auto. */
int paintcurve_geom_stamp_texture_get(const bke::CurvesGeometry &geom, int point_index);
void paintcurve_geom_stamp_texture_set(bke::CurvesGeometry &geom,
                                       int point_index,
                                       int slot_index);
/** Per-point opacity multiplier in [0, 1]; 1.0 when the attribute is absent. Interpolated along
 * the curve and applied on top of the curve-wide opacity in both Ribbon and Stamps modes. */
float paintcurve_geom_opacity_get(const bke::CurvesGeometry &geom, int point_index);
void paintcurve_geom_opacity_set(bke::CurvesGeometry &geom, int point_index, float opacity);
/** Per-point opacity falloff, as a multiple of the curve's width; 1.0 when absent. This is the
 * arc-length reach of THIS control point's opacity influence. */
float paintcurve_geom_opacity_falloff_get(const bke::CurvesGeometry &geom, int point_index);
void paintcurve_geom_opacity_falloff_set(bke::CurvesGeometry &geom,
                                         int point_index,
                                         float falloff);

/**
 * Materialize the stable per-point stamp seed (`bke::CURVE_PATCH_ATTR_STAMP_SEED`) if it is
 * absent, filling each point with its current index. The attribute is otherwise created lazily on
 * the first topology edit; calling this BEFORE a delete/reverse/insert makes that edit preserve
 * every surviving point's randomization instead of shifting it to a neighbor's.
 */
void paintcurve_geom_stamp_seed_ensure(bke::CurvesGeometry &geom);

/**
 * Make room at `insert_index` for one new control point in the per-point look attributes
 * (strength, angle, texture, opacity, falloff) and the stable stamp seed, shifting the trailing
 * values over. Call AFTER the geometry was resized by one point: the old values still sit at their
 * pre-insert indices and the tail entry is uninitialized.
 *
 * `prev_index` / `next_index` are the PRE-INSERT indices of the neighbors bracketing the
 * insertion (-1 when absent); `t` is the new point's fraction from `prev` toward `next`. Strength
 * and angle interpolate across them (angle along the short arc); a missing `next` copies `prev`
 * (the append case); no neighbors at all leaves the defaults. The new point's texture is always
 * Auto (-1).
 */
void paintcurve_geom_stamp_attrs_insert(bke::CurvesGeometry &geom,
                                        int insert_index,
                                        int prev_index,
                                        int next_index,
                                        float t,
                                        bool stamp_seed_ensure = true);

/** \} */

}  // namespace blender
