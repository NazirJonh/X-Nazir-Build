/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * The Curvature generator's band, blur and micro-detail arithmetic, checked on the formulas the
 * CPU composite and the generated graph both build: the bands must telescope back to the atlas at
 * full weight, the blur must only ever move a coefficient from one level to another, and the
 * balance and the normals must stay inside 0..1.
 */

#include "testing/testing.h"

#include "../paint_layers_kind.hh"

namespace blender::bke::tests {

TEST(PaintLayersCurvatureLevelsTest, unit_bands_read_the_atlas)
{
  const float levels[8] = {0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f, 0.7f, 0.8f};
  const float bands[7] = {1, 1, 1, 1, 1, 1, 1};
  EXPECT_NEAR(paint_layer_generator_curvature_bands(levels, bands, 0.0f), levels[0], 1e-5f);
}

TEST(PaintLayersCurvatureLevelsTest, weights_always_sum_to_one)
{
  for (const float blur : {0.0f, 0.25f, 0.5f, 0.75f, 1.0f}) {
    const float levels[8] = {1, 1, 1, 1, 1, 1, 1, 1};
    const float bands[7] = {0, 0, 0, 0, 0, 0, 0};
    EXPECT_NEAR(paint_layer_generator_curvature_bands(levels, bands, blur), 1.0f, 1e-6f);
  }
}

TEST(PaintLayersCurvatureLevelsTest, no_bands_fade_to_the_last_level)
{
  const float levels[8] = {0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f, 0.7f, 0.8f};
  const float bands[7] = {0, 0, 0, 0, 0, 0, 0};
  EXPECT_NEAR(paint_layer_generator_curvature_bands(levels, bands, 1.0f), 0.8f, 1e-6f);
}

TEST(PaintLayersCurvatureLevelsTest, blur_is_monotone_on_a_ramp)
{
  const float levels[8] = {0.0f, 0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f, 0.7f};
  const float bands[7] = {1, 1, 1, 1, 1, 1, 1};
  float previous = paint_layer_generator_curvature_bands(levels, bands, 0.0f);
  for (const float blur : {0.25f, 0.5f, 0.75f, 1.0f}) {
    const float value = paint_layer_generator_curvature_bands(levels, bands, blur);
    EXPECT_GE(value, previous - 1e-6f);
    previous = value;
  }
}

TEST(PaintLayersCurvatureLevelsTest, balance_shifts_and_clamps)
{
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_balance(0.2f, 0.5f), 0.7f);
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_balance(0.9f, 0.5f), 1.0f);
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_balance(0.1f, -0.5f), 0.0f);
}

TEST(PaintLayersCurvatureLevelsTest, micro_normals_are_neutral_for_flat_samples)
{
  const float flat[3] = {0.5f, 0.5f, 1.0f};
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_from_normals(flat, flat, flat, flat, 1.0f),
                  0.5f);
}

}  // namespace blender::bke::tests
