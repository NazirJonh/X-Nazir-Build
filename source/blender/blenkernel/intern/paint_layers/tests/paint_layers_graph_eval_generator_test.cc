/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * The CPU/GPU parity of the procedural generators, checked as the graph-eval fixture checks the
 * filters: the generated tree is evaluated at a pixel by the tiny interpreter -- which computes the
 * texture nodes through the same #BLI_noise.hh and #BLI_procedural_texture.hh entries the real
 * multi-functions call -- and compared with the CPU composite's own evaluation of the row at the
 * same coordinate. A mis-wired socket, a placement applied on one side only, or a parameter read at
 * the wrong schema index shows up as a texel that disagrees.
 *
 * The coordinate both sides read is the texel's own UV: the graph's Texture Coordinate node gives
 * the reference texel's centre for every one of its outputs, and the CPU payload of a row with no
 * surface (`approximate`) reads the texel's UV too, which is the contract of the approximate
 * preview a UV, an Object and a Generated row share in these tests. What differs per space is the
 * output socket the graph wires, and that wiring is what a table row per space exercises.
 *
 * The factor tables run the parameter extremes of each kind -- detail 0 and 15, randomness 0 and
 * 1, distortion 0 and its practical maximum, seed shifts -- at several texels, over a colour and a
 * scalar channel, at opacity 1, 0.5 and 0.
 */

#include "BKE_paint_layers_generator.hh"
#include "BKE_paint_layers_generator_registry.hh"

#include <cmath>

#include "BLI_index_range.hh"
#include "BLI_math_vector.h"
#include "BLI_utildefines.h"
#include "BLI_vector.hh"

#include "BKE_image.hh"
#include "BKE_mesh_maps.hh"
#include "BKE_mesh_maps_bake.hh"
#include "BKE_paint_layers_composite.hh"
#include "BKE_paint_layers_tile.hh"
#include "BKE_paint_material_composite.hh"

#include "DNA_image_types.h"
#include "DNA_material_types.h"

#include "IMB_imbuf.hh"
#include "IMB_imbuf_types.hh"

#include "../paint_layers_generate_intern.hh"
#include "paint_layers_graph_eval_test_fixture.hh"

namespace blender::bke::tests {

namespace {

/** The texels of the 4x4 reference grid the tables read: two corners and two mid-grid points. */
constexpr int kParityTexels[][2] = {{0, 0}, {1, 1}, {3, 0}, {2, 3}};
constexpr int kParityTexelsNum = 4;

}  // namespace

/** The one check every table row lands on: the CPU sample and the graph agree at every texel. */
static void expect_parity(PaintLayersGraphEvalTest &fixture,
                          const eMaterialPaintChannel channel,
                          const float tolerance = 1e-6f)
{
  Vector<PaintMaterialCompositeImageLayer> layers;
  EXPECT_TRUE(BKE_paint_layers_composite_image_layers(*fixture.ma, channel, layers));
  ASSERT_FALSE(layers.is_empty());
  ASSERT_TRUE(layers[0].gradient.enabled)
      << "channel " << int(channel) << ": the row does not generate";
  const PaintMaterialCompositeGradient generator = layers[0].gradient;
  for (const int t : IndexRange(kParityTexelsNum)) {
    const int x = kParityTexels[t][0];
    const int y = kParityTexels[t][1];
    float rgba[4];
    ASSERT_TRUE(BKE_paint_material_generator_sample(generator, x, y, 4, 4, rgba));
    const RGBA graph = fixture.graph_pixel(channel, x, y);
    EXPECT_NEAR(graph.r, rgba[0], tolerance) << "texel " << x << "," << y;
    EXPECT_NEAR(graph.g, rgba[1], tolerance) << "texel " << x << "," << y;
    EXPECT_NEAR(graph.b, rgba[2], tolerance) << "texel " << x << "," << y;
  }
}

/** The CPU composite's generator factor at one reference texel: the number the graph is held to. */
static bool sample_cpu_factor(PaintLayersGraphEvalTest &fixture,
                              const eMaterialPaintChannel channel,
                              const int x,
                              const int y,
                              float rgba[4])
{
  Vector<PaintMaterialCompositeImageLayer> layers;
  if (!BKE_paint_layers_composite_image_layers(*fixture.ma, channel, layers)) {
    return false;
  }
  if (layers.is_empty() || !layers[0].gradient.enabled) {
    return false;
  }
  return BKE_paint_material_generator_sample(layers[0].gradient, x, y, 4, 4, rgba);
}

/** The atlas value at the \a x, \a y texel of the 4x4 reference grid, the coordinate the CPU
 * sample and the graph's Texture Coordinate both read. It is not the atlas's own texel \a x, \a y
 * when the atlas is larger than the grid. */
static float atlas_texel_value(Image *image, const int x, const int y)
{
  GraphInterpreter interpreter;
  return interpreter
      .sample_image_extend_at(image,
                              (float(x) + 0.5f) / GraphInterpreter::kGridSize,
                              (float(y) + 0.5f) / GraphInterpreter::kGridSize,
                              "Color")
      .r;
}

/** The value of the atlas's own texel (x, y), independent of the 4x4 reference grid. */
static float atlas_pixel_value(Image *image, const int x, const int y)
{
  int width = 0;
  int height = 0;
  BKE_image_get_size(image, nullptr, &width, &height);
  if (width <= 0 || height <= 0) {
    return 0.0f;
  }
  GraphInterpreter interpreter;
  return interpreter
      .sample_image_extend_at(
          image, (float(x) + 0.5f) / float(width), (float(y) + 0.5f) / float(height), "Color")
      .r;
}

/**
 * The atlas still holds the pixels the fixture wrote. A generated image whose buffer was
 * regenerated from its blank colour reads as zero everywhere; the parity tests would then compare
 * the CPU and the graph on an empty atlas and pass whatever the formula did.
 */
static void expect_atlas_kept(Image *image, const int x, const int y, const float expected)
{
  ASSERT_NE(image, nullptr);
  EXPECT_NEAR(atlas_pixel_value(image, x, y), expected, 2.0f / 255.0f)
      << "the atlas at " << x << "," << y << " no longer holds the written value";
}

/* -------------------------------------------------------------------- */
/** \name Noise
 * \{ */

TEST_F(PaintLayersGraphEvalTest, noise_parity_over_the_parameter_extremes)
{
  MaterialPaintLayer *row = add_generator_layer("Noise", MA_PAINT_LAYER_GENERATOR_NOISE);
  ASSERT_NE(row, nullptr);

  struct ParamVector {
    const char *what;
    int param;
    float value;
  };
  /* The slider extremes, one at a time over the defaults: a detail the node clamps at
   * both ends, a distortion the node adds unclamped, the two ends of the roughness, and the scale's
   * practical ends. */
  const ParamVector vectors[] = {
      {"defaults", -1, 0.0f},
      {"detail 0", PAINT_LAYER_GEN_NOISE_DETAIL, 0.0f},
      {"detail 15", PAINT_LAYER_GEN_NOISE_DETAIL, 15.0f},
      {"roughness 0", PAINT_LAYER_GEN_NOISE_ROUGHNESS, 0.0f},
      {"roughness 1", PAINT_LAYER_GEN_NOISE_ROUGHNESS, 1.0f},
      {"lacunarity 1", PAINT_LAYER_GEN_NOISE_LACUNARITY, 1.0f},
      {"lacunarity 8", PAINT_LAYER_GEN_NOISE_LACUNARITY, 8.0f},
      {"distortion 0", PAINT_LAYER_GEN_NOISE_DISTORTION, 0.0f},
      {"distortion 4", PAINT_LAYER_GEN_NOISE_DISTORTION, 4.0f},
      {"scale 0.01", PAINT_LAYER_GEN_SCALE, 0.01f},
      {"scale 1000", PAINT_LAYER_GEN_SCALE, 1000.0f},
  };
  for (const ParamVector &vector : vectors) {
    SCOPED_TRACE(vector.what);
    if (vector.param >= 0) {
      set_param(*row, vector.param, vector.value);
    }
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  }
  /* The normalize switch is an Enum parameter of the schema, not a slider. */
  set_param_int(*row, PAINT_LAYER_GEN_NOISE_NORMALIZE, 0);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
}

TEST_F(PaintLayersGraphEvalTest, noise_parity_over_the_types_and_seeds)
{
  MaterialPaintLayer *row = add_generator_layer("Noise", MA_PAINT_LAYER_GENERATOR_NOISE);
  ASSERT_NE(row, nullptr);

  /* The five families of the summed noise: the two multifractals read Offset, the ridged and the
   * hybrid read Gain, and the hetero terrain reads the offset alone. */
  const int types[] = {SHD_NOISE_FBM,
                       SHD_NOISE_MULTIFRACTAL,
                       SHD_NOISE_RIDGED_MULTIFRACTAL,
                       SHD_NOISE_HYBRID_MULTIFRACTAL,
                       SHD_NOISE_HETERO_TERRAIN};
  for (const int type : types) {
    SCOPED_TRACE(testing::Message() << "type " << type);
    set_param_int(*row, PAINT_LAYER_GEN_NOISE_TYPE, type);
    set_param(*row, PAINT_LAYER_GEN_NOISE_DETAIL, 6.0f);
    set_param(*row, PAINT_LAYER_GEN_NOISE_OFFSET, 0.5f);
    set_param(*row, PAINT_LAYER_GEN_NOISE_GAIN, 0.5f);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  }

  /* The seeds move the pattern: every seed lands the noise somewhere else, but the graph and the
   * CPU land it in the same place. */
  for (const int seed : {0, 7, 10000}) {
    SCOPED_TRACE(testing::Message() << "seed " << seed);
    set_param_int(*row, PAINT_LAYER_GEN_SEED, seed);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  }
}

TEST_F(PaintLayersGraphEvalTest, noise_parity_over_the_spaces_and_the_placement)
{
  MaterialPaintLayer *row = add_generator_layer("Noise", MA_PAINT_LAYER_GENERATOR_NOISE);
  ASSERT_NE(row, nullptr);

  /* The three spaces wire three outputs of one Texture Coordinate node; the approximate CPU payload
   * of each reads the same texel UV, so the wiring is what the table checks. */
  const int spaces[] = {PAINT_LAYER_GEN_SPACE_UV,
                        PAINT_LAYER_GEN_SPACE_OBJECT,
                        PAINT_LAYER_GEN_SPACE_GENERATED};
  for (const int space : spaces) {
    SCOPED_TRACE(testing::Message() << "space " << space);
    set_param_int(*row, PAINT_LAYER_GEN_SPACE, space);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  }

  /* The placement: a Y stretch, a quarter turn, a move, and the 3D counterpart of each -- the
   * rotate-then-scale-then-move order is what the chain and the CPU must share. */
  set_param_int(*row, PAINT_LAYER_GEN_SPACE, PAINT_LAYER_GEN_SPACE_UV);
  set_param(*row, PAINT_LAYER_GEN_SCALE_Y, 2.0f);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  set_param(*row, PAINT_LAYER_GEN_ROTATION, 90.0f);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  set_param(*row, PAINT_LAYER_GEN_OFFSET_X, 0.25f);
  set_param(*row, PAINT_LAYER_GEN_OFFSET_Y, -0.75f);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  set_param_int(*row, PAINT_LAYER_GEN_SPACE, PAINT_LAYER_GEN_SPACE_OBJECT);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
}

TEST_F(PaintLayersGraphEvalTest, noise_parity_on_a_scalar_channel_and_over_opacity)
{
  MaterialPaintLayer *row = add_generator_layer("Noise",
                                                MA_PAINT_LAYER_GENERATOR_NOISE,
                                                PAINT_MATERIAL_CHANNEL_ROUGHNESS);
  ASSERT_NE(row, nullptr);
  set_param(*row, PAINT_LAYER_GEN_NOISE_DETAIL, 8.0f);
  /* The scalar channel reads its own value ramp, which the Add seeded with the channel's ends. */
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_ROUGHNESS);

