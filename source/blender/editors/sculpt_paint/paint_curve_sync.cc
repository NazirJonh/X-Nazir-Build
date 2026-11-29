/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup edsculpt
 *
 * Screen-space projection of paint-curve geometry and radius-handle helpers.
 */

#include <cmath>

#include "DNA_brush_types.h"
#include "DNA_curve_types.h"
#include "DNA_layer_types.h"
#include "DNA_material_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"

#include "BKE_attribute.hh"
#include "BKE_context.hh"
#include "BKE_curve.hh"
#include "BKE_curve_patch.hh"
#include "BKE_curve_legacy_convert.hh"
#include "BKE_curves.hh"
#include "BKE_layer.hh"
#include "BKE_lib_id.hh"
#include "BKE_material.hh"
#include "BKE_object_types.hh"
#include "BKE_paint.hh"
#include "BKE_paint_bvh.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_vector.hh"

#include "BLI_array.hh"
#include "BLI_index_range.hh"
#include "BLI_listbase.h"
#include "BLI_math_base.h"
#include "BLI_math_matrix.h"
#include "BLI_math_vector.h"
#include "BLI_math_vector.hh"
#include "BLI_uuid.h"

#include "DEG_depsgraph_query.hh"

#include "ED_curve_patch.hh"
#include "ED_paint_curve_draw.hh"
#include "ED_view3d.hh"

#include "mesh/sculpt_intern.hh"
#include "paint_curve_intern.hh"
#include "paint_curve_patch_layer.hh"
#include "paint_curve_patch_session.hh"
#include "paint_intern.hh"

#include <optional>

