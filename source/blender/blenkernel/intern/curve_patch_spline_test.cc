/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "testing/testing.h"

#include "BKE_gtest_base.hh"

#include <cmath>

#include "BLI_index_range.hh"
#include "BLI_math_base.h"
#include "BLI_math_vector.hh"
#include "BLI_span.hh"
#include "BLI_vector.hh"

#include "BKE_curve_patch.hh"

namespace blender::bke::tests {

/** Fixture: registers the CPP types and attribute providers CurvesGeometry needs. */
class paint_curve_patch_spline : public bke::BlenderGTestBase {};

/** Fixture: registers the CPP types and attribute providers CurvesGeometry needs. */
class paint_curve_patch_spline_2d : public bke::BlenderGTestBase {};

/** Fixture: registers the CPP types and attribute providers CurvesGeometry needs. */
class paint_curve_patch_stamps : public bke::BlenderGTestBase {};

TEST_F(paint_curve_patch_spline, empty_when_fewer_than_two_points)
{
  CurvePatchSpline spline;
  const float3 one_point[1] = {float3(0.0f)};
  spline.build_from_positions(Span(one_point, 1));
  EXPECT_TRUE(spline.is_empty());
  EXPECT_EQ(spline.total_length(), 0.0f);
}

TEST_F(paint_curve_patch_spline, straight_line_total_length_and_evaluate)
{
  CurvePatchSpline spline;
  const float3 points[3] = {
      float3(0.0f, 0.0f, 0.0f), float3(1.0f, 0.0f, 0.0f), float3(2.0f, 0.0f, 0.0f)};
  spline.build_from_positions(Span(points, 3));

  EXPECT_FALSE(spline.is_empty());
  EXPECT_NEAR(spline.total_length(), 2.0f, 1e-5f);

  const float3 mid = spline.evaluate(1.0f);
  EXPECT_NEAR(mid.x, 1.0f, 1e-5f);
  EXPECT_NEAR(mid.y, 0.0f, 1e-5f);

  /* Out-of-range `s` clamps instead of extrapolating. */
  const float3 past_end = spline.evaluate(100.0f);
  EXPECT_NEAR(past_end.x, 2.0f, 1e-5f);
}

TEST_F(paint_curve_patch_spline, tangent_points_along_positive_x)
{
  CurvePatchSpline spline;
  const float3 points[2] = {float3(0.0f, 0.0f, 0.0f), float3(1.0f, 0.0f, 0.0f)};
  spline.build_from_positions(Span(points, 2));

  const float3 tan = spline.tangent_at(0.5f);
  EXPECT_NEAR(tan.x, 1.0f, 1e-5f);
  EXPECT_NEAR(tan.y, 0.0f, 1e-5f);
  EXPECT_NEAR(tan.z, 0.0f, 1e-5f);
}

TEST_F(paint_curve_patch_spline, closest_point_reports_correct_arc_length_and_side)
{
  CurvePatchSpline spline;
  const float3 points[2] = {float3(0.0f, 0.0f, 0.0f), float3(2.0f, 0.0f, 0.0f)};
  spline.build_from_positions(Span(points, 2));
  spline.plane_normal = float3(0.0f, 0.0f, 1.0f);

  /* Query 1 unit off to the +Y side, above the midpoint. */
  float s, lateral, normal_dist;
  float3 tangent;
  spline.closest_point(float3(1.0f, 1.0f, 0.0f), s, tangent, lateral, &normal_dist);

  EXPECT_NEAR(s, 1.0f, 1e-5f);
  EXPECT_NEAR(tangent.x, 1.0f, 1e-5f);
  /* side_axis = normalize(cross((0,0,1), (1,0,0))) = (0,1,0), so lateral should be +1. */
  EXPECT_NEAR(lateral, 1.0f, 1e-5f);
  /* Query is in the z=0 plane, so normal_dist (along plane_normal=(0,0,1)) is 0. */
  EXPECT_NEAR(normal_dist, 0.0f, 1e-5f);

  /* Query on the opposite side reports the opposite sign. */
  float s2, lateral2, normal_dist2;
  float3 tangent2;
  spline.closest_point(float3(1.0f, -1.0f, 0.0f), s2, tangent2, lateral2, &normal_dist2);
  EXPECT_NEAR(lateral2, -1.0f, 1e-5f);
  EXPECT_NEAR(normal_dist2, 0.0f, 1e-5f);

  /* Query lifted off the plane: lateral stays in-plane (+1 along Y), normal_dist captures the
   * out-of-plane offset along plane_normal (z=+2). This is the decomposition the relief action
   * uses to reject vertices on perpendicular faces. */
  float s3, lateral3, normal_dist3;
  float3 tangent3;
  spline.closest_point(float3(1.0f, 1.0f, 2.0f), s3, tangent3, lateral3, &normal_dist3);
  EXPECT_NEAR(lateral3, 1.0f, 1e-5f);
  EXPECT_NEAR(normal_dist3, 2.0f, 1e-5f);
}

TEST_F(paint_curve_patch_spline, closest_point_extends_arc_length_past_curve_ends)
{
  CurvePatchSpline spline;
  const float3 points[2] = {float3(0.0f, 0.0f, 0.0f), float3(2.0f, 0.0f, 0.0f)};
  spline.build_from_positions(Span(points, 2));
  spline.plane_normal = float3(0.0f, 0.0f, 1.0f);

  /* Query 1 unit past the far end, exactly on the curve's own line -- `lateral`/`normal_dist` are
   * both ~0, so only `r_s` reaching past `total_length()` can reveal this is outside the curve. */
  float s, lateral, normal_dist;
  float3 tangent;
  spline.closest_point(float3(3.0f, 0.0f, 0.0f), s, tangent, lateral, &normal_dist);
  EXPECT_NEAR(s, 3.0f, 1e-5f);
  EXPECT_NEAR(lateral, 0.0f, 1e-5f);
  EXPECT_NEAR(normal_dist, 0.0f, 1e-5f);

  /* Same, 1 unit before the near end. */
  float s2, lateral2, normal_dist2;
  float3 tangent2;
  spline.closest_point(float3(-1.0f, 0.0f, 0.0f), s2, tangent2, lateral2, &normal_dist2);
  EXPECT_NEAR(s2, -1.0f, 1e-5f);
  EXPECT_NEAR(lateral2, 0.0f, 1e-5f);
  EXPECT_NEAR(normal_dist2, 0.0f, 1e-5f);

  /* A query still inside the curve keeps reporting the ordinary clamped-range arc-length. */
  float s3, lateral3, normal_dist3;
  float3 tangent3;
  spline.closest_point(float3(1.0f, 0.0f, 0.0f), s3, tangent3, lateral3, &normal_dist3);
  EXPECT_NEAR(s3, 1.0f, 1e-5f);
}

TEST_F(paint_curve_patch_spline, radius_at_interpolates_linearly)
{
  CurvePatchSpline spline;
  const float3 points[3] = {
      float3(0.0f, 0.0f, 0.0f), float3(1.0f, 0.0f, 0.0f), float3(2.0f, 0.0f, 0.0f)};
  const float radii[3] = {1.0f, 2.0f, 4.0f};
  spline.build_from_positions(Span(points, 3), Span(radii, 3));

  EXPECT_NEAR(spline.radius_at(0.0f), 1.0f, 1e-5f);
  EXPECT_NEAR(spline.radius_at(0.5f), 1.5f, 1e-5f);
  EXPECT_NEAR(spline.radius_at(1.0f), 2.0f, 1e-5f);
  EXPECT_NEAR(spline.radius_at(1.5f), 3.0f, 1e-5f);
  EXPECT_NEAR(spline.radius_at(2.0f), 4.0f, 1e-5f);
}

TEST_F(paint_curve_patch_spline, radius_at_clamps_out_of_range_s)
{
  CurvePatchSpline spline;
  const float3 points[2] = {float3(0.0f, 0.0f, 0.0f), float3(1.0f, 0.0f, 0.0f)};
  const float radii[2] = {1.0f, 3.0f};
  spline.build_from_positions(Span(points, 2), Span(radii, 2));

  EXPECT_NEAR(spline.radius_at(-5.0f), 1.0f, 1e-5f);
  EXPECT_NEAR(spline.radius_at(100.0f), 3.0f, 1e-5f);
}

TEST_F(paint_curve_patch_spline, opacity_at_defaults_to_one_without_attribute)
{
  CurvePatchSpline spline;
  const float3 points[2] = {float3(0.0f, 0.0f, 0.0f), float3(1.0f, 0.0f, 0.0f)};
  spline.build_from_positions(Span(points, 2));

  /* Curves authored before the per-point attribute existed must stay fully opaque. */
  EXPECT_NEAR(spline.opacity_at(0.0f), 1.0f, 1e-6f);
  EXPECT_NEAR(spline.opacity_at(0.5f), 1.0f, 1e-6f);
  EXPECT_NEAR(spline.opacity_at(100.0f), 1.0f, 1e-6f);
}

TEST_F(paint_curve_patch_spline, opacity_field_stays_inactive_for_opaque_points)
{
  CurvePatchSpline spline;
  const float3 points[3] = {
      float3(0.0f, 0.0f, 0.0f), float3(1.0f, 0.0f, 0.0f), float3(2.0f, 0.0f, 0.0f)};
  spline.build_from_positions(Span(points, 3));
  spline.control_point_lengths = Vector<float>{0.0f, 1.0f, 2.0f};
  const float opacities[3] = {1.0f, 1.0f, 1.0f};
  const float falloffs[3] = {1.0f, 1.0f, 1.0f};
  spline.opacity_field_build(Span(opacities, 3), Span(falloffs, 3), /*curve_width=*/1.0f);

  /* Nothing lowers the opacity, so the field must not be built at all -- every relief sample would
   * otherwise pay for a loop whose result is known to be 1. */
  EXPECT_FALSE(spline.opacity_field_active());
  EXPECT_NEAR(spline.opacity_at(1.0f), 1.0f, 1e-6f);
}

TEST_F(paint_curve_patch_spline, opacity_field_is_exact_at_the_point_and_has_finite_reach)
{
  CurvePatchSpline spline;
  const float3 points[3] = {
      float3(0.0f, 0.0f, 0.0f), float3(1.0f, 0.0f, 0.0f), float3(2.0f, 0.0f, 0.0f)};
  spline.build_from_positions(Span(points, 3));
  spline.control_point_lengths = Vector<float>{0.0f, 1.0f, 2.0f};
  const float opacities[3] = {1.0f, 0.0f, 1.0f};
  const float falloffs[3] = {1.0f, 1.0f, 1.0f};
  spline.opacity_field_build(Span(opacities, 3), Span(falloffs, 3), /*curve_width=*/0.5f);

  /* The point itself is exactly transparent -- no neighbour dilutes it. The Gaussian reach is half
   * a unit in each direction, independent of the one-unit distance to the neighbours. */
  EXPECT_NEAR(spline.opacity_at(0.0f), 1.0f, 1e-3f);
  EXPECT_NEAR(spline.opacity_at(1.0f), 0.0f, 1e-5f);
  EXPECT_NEAR(spline.opacity_at(2.0f), 1.0f, 1e-3f);
  /* Halfway through the falloff: exp(-2 * 0.5^2) = 0.6065, so opacity = 0.3935. */
  EXPECT_NEAR(spline.opacity_at(0.75f), 0.39347f, 1e-5f);
  EXPECT_NEAR(spline.opacity_at(1.25f), 0.39347f, 1e-5f);
  /* At the nominal reach exp(-2) = 0.1353 of the point's influence remains: the tail eases out
   * instead of snapping to full opacity at a hard edge. */
  EXPECT_NEAR(spline.opacity_at(0.5f), 0.864665f, 1e-5f);
  EXPECT_NEAR(spline.opacity_at(1.5f), 0.864665f, 1e-5f);
}

TEST_F(paint_curve_patch_spline, opacity_field_overlapping_points_accumulate)
{
  CurvePatchSpline spline;
  const float3 points[3] = {
      float3(0.0f, 0.0f, 0.0f), float3(1.0f, 0.0f, 0.0f), float3(2.0f, 0.0f, 0.0f)};
  spline.build_from_positions(Span(points, 3));
  spline.control_point_lengths = Vector<float>{0.0f, 1.0f, 2.0f};
  const float opacities[3] = {0.0f, 0.0f, 1.0f};
  const float falloffs[3] = {1.0f, 1.0f, 1.0f};
  spline.opacity_field_build(Span(opacities, 3), Span(falloffs, 3), /*curve_width=*/1.0f);

  /* Both low points reach the sample between them, so the transparency accumulates and clamps. */
  EXPECT_NEAR(spline.opacity_at(0.0f), 0.0f, 1e-5f);
  EXPECT_NEAR(spline.opacity_at(0.5f), 0.0f, 1e-5f);
  EXPECT_NEAR(spline.opacity_at(1.0f), 0.0f, 1e-5f);
  /* The third point is opaque; the first two only leave their (small) Gaussian tails here. */
  EXPECT_NEAR(spline.opacity_at(2.0f), 0.86433f, 1e-5f);
}

TEST_F(paint_curve_patch_spline, opacity_field_uses_per_point_falloff)
{
  CurvePatchSpline spline;
  const float3 points[3] = {
      float3(0.0f, 0.0f, 0.0f), float3(1.0f, 0.0f, 0.0f), float3(2.0f, 0.0f, 0.0f)};
  spline.build_from_positions(Span(points, 3));
  spline.control_point_lengths = Vector<float>{0.0f, 1.0f, 2.0f};
  const float opacities[3] = {1.0f, 0.0f, 1.0f};
  /* Only the middle point's reach is shortened: one half-width instead of a full width. */
  const float falloffs[3] = {1.0f, 0.5f, 1.0f};
  spline.opacity_field_build(Span(opacities, 3), Span(falloffs, 3), /*curve_width=*/1.0f);

  EXPECT_NEAR(spline.opacity_at(1.0f), 0.0f, 1e-5f);
  EXPECT_NEAR(spline.opacity_at(0.75f), 0.39347f, 1e-5f);
  /* This sample is outside the shortened point's nominal reach; only its Gaussian tail remains. */
  EXPECT_NEAR(spline.opacity_at(0.4f), 0.94387f, 1e-4f);
  EXPECT_NEAR(spline.opacity_at(1.6f), 0.94387f, 1e-4f);
}

TEST_F(paint_curve_patch_spline, closest_s_near_refines_a_quantized_hint)
{
  CurvePatchSpline spline;
  const float3 points[3] = {
      float3(0.0f, 0.0f, 0.0f), float3(1.0f, 0.0f, 0.0f), float3(2.0f, 0.0f, 0.0f)};
  spline.build_from_positions(Span(points, 3));

  /* A hint off by a texel is pulled onto the true projection, whatever the lateral offset. */
  EXPECT_NEAR(spline.closest_s_near(float3(0.73f, 0.4f, 0.0f), 0.7f, 0.2f), 0.73f, 1e-5f);
  EXPECT_NEAR(spline.closest_s_near(float3(1.26f, -0.4f, 0.0f), 1.3f, 0.2f), 1.26f, 1e-5f);
  /* The result never leaves the window: the true projection (1.5) is further than allowed. */
  EXPECT_NEAR(spline.closest_s_near(float3(1.5f, 0.0f, 0.0f), 1.0f, 0.2f), 1.2f, 1e-5f);
}

TEST_F(paint_curve_patch_spline, tile_span_default_is_hybrid_min)
{
  /* Short curve (shorter than one diameter): span == total_length. */
  EXPECT_FLOAT_EQ(curve_patch_texture_tile_span(CurvePatchLengthMode::Default, 1, 1.0f, 2.0f),
                  1.0f);
  /* Long curve (longer than one diameter): span == 2 * radius. */
  EXPECT_FLOAT_EQ(curve_patch_texture_tile_span(CurvePatchLengthMode::Default, 1, 10.0f, 2.0f),
                  4.0f);
}

TEST_F(paint_curve_patch_spline, tile_span_repeat_divides_length)
{
  EXPECT_FLOAT_EQ(curve_patch_texture_tile_span(CurvePatchLengthMode::Repeat, 1, 10.0f, 2.0f),
                  10.0f);
  EXPECT_FLOAT_EQ(curve_patch_texture_tile_span(CurvePatchLengthMode::Repeat, 4, 10.0f, 2.0f),
                  2.5f);
}

TEST_F(paint_curve_patch_spline, tile_span_repeat_clamps_below_one)
{
  /* A repeat count that somehow bypassed RNA's 1..64 range must not divide by zero. */
  EXPECT_FLOAT_EQ(curve_patch_texture_tile_span(CurvePatchLengthMode::Repeat, 0, 10.0f, 2.0f),
                  10.0f);
  EXPECT_FLOAT_EQ(curve_patch_texture_tile_span(CurvePatchLengthMode::Repeat, -5, 10.0f, 2.0f),
                  10.0f);
}

TEST_F(paint_curve_patch_spline, tile_span_stretch_is_total_length)
{
  EXPECT_FLOAT_EQ(curve_patch_texture_tile_span(CurvePatchLengthMode::Stretch, 1, 10.0f, 2.0f),
                  10.0f);
  EXPECT_FLOAT_EQ(curve_patch_texture_tile_span(CurvePatchLengthMode::Stretch, 1, 0.5f, 2.0f),
                  0.5f);
}

TEST_F(paint_curve_patch_spline, tile_span_unknown_mode_falls_back_to_default)
{
  EXPECT_FLOAT_EQ(curve_patch_texture_tile_span(CurvePatchLengthMode(99), 1, 10.0f, 2.0f), 4.0f);
}

TEST_F(paint_curve_patch_spline, cyclic_build_closes_the_loop)
{
  /* The four corners of a unit square, as a cyclic curve's evaluated points would arrive: the
   * first corner is NOT repeated at the end. */
  const float3 corners[4] = {float3(0.0f, 0.0f, 0.0f),
                             float3(1.0f, 0.0f, 0.0f),
                             float3(1.0f, 1.0f, 0.0f),
                             float3(0.0f, 1.0f, 0.0f)};

  CurvePatchSpline open_spline;
  open_spline.build_from_positions(Span(corners, 4));
  EXPECT_FALSE(open_spline.cyclic);
  /* Three sides only -- the closing one is not part of an open curve. */
  EXPECT_NEAR(open_spline.total_length(), 3.0f, 1e-5f);

  CurvePatchSpline closed_spline;
  closed_spline.build_from_positions(Span(corners, 4), {}, /*cyclic=*/true);
  EXPECT_TRUE(closed_spline.cyclic);
  EXPECT_EQ(closed_spline.poly_3d.size(), 5);
  EXPECT_EQ(closed_spline.poly_3d.last(), closed_spline.poly_3d.first());
  /* The full perimeter, closing side included. */
  EXPECT_NEAR(closed_spline.total_length(), 4.0f, 1e-5f);
}

TEST_F(paint_curve_patch_spline, cyclic_build_makes_join_tangent_continuous)
{
  const float3 corners[4] = {float3(0.0f, 0.0f, 0.0f),
                             float3(1.0f, 0.0f, 0.0f),
                             float3(1.0f, 1.0f, 0.0f),
                             float3(0.0f, 1.0f, 0.0f)};
  CurvePatchSpline spline;
  spline.build_from_positions(Span(corners, 4), {}, /*cyclic=*/true);

  /* The join's two coincident vertices must report the SAME tangent, otherwise the ribbon's UV
   * creases exactly where the pattern has to meet itself. */
  const float3 first = spline.tangents_3d.first();
  const float3 last = spline.tangents_3d.last();
  EXPECT_NEAR(first.x, last.x, 1e-5f);
  EXPECT_NEAR(first.y, last.y, 1e-5f);
  EXPECT_NEAR(first.z, last.z, 1e-5f);
}

TEST_F(paint_curve_patch_spline, tile_span_cyclic_snaps_to_whole_tiles)
{
  /* Default mode on a length of 10 with radius 2 wants a 4.0 tile -- 2.5 tiles around the loop,
   * which would cut the last one mid-pattern. Snapped to 3 whole tiles. */
  EXPECT_FLOAT_EQ(curve_patch_texture_tile_span(
                      CurvePatchLengthMode::Default, 1, 10.0f, 2.0f, /*cyclic=*/true),
                  10.0f / 3.0f);
  /* Repeat and Stretch already divide the length into whole tiles and must come out unchanged. */
  EXPECT_FLOAT_EQ(
      curve_patch_texture_tile_span(CurvePatchLengthMode::Repeat, 4, 10.0f, 2.0f, /*cyclic=*/true),
      2.5f);
  EXPECT_FLOAT_EQ(curve_patch_texture_tile_span(
                      CurvePatchLengthMode::Stretch, 1, 10.0f, 2.0f, /*cyclic=*/true),
                  10.0f);
}

/* A 10-unit straight line, radius 1, spacing 0.5 (i.e. 1.0 world units between stamps) and no
 * randomization: stamps land on an exact 1-unit grid. */
TEST_F(paint_curve_patch_stamps, spacing_controls_count_and_positions)
{
  CurvePatchSpline spline;
  const float3 points[2] = {float3(0.0f, 0.0f, 0.0f), float3(10.0f, 0.0f, 0.0f)};
  spline.build_from_positions(Span(points, 2));

  Vector<CurvePatchStamp> stamps;
  curve_patch_stamps_build(
      spline, 1.0f, 0.5f, 0.0f, CurvePatchStampRandom{}, 0.0f, 0.0f, 1u, {}, stamps);

  EXPECT_EQ(stamps.size(), 11);
  EXPECT_NEAR(stamps[0].center_v, 0.0f, 1e-5f);
  EXPECT_NEAR(stamps[1].center_v, 1.0f, 1e-5f);
  EXPECT_NEAR(stamps.last().center_v, 10.0f, 1e-5f);
  for (const CurvePatchStamp &stamp : stamps) {
    EXPECT_NEAR(stamp.center_u, 0.0f, 1e-6f);
    EXPECT_NEAR(stamp.half_extent, 1.0f, 1e-6f);
    EXPECT_NEAR(stamp.strength, 1.0f, 1e-6f);
  }
}

/* The same seed must reproduce the same layout -- the relief is recomputed from scratch on every
 * interactive event, so any drift would make the patch flicker. */
TEST_F(paint_curve_patch_stamps, same_seed_is_reproducible_different_seed_is_not)
{
  CurvePatchSpline spline;
  const float3 points[2] = {float3(0.0f, 0.0f, 0.0f), float3(10.0f, 0.0f, 0.0f)};
  spline.build_from_positions(Span(points, 2));

  Vector<CurvePatchStamp> a, b, c;
  const CurvePatchStampRandom random{.size = 0.5f, .strength = 0.5f};
  curve_patch_stamps_build(spline, 1.0f, 0.5f, 0.5f, random, 0.0f, 1.0f, 7u, {}, a);
  curve_patch_stamps_build(spline, 1.0f, 0.5f, 0.5f, random, 0.0f, 1.0f, 7u, {}, b);
  curve_patch_stamps_build(spline, 1.0f, 0.5f, 0.5f, random, 0.0f, 1.0f, 8u, {}, c);

  ASSERT_EQ(a.size(), b.size());
  ASSERT_EQ(a.size(), c.size());
  bool c_differs = false;
  for (const int i : a.index_range()) {
    EXPECT_FLOAT_EQ(a[i].center_v, b[i].center_v);
    EXPECT_FLOAT_EQ(a[i].center_u, b[i].center_u);
    EXPECT_FLOAT_EQ(a[i].half_extent, b[i].half_extent);
    EXPECT_FLOAT_EQ(a[i].angle, b[i].angle);
    EXPECT_FLOAT_EQ(a[i].strength, b[i].strength);
    c_differs |= (a[i].center_u != c[i].center_u);
  }
  EXPECT_TRUE(c_differs);
}

/* Random Spacing shifts each stamp along the curve but never changes how many are laid out. */
TEST_F(paint_curve_patch_stamps, spacing_random_shifts_positions_without_changing_count)
{
  CurvePatchSpline spline;
  const float3 points[2] = {float3(0.0f, 0.0f, 0.0f), float3(10.0f, 0.0f, 0.0f)};
  spline.build_from_positions(Span(points, 2));

  Vector<CurvePatchStamp> plain, shifted;
  curve_patch_stamps_build(
      spline, 1.0f, 0.5f, 0.0f, CurvePatchStampRandom{}, 0.0f, 0.0f, 5u, {}, plain);
  curve_patch_stamps_build(spline,
                           1.0f,
                           0.5f,
                           0.0f,
                           CurvePatchStampRandom{.spacing = 0.5f},
                           0.0f,
                           0.0f,
                           5u,
                           {},
                           shifted);

  ASSERT_EQ(plain.size(), shifted.size());
  bool moved = false;
  for (const int i : plain.index_range()) {
    /* A shift is at most half a stamp step (the step is 1 world unit here). */
    const float shift = std::abs(shifted[i].center_v - plain[i].center_v);
    EXPECT_LE(shift, 0.5f + 1e-5f);
    moved |= shift > 1e-4f;
  }
  EXPECT_TRUE(moved);
}

/* Jitter Axis scatters the stamps on one local axis only: X is the lateral center_u, Y the
 * along-curve center_v. */
TEST_F(paint_curve_patch_stamps, jitter_axis_scatters_one_local_axis_only)
{
  CurvePatchSpline spline;
  const float3 points[2] = {float3(0.0f, 0.0f, 0.0f), float3(10.0f, 0.0f, 0.0f)};
  spline.build_from_positions(Span(points, 2));

  Vector<CurvePatchStamp> x_only, y_only;
  curve_patch_stamps_build(
      spline,
      1.0f,
      0.5f,
      0.5f,
      CurvePatchStampRandom{.jitter_axis = BRUSH_JITTER_AXIS_X},
      0.0f,
      0.0f,
      9u,
      {},
      x_only);
  curve_patch_stamps_build(
      spline,
      1.0f,
      0.5f,
      0.5f,
      CurvePatchStampRandom{.jitter_axis = BRUSH_JITTER_AXIS_Y},
      0.0f,
      0.0f,
      9u,
      {},
      y_only);

  ASSERT_EQ(x_only.size(), y_only.size());
  bool x_moved = false;
  bool y_moved = false;
  for (const int i : x_only.index_range()) {
    /* X keeps the exact unjittered center along the curve. */
    EXPECT_NEAR(x_only[i].center_v, float(i), 1e-6f);
    EXPECT_NEAR(y_only[i].center_u, 0.0f, 1e-6f);
    x_moved |= std::abs(x_only[i].center_u) > 1e-4f;
    y_moved |= std::abs(y_only[i].center_v - float(i)) > 1e-4f;
  }
  EXPECT_TRUE(x_moved);
  EXPECT_TRUE(y_moved);
}

/* A 100% Random Flip chance mirrors every stamp; the draw is per stamp and reproducible by seed. */
TEST_F(paint_curve_patch_stamps, flip_random_chance_mirrors_stamps)
{
  CurvePatchSpline spline;
  const float3 points[2] = {float3(0.0f, 0.0f, 0.0f), float3(10.0f, 0.0f, 0.0f)};
  spline.build_from_positions(Span(points, 2));

  const CurvePatchStampRandom mirrored{.flip_u = 1.0f, .flip_v = 1.0f};
  Vector<CurvePatchStamp> unflipped, flipped, flipped_again;
  curve_patch_stamps_build(
      spline, 1.0f, 0.5f, 0.0f, CurvePatchStampRandom{}, 0.0f, 0.0f, 3u, {}, unflipped);
  curve_patch_stamps_build(spline, 1.0f, 0.5f, 0.0f, mirrored, 0.0f, 0.0f, 3u, {}, flipped);
  curve_patch_stamps_build(spline, 1.0f, 0.5f, 0.0f, mirrored, 0.0f, 0.0f, 3u, {}, flipped_again);

  ASSERT_EQ(unflipped.size(), flipped.size());
  ASSERT_EQ(flipped.size(), flipped_again.size());
  for (const int i : unflipped.index_range()) {
    EXPECT_EQ(unflipped[i].flip, CurvePatchStampFlip_None);
    EXPECT_TRUE(flipped[i].flip & CurvePatchStampFlip_U);
    EXPECT_TRUE(flipped[i].flip & CurvePatchStampFlip_V);
    /* The layout is recomputed on every event, so the same seed must give the same mirror. */
    EXPECT_EQ(flipped[i].flip, flipped_again[i].flip);
  }
}

/* Randomization only ever reduces: a stamp never exceeds the brush radius or full strength, and
 * never drops to zero or below. Jitter stays inside the requested amount. */
TEST_F(paint_curve_patch_stamps, randomization_stays_in_range)
{
  CurvePatchSpline spline;
  const float3 points[2] = {float3(0.0f, 0.0f, 0.0f), float3(20.0f, 0.0f, 0.0f)};
  spline.build_from_positions(Span(points, 2));

  for (const uint32_t seed : {1u, 42u, 12345u}) {
    Vector<CurvePatchStamp> stamps;
    curve_patch_stamps_build(spline,
                             2.0f,
                             0.25f,
                             0.75f,
                             CurvePatchStampRandom{.size = 1.0f, .strength = 1.0f},
                             0.0f,
                             float(M_PI),
                             seed,
                             {},
                             stamps);
    ASSERT_FALSE(stamps.is_empty());
    for (const CurvePatchStamp &stamp : stamps) {
      EXPECT_GT(stamp.half_extent, 0.0f);
      EXPECT_LE(stamp.half_extent, 2.0f + 1e-6f);
      EXPECT_GT(stamp.strength, 0.0f);
      EXPECT_LE(stamp.strength, 1.0f + 1e-6f);
      EXPECT_LE(std::abs(stamp.center_u), 0.75f + 1e-6f);
    }
  }
}

/* Stamps must come out sorted by arc length even after jitter displaces them, because the relief
 * binary-searches this list by `center_v`. */
TEST_F(paint_curve_patch_stamps, sorted_by_arc_length_after_jitter)
{
  CurvePatchSpline spline;
  const float3 points[2] = {float3(0.0f, 0.0f, 0.0f), float3(20.0f, 0.0f, 0.0f)};
  spline.build_from_positions(Span(points, 2));

  Vector<CurvePatchStamp> stamps;
  curve_patch_stamps_build(
      spline, 2.0f, 0.25f, 2.0f, CurvePatchStampRandom{}, 0.0f, 0.0f, 3u, {}, stamps);
  for (const int i : IndexRange(1, stamps.size() - 1)) {
    EXPECT_GE(stamps[i].center_v, stamps[i - 1].center_v);
  }
}

/* A closed loop gets a whole number of stamps so the seam does not carry two overlapping stamps,
 * mirroring what `curve_patch_texture_tile_span()` does for cyclic tiling. */
TEST_F(paint_curve_patch_stamps, cyclic_holds_a_whole_number_of_stamps)
{
  CurvePatchSpline spline;
  /* Square loop, perimeter 12: `build_from_positions` appends the closing edge itself. */
  const float3 points[4] = {float3(0.0f, 0.0f, 0.0f),
                            float3(3.0f, 0.0f, 0.0f),
                            float3(3.0f, 3.0f, 0.0f),
                            float3(0.0f, 3.0f, 0.0f)};
  spline.build_from_positions(Span(points, 4), {}, true);
  EXPECT_NEAR(spline.total_length(), 12.0f, 1e-5f);

  Vector<CurvePatchStamp> stamps;
  /* Requested step 2.5 does not divide 12; it is snapped to 2.4 (5 stamps) so the last stamp does
   * not land on top of the first. */
  curve_patch_stamps_build(
      spline, 1.0f, 1.25f, 0.0f, CurvePatchStampRandom{}, 0.0f, 0.0f, 1u, {}, stamps);
  EXPECT_EQ(stamps.size(), 5);
  EXPECT_NEAR(stamps[0].center_v, 0.0f, 1e-5f);
  EXPECT_NEAR(stamps.last().center_v, 9.6f, 1e-5f);
}

/* The stamp sitting at a loop's join reaches into `v < 0`, which the ribbon LUT -- spanning
 * `[0, L]` exactly on a cyclic curve -- cannot represent. A ghost copy at `+L` supplies that half
 * from the far side of the join. */
TEST_F(paint_curve_patch_stamps, cyclic_wrap_ghosts_a_stamp_near_the_start)
{
  Vector<CurvePatchStamp> stamps;
  CurvePatchStamp stamp;
  stamp.center_v = 0.1f;
  stamp.center_u = 0.3f;
  stamp.half_extent = 0.9f;
  stamp.angle = 0.7f;
  stamp.strength = 0.4f;
  stamps.append(stamp);

  curve_patch_stamps_add_cyclic_wrap(stamps, 12.0f, 1.0f);

  ASSERT_EQ(stamps.size(), 2);
  EXPECT_NEAR(stamps[0].center_v, 0.1f, 1e-5f);
  EXPECT_NEAR(stamps[1].center_v, 12.1f, 1e-5f);
  /* The ghost is the same stamp seen from the other side of the join, so everything but its arc
   * length must be identical -- that is what makes the texture meet itself. */
  EXPECT_FLOAT_EQ(stamps[1].center_u, 0.3f);
  EXPECT_FLOAT_EQ(stamps[1].half_extent, 0.9f);
  EXPECT_FLOAT_EQ(stamps[1].angle, 0.7f);
  EXPECT_FLOAT_EQ(stamps[1].strength, 0.4f);
}

/* The mirror case: a stamp just before the join needs its ghost at `-L`, since a vertex at a small
 * `s` searches a window that opens below zero. */
TEST_F(paint_curve_patch_stamps, cyclic_wrap_ghosts_a_stamp_near_the_end)
{
  Vector<CurvePatchStamp> stamps;
  CurvePatchStamp stamp;
  stamp.center_v = 11.7f;
  stamp.center_u = -0.2f;
  stamp.half_extent = 1.0f;
  stamp.angle = -0.5f;
  stamp.strength = 0.8f;
  stamps.append(stamp);

  curve_patch_stamps_add_cyclic_wrap(stamps, 12.0f, 1.0f);

  ASSERT_EQ(stamps.size(), 2);
  EXPECT_NEAR(stamps[0].center_v, -0.3f, 1e-5f);
  EXPECT_NEAR(stamps[1].center_v, 11.7f, 1e-5f);
  EXPECT_FLOAT_EQ(stamps[0].center_u, -0.2f);
  EXPECT_FLOAT_EQ(stamps[0].half_extent, 1.0f);
  EXPECT_FLOAT_EQ(stamps[0].angle, -0.5f);
  EXPECT_FLOAT_EQ(stamps[0].strength, 0.8f);
}

/* A stamp far from the join is already fully covered by the LUT and must not be duplicated --
 * a ghost there would be a second stamp in the middle of the loop. */
TEST_F(paint_curve_patch_stamps, cyclic_wrap_leaves_interior_stamps_alone)
{
  Vector<CurvePatchStamp> stamps;
  CurvePatchStamp stamp;
  stamp.center_v = 6.0f;
  stamps.append(stamp);

  curve_patch_stamps_add_cyclic_wrap(stamps, 12.0f, 1.0f);

  ASSERT_EQ(stamps.size(), 1);
  EXPECT_NEAR(stamps[0].center_v, 6.0f, 1e-5f);
}

/* The relief binary-searches the list by `center_v`, so the ghosts -- which land outside `[0, L]`
 * on both sides -- must leave it sorted. */
TEST_F(paint_curve_patch_stamps, cyclic_wrap_keeps_the_list_sorted)
{
  CurvePatchSpline spline;
  const float3 points[4] = {float3(0.0f, 0.0f, 0.0f),
                            float3(3.0f, 0.0f, 0.0f),
                            float3(3.0f, 3.0f, 0.0f),
                            float3(0.0f, 3.0f, 0.0f)};
  spline.build_from_positions(Span(points, 4), {}, true);

  Vector<CurvePatchStamp> stamps;
  curve_patch_stamps_build(spline,
                           1.0f,
                           0.5f,
                           0.3f,
                           CurvePatchStampRandom{.size = 0.5f, .strength = 0.5f},
                           0.0f,
                           1.0f,
                           11u,
                           {},
                           stamps);
  const int real_num = stamps.size();
  ASSERT_GT(real_num, 2);

  curve_patch_stamps_add_cyclic_wrap(stamps, spline.total_length(), float(M_SQRT2));

  EXPECT_GT(stamps.size(), real_num);
  for (const int i : IndexRange(1, stamps.size() - 1)) {
    EXPECT_GE(stamps[i].center_v, stamps[i - 1].center_v);
  }
}

TEST_F(paint_curve_patch_spline, stamp_pick_texture_empty_table)
{
  EXPECT_EQ(curve_patch_stamp_pick_texture({}, 0.0f), -1);
  EXPECT_EQ(curve_patch_stamp_pick_texture({}, 0.5f), -1);
}

TEST_F(paint_curve_patch_spline, stamp_pick_texture_zero_total_falls_back)
{
  /* Every slot disabled by a zero weight must degrade to the brush's own texture (-1), not to an
   * arbitrary slot -- otherwise zeroing every weight would silently keep stamping. */
  const float cdf[3] = {0.0f, 0.0f, 0.0f};
  EXPECT_EQ(curve_patch_stamp_pick_texture(Span(cdf, 3), 0.0f), -1);
  EXPECT_EQ(curve_patch_stamp_pick_texture(Span(cdf, 3), 0.99f), -1);
}

TEST_F(paint_curve_patch_spline, stamp_pick_texture_respects_weights)
{
  /* Weights 3:1 -- the cumulative table is {3, 4}. Sampled with a DETERMINISTIC sweep rather than
   * a generator so the assertion cannot flake. */
  const float cdf[2] = {3.0f, 4.0f};
  int first = 0;
  for (const int i : IndexRange(1000)) {
    const float random01 = float(i) / 1000.0f;
    const int index = curve_patch_stamp_pick_texture(Span(cdf, 2), random01);
    EXPECT_GE(index, 0);
    EXPECT_LT(index, 2);
    if (index == 0) {
      first++;
    }
  }
  EXPECT_NEAR(float(first) / 1000.0f, 0.75f, 0.01f);
}

TEST_F(paint_curve_patch_spline, stamp_pick_texture_clamps_at_both_ends)
{
  const float cdf[2] = {1.0f, 2.0f};
  EXPECT_EQ(curve_patch_stamp_pick_texture(Span(cdf, 2), 0.0f), 0);
  /* A `random01` that rounds up to the total must not run past the last slot. */
  EXPECT_EQ(curve_patch_stamp_pick_texture(Span(cdf, 2), 1.0f), 1);
  EXPECT_EQ(curve_patch_stamp_pick_texture(Span(cdf, 2), 1.5f), 1);
  /* A `random01` below zero must clamp at the LOW end too, landing in the first slot instead of
   * going negative through the table. */
  EXPECT_EQ(curve_patch_stamp_pick_texture(Span(cdf, 2), -0.5f), 0);
}

TEST_F(paint_curve_patch_spline, stamp_pick_texture_single_entry_table_always_zero)
{
  /* A one-slot list is the shape the real caller builds for a single enabled texture. It is also
   * the boundary case where the loop returns on its very first iteration. */
  const float cdf[1] = {1.0f};
  for (const float random01 : {0.0f, 0.25f, 0.5f, 0.75f, 1.0f}) {
    EXPECT_EQ(curve_patch_stamp_pick_texture(Span(cdf, 1), random01), 0);
  }
}

TEST_F(paint_curve_patch_spline, stamp_pick_texture_never_picks_zero_weight_slot)
{
  /* Slot 1 has zero width in the table (cumulative 1 -> 1), so no `random01` may land on it. */
  const float cdf[3] = {1.0f, 1.0f, 2.0f};
  for (const int i : IndexRange(1000)) {
    const int index = curve_patch_stamp_pick_texture(Span(cdf, 3), float(i) / 1000.0f);
    EXPECT_NE(index, 1);
  }
}

/* Reference implementation of the pre-caps `v` formula, copied verbatim from the Ribbon branch of
 * the Curve Patch re-stamp as it stood before this feature. `curve_patch_texture_zone_at()` with
 * `caps_enabled == false` must reproduce it exactly, or the caps feature has silently changed
 * every existing Curve Patch. */
static float reference_ribbon_v(const float s,
                                const float total_length,
                                const float radius,
                                const CurvePatchLengthMode length_mode,
                                const int length_repeat,
                                const bool cyclic)
{
  const float tile_span = curve_patch_texture_tile_span(
      length_mode, length_repeat, total_length, radius, cyclic);
  float v = tile_span > 1e-8f ? (cyclic ? s / tile_span * 2.0f - 1.0f :
                                          (s - total_length * 0.5f) / tile_span * 2.0f) :
                                0.0f;
  if (length_mode == CurvePatchLengthMode::Repeat) {
    v -= 2.0f * std::floor((v + 1.0f) * 0.5f);
  }
  return v;
}

TEST_F(paint_curve_patch_spline, texture_zone_caps_disabled_matches_reference)
{
  const CurvePatchLengthMode modes[3] = {
      CurvePatchLengthMode::Default, CurvePatchLengthMode::Repeat, CurvePatchLengthMode::Stretch};
  const float total_length = 7.5f;
  const float radius = 0.8f;
  for (const CurvePatchLengthMode mode : modes) {
    for (const bool cyclic : {false, true}) {
      for (const int i : IndexRange(50)) {
        const float s = total_length * float(i) / 49.0f;
        const CurvePatchTextureZoneSample sample = curve_patch_texture_zone_at(
            /*s=*/s,
            /*total_length=*/total_length,
            /*radius_for_middle_tile=*/radius,
            /*caps_enabled=*/false,
            /*cap_start_length=*/2.0f,
            /*cap_end_length=*/2.0f,
            /*length_mode=*/mode,
            /*length_repeat=*/3,
            /*cyclic=*/cyclic);
        EXPECT_EQ(sample.zone, CurvePatchTextureZone::Middle);
        EXPECT_TRUE(sample.valid);
        /* NOTE: `1e-5f`, not bit-exact equality -- `sample.v` and `reference_ribbon_v()` are the
         * same formula evaluated in two different translation units, and cross-TU float codegen
         * (e.g. differing use of extended-precision intermediates) is not guaranteed to reproduce
         * identical bits even for textually identical expressions. The CONTRACT is "same formula,
         * same operand order" (verified by inspection -- see the report), not "same bits"; the
         * tolerance is a concession to the compiler, not a loosening of that contract. */
        EXPECT_NEAR(sample.v, reference_ribbon_v(s, total_length, radius, mode, 3, cyclic), 1e-5f);
      }
    }
  }
}

TEST_F(paint_curve_patch_spline, texture_zone_boundaries)
{
  const float total_length = 10.0f;
  const float cap = 2.0f;
  const float eps = 1e-3f;

  const CurvePatchTextureZoneSample at_start = curve_patch_texture_zone_at(
      /*s=*/0.0f,
      /*total_length=*/total_length,
      /*radius_for_middle_tile=*/1.0f,
      /*caps_enabled=*/true,
      /*cap_start_length=*/cap,
      /*cap_end_length=*/cap,
      /*length_mode=*/CurvePatchLengthMode::Default,
      /*length_repeat=*/1,
      /*cyclic=*/false);
  EXPECT_EQ(at_start.zone, CurvePatchTextureZone::Start);
  EXPECT_NEAR(at_start.v, -1.0f, 1e-5f);

  const CurvePatchTextureZoneSample before_middle = curve_patch_texture_zone_at(
      /*s=*/cap - eps,
      /*total_length=*/total_length,
      /*radius_for_middle_tile=*/1.0f,
      /*caps_enabled=*/true,
      /*cap_start_length=*/cap,
      /*cap_end_length=*/cap,
      /*length_mode=*/CurvePatchLengthMode::Default,
      /*length_repeat=*/1,
      /*cyclic=*/false);
  EXPECT_EQ(before_middle.zone, CurvePatchTextureZone::Start);
  EXPECT_NEAR(before_middle.v, 1.0f, 1e-2f);

  const CurvePatchTextureZoneSample in_middle = curve_patch_texture_zone_at(
      /*s=*/total_length * 0.5f,
      /*total_length=*/total_length,
      /*radius_for_middle_tile=*/1.0f,
      /*caps_enabled=*/true,
      /*cap_start_length=*/cap,
      /*cap_end_length=*/cap,
      /*length_mode=*/CurvePatchLengthMode::Default,
      /*length_repeat=*/1,
      /*cyclic=*/false);
  EXPECT_EQ(in_middle.zone, CurvePatchTextureZone::Middle);
  EXPECT_TRUE(in_middle.valid);

  const CurvePatchTextureZoneSample at_end = curve_patch_texture_zone_at(
      /*s=*/total_length,
      /*total_length=*/total_length,
      /*radius_for_middle_tile=*/1.0f,
      /*caps_enabled=*/true,
      /*cap_start_length=*/cap,
      /*cap_end_length=*/cap,
      /*length_mode=*/CurvePatchLengthMode::Default,
      /*length_repeat=*/1,
      /*cyclic=*/false);
  EXPECT_EQ(at_end.zone, CurvePatchTextureZone::End);
  EXPECT_NEAR(at_end.v, 1.0f, 1e-5f);

  const CurvePatchTextureZoneSample end_begin = curve_patch_texture_zone_at(
      /*s=*/total_length - cap + eps,
      /*total_length=*/total_length,
      /*radius_for_middle_tile=*/1.0f,
      /*caps_enabled=*/true,
      /*cap_start_length=*/cap,
      /*cap_end_length=*/cap,
      /*length_mode=*/CurvePatchLengthMode::Default,
      /*length_repeat=*/1,
      /*cyclic=*/false);
  EXPECT_EQ(end_begin.zone, CurvePatchTextureZone::End);
  EXPECT_NEAR(end_begin.v, -1.0f, 1e-2f);
}

TEST_F(paint_curve_patch_spline, texture_zone_middle_value_with_caps)
{
  /* The three lines specific to this task -- `middle_offset = s - start_len`, `middle_length =
   * total - start - end`, `middle_cyclic = false` -- are only exercised by a Middle-zone sample
   * with caps enabled AND an explicit `v` check; `texture_zone_boundaries`'s `in_middle` case only
   * asserts `zone`/`valid`, so it would pass unchanged even if any of the three were dropped or
   * corrupted (e.g. `middle_offset = s`, or `middle_length = total_length`). */
  const CurvePatchTextureZoneSample mid = curve_patch_texture_zone_at(
      /*s=*/3.0f,
      /*total_length=*/10.0f,
      /*radius_for_middle_tile=*/1.0f,
      /*caps_enabled=*/true,
      /*cap_start_length=*/2.0f,
      /*cap_end_length=*/2.0f,
      /*length_mode=*/CurvePatchLengthMode::Default,
      /*length_repeat=*/1,
      /*cyclic=*/false);
  EXPECT_EQ(mid.zone, CurvePatchTextureZone::Middle);
  ASSERT_TRUE(mid.valid);
  /* start_len = end_len = 2, middle_length = 10 - 2 - 2 = 6, middle_offset = 3 - 2 = 1,
   * tile_span = min(middle_length, 2 * radius) = min(6, 2) = 2,
   * v = (middle_offset - middle_length * 0.5) / tile_span * 2 = (1 - 3) / 2 * 2 = -2.0.
   * (`s = 5` -- the curve's exact midpoint -- would be a weaker witness here: symmetry alone
   * forces `v == 0` there regardless of whether `middle_offset`/`middle_length` are computed
   * correctly.) */
  EXPECT_NEAR(mid.v, -2.0f, 1e-5f);

  /* Witness for `middle_cyclic = false`. On the `total_length = 10, cap = 2, radius = 1` numbers
   * above this would be a WEAK witness for the open-tiling forcing alone: with `middle_length = 6`
   * and `radius = 1`, #curve_patch_texture_tile_span's own pre-cyclic span is `min(6, 2) = 2`, and
   * its cyclic whole-tile snap rounds `6 / 2 = 3` (already whole) to the SAME 3 tiles, leaving
   * `tile_span == 2.0` either way -- so a caller that forgot to force `middle_cyclic = false`
   * would still pass by coincidence. Using `total_length = 11` instead makes `middle_length = 7`,
   * whose cyclic snap rounds `7 / 2 = 3.5` UP to 4 whole tiles and shrinks the span to `7 / 4
   * = 1.75`, `1.75 != 2.0` -- a real, checkable divergence between the open and cyclic tilings. */
  const CurvePatchTextureZoneSample cyclic_off = curve_patch_texture_zone_at(
      /*s=*/3.0f,
      /*total_length=*/11.0f,
      /*radius_for_middle_tile=*/1.0f,
      /*caps_enabled=*/true,
      /*cap_start_length=*/2.0f,
      /*cap_end_length=*/2.0f,
      /*length_mode=*/CurvePatchLengthMode::Default,
      /*length_repeat=*/1,
      /*cyclic=*/false);
  const CurvePatchTextureZoneSample cyclic_on = curve_patch_texture_zone_at(
      /*s=*/3.0f,
      /*total_length=*/11.0f,
      /*radius_for_middle_tile=*/1.0f,
      /*caps_enabled=*/true,
      /*cap_start_length=*/2.0f,
      /*cap_end_length=*/2.0f,
      /*length_mode=*/CurvePatchLengthMode::Default,
      /*length_repeat=*/1,
      /*cyclic=*/true);
  ASSERT_TRUE(cyclic_off.valid);
  ASSERT_TRUE(cyclic_on.valid);
  /* start_len = end_len = 2, middle_length = 11 - 2 - 2 = 7, middle_offset = 3 - 2 = 1. With the
   * middle correctly forced open (`middle_cyclic = false` regardless of the `cyclic` argument),
   * tile_span = min(7, 2) = 2 (no whole-tile snap applies), so both calls above must agree:
   * v = (1 - 7 * 0.5) / 2 * 2 = -2.5. If `middle_cyclic` were the caller's `cyclic` instead of a
   * forced `false`, `cyclic_on.v` would instead come from the CYCLIC branch's
   * `offset / span * 2 - 1` formula over the snapped `span = 1.75`:
   * v = 1 / 1.75 * 2 - 1 = 0.142857..., nowhere close to -2.5. */
  EXPECT_NEAR(cyclic_off.v, -2.5f, 1e-5f);
  EXPECT_NEAR(cyclic_on.v, -2.5f, 1e-5f);
}

TEST_F(paint_curve_patch_spline, texture_zone_caps_shrink_proportionally)
{
  /* Caps asking for 6 + 3 on a curve of 3 must scale by 1/3 and keep their 2:1 ratio, collapsing
   * the middle rather than letting either cap overrun the curve. */
  const float total_length = 3.0f;
  const CurvePatchTextureZoneSample at_boundary = curve_patch_texture_zone_at(
      /*s=*/2.0f + 1e-3f,
      /*total_length=*/total_length,
      /*radius_for_middle_tile=*/1.0f,
      /*caps_enabled=*/true,
      /*cap_start_length=*/6.0f,
      /*cap_end_length=*/3.0f,
      /*length_mode=*/CurvePatchLengthMode::Default,
      /*length_repeat=*/1,
      /*cyclic=*/false);
  /* Start took 2.0 of 3.0, so anything past it belongs to End. */
  EXPECT_EQ(at_boundary.zone, CurvePatchTextureZone::End);

  const CurvePatchTextureZoneSample inside_start = curve_patch_texture_zone_at(
      /*s=*/1.0f,
      /*total_length=*/total_length,
      /*radius_for_middle_tile=*/1.0f,
      /*caps_enabled=*/true,
      /*cap_start_length=*/6.0f,
      /*cap_end_length=*/3.0f,
      /*length_mode=*/CurvePatchLengthMode::Default,
      /*length_repeat=*/1,
      /*cyclic=*/false);
  EXPECT_EQ(inside_start.zone, CurvePatchTextureZone::Start);
  /* start_len scales to 6 * (3 / 9) = 2.0, so s = 1.0 sits at the midpoint of the Start zone's
   * single tile: v = (1 - 0) / 2 * 2 - 1 = 0.0. This alone pins down start_len's scale factor but
   * says nothing about end_len -- see `inside_end` below for the other half of the ratio. */
  EXPECT_NEAR(inside_start.v, 0.0f, 1e-5f);

  const CurvePatchTextureZoneSample inside_end = curve_patch_texture_zone_at(
      /*s=*/2.5f,
      /*total_length=*/total_length,
      /*radius_for_middle_tile=*/1.0f,
      /*caps_enabled=*/true,
      /*cap_start_length=*/6.0f,
      /*cap_end_length=*/3.0f,
      /*length_mode=*/CurvePatchLengthMode::Default,
      /*length_repeat=*/1,
      /*cyclic=*/false);
  EXPECT_EQ(inside_end.zone, CurvePatchTextureZone::End);
  /* end_len scales to 3 * (3 / 9) = 1.0, end_begin = 3 - 1 = 2.0, so s = 2.5 sits at the midpoint
   * of the End zone's single tile: v = (2.5 - 2.0) / 1.0 * 2 - 1 = 0.0. Without this, a wrong,
   * under-scaled end_len (e.g. 1.5, which would still pass `inside_start` and `at_boundary` above)
   * would go undetected -- `inside_start` only pins down start_len, and `at_boundary` only checks
   * which zone claims a point, not the scale factor `end_len` actually used inside End. */
  EXPECT_NEAR(inside_end.v, 0.0f, 1e-5f);
}

TEST_F(paint_curve_patch_spline, texture_zone_degenerate_middle_is_invalid)
{
  /* Caps exactly filling the curve leave no middle; a position that would fall there must report
   * invalid instead of dividing by a zero-length span. */
  const CurvePatchTextureZoneSample sample = curve_patch_texture_zone_at(
      /*s=*/5.0f,
      /*total_length=*/10.0f,
      /*radius_for_middle_tile=*/1.0f,
      /*caps_enabled=*/true,
      /*cap_start_length=*/5.0f,
      /*cap_end_length=*/5.0f,
      /*length_mode=*/CurvePatchLengthMode::Default,
      /*length_repeat=*/1,
      /*cyclic=*/false);
  EXPECT_FALSE(sample.valid);
}

TEST_F(paint_curve_patch_spline, texture_zone_zero_start_cap_is_unreachable)
{
  /* A zero Start Length is how an old file reads back, and how the UI disables the cap. No `s` may
   * land in that zone. */
  const CurvePatchTextureZoneSample sample = curve_patch_texture_zone_at(
      /*s=*/0.0f,
      /*total_length=*/10.0f,
      /*radius_for_middle_tile=*/1.0f,
      /*caps_enabled=*/true,
      /*cap_start_length=*/0.0f,
      /*cap_end_length=*/2.0f,
      /*length_mode=*/CurvePatchLengthMode::Default,
      /*length_repeat=*/1,
      /*cyclic=*/false);
  EXPECT_EQ(sample.zone, CurvePatchTextureZone::Middle);
  EXPECT_TRUE(sample.valid);
}

TEST_F(paint_curve_patch_stamps, stamps_build_without_cdf_uses_brush_texture)
{
  CurvePatchSpline spline;
  const float3 points[2] = {float3(0.0f), float3(10.0f, 0.0f, 0.0f)};
  spline.build_from_positions(Span(points, 2));

  Vector<CurvePatchStamp> stamps;
  curve_patch_stamps_build(/*spline=*/spline,
                           /*radius=*/1.0f,
                           /*spacing_frac=*/0.5f,
                           /*jitter_amount=*/0.0f,
                           /*random=*/CurvePatchStampRandom{},
                           /*base_angle=*/0.0f,
                           /*random_angle=*/0.0f,
                           /*seed=*/1234u,
                           /*texture_weights_cdf=*/{},
                           /*r_stamps=*/stamps);

  EXPECT_FALSE(stamps.is_empty());
  for (const CurvePatchStamp &stamp : stamps) {
    EXPECT_EQ(stamp.tex_index, -1);
  }
}

TEST_F(paint_curve_patch_stamps, stamps_build_texture_index_is_deterministic)
{
  CurvePatchSpline spline;
  const float3 points[2] = {float3(0.0f), float3(20.0f, 0.0f, 0.0f)};
  spline.build_from_positions(Span(points, 2));
  const float cdf[3] = {1.0f, 2.0f, 3.0f};

  Vector<CurvePatchStamp> a, b, c;
  curve_patch_stamps_build(/*spline=*/spline,
                           /*radius=*/1.0f,
                           /*spacing_frac=*/0.5f,
                           /*jitter_amount=*/0.0f,
                           /*random=*/CurvePatchStampRandom{},
                           /*base_angle=*/0.0f,
                           /*random_angle=*/0.0f,
                           /*seed=*/7u,
                           /*texture_weights_cdf=*/Span(cdf, 3),
                           /*r_stamps=*/a);
  curve_patch_stamps_build(/*spline=*/spline,
                           /*radius=*/1.0f,
                           /*spacing_frac=*/0.5f,
                           /*jitter_amount=*/0.0f,
                           /*random=*/CurvePatchStampRandom{},
                           /*base_angle=*/0.0f,
                           /*random_angle=*/0.0f,
                           /*seed=*/7u,
                           /*texture_weights_cdf=*/Span(cdf, 3),
                           /*r_stamps=*/b);
  curve_patch_stamps_build(/*spline=*/spline,
                           /*radius=*/1.0f,
                           /*spacing_frac=*/0.5f,
                           /*jitter_amount=*/0.0f,
                           /*random=*/CurvePatchStampRandom{},
                           /*base_angle=*/0.0f,
                           /*random_angle=*/0.0f,
                           /*seed=*/99u,
                           /*texture_weights_cdf=*/Span(cdf, 3),
                           /*r_stamps=*/c);

  ASSERT_EQ(a.size(), b.size());
  ASSERT_EQ(a.size(), c.size());
  bool any_differs = false;
  for (const int i : a.index_range()) {
    EXPECT_EQ(a[i].tex_index, b[i].tex_index);
    EXPECT_GE(a[i].tex_index, 0);
    EXPECT_LT(a[i].tex_index, 3);
    if (a[i].tex_index != c[i].tex_index) {
      any_differs = true;
    }
  }
  /* A different seed must actually reshuffle, or Reseed would be a no-op for textures. */
  EXPECT_TRUE(any_differs);
}

TEST_F(paint_curve_patch_stamps, cyclic_wrap_ghosts_inherit_texture_index)
{
  CurvePatchSpline spline;
  const float3 points[4] = {float3(0.0f, 0.0f, 0.0f),
                            float3(4.0f, 0.0f, 0.0f),
                            float3(4.0f, 4.0f, 0.0f),
                            float3(0.0f, 4.0f, 0.0f)};
  /* NOTE: the brief's Step 1 listing for this test omits the `radii` argument here (`Span(points,
   * 4), true`), which would try to bind `true` to `Span<float> radii` and fail to compile. Fixed
   * to match the established cyclic-build call pattern used throughout this file (e.g.
   * `cyclic_wrap_keeps_the_list_sorted` above). */
  spline.build_from_positions(Span(points, 4), {}, true);
  const float cdf[2] = {1.0f, 2.0f};

  Vector<CurvePatchStamp> stamps;
  curve_patch_stamps_build(/*spline=*/spline,
                           /*radius=*/0.5f,
                           /*spacing_frac=*/0.5f,
                           /*jitter_amount=*/0.0f,
                           /*random=*/CurvePatchStampRandom{},
                           /*base_angle=*/0.0f,
                           /*random_angle=*/0.0f,
                           /*seed=*/3u,
                           /*texture_weights_cdf=*/Span(cdf, 2),
                           /*r_stamps=*/stamps);
  const int real_num = stamps.size();
  /* Snapshot the real stamps' `(center_v, tex_index)` BEFORE the wrap call, since it appends
   * ghosts to this same vector and re-sorts it -- afterwards there is no way to tell a real stamp
   * from a ghost by position in the array alone. */
  const Vector<CurvePatchStamp> real_stamps = stamps;
  const float total_length = spline.total_length();

  curve_patch_stamps_add_cyclic_wrap(stamps, total_length, 1.0f);
  ASSERT_GT(stamps.size(), real_num);

  /* A ghost is a whole-struct copy of a real stamp with `center_v` displaced by exactly
   * `+total_length` (near the start) or `-total_length` (near the end) -- see
   * #curve_patch_stamps_add_cyclic_wrap. Reversing that displacement recovers the source's
   * `center_v` and, matched back into the snapshot above, its `tex_index`: that is the actual
   * claim this test exists to check (a regression where ghosts drew a FRESH `tex_index` instead of
   * inheriting one would still leave every value in range, which is all the old assertion
   * checked). Real stamps stay within `[0, total_length)` (`curve_patch_stamps_build` never places
   * one AT the seam for a cyclic curve), so testing which side of that range a stamp falls on
   * unambiguously tells ghost from real and picks the correct displacement to undo. */
  for (const CurvePatchStamp &stamp : stamps) {
    EXPECT_GE(stamp.tex_index, 0);
    EXPECT_LT(stamp.tex_index, 2);

    float source_v = stamp.center_v;
    if (source_v >= total_length) {
      source_v -= total_length;
    }
    else if (source_v < 0.0f) {
      source_v += total_length;
    }

    int source_tex_index = -2;
    for (const CurvePatchStamp &real : real_stamps) {
      if (std::abs(real.center_v - source_v) < 1e-4f) {
        source_tex_index = real.tex_index;
        break;
      }
    }
    ASSERT_NE(source_tex_index, -2) << "no source stamp found for center_v=" << stamp.center_v;
    EXPECT_EQ(stamp.tex_index, source_tex_index);
  }
}

TEST_F(paint_curve_patch_spline, normals_cyclic_closing_sample)
{
  CurvePatchSpline spline;
  Vector<float3> points, normals;
  for (const int i : IndexRange(4)) {
    const float a = float(M_PI) * 0.5f * float(i);
    points.append(float3(std::cos(a), std::sin(a), 0.0f));
    normals.append(float3(0.0f, 0.0f, 1.0f));
  }
  spline.build_from_positions(points.as_span(), {}, true, normals.as_span());

  /* The closing sample is appended inside `build_from_positions`, and the normal has to follow it,
   * otherwise the `poly_3d` and `normals_3d` indices drift apart on that last sample. */
  EXPECT_EQ(spline.normals_3d.size(), spline.poly_3d.size());
  EXPECT_V3_NEAR(spline.normals_3d.last(), float3(0.0f, 0.0f, 1.0f), 1e-6f);
}

TEST_F(paint_curve_patch_spline, smooth_normals_box_filter)
{
  CurvePatchSpline spline;
  Vector<float3> points, normals;
  /* A straight line along X of length 1.0, whose normal turns by 90 degrees exactly at the middle.
   */
  for (const int i : IndexRange(11)) {
    points.append(float3(float(i) * 0.1f, 0.0f, 0.0f));
    normals.append(i < 5 ? float3(0.0f, 0.0f, 1.0f) : float3(0.0f, 1.0f, 0.0f));
  }
  spline.build_from_positions(points.as_span(), {}, false, normals.as_span());
  curve_patch_spline_smooth_normals(spline, 0.4f);

  /* At the break the smoothed normal has to sit between the two inputs, not on either of them. */
  const float3 mid = spline.normals_smooth_3d[5];
  EXPECT_GT(mid.y, 0.2f);
  EXPECT_GT(mid.z, 0.2f);
  EXPECT_NEAR(math::length(mid), 1.0f, 1e-5f);
  /* Far from the break the field must not drift. */
  EXPECT_V3_NEAR(spline.normals_smooth_3d.first(), float3(0.0f, 0.0f, 1.0f), 1e-4f);
  EXPECT_V3_NEAR(spline.normals_smooth_3d.last(), float3(0.0f, 1.0f, 0.0f), 1e-4f);
}

TEST_F(paint_curve_patch_spline, normal_at_is_continuous_over_a_break)
{
  CurvePatchSpline spline;
  Vector<float3> points, normals;
  /* The same 90-degree break as above. Sampled through it, the relief's depth reference must not
   * step: a step here lands straight in `radial_dist` and shows as a hard seam across the strip.
   */
  for (const int i : IndexRange(21)) {
    points.append(float3(float(i) * 0.1f, 0.0f, 0.0f));
    normals.append(i < 10 ? float3(0.0f, 0.0f, 1.0f) : float3(1.0f, 0.0f, 0.0f));
  }
  spline.build_from_positions(points.as_span(), {}, false, normals.as_span());
  curve_patch_spline_smooth_normals(spline, 0.4f);

  float3 prev = spline.normal_at(0.0f);
  for (const int i : IndexRange(1, 200)) {
    const float3 current = spline.normal_at(spline.total_length() * float(i) / 200.0f);
    EXPECT_NEAR(math::length(current), 1.0f, 1e-4f) << "step " << i;
    /* Two neighbouring samples are 1/200 of the curve apart; anything past a few degrees between
     * them is a discontinuity, not a turn. */
    EXPECT_GT(math::dot(current, prev), 0.99f) << "step " << i;
    prev = current;
  }
}

TEST_F(paint_curve_patch_spline, normal_at_falls_back_to_plane_normal)
{
  CurvePatchSpline spline;
  const float3 points[3] = {
      float3(0.0f, 0.0f, 0.0f), float3(1.0f, 0.0f, 0.0f), float3(2.0f, 0.0f, 0.0f)};
  spline.build_from_positions(Span(points, 3));
  spline.plane_normal = float3(0.0f, 0.0f, 2.0f);

  /* No smoothed field (Grids, or a failed snapshot): every consumer has to see the frozen plane,
   * so the single-window path reproduces its previous behavior exactly. Normalized, since callers
   * project onto it. */
  EXPECT_V3_NEAR(spline.normal_at(1.0f), float3(0.0f, 0.0f, 1.0f), 1e-6f);
}

/* -------------------------------------------------------------------- */
/** \name CurvePatchSpline2D (flat Image Editor adapter)
 * \{ */

TEST_F(paint_curve_patch_spline_2d, open_path_arc_length_evaluate_and_tangent)
{
  CurvePatchSpline2D spline;
  const float2 points[3] = {float2(0.0f, 0.0f), float2(1.0f, 0.0f), float2(1.0f, 1.0f)};
  spline.build_from_positions(Span(points, 3));

  EXPECT_FALSE(spline.is_empty());
  EXPECT_NEAR(spline.total_length(), 2.0f, 1e-5f);

  const float2 mid = spline.evaluate(1.0f);
  EXPECT_NEAR(mid.x, 1.0f, 1e-5f);
  EXPECT_NEAR(mid.y, 0.0f, 1e-5f);

  /* Tangents are blended between the vertex tangents (central difference at the interior corner),
   * so mid-way along the first leg it leans halfway toward the corner's 45 degree tangent. */
  const float2 tan = spline.tangent_at(0.5f);
  const float2 expected_tan = math::normalize(float2(1.0f, 0.0f) +
                                              math::normalize(float2(1.0f, 1.0f)));
  EXPECT_NEAR(tan.x, expected_tan.x, 1e-5f);
  EXPECT_NEAR(tan.y, expected_tan.y, 1e-5f);
}

TEST_F(paint_curve_patch_spline_2d, cyclic_path_closes_the_loop)
{
  CurvePatchSpline2D spline;
  const float2 corners[4] = {
      float2(0.0f, 0.0f), float2(1.0f, 0.0f), float2(1.0f, 1.0f), float2(0.0f, 1.0f)};
  spline.build_from_positions(Span(corners, 4), {}, /*cyclic=*/true);

  EXPECT_TRUE(spline.core.cyclic);
  /* The closing edge is appended by the core, so the full perimeter is counted. */
  EXPECT_NEAR(spline.total_length(), 4.0f, 1e-5f);
  EXPECT_EQ(spline.core.poly_3d.size(), 5);
}

TEST_F(paint_curve_patch_spline_2d, coincident_points_are_filtered)
{
  CurvePatchSpline2D spline;
  const float2 points[5] = {float2(0.0f, 0.0f),
                            float2(0.0f, 0.0f),
                            float2(1.0f, 0.0f),
                            float2(1.0f, 0.0f),
                            float2(2.0f, 0.0f)};
  spline.build_from_positions(Span(points, 5));

  EXPECT_EQ(spline.core.poly_3d.size(), 3);
  EXPECT_NEAR(spline.total_length(), 2.0f, 1e-5f);
}

TEST_F(paint_curve_patch_spline_2d, all_coincident_points_is_empty)
{
  CurvePatchSpline2D spline;
  const float2 points[3] = {float2(0.0f, 0.0f), float2(0.0f, 0.0f), float2(0.0f, 0.0f)};
  spline.build_from_positions(Span(points, 3));
  EXPECT_TRUE(spline.is_empty());
  EXPECT_EQ(spline.total_length(), 0.0f);
}

TEST_F(paint_curve_patch_spline_2d, fewer_than_two_points_is_empty)
{
  CurvePatchSpline2D spline;
  const float2 one_point[1] = {float2(0.5f, 0.5f)};
  spline.build_from_positions(Span(one_point, 1));
  EXPECT_TRUE(spline.is_empty());
}

TEST_F(paint_curve_patch_spline_2d, arc_length_is_monotonic)
{
  /* A zigzag path with a sharp turn: every step advances the arc length, and the cumulative
   * lengths must stay strictly increasing -- the spacing logic derives dab positions from them. */
  CurvePatchSpline2D spline;
  const float2 points[4] = {
      float2(0.0f, 0.0f), float2(1.0f, 0.0f), float2(1.0f, 1.0f), float2(0.0f, 1.0f)};
  spline.build_from_positions(Span(points, 4));

  ASSERT_EQ(spline.core.lengths_3d.size(), 4);
  EXPECT_NEAR(spline.core.lengths_3d[0], 0.0f, 1e-6f);
  for (const int i : IndexRange(1, 3)) {
    EXPECT_GT(spline.core.lengths_3d[i], spline.core.lengths_3d[i - 1]);
  }
  EXPECT_NEAR(spline.total_length(), 3.0f, 1e-5f);
}

TEST_F(paint_curve_patch_spline_2d, sharp_corner_central_difference_tangent)
{
  /* L-shape; the tangent at the corner blends both incident segments (central difference). */
  CurvePatchSpline2D spline;
  const float2 points[3] = {float2(0.0f, 0.0f), float2(1.0f, 0.0f), float2(1.0f, 1.0f)};
  spline.build_from_positions(Span(points, 3));

  const float2 tan = spline.tangent_at(1.0f);
  EXPECT_NEAR(tan.x, float(M_SQRT1_2), 1e-5f);
  EXPECT_NEAR(tan.y, float(M_SQRT1_2), 1e-5f);
}

TEST_F(paint_curve_patch_spline_2d, tangent_is_reproducible_across_rebuilds)
{
  CurvePatchSpline2D a, b;
  const float2 points[3] = {float2(0.0f, 0.0f), float2(1.0f, 0.5f), float2(2.0f, 0.0f)};
  a.build_from_positions(Span(points, 3));
  b.build_from_positions(Span(points, 3));

  for (const int i : IndexRange(20)) {
    const float s = a.total_length() * float(i) / 19.0f;
    EXPECT_V2_NEAR(a.tangent_at(s), b.tangent_at(s), 1e-6f);
  }
}

TEST_F(paint_curve_patch_spline_2d, radius_at_interpolates_and_filters_in_lockstep)
{
  CurvePatchSpline2D spline;
  const float2 points[5] = {float2(0.0f, 0.0f),
                            float2(0.0f, 0.0f),
                            float2(1.0f, 0.0f),
                            float2(1.0f, 0.0f),
                            float2(2.0f, 0.0f)};
  const float radii[5] = {1.0f, 1.0f, 2.0f, 2.0f, 4.0f};
  spline.build_from_positions(Span(points, 5), Span(radii, 5));

  EXPECT_EQ(spline.core.radii.size(), 3);
  EXPECT_NEAR(spline.radius_at(0.0f), 1.0f, 1e-5f);
  EXPECT_NEAR(spline.radius_at(1.0f), 2.0f, 1e-5f);
  EXPECT_NEAR(spline.radius_at(2.0f), 4.0f, 1e-5f);
}

TEST_F(paint_curve_patch_spline_2d, distance_sq_and_closest_point_dist)
{
  CurvePatchSpline2D spline;
  const float2 points[2] = {float2(0.0f, 0.0f), float2(2.0f, 0.0f)};
  spline.build_from_positions(Span(points, 2));

  /* Query 1 unit above the midpoint. */
  EXPECT_NEAR(spline.distance_sq_to(float2(1.0f, 1.0f)), 1.0f, 1e-5f);

  float s, dist;
  float2 tangent;
  spline.closest_point_dist(float2(1.0f, 1.0f), s, tangent, dist);
  EXPECT_NEAR(s, 1.0f, 1e-5f);
  EXPECT_NEAR(dist, 1.0f, 1e-5f);
  EXPECT_NEAR(tangent.x, 1.0f, 1e-5f);
  EXPECT_NEAR(tangent.y, 0.0f, 1e-5f);

  /* Query past the far end: the closest point clamps onto the endpoint. */
  spline.closest_point_dist(float2(3.0f, 0.5f), s, tangent, dist);
  EXPECT_NEAR(s, 2.0f, 1e-5f);
  /* Distance is to the endpoint (2, 0), not to the line: sqrt(1^2 + 0.5^2). */
  EXPECT_NEAR(dist, std::sqrt(1.25f), 1e-5f);
}

TEST_F(paint_curve_patch_spline_2d, degenerate_spline_has_stable_tangent)
{
  /* The first dab of a Roll stroke has no predecessor: the flat adapter must not crash and must
   * report a stable fallback tangent instead of an uninitialized read. */
  CurvePatchSpline2D spline;
  const float2 one_point[1] = {float2(0.5f, 0.5f)};
  spline.build_from_positions(Span(one_point, 1));
  EXPECT_TRUE(spline.is_empty());

  const float2 tan = spline.tangent_at(0.0f);
  EXPECT_NEAR(tan.x, 1.0f, 1e-5f);
  EXPECT_NEAR(tan.y, 0.0f, 1e-5f);
  EXPECT_NEAR(spline.distance_sq_to(float2(0.0f, 0.0f)), 0.0f, 1e-5f);
}

/** \} */

}  // namespace blender::bke::tests