  /* The factor table: the graph blends the ramp's answer over what is below by the row's opacity,
   * exactly what the composite does, so the lerp of the two agrees at every step. */
  float bottom[4];
  BKE_paint_layers_channel_bottom_color(PAINT_MATERIAL_CHANNEL_ROUGHNESS, bottom);
  Vector<PaintMaterialCompositeImageLayer> layers;
  EXPECT_TRUE(
      BKE_paint_layers_composite_image_layers(*ma, PAINT_MATERIAL_CHANNEL_ROUGHNESS, layers));
  ASSERT_FALSE(layers.is_empty());
  ASSERT_TRUE(layers[0].gradient.enabled);
  const PaintMaterialCompositeGradient generator = layers[0].gradient;
  for (const float opacity : {0.0f, 0.5f, 1.0f}) {
    SCOPED_TRACE(testing::Message() << "opacity " << opacity);
    ASSERT_TRUE(BKE_paint_layers_set_opacity(*ma, row, opacity));
    for (const int t : IndexRange(kParityTexelsNum)) {
      const int x = kParityTexels[t][0];
      const int y = kParityTexels[t][1];
      float rgba[4];
      ASSERT_TRUE(BKE_paint_material_generator_sample(generator, x, y, 4, 4, rgba));
      const float expected = bottom[0] + (rgba[0] - bottom[0]) * opacity;
      const RGBA graph = graph_pixel(PAINT_MATERIAL_CHANNEL_ROUGHNESS, x, y);
      EXPECT_NEAR(graph.r, expected, 1e-6f);
    }
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Voronoi
 * \{ */

TEST_F(PaintLayersGraphEvalTest, voronoi_parity_over_the_features_and_metrics)
{
  MaterialPaintLayer *row = add_generator_layer("Voronoi", MA_PAINT_LAYER_GENERATOR_VORONOI);
  ASSERT_NE(row, nullptr);

  const int features[] = {SHD_VORONOI_F1,
                          SHD_VORONOI_F2,
                          SHD_VORONOI_SMOOTH_F1,
                          SHD_VORONOI_DISTANCE_TO_EDGE,
                          SHD_VORONOI_N_SPHERE_RADIUS};
  const int metrics[] = {SHD_VORONOI_EUCLIDEAN,
                         SHD_VORONOI_MANHATTAN,
                         SHD_VORONOI_CHEBYCHEV,
                         SHD_VORONOI_MINKOWSKI};
  for (const int feature : features) {
    for (const int metric : metrics) {
      SCOPED_TRACE(testing::Message() << "feature " << feature << " metric " << metric);
      set_param_int(*row, PAINT_LAYER_GEN_VORONOI_FEATURE, feature);
      set_param_int(*row, PAINT_LAYER_GEN_VORONOI_DISTANCE, metric);
      if (metric == SHD_VORONOI_MINKOWSKI) {
        set_param(*row, PAINT_LAYER_GEN_VORONOI_EXPONENT, 1.5f);
      }
      expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
    }
  }
}

TEST_F(PaintLayersGraphEvalTest, voronoi_parity_over_randomness_detail_and_cell_color)
{
  MaterialPaintLayer *row = add_generator_layer("Voronoi", MA_PAINT_LAYER_GENERATOR_VORONOI);
  ASSERT_NE(row, nullptr);

  set_param(*row, PAINT_LAYER_GEN_VORONOI_RANDOMNESS, 0.0f);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  set_param(*row, PAINT_LAYER_GEN_VORONOI_RANDOMNESS, 1.0f);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  set_param(*row, PAINT_LAYER_GEN_VORONOI_DETAIL, 4.0f);
  set_param(*row, PAINT_LAYER_GEN_VORONOI_ROUGHNESS, 0.7f);
  set_param(*row, PAINT_LAYER_GEN_VORONOI_LACUNARITY, 3.0f);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  set_param(*row, PAINT_LAYER_GEN_VORONOI_SMOOTHNESS, 1.0f);
  set_param_int(*row, PAINT_LAYER_GEN_VORONOI_FEATURE, SHD_VORONOI_SMOOTH_F1);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);

  /* The cell colour bypasses the band: the graph wires the node's Color socket and a scalar index
   * of its luminance, the CPU the same hash through the same function. */
  set_param_int(*row, PAINT_LAYER_GEN_VORONOI_OUTPUT, PAINT_LAYER_GEN_VORONOI_OUTPUT_CELL_COLOR);
  set_param_int(*row, PAINT_LAYER_GEN_VORONOI_FEATURE, SHD_VORONOI_F1);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  set_param_int(*row, PAINT_LAYER_GEN_VORONOI_FEATURE, SHD_VORONOI_F2);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Checker, Brick, Wave
 * \{ */

TEST_F(PaintLayersGraphEvalTest, checker_parity_over_scale_placement_and_seed)
{
  MaterialPaintLayer *row = add_generator_layer("Checker", MA_PAINT_LAYER_GENERATOR_CHECKER);
  ASSERT_NE(row, nullptr);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);

  set_param(*row, PAINT_LAYER_GEN_SCALE, 0.5f);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  set_param(*row, PAINT_LAYER_GEN_SCALE, 8.0f);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  /* A diagonal checker: the placement turn is what makes it one. */
  set_param(*row, PAINT_LAYER_GEN_ROTATION, 45.0f);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  set_param_int(*row, PAINT_LAYER_GEN_SEED, 5);
  set_param(*row, PAINT_LAYER_GEN_OFFSET_X, 0.5f);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
}

TEST_F(PaintLayersGraphEvalTest, brick_parity_over_the_seam_and_the_tint)
{
  MaterialPaintLayer *row = add_generator_layer("Brick", MA_PAINT_LAYER_GENERATOR_BRICK);
  ASSERT_NE(row, nullptr);

  struct ParamVector {
    const char *what;
    int param;
    float value;
  };
  const ParamVector vectors[] = {
      {"offset 0", PAINT_LAYER_GEN_BRICK_OFFSET, 0.0f},
      {"offset 1", PAINT_LAYER_GEN_BRICK_OFFSET, 1.0f},
      {"squash 0.5", PAINT_LAYER_GEN_BRICK_SQUASH, 0.5f},
      {"mortar 0", PAINT_LAYER_GEN_BRICK_MORTAR_SIZE, 0.0f},
      {"mortar 0.125", PAINT_LAYER_GEN_BRICK_MORTAR_SIZE, 0.125f},
      {"mortar smooth 0", PAINT_LAYER_GEN_BRICK_MORTAR_SMOOTH, 0.0f},
      {"mortar smooth 1", PAINT_LAYER_GEN_BRICK_MORTAR_SMOOTH, 1.0f},
      {"bias 0", PAINT_LAYER_GEN_BRICK_BIAS, 0.0f},
      {"bias 1", PAINT_LAYER_GEN_BRICK_BIAS, 1.0f},
      {"brick width 1", PAINT_LAYER_GEN_BRICK_WIDTH, 1.0f},
      {"row height 0.5", PAINT_LAYER_GEN_BRICK_ROW_HEIGHT, 0.5f},
      {"scale 3", PAINT_LAYER_GEN_SCALE, 3.0f},
  };
  for (const ParamVector &vector : vectors) {
    SCOPED_TRACE(vector.what);
    set_param(*row, vector.param, vector.value);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  }
  /* The two frequencies are whole rows: they are Int parameters of the schema. */
  set_param_int(*row, PAINT_LAYER_GEN_BRICK_OFFSET_FREQUENCY, 4);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  set_param_int(*row, PAINT_LAYER_GEN_BRICK_SQUASH_FREQUENCY, 3);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
}

TEST_F(PaintLayersGraphEvalTest, wave_parity_over_types_directions_and_profiles)
{
  MaterialPaintLayer *row = add_generator_layer("Wave", MA_PAINT_LAYER_GENERATOR_WAVE);
  ASSERT_NE(row, nullptr);

  for (const int wave_type : {SHD_WAVE_BANDS, SHD_WAVE_RINGS}) {
    for (const int profile : {SHD_WAVE_PROFILE_SIN, SHD_WAVE_PROFILE_SAW, SHD_WAVE_PROFILE_TRI}) {
      SCOPED_TRACE(testing::Message() << "type " << wave_type << " profile " << profile);
      set_param_int(*row, PAINT_LAYER_GEN_WAVE_TYPE, wave_type);
      set_param_int(*row, PAINT_LAYER_GEN_WAVE_PROFILE, profile);
      expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
    }
  }
  for (const int direction : {SHD_WAVE_BANDS_DIRECTION_X,
                              SHD_WAVE_BANDS_DIRECTION_Y,
                              SHD_WAVE_BANDS_DIRECTION_Z,
                              SHD_WAVE_BANDS_DIRECTION_DIAGONAL})
  {
    SCOPED_TRACE(testing::Message() << "bands direction " << direction);
    set_param_int(*row, PAINT_LAYER_GEN_WAVE_TYPE, SHD_WAVE_BANDS);
    set_param_int(*row, PAINT_LAYER_GEN_WAVE_BANDS_DIRECTION, direction);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  }
  for (const int direction : {SHD_WAVE_RINGS_DIRECTION_X,
                              SHD_WAVE_RINGS_DIRECTION_Y,
                              SHD_WAVE_RINGS_DIRECTION_Z,
                              SHD_WAVE_RINGS_DIRECTION_SPHERICAL})
  {
    SCOPED_TRACE(testing::Message() << "rings direction " << direction);
    set_param_int(*row, PAINT_LAYER_GEN_WAVE_TYPE, SHD_WAVE_RINGS);
    set_param_int(*row, PAINT_LAYER_GEN_WAVE_RINGS_DIRECTION, direction);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  }

  /* The noise that rides the distortion: its detail, scale and roughness are sockets the graph
   * wires from the schema, so the extremes cross the fractual noise too. */
  const struct {
    const char *what;
    int param;
    float value;
  } vectors[] = {
      {"distortion 4", PAINT_LAYER_GEN_WAVE_DISTORTION, 4.0f},
      {"detail 0", PAINT_LAYER_GEN_WAVE_DETAIL, 0.0f},
      {"detail 15", PAINT_LAYER_GEN_WAVE_DETAIL, 15.0f},
      {"detail scale 4", PAINT_LAYER_GEN_WAVE_DETAIL_SCALE, 4.0f},
      {"detail roughness 1", PAINT_LAYER_GEN_WAVE_DETAIL_ROUGHNESS, 1.0f},
      {"phase offset 2.5", PAINT_LAYER_GEN_WAVE_PHASE_OFFSET, 2.5f},
  };
  for (const auto &vector : vectors) {
    SCOPED_TRACE(vector.what);
    set_param(*row, vector.param, vector.value);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name The compound generators: Scratches, Weave, Grunge
 * \{ */

TEST_F(PaintLayersGraphEvalTest, scratches_parity_over_the_line_parameters)
{
  MaterialPaintLayer *row = add_generator_layer("Scratches", MA_PAINT_LAYER_GENERATOR_SCRATCHES);
  ASSERT_NE(row, nullptr);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);

  const struct {
    const char *what;
    int param;
    float value;
  } vectors[] = {
      {"width 0", PAINT_LAYER_GEN_SCRATCHES_WIDTH, 0.0f},
      {"width 0.5", PAINT_LAYER_GEN_SCRATCHES_WIDTH, 0.5f},
      {"soften 0", PAINT_LAYER_GEN_SCRATCHES_SOFTEN, 0.0f},
      {"soften 0.25", PAINT_LAYER_GEN_SCRATCHES_SOFTEN, 0.25f},
      {"stretch 1", PAINT_LAYER_GEN_SCRATCHES_STRETCH, 1.0f},
      {"stretch 20", PAINT_LAYER_GEN_SCRATCHES_STRETCH, 20.0f},
      {"randomness 0", PAINT_LAYER_GEN_SCRATCHES_RANDOMNESS, 0.0f},
      {"randomness 1", PAINT_LAYER_GEN_SCRATCHES_RANDOMNESS, 1.0f},
      {"detail 15", PAINT_LAYER_GEN_SCRATCHES_DETAIL, 15.0f},
      {"roughness 1", PAINT_LAYER_GEN_SCRATCHES_ROUGHNESS, 1.0f},
      {"lacunarity 8", PAINT_LAYER_GEN_SCRATCHES_LACUNARITY, 8.0f},
      {"scale 0.01", PAINT_LAYER_GEN_SCALE, 0.01f},
      {"scale 1000", PAINT_LAYER_GEN_SCALE, 1000.0f},
      {"stretch along y", PAINT_LAYER_GEN_SCALE_Y, 2.0f},
      {"turned", PAINT_LAYER_GEN_ROTATION, 30.0f},
  };
  for (const auto &vector : vectors) {
    SCOPED_TRACE(vector.what);
    set_param(*row, vector.param, vector.value);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  }
  /* The 3D group is another group of its own, wired the same way. */
  set_param_int(*row, PAINT_LAYER_GEN_SPACE, PAINT_LAYER_GEN_SPACE_OBJECT);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
}

TEST_F(PaintLayersGraphEvalTest, weave_parity_over_the_threads)
{
  MaterialPaintLayer *row = add_generator_layer("Weave", MA_PAINT_LAYER_GENERATOR_WEAVE);
  ASSERT_NE(row, nullptr);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);

  for (const int pattern : {PAINT_LAYER_GEN_WEAVE_PLAIN, PAINT_LAYER_GEN_WEAVE_TWILL}) {
    SCOPED_TRACE(testing::Message() << "pattern " << pattern);
    set_param_int(*row, PAINT_LAYER_GEN_WEAVE_PATTERN, pattern);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  }
  const struct {
    const char *what;
    int param;
    float value;
  } vectors[] = {
      {"thread 0.2", PAINT_LAYER_GEN_WEAVE_THREAD_WIDTH, 0.2f},
      {"thread 0.9", PAINT_LAYER_GEN_WEAVE_THREAD_WIDTH, 0.9f},
      {"gap 0.3", PAINT_LAYER_GEN_WEAVE_GAP, 0.3f},
      {"soften 0", PAINT_LAYER_GEN_WEAVE_SOFTEN, 0.0f},
      {"soften 0.4", PAINT_LAYER_GEN_WEAVE_SOFTEN, 0.4f},
      {"jitter 0.5", PAINT_LAYER_GEN_WEAVE_JITTER, 0.5f},
  };
  for (const auto &vector : vectors) {
    SCOPED_TRACE(vector.what);
    set_param(*row, vector.param, vector.value);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  }
  set_param_int(*row, PAINT_LAYER_GEN_SEED, 9);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  set_param_int(*row, PAINT_LAYER_GEN_SPACE, PAINT_LAYER_GEN_SPACE_GENERATED);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
}

TEST_F(PaintLayersGraphEvalTest, grunge_parity_over_the_dirt)
{
  MaterialPaintLayer *row = add_generator_layer("Grunge", MA_PAINT_LAYER_GENERATOR_GRUNGE);
  ASSERT_NE(row, nullptr);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);

  const struct {
    const char *what;
    int param;
    float value;
  } vectors[] = {
      {"detail 0", PAINT_LAYER_GEN_GRUNGE_DETAIL, 0.0f},
      {"detail 15", PAINT_LAYER_GEN_GRUNGE_DETAIL, 15.0f},
      {"roughness 0", PAINT_LAYER_GEN_GRUNGE_ROUGHNESS, 0.0f},
      {"roughness 1", PAINT_LAYER_GEN_GRUNGE_ROUGHNESS, 1.0f},
      {"lacunarity 8", PAINT_LAYER_GEN_GRUNGE_LACUNARITY, 8.0f},
      {"distortion 4", PAINT_LAYER_GEN_GRUNGE_DISTORTION, 4.0f},
      {"variation 0", PAINT_LAYER_GEN_GRUNGE_VARIATION_STRENGTH, 0.0f},
      {"variation 1", PAINT_LAYER_GEN_GRUNGE_VARIATION_STRENGTH, 1.0f},
      {"variation scale 10", PAINT_LAYER_GEN_GRUNGE_VARIATION_SCALE, 10.0f},
      {"threshold 0", PAINT_LAYER_GEN_GRUNGE_THRESHOLD, 0.0f},
      {"threshold 1", PAINT_LAYER_GEN_GRUNGE_THRESHOLD, 1.0f},
      {"soften 0", PAINT_LAYER_GEN_GRUNGE_SOFTEN, 0.0f},
      {"soften 0.5", PAINT_LAYER_GEN_GRUNGE_SOFTEN, 0.5f},
      {"scale 0.5", PAINT_LAYER_GEN_SCALE, 0.5f},
  };
  for (const auto &vector : vectors) {
    SCOPED_TRACE(vector.what);
    set_param(*row, vector.param, vector.value);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  }
  set_param_int(*row, PAINT_LAYER_GEN_SEED, 1234);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  set_param_int(*row, PAINT_LAYER_GEN_SPACE, PAINT_LAYER_GEN_SPACE_OBJECT);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Curvature
 *
 * The pattern of the mesh: the material's baked curvature atlas, read at the placed UV. The atlas
 * is a Non-Color byte image whose red is the curvature, the fixture samples it Extend and raw --
 * the same contract the CPU's copy carries -- so the parity is the arithmetic itself: the mode's
 * side, the balance, the contrast, the inversion, and the ramp's index.
 * \{ */

/** A 4x4 Non-Color byte atlas filled by \a fill (one row per y, four texels across). */
static Image *add_byte_atlas(Main &bmain, const char *name, const float fill[4])
{
  const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *image = BKE_image_add_generated(
      &bmain, 4, 4, name, 32, false, IMA_GENTYPE_BLANK, black, false, true, false);
  if (image != nullptr) {
    /* The atlas is read Extend and raw, so it must carry the data role the fixture's raw path
     * keys on. The mark regenerates the generated buffer, hence the write below comes after. */
    PaintLayersGraphEvalTest::make_image_data(image);
    image->alpha_mode = IMA_ALPHA_STRAIGHT;
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
    if (ibuf != nullptr) {
      uchar *pixels = ibuf->byte_data_for_write();
      for (const int y : IndexRange(4)) {
        for (const int x : IndexRange(4)) {
          uchar *p = pixels + (int64_t(y) * 4 + x) * 4;
          for (const int c : IndexRange(4)) {
            p[c] = uchar(clamp_f(fill[c] * ((x * 3 + y) * 2 + 1) / 25.0f * 255.0f, 0.0f, 255.0f));
          }
        }
      }
      BKE_image_release_ibuf(image, ibuf, lock);
    }
  }
  return image;
}

/** A 4x4 Non-Color byte atlas whose red is a ramp over the texels, the curvature it stands for. */
static Image *add_curvature_atlas(Main &bmain)
{
  const float grey[4] = {1.0f, 1.0f, 1.0f, 0.0f};
  return add_byte_atlas(bmain, "CurvatureAtlas", grey);
}

/** A 4x4 Non-Color byte atlas of distinct per-texel colours, the Object ID map's per-object
 * colours it stands for. */
static Image *add_object_id_atlas(Main &bmain)
{
  const float colored[4] = {1.0f, 0.6f, 0.9f, 0.0f};
  return add_byte_atlas(bmain, "ObjectIDAtlas", colored);
}

/** A 4x4 Non-Color byte atlas of world normals leaning up: the Z carries the ramp the R and the
 * G stay near the half of, so the Facing's dot reads the lean. */
static Image *add_world_normal_atlas(Main &bmain)
{
  const float up[4] = {0.5f, 0.5f, 1.0f, 0.0f};
  return add_byte_atlas(bmain, "WorldNormalAtlas", up);
}

/**
 * A \a size-square Non-Color byte world-normal atlas with a real gradient over both axes: R grows
 * with x and G with y, B and A stay full. The micro detail reads central differences of the taps
 * around a texel, so a constant colour reads as flat whatever the radius; a gradient moves the
 * value as the Global Blur widens the radius.
 */
/** A 4x4 Non-Color float atlas of distinct per-texel values; defined below the Curvature tests. */
static Image *add_float_atlas(Main &bmain, const char *name, const float fill[4]);

/**
 * A \a size-square Non-Color byte atlas whose red is a smooth diagonal ramp. Unlike the 4x4 atlas
 * the smaller tests read, this one really shrinks level from level, so the level responses read
 * values the atlas alone does not hold.
 */
static Image *add_curvature_gradient_atlas(Main &bmain, const int size)
{
  const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *image = BKE_image_add_generated(
      &bmain, size, size, "CurvatureGradient", 32, false, IMA_GENTYPE_BLANK, black, false, true,
      false);
  if (image != nullptr) {
    PaintLayersGraphEvalTest::make_image_data(image);
    image->alpha_mode = IMA_ALPHA_STRAIGHT;
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
    if (ibuf != nullptr) {
      uchar *pixels = ibuf->byte_data_for_write();
      const int span = (size > 1) ? size - 1 : 1;
      for (const int y : IndexRange(size)) {
        for (const int x : IndexRange(size)) {
          uchar *p = pixels + (int64_t(y) * size + x) * 4;
          const float ramp = clamp_f((float(x) + float(y)) / (float(span) * 2.0f), 0.0f, 1.0f);
          const uchar red = uchar(ramp * 255.0f);
          p[0] = red;
          p[1] = red;
          p[2] = red;
          p[3] = 255;
        }
      }
      BKE_image_release_ibuf(image, ibuf, lock);
    }
  }
  return image;
}

/**
 * A 16x8 Non-Color byte atlas of the same diagonal ramp. It is deliberately not square, so the
 * level ladder is refused and both sides keep reading the atlas -- the shape the fallback tests
 * need: a regeneration cannot grow levels under the CPU's feet.
 */
static Image *add_nonsquare_curvature_atlas(Main &bmain)
{
  constexpr int width = 16;
  constexpr int height = 8;
  const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *image = BKE_image_add_generated(&bmain,
                                         width,
                                         height,
                                         "CurvatureNonSquare",
                                         32,
                                         false,
                                         IMA_GENTYPE_BLANK,
                                         black,
                                         false,
                                         true,
                                         false);
  if (image != nullptr) {
    PaintLayersGraphEvalTest::make_image_data(image);
    image->alpha_mode = IMA_ALPHA_STRAIGHT;
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
    if (ibuf != nullptr) {
      uchar *pixels = ibuf->byte_data_for_write();
      for (const int y : IndexRange(height)) {
        for (const int x : IndexRange(width)) {
          uchar *p = pixels + (int64_t(y) * width + x) * 4;
          const float ramp = clamp_f(float(x + y) / (2.0f * float(width - 1)), 0.0f, 1.0f);
          p[0] = uchar(ramp * 255.0f);
          p[1] = uchar(ramp * 255.0f);
          p[2] = uchar(ramp * 255.0f);
          p[3] = 255;
        }
      }
      BKE_image_release_ibuf(image, ibuf, lock);
    }
  }
  return image;
}

/** A \a size-square Non-Color byte atlas of one grey everywhere, the neutral base the micro tests
 * read so the term they check is not masked by the bake's own curvature. */
static Image *add_solid_byte_atlas(Main &bmain, const char *name, const int size, const float grey)
{
  const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *image = BKE_image_add_generated(
      &bmain, size, size, name, 32, false, IMA_GENTYPE_BLANK, black, false, true, false);
  if (image != nullptr) {
    PaintLayersGraphEvalTest::make_image_data(image);
    image->alpha_mode = IMA_ALPHA_STRAIGHT;
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
    if (ibuf != nullptr) {
      uchar *pixels = ibuf->byte_data_for_write();
      const uchar value = uchar(clamp_f(grey, 0.0f, 1.0f) * 255.0f);
      for (const int64_t i : IndexRange(int64_t(size) * size)) {
        pixels[i * 4 + 0] = value;
        pixels[i * 4 + 1] = value;
        pixels[i * 4 + 2] = value;
        pixels[i * 4 + 3] = 255;
      }
      BKE_image_release_ibuf(image, ibuf, lock);
    }
  }
  return image;
}

/**
 * A \a size-square Non-Color byte world-normal atlas: R grows with x and G with y, the two
 * components the micro detail's central differences read; B and A stay full. A flat atlas reads
 * as a zero divergence whatever the radius, so the gradient is what makes the term visible.
 */
static Image *add_normal_gradient_atlas(Main &bmain, const int size)
{
  const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *image = BKE_image_add_generated(
      &bmain, size, size, "NormalGradient", 32, false, IMA_GENTYPE_BLANK, black, false, true,
      false);
  if (image != nullptr) {
    PaintLayersGraphEvalTest::make_image_data(image);
    image->alpha_mode = IMA_ALPHA_STRAIGHT;
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
    if (ibuf != nullptr) {
      uchar *pixels = ibuf->byte_data_for_write();
      const int span = (size > 1) ? size - 1 : 1;
      for (const int y : IndexRange(size)) {
        for (const int x : IndexRange(size)) {
          uchar *p = pixels + (int64_t(y) * size + x) * 4;
          p[0] = uchar(clamp_f(float(x) / float(span), 0.0f, 1.0f) * 255.0f);
          p[1] = uchar(clamp_f(float(y) / float(span), 0.0f, 1.0f) * 255.0f);
          p[2] = 255;
          p[3] = 255;
        }
      }
      BKE_image_release_ibuf(image, ibuf, lock);
    }
  }
  return image;
}

/** A tiled Non-Color byte atlas of two tiles: the base tile a flat 0.2 grey, the second a diagonal
 * ramp, so a read of the wrong tile cannot pass for the right one. */
static Image *add_two_tile_curvature_atlas(Main &bmain, const int size)
{
  const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *image = BKE_image_add_generated(&bmain,
                                         size,
                                         size,
                                         "TwoTileCurvature",
                                         32,
                                         false,
                                         IMA_GENTYPE_BLANK,
                                         black,
                                         false,
                                         true,
                                         true);
  if (image == nullptr) {
    return nullptr;
  }
  PaintLayersGraphEvalTest::make_image_data(image);
  image->alpha_mode = IMA_ALPHA_STRAIGHT;
  if (BKE_image_get_tile(image, PAINT_TILE_NUMBER_BASE) == nullptr) {
    BKE_image_add_tile(image, PAINT_TILE_NUMBER_BASE, nullptr);
  }
  ImageTile *second = BKE_image_add_tile(image, PAINT_TILE_NUMBER_BASE + 1, nullptr);
  ImageTile *base = static_cast<ImageTile *>(image->tiles.first);
  if (second == nullptr || base == nullptr) {
    return nullptr;
  }
  /* A tile added to a generated image is not generated on its own: it takes the base tile's
   * generation settings and is filled, or the acquisition would try to load it from a file. */
  second->gen_x = base->gen_x;
  second->gen_y = base->gen_y;
  second->gen_type = base->gen_type;
  second->gen_flag = base->gen_flag;
  second->gen_depth = base->gen_depth;
  for (const int c : IndexRange(4)) {
    second->gen_color[c] = base->gen_color[c];
  }
  if (!BKE_image_fill_tile(image, second)) {
    return nullptr;
  }
  for (const int tile_number : {PAINT_TILE_NUMBER_BASE, PAINT_TILE_NUMBER_BASE + 1}) {
    ImageUser iuser;
    BKE_imageuser_default(&iuser);
    iuser.tile = tile_number;
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(image, &iuser, &lock);
    if (ibuf != nullptr) {
      uchar *pixels = ibuf->byte_data_for_write();
      if (pixels != nullptr) {
        const int span = (size > 1) ? size - 1 : 1;
        for (const int y : IndexRange(size)) {
          for (const int x : IndexRange(size)) {
            const float value = (tile_number == PAINT_TILE_NUMBER_BASE) ?
                                    0.2f :
                                    float(x + y) / (2.0f * float(span));
            const uchar red = uchar(clamp_f(value, 0.0f, 1.0f) * 255.0f);
            uchar *p = pixels + (int64_t(y) * size + x) * 4;
            p[0] = red;
            p[1] = red;
            p[2] = red;
            p[3] = 255;
          }
        }
      }
      BKE_image_release_ibuf(image, ibuf, lock);
    }
  }
  return image;
}

TEST_F(PaintLayersGraphEvalTest, curvature_parity_over_the_modes_and_the_tail)
{
  /* The row first: adding it is what mounts the kind's atlas slot and creates the row's bake maps,
   * and a generated byte image written before that setup is regenerated from its blank colour. */
  MaterialPaintLayer *row = add_generator_layer("Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE);
  ASSERT_NE(row, nullptr);

  Image *atlas = add_curvature_atlas(*this->bmain);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma, MA_MESH_MAP_CURVATURE, atlas));
  /* The ladder in place too: the modes and the local tail must agree whether the sizes read the
   * atlas or their blurred levels. */
  MaterialMeshMapSlot *slot = BKE_mesh_maps_slot_find(*this->ma, MA_MESH_MAP_CURVATURE);
  ASSERT_NE(slot, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*this->bmain, *this->ma, *slot));

  /* A blank atlas would make every comparison below pass over nothing. */
  expect_atlas_kept(atlas, 1, 1, 9.0f / 25.0f);
  /* The bilinear taps and their sums are the one place the sides may drift: the graph filters the
   * image's own bytes, the CPU the copy of them, so a texel of rounding is the tolerance. */
  const float tolerance = 1e-5f;

  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  /* The first graph build and composite pass must not have regenerated it either. */
  expect_atlas_kept(atlas, 1, 1, 9.0f / 25.0f);
  const struct {
    const char *what;
    int param;
    float value;
  } vectors[] = {
      {"edges", PAINT_LAYER_GEN_CURVATURE_MODE, float(PAINT_LAYER_GEN_CURVATURE_MODE_EDGES)},
      {"cavities", PAINT_LAYER_GEN_CURVATURE_MODE, float(PAINT_LAYER_GEN_CURVATURE_MODE_CAVITIES)},
      {"dual", PAINT_LAYER_GEN_CURVATURE_MODE, float(PAINT_LAYER_GEN_CURVATURE_MODE_DUAL)},
      {"unprocessed",
       PAINT_LAYER_GEN_CURVATURE_MODE,
       float(PAINT_LAYER_GEN_CURVATURE_MODE_UNPROCESSED)},
      {"brightness full", PAINT_LAYER_GEN_CURVATURE_BRIGHTNESS, 1.0f},
      {"brightness low", PAINT_LAYER_GEN_CURVATURE_BRIGHTNESS, -1.0f},
      {"contrast flat", PAINT_LAYER_GEN_CURVATURE_CONTRAST, 0.0f},
      {"contrast hard", PAINT_LAYER_GEN_CURVATURE_CONTRAST, 4.0f},
      {"scale half", PAINT_LAYER_GEN_SCALE, 0.5f},
      {"offset", PAINT_LAYER_GEN_OFFSET_X, 0.25f},
  };
  for (const auto &vector : vectors) {
    SCOPED_TRACE(vector.what);
    /* The mode is an Enum, stored as an int: the float setter refuses it. */
    if (paint_layer_kind_param_type(*row, vector.param) == PaintLayerKindParamType::Enum) {
      set_param_int(*row, vector.param, int(vector.value));
    }
    else {
      set_param(*row, vector.param, vector.value);
    }
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  }
  /* The inversion and the seed are shape and placement of their own: the inversion rebuilds the
   * graph's tail, the seed shifts the placed read. */
  set_param_int(*row, PAINT_LAYER_GEN_CURVATURE_INVERT, 1);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  set_param_int(*row, PAINT_LAYER_GEN_SEED, 1234);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  set_param_int(*row, PAINT_LAYER_GEN_CURVATURE_INVERT, 0);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
}

TEST_F(PaintLayersGraphEvalTest, curvature_parity_over_the_weights_and_the_levels)
{
  /* The row first: its Add creates the bake maps, and a generated byte atlas written before that
   * setup is regenerated from its blank colour. */
  MaterialPaintLayer *row = add_generator_layer("Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE);
  ASSERT_NE(row, nullptr);

  /* A ladder that really shrinks: the 16x16 atlas makes every level a wider blur than the one
   * before it, so a weight reads a response the atlas alone does not hold. */
  Image *atlas = add_curvature_gradient_atlas(*this->bmain, 16);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma, MA_MESH_MAP_CURVATURE, atlas));
  MaterialMeshMapSlot *slot = BKE_mesh_maps_slot_find(*this->ma, MA_MESH_MAP_CURVATURE);
  ASSERT_NE(slot, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*this->bmain, *this->ma, *slot));

  /* The gradient the levels and the weights are held against must survive the setup. */
  expect_atlas_kept(atlas, 1, 1, 2.0f / 30.0f);
  const float tolerance = 1e-5f;
  const int weights[] = {PAINT_LAYER_GEN_CURVATURE_SHARP,
                         PAINT_LAYER_GEN_CURVATURE_FINE,
                         PAINT_LAYER_GEN_CURVATURE_SOFT,
                         PAINT_LAYER_GEN_CURVATURE_MEDIUM,
                         PAINT_LAYER_GEN_CURVATURE_LARGE,
                         PAINT_LAYER_GEN_CURVATURE_BIG,
                         PAINT_LAYER_GEN_CURVATURE_HUGE};
  const auto reset_weights = [&]() {
    for (const int i : IndexRange(PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM)) {
      set_param(*row, weights[i], PAINT_LAYER_GEN_CURVATURE_DEFAULT_WEIGHTS[i]);
    }
  };

  /* Every weight at zero: both accumulators stay empty, so Edges is black. */
  for (const int index : weights) {
    set_param(*row, index, 0.0f);
  }
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  expect_atlas_kept(atlas, 1, 1, 2.0f / 30.0f);
  float rgba[4];
  ASSERT_TRUE(sample_cpu_factor(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, 2, 2, rgba));
  EXPECT_NEAR(rgba[0], 0.0f, 1e-5f);

  /* Every weight at one: the full ladder accumulates. */
  for (const int index : weights) {
    set_param(*row, index, 1.0f);
  }
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);

