/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup edsculpt
 *
 * Unit tests for the unified paint-curve point insert/remove primitives: the geometry-level
 * #paintcurve_geometry_insert_point_at machinery and the data-block-level
 * #BKE_paint_curve_point_insert / #BKE_paint_curve_point_remove wrappers (BKE_paint_curve.hh).
 */

#include <cmath>
#include <optional>

#include "testing/testing.h"

#include "DNA_brush_types.h"
#include "DNA_curves_types.h"

#include "MEM_guardedalloc.h"

#include "BKE_attribute.hh"
#include "BKE_curve_patch.hh"
#include "BKE_curves.hh"
#include "BKE_gtest_base.hh"
#include "BKE_paint_curve.hh"
#include "BKE_paint_curve_geometry.hh"

#include "BLI_index_range.hh"
#include "BLI_math_vector.hh"
#include "BLI_math_vector_types.hh"

#include "../paint_curve_geometry.hh"

namespace blender::ed::sculpt_paint::tests {

/** Tolerance for interpolated float attribute reads. */
static constexpr float LOOK_TOL = 1e-5f;
/** Point counts of the two-spline regression geometry. */
static constexpr int SPLINE_A_POINTS = 3;
static constexpr int SPLINE_B_POINTS = 2;

/** Fixture: registers the CPP types and attribute providers CurvesGeometry needs. */
class paint_curve_point_insert : public bke::BlenderGTestBase {};

/**
 * Owns a paint curve's embedded geometry. The DNA struct has no destructor of its own, so without
 * this the geometry's runtime and attributes would leak at the end of every test.
 */
class PaintCurveHolder {
 public:
  PaintCurve pc = {};

  ~PaintCurveHolder()
  {
    if (paintcurve_geometry_runtime_is_initialized(pc.geometry.wrap())) {
      pc.geometry.wrap().~CurvesGeometry();
    }
  }
};

/**
 * Raw zeroed memory in the state a freshly allocated DNA ID is in: `runtime == nullptr` and no
 * attribute storage constructed. This is the state #paintcurve_geometry_runtime_is_initialized
 * exists to detect.
 */
class ZeroedPaintCurve {
 public:
  ZeroedPaintCurve()
      : pc_(static_cast<PaintCurve *>(MEM_new_zeroed(sizeof(PaintCurve), "ZeroedPaintCurve")))
  {
  }

  ~ZeroedPaintCurve()
  {
    if (paintcurve_geometry_runtime_is_initialized(pc_->geometry.wrap())) {
      pc_->geometry.wrap().~CurvesGeometry();
    }
    MEM_delete_void(static_cast<void *>(pc_));
  }

  PaintCurve *operator->() { return pc_; }
  PaintCurve &operator*() { return *pc_; }

 private:
  PaintCurve *pc_;
};

/** Deterministic, all-nonzero position per point index, so shifted points are recognizable. */
static float3 test_point_position(const int index)
{
  return float3(1.0f + float(index), 2.0f + float(index) * 0.5f, 3.0f + float(index) * 0.25f);
}

/** Deterministic radius per point index (paint-curve convention, 1.0 = full brush size). */
static float test_point_radius(const int index)
{
  return 0.5f + float(index) * 0.1f;
}

/** Fill positions and radii of every point with the deterministic values above. */
static void fill_test_point_data(bke::CurvesGeometry &geom)
{
  MutableSpan<float3> positions = geom.positions_for_write();
  MutableSpan<float> radii = geom.radius_for_write();
  for (const int i : geom.points_range()) {
    positions[i] = test_point_position(i);
    radii[i] = test_point_radius(i);
  }
}

/** Single bezier spline with point_num points and deterministic data. */
static bke::CurvesGeometry bezier_geometry(const int point_num)
{
  bke::CurvesGeometry geom;
  paintcurve_geometry_init_bezier(geom, point_num);
  fill_test_point_data(geom);
  return geom;
}

/** Fill a paint curve with one bezier spline of point_num points and deterministic data. */
static void init_bezier_curve(PaintCurve &pc, const int point_num)
{
  paintcurve_geometry_init_bezier(pc.geometry.wrap(), point_num);
  fill_test_point_data(pc.geometry.wrap());
}

/** Fill a paint curve with two splines (SPLINE_A_POINTS + SPLINE_B_POINTS points). */
static void init_two_spline_curve(PaintCurve &pc)
{
  bke::CurvesGeometry &geom = pc.geometry.wrap();
  paintcurve_geometry_init_bezier(geom, 0);
  paintcurve_geometry_add_spline(geom, SPLINE_A_POINTS);
  paintcurve_geometry_add_spline(geom, SPLINE_B_POINTS);
  fill_test_point_data(geom);
}

/** The offsets bookkeeping every topology edit must keep: size, sentinel, monotonic. */
static void expect_offsets_consistent(const bke::CurvesGeometry &geom)
{
  const Span<int> offsets = geom.offsets();
  if (geom.curves_num() == 0) {
    EXPECT_TRUE(offsets.is_empty());
    return;
  }
  EXPECT_EQ(offsets.size(), geom.curves_num() + 1);
  EXPECT_EQ(offsets.first(), 0);
  EXPECT_EQ(offsets.last(), geom.points_num());
  for (const int i : geom.curves_range()) {
    EXPECT_LE(offsets[i], offsets[i + 1]);
  }
}

static void expect_finite(const float3 &v)
{
  EXPECT_TRUE(std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z));
}

