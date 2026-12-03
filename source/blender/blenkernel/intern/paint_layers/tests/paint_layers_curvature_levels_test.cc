/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * The Curvature generator's response, accumulation and mode arithmetic, checked on the formulas
 * the CPU composite and the generated graph both build: the atlas and level responses decode to
 * -1..1, the separate sides screen-accumulate without cancelling each other, the mode reads the
 * right side, and a missing level falls back to the atlas rather than to a placeholder.
 */

#include "testing/testing.h"

#include "../paint_layers_kind.hh"

namespace blender::bke::tests {

TEST(PaintLayersCurvatureLevelsTest, atlas_response_is_the_clamped_deviation)
{
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_response_atlas(0.5f), 0.0f);
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_response_atlas(1.0f), 1.0f);
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_response_atlas(0.0f), -1.0f);
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_response_atlas(0.75f), 0.5f);
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_response_atlas(0.1f), -0.8f);
  /* An out-of-range bake cannot overdrive the accumulation. */
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_response_atlas(2.0f), 1.0f);
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_response_atlas(-1.0f), -1.0f);
}

TEST(PaintLayersCurvatureLevelsTest, level_response_decodes_the_stored_encoding)
{
  /* The builder stores 0.5 + 0.5 * response with the gain and the clamp already applied. */
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_response_level(0.5f), 0.0f);
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_response_level(1.0f), 1.0f);
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_response_level(0.0f), -1.0f);
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_response_level(0.75f), 0.5f);
}

TEST(PaintLayersCurvatureLevelsTest, micro_divergence_is_signed)
{
  /* A convex bump: the normal turns out along both axes, so the right tap's X is above the left
   * one's and the up tap's Y above the down one's. */
  EXPECT_FLOAT_EQ(
      paint_layer_generator_curvature_micro_divergence(0.3f, -0.3f, 0.3f, -0.3f, 1.0f), 1.0f);
  /* A concave dent is the mirror: the same differences with the taps swapped read negative. */
  EXPECT_FLOAT_EQ(
      paint_layer_generator_curvature_micro_divergence(-0.3f, 0.3f, -0.3f, 0.3f, 1.0f), -1.0f);
  /* Equal taps are a flat surface, whatever the radius. */
  EXPECT_FLOAT_EQ(
      paint_layer_generator_curvature_micro_divergence(0.2f, 0.2f, -0.4f, -0.4f, 1.0f), 0.0f);
  /* The scale multiplies the sum and the result clamps: 0.1 + 0.2 at scale 2 is 0.6, then a
   * half-scale read is 0.3, and an overdriven read cannot leave -1..1. */
  EXPECT_NEAR(
      paint_layer_generator_curvature_micro_divergence(0.1f, 0.0f, 0.2f, 0.0f, 2.0f), 0.6f, 1e-6f);
  EXPECT_NEAR(
      paint_layer_generator_curvature_micro_divergence(0.1f, 0.0f, 0.2f, 0.0f, 0.5f), 0.15f,
      1e-6f);
  EXPECT_FLOAT_EQ(
      paint_layer_generator_curvature_micro_divergence(1.0f, -1.0f, 1.0f, -1.0f, 10.0f), 1.0f);
}

TEST(PaintLayersCurvatureLevelsTest, micro_adds_to_the_finest_response)
{
  /* The micro term joins the atlas's own response and the sum clamps, so the accumulation never
   * reads past its -1..1 contract. */
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_response_finest(0.2f, 0.4f, 0.5f), 0.4f);
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_response_finest(0.2f, -0.4f, 0.5f), 0.0f);
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_response_finest(0.5f, 0.5f, 1.0f), 1.0f);
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_response_finest(-0.5f, -0.5f, 1.0f), -1.0f);
  /* A zero intensity is the neutral read: the finest response is the atlas's unchanged. */
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_response_finest(0.25f, -0.9f, 0.0f), 0.25f);
}