  /* Each weight at the extremes and at the half, the others at their defaults. */
  for (const int index : weights) {
    for (const float value : {0.0f, 0.5f, 1.0f}) {
      SCOPED_TRACE(::testing::Message() << "weight " << index << " = " << value);
      reset_weights();
      set_param(*row, index, value);
      expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
    }
  }

  /* The default falloff reads a mask the all-zero weights do not: the sizes matter. */
  reset_weights();
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  float default_rgba[4];
  ASSERT_TRUE(sample_cpu_factor(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, 2, 2, default_rgba));
  EXPECT_GT(fabsf(default_rgba[0] - rgba[0]), 1e-4f);
}

/**
 * The micro detail: the world-space normals read at four taps around the placed UV, decoded to
 * -1..1, their central differences scaled into the signed term the finest response adds before the
 * accumulation. The radius is a value input like the intensity, and the intensity at zero must read
 * neutral; a gradient normal atlas makes a flat read impossible.
 */
TEST_F(PaintLayersGraphEvalTest, curvature_parity_over_the_micro_details)
{
  /* The row first: adding it is what mounts the kind's atlas slot, and a generated image written
   * before that mount can be regenerated from its blank colour. */
  MaterialPaintLayer *row = add_generator_layer("Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE);
  ASSERT_NE(row, nullptr);
  Image *atlas = add_solid_byte_atlas(*this->bmain, "CurvatureFlat", 16, 0.5f);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma, MA_MESH_MAP_CURVATURE, atlas));
  MaterialMeshMapSlot *slot = BKE_mesh_maps_slot_find(*this->ma, MA_MESH_MAP_CURVATURE);
  ASSERT_NE(slot, nullptr);
  Image *normals = add_normal_gradient_atlas(*this->bmain, 16);
  ASSERT_NE(normals, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma, MA_MESH_MAP_NORMAL_WORLD, normals));
  expect_atlas_kept(atlas, 1, 1, 0.5f);

  set_param(*row, PAINT_LAYER_GEN_CURVATURE_MICRO_RADIUS, 0.05f);
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_MICRO_SCALE, 1.0f);
  const float tolerance = 1e-5f;

  const auto intensity_sweep = [&]() {
    for (const float intensity : {0.0f, 0.5f, 1.0f}) {
      SCOPED_TRACE(testing::Message() << "intensity " << intensity);
      set_param(*row, PAINT_LAYER_GEN_CURVATURE_MICRO_INTENSITY, intensity);
      expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
    }
  };

  /* Without a ladder every size reads the atlas; with one, the six blurred levels join the
   * finest response the micro term rides. Both shapes read the same taps. */
  ASSERT_FALSE(BKE_mesh_maps_curvature_levels_valid(*slot));
  intensity_sweep();
  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*this->bmain, *this->ma, *slot));
  intensity_sweep();
  /* Neither the level build nor the graph pass may have regenerated the atlas. */
  expect_atlas_kept(atlas, 1, 1, 0.5f);

  /* The term is not a no-op: at the sharpest size alone, with the other weights at zero so the
   * screen union cannot saturate, the same texel reads a different mask at the two ends. */
  for (const int index : {PAINT_LAYER_GEN_CURVATURE_FINE,
                          PAINT_LAYER_GEN_CURVATURE_SOFT,
                          PAINT_LAYER_GEN_CURVATURE_MEDIUM,
                          PAINT_LAYER_GEN_CURVATURE_LARGE,
                          PAINT_LAYER_GEN_CURVATURE_BIG,
                          PAINT_LAYER_GEN_CURVATURE_HUGE})
  {
    set_param(*row, index, 0.0f);
  }
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_SHARP, 1.0f);
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_MICRO_INTENSITY, 0.0f);
  float plain[4];
  ASSERT_TRUE(sample_cpu_factor(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, 2, 3, plain));
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_MICRO_INTENSITY, 1.0f);
  float detailed[4];
  ASSERT_TRUE(sample_cpu_factor(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, 2, 3, detailed));
  EXPECT_GT(fabsf(detailed[0] - plain[0]), 1e-4f)
      << "plain " << plain[0] << " detailed " << detailed[0];
}

/** A missing normal atlas is not an error: the micro branch is absent on both sides, so the
 * intensity cannot move the factor. */
TEST_F(PaintLayersGraphEvalTest, curvature_without_normals_leaves_the_micro_off)
{
  MaterialPaintLayer *row = add_generator_layer("Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE);
  ASSERT_NE(row, nullptr);
  Image *atlas = add_solid_byte_atlas(*this->bmain, "CurvatureFlat", 16, 0.5f);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma, MA_MESH_MAP_CURVATURE, atlas));

  expect_atlas_kept(atlas, 1, 1, 0.5f);
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_MICRO_RADIUS, 0.05f);
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_MICRO_SCALE, 1.0f);
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_MICRO_INTENSITY, 0.0f);

  float plain[4];
  ASSERT_TRUE(sample_cpu_factor(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, 2, 3, plain));
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_MICRO_INTENSITY, 1.0f);
  float detailed[4];
  ASSERT_TRUE(sample_cpu_factor(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, 2, 3, detailed));
  EXPECT_NEAR(detailed[0], plain[0], 1e-6f);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, 1e-5f);
  expect_atlas_kept(atlas, 1, 1, 0.5f);
}

TEST_F(PaintLayersGraphEvalTest, curvature_parity_without_levels_falls_back_to_the_atlas)
{
  /* The row first: its Add creates the bake maps, and a generated byte atlas written before that
   * setup is regenerated from its blank colour. */
  MaterialPaintLayer *row = add_generator_layer("Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE);
  ASSERT_NE(row, nullptr);

  /* A gradient atlas with no ladder built: every size must answer the atlas's own response on
   * both sides, not a black or neutral level. The atlas is not square, so the ladder stays
   * refused even across the graph's regeneration. */
  Image *atlas = add_nonsquare_curvature_atlas(*this->bmain);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma, MA_MESH_MAP_CURVATURE, atlas));
  MaterialMeshMapSlot *slot = BKE_mesh_maps_slot_find(*this->ma, MA_MESH_MAP_CURVATURE);
  ASSERT_NE(slot, nullptr);
  ASSERT_FALSE(BKE_mesh_maps_curvature_levels_valid(*slot));

  expect_atlas_kept(atlas, 1, 1, 2.0f / 30.0f);
  const float tolerance = 1e-5f;
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  expect_atlas_kept(atlas, 1, 1, 2.0f / 30.0f);
  for (const int mode : {PAINT_LAYER_GEN_CURVATURE_MODE_CAVITIES,
                         PAINT_LAYER_GEN_CURVATURE_MODE_DUAL,
                         PAINT_LAYER_GEN_CURVATURE_MODE_UNPROCESSED}) {
    SCOPED_TRACE(mode);
    set_param_int(*row, PAINT_LAYER_GEN_CURVATURE_MODE, mode);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  }
  /* The global blur and range remap fall back the same way: every tap reads the atlas when no
   * ladder exists. */
  for (const float blur : {0.5f, 1.0f}) {
    SCOPED_TRACE(testing::Message() << "blur " << blur);
    set_param(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR, blur);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  }
  for (const float balance : {0.5f, 0.25f, 1.0f, 0.0f}) {
    SCOPED_TRACE(testing::Message() << "balance " << balance);
    set_param(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE, balance);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  }
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE, 0.5f);
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_CONTRAST, 1.0f);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
}