/* Single- and multi-spline insert through the BKE wrapper. */

TEST_F(paint_curve_point_insert, single_spline_insert_at_start_middle_and_past_end)
{
  /* START (0), MIDDLE (1), END (3) and PAST END (999): the last two both append. */
  const int insert_indices[4] = {0, 1, 3, 999};
  const int base_points = 3;
  const float new_radius = 0.75f;
  const float new_position[3] = {10.0f, 0.0f, 0.0f};

  for (const int insert_index : insert_indices) {
    PaintCurveHolder holder;
    PaintCurve &pc = holder.pc;
    init_bezier_curve(pc, base_points);
    const int new_index = BKE_paint_curve_point_insert(
        &pc, insert_index, new_position, new_radius);
    /* Where the call places a point asked for at insert_index. */
    const int expected_index = insert_index < base_points ? insert_index : base_points;

    bke::CurvesGeometry &geom = pc.geometry.wrap();
    EXPECT_EQ(new_index, expected_index);
    EXPECT_EQ(geom.points_num(), base_points + 1);
    EXPECT_EQ(geom.curves_num(), 1);
    expect_offsets_consistent(geom);
    /* Old points moved with their data (indices before the insertion stay, the rest shift by
     * one) and the new point carries the call's values at the returned index. */
    for (const int i : geom.points_range()) {
      const bool is_new = (i == expected_index);
      const int old_index = is_new ? -1 : (i < expected_index ? i : i - 1);
      EXPECT_EQ(geom.positions_for_write()[i],
                is_new ? float3(new_position) : test_point_position(old_index));
      EXPECT_EQ(geom.radius_for_write()[i],
                is_new ? new_radius : test_point_radius(old_index));
    }
    /* A scripted insert leaves AUTO handles, recomputed from the neighboring positions. */
    EXPECT_EQ(geom.handle_types_left()[expected_index], BEZIER_HANDLE_AUTO);
    EXPECT_EQ(geom.handle_types_right()[expected_index], BEZIER_HANDLE_AUTO);
    expect_finite(geom.handle_positions_left_for_write()[expected_index]);
    expect_finite(geom.handle_positions_right_for_write()[expected_index]);
    /* Extending a spline fixes the PREVIOUS point's right handle (AUTO -> ALIGN). */
    if (expected_index > 0) {
      EXPECT_EQ(geom.handle_types_right()[expected_index - 1], BEZIER_HANDLE_ALIGN);
    }
    /* The insert selects the new point (and nothing else) for the next gesture. */
    EXPECT_NE(paintcurve_geom_get_selection(geom, expected_index), 0);
    EXPECT_EQ(paintcurve_geom_get_selection(geom, (expected_index + 1) % 4), 0);
    /* Every point still belongs to the single spline. */
    EXPECT_EQ(paintcurve_curve_of_point_from_geometry(geom, expected_index), 0);
  }
}

TEST_F(paint_curve_point_insert, multi_spline_insert_into_spline_n_boundary_and_tail)
{
  PaintCurveHolder holder;
  PaintCurve &pc = holder.pc;
  init_two_spline_curve(pc);
  bke::CurvesGeometry &geom = pc.geometry.wrap();
  EXPECT_EQ(geom.curves_num(), 2);
  EXPECT_EQ(geom.points_num(), SPLINE_A_POINTS + SPLINE_B_POINTS);

  /* Insert into the FIRST spline (owner N = 0) at its middle: the splines after it shift. */
  const float inserted_position[3] = {5.0f, 5.0f, 5.0f};
  const float3 first_before = geom.positions()[SPLINE_A_POINTS];
  const float3 second_before = geom.positions()[SPLINE_A_POINTS + 1];
  EXPECT_EQ(BKE_paint_curve_point_insert(&pc, 1, inserted_position, 0.6f), 1);
  EXPECT_EQ(geom.points_num(), SPLINE_A_POINTS + SPLINE_B_POINTS + 1);
  expect_offsets_consistent(geom);
  /* Splines before the owner keep their offsets; the splines after it shifted by one. */
  EXPECT_EQ(geom.offsets()[0], 0);
  EXPECT_EQ(geom.offsets()[1], SPLINE_A_POINTS + 1);
  EXPECT_EQ(geom.offsets()[2], SPLINE_A_POINTS + SPLINE_B_POINTS + 1);
  /* The untouched spline's points moved one to the right WITH their data and ownership. */
  EXPECT_EQ(geom.positions()[SPLINE_A_POINTS + 1], first_before);
  EXPECT_EQ(geom.positions()[SPLINE_A_POINTS + 2], second_before);
  EXPECT_EQ(paintcurve_curve_of_point_from_geometry(geom, SPLINE_A_POINTS + 1), 1);
  EXPECT_EQ(paintcurve_curve_of_point_from_geometry(geom, SPLINE_A_POINTS + 2), 1);

  /* Insert at the first point of spline B (now at global index 4): a prepend into it, leaving
   * spline A's offsets and data untouched. */
  pc.active_curve = 1; /* The tail append below must land on the LAST spline. */
  const float boundary_position[3] = {40.0f, 0.0f, 0.0f};
  const int boundary_index = BKE_paint_curve_point_insert(&pc, 4, boundary_position, 0.5f);
  EXPECT_EQ(boundary_index, SPLINE_A_POINTS + 1);
  EXPECT_EQ(geom.points_num(), 7);
  expect_offsets_consistent(geom);
  EXPECT_EQ(geom.offsets()[1], SPLINE_A_POINTS + 1); /* spline A: unchanged */
  EXPECT_EQ(geom.positions()[0], test_point_position(0));
  EXPECT_EQ(geom.positions()[2], test_point_position(1));
  EXPECT_EQ(geom.positions()[1], float3(inserted_position));
  /* The prepended junction fixed the first OLD point of spline B (AUTO -> ALIGN), while spline A's
   * last point -- not adjacent across the spline boundary -- kept its handle type. */
  EXPECT_EQ(geom.handle_types_left()[boundary_index + 1], BEZIER_HANDLE_ALIGN);
  EXPECT_EQ(geom.handle_types_right()[geom.offsets()[1] - 1], BEZIER_HANDLE_AUTO);

  /* Insert at the very end (past-end index) appends to the LAST (active) spline. */
  const float tail_position[3] = {50.0f, 0.0f, 0.0f};
  const int tail_index = BKE_paint_curve_point_insert(&pc, 999, tail_position, 0.5f);
  EXPECT_EQ(tail_index, 7);
  EXPECT_EQ(geom.points_num(), 8);
  expect_offsets_consistent(geom);
  EXPECT_EQ(geom.offsets()[1], SPLINE_A_POINTS + 1);
  EXPECT_EQ(geom.positions()[tail_index], float3(tail_position));
}

