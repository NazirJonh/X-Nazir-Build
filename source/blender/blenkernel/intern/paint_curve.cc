/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <new>

#include "DNA_brush_types.h"
#include "DNA_curve_types.h"
#include "DNA_curves_types.h"
#include "DNA_customdata_types.h"

#include "BKE_attribute.hh"
#include "BKE_curve_patch.hh"
#include "BKE_curves.hh"
#include "BKE_paint.hh"
#include "BKE_paint_curve.hh"
#include "BKE_paint_curve_geometry.hh"

#include "BLI_assert.h"
#include "BLI_cpp_type.hh"
#include "BLI_index_mask.hh"
#include "BLI_math_base.h"
#include "BLI_math_vector.hh"
#include "BLI_span.hh"
#include "BLI_string_ref.hh"
#include "BLI_vector.hh"

namespace blender {

/* -------------------------------------------------------------------- */
/** \name Geometry Validity & Queries
 * \{ */

bool paintcurve_geometry_runtime_is_initialized(const bke::CurvesGeometry &geom)
{
  return geom.runtime != nullptr;
}

bool paintcurve_geometry_is_valid(const bke::CurvesGeometry &geom)
{
  /* `runtime` is null while the embedded geometry has never been allocated; in that state none
   * of the attribute accessors are safe to call. An empty geometry is treated as invalid too. */
  return paintcurve_geometry_runtime_is_initialized(geom) && geom.points_num() > 0;
}

int paintcurve_curve_of_point_from_geometry(const bke::CurvesGeometry &geom, const int point_index)
{
  if (!paintcurve_geometry_is_valid(geom) || point_index < 0 || point_index >= geom.points_num()) {
    return -1;
  }
  const OffsetIndices<int> points_by_curve = geom.points_by_curve();
  for (const int curve_i : geom.curves_range()) {
    if (points_by_curve[curve_i].contains(point_index)) {
      return curve_i;
    }
  }
  return -1;
}

int paintcurve_active_curve_get(const PaintCurve *pc)
{
  if (pc == nullptr) {
    return 0;
  }
  const bke::CurvesGeometry &geom = pc->geometry.wrap();
  const int curves_num = paintcurve_geometry_runtime_is_initialized(geom) ? geom.curves_num() : 0;
  if (curves_num == 0) {
    return 0;
  }
  return std::clamp(pc->active_curve, 0, curves_num - 1);
}

int paintcurve_geometry_add_spline(bke::CurvesGeometry &geom, const int point_num)
{
  if (point_num <= 0) {
    return -1;
  }
  if (!paintcurve_geometry_runtime_is_initialized(geom)) {
    /* Zeroed DNA memory: `resize` and the attribute accessors below would dereference the missing
     * runtime. Start the geometry the way a fresh paint curve is built first. */
    paintcurve_geometry_init_bezier(geom, 0);
  }
  const int old_points = geom.points_num();
  const int old_curves = geom.curves_num();
  geom.resize(old_points + point_num, old_curves + 1);
  /* `resize` sets curve_offsets[0] = 0 and curve_offsets[new_curves_num] = new_points_num.
   * For the new spline, we need to set its starting offset. */
  geom.offsets_for_write()[old_curves] = old_points;
  geom.fill_curve_types(CURVE_TYPE_BEZIER);
  geom.handle_types_left_for_write().slice(old_points, point_num).fill(BEZIER_HANDLE_AUTO);
  geom.handle_types_right_for_write().slice(old_points, point_num).fill(BEZIER_HANDLE_AUTO);
  geom.resolution_for_write()[old_curves] = PAINT_CURVE_NUM_SEGMENTS;
  geom.tag_topology_changed();
  return old_curves;
}

float3 paintcurve_geom_get_surface_normal(const bke::CurvesGeometry &geom, const int point_index)
{
  const bke::AttributeAccessor attrs = geom.attributes();
  const VArray<float3> normals = *attrs.lookup_or_default<float3>(
      bke::CURVE_PATCH_ATTR_SURFACE_NORMAL, bke::AttrDomain::Point, float3(0.0f, 0.0f, 1.0f));
  return normals[point_index];
}

void paintcurve_geom_set_surface_normal(bke::CurvesGeometry &geom,
                                        const int point_index,
                                        const float3 normal)
{
  bke::MutableAttributeAccessor attrs = geom.attributes_for_write();
  const bool existed = attrs.contains(bke::CURVE_PATCH_ATTR_SURFACE_NORMAL);
  bke::SpanAttributeWriter<float3> normals = attrs.lookup_or_add_for_write_span<float3>(
      bke::CURVE_PATCH_ATTR_SURFACE_NORMAL, bke::AttrDomain::Point);
  if (!existed) {
    /* Padded points read as this default; a freshly added attribute is zero-filled, which would
     * turn a write to ONE point into (0, 0, 0) normals for every other point. */
    normals.span.fill(float3(0.0f, 0.0f, 1.0f));
  }
  const float len = math::length(normal);
  normals.span[point_index] = (len > 1e-6f) ? (normal / len) : float3(0.0f, 0.0f, 1.0f);
  normals.finish();
}

MutableSpan<float> paintcurve_geom_radius_for_write(bke::CurvesGeometry &geom)
{
  bke::MutableAttributeAccessor attrs = geom.attributes_for_write();
  if (!attrs.contains("radius")) {
    bke::SpanAttributeWriter<float> radii = attrs.lookup_or_add_for_write_span<float>(
        "radius", bke::AttrDomain::Point);
    if (radii) {
      /* Paint curves use 1.0 = full brush size. `radius_for_write()` would materialize the
       * hair-oriented 0.01 default instead, silently shrinking every existing point. */
      radii.span.fill(PAINT_CURVE_RADIUS_DEFAULT);
      radii.finish();
    }
  }
  return geom.radius_for_write();
}

float paintcurve_geom_radius_get(const bke::CurvesGeometry &geom, const int index)
{
  if (!paintcurve_geometry_is_valid(geom) || index < 0 || index >= geom.points_num()) {
    return PAINT_CURVE_RADIUS_DEFAULT;
  }
  const VArray<float> radii = *geom.attributes().lookup_or_default<float>(
      "radius", bke::AttrDomain::Point, PAINT_CURVE_RADIUS_DEFAULT);
  return max_ff(radii[index], 0.0f);
}

void paintcurve_geometry_points_set(bke::CurvesGeometry &geom,
                                    const Span<float3> positions,
                                    const Span<float> radii,
                                    const bool cyclic)
{
  if (!radii.is_empty() && radii.size() != positions.size()) {
    return;
  }
  /* Leaves exactly the state the paint curve operators expect of a fresh curve: one bezier spline,
   * the paint-curve resolution and AUTO handle types. Reassigning the geometry outright is what
   * makes this a rebuild rather than an edit -- every previous attribute goes with it. */
  paintcurve_geometry_init_bezier(geom, int(positions.size()));
  if (positions.is_empty()) {
    return;
  }

  geom.positions_for_write().copy_from(positions);
  MutableSpan<float> dst_radii = paintcurve_geom_radius_for_write(geom);
  if (radii.is_empty()) {
    dst_radii.fill(PAINT_CURVE_RADIUS_DEFAULT);
  }
  else {
    /* Clamped here, not trusted from the caller: the radius writers all clamp to non-negative and
     * a batch rebuild must not leave a negative radius the per-point API would refuse. */
    for (const int i : dst_radii.index_range()) {
      dst_radii[i] = max_ff(radii[i], 0.0f);
    }
  }
  if (cyclic) {
    geom.cyclic_for_write().fill(true);
    /* `cyclic` is topology, and the initializer tagged before it was written. */
    geom.tag_topology_changed();
  }

  /* The handle position attributes have to exist before the recompute, which otherwise returns
   * silently and leaves the bezier collapsed at the origin. One call for the whole curve is the
   * point of this function. */
  geom.handle_positions_left_for_write();
  geom.handle_positions_right_for_write();
  geom.calculate_bezier_auto_handles();
  geom.calculate_bezier_aligned_handles();
  geom.tag_positions_changed();
}

void paintcurve_geometry_init_bezier(bke::CurvesGeometry &geom, const int point_num)
{
  /* Zeroed DNA memory was never constructed: assigning to it would run the destructor (and the
   * move assignment) on an object whose lifetime never began. Placement-new starts it instead. */
  if (paintcurve_geometry_runtime_is_initialized(geom)) {
    geom = bke::CurvesGeometry(point_num, point_num > 0 ? 1 : 0);
  }
  else {
    new (&geom) bke::CurvesGeometry(point_num, point_num > 0 ? 1 : 0);
  }
  if (point_num == 0) {
    return;
  }

  geom.offsets_for_write()[0] = 0;
  geom.offsets_for_write()[1] = point_num;
  geom.fill_curve_types(CURVE_TYPE_BEZIER);
  geom.resolution_for_write().fill(PAINT_CURVE_NUM_SEGMENTS);
  geom.handle_types_left_for_write().fill(BEZIER_HANDLE_AUTO);
  geom.handle_types_right_for_write().fill(BEZIER_HANDLE_AUTO);
  /* A new paint curve starts with nothing selected, and in the curves selection model that has to
   * be written out: an ABSENT selection attribute means everything IS selected. See the note on
   * the Per-Point Selection Attributes section below. */
  paintcurve_geom_set_all_selection(geom, 0);
  geom.tag_topology_changed();
}

void BKE_paint_curve_update_after_edit(PaintCurve *pc)
{
  if (pc == nullptr || !paintcurve_geometry_is_valid(pc->geometry.wrap())) {
    return;
  }
  bke::CurvesGeometry &geom = pc->geometry.wrap();
  /* Both calls silently early-out when the handle POSITION attributes were never created, so a
   * geometry that only ever had handle types is left alone rather than half-updated. */
  geom.calculate_bezier_auto_handles();
  geom.calculate_bezier_aligned_handles();
  geom.tag_positions_changed();
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Point Insert & Remove Primitives
 * \{ */

void paintcurve_geometry_remove_points(bke::CurvesGeometry &geom,
                                       const IndexMask &points_to_remove,
                                       const bool stamp_seed_ensure)
{
  if (!paintcurve_geometry_is_valid(geom) || points_to_remove.is_empty()) {
    return;
  }

  /* Materialize the stable stamp seed first: `remove_points` carries the attribute generically, so
   * the surviving points keep their draws instead of inheriting a neighbor's. A caller batching
   * many removals with the seed work disabled materializes it once up front instead. */
  if (stamp_seed_ensure) {
    paintcurve_geom_stamp_seed_ensure(geom);
  }

  /* Use the built-in CurvesGeometry remove_points method. */
  geom.remove_points(points_to_remove, {});

  /* Remove any curves that are now empty. */
  const OffsetIndices<int> points_by_curve = geom.points_by_curve();
  Vector<int> curves_to_remove;
  for (const int curve_i : geom.curves_range()) {
    if (points_by_curve[curve_i].is_empty()) {
      curves_to_remove.append(curve_i);
    }
  }

  if (!curves_to_remove.is_empty()) {
    IndexMaskMemory memory;
    const IndexMask curves_mask = IndexMask::from_indices<int>(curves_to_remove.as_span(), memory);
    geom.remove_curves(curves_mask, {});
  }

  /* One owner for the post-removal fixup: every caller (interactive Delete, Curve Patch actions,
   * the RNA point_remove) leaves the geometry in the same state without having to remember it. */
  paintcurve_geometry_after_remove_points(geom);
}

void paintcurve_geometry_after_remove_points(bke::CurvesGeometry &geom)
{
  geom.calculate_bezier_auto_handles();
  geom.calculate_bezier_aligned_handles();
  geom.tag_topology_changed();
}

int8_t paintcurve_aligned_or_free_handle_type(const int8_t handle_type)
{
  switch (handle_type) {
    case BEZIER_HANDLE_FREE:
      return BEZIER_HANDLE_FREE;
    case BEZIER_HANDLE_AUTO:
      return BEZIER_HANDLE_ALIGN;
    case BEZIER_HANDLE_VECTOR:
      return BEZIER_HANDLE_FREE;
    case BEZIER_HANDLE_ALIGN:
      return BEZIER_HANDLE_ALIGN;
  }
  BLI_assert_unreachable();
  return BEZIER_HANDLE_FREE;
}

/** Whether the insert path shifts this per-point attribute (or resets it) by hand. */
static bool paintcurve_point_attribute_handled_by_insert(const StringRef name)
{
  if (name.startswith("paintcurve_")) {
    return true;
  }
  static const std::array<StringRef, 9> handled = {"position",
                                                   "radius",
                                                   "handle_left",
                                                   "handle_right",
                                                   "handle_type_left",
                                                   "handle_type_right",
                                                   ".selection",
                                                   ".selection_handle_left",
                                                   ".selection_handle_right"};
  return std::find(handled.begin(), handled.end(), name) != handled.end();
}

/**
 * Shift every per-point attribute the insert path does not name above, so caller-defined data (e.g.
 * a `weight` attribute a script added) moves with its point instead of staying at the old index.
 * The new point starts from the attribute type's default (zero for the built-in curve types).
 *
 * Must run after the resize by one point: the old values still sit at their pre-insert indices and
 * the tail entry is uninitialized.
 */
static void paintcurve_shift_custom_point_attributes(bke::CurvesGeometry &geom,
                                                     const int old_total,
                                                     const int insert_index)
{
  bke::MutableAttributeAccessor attributes = geom.attributes_for_write();
  attributes.foreach_attribute([&](const bke::AttributeIter &iter) {
    if (iter.domain != bke::AttrDomain::Point) {
      return;
    }
    if (iter.storage_type == bke::AttrStorageType::Single) {
      /* One value for every point: the resize already applied it to the new point. */
      return;
    }
    if (paintcurve_point_attribute_handled_by_insert(iter.name)) {
      return;
    }
    bke::GSpanAttributeWriter attribute = attributes.lookup_for_write_span(iter.name);
    if (!attribute) {
      return;
    }
    GMutableSpan span = attribute.span;
    for (int i = old_total - 1; i >= insert_index; i--) {
      span.type().copy_assign(span[i], span[i + 1]);
    }
    span.type().value_initialize(span[insert_index]);
    attribute.finish();
  });
}

int paintcurve_geometry_insert_point_at(bke::CurvesGeometry &geom,
                                        const PaintCurvePointInsertParams &params)
{
  /* Refused rather than asserted: the index reaches this from a script through RNA, and a
   * zeroed geometry has no accessors to read. */
  if (!paintcurve_geometry_runtime_is_initialized(geom) || params.owner_curve < 0 ||
      params.owner_curve >= geom.curves_num())
  {
    return -1;
  }
  const int old_total = geom.points_num();
  const int insert_index = params.global_index;
  /* The owner range is checked before the resize: `resize` below keeps the curve count, so the
   * offsets still hold their pre-insert values either way. */
  const IndexRange owner_range = geom.points_by_curve()[params.owner_curve];
  if (insert_index < owner_range.start() || insert_index > owner_range.one_after_last()) {
    return -1;
  }
  /* The neighbor indices reach the junction fixups as raw array indices. -1 means "no neighbor";
   * anything at or past the old point count cannot name a point and would write out of bounds. */
  if (params.prev_point_index >= old_total || params.next_point_index >= old_total) {
    return -1;
  }

  /* The shift loop below only covers the built-in attributes it names, so surface normals are
   * moved separately. Gathered before the resize and written back after the mutable spans are
   * done: adding an attribute while they are alive would invalidate them. */
  Vector<float3> normals_shifted;
  normals_shifted.reserve(old_total + 1);
  for (const int i : IndexRange(old_total)) {
    normals_shifted.append(paintcurve_geom_get_surface_normal(geom, i));
  }
  normals_shifted.insert(insert_index, params.surface_normal);

  geom.resize(old_total + 1, geom.curves_num());

  /* Shift the offsets of the splines after the owner (the owner's range only grows at its end),
   * plus the sentinel: `resize` with the same curve count skips the sentinel update. */
  MutableSpan<int> offsets = geom.offsets_for_write();
  for (int ci = params.owner_curve + 1; ci <= geom.curves_num(); ci++) {
    offsets[ci]++;
  }

  {
    /* Shift point attributes to make room at insert_index. Scoped so the fresh accessor calls
     * after the attribute adds below cannot be confused with these (now invalidated) spans.
     * The radius helper can ADD the attribute, so it runs before the other spans are taken. */
    MutableSpan<float> radii = paintcurve_geom_radius_for_write(geom);
    MutableSpan<float3> positions = geom.positions_for_write();
    MutableSpan<float3> handles_left = geom.handle_positions_left_for_write();
    MutableSpan<float3> handles_right = geom.handle_positions_right_for_write();
    MutableSpan<int8_t> types_left = geom.handle_types_left_for_write();
    MutableSpan<int8_t> types_right = geom.handle_types_right_for_write();
    for (int i = old_total; i > insert_index; i--) {
      positions[i] = positions[i - 1];
      handles_left[i] = handles_left[i - 1];
      handles_right[i] = handles_right[i - 1];
      types_left[i] = types_left[i - 1];
      types_right[i] = types_right[i - 1];
      radii[i] = radii[i - 1];
    }
  }

  /* The attributes the shift above does not name (caller-defined per-point data) move here,
   * before the stamp-attribute adds below invalidate this pass's accessors. */
  paintcurve_shift_custom_point_attributes(geom, old_total, insert_index);

  /* Index of the far neighbor after the shift: a pre-insert index at or past the insertion moved
   * up by one. On the closing segment of a cyclic spline that neighbor is the spline's FIRST
   * point, which sits before the insertion and therefore does not shift; assuming the shifted
   * index there would write into whatever point follows the spline -- the first control point of
   * the next spline, if any. */
  const int next_shifted = params.next_point_index >= insert_index ? params.next_point_index + 1 :
                                                                     params.next_point_index;

  /* Curve Patch per-point stamp attributes (strength, angle, texture, opacity, falloff) and the
   * stable stamp seed: shift the trailing values over and give the new point interpolated ones.
   * The neighbor indices still name their pre-insert values, which the shift above did not move
   * (the stamp attributes were not part of it). */
  paintcurve_geom_stamp_attrs_insert(geom,
                                     insert_index,
                                     params.prev_point_index,
                                     params.next_point_index,
                                     params.stamp_t,
                                     params.stamp_seed_ensure);

  for (const int i : normals_shifted.index_range()) {
    paintcurve_geom_set_surface_normal(geom, i, normals_shifted[i]);
  }

  /* The new point sits where the caller asked. Fresh accessor calls: the attribute adds above
   * invalidated the spans taken before them. The radius attribute already exists by now, so the
   * helper cannot add anything here; keep it first for the same reason as the shift block. */
  MutableSpan<float> radii = paintcurve_geom_radius_for_write(geom);
  MutableSpan<float3> positions = geom.positions_for_write();
  MutableSpan<float3> handles_left = geom.handle_positions_left_for_write();
  MutableSpan<float3> handles_right = geom.handle_positions_right_for_write();
  MutableSpan<int8_t> types_left = geom.handle_types_left_for_write();
  MutableSpan<int8_t> types_right = geom.handle_types_right_for_write();
  positions[insert_index] = params.position;
  handles_left[insert_index] = params.handle_position_left ? *params.handle_position_left :
                                                             params.position;
  handles_right[insert_index] = params.handle_position_right ? *params.handle_position_right :
                                                               params.position;
  types_left[insert_index] = params.handle_type_left;
  types_right[insert_index] = params.handle_type_right;
  radii[insert_index] = params.radius;

  /* Junction fixups on the neighbors the new point attaches to: the caller's type rule, plus the
   * optional outer-handle positions a caller computed for the split (the segment insert's de
   * Casteljau results). */
  if (params.prev_point_index >= 0) {
    switch (params.prev_junction) {
      case PaintCurveJunctionMode::AlignedOrFree:
        types_right[params.prev_point_index] = paintcurve_aligned_or_free_handle_type(
            types_right[params.prev_point_index]);
        break;
      case PaintCurveJunctionMode::Vector:
        types_right[params.prev_point_index] = BEZIER_HANDLE_VECTOR;
        break;
      case PaintCurveJunctionMode::None:
        break;
    }
    if (params.prev_right_handle_position != nullptr) {
      handles_right[params.prev_point_index] = *params.prev_right_handle_position;
    }
  }
  if (params.next_point_index >= 0) {
    switch (params.next_junction) {
      case PaintCurveJunctionMode::AlignedOrFree:
        types_left[next_shifted] = paintcurve_aligned_or_free_handle_type(
            types_left[next_shifted]);
        break;
      case PaintCurveJunctionMode::Vector:
        types_left[next_shifted] = BEZIER_HANDLE_VECTOR;
        break;
      case PaintCurveJunctionMode::None:
        break;
    }
    if (params.next_left_handle_position != nullptr) {
      handles_left[next_shifted] = *params.next_left_handle_position;
    }
  }

  /* The shift loop does not move the selection attribute: clear it, or the points that moved keep
   * a highlight naming nothing -- the same reset every insert path does. */
  paintcurve_geom_set_all_selection(geom, 0);
  paintcurve_geom_set_selection(geom, insert_index, params.new_point_selection);

  geom.calculate_bezier_auto_handles();
  geom.calculate_bezier_aligned_handles();
  geom.tag_positions_changed();

  return insert_index;
}

void paintcurve_geometry_add_point(bke::CurvesGeometry &geom,
                                   const float3 co,
                                   const float3 surface_normal,
                                   const bool create_new_spline,
                                   int &active_curve,
                                   int &add_index,
                                   const bool stamp_seed_ensure)
{
  if (create_new_spline) {
    active_curve = paintcurve_geometry_add_spline(geom, 1);
    const int new_point = geom.points_num() - 1;
    /* The same fresh-placement state #paintcurve_geometry_insert_point_at writes for an insert
     * into an existing spline. */
    geom.positions_for_write()[new_point] = co;
    geom.handle_positions_left_for_write()[new_point] = co;
    geom.handle_positions_right_for_write()[new_point] = co;
    geom.handle_types_left_for_write()[new_point] = BEZIER_HANDLE_ALIGN;
    geom.handle_types_right_for_write()[new_point] = BEZIER_HANDLE_ALIGN;
    paintcurve_geom_radius_for_write(geom)[new_point] = PAINT_CURVE_RADIUS_DEFAULT;
    paintcurve_geom_set_surface_normal(geom, new_point, surface_normal);
    /* A new spline brings no neighbors for the per-point look attributes to inherit from, so the
     * shared insert helper gives the point the documented defaults. Without this the attributes
     * an earlier spline materialized would grow with raw zero-fill here (strength 0, not 1). */
    paintcurve_geom_stamp_attrs_insert(geom, new_point, -1, -1, 0.5f, stamp_seed_ensure);
    /* Prepending — select left handle for next placement. */
    paintcurve_geom_set_all_selection(geom, 0);
    paintcurve_geom_set_selection(geom, new_point, PAINT_CURVE_SEL_HANDLE_LEFT);
    add_index = 1;
    geom.calculate_bezier_auto_handles();
    geom.calculate_bezier_aligned_handles();
    geom.tag_positions_changed();
    return;
  }

  const OffsetIndices<int> pbc = geom.points_by_curve();
  const IndexRange spline_range = pbc[active_curve];
  const int old_spline_size = int(spline_range.size());
  const int add_index_in_spline = std::clamp(add_index, 0, old_spline_size);
  const int global_insert_idx = spline_range.start() + add_index_in_spline;

  PaintCurvePointInsertParams params;
  params.owner_curve = active_curve;
  params.global_index = global_insert_idx;
  params.position = co;
  params.surface_normal = surface_normal;
  /* Stamp neighbors are spline-local: a point added at the start of a spline takes the defaults
   * rather than the previous spline's last point's values. */
  params.prev_point_index = add_index_in_spline > 0 ? global_insert_idx - 1 : -1;
  params.next_point_index = add_index_in_spline < old_spline_size ? global_insert_idx : -1;
  /* Preserve junction handle types when extending an existing spline: inserting after a point
   * fixes that point's right handle, prepending before one fixes the next point's left handle.
   * A one-point spline has no existing segment to preserve, so prepending leaves its single old
   * point's handle type alone (matching the pre-refactor behavior). */
  params.prev_junction = (add_index_in_spline > 0) ? PaintCurveJunctionMode::AlignedOrFree :
                                                     PaintCurveJunctionMode::None;
  params.next_junction = (add_index_in_spline == 0 && old_spline_size > 1) ?
                             PaintCurveJunctionMode::AlignedOrFree :
                             PaintCurveJunctionMode::None;
  /* Appending — select right handle for next placement; prepending — select left handle. */
  params.new_point_selection = (add_index_in_spline != 0) ? PAINT_CURVE_SEL_HANDLE_RIGHT :
                                                            PAINT_CURVE_SEL_HANDLE_LEFT;
  params.stamp_seed_ensure = stamp_seed_ensure;
  paintcurve_geometry_insert_point_at(geom, params);

  /* Advance add_index within the active spline for the next click (against the post-insert
   * topology). */
  const int spline_size = geom.points_by_curve()[active_curve].size();
  add_index = (add_index_in_spline || spline_size == 1) ? (add_index_in_spline + 1) : 0;
}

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
Span<StringRef> paintcurve_selection_attribute_names()
{
  static const std::array<StringRef, 3> names = {
      ".selection_handle_left", ".selection", ".selection_handle_right"};
  return names;
}

/* The paint-curve selection attributes are boolean and live on the point domain. `ed::curves`
 * (`curves_selection.cc`) has the general ensure/fill helpers, but blenkernel cannot depend on
 * the editors module, so these two mirror its behavior for exactly that case: an existing
 * attribute is reused as-is, a wrong-domain one is replaced, and a new one is created "everything
 * selected" (the state an absent attribute reads as to every other curves reader). */

static bke::GSpanAttributeWriter paintcurve_ensure_selection_attribute(
    bke::CurvesGeometry &curves, const StringRef name)
{
  bke::MutableAttributeAccessor attributes = curves.attributes_for_write();
  if (attributes.contains(name)) {
    bke::GSpanAttributeWriter selection_attr = attributes.lookup_for_write_span(name);
    /* Check domain type. */
    if (selection_attr.domain == bke::AttrDomain::Point) {
      return selection_attr;
    }
    selection_attr.finish();
    attributes.remove(name);
  }
  attributes.add(name, bke::AttrDomain::Point, bke::AttrType::Bool, bke::AttributeInitValue(true));
  return attributes.lookup_for_write_span(name);
}

static void paintcurve_fill_selection(bke::GSpanAttributeWriter &selection, const bool value)
{
  if (selection.span.type().is<bool>()) {
    selection.span.typed<bool>().fill(value);
  }
  else if (selection.span.type().is<float>()) {
    selection.span.typed<float>().fill(value ? 1.0f : 0.0f);
  }
}

uint8_t paintcurve_geom_get_selection(const bke::CurvesGeometry &geom, const int point_index)
{
  const bke::AttributeAccessor attrs = geom.attributes();
  uint8_t flags = 0;
  uint8_t bit = PAINT_CURVE_SEL_HANDLE_LEFT;
  for (const StringRef name : paintcurve_selection_attribute_names()) {
    /* Default true, matching every other reader of these attributes. */
    const VArray<bool> sel = *attrs.lookup_or_default<bool>(name, bke::AttrDomain::Point, true);
    if (sel[point_index]) {
      flags |= bit;
    }
    bit = uint8_t(bit << 1);
  }
  return flags;
}

void paintcurve_geom_set_selection(bke::CurvesGeometry &geom,
                                   const int point_index,
                                   const uint8_t flags)
{
  uint8_t bit = PAINT_CURVE_SEL_HANDLE_LEFT;
  for (const StringRef name : paintcurve_selection_attribute_names()) {
    bke::GSpanAttributeWriter sel = paintcurve_ensure_selection_attribute(geom, name);
    sel.span.typed<bool>()[point_index] = (flags & bit) != 0;
    sel.finish();
    bit = uint8_t(bit << 1);
  }
}

void paintcurve_geom_set_all_selection(bke::CurvesGeometry &geom, const uint8_t flags)
{
  if (!paintcurve_geometry_is_valid(geom) || geom.points_num() == 0) {
    return;
  }
  uint8_t bit = PAINT_CURVE_SEL_HANDLE_LEFT;
  for (const StringRef name : paintcurve_selection_attribute_names()) {
    /* Written rather than removed even when clearing: absent means SELECTED to every other reader
     * of these attributes (see the note above this section). */
    bke::GSpanAttributeWriter sel = paintcurve_ensure_selection_attribute(geom, name);
    paintcurve_fill_selection(sel, (flags & bit) != 0);
    sel.finish();
    bit = uint8_t(bit << 1);
  }
}

bool paintcurve_geom_any_selected(const bke::CurvesGeometry &geom)
{
  if (!paintcurve_geometry_is_valid(geom)) {
    return false;
  }
  const bke::AttributeAccessor attrs = geom.attributes();
  for (const StringRef name : paintcurve_selection_attribute_names()) {
    const VArray<bool> sel = *attrs.lookup_or_default<bool>(name, bke::AttrDomain::Point, true);
    for (const int i : geom.points_range()) {
      if (sel[i]) {
        return true;
      }
    }
  }
  return false;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Curve Patch Per-Point Stamp Attributes
 *
 * The per-point stamp overrides the POINTS stamp layout reads (#CURVE_PATCH_ATTR_STAMP_STRENGTH,
 * #CURVE_PATCH_ATTR_STAMP_ANGLE, #CURVE_PATCH_ATTR_STAMP_TEXTURE). A missing attribute reads as
 * its documented default -- that is what keeps curves authored before these existed working --
 * and each is created lazily, filled with its default, on the first write.
 * \{ */

/* Read one per-point stamp value with its default for absent attributes. */
template<typename T>
static T paintcurve_stamp_attr_get(const bke::CurvesGeometry &geom,
                                   const StringRefNull name,
                                   const int point_index,
                                   const T default_value)
{
  const VArray<T> values = *geom.attributes().lookup_or_default<T>(
      name, bke::AttrDomain::Point, default_value);
  return values[point_index];
}

/* Write one per-point stamp value, creating the attribute filled with its default on first
 * write (a freshly added attribute holds zero-fill, which is NOT the strength default). */
template<typename T>
static void paintcurve_stamp_attr_set(bke::CurvesGeometry &geom,
                                      const StringRefNull name,
                                      const int point_index,
                                      const T value,
                                      const T default_value)
{
  bke::MutableAttributeAccessor attrs = geom.attributes_for_write();
  const bool existed = attrs.contains(name);
  bke::SpanAttributeWriter<T> attr = attrs.lookup_or_add_for_write_span<T>(name,
                                                                          bke::AttrDomain::Point);
  if (!attr) {
    return;
  }
  if (!existed) {
    attr.span.fill(default_value);
  }
  attr.span[point_index] = value;
  attr.finish();
}

/* Shift the per-point stamp values right of `insert_index` over by one and write the new point's
 * value. Call AFTER the geometry was resized by one point: the old values still sit at their
 * pre-insert indices, and the tail entry is garbage. A newly created attribute is default-filled
 * across the old points, so the shift carries defaults right of the insertion. */
template<typename T>
static void paintcurve_stamp_attr_insert(bke::MutableAttributeAccessor &attrs,
                                         const StringRefNull name,
                                         const T default_value,
                                         const int old_total,
                                         const int insert_index,
                                         const T new_value)
{
  const bool existed = attrs.contains(name);
  bke::SpanAttributeWriter<T> attr = attrs.lookup_or_add_for_write_span<T>(name,
                                                                          bke::AttrDomain::Point);
  if (!attr) {
    return;
  }
  BLI_assert(attr.span.size() == old_total + 1);
  if (!existed) {
    attr.span.drop_back(1).fill(default_value);
  }
  for (int i = old_total - 1; i >= insert_index; i--) {
    attr.span[i + 1] = attr.span[i];
  }
  attr.span[insert_index] = new_value;
  attr.finish();
}

float paintcurve_geom_stamp_strength_get(const bke::CurvesGeometry &geom, const int point_index)
{
  if (!paintcurve_geometry_is_valid(geom) || point_index < 0 ||
      point_index >= geom.points_num())
  {
    return 1.0f;
  }
  return paintcurve_stamp_attr_get<float>(
      geom, bke::CURVE_PATCH_ATTR_STAMP_STRENGTH, point_index, 1.0f);
}

void paintcurve_geom_stamp_strength_set(bke::CurvesGeometry &geom,
                                        const int point_index,
                                        const float strength)
{
  if (!paintcurve_geometry_is_valid(geom) || point_index < 0 ||
      point_index >= geom.points_num())
  {
    return;
  }
  paintcurve_stamp_attr_set<float>(geom,
                                   bke::CURVE_PATCH_ATTR_STAMP_STRENGTH,
                                   point_index,
                                   math::clamp(strength, 0.0f, 1.0f),
                                   1.0f);
}

float paintcurve_geom_stamp_angle_get(const bke::CurvesGeometry &geom, const int point_index)
{
  if (!paintcurve_geometry_is_valid(geom) || point_index < 0 ||
      point_index >= geom.points_num())
  {
    return 0.0f;
  }
  return paintcurve_stamp_attr_get<float>(
      geom, bke::CURVE_PATCH_ATTR_STAMP_ANGLE, point_index, 0.0f);
}

void paintcurve_geom_stamp_angle_set(bke::CurvesGeometry &geom,
                                     const int point_index,
                                     const float angle)
{
  if (!paintcurve_geometry_is_valid(geom) || point_index < 0 ||
      point_index >= geom.points_num())
  {
    return;
  }
  /* Normalized to (-PI, PI] so a drag accumulation cannot drift out of any range checks or grow
   * the stored numbers without bound. */
  float wrapped = std::fmod(angle + float(M_PI), float(2.0 * M_PI));
  if (wrapped <= 0.0f) {
    wrapped += float(2.0 * M_PI);
  }
  paintcurve_stamp_attr_set<float>(
      geom, bke::CURVE_PATCH_ATTR_STAMP_ANGLE, point_index, wrapped - float(M_PI), 0.0f);
}

int paintcurve_geom_stamp_texture_get(const bke::CurvesGeometry &geom, const int point_index)
{
  if (!paintcurve_geometry_is_valid(geom) || point_index < 0 ||
      point_index >= geom.points_num())
  {
    return -1;
  }
  return paintcurve_stamp_attr_get<int>(
      geom, bke::CURVE_PATCH_ATTR_STAMP_TEXTURE, point_index, -1);
}

void paintcurve_geom_stamp_texture_set(bke::CurvesGeometry &geom,
                                       const int point_index,
                                       const int slot_index)
{
  if (!paintcurve_geometry_is_valid(geom) || point_index < 0 ||
      point_index >= geom.points_num())
  {
    return;
  }
  paintcurve_stamp_attr_set<int>(
      geom, bke::CURVE_PATCH_ATTR_STAMP_TEXTURE, point_index, slot_index, -1);
}

float paintcurve_geom_opacity_get(const bke::CurvesGeometry &geom, const int point_index)
{
  if (!paintcurve_geometry_is_valid(geom) || point_index < 0 ||
      point_index >= geom.points_num())
  {
    return 1.0f;
  }
  return paintcurve_stamp_attr_get<float>(
      geom, bke::CURVE_PATCH_ATTR_OPACITY, point_index, 1.0f);
}

void paintcurve_geom_opacity_set(bke::CurvesGeometry &geom,
                                 const int point_index,
                                 const float opacity)
{
  if (!paintcurve_geometry_is_valid(geom) || point_index < 0 ||
      point_index >= geom.points_num())
  {
    return;
  }
  paintcurve_stamp_attr_set<float>(
      geom, bke::CURVE_PATCH_ATTR_OPACITY, point_index, math::clamp(opacity, 0.0f, 1.0f), 1.0f);
}

float paintcurve_geom_opacity_falloff_get(const bke::CurvesGeometry &geom, const int point_index)
{
  if (!paintcurve_geometry_is_valid(geom) || point_index < 0 ||
      point_index >= geom.points_num())
  {
    return 1.0f;
  }
  return paintcurve_stamp_attr_get<float>(
      geom, bke::CURVE_PATCH_ATTR_OPACITY_FALLOFF, point_index, 1.0f);
}

void paintcurve_geom_opacity_falloff_set(bke::CurvesGeometry &geom,
                                         const int point_index,
                                         const float falloff)
{
  if (!paintcurve_geometry_is_valid(geom) || point_index < 0 ||
      point_index >= geom.points_num())
  {
    return;
  }
  paintcurve_stamp_attr_set<float>(geom,
                                   bke::CURVE_PATCH_ATTR_OPACITY_FALLOFF,
                                   point_index,
                                   math::clamp(falloff, 0.0f, 100.0f),
                                   1.0f);
}

/* How a per-point stamp value is derived for a newly inserted point. `Linear` interpolates between
 * the bracketing points (an append with no next neighbor copies the previous); `ShortArc` does the
 * same for an angle and walks the SHORT arc, so a sweep through +/-PI does not spin the new point
 * the long way round; `Reset` gives a fresh point the default (a new point has no texture opinion
 * until the user gives it one). */
enum class StampAttrInterp {
  Linear,
  ShortArc,
  Reset,
};

/** One per-point look attribute, so adding another is one entry here rather than a fourth
 * hand-written copy of the shift-and-interpolate block. `type` selects the value branch in
 * #paintcurve_geom_stamp_attrs_insert; `default_*` is what an absent attribute reads as. */
struct StampAttrDesc {
  StringRefNull name;
  eCustomDataType type;
  StampAttrInterp interp;
  float default_float;
  int default_int;
};

static const StampAttrDesc paintcurve_stamp_attr_descs[] = {
    {bke::CURVE_PATCH_ATTR_STAMP_STRENGTH,
     CD_PROP_FLOAT,
     StampAttrInterp::Linear,
     1.0f,
     0},
    {bke::CURVE_PATCH_ATTR_STAMP_ANGLE,
     CD_PROP_FLOAT,
     StampAttrInterp::ShortArc,
     0.0f,
     0},
    {bke::CURVE_PATCH_ATTR_STAMP_TEXTURE,
     CD_PROP_INT32,
     StampAttrInterp::Reset,
     0.0f,
     -1},
    /* Opacity is not a stamp override, but it is a per-point look attribute and must survive an
     * insert/reverse the same way: a point added between two faded points fades with them. */
    {bke::CURVE_PATCH_ATTR_OPACITY,
     CD_PROP_FLOAT,
     StampAttrInterp::Linear,
     1.0f,
     0},
    /* Without its own entry the falloff array would not be shifted by an insert, leaving every
     * later point with its predecessor's reach. */
    {bke::CURVE_PATCH_ATTR_OPACITY_FALLOFF,
     CD_PROP_FLOAT,
     StampAttrInterp::Linear,
     1.0f,
     0},
};

void paintcurve_geom_stamp_seed_ensure(bke::CurvesGeometry &geom)
{
  if (!paintcurve_geometry_is_valid(geom)) {
    return;
  }
  bke::MutableAttributeAccessor attrs = geom.attributes_for_write();
  if (attrs.contains(bke::CURVE_PATCH_ATTR_STAMP_SEED)) {
    return;
  }
  bke::SpanAttributeWriter<int> attr = attrs.lookup_or_add_for_write_span<int>(
      bke::CURVE_PATCH_ATTR_STAMP_SEED, bke::AttrDomain::Point);
  if (!attr) {
    return;
  }
  /* Identity: point i keeps the index-keyed draws it had before the attribute existed. */
  for (const int i : attr.span.index_range()) {
    attr.span[i] = i;
  }
  attr.finish();
}

/* Shift #CURVE_PATCH_ATTR_STAMP_SEED across a topology insert and give the new point max+1, so
 * inserting before a point does not re-roll the draws of every point after it. The attribute is
 * materialized first (see #paintcurve_geom_stamp_seed_ensure), so every old point has a value. */
static void paintcurve_stamp_seed_insert(bke::MutableAttributeAccessor &attrs,
                                         const int old_total,
                                         const int insert_index)
{
  bke::SpanAttributeWriter<int> attr = attrs.lookup_for_write_span<int>(
      bke::CURVE_PATCH_ATTR_STAMP_SEED);
  if (!attr) {
    return;
  }
  BLI_assert(attr.span.size() == old_total + 1);
  int max_seed = -1;
  for (int i = 0; i < old_total; i++) {
    max_seed = std::max(max_seed, attr.span[i]);
  }
  const int new_seed = max_seed + 1;
  for (int i = old_total - 1; i >= insert_index; i--) {
    attr.span[i + 1] = attr.span[i];
  }
  attr.span[insert_index] = new_seed;
  attr.finish();
}

void paintcurve_geom_stamp_attrs_insert(bke::CurvesGeometry &geom,
                                        const int insert_index,
                                        const int prev_index,
                                        const int next_index,
                                        const float t,
                                        const bool stamp_seed_ensure)
{
  if (!paintcurve_geometry_is_valid(geom)) {
    return;
  }
  BLI_assert(insert_index >= 0 && insert_index < geom.points_num());
  const int old_total = geom.points_num() - 1;

  /* Materialize the seed across the OLD points before touching the attribute accessor below: the
   * identity fill would otherwise land on the already-resized span and double-shift. A caller
   * batching many inserts with the seed work disabled materializes it once up front instead. */
  if (stamp_seed_ensure) {
    paintcurve_geom_stamp_seed_ensure(geom);
  }

  bke::MutableAttributeAccessor attrs = geom.attributes_for_write();

  for (const StampAttrDesc &desc : paintcurve_stamp_attr_descs) {
    if (desc.type == CD_PROP_FLOAT) {
      float value = desc.default_float;
      if (prev_index >= 0) {
        const float prev = paintcurve_stamp_attr_get<float>(
            geom, desc.name, prev_index, desc.default_float);
        if (desc.interp == StampAttrInterp::ShortArc && next_index >= 0) {
          const float next = paintcurve_stamp_attr_get<float>(
              geom, desc.name, next_index, desc.default_float);
          const float delta = std::atan2(std::sin(next - prev), std::cos(next - prev));
          value = prev + delta * t;
        }
        else if (desc.interp == StampAttrInterp::Linear && next_index >= 0) {
          const float next = paintcurve_stamp_attr_get<float>(
              geom, desc.name, next_index, desc.default_float);
          value = math::interpolate(prev, next, t);
        }
        else {
          value = prev;
        }
      }
      paintcurve_stamp_attr_insert<float>(
          attrs, desc.name, desc.default_float, old_total, insert_index, value);
    }
    else {
      paintcurve_stamp_attr_insert<int>(
          attrs, desc.name, desc.default_int, old_total, insert_index, desc.default_int);
    }
  }

  paintcurve_stamp_seed_insert(attrs, old_total, insert_index);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name PaintCurve Point Operations
 *
 * One control point of the embedded geometry, addressed by its GLOBAL point index: the same index
 * space #BKE_paint_curve_point_add returns, where points of every spline sit in storage order. The
 * reads answer the per-attribute default on an index they cannot resolve (the same "callers may
 * query freely" contract the stamp attributes have); the writes and the topology edits below
 * answer false for one instead, so a script can tell a typo'd index from a hit.
 * \{ */

float BKE_paint_curve_point_radius_get(const PaintCurve *pc, const int index)
{
  if (pc == nullptr) {
    return PAINT_CURVE_RADIUS_DEFAULT;
  }
  /* One read-back contract for BKE, editors and RNA: absent means the paint-curve default, NOT
   * #blender::bke::CurvesGeometry::radius()'s hair-oriented 0.01. */
  return paintcurve_geom_radius_get(pc->geometry.wrap(), index);
}

bool BKE_paint_curve_point_radius_set(PaintCurve *pc, const int index, const float radius)
{
  if (pc == nullptr) {
    return false;
  }
  bke::CurvesGeometry &geom = pc->geometry.wrap();
  if (!paintcurve_geometry_is_valid(geom) || index < 0 || index >= geom.points_num()) {
    return false;
  }
  /* The radius only feeds the stroke spacing and the patch build; the same write the radius slide
   * performs (`paint_curve_slide.cc`), with the same position tag. */
  paintcurve_geom_radius_for_write(geom)[index] = max_ff(radius, 0.0f);
  geom.tag_positions_changed();
  return true;
}

float BKE_paint_curve_point_opacity_get(const PaintCurve *pc, const int index)
{
  if (pc == nullptr) {
    return 1.0f;
  }
  return paintcurve_geom_opacity_get(pc->geometry.wrap(), index);
}

bool BKE_paint_curve_point_opacity_set(PaintCurve *pc, const int index, const float opacity)
{
  if (pc == nullptr) {
    return false;
  }
  bke::CurvesGeometry &geom = pc->geometry.wrap();
  if (!paintcurve_geometry_is_valid(geom) || index < 0 || index >= geom.points_num()) {
    return false;
  }
  /* Creates the `paintcurve_opacity` attribute lazily, clamped to [0, 1]. */
  paintcurve_geom_opacity_set(geom, index, opacity);
  return true;
}

float BKE_paint_curve_point_opacity_falloff_get(const PaintCurve *pc, const int index)
{
  if (pc == nullptr) {
    return 1.0f;
  }
  return paintcurve_geom_opacity_falloff_get(pc->geometry.wrap(), index);
}

bool BKE_paint_curve_point_opacity_falloff_set(PaintCurve *pc,
                                               const int index,
                                               const float falloff)
{
  if (pc == nullptr) {
    return false;
  }
  bke::CurvesGeometry &geom = pc->geometry.wrap();
  if (!paintcurve_geometry_is_valid(geom) || index < 0 || index >= geom.points_num()) {
    return false;
  }
  /* Creates the `paintcurve_point_opacity_falloff` attribute lazily, clamped to [0, 100]. */
  paintcurve_geom_opacity_falloff_set(geom, index, falloff);
  return true;
}

int BKE_paint_curve_point_insert(PaintCurve *pc,
                                 const int index,
                                 const float position[3],
                                 const float radius,
                                 const bool restamp)
{
  if (pc == nullptr || index < 0) {
    return -1;
  }
  bke::CurvesGeometry &geom = pc->geometry.wrap();
  const bool create_new_spline = !paintcurve_geometry_is_valid(geom);

  int active_curve = create_new_spline ? 0 : paintcurve_active_curve_get(pc);
  /* An index at or past the end (or on an empty geometry) appends to the active spline, exactly
   * what #BKE_paint_curve_point_add does; any other index lands on the point's own spline,
   * at the point's own local offset, so every existing point keeps its index up to the insertion
   * and shifts by one past it. */
  int insert_local = create_new_spline ? 0 : int(geom.points_by_curve()[active_curve].size());
  if (!create_new_spline && index < geom.points_num()) {
    const int owner = paintcurve_curve_of_point_from_geometry(geom, index);
    if (owner >= 0) {
      active_curve = owner;
      insert_local = index - geom.points_by_curve()[owner].start();
    }
  }

  /* #paintcurve_geometry_add_point advances its `add_index` cursor in place, so the local offset
   * the caller asked for is snapshotted here; the global index of the new point comes from the
   * POST-call topology below, which is also why the create-new-spline case never reads the
   * geometry before the call (a never-initialized one has no accessors to read). The stable stamp
   * seed follows `restamp`: a caller applying many mutations with restamp disabled materializes it
   * once up front instead. */
  int add_index = insert_local;
  paintcurve_geometry_add_point(geom,
                                float3(position),
                                float3(0.0f, 0.0f, 1.0f),
                                create_new_spline,
                                active_curve,
                                add_index,
                                restamp);

  pc->active_curve = active_curve;
  pc->add_index = add_index;

  const int point_index = create_new_spline ? geom.points_by_curve()[active_curve].last() :
                            geom.points_by_curve()[active_curve].first() + insert_local;

  /* #paintcurve_geometry_add_point fills 1.0, this overrides it with the caller's value, then the
   * same AUTO handles #BKE_paint_curve_point_add gives: a script supplies positions and
   * nothing else, and ALIGN ones left at the point would make the curve a polyline. */
  paintcurve_geom_radius_for_write(geom)[point_index] = max_ff(radius, 0.0f);
  geom.handle_types_left_for_write()[point_index] = BEZIER_HANDLE_AUTO;
  geom.handle_types_right_for_write()[point_index] = BEZIER_HANDLE_AUTO;
  /* Both recomputes, as the interactive paths do: ALIGN neighbors of the new point must be
   * aligned against the fresh geometry too. */
  geom.calculate_bezier_auto_handles();
  geom.calculate_bezier_aligned_handles();
  geom.tag_positions_changed();

  return point_index;
}

bool BKE_paint_curve_point_remove(PaintCurve *pc, const int index, const bool restamp)
{
  if (pc == nullptr) {
    return false;
  }
  bke::CurvesGeometry &geom = pc->geometry.wrap();
  if (!paintcurve_geometry_is_valid(geom) || index < 0 || index >= geom.points_num()) {
    return false;
  }
  /* A curve that cannot give up a point and still describe a stroke is refused, not truncated:
   * the interactive Delete refuses whole splines for the same reason. */
  if (geom.points_num() <= 2) {
    return false;
  }

  /* A spline whose only point is removed dissolves, and every spline after it shifts down by one.
   * Account for that before the removal so an active spline AFTER the dissolved one keeps naming
   * the same spline instead of silently becoming its successor. */
  const int removed_curve = paintcurve_curve_of_point_from_geometry(geom, index);
  const bool dissolves_curve = removed_curve >= 0 &&
                               geom.points_by_curve()[removed_curve].size() == 1;

  /* The stable stamp seed follows `restamp`, the same gate the insert path uses. The shared
   * primitive also runs the post-removal handle/topology fixup. */
  paintcurve_geometry_remove_points(geom, IndexMask(IndexRange(index, 1)), restamp);

  if (dissolves_curve && pc->active_curve > removed_curve) {
    pc->active_curve--;
  }

  /* The removal may have emptied the active spline (and #paintcurve_geometry_remove_points drops
   * the curves that became empty), so the cursor is re-clamped against the new topology. */
  const int curves_num = geom.curves_num();
  if (curves_num == 0) {
    pc->active_curve = 0;
    pc->add_index = 0;
  }
  else {
    pc->active_curve = std::clamp(pc->active_curve, 0, curves_num - 1);
    pc->add_index = std::clamp(pc->add_index,
                               0,
                               int(geom.points_by_curve()[pc->active_curve].size()));
  }
  return true;
}

int BKE_paint_curve_point_add(PaintCurve *pc, const float position[3], const float radius)
{
  if (pc == nullptr) {
    return -1;
  }
  bke::CurvesGeometry &geom = pc->geometry.wrap();
  const bool create_new_spline = !paintcurve_geometry_is_valid(geom);

  int active_curve = create_new_spline ? 0 : paintcurve_active_curve_get(pc);
  /* Append, rather than insert wherever the last interactive click left `add_index`: a caller
   * reached through this function has no way to see or set that cursor, so "add a point" can only
   * sensibly mean "at the end of the active spline". */
  int add_index = create_new_spline ? 0 : int(geom.points_by_curve()[active_curve].size());

  paintcurve_geometry_add_point(geom,
                                float3(position),
                                float3(0.0f, 0.0f, 1.0f),
                                create_new_spline,
                                active_curve,
                                add_index);

  pc->active_curve = active_curve;
  pc->add_index = add_index;

  const int point_index = geom.points_by_curve()[active_curve].last();
  /* `paintcurve_geometry_add_point()` fills 1.0, this overrides it with the caller's value,
   * clamped to non-negative like #BKE_paint_curve_point_insert and the radius writers do. */
  paintcurve_geom_radius_for_write(geom)[point_index] = max_ff(radius, 0.0f);

  /* AUTO handles, where the interactive click leaves ALIGN ones sitting on top of the point. A
   * click is only the first half of a gesture -- the user drags the handle out next -- while a
   * script hands over positions and nothing else, and ALIGN handles left at the point would make
   * the curve a polyline. This also makes a later whole-curve recompute meaningful: it derives
   * AUTO handles from the neighbors, and has nothing to derive for ALIGN ones. Same choice as
   * `curve_patch_control_curve_from_points()` makes for its own control curves. Both recomputes
   * run so ALIGN neighbors of the new point are left in the same state an interactive edit leaves
   * them in. */
  geom.handle_types_left_for_write()[point_index] = BEZIER_HANDLE_AUTO;
  geom.handle_types_right_for_write()[point_index] = BEZIER_HANDLE_AUTO;
  geom.calculate_bezier_auto_handles();
  geom.calculate_bezier_aligned_handles();
  geom.tag_positions_changed();

  return point_index;
}

void BKE_paint_curve_clear(PaintCurve *pc)
{
  if (pc == nullptr || !paintcurve_geometry_runtime_is_initialized(pc->geometry.wrap())) {
    return;
  }
  /* Reuses the bezier initializer with zero points rather than resizing in place: it is the one
   * path that leaves an empty geometry in the exact state the paint curve operators expect. */
  paintcurve_geometry_init_bezier(pc->geometry.wrap(), 0);
  pc->active_curve = 0;
  pc->add_index = 0;
}

void BKE_paint_curve_points_set(PaintCurve *pc,
                                const Span<float3> positions,
                                const Span<float> radii,
                                const bool cyclic)
{
  if (pc == nullptr) {
    return;
  }
  /* Refused rather than asserted: the spans come from a script through RNA, and a mismatch would
   * make the radius copy read past its end. The curve is left untouched. */
  if (!radii.is_empty() && radii.size() != positions.size()) {
    return;
  }
  /* The shared batch builder: the RNA points_set() and the Curve Patch session's control-curve
   * extraction both rebuild a whole spline through it. */
  paintcurve_geometry_points_set(pc->geometry.wrap(), positions, radii, cyclic);
  pc->active_curve = 0;
  pc->add_index = int(positions.size());
}

/** \} */

}  // namespace blender