/**
 * The parity must read the atlas's pixels, not merely agree on whatever the atlas happens to hold:
 * repainting the generated atlas with a different ramp has to move both the CPU factor and the
 * graph, or the parity tests above would pass over a blank regenerated image.
 */
TEST_F(PaintLayersGraphEvalTest, curvature_parity_follows_the_atlas_pixels)
{
  MaterialPaintLayer *row = add_generator_layer("Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE);
  ASSERT_NE(row, nullptr);
  /* Not square, so the ladder stays refused and both sides read the atlas whose pixels the test
   * repaints. */
  Image *atlas = add_nonsquare_curvature_atlas(*this->bmain);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma, MA_MESH_MAP_CURVATURE, atlas));
  expect_atlas_kept(atlas, 2, 2, 4.0f / 30.0f);

  const float tolerance = 1e-5f;
  float before[4];
  ASSERT_TRUE(sample_cpu_factor(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, 2, 2, before));
  const RGBA graph_before = graph_pixel(PAINT_MATERIAL_CHANNEL_BASE_COLOR, 2, 2);
  EXPECT_NEAR(graph_before.r, before[0], tolerance);

  /* Repaint the very same generated image with the inverted ramp, then mark it the way a bake's
   * commit does: the atlas copy keys on the pixel version, so without the mark the CPU would keep
   * the old raster and the check would pass on a stale copy. */
  void *lock = nullptr;
  ImBuf *ibuf = BKE_image_acquire_ibuf(atlas, nullptr, &lock);
  ASSERT_NE(ibuf, nullptr);
  uchar *pixels = ibuf->byte_data_for_write();
  ASSERT_NE(pixels, nullptr);
  const int span = 15;
  for (const int y : IndexRange(8)) {
    for (const int x : IndexRange(16)) {
      const float ramp = 1.0f - clamp_f((float(x) + float(y)) / (float(span) * 2.0f), 0.0f, 1.0f);
      uchar *p = pixels + (int64_t(y) * 16 + x) * 4;
      p[0] = uchar(ramp * 255.0f);
      p[1] = uchar(ramp * 255.0f);
      p[2] = uchar(ramp * 255.0f);
      p[3] = 255;
    }
  }
  BKE_image_mark_dirty(atlas, ibuf);
  BKE_image_release_ibuf(atlas, ibuf, lock);
  BKE_image_partial_update_mark_full_update(atlas);

  expect_atlas_kept(atlas, 2, 2, 26.0f / 30.0f);
  float after[4];
  ASSERT_TRUE(sample_cpu_factor(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, 2, 2, after));
  const RGBA graph_after = graph_pixel(PAINT_MATERIAL_CHANNEL_BASE_COLOR, 2, 2);
  EXPECT_GT(fabsf(after[0] - before[0]), 1e-3f)
      << "the CPU factor did not follow the repainted atlas: " << before[0] << " -> " << after[0];
  EXPECT_GT(fabsf(graph_after.r - graph_before.r), 1e-3f)
      << "the graph did not follow the repainted atlas: " << graph_before.r << " -> "
      << graph_after.r;
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
}

TEST_F(PaintLayersGraphEvalTest, curvature_parity_over_the_global_blur_balance_and_contrast)
{
  /* The row first: its Add creates the bake maps, and a generated byte atlas written before that
   * setup is regenerated from its blank colour. */
  MaterialPaintLayer *row = add_generator_layer("Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE);
  ASSERT_NE(row, nullptr);

  /* A ladder that really shrinks: the 9-tap blur reads its taps through the level images, so a
   * blur over an atlas whose levels differ from it is the real check. */
  Image *atlas = add_curvature_gradient_atlas(*this->bmain, 16);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma, MA_MESH_MAP_CURVATURE, atlas));
  MaterialMeshMapSlot *slot = BKE_mesh_maps_slot_find(*this->ma, MA_MESH_MAP_CURVATURE);
  ASSERT_NE(slot, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*this->bmain, *this->ma, *slot));

  expect_atlas_kept(atlas, 1, 1, 2.0f / 30.0f);
  const float tolerance = 1e-5f;

  /* The blur, balance and contrast extremes, one at a time over the defaults. */
  const struct {
    const char *what;
    int param;
    float value;
  } vectors[] = {
      {"blur half", PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR, 0.5f},
      {"blur full", PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR, 1.0f},
      {"blur off", PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR, 0.0f},
      {"balance 0.75", PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE, 0.75f},
      {"balance 0.25", PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE, 0.25f},
      {"balance 1", PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE, 1.0f},
      {"balance 0", PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE, 0.0f},
      {"contrast 0.5", PAINT_LAYER_GEN_CURVATURE_GLOBAL_CONTRAST, 0.5f},
      {"contrast 1", PAINT_LAYER_GEN_CURVATURE_GLOBAL_CONTRAST, 1.0f},
  };
  for (const auto &vector : vectors) {
    SCOPED_TRACE(vector.what);
    set_param(*row, vector.param, vector.value);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  }
  expect_atlas_kept(atlas, 1, 1, 2.0f / 30.0f);

  /* The extremes together, the step branch of the remap. */
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR, 1.0f);
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE, 1.0f);
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_CONTRAST, 1.0f);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
}

/**
 * The CPU copy names its tile and the graph picks one by the UV's integer part: the two have to
 * read the same raster for every tile, the atlas and the ladder alike.
 */
TEST_F(PaintLayersGraphEvalTest, curvature_parity_over_a_second_udim_tile)
{
  /* The row first: its Add creates the bake maps, and a generated byte atlas written before that
   * setup is regenerated from its blank colour. */
  MaterialPaintLayer *row = add_generator_layer("Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE);
  ASSERT_NE(row, nullptr);

  Image *atlas = add_two_tile_curvature_atlas(*this->bmain, 16);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma, MA_MESH_MAP_CURVATURE, atlas));
  MaterialMeshMapSlot *slot = BKE_mesh_maps_slot_find(*this->ma, MA_MESH_MAP_CURVATURE);
  ASSERT_NE(slot, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*this->bmain, *this->ma, *slot));

  expect_atlas_kept(atlas, 1, 1, 0.2f);
  /* Weights that make the ladder's own tile matter, not only the atlas. */
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_FINE, 0.5f);
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_SOFT, 0.0f);

  const float tolerance = 1e-5f;
  for (const int tile : {0, 1}) {
    SCOPED_TRACE(testing::Message() << "tile " << tile);
    this->uv_offset_x = float(tile);
    Vector<PaintMaterialCompositeImageLayer> layers;
    ASSERT_TRUE(BKE_paint_layers_composite_image_layers(*this->ma,
                                                        PAINT_MATERIAL_CHANNEL_BASE_COLOR,
                                                        layers,
                                                        false,
                                                        nullptr,
                                                        nullptr,
                                                        PAINT_TILE_NUMBER_BASE + tile));
    ASSERT_FALSE(layers.is_empty());
    ASSERT_TRUE(layers[0].gradient.enabled);
    const PaintMaterialCompositeGradient generator = layers[0].gradient;
    for (const int t : IndexRange(kParityTexelsNum)) {
      const int x = kParityTexels[t][0];
      const int y = kParityTexels[t][1];
      float rgba[4];
      ASSERT_TRUE(BKE_paint_material_generator_sample(generator, x, y, 4, 4, rgba));
      const RGBA graph = graph_pixel(PAINT_MATERIAL_CHANNEL_BASE_COLOR, x, y);
      EXPECT_NEAR(graph.r, rgba[0], tolerance) << "texel " << x << "," << y;
      EXPECT_NEAR(graph.g, rgba[1], tolerance) << "texel " << x << "," << y;
      EXPECT_NEAR(graph.b, rgba[2], tolerance) << "texel " << x << "," << y;
    }
  }
  expect_atlas_kept(atlas, 1, 1, 0.2f);
  this->uv_offset_x = 0.0f;
}

TEST(PaintLayersCurvatureRange, range_remap_identity_and_collapsed_ranges)
{
  const auto expect = [](const float value,
                         const float balance,
                         const float contrast,
                         const float want) {
    SCOPED_TRACE(testing::Message()
                 << "value " << value << " balance " << balance << " contrast " << contrast);
    const float got = paint_layer_generator_curvature_range_remap(value, balance, contrast);
    EXPECT_TRUE(std::isfinite(got));
    EXPECT_NEAR(got, want, 1e-6f);
  };

  /* No balance and no contrast: the identity. */
  expect(0.0f, 0.0f, 0.0f, 0.0f);
  expect(0.25f, 0.0f, 0.0f, 0.25f);
  expect(0.5f, 0.0f, 0.0f, 0.5f);
  expect(1.0f, 0.0f, 0.0f, 1.0f);

  /* A positive balance keeps 0..0.5, so the middle lands on half of it. */
  expect(0.0f, 0.5f, 0.0f, 0.0f);
  expect(0.25f, 0.5f, 0.0f, 0.5f);
  expect(0.5f, 0.5f, 0.0f, 1.0f);
  expect(0.75f, 0.5f, 0.0f, 1.0f);

  /* A negative balance keeps 0.5..1. */
  expect(0.5f, -0.5f, 0.0f, 0.0f);
  expect(0.75f, -0.5f, 0.0f, 0.5f);
  expect(1.0f, -0.5f, 0.0f, 1.0f);

  /* Contrast narrows the range around its middle, 0.5 keeping 0.25..0.75. */
  expect(0.0f, 0.0f, 0.5f, 0.0f);
  expect(0.25f, 0.0f, 0.5f, 0.0f);
  expect(0.5f, 0.0f, 0.5f, 0.5f);
  expect(0.75f, 0.0f, 0.5f, 1.0f);
  expect(1.0f, 0.0f, 0.5f, 1.0f);

  /* A collapsed range is the step around the middle, never a division by zero. */
  expect(0.0f, 1.0f, 0.0f, 1.0f);
  expect(0.5f, 1.0f, 0.0f, 1.0f);
  expect(1.0f, 1.0f, 0.0f, 1.0f);
  expect(0.0f, -1.0f, 0.0f, 0.0f);
  expect(0.999f, -1.0f, 0.0f, 0.0f);
  expect(1.0f, -1.0f, 0.0f, 1.0f);
  expect(0.49f, 0.0f, 1.0f, 0.0f);
  expect(0.5f, 0.0f, 1.0f, 1.0f);
  expect(0.75f, 0.0f, 1.0f, 1.0f);

  /* The parameters clamp to their ranges: an overdriven contrast is one, a negative one is zero. */
  expect(0.25f, 0.0f, 2.0f, 0.0f);
  expect(0.25f, 0.0f, -1.0f, 0.25f);

  /* The blur radius: 72 texels at 2K, clamped to the normalized 0..1 blur. */
  EXPECT_FLOAT_EQ(paint_layer_generator_curvature_blur_radius(0.0f), 0.0f);
  EXPECT_NEAR(paint_layer_generator_curvature_blur_radius(0.5f), 36.0f / 2048.0f, 1e-9f);
  EXPECT_NEAR(paint_layer_generator_curvature_blur_radius(1.0f), 72.0f / 2048.0f, 1e-9f);
  EXPECT_NEAR(paint_layer_generator_curvature_blur_radius(2.0f), 72.0f / 2048.0f, 1e-9f);
}

TEST_F(PaintLayersGraphEvalTest, curvature_defaults_match_the_bake)
{
  /* The row first: its Add creates the bake maps, and a generated byte atlas written before that
   * setup is regenerated from its blank colour. */
  MaterialPaintLayer *row = add_generator_layer("Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE);
  ASSERT_NE(row, nullptr);

  /* A ladder that really shrinks, so the defaults are checked with the levels present and not
   * only on the atlas alone. */
  Image *atlas = add_curvature_gradient_atlas(*this->bmain, 16);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma, MA_MESH_MAP_CURVATURE, atlas));

  expect_atlas_kept(atlas, 1, 1, 2.0f / 30.0f);
  for (const int i : IndexRange(PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM)) {
    ASSERT_FLOAT_EQ(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_SHARP + i),
                    PAINT_LAYER_GEN_CURVATURE_DEFAULT_WEIGHTS[i]);
  }
  ASSERT_EQ(int(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_MODE)),
            int(PAINT_LAYER_GEN_CURVATURE_MODE_EDGES));
  ASSERT_FLOAT_EQ(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR), 0.0f);
  ASSERT_FLOAT_EQ(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE), 0.5f);
  ASSERT_FLOAT_EQ(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_CONTRAST), 0.0f);
  ASSERT_FLOAT_EQ(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_MICRO_INTENSITY),
                  0.0f);

  const int mode = int(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_MODE));
  const float brightness = paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_BRIGHTNESS);
  const float contrast = paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_CONTRAST);
  const float balance = paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE);
  const float global_contrast = paint_layer_kind_param_get(
      *row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_CONTRAST);
  const bool invert = paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_INVERT) != 0.0f;
  const bool global_invert = paint_layer_kind_param_get(
                                 *row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_INVERT) != 0.0f;
  float weights[PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM];
  for (const int i : IndexRange(PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM)) {
    weights[i] = paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_SHARP + i);
  }

  const auto check = [&](const char *what) {
    SCOPED_TRACE(what);
    for (const int t : IndexRange(kParityTexelsNum)) {
      const int x = kParityTexels[t][0];
      const int y = kParityTexels[t][1];
      /* No ladder: every size answers the atlas's own response. */
      float responses[PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM];
      const float response = paint_layer_generator_curvature_response_atlas(
          atlas_texel_value(atlas, x, y));
      for (float &value : responses) {
        value = response;
      }
      const float expected = paint_layer_generator_global_apply(
          paint_layer_generator_levels_apply(paint_layer_generator_curvature_factor(
                                                 responses, weights, mode),
                                             brightness,
                                             contrast,
                                             invert),
          balance,
          global_contrast,
          global_invert);
      float rgba[4];
      ASSERT_TRUE(sample_cpu_factor(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, x, y, rgba));
      EXPECT_NEAR(rgba[0], expected, 1e-5f) << "texel " << x << "," << y;
    }
  };

  /* No ladder yet: every size reads the atlas, which is the same response. */
  check("without levels");

  /* With a ladder the sizes read their levels; the defaults still keep the graph and the CPU in
   * step (the exact per-level arithmetic is the weights test's job). */
  MaterialMeshMapSlot *slot = BKE_mesh_maps_slot_find(*this->ma, MA_MESH_MAP_CURVATURE);
  ASSERT_NE(slot, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*this->bmain, *this->ma, *slot));
  SCOPED_TRACE("with levels");
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, 1e-5f);
  expect_atlas_kept(atlas, 1, 1, 2.0f / 30.0f);
}

TEST_F(PaintLayersGraphEvalTest, curvature_levels_presence_changes_the_topology_hash)
{
  /* The row first: its Add creates the bake maps, and a generated byte atlas written before that
   * setup is regenerated from its blank colour. */
  MaterialPaintLayer *row = add_generator_layer("Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE);
  ASSERT_NE(row, nullptr);

  Image *atlas = add_curvature_gradient_atlas(*this->bmain, 16);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma, MA_MESH_MAP_CURVATURE, atlas));
  expect_atlas_kept(atlas, 1, 1, 2.0f / 30.0f);

  const auto row_hash = [&]() {
    const paint_layers::PaintLayerFormMap forms = paint_layers::paint_layers_form_map(*ma);
    return paint_layers::paint_layers_layer_topology_hash(
        *ma, *row, paint_layers::paint_layers_wired_channels(*ma), forms);
  };
  const uint64_t before = row_hash();

  /* The ladder is structure: the build lays an Image Texture per level, so its arrival has to move
   * the hash or the group keeps the single-atlas shape it was built with. */
  MaterialMeshMapSlot *slot = BKE_mesh_maps_slot_find(*this->ma, MA_MESH_MAP_CURVATURE);
  ASSERT_NE(slot, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*this->bmain, *this->ma, *slot));
  EXPECT_NE(row_hash(), before);
}

TEST_F(PaintLayersGraphEvalTest, curvature_global_blur_is_a_shape_gate)
{
  /* The row first: its Add creates the bake maps, and a generated byte atlas written before that
   * setup is regenerated from its blank colour. */
  MaterialPaintLayer *row = add_generator_layer("Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE);
  ASSERT_NE(row, nullptr);

  Image *atlas = add_curvature_gradient_atlas(*this->bmain, 16);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma, MA_MESH_MAP_CURVATURE, atlas));
  expect_atlas_kept(atlas, 1, 1, 2.0f / 30.0f);

  const auto row_hash = [&]() {
    const paint_layers::PaintLayerFormMap forms = paint_layers::paint_layers_form_map(*ma);
    return paint_layers::paint_layers_layer_topology_hash(
        *ma, *row, paint_layers::paint_layers_wired_channels(*ma), forms);
  };

  set_param(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR, 0.0f);
  const uint64_t off = row_hash();

  /* Crossing zero switches the nine tap copies on: that is a different graph. */
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR, 0.5f);
  const uint64_t half = row_hash();
  EXPECT_NE(half, off);

  /* Inside `> 0` the radius is a uniform, so a movement must not rebuild. */
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR, 1.0f);
  EXPECT_EQ(row_hash(), half);

  /* And crossing back is the same graph the row started with. */
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR, 0.0f);
  EXPECT_EQ(row_hash(), off);
}