namespace blender {

/* -------------------------------------------------------------------- */
/** \name Screen-Space Projection & Radius Handles
 * \{ */

static bool paintcurve_project_local_to_screen(const ViewContext *vc,
                                               const float4x4 &ob_to_world,
                                               const float3 &local_co,
                                               float2 &r_screen)
{
  if (vc == nullptr || vc->region == nullptr) {
    return false;
  }
  if (vc->rv3d) {
    const float4x4 projection = ED_view3d_ob_project_mat_get_from_obmat(vc->rv3d, ob_to_world);
    r_screen = ED_view3d_project_float_v2_m4(vc->region, local_co, projection);
  }
  else {
    float world_co[3];
    mul_v3_m4v3(world_co, ob_to_world.ptr(), local_co);
    float screen_co[2];
    ED_view3d_project_v2(vc->region, world_co, screen_co);
    r_screen = float2(screen_co[0], screen_co[1]);
  }
  return isfinite(r_screen.x) && isfinite(r_screen.y);
}

static void paintcurve_build_screen_segment_polyline_from_screen_points(
    const Span<PaintCurvePoint> screen_points,
    const int point_index_a,
    const int point_index_b,
    Vector<float2> &r_polyline)
{
  r_polyline.clear();
  if (screen_points.is_empty() || point_index_a >= screen_points.size() ||
      point_index_b >= screen_points.size())
  {
    return;
  }

  const PaintCurvePoint &pcp_a = screen_points[point_index_a];
  const PaintCurvePoint &pcp_b = screen_points[point_index_b];
  float data[(PAINT_CURVE_NUM_SEGMENTS + 1) * 2];
  for (int j = 0; j < 2; j++) {
    BKE_curve_forward_diff_bezier(pcp_a.bez.vec[1][j],
                                  pcp_a.bez.vec[2][j],
                                  pcp_b.bez.vec[0][j],
                                  pcp_b.bez.vec[1][j],
                                  data + j,
                                  PAINT_CURVE_NUM_SEGMENTS,
                                  sizeof(float[2]));
  }

  r_polyline.reinitialize(PAINT_CURVE_NUM_SEGMENTS + 1);
  const float (*v)[2] = reinterpret_cast<const float (*)[2]>(data);
  for (int j = 0; j <= PAINT_CURVE_NUM_SEGMENTS; j++) {
    r_polyline[j] = float2(v[j][0], v[j][1]);
  }
}

void paintcurve_build_screen_segment_polyline(const PaintCurve *pc,
                                              const ViewContext *vc,
                                              const int point_index_a,
                                              const int point_index_b,
                                              const Span<PaintCurvePoint> screen_points_fallback,
                                              Vector<float2> &r_polyline)
{
  r_polyline.clear();
  if (pc == nullptr || vc == nullptr) {
    return;
  }

  const bke::CurvesGeometry &geom = pc->geometry.wrap();
  if (!paintcurve_geometry_is_valid(geom)) {
    return;
  }

  if (paintcurve_uses_3d_geometry(pc)) {
    Object *ob = vc->obact;
    const float4x4 ob_to_world = ob ? ob->object_to_world() : float4x4::identity();

    const int curve_index = paintcurve_curve_of_point(pc, point_index_a);
    if (curve_index < 0) {
      return;
    }

    const OffsetIndices<int> points_by_curve = geom.points_by_curve();
    const IndexRange curve_points = points_by_curve[curve_index];
    if (!curve_points.contains(point_index_a) || !curve_points.contains(point_index_b)) {
      return;
    }

    const int local_a = point_index_a - curve_points.first();
    const int local_b = point_index_b - curve_points.first();
    /* Populate evaluated offsets/positions caches before bezier_evaluated_offsets_for_curve. */
    const Span<float3> evaluated_positions = geom.evaluated_positions();
    const IndexRange curve_evaluated = geom.evaluated_points_by_curve()[curve_index];
    const Span<int> bezier_offsets = geom.bezier_evaluated_offsets_for_curve(curve_index);
    if (local_b >= bezier_offsets.size() || local_a + 1 >= bezier_offsets.size()) {
      return;
    }

    /* Bezier offsets index tessellated spans between control points. The exact end control
     * point of a segment lives at eval index #bezier_offsets[local_b] and must be included
     * (exclusive range end is +1). Only the cyclic wrap-around segment uses the raw offset
     * without the extra point (see #curves::bezier::calculate_evaluated_offsets). */
    const bool is_cyclic = geom.cyclic()[curve_index];
    const bool is_wrap_segment = is_cyclic && local_b <= local_a;
    int range_end = bezier_offsets[local_a + 1];
    if (!is_wrap_segment) {
      range_end = bezier_offsets[local_b] + 1;
    }

    const IndexRange segment_evaluated = IndexRange::from_begin_end(bezier_offsets[local_a],
                                                                    range_end);

    if (segment_evaluated.size() <= 1) {
      /* Vector segment: only one evaluated point is stored; draw the straight edge explicitly. */
      const Span<float3> positions = geom.positions();
      r_polyline.reinitialize(2);
      if (!paintcurve_project_local_to_screen(
              vc, ob_to_world, positions[point_index_a], r_polyline[0]) ||
          !paintcurve_project_local_to_screen(
              vc, ob_to_world, positions[point_index_b], r_polyline[1]))
      {
        r_polyline.clear();
      }
      return;
    }

    r_polyline.reinitialize(segment_evaluated.size());
    for (const int i : segment_evaluated.index_range()) {
      const float3 &local_co = evaluated_positions[curve_evaluated.start() + segment_evaluated[i]];
      if (!paintcurve_project_local_to_screen(vc, ob_to_world, local_co, r_polyline[i])) {
        r_polyline.clear();
        return;
      }
    }
    return;
  }

  paintcurve_build_screen_segment_polyline_from_screen_points(
      screen_points_fallback, point_index_a, point_index_b, r_polyline);
}

void paintcurve_build_screen_segment_polyline_from_geometry(
    const bke::CurvesGeometry &geom,
    const bool use_3d_space,
    const ViewContext *vc,
    const int point_index_a,
    const int point_index_b,
    const Span<PaintCurvePoint> screen_points_fallback,
    Vector<float2> &r_polyline)
{
  r_polyline.clear();
  if (!use_3d_space) {
    paintcurve_build_screen_segment_polyline_from_screen_points(
        screen_points_fallback, point_index_a, point_index_b, r_polyline);
    return;
  }
  if (vc == nullptr || !paintcurve_geometry_is_valid(geom)) {
    return;
  }

  Object *ob = vc->obact;
  const float4x4 ob_to_world = ob ? ob->object_to_world() : float4x4::identity();

  const int curve_index = paintcurve_curve_of_point_from_geometry(geom, point_index_a);
  if (curve_index < 0) {
    return;
  }

  const OffsetIndices<int> points_by_curve = geom.points_by_curve();
  const IndexRange curve_points = points_by_curve[curve_index];
  if (!curve_points.contains(point_index_a) || !curve_points.contains(point_index_b)) {
    return;
  }

  const int local_a = point_index_a - curve_points.first();
  const int local_b = point_index_b - curve_points.first();
  /* Populate evaluated offsets/positions caches before bezier_evaluated_offsets_for_curve. */
  const Span<float3> evaluated_positions = geom.evaluated_positions();
  const IndexRange curve_evaluated = geom.evaluated_points_by_curve()[curve_index];
  const Span<int> bezier_offsets = geom.bezier_evaluated_offsets_for_curve(curve_index);
  if (local_b >= bezier_offsets.size() || local_a + 1 >= bezier_offsets.size()) {
    return;
  }

  /* See #paintcurve_build_screen_segment_polyline for why the wrap-around segment is handled
   * separately. */
  const bool is_cyclic = geom.cyclic()[curve_index];
  const bool is_wrap_segment = is_cyclic && local_b <= local_a;
  int range_end = bezier_offsets[local_a + 1];
  if (!is_wrap_segment) {
    range_end = bezier_offsets[local_b] + 1;
  }

  const IndexRange segment_evaluated = IndexRange::from_begin_end(bezier_offsets[local_a],
                                                                  range_end);

  if (segment_evaluated.size() <= 1) {
    /* Vector segment: only one evaluated point is stored; draw the straight edge explicitly. */
    const Span<float3> positions = geom.positions();
    r_polyline.reinitialize(2);
    if (!paintcurve_project_local_to_screen(
            vc, ob_to_world, positions[point_index_a], r_polyline[0]) ||
        !paintcurve_project_local_to_screen(
            vc, ob_to_world, positions[point_index_b], r_polyline[1]))
    {
      r_polyline.clear();
    }
    return;
  }

  r_polyline.reinitialize(segment_evaluated.size());
  for (const int i : segment_evaluated.index_range()) {
    const float3 &local_co = evaluated_positions[curve_evaluated.start() + segment_evaluated[i]];
    if (!paintcurve_project_local_to_screen(vc, ob_to_world, local_co, r_polyline[i])) {
      r_polyline.clear();
      return;
    }
  }
}

/** Verbatim port of `paintcurve_update_edge_hit` (paint_curve.cc): closest-point-on-polyline-edge
 * distance/parameter update, pure 2D vector math with no `PaintCurve` dependency at all. */
static void paintcurve_update_edge_hit(const float point[2],
                                       const float point1[2],
                                       const float point2[2],
                                       const int segment_index,
                                       const int resolu_index,
                                       float *r_min_dist,
                                       int *r_segment_index,
                                       float *r_param)
{
  float edge[2], vec1[2], vec2[2];
  sub_v2_v2v2(edge, point1, point2);
  const float edge_len = len_v2(edge);
  /* Skip degenerate (zero-length) polyline segments to avoid division by zero. */
  if (edge_len < 1e-6f) {
    return;
  }
  sub_v2_v2v2(vec1, point1, point);
  sub_v2_v2v2(vec2, point, point2);
  const float len_vec1 = len_v2(vec1);
  const float len_vec2 = len_v2(vec2);
  const float dot1 = dot_v2v2(edge, vec1);
  const float dot2 = dot_v2v2(edge, vec2);

  if ((dot1 > 0) == (dot2 > 0)) {
    const float perp_dist = len_vec1 * sinf(angle_v2v2(vec1, edge));
    if (*r_min_dist > perp_dist) {
      *r_min_dist = perp_dist;
      *r_segment_index = segment_index;
      *r_param = resolu_index + len_vec1 * cos_v2v2v2(point, point1, point2) / edge_len;
    }
  }
  else if (*r_min_dist > len_vec2) {
    *r_min_dist = len_vec2;
    *r_segment_index = segment_index;
    *r_param = resolu_index;
  }
}

bool paintcurve_bezier_param_at_screen_pos_on_segment_from_geometry(
    const ViewContext *vc,
    const bke::CurvesGeometry &geom,
    const bool use_3d_space,
    const float pos[2],
    const int point_index_a,
    const int point_index_b,
    const Span<PaintCurvePoint> screen_points_fallback,
    float &r_bezier_t)
{
  Vector<float2> polyline;
  paintcurve_build_screen_segment_polyline_from_geometry(
      geom, use_3d_space, vc, point_index_a, point_index_b, screen_points_fallback, polyline);
  if (polyline.size() < 2) {
    return false;
  }

  float point1[2], point2[2];
  copy_v2_v2(point1, polyline[0]);
  float segment_min_dist = len_v2v2(pos, point1);
  /* paintcurve_update_edge_hit always writes `point_index_a` into r_segment_index here; the value
   * is never read after the loop, so use a discarded local (matches the original). */
  int discarded_segment_index = point_index_a;
  float param = 0.0f;

  const int segment_steps = int(polyline.size()) - 1;
  for (int j = 0; j < segment_steps; j++) {
    copy_v2_v2(point2, polyline[j + 1]);
    paintcurve_update_edge_hit(pos,
                               point1,
                               point2,
                               point_index_a,
                               j,
                               &segment_min_dist,
                               &discarded_segment_index,
                               &param);
    copy_v2_v2(point1, point2);
  }

  r_bezier_t = segment_steps > 0 ? param / float(segment_steps) : 0.0f;
  return true;
}

void paintcurve_build_screen_points_from_geometry(const bke::CurvesGeometry &geom,
                                                  const bool use_3d_space,
                                                  const ViewContext *vc,
                                                  Vector<PaintCurvePoint> &r_screen_points)
{
  if (!paintcurve_geometry_is_valid(geom)) {
    r_screen_points.clear();
    return;
  }

  const int point_num = geom.points_num();
  r_screen_points.reinitialize(point_num);

  Object *ob = vc ? vc->obact : nullptr;
  const float (*ob_to_world)[4] = ob ? ob->object_to_world().ptr() : nullptr;

  const Span<float3> positions = geom.positions();
  const std::optional<Span<float3>> handles_left = geom.handle_positions_left();
  const std::optional<Span<float3>> handles_right = geom.handle_positions_right();
  const VArray<float> radii = *geom.attributes().lookup_or_default<float>(
      "radius", bke::AttrDomain::Point, PAINT_CURVE_RADIUS_DEFAULT);

  for (const int i : IndexRange(point_num)) {
    PaintCurvePoint &pcp = r_screen_points[i];
    pcp = PaintCurvePoint{};

    pcp.bez.h1 = eBezTriple_Handle(geom.handle_types_left()[i]);
    pcp.bez.h2 = eBezTriple_Handle(geom.handle_types_right()[i]);

    const uint8_t sel = paintcurve_geom_get_selection(geom, i);
    pcp.bez.f1 = (sel & 0x01) ? BEZT_FLAG_SELECT : eBezTriple_Flag(0);
    pcp.bez.f2 = (sel & 0x02) ? BEZT_FLAG_SELECT : eBezTriple_Flag(0);
    pcp.bez.f3 = (sel & 0x04) ? BEZT_FLAG_SELECT : eBezTriple_Flag(0);

    /* Matches #paintcurve_get_point_radius (clamped, non-negative); point_index is always in
     * range here since `i` is drawn from `geom.points_num()` on the geometry just validated
     * above. */
    pcp.bez.radius = max_ff(radii[i], 0.0f);

    if (!use_3d_space) {
      /* Viewport-bound curve: geometry stores region pixel coordinates directly. */
      const float3 &pos = positions[i];
      const float3 hl = handles_left.has_value() ? handles_left.value()[i] : pos;
      const float3 hr = handles_right.has_value() ? handles_right.value()[i] : pos;
      pcp.bez.vec[0][0] = hl.x;
      pcp.bez.vec[0][1] = hl.y;
      pcp.bez.vec[1][0] = pos.x;
      pcp.bez.vec[1][1] = pos.y;
      pcp.bez.vec[2][0] = hr.x;
      pcp.bez.vec[2][1] = hr.y;
      continue;
    }

    /* Object-space curves require a 3D viewport projection matrix. A PaintCurve can be shared
     * between paint modes, so it may be encountered in the Image Editor without one. Keep such
     * points outside the editable region instead of calling #ED_view3d_project_v2, which reads an
     * uninitialized GPU matrix in that context. */
    if (vc == nullptr || vc->region == nullptr || vc->rv3d == nullptr) {
      for (const int j : IndexRange(3)) {
        pcp.bez.vec[j][0] = -1e6f;
        pcp.bez.vec[j][1] = -1e6f;
      }
      continue;
    }

    for (const int j : IndexRange(3)) {
      float3 obj_co;
      if (j == 0) {
        /* Use handle if available, otherwise fall back to point position. */
        obj_co = handles_left.has_value() ? handles_left.value()[i] : positions[i];
      }
      else if (j == 2) {
        /* Use handle if available, otherwise fall back to point position. */
        obj_co = handles_right.has_value() ? handles_right.value()[i] : positions[i];
      }
      else {
        obj_co = positions[i];
      }
      float world_co[3];
      if (ob_to_world) {
        mul_v3_m4v3(world_co, ob_to_world, obj_co);
      }
      else {
        copy_v3_v3(world_co, obj_co);
      }
      float screen_co[2];
      ED_view3d_project_v2(vc->region, world_co, screen_co);
      /* Guard against NaN/Inf from points behind or at the camera plane.
       * Corrupted GPU vertex coordinates can crash the GPU driver on Windows. */
      if (!isfinite(screen_co[0]) || !isfinite(screen_co[1])) {
        screen_co[0] = -1e6f;
        screen_co[1] = -1e6f;
      }
      pcp.bez.vec[j][0] = screen_co[0];
      pcp.bez.vec[j][1] = screen_co[1];
    }
  }
}

void paintcurve_build_screen_points(const PaintCurve *pc,
                                    const ViewContext *vc,
                                    Vector<PaintCurvePoint> &r_screen_points)
{
  if (pc == nullptr) {
    r_screen_points.clear();
    return;
  }
  paintcurve_build_screen_points_from_geometry(
      pc->geometry.wrap(), pc->use_3d_space, vc, r_screen_points);
}

bool paintcurve_convert_geometry_space(bContext *C,
                                       PaintCurve *pc,
                                       const ViewContext *vc,
                                       const bool to_3d_space)
{
  if (pc == nullptr || vc == nullptr || vc->region == nullptr || vc->rv3d == nullptr ||
      vc->obact == nullptr)
  {
    return false;
  }

  bke::CurvesGeometry &geom = pc->geometry.wrap();
  if (!paintcurve_geometry_is_valid(geom)) {
    return true;
  }

  const int point_num = geom.points_num();
  Object *ob = vc->obact;
  const float4x4 ob_to_world = ob->object_to_world();
  const float4x4 world_to_ob = ob->world_to_object();
  /* Only the object-to-world direction still needs a raw pointer, for the C-style `mul_v3_m4v3`
   * calls below; the inverse is consumed through `math::transform_point(world_to_ob, ...)`. */
  const float (*ob_to_world_ptr)[4] = ob_to_world.ptr();

  if (to_3d_space) {
    float ob_origin_world[3];
    copy_v3_v3(ob_origin_world, ob->object_to_world().location());

    MutableSpan<float3> positions = geom.positions_for_write();
    MutableSpan<float3> handles_left = geom.handle_positions_left_for_write();
    MutableSpan<float3> handles_right = geom.handle_positions_right_for_write();

    /* Collected here and written after the loop: adding an attribute while the spans above
     * are alive would invalidate them. */
    Array<float3> hit_normals(point_num, float3(0.0f, 0.0f, 1.0f));

    for (const int i : IndexRange(point_num)) {
      float3 &center = positions[i];
      float3 &left = handles_left[i];
      float3 &right = handles_right[i];

      const float center_mval[2] = {center.x, center.y};
      float pivot_world[3];
      bool has_pivot_world = false;

      if (vc->depsgraph != nullptr && ob->runtime->sculpt_session != nullptr) {
        float hit_obj[3];
        ViewContext vc_ray = *vc;
        ToolSettings *ts = C != nullptr ? CTX_data_tool_settings(C) : nullptr;
        Paint *paint = C != nullptr ? BKE_paint_get_active_from_context(C) : nullptr;
        const Brush *brush = paint ? BKE_paint_brush(paint) : nullptr;
        const Base *base = C != nullptr ? CTX_data_active_base(C) : nullptr;
        bool hit = false;

        /* Preferred: yields the surface normal alongside the position. */
        if (paint != nullptr && base != nullptr && bke::object::pbvh_get(*ob) != nullptr) {
          const std::optional<ed::sculpt_paint::CursorGeometryInfo> gi =
              ed::sculpt_paint::cursor_geometry_info_update(*vc->depsgraph,
                                                            *paint,
                                                            ts ? ts->sculpt : nullptr,
                                                            vc_ray,
                                                            base,
                                                            float2(center_mval[0], center_mval[1]),
                                                            false);
          if (gi.has_value()) {
            copy_v3_v3(hit_obj, gi->location);
            hit_normals[i] = gi->normal;
            hit = true;
          }
        }
        else if (ts && ts->sculpt) {
          hit = ed::sculpt_paint::stroke_get_location_bvh(
              *vc->depsgraph, vc_ray, ts->sculpt, brush, hit_obj, center_mval, false);
        }
        else if (paint) {
          hit = ed::sculpt_paint::stroke_get_location_bvh(
              *vc->depsgraph, vc_ray, *paint, brush, hit_obj, center_mval, false);
        }

        if (hit) {
          center = float3(hit_obj);
          mul_v3_m4v3(pivot_world, ob_to_world_ptr, hit_obj);
          has_pivot_world = true;
        }
      }

      if (!has_pivot_world) {
        ED_view3d_win_to_3d(vc->v3d, vc->region, ob_origin_world, center_mval, pivot_world);
        center = math::transform_point(world_to_ob, float3(pivot_world));
      }

      const float left_mval[2] = {left.x, left.y};
      const float right_mval[2] = {right.x, right.y};
      float world_co[3];
      ED_view3d_win_to_3d(vc->v3d, vc->region, pivot_world, left_mval, world_co);
      left = math::transform_point(world_to_ob, float3(world_co));
      ED_view3d_win_to_3d(vc->v3d, vc->region, pivot_world, right_mval, world_co);
      right = math::transform_point(world_to_ob, float3(world_co));
    }
    for (const int i : IndexRange(point_num)) {
      paintcurve_geom_set_surface_normal(geom, i, hit_normals[i]);
    }
    geom.calculate_bezier_auto_handles();
    geom.calculate_bezier_aligned_handles();
  }
  else {
    for (const int i : IndexRange(point_num)) {
      for (const int handle_idx : IndexRange(3)) {
        float3 &co = paintcurve_geom_co(geom, i, handle_idx);
        float world_co[3];
        mul_v3_m4v3(world_co, ob_to_world_ptr, co);
        float screen_co[2];
        ED_view3d_project_v2(vc->region, world_co, screen_co);
        if (!isfinite(screen_co[0]) || !isfinite(screen_co[1])) {
          continue;
        }
        co.x = screen_co[0];
        co.y = screen_co[1];
        co.z = 0.0f;
      }
    }
  }

  geom.tag_positions_changed();
  return true;
}

int paintcurve_find_point_index(const Span<PaintCurvePoint> screen_points,
                                const float pos[2],
                                const float threshold)
{
  if (screen_points.is_empty()) {
    return -1;
  }

  int best_index = -1;
  float best_dist = threshold;

  for (const int i : screen_points.index_range()) {
    const float dist = len_v2v2(pos, screen_points[i].bez.vec[1]);
    if (dist < best_dist) {
      best_dist = dist;
      best_index = i;
    }
  }

  return best_index;
}

void paintcurve_radius_handle_screen_get(const PaintCurve *pc,
                                         const PaintCurvePoint *screen_points,
                                         const int point_index,
                                         PaintCurveRadiusHandleScreen *r_handle)
{
  const BezTriple &bez = screen_points[point_index].bez;
  const float2 pivot(bez.vec[1]);
  float2 tangent = float2(bez.vec[2]) - float2(bez.vec[0]);
  if (math::length_squared(tangent) < 1e-6f) {
    tangent = float2(1.0f, 0.0f);
  }
  else {
    tangent = math::normalize(tangent);
  }

  const float2 perp(-tangent.y, tangent.x);
  const float radius = paintcurve_get_point_radius(pc, point_index);
  /* Offset the endpoint by a fixed minimum so it never collapses onto the pivot. Without this a
   * near-zero radius would draw and hit-test the handle directly on top of the pivot, shadowing
   * every click meant to grab the pivot itself. */
  const float len = PAINT_CURVE_RADIUS_HANDLE_MIN_OFFSET +
                    radius * PAINT_CURVE_RADIUS_HANDLE_BASE_LEN;

  r_handle->point = pivot;
  r_handle->perp = perp;
  r_handle->end = pivot + perp * len;
}

void paintcurve_radius_handle_screen_get_from_geometry(const bke::CurvesGeometry &geom,
                                                       const PaintCurvePoint *screen_points,
                                                       const int point_index,
                                                       PaintCurveRadiusHandleScreen *r_handle)
{
  const BezTriple &bez = screen_points[point_index].bez;
  const float2 pivot(bez.vec[1]);
  float2 tangent = float2(bez.vec[2]) - float2(bez.vec[0]);
  if (math::length_squared(tangent) < 1e-6f) {
    tangent = float2(1.0f, 0.0f);
  }
  else {
    tangent = math::normalize(tangent);
  }

  const float2 perp(-tangent.y, tangent.x);
  const float radius = paintcurve_geom_radius_get(geom, point_index);
  const float len = PAINT_CURVE_RADIUS_HANDLE_MIN_OFFSET +
                    radius * PAINT_CURVE_RADIUS_HANDLE_BASE_LEN;

  r_handle->point = pivot;
  r_handle->perp = perp;
  r_handle->end = pivot + perp * len;
}

int paintcurve_find_radius_handle_at_pos_from_geometry(const bke::CurvesGeometry &geom,
                                                       const Span<PaintCurvePoint> screen_points,
                                                       const float pos[2],
                                                       const float threshold)
{
  if (!paintcurve_geometry_is_valid(geom) || screen_points.is_empty()) {
    return -1;
  }

  int best_index = -1;
  float best_dist = threshold;

  const int point_num = (geom.points_num() < int(screen_points.size())) ?
                            geom.points_num() :
                            int(screen_points.size());
  for (const int i : IndexRange(point_num)) {
    PaintCurveRadiusHandleScreen handle;
    paintcurve_radius_handle_screen_get_from_geometry(geom, screen_points.data(), i, &handle);
    const float end[2] = {handle.end.x, handle.end.y};
    const float dist_end = len_v2v2(pos, end);
    if (dist_end < best_dist) {
      best_dist = dist_end;
      best_index = i;
    }
  }

  return best_index;
}

int paintcurve_find_radius_handle_at_pos(const PaintCurve *pc,
                                         const PaintCurvePoint *screen_points,
                                         const float pos[2],
                                         const float threshold)
{
  if (pc == nullptr || screen_points == nullptr) {
    return -1;
  }

  const bke::CurvesGeometry &geom = pc->geometry.wrap();
  if (!paintcurve_geometry_is_valid(geom)) {
    return -1;
  }
  return paintcurve_find_radius_handle_at_pos_from_geometry(
      geom, Span(screen_points, geom.points_num()), pos, threshold);
}

float paintcurve_radius_from_handle_screen_pos(const PaintCurveRadiusHandleScreen *handle,
                                               const float pos[2])
{
  const float2 delta = float2(pos) - handle->point;
  const float dist = math::dot(delta, handle->perp);
  /* Invert the forward mapping in paintcurve_radius_handle_screen_get, which offsets the endpoint
   * by a fixed minimum so the handle clears the pivot. */
  return max_ff((dist - PAINT_CURVE_RADIUS_HANDLE_MIN_OFFSET) / PAINT_CURVE_RADIUS_HANDLE_BASE_LEN,
                0.0f);
}

void paintcurve_strength_handle_screen_get_from_geometry(
    const bke::CurvesGeometry &geom,
    const PaintCurvePoint *screen_points,
    const int point_index,
    PaintCurveStrengthHandleScreen *r_handle,
    const VArray<float> *strength_values)
{
  /* Same screen normal as the radius handle, OPPOSITE side: the radius knob owns `+perp`, the
   * strength track owns `-perp`, so the two never overlap at small radii. */
  PaintCurveRadiusHandleScreen radius_handle;
  paintcurve_radius_handle_screen_get_from_geometry(geom, screen_points, point_index, &radius_handle);
  const float2 perp = -radius_handle.perp;

  r_handle->point = radius_handle.point;
  r_handle->perp = perp;
  r_handle->base = r_handle->point + perp * PAINT_CURVE_STRENGTH_HANDLE_OFFSET;
  r_handle->end = r_handle->base + perp * PAINT_CURVE_STRENGTH_HANDLE_TRACK_LEN;
  /* A caller looping over points resolves the attribute once and passes it, so this is not a
   * per-point attribute lookup. */
  const float strength = strength_values != nullptr ? (*strength_values)[point_index] :
                                                      paintcurve_geom_stamp_strength_get(
                                                          geom, point_index);
  const float value = math::clamp(strength, 0.0f, 1.0f);
  r_handle->value = value;
  r_handle->knob = r_handle->point +
                   perp * (PAINT_CURVE_STRENGTH_HANDLE_OFFSET +
                           PAINT_CURVE_STRENGTH_HANDLE_TRACK_LEN * value);
}

int paintcurve_find_strength_handle_at_pos_from_geometry(const bke::CurvesGeometry &geom,
                                                         const Span<PaintCurvePoint> screen_points,
                                                         const float pos[2],
                                                         const float threshold)
{
  if (!paintcurve_geometry_is_valid(geom) || screen_points.is_empty()) {
    return -1;
  }

  int best_index = -1;
  float best_dist = threshold;

  /* Resolve the attribute once: the per-point getter would otherwise do a VArray lookup per point. */
  const VArray<float> strengths = *geom.attributes().lookup_or_default<float>(
      bke::CURVE_PATCH_ATTR_STAMP_STRENGTH, bke::AttrDomain::Point, 1.0f);

  const int point_num = (geom.points_num() < int(screen_points.size())) ?
                            geom.points_num() :
                            int(screen_points.size());
  for (const int i : IndexRange(point_num)) {
    PaintCurveStrengthHandleScreen handle;
    paintcurve_strength_handle_screen_get_from_geometry(
        geom, screen_points.data(), i, &handle, &strengths);
    const float knob[2] = {handle.knob.x, handle.knob.y};
    const float dist = len_v2v2(pos, knob);
    if (dist < best_dist) {
      best_dist = dist;
      best_index = i;
    }
  }

  return best_index;
}

float paintcurve_strength_from_handle_screen_pos(const PaintCurveStrengthHandleScreen *handle,
                                                 const float pos[2])
{
  const float2 delta = float2(pos) - handle->point;
  /* Project onto the track's own direction, then invert the forward knob mapping. The value is
   * clamped to [0, 1]: the track's ends are the value's bounds, unlike the radius which is only
   * floored. */
  const float dist = math::dot(delta, handle->perp);
  return math::clamp(
      (dist - PAINT_CURVE_STRENGTH_HANDLE_OFFSET) / PAINT_CURVE_STRENGTH_HANDLE_TRACK_LEN,
      0.0f,
      1.0f);
}

void paintcurve_angle_handle_screen_get_from_geometry(
    const bke::CurvesGeometry &geom,
    const PaintCurvePoint *screen_points,
    const int point_index,
    PaintCurveAngleHandleScreen *r_handle,
    const VArray<float> *angle_values)
{
  const BezTriple &bez = screen_points[point_index].bez;
  const float2 pivot(bez.vec[1]);
  /* The same screen tangent the radius handle builds its direction from: through the point, along
   * the difference of its two Bezier handles. The drawn arc is centered on this tangent direction
   * PLUS the point's own angle, so the arc lines up with how the stamp's texture is oriented on
   * screen -- and a drag delta measured on the arc maps straight onto the attribute. */
  float2 tangent = float2(bez.vec[2]) - float2(bez.vec[0]);
  if (math::length_squared(tangent) < 1e-6f) {
    tangent = float2(1.0f, 0.0f);
  }
  else {
    tangent = math::normalize(tangent);
  }

  const float radius_factor = paintcurve_geom_radius_get(geom, point_index);
  /* 0.6 * the radius handle's own reach, with a floor so a tiny stamp still draws a grabbable
   * arc. */
  const float arc_radius = std::max(0.6f * radius_factor * PAINT_CURVE_RADIUS_HANDLE_BASE_LEN,
                                    PAINT_CURVE_ANGLE_HANDLE_MIN_RADIUS);

  /* A caller looping over points resolves the attribute once and passes it, so this is not a
   * per-point attribute lookup. */
  const float point_angle = angle_values != nullptr ? (*angle_values)[point_index] :
                                                      paintcurve_geom_stamp_angle_get(
                                                          geom, point_index);
  const float screen_angle = std::atan2(tangent.y, tangent.x) + point_angle;

  r_handle->center = pivot;
  r_handle->radius = arc_radius;
  r_handle->angle = screen_angle;
  r_handle->knob = pivot + float2(std::cos(screen_angle), std::sin(screen_angle)) * arc_radius;
}

int paintcurve_find_angle_handle_at_pos_from_geometry(const bke::CurvesGeometry &geom,
                                                      const Span<PaintCurvePoint> screen_points,
                                                      const float pos[2],
                                                      const float threshold)
{
  if (!paintcurve_geometry_is_valid(geom) || screen_points.is_empty()) {
    return -1;
  }

  int best_index = -1;
  float best_dist = threshold;

  /* Resolve the attribute once: the per-point getter would otherwise do a VArray lookup per point. */
  const VArray<float> angles = *geom.attributes().lookup_or_default<float>(
      bke::CURVE_PATCH_ATTR_STAMP_ANGLE, bke::AttrDomain::Point, 0.0f);

  const int point_num = (geom.points_num() < int(screen_points.size())) ?
                            geom.points_num() :
                            int(screen_points.size());
  for (const int i : IndexRange(point_num)) {
    PaintCurveAngleHandleScreen handle;
    paintcurve_angle_handle_screen_get_from_geometry(
        geom, screen_points.data(), i, &handle, &angles);
    const float knob[2] = {handle.knob.x, handle.knob.y};
    const float dist = len_v2v2(pos, knob);
    if (dist < best_dist) {
      best_dist = dist;
      best_index = i;
    }
  }

  return best_index;
}

bool paintcurve_find_closest_segment_from_geometry(
    const bke::CurvesGeometry &geom,
    const bool use_3d_space,
    const ViewContext *vc,
    const Span<PaintCurvePoint> screen_points_fallback,
    const float pos[2],
    const float threshold,
    int *r_segment_index,
    int *r_segment_index_next,
    float *r_edge_t,
    float *r_dist_sq)
{
  if (!paintcurve_geometry_is_valid(geom) || geom.points_num() < 2) {
    return false;
  }

  int segment_index = -1;
  int segment_index_next = -1;
  float edge_t = 0.0f;
  float best_dist_sq = square_f(threshold);
  const float2 mval(pos[0], pos[1]);

  paintcurve_foreach_bezier_segment_from_geometry(geom, [&](const int point_a, const int point_b) {
    Vector<float2> polyline;
    paintcurve_build_screen_segment_polyline_from_geometry(
        geom, use_3d_space, vc, point_a, point_b, screen_points_fallback, polyline);
    const float dist_sq = ed::sculpt_paint::ED_paint_curve_polyline_distance_sq(polyline, mval);
    if (dist_sq < best_dist_sq) {
      float bezier_t = 0.0f;
      if (paintcurve_bezier_param_at_screen_pos_on_segment_from_geometry(
              vc, geom, use_3d_space, pos, point_a, point_b, screen_points_fallback, bezier_t))
      {
        best_dist_sq = dist_sq;
        segment_index = point_a;
        segment_index_next = point_b;
        edge_t = bezier_t;
      }
    }
  });

  if (segment_index < 0) {
    return false;
  }
  *r_segment_index = segment_index;
  *r_segment_index_next = segment_index_next;
  *r_edge_t = edge_t;
  if (r_dist_sq) {
    *r_dist_sq = best_dist_sq;
  }
  return true;
}

bool paintcurve_find_insert_segment_from_geometry(const bke::CurvesGeometry &geom,
                                                  const bool use_3d_space,
                                                  const ViewContext *vc,
                                                  const float pos[2],
                                                  int *r_segment_index,
                                                  int *r_segment_index_next,
                                                  float *r_edge_t,
                                                  float *r_dist_sq)
{
  if (!paintcurve_geometry_is_valid(geom) || geom.points_num() < 2) {
    return false;
  }
  if (!geom.handle_positions_right().has_value() || !geom.handle_positions_left().has_value()) {
    return false;
  }

  Vector<PaintCurvePoint> screen_points;
  paintcurve_build_screen_points_from_geometry(geom, use_3d_space, vc, screen_points);

  char point_selflag;
  if (paintcurve_find_in_screen_points(
          screen_points.as_span(), pos, false, PAINT_CURVE_HOVER_THRESHOLD, &point_selflag) >= 0)
  {
    return false;
  }

  int segment_index = -1;
  int segment_index_next = -1;
  float edge_t = 0.0f;
  float dist_sq = 0.0f;
  if (!paintcurve_find_closest_segment_from_geometry(geom,
                                                     use_3d_space,
                                                     vc,
                                                     screen_points.as_span(),
                                                     pos,
                                                     PAINT_CURVE_INSERT_SEGMENT_THRESHOLD,
                                                     &segment_index,
                                                     &segment_index_next,
                                                     &edge_t,
                                                     &dist_sq))
  {
    return false;
  }

  if (edge_t < PAINT_CURVE_INSERT_T_MIN || edge_t > PAINT_CURVE_INSERT_T_MAX) {
    return false;
  }

  *r_segment_index = segment_index;
  if (r_segment_index_next) {
    *r_segment_index_next = segment_index_next;
  }
  *r_edge_t = edge_t;
  if (r_dist_sq) {
    *r_dist_sq = dist_sq;
  }
  return true;
}

void paintcurve_build_object_screen_polylines(const bke::CurvesGeometry &geom,
                                              const float4x4 &ob_to_world,
                                              const ViewContext *vc,
                                              Vector<Vector<float2>> &r_polylines)
{
  r_polylines.clear();
  if (!paintcurve_geometry_is_valid(geom) || vc == nullptr || vc->region == nullptr) {
    return;
  }

  const Span<float3> evaluated_positions = geom.evaluated_positions();
  const OffsetIndices<int> evaluated_points_by_curve = geom.evaluated_points_by_curve();

  for (const int curve_i : geom.curves_range()) {
    const IndexRange evaluated_points = evaluated_points_by_curve[curve_i];
    if (evaluated_points.size() < 2) {
      continue;
    }

    Vector<float2> polyline;
    polyline.reserve(evaluated_points.size());
    for (const int eval_i : evaluated_points) {
      float2 screen;
      if (!paintcurve_project_local_to_screen(
              vc, ob_to_world, evaluated_positions[eval_i], screen))
      {
        polyline.clear();
        break;
      }
      polyline.append(screen);
    }

    if (polyline.size() >= 2) {
      r_polylines.append(std::move(polyline));
    }
  }
}

void paintcurve_object_screen_polylines(const ViewContext *vc,
                                        const Object *ob,
                                        Vector<Vector<float2>> &r_polylines)
{
  r_polylines.clear();
  if (ob == nullptr) {
    return;
  }

  Curves *temp_curves = nullptr;
  const bke::CurvesGeometry *geom = nullptr;
  if (ob->type == OB_CURVES) {
    geom = &id_cast<const Curves *>(ob->data)->geometry.wrap();
  }
  else if (ob->type == OB_CURVES_LEGACY) {
    temp_curves = bke::curve_legacy_to_curves(*id_cast<const Curve *>(ob->data));
    if (temp_curves) {
      geom = &temp_curves->geometry.wrap();
    }
  }

  if (geom) {
    paintcurve_build_object_screen_polylines(*geom, ob->object_to_world(), vc, r_polylines);
  }
  if (temp_curves) {
    BKE_id_free(nullptr, &temp_curves->id);
  }
}

/* Shortest distance from `p` to segment [a, b] in screen space. */
static float paintcurve_dist_point_segment(const float2 p, const float2 a, const float2 b)
{
  const float2 ab = b - a;
  const float len_sq = math::length_squared(ab);
  if (len_sq < 1e-8f) {
    return math::distance(p, a);
  }
  const float t = math::clamp(math::dot(p - a, ab) / len_sq, 0.0f, 1.0f);
  return math::distance(p, a + ab * t);
}

Object *paintcurve_nearest_scene_curve(const ViewContext *vc,
                                       const float2 mval,
                                       const float threshold,
                                       const Object *exclude,
                                       Vector<Vector<float2>> *r_polylines)
{
  if (vc == nullptr || vc->scene == nullptr || vc->view_layer == nullptr) {
    return nullptr;
  }

  BKE_view_layer_synced_ensure(*vc->bmain, vc->scene, vc->view_layer);

  Object *best_ob = nullptr;
  float best_dist = threshold;
  Vector<Vector<float2>> best_polylines;
  Vector<Vector<float2>> scratch;

  for (Base &base : *BKE_view_layer_object_bases_get(vc->view_layer)) {
    Object *ob = base.object;
    if (ob == exclude || !ELEM(ob->type, OB_CURVES, OB_CURVES_LEGACY)) {
      continue;
    }
    if ((base.flag & BASE_ENABLED_AND_MAYBE_VISIBLE_IN_VIEWPORT) == 0) {
      continue;
    }

    paintcurve_object_screen_polylines(vc, ob, scratch);
    for (const Vector<float2> &polyline : scratch) {
      for (const int i : IndexRange(polyline.size() - 1)) {
        const float d = paintcurve_dist_point_segment(mval, polyline[i], polyline[i + 1]);
        if (d < best_dist) {
          best_dist = d;
          best_ob = ob;
        }
      }
    }
    if (best_ob == ob && r_polylines) {
      best_polylines = scratch;
    }
  }

  if (r_polylines && best_ob) {
    *r_polylines = std::move(best_polylines);
  }
  return best_ob;
}

void paintcurve_stack_foreach_curve_patch_item(const ViewContext &vc,
                                               const PaintCurveStackItemFn &fn)
{
  if (vc.view_layer == nullptr) {
    return;
  }

  for (const Base &base : vc.view_layer->object_bases) {
    Object *ob = base.object;
    if (ob == nullptr || (base.flag & BASE_SELECTED) == 0 || ob->type != OB_MESH ||
        (ob->mode & OB_MODE_SCULPT) == 0)
    {
      continue;
    }
    Material *ma = BKE_object_material_get(ob, ob->actcol);
    if (ma == nullptr) {
      continue;
    }
    /* Each object's curves project through its own transform, not the active object's; the
     * projection helpers read it from `ViewContext::obact`. Use the evaluated object for the
     * matrix so animation and deformation match what the viewport shows; the curve data itself
     * stays the ORIGINAL material's. */
    Object *ob_projected = ob;
    if (vc.depsgraph != nullptr) {
      if (Object *ob_eval = DEG_get_evaluated(vc.depsgraph, ob)) {
        ob_projected = ob_eval;
      }
    }
    ViewContext ob_vc = vc;
    ob_vc.obact = ob_projected;
    const ed::sculpt_paint::CurvePatchSession *live_session = ED_curve_patch_session_get(*ob);
    /* The overlay walks the evaluated view layer, whose materials are copies; the session names
     * the original one. */
    const Material *ma_original = (vc.depsgraph != nullptr) ? DEG_get_original(ma) : ma;

    const auto visit_effect = [&](MaterialPaintLayer &effect) {
      if (effect.source != MA_PAINT_LAYER_SOURCE_CURVE_PATCH || effect.curve_patch == nullptr ||
          effect.curve_patch->vectors == nullptr ||
          effect.curve_patch->space != MA_CURVE_PATCH_SPACE_3D ||
          (effect.flag & MA_PAINT_LAYER_ENABLED) == 0)
      {
        return;
      }
      PaintVector &pv = *effect.curve_patch->vectors;
      const bool solo = (pv.flag & PAINT_VECTOR_SHOW_ALL_CURVES) == 0;
      for (const int i : IndexRange(pv.items_num)) {
        if (pv.items[i].type != PAINT_VECTOR_ITEM_CURVE_PATCH ||
            (solo && i != pv.active_item))
        {
          continue;
        }
        const bke::CurvesGeometry *geom = &pv.items[i].curve_patch_geometry.wrap();
        if (live_session != nullptr && live_session->layer_material == ma_original &&
            BLI_uuid_equal(live_session->layer_row_marker, effect.marker))
        {
          for (const ed::sculpt_paint::CurvePatchItem &patch : live_session->doc.patches) {
            if (patch.source_curve_index == i) {
              geom = &patch.control_curve;
              break;
            }
          }
        }
        /* A curve that names an external Curves object draws that object's spline, through the
         * ONE conversion the mode has (the evaluated copy mapped into the painted object's local
         * space, exactly what a session publishes), so the overlay shows what the stamp stamps. A
         * live session of the row already draws its own document, which carries the same curve. */
        bke::CurvesGeometry object_curve;
        if (geom == &pv.items[i].curve_patch_geometry.wrap() &&
            ed::sculpt_paint::curve_patch_item_object_curve(
                pv.items[i], *ob, vc.depsgraph, object_curve))
        {
          geom = &object_curve;
        }
        fn(*ob, *ma, effect, i, *geom, ob_vc);
      }
    };

    BKE_paint_layers_foreach(
        *ma,
        [&](MaterialPaintLayer &row, MaterialPaintLayer * /*parent*/) {
          visit_effect(row);
          for (MaterialPaintLayer &effect : row.effects) {
            visit_effect(effect);
          }
          for (MaterialPaintLayer &mask_item : row.mask_stack) {
            visit_effect(mask_item);
          }
          return true;
        });
  }
}

MaterialPaintLayer *paintcurve_nearest_stack_curve_patch(const ViewContext &vc,
                                                         const float2 mval,
                                                         const float threshold,
                                                         Object **r_object,
                                                         int *r_item_index)
{
  if (r_object != nullptr) {
    *r_object = nullptr;
  }
  if (r_item_index != nullptr) {
    *r_item_index = -1;
  }
  if (vc.view_layer == nullptr) {
    return nullptr;
  }

  /* The original rows are what the pick switches to; the projection goes through each object's
   * own transform, so what is clicked is what was seen. Every SELECTED sculpt-mode object takes
   * part -- the same set the overlay draws. */
  BKE_view_layer_synced_ensure(*vc.bmain, vc.scene, vc.view_layer);

  MaterialPaintLayer *best_row = nullptr;
  Object *best_object = nullptr;
  int best_item_index = -1;
  float best_dist = threshold;
  Vector<PaintCurvePoint> screen_points;
  Vector<float2> polyline;

  paintcurve_stack_foreach_curve_patch_item(
      vc,
      [&](Object &ob,
          Material & /*material*/,
          MaterialPaintLayer &effect,
          const int item_index,
          const bke::CurvesGeometry &geom,
          const ViewContext &ob_vc) {
        if (!paintcurve_geometry_is_valid(geom)) {
          return;
        }
        paintcurve_build_screen_points_from_geometry(geom, true, &ob_vc, screen_points);
        if (screen_points.size() < 2) {
          return;
        }
        for (const int point_a : IndexRange(screen_points.size() - 1)) {
          paintcurve_build_screen_segment_polyline_from_geometry(geom,
                                                                 true,
                                                                 &ob_vc,
                                                                 point_a,
                                                                 point_a + 1,
                                                                 screen_points.as_span(),
                                                                 polyline);
          /* Projection can refuse a segment (behind the camera, invalid geometry). */
          if (polyline.size() < 2) {
            continue;
          }
          for (const int j : IndexRange(polyline.size() - 1)) {
            const float dist = paintcurve_dist_point_segment(mval, polyline[j], polyline[j + 1]);
            if (dist < best_dist) {
              best_dist = dist;
              best_row = &effect;
              best_object = &ob;
              best_item_index = item_index;
            }
          }
        }
      });

  if (best_row != nullptr) {
    if (r_object != nullptr) {
      *r_object = best_object;
    }
    if (r_item_index != nullptr) {
      *r_item_index = best_item_index;
    }
  }
  return best_row;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Cached polyline nearest-distance query
 * \{ */

const Object *paintcurve_nearest_from_cached_polylines(
    const float2 mval,
    const float threshold,
    const Object *exclude,
    Span<ed::sculpt_paint::PaintCurveCachedObjectSilhouette> cached,
    Vector<Vector<float2>> *r_hover_polylines)
{
  const Object *best_ob = nullptr;
  float best_dist = threshold;

  for (const ed::sculpt_paint::PaintCurveCachedObjectSilhouette &entry : cached) {
    if (entry.object == exclude) {
      continue;
    }
    for (const Vector<float2> &polyline : entry.polylines) {
      for (const int i : IndexRange(polyline.size() - 1)) {
        const float d = paintcurve_dist_point_segment(mval, polyline[i], polyline[i + 1]);
        if (d < best_dist) {
          best_dist = d;
          best_ob = entry.object;
        }
      }
    }
  }

  if (best_ob && r_hover_polylines) {
    r_hover_polylines->clear();
    for (const ed::sculpt_paint::PaintCurveCachedObjectSilhouette &entry : cached) {
      if (entry.object == best_ob) {
        *r_hover_polylines = entry.polylines;
        break;
      }
    }
  }

  return best_ob;
}

/** \} */

}  // namespace blender