/* Surface normal and stamp attribute shifts, through paintcurve_geometry_insert_point_at. */

TEST_F(paint_curve_point_insert, insert_shifts_surface_normals_stamp_values_and_seeds)
{
  bke::CurvesGeometry geom = bezier_geometry(3);

  /* Distinct per-point look data: surface normals, stamp overrides, opacity and falloff. */
  const float3 normals[3] = {
      float3(0.0f, 0.0f, 1.0f), float3(1.0f, 0.0f, 0.0f), float3(0.0f, 1.0f, 0.0f)};
  const float strengths[3] = {0.2f, 0.6f, 1.0f};
  const float angles[3] = {0.5f, -1.0f, 0.25f};
  const float opacities[3] = {0.1f, 0.5f, 0.9f};
  const float falloffs[3] = {2.0f, 4.0f, 6.0f};
  for (const int i : IndexRange(3)) {
    paintcurve_geom_set_surface_normal(geom, i, normals[i]);
    paintcurve_geom_stamp_strength_set(geom, i, strengths[i]);
    paintcurve_geom_stamp_angle_set(geom, i, angles[i]);
    paintcurve_geom_stamp_texture_set(geom, i, i);
    paintcurve_geom_opacity_set(geom, i, opacities[i]);
    paintcurve_geom_opacity_falloff_set(geom, i, falloffs[i]);
  }
  paintcurve_geom_stamp_seed_ensure(geom);

  PaintCurvePointInsertParams params;
  params.owner_curve = 0;
  params.global_index = 1;
  params.position = float3(9.0f, 9.0f, 9.0f);
  /* Not normalized on input: paintcurve_geom_set_surface_normal normalizes on write. */
  params.surface_normal = float3(1.0f, 0.0f, 1.0f);
  params.radius = 0.8f;
  params.prev_point_index = 0;
  params.next_point_index = 2;
  params.stamp_t = 0.25f;

  const int new_index = paintcurve_geometry_insert_point_at(geom, params);

  EXPECT_EQ(new_index, 1);
  EXPECT_EQ(geom.points_num(), 4);
  expect_offsets_consistent(geom);
  /* Built-in data shifted around the new point. */
  EXPECT_EQ(geom.positions_for_write()[1], params.position);
  EXPECT_EQ(geom.positions_for_write()[2], test_point_position(1));
  EXPECT_EQ(geom.positions_for_write()[3], test_point_position(2));
  EXPECT_EQ(geom.radius_for_write()[1], 0.8f);
  /* Surface normals move with their points; the new point gets the call's (normalized) one. */
  EXPECT_EQ(paintcurve_geom_get_surface_normal(geom, 0), normals[0]);
  EXPECT_EQ(paintcurve_geom_get_surface_normal(geom, 2), normals[1]);
  EXPECT_EQ(paintcurve_geom_get_surface_normal(geom, 3), normals[2]);
  const float3 inserted_normal = paintcurve_geom_get_surface_normal(geom, 1);
  const float3 normal_expected = params.surface_normal / math::length(params.surface_normal);
  EXPECT_NEAR(inserted_normal.x, normal_expected.x, LOOK_TOL);
  EXPECT_NEAR(inserted_normal.z, normal_expected.z, LOOK_TOL);
  /* The float stamp values interpolate between the PRE-INSERT neighbors at stamp_t: prev is
   * point 0, next is old point 2 (the one that shifts to index 3). Surviving values moved. */
  EXPECT_NEAR(paintcurve_geom_stamp_strength_get(geom, 1),
              math::interpolate(0.2f, 1.0f, 0.25f),
              LOOK_TOL);
  EXPECT_NEAR(paintcurve_geom_stamp_strength_get(geom, 2), 0.6f, LOOK_TOL);
  /* Short-arc angle interpolation from 0.5 towards 0.25: a quarter of the -0.25 rad span. */
  const float angle_span = std::atan2(std::sin(0.25f - 0.5f), std::cos(0.25f - 0.5f));
  EXPECT_NEAR(paintcurve_geom_stamp_angle_get(geom, 1), 0.5f + 0.25f * angle_span, LOOK_TOL);
  EXPECT_NEAR(paintcurve_geom_stamp_angle_get(geom, 2), angles[1], LOOK_TOL);
  EXPECT_NEAR(paintcurve_geom_opacity_get(geom, 1),
              math::interpolate(0.1f, 0.9f, 0.25f),
              LOOK_TOL);
  EXPECT_NEAR(paintcurve_geom_opacity_falloff_get(geom, 1),
              math::interpolate(2.0f, 6.0f, 0.25f),
              LOOK_TOL);
  EXPECT_NEAR(paintcurve_geom_opacity_falloff_get(geom, 2), 4.0f, LOOK_TOL);
  /* A new point has no texture opinion (Auto), the old ones moved with their points. */
  EXPECT_EQ(paintcurve_geom_stamp_texture_get(geom, 1), -1);
  EXPECT_EQ(paintcurve_geom_stamp_texture_get(geom, 2), 1);
  EXPECT_EQ(paintcurve_geom_stamp_texture_get(geom, 3), 2);
  /* The stable stamp seed: every surviving point keeps its draw, the new point is max + 1. */
  const VArray<int> seeds = *geom.attributes().lookup_or_default<int>(
      bke::CURVE_PATCH_ATTR_STAMP_SEED, bke::AttrDomain::Point, -1);
  EXPECT_EQ(seeds[0], 0);
  EXPECT_EQ(seeds[1], 3);
  EXPECT_EQ(seeds[2], 1);
  EXPECT_EQ(seeds[3], 2);
  /* The insert clears the selection and selects the new point. */
  EXPECT_EQ(paintcurve_geom_get_selection(geom, 1), 0x02);
  EXPECT_EQ(paintcurve_geom_get_selection(geom, 2), 0);
}