TEST_F(PaintLayersGraphEvalTest, curvature_new_params_are_value_inputs)
{
  MaterialPaintLayer *row = add_generator_layer("Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE);
  ASSERT_NE(row, nullptr);
  for (const int index : {PAINT_LAYER_GEN_CURVATURE_SHARP,
                          PAINT_LAYER_GEN_CURVATURE_FINE,
                          PAINT_LAYER_GEN_CURVATURE_SOFT,
                          PAINT_LAYER_GEN_CURVATURE_MEDIUM,
                          PAINT_LAYER_GEN_CURVATURE_LARGE,
                          PAINT_LAYER_GEN_CURVATURE_BIG,
                          PAINT_LAYER_GEN_CURVATURE_HUGE,
                          PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR,
                          PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE,
                          PAINT_LAYER_GEN_CURVATURE_GLOBAL_CONTRAST,
                          PAINT_LAYER_GEN_CURVATURE_MICRO_INTENSITY,
                          PAINT_LAYER_GEN_CURVATURE_MICRO_RADIUS,
                          PAINT_LAYER_GEN_CURVATURE_MICRO_SCALE}) {
    EXPECT_TRUE(paint_layer_generator_param_is_value(*row, index));
  }
  /* The detail weights start on the reference falloff, the mode on Edges. */
  for (const int i : IndexRange(PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM)) {
    EXPECT_FLOAT_EQ(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_SHARP + i),
                    PAINT_LAYER_GEN_CURVATURE_DEFAULT_WEIGHTS[i]);
  }
  EXPECT_EQ(int(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_MODE)),
            int(PAINT_LAYER_GEN_CURVATURE_MODE_EDGES));
  EXPECT_FLOAT_EQ(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR), 0.0f);
  EXPECT_FLOAT_EQ(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE), 0.5f);
  EXPECT_FLOAT_EQ(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_CONTRAST), 0.0f);
  EXPECT_FLOAT_EQ(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_MICRO_INTENSITY), 0.0f);
  EXPECT_FLOAT_EQ(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_MICRO_RADIUS), 0.005f);
  EXPECT_FLOAT_EQ(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_MICRO_SCALE), 1.0f);
}

TEST_F(PaintLayersGraphEvalTest, curvature_without_a_bake_lays_nothing)
{
  MaterialPaintLayer *row = add_generator_layer("Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE);
  ASSERT_NE(row, nullptr);
  /* No atlas in the slot: the describe refuses the row, the same answer the graph's empty factor
   * gives, so neither side lays a grey a mask could read as data. */
  Vector<PaintMaterialCompositeImageLayer> layers;
  /* The walk finds no participating row, so the call answers false and lays nothing. */
  EXPECT_FALSE(BKE_paint_layers_composite_image_layers(*this->ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR,
                                                       layers));
  EXPECT_TRUE(layers.is_empty());
}

TEST_F(PaintLayersGraphEvalTest, generator_map_image_assignment_creates_the_slot_and_lays)
{
  MaterialPaintLayer *row = add_generator_layer("Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE);
  ASSERT_NE(row, nullptr);

  /* The assignment the panel's image slot makes: the slot is created when the material has none,
   * and the material is tagged -- the same path a bake's commit takes, so a map assigned by hand
   * lays like a baked one. The atlas copies key on the image itself (its session uid and pixel
   * version), so the swap needs no counter of its own. */
  Image *atlas = add_curvature_atlas(*this->bmain);
  ASSERT_NE(atlas, nullptr);
  BKE_paint_layers_generator_map_image_set(*ma, *row, false, atlas);
  const MaterialMeshMapSlot *slot = BKE_mesh_maps_slot_find(*ma, MA_MESH_MAP_CURVATURE);
  ASSERT_NE(slot, nullptr);
  EXPECT_EQ(slot->image, atlas);
  expect_atlas_kept(atlas, 1, 1, 9.0f / 25.0f);
  /* The assignment itself ensures the ladder, so a map dropped in by hand leaves the same valid
   * levels a bake commit does. */
  EXPECT_TRUE(BKE_mesh_maps_curvature_levels_valid(*slot));

  /* The row lays: the describe builds the payload from the assigned map, as it does for a bake. */
  Vector<PaintMaterialCompositeImageLayer> layers;
  EXPECT_TRUE(BKE_paint_layers_composite_image_layers(*ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR,
                                                      layers));
  ASSERT_FALSE(layers.is_empty());
  EXPECT_TRUE(layers[0].gradient.enabled);
}

/** \} */

/** A 4x4 Non-Color float atlas of distinct per-texel values, the storage the bake writes its
 * mesh maps in. */
static Image *add_float_atlas(Main &bmain, const char *name, const float fill[4])
{
  const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *image = BKE_image_add_generated(
      &bmain, 4, 4, name, 32, true, IMA_GENTYPE_BLANK, black, false, true, false);
  if (image != nullptr) {
    /* The atlas is read Extend and raw, so it must carry the data role the fixture's raw path
     * keys on. The mark regenerates the generated buffer, hence the write below comes after. */
    PaintLayersGraphEvalTest::make_image_data(image);
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
    if (ibuf != nullptr) {
      if (ibuf->float_data() != nullptr) {
        float *pixels = ibuf->float_data_for_write();
        for (const int y : IndexRange(4)) {
          for (const int x : IndexRange(4)) {
            float *p = pixels + (int64_t(y) * 4 + x) * 4;
            for (const int c : IndexRange(4)) {
              p[c] = clamp_f(fill[c] * ((x * 3 + y) * 2 + 1) / 25.0f, 0.0f, 1.0f);
            }
          }
        }
      }
      BKE_image_release_ibuf(image, ibuf, lock);
    }
  }
  return image;
}

TEST_F(PaintLayersGraphEvalTest, float_atlas_parity_over_the_levels)
{
  /* The row first: its Add creates the bake maps, and a generated atlas written before that setup
   * can be regenerated from its blank colour. */
  MaterialPaintLayer *row = add_generator_layer("Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE);
  ASSERT_NE(row, nullptr);

  /* The bake writes its atlases float, so the float read -- the copy's stride, the sampler and
   * the node's own read -- is its own check beside the byte one the other tests make. */
  const float grey[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  Image *atlas = add_float_atlas(*this->bmain, "FloatCurvature", grey);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma, MA_MESH_MAP_CURVATURE, atlas));
  expect_atlas_kept(atlas, 1, 1, 9.0f / 25.0f);
  /* The test reads the levels, so they must stand before the first describe: the graph's
   * regeneration would otherwise build them under the CPU payload's feet. */
  MaterialMeshMapSlot *slot = BKE_mesh_maps_slot_find(*this->ma, MA_MESH_MAP_CURVATURE);
  ASSERT_NE(slot, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*this->bmain, *this->ma, *slot));
  const float tolerance = 1e-5f;
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  expect_atlas_kept(atlas, 1, 1, 9.0f / 25.0f);

  const struct {
    const char *what;
    int param;
    float value;
  } vectors[] = {
      {"mode cavities", PAINT_LAYER_GEN_CURVATURE_MODE, float(PAINT_LAYER_GEN_CURVATURE_MODE_CAVITIES)},
      {"brightness low", PAINT_LAYER_GEN_CURVATURE_BRIGHTNESS, -1.0f},
      {"contrast hard", PAINT_LAYER_GEN_CURVATURE_CONTRAST, 4.0f},
      {"scale half", PAINT_LAYER_GEN_SCALE, 0.5f},
      {"offset", PAINT_LAYER_GEN_OFFSET_X, 0.25f},
  };
  for (const auto &vector : vectors) {
    SCOPED_TRACE(vector.what);
    /* The mode is an Enum, stored as an int: the float setter refuses it. */
    if (paint_layer_kind_param_type(*row, vector.param) == PaintLayerKindParamType::Enum) {
      set_param_int(*row, vector.param, int(vector.value));
    }
    else {
      set_param(*row, vector.param, vector.value);
    }
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  }
}

TEST_F(PaintLayersGraphEvalTest, object_random_vector_atlas_parity)
{
  /* The Object Random reads three channels of its atlas and means them: a vector read, whose
   * sampler walks the buffer's own stride -- the read that must not write three floats into the
   * one the caller holds. */
  const float colored[4] = {0.3f, 0.6f, 0.9f, 1.0f};
  MaterialPaintLayer *row = add_generator_layer("Object Random",
                                                MA_PAINT_LAYER_GENERATOR_OBJECT_RANDOM);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(
      *this->ma, MA_MESH_MAP_ID_OBJECT, add_float_atlas(*this->bmain, "FloatObjectID", colored)));
  const float tolerance = 1e-5f;
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  set_param(*row, PAINT_LAYER_GEN_MESH_MAP_BALANCE, 0.3f);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  set_param(*row, PAINT_LAYER_GEN_MESH_MAP_CONTRAST, 0.5f);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
}

/* -------------------------------------------------------------------- */
/** \name Ambient Occlusion and Edge
 *
 * The plain mesh-map generators beside the Curvature: the same contract -- the baked atlas of the
 * kind's own map read at the placed UV through the levels -- over each one's own slot, so the
 * describe's map choice, the CPU's channel read and the graph's image node are held together per
 * kind. The tolerance is the bilinear rounding, as the Curvature's.
 * \{ */

/** The parameter walk one plain mesh-map kind runs: the levels' extremes, the placement, and the
 * inversion's rebuild, at the kind's own slot. */
static void expect_mesh_map_parity(PaintLayersGraphEvalTest &fixture,
                                   const char *name,
                                   const eMaterialPaintLayerGenerator kind,
                                   Image *atlas,
                                   const int8_t atlas_type)
{
  MaterialPaintLayer *row = fixture.add_generator_layer(name, kind);
  ASSERT_NE(row, nullptr);
  /* The row first: its Add creates the bake maps, and a generated atlas written before that setup
   * can be regenerated from its blank colour. */
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*fixture.ma, atlas_type, atlas));
  const float tolerance = 1e-5f;
  expect_parity(fixture, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);

  const struct {
    const char *what;
    int param;
    float value;
  } vectors[] = {
      {"balance high", PAINT_LAYER_GEN_MESH_MAP_BALANCE, 1.0f},
      {"balance low", PAINT_LAYER_GEN_MESH_MAP_BALANCE, 0.0f},
      {"contrast flat", PAINT_LAYER_GEN_MESH_MAP_CONTRAST, 0.0f},
      {"contrast hard", PAINT_LAYER_GEN_MESH_MAP_CONTRAST, 1.0f},
      {"local blur half", PAINT_LAYER_GEN_MESH_MAP_BLUR, 2.0f},
      {"global blur half", PAINT_LAYER_GEN_MESH_MAP_GLOBAL_BLUR, 0.5f},
      {"global balance high", PAINT_LAYER_GEN_MESH_MAP_GLOBAL_BALANCE, 1.0f},
      {"global contrast hard", PAINT_LAYER_GEN_MESH_MAP_GLOBAL_CONTRAST, 1.0f},
      {"scale half", PAINT_LAYER_GEN_SCALE, 0.5f},
      {"offset", PAINT_LAYER_GEN_OFFSET_X, 0.25f},
  };
  for (const auto &vector : vectors) {
    SCOPED_TRACE(vector.what);
    fixture.set_param(*row, vector.param, vector.value);
    expect_parity(fixture, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  }
  fixture.set_param_int(*row, PAINT_LAYER_GEN_MESH_MAP_INVERT, 1);
  expect_parity(fixture, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  fixture.set_param_int(*row, PAINT_LAYER_GEN_MESH_MAP_GLOBAL_INVERT, 1);
  expect_parity(fixture, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  fixture.set_param_int(*row, PAINT_LAYER_GEN_MESH_MAP_GLOBAL_INVERT, 0);
  expect_parity(fixture, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  fixture.set_param_int(*row, PAINT_LAYER_GEN_SEED, 1234);
  expect_parity(fixture, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  fixture.set_param_int(*row, PAINT_LAYER_GEN_MESH_MAP_INVERT, 0);
  expect_parity(fixture, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
}

TEST_F(PaintLayersGraphEvalTest, ambient_occlusion_parity_over_the_levels)
{
  expect_mesh_map_parity(*this,
                         "Ambient Occlusion",
                         MA_PAINT_LAYER_GENERATOR_AMBIENT_OCCLUSION,
                         add_curvature_atlas(*this->bmain),
                         MA_MESH_MAP_AO);
}

TEST_F(PaintLayersGraphEvalTest, edge_parity_over_the_levels)
{
  expect_mesh_map_parity(*this,
                         "Edge",
                         MA_PAINT_LAYER_GENERATOR_EDGE,
                         add_curvature_atlas(*this->bmain),
                         MA_MESH_MAP_EDGE);
}

/** The global range remap and inversion over a mesh-map kind: the CPU and the graph have to agree
 * on both the 0.5-neutral balance and the extreme ranges. */
TEST_F(PaintLayersGraphEvalTest, generator_global_balance_contrast_parity)
{
  MaterialPaintLayer *row = add_generator_layer("AO", MA_PAINT_LAYER_GENERATOR_AMBIENT_OCCLUSION);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(
      *this->ma, MA_MESH_MAP_AO, add_curvature_atlas(*this->bmain)));
  const float tolerance = 1e-5f;
  for (const float balance : {0.0f, 0.25f, 0.5f, 0.75f, 1.0f}) {
    SCOPED_TRACE(testing::Message() << "global balance " << balance);
    set_param(*row, PAINT_LAYER_GEN_MESH_MAP_GLOBAL_BALANCE, balance);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  }
  set_param(*row, PAINT_LAYER_GEN_MESH_MAP_GLOBAL_BALANCE, 0.5f);
  for (const float contrast : {0.0f, 0.5f, 1.0f}) {
    SCOPED_TRACE(testing::Message() << "global contrast " << contrast);
    set_param(*row, PAINT_LAYER_GEN_MESH_MAP_GLOBAL_CONTRAST, contrast);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  }
}

TEST_F(PaintLayersGraphEvalTest, generator_global_invert_parity)
{
  MaterialPaintLayer *row = add_generator_layer("AO", MA_PAINT_LAYER_GENERATOR_AMBIENT_OCCLUSION);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(
      *this->ma, MA_MESH_MAP_AO, add_curvature_atlas(*this->bmain)));
  const float tolerance = 1e-5f;
  set_param_int(*row, PAINT_LAYER_GEN_MESH_MAP_GLOBAL_INVERT, 1);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  set_param_int(*row, PAINT_LAYER_GEN_MESH_MAP_GLOBAL_INVERT, 0);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
}

/** The same global tail on a procedural kind: the 9-tap blur shifts the pattern coordinate before
 * placement, so a non-zero blur has to match the CPU factor there too. */
TEST_F(PaintLayersGraphEvalTest, generator_global_blur_parity_on_a_procedural_kind)
{
  MaterialPaintLayer *row = add_generator_layer("Noise", MA_PAINT_LAYER_GENERATOR_NOISE);
  ASSERT_NE(row, nullptr);
  const float tolerance = 1e-5f;
  set_param(*row, PAINT_LAYER_GEN_NOISE_GLOBAL_BLUR, 0.5f);
  set_param(*row, PAINT_LAYER_GEN_NOISE_GLOBAL_BALANCE, 0.75f);
  set_param(*row, PAINT_LAYER_GEN_NOISE_GLOBAL_CONTRAST, 0.5f);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  set_param_int(*row, PAINT_LAYER_GEN_NOISE_GLOBAL_INVERT, 1);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
}

/* -------------------------------------------------------------------- */
/** \name Object Random
 *
 * The pattern of the objects: the baked Object ID atlas, its per-object colours averaged to the
 * greys the row lays. The map is a vector one, so the copy carries three channels and the graph
 * means the RGB of its read -- the one arithmetic the CPU's copy and the graph share.
 * \{ */

TEST_F(PaintLayersGraphEvalTest, object_random_parity_over_the_levels)
{
  expect_mesh_map_parity(*this,
                         "Object Random",
                         MA_PAINT_LAYER_GENERATOR_OBJECT_RANDOM,
                         add_object_id_atlas(*this->bmain),
                         MA_MESH_MAP_ID_OBJECT);
}

TEST_F(PaintLayersGraphEvalTest, thickness_parity_over_the_levels)
{
  expect_mesh_map_parity(*this,
                         "Thickness",
                         MA_PAINT_LAYER_GENERATOR_THICKNESS,
                         add_curvature_atlas(*this->bmain),
                         MA_MESH_MAP_THICKNESS);
}

TEST_F(PaintLayersGraphEvalTest, uv_border_parity_over_the_levels)
{
  expect_mesh_map_parity(*this,
                         "UV Border",
                         MA_PAINT_LAYER_GENERATOR_UV_BORDER,
                         add_curvature_atlas(*this->bmain),
                         MA_MESH_MAP_UV_BORDER);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Facing
 *
 * The pattern of the normals: the baked World Space Normal atlas decoded from its packed storage
 * and dotted with the row's direction, the alignment's falloff, then the levels. The atlas is a
 * vector one, so a read that takes only its red would not be the dot the CPU makes.
 * \{ */

TEST_F(PaintLayersGraphEvalTest, facing_parity_over_the_direction_and_the_levels)
{
  /* The row first: its Add creates the bake maps, and a generated atlas written before that setup
   * can be regenerated from its blank colour. */
  MaterialPaintLayer *row = add_generator_layer("Facing", MA_PAINT_LAYER_GENERATOR_FACING);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma,
                                           MA_MESH_MAP_NORMAL_WORLD,
                                           add_world_normal_atlas(*this->bmain)));
  const float tolerance = 1e-5f;
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);

  const struct {
    const char *what;
    int param;
    float value;
  } vectors[] = {
      {"align full", PAINT_LAYER_GEN_FACING_ALIGN, 1.0f},
      {"align narrow", PAINT_LAYER_GEN_FACING_ALIGN, 0.05f},
      {"brightness full", PAINT_LAYER_GEN_FACING_BRIGHTNESS, 1.0f},
      {"brightness low", PAINT_LAYER_GEN_FACING_BRIGHTNESS, -1.0f},
      {"contrast flat", PAINT_LAYER_GEN_FACING_CONTRAST, 0.0f},
      {"contrast hard", PAINT_LAYER_GEN_FACING_CONTRAST, 4.0f},
      /* The direction leaning away: the dot narrows, the falloff reshapes what is left. */
      {"direction tilted", PAINT_LAYER_GEN_FACING_DIR_X, 0.4f},
      {"direction down", PAINT_LAYER_GEN_FACING_DIR_Z, -1.0f},
      {"scale half", PAINT_LAYER_GEN_SCALE, 0.5f},
  };
  for (const auto &vector : vectors) {
    SCOPED_TRACE(vector.what);
    set_param(*row, vector.param, vector.value);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  }
  set_param_int(*row, PAINT_LAYER_GEN_FACING_INVERT, 1);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  set_param_int(*row, PAINT_LAYER_GEN_FACING_INVERT, 0);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
}

TEST_F(PaintLayersGraphEvalTest, facing_without_a_bake_lays_nothing)
{
  MaterialPaintLayer *row = add_generator_layer("Facing", MA_PAINT_LAYER_GENERATOR_FACING);
  ASSERT_NE(row, nullptr);
  Vector<PaintMaterialCompositeImageLayer> layers;
  /* The only row lays nothing without its bake, so the channel has no participating row at all:
   * the describe answers false with no layer, the contract the mesh-map rows share. */
  EXPECT_FALSE(BKE_paint_layers_composite_image_layers(*this->ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR,
                                                       layers));
  EXPECT_TRUE(layers.is_empty());
}

/* -------------------------------------------------------------------- */
/** \name Position
 *
 * The one generator that reads no atlas: the placed coordinate's own axis component walked from
 * the range's start to its end, then the levels. The fixture's flat grid maps its object XY to
 * its UV, so the X and the Y axes carry the walk and the Z reads its zero.
 * \{ */

TEST_F(PaintLayersGraphEvalTest, position_parity_over_the_axes_and_the_range)
{
  MaterialPaintLayer *row = add_generator_layer("Position", MA_PAINT_LAYER_GENERATOR_POSITION);
  ASSERT_NE(row, nullptr);
  const float tolerance = 1e-6f;
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);

  const struct {
    const char *what;
    int param;
    float value;
  } vectors[] = {
      {"axis X", PAINT_LAYER_GEN_POSITION_AXIS, float(PAINT_LAYER_GEN_POSITION_AXIS_X)},
      {"axis Y", PAINT_LAYER_GEN_POSITION_AXIS, float(PAINT_LAYER_GEN_POSITION_AXIS_Y)},
      {"axis Z", PAINT_LAYER_GEN_POSITION_AXIS, float(PAINT_LAYER_GEN_POSITION_AXIS_Z)},
      {"narrow window", PAINT_LAYER_GEN_POSITION_START, 0.25f},
      {"window moved", PAINT_LAYER_GEN_POSITION_END, 0.75f},
      {"reversed span", PAINT_LAYER_GEN_POSITION_START, 2.0f},
      {"degenerate span", PAINT_LAYER_GEN_POSITION_END, 2.0f},
      {"brightness full", PAINT_LAYER_GEN_POSITION_BRIGHTNESS, 1.0f},
      {"contrast hard", PAINT_LAYER_GEN_POSITION_CONTRAST, 4.0f},
      {"scale half", PAINT_LAYER_GEN_SCALE, 0.5f},
      {"offset", PAINT_LAYER_GEN_OFFSET_X, 0.25f},
  };
  for (const auto &vector : vectors) {
    SCOPED_TRACE(vector.what);
    /* The axis is an Enum, stored as an int: the float setter refuses it. */
    if (paint_layer_kind_param_type(*row, vector.param) == PaintLayerKindParamType::Enum) {
      set_param_int(*row, vector.param, int(vector.value));
    }
    else {
      set_param(*row, vector.param, vector.value);
    }
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  }
  set_param_int(*row, PAINT_LAYER_GEN_POSITION_INVERT, 1);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  set_param_int(*row, PAINT_LAYER_GEN_POSITION_INVERT, 0);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  set_param_int(*row, PAINT_LAYER_GEN_SEED, 1234);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
}

TEST_F(PaintLayersGraphEvalTest, position_object_space_parity)
{
  MaterialPaintLayer *row = add_generator_layer("Position", MA_PAINT_LAYER_GENERATOR_POSITION);
  ASSERT_NE(row, nullptr);
  set_param_int(*row, PAINT_LAYER_GEN_SPACE, PAINT_LAYER_GEN_SPACE_OBJECT);
  /* The approximate preview reads the texel UV for the Object space too, which is the object XY
   * of the fixture's flat grid -- the walk the graph's Object output gives at the same texel. */
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  set_param(*row, PAINT_LAYER_GEN_POSITION_START, 0.25f);
  set_param(*row, PAINT_LAYER_GEN_POSITION_END, 0.75f);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
}

TEST_F(PaintLayersGraphEvalTest, dirt_parity_over_the_noise_and_the_levels)
{
  MaterialPaintLayer *row = add_generator_layer("Dirt", MA_PAINT_LAYER_GENERATOR_DIRT);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma,
                                           MA_MESH_MAP_AO,
                                           add_curvature_atlas(*this->bmain)));
  const float tolerance = 1e-5f;
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);

  const struct {
    const char *what;
    int param;
    float value;
  } vectors[] = {
      {"noise scale coarse", PAINT_LAYER_GEN_DIRT_NOISE_SCALE, 0.5f},
      {"noise scale fine", PAINT_LAYER_GEN_DIRT_NOISE_SCALE, 20.0f},
      {"noise detail flat", PAINT_LAYER_GEN_DIRT_NOISE_DETAIL, 0.0f},
      {"noise detail rich", PAINT_LAYER_GEN_DIRT_NOISE_DETAIL, 15.0f},
      {"noise roughness flat", PAINT_LAYER_GEN_DIRT_NOISE_ROUGHNESS, 0.0f},
      {"noise distortion", PAINT_LAYER_GEN_DIRT_NOISE_DISTORTION, 4.0f},
      {"noise rotation", PAINT_LAYER_GEN_DIRT_NOISE_ROTATION, 90.0f},
      {"noise offset x", PAINT_LAYER_GEN_DIRT_NOISE_OFFSET_X, 0.25f},
      {"noise offset y", PAINT_LAYER_GEN_DIRT_NOISE_OFFSET_Y, -0.35f},
      {"threshold open", PAINT_LAYER_GEN_DIRT_THRESHOLD, 0.0f},
      {"threshold closed", PAINT_LAYER_GEN_DIRT_THRESHOLD, 0.9f},
      {"soften wide", PAINT_LAYER_GEN_DIRT_SOFTEN, 1.0f},
      {"soften knife", PAINT_LAYER_GEN_DIRT_SOFTEN, 0.001f},
      {"brightness full", PAINT_LAYER_GEN_DIRT_BRIGHTNESS, 1.0f},
      {"contrast hard", PAINT_LAYER_GEN_DIRT_CONTRAST, 4.0f},
      {"scale half", PAINT_LAYER_GEN_SCALE, 0.5f},
  };
  for (const auto &vector : vectors) {
    SCOPED_TRACE(vector.what);
    set_param(*row, vector.param, vector.value);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  }
  set_param_int(*row, PAINT_LAYER_GEN_DIRT_INVERT, 1);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  set_param_int(*row, PAINT_LAYER_GEN_DIRT_INVERT, 0);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  for (const int seed : {0, 17, 10000}) {
    SCOPED_TRACE(testing::Message() << "noise seed " << seed);
    set_param_int(*row, PAINT_LAYER_GEN_DIRT_NOISE_SEED, seed);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  }
}