TEST(PaintLayersCurvatureLevelsTest, accumulation_keeps_the_sides_separate)
{
  float edges = 0.0f;
  float cavities = 0.0f;
  paint_layer_generator_curvature_accumulate(edges, cavities, 0.5f, 1.0f);
  EXPECT_FLOAT_EQ(edges, 0.5f);
  EXPECT_FLOAT_EQ(cavities, 0.0f);

  paint_layer_generator_curvature_accumulate(edges, cavities, -0.5f, 1.0f);
  EXPECT_FLOAT_EQ(edges, 0.5f);
  EXPECT_FLOAT_EQ(cavities, 0.5f);

  /* A neutral response adds nothing to either side. */
  paint_layer_generator_curvature_accumulate(edges, cavities, 0.0f, 1.0f);
  EXPECT_FLOAT_EQ(edges, 0.5f);
  EXPECT_FLOAT_EQ(cavities, 0.5f);

  /* A weighted cavity: 1 - (1 - 0.5) * (1 + 0.4 * -0.25). */
  paint_layer_generator_curvature_accumulate(edges, cavities, -0.25f, 0.4f);
  EXPECT_FLOAT_EQ(cavities, 0.55f);
  EXPECT_FLOAT_EQ(edges, 0.5f);
}

TEST(PaintLayersCurvatureLevelsTest, accumulation_is_a_screen_union)
{
  float edges = 0.0f;
  float cavities = 0.0f;
  paint_layer_generator_curvature_accumulate(edges, cavities, 0.5f, 1.0f);
  paint_layer_generator_curvature_accumulate(edges, cavities, 0.5f, 1.0f);
  /* Two sizes each add: 1 - (1 - 0.5)^2, more than either alone and never a sum past one. */
  EXPECT_FLOAT_EQ(edges, 0.75f);
  EXPECT_FLOAT_EQ(cavities, 0.0f);

  paint_layer_generator_curvature_accumulate(edges, cavities, -0.9f, 1.0f);
  paint_layer_generator_curvature_accumulate(edges, cavities, -0.9f, 1.0f);
  EXPECT_FLOAT_EQ(cavities, 0.99f);
  /* The edge side is untouched by the cavities. */
  EXPECT_FLOAT_EQ(edges, 0.75f);
}

TEST(PaintLayersCurvatureLevelsTest, accumulation_clamps_the_weights)
{
  for (const float weight : {2.0f, 100.0f}) {
    float edges = 0.0f;
    float cavities = 0.0f;
    paint_layer_generator_curvature_accumulate(edges, cavities, 1.0f, weight);
    EXPECT_FLOAT_EQ(edges, 1.0f);
  }
  for (const float weight : {-1.0f, -100.0f}) {
    float edges = 0.0f;
    float cavities = 0.0f;
    paint_layer_generator_curvature_accumulate(edges, cavities, 1.0f, weight);
    EXPECT_FLOAT_EQ(edges, 0.0f);
  }
}

TEST(PaintLayersCurvatureLevelsTest, modes_read_the_accumulated_sides)
{
  const float edges = 0.6f;
  const float cavities = 0.2f;
  EXPECT_FLOAT_EQ(
      paint_layer_generator_curvature_mode(edges, cavities, PAINT_LAYER_GEN_CURVATURE_MODE_EDGES),
      edges);
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_mode(
                      edges, cavities, PAINT_LAYER_GEN_CURVATURE_MODE_CAVITIES),
                  cavities);
  /* Dual is the union, not the signed difference. */
  EXPECT_FLOAT_EQ(
      paint_layer_generator_curvature_mode(edges, cavities, PAINT_LAYER_GEN_CURVATURE_MODE_DUAL),
      1.0f - (1.0f - edges) * (1.0f - cavities));
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_mode(
                      edges, cavities, PAINT_LAYER_GEN_CURVATURE_MODE_UNPROCESSED),
                  0.5f + 0.5f * (edges - cavities));
}

TEST(PaintLayersCurvatureLevelsTest, factor_accumulates_every_size)
{
  const float responses[PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM] = {0.5f, 0.5f, 0.5f, 0.5f,
                                                                  0.5f, 0.5f, 0.5f};
  const float weights[PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM] = {1.0f, 1.0f, 1.0f, 1.0f,
                                                                1.0f, 1.0f, 1.0f};
  const float edges = 1.0f - 1.0f / 128.0f;
  EXPECT_NEAR(paint_layer_generator_curvature_factor(
                  responses, weights, PAINT_LAYER_GEN_CURVATURE_MODE_EDGES),
              edges,
              1e-6f);
}