TEST_F(paint_curve_point_insert, insert_without_look_attributes_keeps_documented_defaults)
{
  PaintCurveHolder holder;
  PaintCurve &pc = holder.pc;
  init_bezier_curve(pc, 3);
  bke::CurvesGeometry &geom = pc.geometry.wrap();

  /* No look attribute existed before the insert. The shared insert path materializes them
   * lazily; the contract pinned here is the read one: every point answers its documented
   * default afterwards, and the insert never trips over the absent attributes. */
  const float inserted_position[3] = {6.0f, 6.0f, 6.0f};
  EXPECT_EQ(BKE_paint_curve_point_insert(&pc, 1, inserted_position, 0.5f), 1);

  EXPECT_EQ(geom.points_num(), 4);
  expect_offsets_consistent(geom);
  for (const int i : geom.points_range()) {
    EXPECT_NEAR(paintcurve_geom_stamp_strength_get(geom, i), 1.0f, LOOK_TOL);
    EXPECT_NEAR(paintcurve_geom_stamp_angle_get(geom, i), 0.0f, LOOK_TOL);
    EXPECT_EQ(paintcurve_geom_stamp_texture_get(geom, i), -1);
    EXPECT_NEAR(paintcurve_geom_opacity_get(geom, i), 1.0f, LOOK_TOL);
    EXPECT_NEAR(paintcurve_geom_opacity_falloff_get(geom, i), 1.0f, LOOK_TOL);
    EXPECT_EQ(paintcurve_geom_get_surface_normal(geom, i), float3(0.0f, 0.0f, 1.0f));
  }
}

/* Point removal through BKE_paint_curve_point_remove and the shared paintcurve_geometry_
 * after_remove_points fixup. */