/**
 * The compound noise's own transform: the raw UV scaled, turned, moved and seeded, with the generic
 * Placement ignored on both sides. The atlas is the ramp the fixture bakes, so a placement that
 * moved the read would move the cavity; the noise sliders must move the mask without the placement
 * doing so.
 */
TEST_F(PaintLayersGraphEvalTest, dirt_noise_transform_is_its_own_and_placement_is_ignored)
{
  MaterialPaintLayer *row = add_generator_layer("Dirt", MA_PAINT_LAYER_GENERATOR_DIRT);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma,
                                           MA_MESH_MAP_AO,
                                           add_curvature_atlas(*this->bmain)));
  const float tolerance = 1e-5f;
  /* A live grunge window at every texel, so a moved noise shows up in the factor. */
  set_param(*row, PAINT_LAYER_GEN_DIRT_THRESHOLD, 0.0f);
  set_param(*row, PAINT_LAYER_GEN_DIRT_SOFTEN, 1.0f);
  set_param(*row, PAINT_LAYER_GEN_DIRT_CONTRAST, 1.0f);
  set_param(*row, PAINT_LAYER_GEN_DIRT_BRIGHTNESS, 0.0f);

  const auto sample_all = [&](float out[kParityTexelsNum][4]) {
    for (const int t : IndexRange(kParityTexelsNum)) {
      EXPECT_TRUE(sample_cpu_factor(
          *this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, kParityTexels[t][0], kParityTexels[t][1],
          out[t]));
    }
  };
  const auto moved = [&](const float a[kParityTexelsNum][4],
                         const float b[kParityTexelsNum][4]) {
    for (const int t : IndexRange(kParityTexelsNum)) {
      for (const int c : IndexRange(3)) {
        if (fabsf(a[t][c] - b[t][c]) > 1e-6f) {
          return true;
        }
      }
    }
    return false;
  };

  float baseline[kParityTexelsNum][4];
  sample_all(baseline);

  /* The generic Placement is dead for this kind: a turn, a stretch, a move and a seed leave the
   * atlas read (UV) and the noise where they were. */
  const struct {
    int param;
    bool integer;
    float value;
  } placement[] = {
      {PAINT_LAYER_GEN_SCALE, false, 0.25f},
      {PAINT_LAYER_GEN_SCALE_Y, false, 2.5f},
      {PAINT_LAYER_GEN_ROTATION, false, 135.0f},
      {PAINT_LAYER_GEN_OFFSET_X, false, 0.3f},
      {PAINT_LAYER_GEN_OFFSET_Y, false, -0.4f},
      {PAINT_LAYER_GEN_SEED, true, 4321.0f},
  };
  for (const auto &entry : placement) {
    if (entry.integer) {
      set_param_int(*row, entry.param, int(entry.value));
    }
    else {
      set_param(*row, entry.param, entry.value);
    }
    float after[kParityTexelsNum][4];
    sample_all(after);
    EXPECT_FALSE(moved(baseline, after))
        << "a Placement edit moved the atlas read or the noise at index " << entry.param;
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  }

  /* The noise's own parameters do move the mask. */
  const struct {
    const char *what;
    int param;
    bool integer;
    float value;
  } noise[] = {
      {"noise rotation", PAINT_LAYER_GEN_DIRT_NOISE_ROTATION, false, 37.0f},
      {"noise offset x", PAINT_LAYER_GEN_DIRT_NOISE_OFFSET_X, false, 0.31f},
      {"noise offset y", PAINT_LAYER_GEN_DIRT_NOISE_OFFSET_Y, false, -0.27f},
      {"noise seed", PAINT_LAYER_GEN_DIRT_NOISE_SEED, true, 23.0f},
  };
  for (const auto &entry : noise) {
    SCOPED_TRACE(entry.what);
    float before[kParityTexelsNum][4];
    sample_all(before);
    if (entry.integer) {
      set_param_int(*row, entry.param, int(entry.value));
    }
    else {
      set_param(*row, entry.param, entry.value);
    }
    float after[kParityTexelsNum][4];
    sample_all(after);
    EXPECT_TRUE(moved(before, after)) << entry.what << " did not move the mask";
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  }
}

TEST_F(PaintLayersGraphEvalTest, edge_wear_parity_over_the_mode_the_noise_and_the_weight)
{
  MaterialPaintLayer *row = add_generator_layer("Edge Wear", MA_PAINT_LAYER_GENERATOR_EDGE_WEAR);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma,
                                           MA_MESH_MAP_CURVATURE,
                                           add_curvature_atlas(*this->bmain)));
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma,
                                           MA_MESH_MAP_AO,
                                           add_curvature_atlas(*this->bmain)));
  const float tolerance = 1e-5f;
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);

  const struct {
    const char *what;
    int param;
    float value;
  } vectors[] = {
      {"noise mix off", PAINT_LAYER_GEN_EDGE_WEAR_NOISE_MIX, 0.0f},
      {"noise mix full", PAINT_LAYER_GEN_EDGE_WEAR_NOISE_MIX, 1.0f},
      {"noise scale fine", PAINT_LAYER_GEN_EDGE_WEAR_NOISE_SCALE, 20.0f},
      {"noise distortion", PAINT_LAYER_GEN_EDGE_WEAR_NOISE_DISTORTION, 4.0f},
      {"noise rotation", PAINT_LAYER_GEN_EDGE_WEAR_NOISE_ROTATION, 90.0f},
      {"noise offset x", PAINT_LAYER_GEN_EDGE_WEAR_NOISE_OFFSET_X, 0.25f},
      {"noise offset y", PAINT_LAYER_GEN_EDGE_WEAR_NOISE_OFFSET_Y, -0.35f},
      {"threshold closed", PAINT_LAYER_GEN_EDGE_WEAR_THRESHOLD, 0.9f},
      {"soften zero", PAINT_LAYER_GEN_EDGE_WEAR_SOFTEN, 0.0f},
      {"ao mix off", PAINT_LAYER_GEN_EDGE_WEAR_AO_MIX, 0.0f},
      {"ao mix full", PAINT_LAYER_GEN_EDGE_WEAR_AO_MIX, 1.0f},
      {"brightness low", PAINT_LAYER_GEN_EDGE_WEAR_BRIGHTNESS, -1.0f},
      {"contrast hard", PAINT_LAYER_GEN_EDGE_WEAR_CONTRAST, 4.0f},
  };
  for (const auto &vector : vectors) {
    SCOPED_TRACE(vector.what);
    set_param(*row, vector.param, vector.value);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  }
  /* The mode is an Enum the row stores as an int: the typed setter is the one the UI uses. */
  for (const int mode : {int(PAINT_LAYER_GEN_CURVATURE_MODE_CAVITIES),
                         int(PAINT_LAYER_GEN_CURVATURE_MODE_DUAL),
                         int(PAINT_LAYER_GEN_CURVATURE_MODE_UNPROCESSED),
                         int(PAINT_LAYER_GEN_CURVATURE_MODE_EDGES)})
  {
    SCOPED_TRACE(testing::Message() << "mode " << mode);
    set_param_int(*row, PAINT_LAYER_GEN_EDGE_WEAR_MODE, mode);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  }
  set_param_int(*row, PAINT_LAYER_GEN_EDGE_WEAR_INVERT, 1);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  set_param_int(*row, PAINT_LAYER_GEN_EDGE_WEAR_INVERT, 0);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  for (const int seed : {0, 17, 10000}) {
    SCOPED_TRACE(testing::Message() << "noise seed " << seed);
    set_param_int(*row, PAINT_LAYER_GEN_EDGE_WEAR_NOISE_SEED, seed);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  }
}

TEST_F(PaintLayersGraphEvalTest, dust_parity_over_the_direction_and_the_noise)
{
  MaterialPaintLayer *row = add_generator_layer("Dust", MA_PAINT_LAYER_GENERATOR_DUST);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma,
                                           MA_MESH_MAP_NORMAL_WORLD,
                                           add_world_normal_atlas(*this->bmain)));
  const float tolerance = 1e-5f;
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);

  const struct {
    const char *what;
    int param;
    float value;
  } vectors[] = {
      {"align full", PAINT_LAYER_GEN_DUST_ALIGN, 1.0f},
      {"align narrow", PAINT_LAYER_GEN_DUST_ALIGN, 0.05f},
      {"align zero", PAINT_LAYER_GEN_DUST_ALIGN, 0.0f},
      {"direction tilted", PAINT_LAYER_GEN_DUST_DIR_X, 0.4f},
      {"direction down", PAINT_LAYER_GEN_DUST_DIR_Z, -1.0f},
      {"noise mix off", PAINT_LAYER_GEN_DUST_NOISE_MIX, 0.0f},
      {"noise mix full", PAINT_LAYER_GEN_DUST_NOISE_MIX, 1.0f},
      {"noise scale fine", PAINT_LAYER_GEN_DUST_NOISE_SCALE, 20.0f},
      {"noise detail rich", PAINT_LAYER_GEN_DUST_NOISE_DETAIL, 15.0f},
      {"noise rotation", PAINT_LAYER_GEN_DUST_NOISE_ROTATION, 90.0f},
      {"noise offset x", PAINT_LAYER_GEN_DUST_NOISE_OFFSET_X, 0.25f},
      {"noise offset y", PAINT_LAYER_GEN_DUST_NOISE_OFFSET_Y, -0.35f},
      {"threshold open", PAINT_LAYER_GEN_DUST_THRESHOLD, 0.0f},
      {"soften knife", PAINT_LAYER_GEN_DUST_SOFTEN, 0.001f},
      {"soften zero", PAINT_LAYER_GEN_DUST_SOFTEN, 0.0f},
      {"contrast hard", PAINT_LAYER_GEN_DUST_CONTRAST, 4.0f},
      {"brightness full", PAINT_LAYER_GEN_DUST_BRIGHTNESS, 1.0f},
  };
  for (const auto &vector : vectors) {
    SCOPED_TRACE(vector.what);
    set_param(*row, vector.param, vector.value);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  }
  set_param_int(*row, PAINT_LAYER_GEN_DUST_INVERT, 1);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  set_param_int(*row, PAINT_LAYER_GEN_DUST_INVERT, 0);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  for (const int seed : {0, 17, 10000}) {
    SCOPED_TRACE(testing::Message() << "noise seed " << seed);
    set_param_int(*row, PAINT_LAYER_GEN_DUST_NOISE_SEED, seed);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  }
}