TEST(PaintLayersCurvatureLevelsTest, factor_separates_edges_and_cavities)
{
  const float responses[PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM] = {1.0f, -1.0f, 0.0f, 0.0f,
                                                                  0.0f, 0.0f, 0.0f};
  const float weights[PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM] = {1.0f, 1.0f, 1.0f, 1.0f,
                                                                1.0f, 1.0f, 1.0f};
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_factor(
                      responses, weights, PAINT_LAYER_GEN_CURVATURE_MODE_EDGES),
                  1.0f);
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_factor(
                      responses, weights, PAINT_LAYER_GEN_CURVATURE_MODE_CAVITIES),
                  1.0f);
  EXPECT_FLOAT_EQ(
      paint_layer_generator_curvature_factor(responses, weights, PAINT_LAYER_GEN_CURVATURE_MODE_DUAL),
      1.0f);
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_factor(
                      responses, weights, PAINT_LAYER_GEN_CURVATURE_MODE_UNPROCESSED),
                  0.5f);
}

TEST(PaintLayersCurvatureLevelsTest, factor_zero_weights_read_a_black_edges_mask)
{
  /* The reference behaviour: every size at zero leaves both accumulators empty; Edges and
   * Cavities are black, the union is black, and Unprocessed is the neutral half. */
  const float responses[PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM] = {1.0f, 1.0f, 1.0f, 1.0f,
                                                                  1.0f, 1.0f, 1.0f};
  const float weights[PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM] = {0.0f, 0.0f, 0.0f, 0.0f,
                                                                0.0f, 0.0f, 0.0f};
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_factor(
                      responses, weights, PAINT_LAYER_GEN_CURVATURE_MODE_EDGES),
                  0.0f);
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_factor(
                      responses, weights, PAINT_LAYER_GEN_CURVATURE_MODE_UNPROCESSED),
                  0.5f);
}

TEST(PaintLayersCurvatureLevelsTest, missing_levels_answer_the_atlas_response)
{
  float level_reds[PAINT_LAYERS_CURVATURE_LEVELS_NUM] = {0.0f, 0.0f, 0.0f, 0.0f,
                                                         0.0f, 0.0f, 0.0f};
  bool present[PAINT_LAYERS_CURVATURE_LEVELS_NUM] = {false, false, false, false,
                                                     false, false, false};
  float responses[PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM];
  /* An atlas at 0.75 is a response of 0.5: every size must answer it, not the zero of the empty
   * level reds. */
  paint_layer_generator_curvature_responses(0.75f, level_reds, present, responses);
  for (int i = 0; i < PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM; i++) {
    EXPECT_FLOAT_EQ(responses[i], 0.5f) << "response " << i;
  }

  /* A present level decodes its own encoding; the missing ones still follow the atlas. */
  present[0] = true;
  level_reds[0] = 0.9f;
  paint_layer_generator_curvature_responses(0.75f, level_reds, present, responses);
  EXPECT_FLOAT_EQ(responses[1], 0.8f);
  for (const int i : {0, 2, 3, 4, 5, 6}) {
    EXPECT_FLOAT_EQ(responses[i], 0.5f) << "response " << i;
  }
}

TEST(PaintLayersCurvatureLevelsTest, default_weights_match_the_reference_falloff)
{
  const float expected[PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM] = {1.0f,
                                                                 0.85f,
                                                                 0.7f,
                                                                 0.55f,
                                                                 0.4f,
                                                                 0.25f,
                                                                 0.15f};
  for (int i = 0; i < PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM; i++) {
    EXPECT_FLOAT_EQ(PAINT_LAYER_GEN_CURVATURE_DEFAULT_WEIGHTS[i], expected[i]) << "weight " << i;
    EXPECT_GE(PAINT_LAYER_GEN_CURVATURE_DEFAULT_WEIGHTS[i], 0.0f);
    EXPECT_LE(PAINT_LAYER_GEN_CURVATURE_DEFAULT_WEIGHTS[i], 1.0f);
  }
  /* The sizes are the atlas plus the six radii the seven weights read. */
  EXPECT_FLOAT_EQ(PAINT_LAYER_GEN_CURVATURE_SIZES[0], 0.0f);
  EXPECT_FLOAT_EQ(PAINT_LAYER_GEN_CURVATURE_SIZES[1], 1.0f);
  EXPECT_FLOAT_EQ(PAINT_LAYER_GEN_CURVATURE_SIZES[6], 32.0f);
}

}  // namespace blender::bke::tests