TEST_F(paint_curve_point_insert, remove_refuses_a_two_point_curve_then_edits_a_three_point_one)
{
  PaintCurveHolder holder;
  PaintCurve &pc = holder.pc;
  init_bezier_curve(pc, 2);
  bke::CurvesGeometry &geom = pc.geometry.wrap();

  /* A curve that cannot give up a point and still describe a stroke is refused: valid indices
   * and a typo alike, leaving both points and their data untouched. */
  EXPECT_FALSE(BKE_paint_curve_point_remove(&pc, 0));
  EXPECT_FALSE(BKE_paint_curve_point_remove(&pc, 1));
  EXPECT_FALSE(BKE_paint_curve_point_remove(&pc, 99));
  EXPECT_EQ(geom.points_num(), 2);
  expect_offsets_consistent(geom);
  EXPECT_EQ(geom.positions_for_write()[1], test_point_position(1));

  /* On a three-point curve the removal succeeds and recomputes the survivors' handles. */
  init_bezier_curve(pc, 3);
  const float3 garbage_handle(1.0e9f, -2.0e9f, 3.0e9f);
  geom.handle_positions_left_for_write()[0] = garbage_handle;
  geom.handle_positions_right_for_write()[0] = garbage_handle;
  geom.handle_positions_left_for_write()[2] = garbage_handle;
  geom.handle_positions_right_for_write()[2] = garbage_handle;

  EXPECT_TRUE(BKE_paint_curve_point_remove(&pc, 1));

  EXPECT_EQ(geom.points_num(), 2);
  EXPECT_EQ(geom.curves_num(), 1);
  expect_offsets_consistent(geom);
  /* The middle point is gone; the survivors kept their data. */
  EXPECT_EQ(geom.positions_for_write()[0], test_point_position(0));
  EXPECT_EQ(geom.positions_for_write()[1], test_point_position(2));
  EXPECT_EQ(geom.radius_for_write()[1], test_point_radius(2));
  /* The survivors keep their handle types (the fixup recomputes positions, not types)... */
  EXPECT_EQ(geom.handle_types_left()[0], BEZIER_HANDLE_AUTO);
  EXPECT_EQ(geom.handle_types_right()[1], BEZIER_HANDLE_AUTO);
  /* ...but their AUTO handle positions were derived from the control positions again. */
  const std::optional<Span<float3>> handles_left = geom.handle_positions_left();
  const std::optional<Span<float3>> handles_right = geom.handle_positions_right();
  ASSERT_TRUE(handles_left.has_value() && handles_right.has_value());
  for (const int i : geom.points_range()) {
    EXPECT_NE((*handles_left)[i], garbage_handle);
    EXPECT_NE((*handles_right)[i], garbage_handle);
    expect_finite((*handles_left)[i]);
    expect_finite((*handles_right)[i]);
  }
}

TEST_F(paint_curve_point_insert, after_remove_points_recalculates_auto_and_aligned_handles)
{
  bke::CurvesGeometry geom = bezier_geometry(2);
  /* Point 0: an AUTO pair. Point 1: an ALIGNED pair planted on unrelated directions. */
  geom.handle_types_left_for_write()[0] = BEZIER_HANDLE_AUTO;
  geom.handle_types_right_for_write()[0] = BEZIER_HANDLE_AUTO;
  geom.handle_types_left_for_write()[1] = BEZIER_HANDLE_ALIGN;
  geom.handle_types_right_for_write()[1] = BEZIER_HANDLE_ALIGN;

  /* Small, non-collinear offsets: `calculate_align_both_handles()` treats directions as
   * "already aligned" when their normalized difference is below `1e-4 * (left_len + right_len)`,
   * so huge garbage lengths would make the aligned pass take its early-out. */
  const float3 garbage_left(0.3f, -0.2f, 0.1f);
  const float3 garbage_right(-0.15f, 0.25f, 0.05f);
  geom.handle_positions_left_for_write()[0] = garbage_left;
  geom.handle_positions_right_for_write()[0] = garbage_left;
  geom.handle_positions_left_for_write()[1] = garbage_left;
  geom.handle_positions_right_for_write()[1] = garbage_right;

  paintcurve_geometry_after_remove_points(geom);

  /* The fixup recalculates handle positions; the types themselves are not rewritten. */
  EXPECT_EQ(geom.handle_types_left()[0], BEZIER_HANDLE_AUTO);
  EXPECT_EQ(geom.handle_types_right()[0], BEZIER_HANDLE_AUTO);
  EXPECT_EQ(geom.handle_types_left()[1], BEZIER_HANDLE_ALIGN);
  EXPECT_EQ(geom.handle_types_right()[1], BEZIER_HANDLE_ALIGN);

  const std::optional<Span<float3>> handles_left = geom.handle_positions_left();
  const std::optional<Span<float3>> handles_right = geom.handle_positions_right();
  ASSERT_TRUE(handles_left.has_value() && handles_right.has_value());
  /* The AUTO handles were derived from the two control positions... */
  EXPECT_NE((*handles_left)[0], garbage_left);
  EXPECT_NE((*handles_right)[0], garbage_left);
  expect_finite((*handles_left)[0]);
  expect_finite((*handles_right)[0]);
  /* ...and the ALIGNED pair is collinear with its point again (anti-parallel directions). */
  const float3 position = geom.positions()[1];
  EXPECT_NE((*handles_left)[1], garbage_left);
  EXPECT_NE((*handles_right)[1], garbage_right);
  const float3 left_dir = math::normalize((*handles_left)[1] - position);
  const float3 right_dir = math::normalize(position - (*handles_right)[1]);
  EXPECT_LT(math::length(math::cross(left_dir, right_dir)), 1e-4f);
}

/* Junction rules (PaintCurveJunctionMode). The primitives are reachable and tested here
 * directly. The two real call patterns: the segment insert
 * (`paintcurve_geometry_insert_point_at_segment`), which fixes BOTH facing handles when both
 * neighbors exist, and the add-point path (`paintcurve_geometry_add_point`), which fixes only the
 * one neighbor it attaches to. */