TEST_F(PaintLayersGraphEvalTest, dirt_without_a_bake_lays_nothing)
{
  MaterialPaintLayer *row = add_generator_layer("Dirt", MA_PAINT_LAYER_GENERATOR_DIRT);
  ASSERT_NE(row, nullptr);
  Vector<PaintMaterialCompositeImageLayer> layers;
  /* The only row lays nothing without its bake, so the channel has no participating row at all:
   * the describe answers false with no layer, the contract the mesh-map rows share. */
  EXPECT_FALSE(BKE_paint_layers_composite_image_layers(*this->ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR,
                                                       layers));
  EXPECT_TRUE(layers.is_empty());
}

TEST_F(PaintLayersGraphEvalTest, magic_parity_over_the_depth_and_the_distortion)
{
  MaterialPaintLayer *row = add_generator_layer("Magic", MA_PAINT_LAYER_GENERATOR_MAGIC);
  ASSERT_NE(row, nullptr);
  /* The pyramid is the library's own body both sides call, the placement the chain both apply:
   * the parity is exact down to the float rounding of the same statements. */
  const float tolerance = 1e-6f;
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);

  const struct {
    const char *what;
    int param;
    float value;
  } vectors[] = {
      {"depth flat", PAINT_LAYER_GEN_MAGIC_DEPTH, 0.0f},
      {"depth deep", PAINT_LAYER_GEN_MAGIC_DEPTH, 10.0f},
      {"distortion none", PAINT_LAYER_GEN_MAGIC_DISTORTION, 0.0f},
      {"distortion wide", PAINT_LAYER_GEN_MAGIC_DISTORTION, 10.0f},
      {"scale fine", PAINT_LAYER_GEN_SCALE, 0.5f},
      {"scale coarse", PAINT_LAYER_GEN_SCALE, 20.0f},
      {"offset", PAINT_LAYER_GEN_OFFSET_X, 0.25f},
  };
  for (const auto &vector : vectors) {
    SCOPED_TRACE(vector.what);
    /* The depth is an Int parameter of the schema, not a slider. */
    if (vector.param == PAINT_LAYER_GEN_MAGIC_DEPTH) {
      set_param_int(*row, vector.param, int(vector.value));
    }
    else {
      set_param(*row, vector.param, vector.value);
    }
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  }
  set_param_int(*row, PAINT_LAYER_GEN_SEED, 1234);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  set_param_int(*row, PAINT_LAYER_GEN_SPACE, PAINT_LAYER_GEN_SPACE_OBJECT);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
}

/** \} */

/** A 4x4 Non-Color byte atlas of one constant colour, the atlas a known-value read wants. */
static Image *add_flat_byte_atlas(Main &bmain, const char *name, const float fill[4])
{
  const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *image = BKE_image_add_generated(
      &bmain, 4, 4, name, 32, false, IMA_GENTYPE_BLANK, black, false, true, false);
  if (image != nullptr) {
    /* The atlas is read Extend and raw, so it must carry the data role the fixture's raw path
     * keys on. The mark regenerates the generated buffer, hence the write below comes after. */
    PaintLayersGraphEvalTest::make_image_data(image);
    image->alpha_mode = IMA_ALPHA_STRAIGHT;
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
    if (ibuf != nullptr) {
      if (ibuf->byte_data() != nullptr) {
        uchar *pixels = ibuf->byte_data_for_write();
        for (const int64_t i : IndexRange(int64_t(4) * 4)) {
          for (const int c : IndexRange(4)) {
            pixels[i * 4 + c] = uchar(clamp_f(fill[c], 0.0f, 1.0f) * 255.0f + 0.5f);
          }
        }
      }
      BKE_image_release_ibuf(image, ibuf, lock);
    }
  }
  return image;
}