TEST_F(paint_curve_point_insert, junction_rules_fix_only_the_handles_they_name)
{
  bke::CurvesGeometry geom = bezier_geometry(3);

  /* Session-style mid-insert: both neighbors exist and BOTH facing handles follow the rule
   * (AUTO becomes ALIGN on the sides facing the new point). */
  PaintCurvePointInsertParams both_junctions;
  both_junctions.owner_curve = 0;
  both_junctions.global_index = 1;
  both_junctions.position = float3(8.0f, 0.0f, 0.0f);
  both_junctions.radius = 0.5f;
  both_junctions.prev_point_index = 0;
  both_junctions.next_point_index = 2;
  both_junctions.prev_junction = PaintCurveJunctionMode::AlignedOrFree;
  both_junctions.next_junction = PaintCurveJunctionMode::AlignedOrFree;
  EXPECT_EQ(paintcurve_geometry_insert_point_at(geom, both_junctions), 1);
  EXPECT_EQ(geom.handle_types_right()[0], BEZIER_HANDLE_ALIGN);
  EXPECT_EQ(geom.handle_types_left()[3], BEZIER_HANDLE_ALIGN);

  /* Add-point asymmetry: only the PREVIOUS point is fixed even though a next one exists (it is
   * simply not named in the params). Plant a VECTOR right handle on the previous point
   * (AlignedOrFree turns it FREE) and a FREE left handle on the unnamed next one. */
  geom.handle_types_right_for_write()[2] = BEZIER_HANDLE_VECTOR;
  geom.handle_types_left_for_write()[3] = BEZIER_HANDLE_FREE;
  PaintCurvePointInsertParams prev_only;
  prev_only.owner_curve = 0;
  prev_only.global_index = 3;
  prev_only.position = float3(12.0f, 0.0f, 0.0f);
  prev_only.radius = 0.5f;
  prev_only.prev_point_index = 2;
  prev_only.next_point_index = -1;
  prev_only.prev_junction = PaintCurveJunctionMode::AlignedOrFree;
  prev_only.next_junction = PaintCurveJunctionMode::None;
  EXPECT_EQ(paintcurve_geometry_insert_point_at(geom, prev_only), 3);
  /* The named previous point got the rule; the unnamed next point was left alone. */
  EXPECT_EQ(geom.handle_types_right()[2], BEZIER_HANDLE_FREE);
  EXPECT_EQ(geom.handle_types_left()[4], BEZIER_HANDLE_FREE);

  /* Vector junction: forces the named neighbor's facing handle to VECTOR. */
  PaintCurvePointInsertParams vector_junction;
  vector_junction.owner_curve = 0;
  vector_junction.global_index = 4;
  vector_junction.position = float3(16.0f, 0.0f, 0.0f);
  vector_junction.radius = 0.5f;
  vector_junction.prev_point_index = 3;
  vector_junction.prev_junction = PaintCurveJunctionMode::Vector;
  EXPECT_EQ(paintcurve_geometry_insert_point_at(geom, vector_junction), 4);
  EXPECT_EQ(geom.handle_types_right()[3], BEZIER_HANDLE_VECTOR);
}

/* Caller-defined point attributes are shifted by the generic part of the insert path. */

TEST_F(paint_curve_point_insert, insert_shifts_user_defined_point_attributes)
{
  bke::CurvesGeometry geom = bezier_geometry(3);

  bke::MutableAttributeAccessor attributes = geom.attributes_for_write();
  bke::SpanAttributeWriter<float> weights = attributes.lookup_or_add_for_write_span<float>(
      "weight", bke::AttrDomain::Point);
  ASSERT_TRUE(weights);
  weights.span[0] = 0.25f;
  weights.span[1] = 0.5f;
  weights.span[2] = 0.75f;
  weights.finish();

  PaintCurvePointInsertParams params;
  params.owner_curve = 0;
  params.global_index = 1;
  params.position = float3(4.0f, 5.0f, 6.0f);
  params.radius = 0.5f;
  params.prev_point_index = 0;
  params.next_point_index = 2;

  EXPECT_EQ(paintcurve_geometry_insert_point_at(geom, params), 1);

  /* The attribute moves with its point; the new point starts from the type's default. */
  const VArray<float> shifted = *geom.attributes().lookup<float>("weight", bke::AttrDomain::Point);
  EXPECT_EQ(shifted[0], 0.25f);
  EXPECT_EQ(shifted[1], 0.0f);
  EXPECT_EQ(shifted[2], 0.5f);
  EXPECT_EQ(shifted[3], 0.75f);
}

/* Defensive paths: mismatched batch input, radius clamping and a zeroed geometry. */

TEST_F(paint_curve_point_insert, points_set_refuses_mismatched_radii)
{
  PaintCurveHolder holder;
  PaintCurve &pc = holder.pc;
  init_bezier_curve(pc, 3);
  bke::CurvesGeometry &geom = pc.geometry.wrap();

  float3 positions[3] = {float3(1.0f, 0.0f, 0.0f),
                         float3(2.0f, 0.0f, 0.0f),
                         float3(3.0f, 0.0f, 0.0f)};
  float short_radii[1] = {0.5f};

  /* Refused before the geometry is rebuilt: a short radii span would be read out of bounds. */
  BKE_paint_curve_points_set(&pc, Span<float3>(positions, 3), Span<float>(short_radii, 1), false);

  EXPECT_EQ(geom.points_num(), 3);
  EXPECT_EQ(geom.curves_num(), 1);
  for (const int i : IndexRange(3)) {
    EXPECT_EQ(geom.positions()[i], test_point_position(i));
    EXPECT_EQ(geom.radius_for_write()[i], test_point_radius(i));
  }
}

TEST_F(paint_curve_point_insert, points_set_clamps_negative_radii)
{
  PaintCurveHolder holder;
  PaintCurve &pc = holder.pc;
  float3 positions[2] = {float3(1.0f, 0.0f, 0.0f), float3(2.0f, 0.0f, 0.0f)};
  float radii[2] = {-1.0f, 2.0f};

  BKE_paint_curve_points_set(&pc, Span<float3>(positions, 2), Span<float>(radii, 2), false);

  bke::CurvesGeometry &geom = pc.geometry.wrap();
  EXPECT_EQ(geom.points_num(), 2);
  EXPECT_EQ(geom.radius_for_write()[0], 0.0f);
  EXPECT_EQ(geom.radius_for_write()[1], 2.0f);
}

TEST_F(paint_curve_point_insert, point_add_clamps_negative_radius)
{
  PaintCurveHolder holder;
  PaintCurve &pc = holder.pc;
  const float position[3] = {1.0f, 2.0f, 3.0f};

  /* Also starts the spline of a zeroed geometry, see the add-spline test below. */
  EXPECT_EQ(BKE_paint_curve_point_add(&pc, position, -0.5f), 0);
  EXPECT_EQ(pc.geometry.wrap().radius_for_write()[0], 0.0f);
}

TEST_F(paint_curve_point_insert, point_radius_set_materializes_the_paint_curve_default)
{
  PaintCurveHolder holder;
  PaintCurve &pc = holder.pc;
  init_bezier_curve(pc, 3);
  bke::CurvesGeometry &geom = pc.geometry.wrap();
  geom.attributes_for_write().remove("radius");
  ASSERT_FALSE(geom.attributes().contains("radius"));

  EXPECT_TRUE(BKE_paint_curve_point_radius_set(&pc, 1, 0.5f));

  /* Writing one point must not silently turn the other points into the hair-curve 0.01 default:
   * the materialized attribute uses the paint-curve 1.0 = full brush size convention. */
  EXPECT_EQ(BKE_paint_curve_point_radius_get(&pc, 0), 1.0f);
  EXPECT_EQ(BKE_paint_curve_point_radius_get(&pc, 1), 0.5f);
  EXPECT_EQ(BKE_paint_curve_point_radius_get(&pc, 2), 1.0f);
}

TEST_F(paint_curve_point_insert, insert_materializes_the_paint_curve_radius_default)
{
  PaintCurveHolder holder;
  PaintCurve &pc = holder.pc;
  init_bezier_curve(pc, 3);
  pc.geometry.wrap().attributes_for_write().remove("radius");
  ASSERT_FALSE(pc.geometry.wrap().attributes().contains("radius"));

  const float position[3] = {5.0f, 0.0f, 0.0f};
  EXPECT_EQ(BKE_paint_curve_point_insert(&pc, 1, position, 0.4f), 1);

  EXPECT_EQ(BKE_paint_curve_point_radius_get(&pc, 0), 1.0f);
  EXPECT_EQ(BKE_paint_curve_point_radius_get(&pc, 1), 0.4f);
  EXPECT_EQ(BKE_paint_curve_point_radius_get(&pc, 2), 1.0f);
  EXPECT_EQ(BKE_paint_curve_point_radius_get(&pc, 3), 1.0f);
}

TEST_F(paint_curve_point_insert, add_spline_initializes_zeroed_geometry)
{
  /* A constructed CurvesGeometry always has a runtime; the state this guards against is zeroed
   * DNA memory, where the embedded object's lifetime has not begun. */
  ZeroedPaintCurve zeroed;
  bke::CurvesGeometry &geom = zeroed->geometry.wrap();
  ASSERT_FALSE(paintcurve_geometry_runtime_is_initialized(geom));

  EXPECT_EQ(paintcurve_geometry_add_spline(geom, SPLINE_A_POINTS), 0);

  EXPECT_TRUE(paintcurve_geometry_runtime_is_initialized(geom));
  EXPECT_EQ(geom.points_num(), SPLINE_A_POINTS);
  EXPECT_EQ(geom.curves_num(), 1);
  expect_offsets_consistent(geom);
}