TEST_F(PaintLayersGraphEvalTest, facing_diagonal_direction_decodes_the_normal)
{
  /* The packed (1,1,1) unit normal: 0.5 n + 0.5 a component rounds to the byte 201, so the read
   * carries 201/255 and the decode walks it back to just under the unit diagonal. A read that
   * takes the packed colour for the vector dots 0.789 with the direction and lands far off the
   * answer -- which is what the value below holds the decode to. */
  const float packed_normal[4] = {201.0f / 255.0f, 201.0f / 255.0f, 201.0f / 255.0f, 1.0f};
  MaterialPaintLayer *row = add_generator_layer("Facing", MA_PAINT_LAYER_GENERATOR_FACING);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(
      *this->ma,
      MA_MESH_MAP_NORMAL_WORLD,
      add_flat_byte_atlas(*this->bmain, "DiagonalNormal", packed_normal)));
  set_param(*row, PAINT_LAYER_GEN_FACING_DIR_X, 1.0f);
  set_param(*row, PAINT_LAYER_GEN_FACING_DIR_Y, 1.0f);
  set_param(*row, PAINT_LAYER_GEN_FACING_DIR_Z, 1.0f);
  set_param(*row, PAINT_LAYER_GEN_FACING_ALIGN, 1.0f);

  /* The alignment of one reads the dot as it is and the levels' defaults leave it alone: the
   * factor is the dot of the decoded diagonal with the normalized one, within the byte's own
   * rounding and the normalize's. */
  const float decoded = 2.0f * (201.0f / 255.0f) - 1.0f;
  const float expected = decoded * 3.0f / sqrtf(3.0f);
  Vector<PaintMaterialCompositeImageLayer> layers;
  ASSERT_TRUE(BKE_paint_layers_composite_image_layers(
      *this->ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, layers));
  ASSERT_FALSE(layers.is_empty());
  ASSERT_TRUE(layers[0].gradient.enabled);
  float rgba[4];
  ASSERT_TRUE(BKE_paint_material_generator_sample(layers[0].gradient, 1, 1, 4, 4, rgba));
  EXPECT_NEAR(rgba[0], expected, 1e-4f) << "the packed colour dotted as it is would read "
                                        << (201.0f / 255.0f * 3.0f / sqrtf(3.0f));
  EXPECT_NEAR(rgba[1], rgba[0], 1e-5f);
  EXPECT_NEAR(rgba[2], rgba[0], 1e-5f);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, 1e-5f);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name The three roles and the kind switch
 *
 * The same pattern as a correction and as a mask item, and the switch that turns one kind into
 * another without disturbing the role. The composite contract is the mask item's coverage laid by
 * the item's blend and opacity, which the gradient's mask tests already fixed; here a Checker
 * correction and a Noise mask item over one painted row are the check, against the graph.
 * \{ */

TEST_F(PaintLayersGraphEvalTest, generator_as_correction_and_mask_item)
{
  Image *image = add_solid_image("Map", 255, 255, 255, 255);
  make_image_data(image);
  MaterialPaintLayer *painted = add_layer("Row", image, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  ASSERT_NE(painted, nullptr);

  /* The correction: a Checker laid over the row's colour. The CPU lays its ramp at the checker's
   * factor over the row's colour by the correction's opacity; the graph wires the same three
   * nodes. One texel is enough: the checkerboard is exactly 0 or 1 there, whichever side of the
   * cell border the placement falls. */
  MaterialPaintLayer *correction = BKE_paint_layers_correction_add(
      *ma, painted, "Checker Correction", MA_PAINT_LAYER_SOURCE_GENERATOR);
  ASSERT_NE(correction, nullptr);
  ASSERT_TRUE(BKE_paint_layers_generator_kind_set(*ma,
                                                 *correction,
                                                 MA_PAINT_LAYER_GENERATOR_CHECKER));

  Vector<PaintMaterialCompositeImageLayer> layers;
  EXPECT_TRUE(BKE_paint_layers_composite_image_layers(*ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, layers));
  ASSERT_EQ(layers.size(), 1);
  bool found = false;
  RGBA cpu;
  for (const PaintMaterialCompositeCorrection &c : layers[0].content_corrections) {
    if (!c.gradient.enabled) {
      continue;
    }
    float rgba[4];
    ASSERT_TRUE(BKE_paint_material_generator_sample(c.gradient, 1, 1, 4, 4, rgba));
    cpu = {rgba[0], rgba[1], rgba[2], rgba[3]};
    found = true;
  }
  ASSERT_TRUE(found);
  const RGBA graph = graph_pixel(PAINT_MATERIAL_CHANNEL_BASE_COLOR, 1, 1);
  /* The painted map is white, so the composite reads the checker directly: white laid at the
   * correction's factor. */
  EXPECT_NEAR(graph.r, cpu.r, 1e-6f);
  EXPECT_NEAR(graph.g, cpu.g, 1e-6f);
  EXPECT_NEAR(graph.b, cpu.b, 1e-6f);

  /* The correction leaves, so the mask item below covers the white row itself. */
  ASSERT_TRUE(BKE_paint_layers_correction_remove(*ma, correction));

  /* A mask item lays over the base mask, which the row has to own first (opaque, so the item
   * alone decides the coverage). */
  ASSERT_NE(BKE_paint_layers_mask_add(*ma, painted, 1.0f), nullptr);

  /* The mask item: the same generator as the row's mask coverage. */
  MaterialPaintLayer *item = BKE_paint_layers_mask_item_add(
      *ma, painted, MA_PAINT_LAYER_SOURCE_GENERATOR, "Noise Mask");
  ASSERT_NE(item, nullptr);
  ASSERT_TRUE(BKE_paint_layers_generator_kind_set(*ma, *item, MA_PAINT_LAYER_GENERATOR_NOISE));
  set_param(*item, PAINT_LAYER_GEN_NOISE_DETAIL, 4.0f);

  Vector<PaintMaterialCompositeImageLayer> mask_layers;
  EXPECT_TRUE(BKE_paint_layers_composite_image_layers(*ma,
                                                      PAINT_MATERIAL_CHANNEL_BASE_COLOR,
                                                      mask_layers));
  ASSERT_EQ(mask_layers.size(), 1);
  found = false;
  for (const PaintMaterialCompositeMaskItem &mask_item : mask_layers[0].mask_items) {
    if (!mask_item.gradient.enabled) {
      continue;
    }
    float rgba[4];
    ASSERT_TRUE(BKE_paint_material_generator_sample(mask_item.gradient, 1, 1, 4, 4, rgba));
    /* The item's grey is the coverage the white row is laid by: the composite reads the same grey
     * and lays the same white over what is below by it, so the lerp of the bottom and the row's
     * white is the answer both give. */
    float bottom[4];
    BKE_paint_layers_channel_bottom_color(PAINT_MATERIAL_CHANNEL_BASE_COLOR, bottom);
    const float coverage = rgba[0];
    const RGBA graph = graph_pixel(PAINT_MATERIAL_CHANNEL_BASE_COLOR, 1, 1);
    EXPECT_NEAR(graph.r, bottom[0] + (1.0f - bottom[0]) * coverage, 1e-6f)
        << "the mask item's grey covers the white row";
    EXPECT_NEAR(graph.g, bottom[1] + (1.0f - bottom[1]) * coverage, 1e-6f);
    EXPECT_NEAR(graph.b, bottom[2] + (1.0f - bottom[2]) * coverage, 1e-6f);
    found = true;
  }
  ASSERT_TRUE(found);
}

TEST_F(PaintLayersGraphEvalTest, kind_switch_keeps_the_row_and_changes_the_pattern)
{
  MaterialPaintLayer *row = add_generator_layer("Pattern", MA_PAINT_LAYER_GENERATOR_CHECKER);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_remove(*ma, row, PAINT_MATERIAL_CHANNEL_BASE_COLOR));
  ASSERT_NE(BKE_paint_layers_channel_add(*ma, row, PAINT_MATERIAL_CHANNEL_ROUGHNESS), nullptr);

  /* The switch keeps the row's identity and its record: only the pattern and its parameters
   * change. */
  ASSERT_TRUE(
      BKE_paint_layers_generator_kind_set(*ma, *row, MA_PAINT_LAYER_GENERATOR_BRICK));
  EXPECT_EQ(row->source, MA_PAINT_LAYER_SOURCE_GENERATOR);
  EXPECT_EQ(row->kind_subtype, MA_PAINT_LAYER_GENERATOR_BRICK);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_ROUGHNESS);

  ASSERT_TRUE(
      BKE_paint_layers_generator_kind_set(*ma, *row, MA_PAINT_LAYER_GENERATOR_GRUNGE));
  EXPECT_EQ(row->kind_subtype, MA_PAINT_LAYER_GENERATOR_GRUNGE);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_ROUGHNESS);

  /* A refused switch leaves the row alone: a kind this build does not know, and a second pass
   * with the same kind. */
  EXPECT_FALSE(BKE_paint_layers_generator_kind_set(*ma,
                                                  *row,
                                                  eMaterialPaintLayerGenerator(99)));
  EXPECT_EQ(row->kind_subtype, MA_PAINT_LAYER_GENERATOR_GRUNGE);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name The bake anchors
 *
 * The space decides what a generator's bake can be cached as: a UV row is one map for every object
 * of the material, an Object or Generated row is one per object. The predicates are what the bake,
 * the planner and the preview read, so the table walks the kinds and the spaces once.
 * \{ */

TEST_F(PaintLayersGraphEvalTest, bake_anchor_predicates_follow_the_space)
{
  for (const eMaterialPaintLayerGenerator generator :
       {MA_PAINT_LAYER_GENERATOR_NOISE,
        MA_PAINT_LAYER_GENERATOR_VORONOI,
        MA_PAINT_LAYER_GENERATOR_CHECKER,
        MA_PAINT_LAYER_GENERATOR_BRICK,
        MA_PAINT_LAYER_GENERATOR_WAVE,
        MA_PAINT_LAYER_GENERATOR_SCRATCHES,
        MA_PAINT_LAYER_GENERATOR_WEAVE,
        MA_PAINT_LAYER_GENERATOR_GRUNGE})
  {
    SCOPED_TRACE(testing::Message() << "generator " << int(generator));
    MaterialPaintLayer *row = add_generator_layer("Pattern", generator);
    ASSERT_NE(row, nullptr);

    EXPECT_TRUE(BKE_paint_layers_generator_supported(*row));
    EXPECT_TRUE(BKE_paint_layers_generator_is_bakeable(*row));
    EXPECT_TRUE(BKE_paint_layers_generator_subtree_is_bakeable(*row));
    /* A fresh row reads the UV: one map for every object. */
    EXPECT_TRUE(BKE_paint_layers_generator_is_shared_bakeable(*row));
    EXPECT_TRUE(BKE_paint_layers_generator_subtree_is_shared_bakeable(*row));

    set_param_int(*row, PAINT_LAYER_GEN_SPACE, PAINT_LAYER_GEN_SPACE_OBJECT);
    EXPECT_FALSE(BKE_paint_layers_generator_is_shared_bakeable(*row));
    EXPECT_FALSE(BKE_paint_layers_generator_subtree_is_shared_bakeable(*row));
    EXPECT_TRUE(BKE_paint_layers_generator_is_bakeable(*row));

    set_param_int(*row, PAINT_LAYER_GEN_SPACE, PAINT_LAYER_GEN_SPACE_GENERATED);
    EXPECT_FALSE(BKE_paint_layers_generator_is_shared_bakeable(*row));
    /* The Generated space reads the orco grid, which the surface of a bake has to carry. */
    EXPECT_TRUE(BKE_paint_layers_generator_subtree_holds_generated(*row));

    set_param_int(*row, PAINT_LAYER_GEN_SPACE, PAINT_LAYER_GEN_SPACE_UV);
    EXPECT_TRUE(BKE_paint_layers_generator_is_shared_bakeable(*row));
    EXPECT_FALSE(BKE_paint_layers_generator_subtree_holds_generated(*row));
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Registry, kind schema and RNA parity
 *
 * The Generator picker's list (`rna_material.cc`) is a static table the makesrna binary compiles,
 * so it cannot be generated from the registry at compile time. The test holds the three lists
 * together instead, one item per subtype: every registry entry carries the subtype, the
 * identifier and the name the RNA enum spells, and the kind schema whose parameters the row's
 * properties read. A generator registered on one side only -- or spelled differently in two --
 * fails here before it can disagree at runtime.
 * \{ */

TEST(generator_registry, matches_the_kind_schemas_and_the_rna_enum)
{
  /* The RNA enum's items, in its own order: the subtype the DNA stores, the identifier and the
   * name the picker shows. */
  static const struct RnaItem {
    int16_t subtype;
    const char *identifier;
    const char *name;
  } rna_items[] = {
      {MA_PAINT_LAYER_GENERATOR_GRADIENT, "GRADIENT", "Gradient"},
      {MA_PAINT_LAYER_GENERATOR_NOISE, "NOISE", "Noise"},
      {MA_PAINT_LAYER_GENERATOR_VORONOI, "VORONOI", "Voronoi"},
      {MA_PAINT_LAYER_GENERATOR_CHECKER, "CHECKER", "Checker"},
      {MA_PAINT_LAYER_GENERATOR_BRICK, "BRICK", "Brick"},
      {MA_PAINT_LAYER_GENERATOR_WAVE, "WAVE", "Wave"},
      {MA_PAINT_LAYER_GENERATOR_SCRATCHES, "SCRATCHES", "Scratches"},
      {MA_PAINT_LAYER_GENERATOR_WEAVE, "WEAVE", "Weave"},
      {MA_PAINT_LAYER_GENERATOR_GRUNGE, "GRUNGE", "Grunge"},
      {MA_PAINT_LAYER_GENERATOR_NODE_GROUP, "NODE_GROUP", "Node Group"},
      {MA_PAINT_LAYER_GENERATOR_CURVATURE, "CURVATURE", "Curvature"},
      {MA_PAINT_LAYER_GENERATOR_AMBIENT_OCCLUSION, "AMBIENT_OCCLUSION", "Ambient Occlusion"},
      {MA_PAINT_LAYER_GENERATOR_EDGE, "EDGE", "Edge"},
      {MA_PAINT_LAYER_GENERATOR_OBJECT_RANDOM, "OBJECT_RANDOM", "Object Random"},
      {MA_PAINT_LAYER_GENERATOR_FACING, "FACING", "Facing"},
      {MA_PAINT_LAYER_GENERATOR_POSITION, "POSITION", "Position"},
      {MA_PAINT_LAYER_GENERATOR_THICKNESS, "THICKNESS", "Thickness"},
      {MA_PAINT_LAYER_GENERATOR_UV_BORDER, "UV_BORDER", "UV Border"},
      {MA_PAINT_LAYER_GENERATOR_DIRT, "DIRT", "Dirt"},
      {MA_PAINT_LAYER_GENERATOR_EDGE_WEAR, "EDGE_WEAR", "Edge Wear"},
      {MA_PAINT_LAYER_GENERATOR_DUST, "DUST", "Dust"},
      {MA_PAINT_LAYER_GENERATOR_MAGIC, "MAGIC", "Magic"},
  };

  const Span<const PaintLayerGeneratorInfo> generators = BKE_paint_layers_generator_all();
  ASSERT_EQ(generators.size(), ARRAY_SIZE(rna_items));

  for (const int i : generators.index_range()) {
    const PaintLayerGeneratorInfo &info = generators[i];
    EXPECT_EQ(info.subtype, rna_items[i].subtype) << "entry " << i;
    EXPECT_STREQ(info.identifier, rna_items[i].identifier) << "entry " << i;
    EXPECT_STREQ(info.name, rna_items[i].name) << "entry " << i;

    /* Every entry has the kind schema its parameters are read through, spelled the same and
     * carrying the generating flag the row's participation rides on. */
    const PaintLayerKindInfo *schema = paint_layer_kind_find(MA_PAINT_LAYER_SOURCE_GENERATOR,
                                                            info.subtype);
    ASSERT_NE(schema, nullptr) << "generator " << info.name;
    EXPECT_STREQ(schema->name, info.name) << "generator " << info.name;
    EXPECT_TRUE((schema->flags & PAINT_LAYER_KIND_GENERATES) != 0) << "generator " << info.name;
  }
}

/**
 * Every row of the mesh-map generators' spec table answers for a kind this build really knows:
 * the kind schema its parameters read through, and the registry entry whose CPU factor and GPU
 * emission carry the pattern -- the two halves a generator registers at once. The vector flag is
 * held to the bake's own scalar classification, the other side of the parity the atlas channel
 * counts live on.
 */
TEST(generator_registry, mesh_map_specs_have_the_schema_and_the_registry_entry)
{
  for (const MeshMapGeneratorSpec &spec : paint_layer_mesh_map_generator_specs()) {
    const PaintLayerKindInfo *schema = paint_layer_kind_find(MA_PAINT_LAYER_SOURCE_GENERATOR,
                                                            int16_t(spec.kind));
    ASSERT_NE(schema, nullptr) << "spec kind " << spec.kind;
    const PaintLayerGeneratorInfo *info = BKE_paint_layers_generator_find(int16_t(spec.kind));
    ASSERT_NE(info, nullptr) << "spec kind " << spec.kind;
    EXPECT_NE(info->cpu_factor, nullptr) << "spec kind " << spec.kind;
    EXPECT_NE(info->gpu_emit, nullptr) << "spec kind " << spec.kind;

    /* The maps name slots the bake knows, and the vector flag agrees with what the bake writes:
     * a scalar atlas' R is the whole value, so its copy carries one channel. */
    ASSERT_GE(spec.primary_map, 0) << "spec kind " << spec.kind;
    ASSERT_LT(spec.primary_map, MA_MESH_MAP_TYPE_NUM) << "spec kind " << spec.kind;
    EXPECT_LT(spec.secondary_map, MA_MESH_MAP_TYPE_NUM) << "spec kind " << spec.kind;
    EXPECT_EQ(spec.vector_primary, !BKE_mesh_maps_bake_type_scalar(spec.primary_map))
        << "spec kind " << spec.kind;
    /* The atlas-type helpers the GPU emissions read answer the same table. */
    EXPECT_EQ(paint_layer_generator_mesh_map_atlas_type(spec.kind), spec.primary_map)
        << "spec kind " << spec.kind;
    EXPECT_EQ(paint_layer_generator_mesh_map_atlas_type_secondary(spec.kind), spec.secondary_map)
        << "spec kind " << spec.kind;
  }
}

/**
 * The Curvature reads the world-space normals beside its baked curvature. The normal atlas is a
 * vector map -- three channels rather than one -- which the CPU side asks
 * #paint_layer_mesh_map_is_scalar for when it sizes the copy the factor samples, so a scalar
 * classification here would drop the atlas to its red channel.
 */
TEST(generator_registry, curvature_reads_the_world_normal_atlas_beside_its_curvature)
{
  EXPECT_EQ(paint_layer_generator_mesh_map_atlas_type(MA_PAINT_LAYER_GENERATOR_CURVATURE),
            MA_MESH_MAP_CURVATURE);
  EXPECT_EQ(paint_layer_generator_mesh_map_atlas_type_secondary(MA_PAINT_LAYER_GENERATOR_CURVATURE),
            MA_MESH_MAP_NORMAL_WORLD);
  EXPECT_FALSE(paint_layer_mesh_map_is_scalar(MA_MESH_MAP_NORMAL_WORLD));
}

/** The copy of the secondary atlas a described Curvature carries holds the normal map's RGB. */
TEST_F(PaintLayersGraphEvalTest, curvature_secondary_normal_atlas_copies_three_channels)
{
  MaterialPaintLayer *row = add_generator_layer("Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE);
  ASSERT_NE(row, nullptr);
  /* The secondary atlas is copied only for a row whose micro detail reads it: without the
   * intensity the describe skips the tile, so the test turns the detail on first. */
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_MICRO_INTENSITY, 0.5f);
  /* The primary atlas makes the row lay at all; the normal one rides the secondary slot. */
  Image *curvature = add_solid_float_image("Curvature Atlas", 0.5f, 0.5f, 0.5f, 1.0f);
  Image *normals = add_solid_float_image("World Normals", 0.5f, 0.5f, 1.0f, 1.0f);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*ma, MA_MESH_MAP_CURVATURE, curvature));
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*ma, MA_MESH_MAP_NORMAL_WORLD, normals));
  expect_atlas_kept(curvature, 1, 1, 0.5f);

  Vector<PaintMaterialCompositeImageLayer> layers;
  ASSERT_TRUE(
      BKE_paint_layers_composite_image_layers(*ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, layers));
  ASSERT_FALSE(layers.is_empty());
  const PaintMaterialMeshMapAtlasRef &secondary = layers[0].gradient.mesh_map_atlas_secondary;
  ASSERT_NE(secondary.atlas, nullptr) << "the secondary normal atlas was not copied";
  EXPECT_EQ(secondary.atlas->channels_num, 3);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name The generator in the mask
 *
 * A mesh-map generator in the mask stack lays only once its bake stands: until then the item
 * passes and the mask keeps the shape of the items around it, and the bake appearing is topology
 * -- the group rebuilds and the item joins. The CPU describe leaves the same item out at every
 * step, so both sides read the mask the same way. The rows are Paint rows over solid maps, so the
 * CPU raster is the cheap 4x4 the fixture evaluates and every expectation has an arithmetic form.
 * \{ */

/** A generator mask item of \a kind over \a owner, the way the Outliner's Generator Mask menu adds
 * one: a mask item with the generator source whose kind is set through the one entry the RNA and
 * the operators share. */
static MaterialPaintLayer *add_generator_mask_item(Material &ma,
                                                   MaterialPaintLayer &owner,
                                                   const char *name,
                                                   const eMaterialPaintLayerGenerator kind)
{
  MaterialPaintLayer *item = BKE_paint_layers_mask_item_add(
      ma, &owner, MA_PAINT_LAYER_SOURCE_GENERATOR, name);
  if (item != nullptr) {
    EXPECT_TRUE(BKE_paint_layers_generator_kind_set(ma, *item, kind));
    EXPECT_EQ(int(item->kind_subtype), int(kind));
  }
  return item;
}

TEST_F(PaintLayersGraphEvalTest, generator_mask_item_without_a_bake_keeps_the_mask)
{
  const uchar map_grey[4] = {200, 40, 10, 255};
  MaterialPaintLayer *row = add_layer("Owner", add_image("OwnerMap", 4, map_grey));
  ASSERT_NE(row, nullptr);
  /* The unmasked row: the reference every masked read below is held against. */
  const RGBA unmasked = graph_pixel(PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  float bottom[4];
  BKE_paint_layers_channel_bottom_color(PAINT_MATERIAL_CHANNEL_BASE_COLOR, bottom);

  /* A half base under an unbaked Curvature correction: the item lays nothing, so the mask reads
   * as the base alone -- the row stays at half coverage rather than losing the mask (which drew
   * the row unmasked) or discarding the build. */
  ASSERT_NE(BKE_paint_layers_mask_add(*ma, row, 0.5f), nullptr);
  ASSERT_NE(add_generator_mask_item(
                *ma, *row, "Mask Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE),
            nullptr);

  const RGBA masked = graph_pixel(PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  const RGBA cpu = cpu_pixel(PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  /* CPU and GPU agree: both describe the stack as the base alone. */
  EXPECT_NEAR(masked.r, cpu.r, 2e-3f);
  EXPECT_NEAR(masked.g, cpu.g, 2e-3f);
  EXPECT_NEAR(masked.b, cpu.b, 2e-3f);
  /* The mask holds: the base's half coverage, not the unmasked row. */
  EXPECT_NEAR(masked.r, bottom[0] + (unmasked.r - bottom[0]) * 0.5f, 2e-3f);
  EXPECT_NEAR(masked.g, bottom[1] + (unmasked.g - bottom[1]) * 0.5f, 2e-3f);
  EXPECT_NEAR(masked.b, bottom[2] + (unmasked.b - bottom[2]) * 0.5f, 2e-3f);

  /* The items beside the skipped one still work: a Fill correction over it moves the mask off the
   * base's half, and the two sides still agree. */
  MaterialPaintLayer *fill = BKE_paint_layers_mask_item_add(
      *ma, row, MA_PAINT_LAYER_SOURCE_CONSTANT, "Mask Fill");
  ASSERT_NE(fill, nullptr);
  const float fill_grey[4] = {0.25f, 0.25f, 0.25f, 1.0f};
  EXPECT_TRUE(BKE_paint_layers_set_fill_color(*ma, fill, fill_grey));
  const RGBA stacked = graph_pixel(PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  const RGBA stacked_cpu = cpu_pixel(PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  EXPECT_NEAR(stacked.r, stacked_cpu.r, 2e-3f);
  EXPECT_NEAR(stacked.g, stacked_cpu.g, 2e-3f);
  EXPECT_NEAR(stacked.b, stacked_cpu.b, 2e-3f);
  EXPECT_FALSE(fabsf(stacked.r - masked.r) < 1e-3f && fabsf(stacked.g - masked.g) < 1e-3f)
      << "the Fill correction beside the skipped item lays nothing";
}

TEST_F(PaintLayersGraphEvalTest, generator_mask_item_joins_when_the_bake_stands)
{
  const uchar map_grey[4] = {200, 40, 10, 255};
  MaterialPaintLayer *row = add_layer("Owner", add_image("OwnerMap", 4, map_grey));
  ASSERT_NE(row, nullptr);
  ASSERT_NE(BKE_paint_layers_mask_add(*ma, row, 0.5f), nullptr);
  ASSERT_NE(add_generator_mask_item(
                *ma, *row, "Mask Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE),
            nullptr);

  /* The row's group is a function of the topology hash: an unbaked generator mask item hashes one
   * shape, and the bake's arrival has to move it, or the group would stay as it was. */
  const auto row_hash = [&]() {
    const paint_layers::PaintLayerFormMap forms = paint_layers::paint_layers_form_map(*ma);
    return paint_layers::paint_layers_layer_topology_hash(
        *ma, *row, paint_layers::paint_layers_wired_channels(*ma), forms);
  };
  const uint64_t before = row_hash();
  const RGBA without_bake = graph_pixel(PAINT_MATERIAL_CHANNEL_BASE_COLOR);

  Image *atlas = add_curvature_atlas(*this->bmain);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma, MA_MESH_MAP_CURVATURE, atlas));
  expect_atlas_kept(atlas, 1, 1, 9.0f / 25.0f);
  EXPECT_NE(row_hash(), before);

  /* The item joins: the grey it reads multiplies the base's half, so the mask moved -- and both
   * sides read the laid item the same way. */
  const RGBA with_bake = graph_pixel(PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  const RGBA with_bake_cpu = cpu_pixel(PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  EXPECT_NEAR(with_bake.r, with_bake_cpu.r, 2e-3f);
  EXPECT_NEAR(with_bake.g, with_bake_cpu.g, 2e-3f);
  EXPECT_NEAR(with_bake.b, with_bake_cpu.b, 2e-3f);
  EXPECT_FALSE(fabsf(with_bake.r - without_bake.r) < 1e-3f &&
               fabsf(with_bake.g - without_bake.g) < 1e-3f)
      << "the laid Curvature item changed no pixel of the mask";
}

TEST_F(PaintLayersGraphEvalTest, generator_kind_is_refused_on_the_mask_base)
{
  const uchar map_grey[4] = {200, 40, 10, 255};
  MaterialPaintLayer *row = add_layer("Owner", add_image("OwnerMap", 4, map_grey));
  ASSERT_NE(row, nullptr);
  MaterialPaintLayer *base = BKE_paint_layers_mask_add(*ma, row, 0.5f);
  ASSERT_NE(base, nullptr);
  EXPECT_EQ(base->source, MA_PAINT_LAYER_SOURCE_CONSTANT);

  /* The base mask owns no kind of its own: both entries the RNA and the operators share refuse
   * it, so a scripted assignment cannot leave the CPU describing a mask the graph never builds. */
  EXPECT_FALSE(
      BKE_paint_layers_generator_kind_set(*ma, *base, MA_PAINT_LAYER_GENERATOR_CURVATURE));
  EXPECT_EQ(int(base->kind_subtype), 0);
  EXPECT_FALSE(BKE_paint_layers_set_source(*ma, base, MA_PAINT_LAYER_SOURCE_GENERATOR));
  EXPECT_EQ(base->source, MA_PAINT_LAYER_SOURCE_CONSTANT);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name The placement flag
 *
 * The UI hides the Placement section for the generators that read the mesh directly -- a baked
 * atlas at the mesh's UV or a coordinate of the surface. The bit is presentation only, but it is
 * held to exactly the eight kinds here so a renamed or added entry cannot silently move the panel.
 * \{ */

TEST(PaintLayersGeneratorRegistry, no_placement_marks_exactly_the_eleven_mesh_generators)
{
  const char *const no_placement[] = {
      "CURVATURE",
      "AMBIENT_OCCLUSION",
      "EDGE",
      "OBJECT_RANDOM",
      "FACING",
      "POSITION",
      "THICKNESS",
      "UV_BORDER",
      "DIRT",
      "EDGE_WEAR",
      "DUST",
  };
  const char *const with_placement[] = {"NOISE", "MAGIC"};

  for (const char *identifier : no_placement) {
    bool found = false;
    for (const PaintLayerGeneratorInfo &info : BKE_paint_layers_generator_all()) {
      if (STREQ(info.identifier, identifier)) {
        found = true;
        EXPECT_NE(info.flags & PAINT_LAYER_GENERATOR_NO_PLACEMENT, 0) << identifier;
      }
    }
    EXPECT_TRUE(found) << "the registry has no generator " << identifier;
  }
  for (const char *identifier : with_placement) {
    bool found = false;
    for (const PaintLayerGeneratorInfo &info : BKE_paint_layers_generator_all()) {
      if (STREQ(info.identifier, identifier)) {
        found = true;
        EXPECT_EQ(info.flags & PAINT_LAYER_GENERATOR_NO_PLACEMENT, 0) << identifier;
      }
    }
    EXPECT_TRUE(found) << "the registry has no generator " << identifier;
  }

  /* Exactly the eleven: a new generator must say which side of the flag it lands on, and the two
   * near neighbours that keep placement are held above. */
  int flagged = 0;
  for (const PaintLayerGeneratorInfo &info : BKE_paint_layers_generator_all()) {
    if (info.flags & PAINT_LAYER_GENERATOR_NO_PLACEMENT) {
      flagged++;
    }
  }
  EXPECT_EQ(flagged, 11);
}

/** \} */

}  // namespace blender::bke::tests