TEST_F(paint_curve_point_insert, insert_refuses_invalid_owner_index_and_zeroed_geometry)
{
  bke::CurvesGeometry geom = bezier_geometry(3);
  PaintCurvePointInsertParams params;
  params.owner_curve = 0;
  params.global_index = -1;
  params.position = float3(1.0f, 1.0f, 1.0f);
  EXPECT_EQ(paintcurve_geometry_insert_point_at(geom, params), -1);

  params.global_index = 4;
  EXPECT_EQ(paintcurve_geometry_insert_point_at(geom, params), -1);

  params.owner_curve = 1;
  params.global_index = 0;
  EXPECT_EQ(paintcurve_geometry_insert_point_at(geom, params), -1);
  EXPECT_EQ(geom.points_num(), 3);

  /* A zeroed geometry has no accessors to read, so the insert is refused before the resize. */
  ZeroedPaintCurve zeroed;
  bke::CurvesGeometry &zeroed_geom = zeroed->geometry.wrap();
  params.owner_curve = 0;
  EXPECT_EQ(paintcurve_geometry_insert_point_at(zeroed_geom, params), -1);
  EXPECT_FALSE(paintcurve_geometry_runtime_is_initialized(zeroed_geom));
}

TEST_F(paint_curve_point_insert, repeated_insert_and_remove_keep_offsets_and_data)
{
  PaintCurveHolder holder;
  PaintCurve &pc = holder.pc;
  init_bezier_curve(pc, 2);
  bke::CurvesGeometry &geom = pc.geometry.wrap();

  for (int i = 0; i < 4; i++) {
    const float position[3] = {10.0f + float(i), 0.0f, 0.0f};
    EXPECT_EQ(BKE_paint_curve_point_insert(&pc, 1 + i, position, 0.5f), 1 + i);
    expect_offsets_consistent(geom);
    EXPECT_EQ(geom.points_num(), 3 + i);
  }

  /* Removing from the tail happens down to the two-point minimum. */
  for (int i = 0; i < 4; i++) {
    EXPECT_TRUE(BKE_paint_curve_point_remove(&pc, geom.points_num() - 1));
    expect_offsets_consistent(geom);
  }

  EXPECT_EQ(geom.points_num(), 2);
  EXPECT_EQ(geom.curves_num(), 1);
  /* The four tail removals leave the original P0 and the FIRST inserted point (10, 0, 0). */
  EXPECT_EQ(geom.positions()[0], test_point_position(0));
  EXPECT_EQ(geom.positions()[1], float3(10.0f, 0.0f, 0.0f));
}

/* The editor-level segment insert: the de Casteljau split and the cyclic wrap-around neighbor. */

TEST_F(paint_curve_point_insert, segment_insert_on_cyclic_closing_segment_keeps_the_wrap_neighbor)
{
  bke::CurvesGeometry geom = bezier_geometry(3);
  geom.cyclic_for_write().fill(true);
  geom.handle_positions_left_for_write();
  geom.handle_positions_right_for_write();
  geom.calculate_bezier_auto_handles();
  geom.tag_topology_changed();

  const float3 old_first = geom.positions()[0];
  /* The closing segment: point 2 -> point 0. In storage order the new point goes after point 2. */
  const int inserted = paintcurve_geometry_insert_point_at_segment(geom, 2, 0, 0, 0.5f);

  ASSERT_EQ(inserted, 3);
  EXPECT_EQ(geom.points_num(), 4);
  EXPECT_EQ(geom.curves_num(), 1);
  expect_offsets_consistent(geom);
  /* The wrap-around neighbor is still the spline's first point -- no point past the spline was
   * touched and no second spline appeared. */
  EXPECT_EQ(geom.positions()[0], old_first);
  EXPECT_EQ(geom.positions()[1], test_point_position(1));
  EXPECT_EQ(geom.positions()[2], test_point_position(2));
  expect_finite(geom.positions()[3]);
  /* The segment split selects the new control point. */
  EXPECT_EQ(paintcurve_geom_get_selection(geom, 3), PAINT_CURVE_SEL_POINT);
}

TEST_F(paint_curve_point_insert, segment_insert_on_vector_segment_keeps_vector_handles)
{
  bke::CurvesGeometry geom = bezier_geometry(3);
  geom.handle_positions_left_for_write();
  geom.handle_positions_right_for_write();
  geom.calculate_bezier_auto_handles();
  geom.handle_types_right_for_write()[0] = BEZIER_HANDLE_VECTOR;
  geom.handle_types_left_for_write()[1] = BEZIER_HANDLE_VECTOR;

  const int inserted = paintcurve_geometry_insert_point_at_segment(geom, 0, 1, 0, 0.5f);

  ASSERT_EQ(inserted, 1);
  EXPECT_EQ(geom.points_num(), 4);
  expect_offsets_consistent(geom);
  /* Splitting a vector segment keeps the whole split vector: the new point and both boundary
   * handles facing it. */
  EXPECT_EQ(geom.handle_types_right()[0], BEZIER_HANDLE_VECTOR);
  EXPECT_EQ(geom.handle_types_left()[1], BEZIER_HANDLE_VECTOR);
  EXPECT_EQ(geom.handle_types_right()[1], BEZIER_HANDLE_VECTOR);
  EXPECT_EQ(geom.handle_types_left()[2], BEZIER_HANDLE_VECTOR);
}

}  // namespace blender::ed::sculpt_paint::tests
