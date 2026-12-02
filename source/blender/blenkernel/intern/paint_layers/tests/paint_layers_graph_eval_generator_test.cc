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

/** The value an atlas (or one of its levels) holds at a reference texel, read the way the
 * generator samples it: the Extend bilinear of the texel's own UV. */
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

/**
 * A \a size-square Non-Color byte world-normal atlas with a real gradient over both axes: R grows
 * with x and G with y, B and A stay full. The micro detail reads central differences of the taps
 * around a texel, so a constant colour reads as flat whatever the radius; a gradient moves the
 * value as the Global Blur widens the radius.
 */
static Image *add_normal_gradient_atlas(Main &bmain, const int size)
{
  const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *image = BKE_image_add_generated(
      &bmain, size, size, "WorldNormals", 32, false, IMA_GENTYPE_BLANK, black, false, true, false);
  if (image == nullptr) {
    return nullptr;
  }
  PaintLayersGraphEvalTest::make_image_data(image);
  image->alpha_mode = IMA_ALPHA_STRAIGHT;
  void *lock = nullptr;
  ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
  if (ibuf != nullptr) {
    uchar *pixels = ibuf->byte_data_for_write();
    if (pixels != nullptr) {
      const int span = (size > 1) ? size - 1 : 1;
      for (const int y : IndexRange(size)) {
        for (const int x : IndexRange(size)) {
          uchar *p = pixels + (int64_t(y) * size + x) * 4;
          p[0] = uchar((float(x) / float(span)) * 255.0f);
          p[1] = uchar((float(y) / float(span)) * 255.0f);
          p[2] = 255;
          p[3] = 255;
        }
      }
    }
    BKE_image_mark_dirty(image, ibuf);
    BKE_image_release_ibuf(image, ibuf, lock);
  }
  return image;
}

/** A 4x4 Non-Color float atlas of distinct per-texel values; defined below the Curvature tests. */
static Image *add_float_atlas(Main &bmain, const char *name, const float fill[4]);

/**
 * A \a size-square Non-Color byte atlas whose red is a smooth diagonal ramp. Unlike the 4x4 atlas
 * the smaller tests read, this one really shrinks level from level, so the bands and the blur read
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

/** A \a size-square Non-Color float normal atlas holding only the base UDIM tile: the partly baked
 * UDIM the missing-tile rule is about. */
static Image *add_single_tile_normal_atlas(Main &bmain, const int size)
{
  const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *image = BKE_image_add_generated(&bmain,
                                         size,
                                         size,
                                         "SingleTileNormals",
                                         32,
                                         true,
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
  ImageUser iuser;
  BKE_imageuser_default(&iuser);
  iuser.tile = PAINT_TILE_NUMBER_BASE;
  void *lock = nullptr;
  ImBuf *ibuf = BKE_image_acquire_ibuf(image, &iuser, &lock);
  if (ibuf != nullptr) {
    float *pixels = ibuf->float_data_for_write();
    if (pixels != nullptr) {
      for (const int64_t i : IndexRange(int64_t(size) * size)) {
        pixels[i * 4 + 0] = 0.6f;
        pixels[i * 4 + 1] = 0.4f;
        pixels[i * 4 + 2] = 1.0f;
        pixels[i * 4 + 3] = 1.0f;
      }
    }
    BKE_image_release_ibuf(image, ibuf, lock);
  }
  return image;
}

TEST_F(PaintLayersGraphEvalTest, curvature_parity_over_the_modes_and_the_levels)
{
  Image *atlas = add_curvature_atlas(*this->bmain);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma, MA_MESH_MAP_CURVATURE, atlas));

  MaterialPaintLayer *row = add_generator_layer("Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE);
  ASSERT_NE(row, nullptr);
  /* The bilinear taps and their sums are the one place the sides may drift: the graph filters the
   * image's own bytes, the CPU the copy of them, so a texel of rounding is the tolerance. */
  const float tolerance = 1e-5f;

  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  const struct {
    const char *what;
    int param;
    float value;
  } vectors[] = {
      {"cavities", PAINT_LAYER_GEN_CURVATURE_MODE, float(PAINT_LAYER_GEN_CURVATURE_MODE_CAVITIES)},
      {"dual", PAINT_LAYER_GEN_CURVATURE_MODE, float(PAINT_LAYER_GEN_CURVATURE_MODE_DUAL)},
      {"unprocessed",
       PAINT_LAYER_GEN_CURVATURE_MODE,
       float(PAINT_LAYER_GEN_CURVATURE_MODE_UNPROCESSED)},
      {"edges again",
       PAINT_LAYER_GEN_CURVATURE_MODE,
       float(PAINT_LAYER_GEN_CURVATURE_MODE_EDGES)},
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

  /* The new sliders are read on their own: the placement and the levels tail go back to their
   * defaults first, so the clamped tail cannot hide a disagreement. */
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_BRIGHTNESS, 0.0f);
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_CONTRAST, 1.0f);
  set_param(*row, PAINT_LAYER_GEN_SCALE, 1.0f);
  set_param(*row, PAINT_LAYER_GEN_OFFSET_X, 0.0f);

  /* Micro reads the world normals beside the curvature: the vector atlas is in place before the
   * loop, the radius wide enough that the central differences move the value. */
  const float normals_fill[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  Image *normals = add_float_atlas(*this->bmain, "WorldNormals", normals_fill);
  ASSERT_NE(normals, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma, MA_MESH_MAP_NORMAL_WORLD, normals));
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_MICRO_RADIUS, 0.25f);
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_MICRO_SCALE, 1.0f);

  /* Every new slider, one at a time over the defaults: each band weight at zero and at twice its
   * default, the blur and the balance half way, and the micro details on. */
  const auto reset_new_params = [&]() {
    for (const int index : {PAINT_LAYER_GEN_CURVATURE_SHARP,
                            PAINT_LAYER_GEN_CURVATURE_FINE,
                            PAINT_LAYER_GEN_CURVATURE_SOFT,
                            PAINT_LAYER_GEN_CURVATURE_MEDIUM,
                            PAINT_LAYER_GEN_CURVATURE_LARGE,
                            PAINT_LAYER_GEN_CURVATURE_BIG,
                            PAINT_LAYER_GEN_CURVATURE_HUGE}) {
      set_param(*row, index, 1.0f);
    }
    set_param(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR, 0.0f);
    set_param(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE, 0.0f);
    set_param(*row, PAINT_LAYER_GEN_CURVATURE_MICRO_INTENSITY, 0.0f);
  };
  const struct {
    const char *what;
    int param;
    float value;
  } new_vectors[] = {
      {"sharp 0", PAINT_LAYER_GEN_CURVATURE_SHARP, 0.0f},
      {"sharp 2", PAINT_LAYER_GEN_CURVATURE_SHARP, 2.0f},
      {"fine 0", PAINT_LAYER_GEN_CURVATURE_FINE, 0.0f},
      {"fine 2", PAINT_LAYER_GEN_CURVATURE_FINE, 2.0f},
      {"soft 0", PAINT_LAYER_GEN_CURVATURE_SOFT, 0.0f},
      {"soft 2", PAINT_LAYER_GEN_CURVATURE_SOFT, 2.0f},
      {"medium 0", PAINT_LAYER_GEN_CURVATURE_MEDIUM, 0.0f},
      {"medium 2", PAINT_LAYER_GEN_CURVATURE_MEDIUM, 2.0f},
      {"large 0", PAINT_LAYER_GEN_CURVATURE_LARGE, 0.0f},
      {"large 2", PAINT_LAYER_GEN_CURVATURE_LARGE, 2.0f},
      {"big 0", PAINT_LAYER_GEN_CURVATURE_BIG, 0.0f},
      {"big 2", PAINT_LAYER_GEN_CURVATURE_BIG, 2.0f},
      {"huge 0", PAINT_LAYER_GEN_CURVATURE_HUGE, 0.0f},
      {"huge 2", PAINT_LAYER_GEN_CURVATURE_HUGE, 2.0f},
      {"blur half", PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR, 0.5f},
      {"balance up", PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE, 0.5f},
      {"balance down", PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE, -0.5f},
      {"micro half", PAINT_LAYER_GEN_CURVATURE_MICRO_INTENSITY, 0.5f},
  };
  for (const auto &vector : new_vectors) {
    SCOPED_TRACE(vector.what);
    reset_new_params();
    set_param(*row, vector.param, vector.value);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  }
}

TEST_F(PaintLayersGraphEvalTest, curvature_parity_over_the_bands_and_global_blur)
{
  /* A ladder that really shrinks: the 16x16 atlas makes every level a wider blur than the one
   * before it, so a band weight and the global blur both move the value. */
  Image *atlas = add_curvature_gradient_atlas(*this->bmain, 16);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma, MA_MESH_MAP_CURVATURE, atlas));
  MaterialMeshMapSlot *slot = BKE_mesh_maps_slot_find(*this->ma, MA_MESH_MAP_CURVATURE);
  ASSERT_NE(slot, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*this->bmain, *this->ma, *slot));

  MaterialPaintLayer *row = add_generator_layer("Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE);
  ASSERT_NE(row, nullptr);
  const float tolerance = 1e-5f;
  const int bands[] = {PAINT_LAYER_GEN_CURVATURE_SHARP,
                       PAINT_LAYER_GEN_CURVATURE_FINE,
                       PAINT_LAYER_GEN_CURVATURE_SOFT,
                       PAINT_LAYER_GEN_CURVATURE_MEDIUM,
                       PAINT_LAYER_GEN_CURVATURE_LARGE,
                       PAINT_LAYER_GEN_CURVATURE_BIG,
                       PAINT_LAYER_GEN_CURVATURE_HUGE};
  const float blurs[] = {0.0f, 0.5f, 1.0f};

  /* Every band at one: the telescopes cancel, so the row reads the blurred background alone --
   * L_(blur * levels), the atlas only while the blur is zero. */
  for (const float blur : blurs) {
    SCOPED_TRACE(blur);
    set_param(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR, blur);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  }

  /* Every band at zero: the blurred background alone remains. */
  for (const int index : bands) {
    set_param(*row, index, 0.0f);
  }
  for (const float blur : blurs) {
    SCOPED_TRACE(blur);
    set_param(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR, blur);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  }

  /* One band read twice, the others at one: its telescope is doubled. */
  for (const int index : bands) {
    set_param(*row, index, 1.0f);
  }
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_SHARP, 2.0f);
  for (const float blur : blurs) {
    SCOPED_TRACE(blur);
    set_param(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR, blur);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  }
}

TEST_F(PaintLayersGraphEvalTest, curvature_parity_over_the_global_balance)
{
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(
      *this->ma, MA_MESH_MAP_CURVATURE, add_curvature_atlas(*this->bmain)));
  MaterialPaintLayer *row = add_generator_layer("Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE);
  ASSERT_NE(row, nullptr);
  const float tolerance = 1e-5f;
  for (const float balance : {0.5f, -0.5f}) {
    SCOPED_TRACE(balance);
    set_param(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE, balance);
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);
  }
}

TEST_F(PaintLayersGraphEvalTest, curvature_parity_over_the_micro_details)
{
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(
      *this->ma, MA_MESH_MAP_CURVATURE, add_curvature_atlas(*this->bmain)));
  /* The world normals are a vector map with a real gradient over both axes, so the central
   * differences of the four taps are non-zero and move as the Global Blur widens the radius. */
  Image *normals = add_normal_gradient_atlas(*this->bmain, 16);
  ASSERT_NE(normals, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma, MA_MESH_MAP_NORMAL_WORLD, normals));

  MaterialPaintLayer *row = add_generator_layer("Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE);
  ASSERT_NE(row, nullptr);
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_MICRO_INTENSITY, 0.5f);
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_MICRO_RADIUS, 0.25f);
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_MICRO_SCALE, 1.0f);
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, 1e-5f);

  /* Global Blur widens the taps (`r_eff`), so the CPU and the graph have to grow the radius by the
   * same factor, and the intensity still gates the whole branch at both ends. With every band at
   * zero and no ladder built here, the bands read the atlas at any blur, so whatever moves below is
   * the micro term alone. */
  for (const int index : {PAINT_LAYER_GEN_CURVATURE_SHARP,
                          PAINT_LAYER_GEN_CURVATURE_FINE,
                          PAINT_LAYER_GEN_CURVATURE_SOFT,
                          PAINT_LAYER_GEN_CURVATURE_MEDIUM,
                          PAINT_LAYER_GEN_CURVATURE_LARGE,
                          PAINT_LAYER_GEN_CURVATURE_BIG,
                          PAINT_LAYER_GEN_CURVATURE_HUGE}) {
    set_param(*row, index, 0.0f);
  }
  const float narrow_radius = 0.05f;
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_MICRO_RADIUS, narrow_radius);
  float narrow = 0.0f;
  for (const float blur : {0.0f, 1.0f}) {
    for (const float intensity : {0.0f, 1.0f}) {
      SCOPED_TRACE(::testing::Message() << "blur " << blur << " intensity " << intensity);
      set_param(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR, blur);
      set_param(*row, PAINT_LAYER_GEN_CURVATURE_MICRO_INTENSITY, intensity);
      expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, 1e-5f);
      if (intensity == 1.0f) {
        float rgba[4];
        ASSERT_TRUE(sample_cpu_factor(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, 2, 2, rgba));
        if (blur == 0.0f) {
          narrow = rgba[0];
        }
        else {
          /* A full blur multiplies the radius by 1 + levels, so the micro term must move. */
          EXPECT_GT(fabsf(rgba[0] - narrow), 1e-4f);
        }
      }
    }
  }
}

/**
 * The CPU copy names its tile and the graph picks one by the UV's integer part: the two have to
 * read the same raster for every tile, level zero and the ladder alike.
 */
TEST_F(PaintLayersGraphEvalTest, curvature_parity_over_a_second_udim_tile)
{
  Image *atlas = add_two_tile_curvature_atlas(*this->bmain, 16);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma, MA_MESH_MAP_CURVATURE, atlas));
  MaterialMeshMapSlot *slot = BKE_mesh_maps_slot_find(*this->ma, MA_MESH_MAP_CURVATURE);
  ASSERT_NE(slot, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*this->bmain, *this->ma, *slot));

  MaterialPaintLayer *row = add_generator_layer("Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE);
  ASSERT_NE(row, nullptr);
  /* A blur and two bands off make the ladder's own tile matter, not only level zero. */
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR, 0.5f);
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_SHARP, 0.0f);
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_FINE, 0.0f);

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
  this->uv_offset_x = 0.0f;
}

/**
 * A normal atlas that holds the base tile only: the graph's missing-tile sentinel has no central
 * difference, so the micro branch blends the neutral half. The CPU must do the same instead of
 * dropping the micro detail when its copy of the tile is empty.
 */
TEST_F(PaintLayersGraphEvalTest, curvature_missing_normal_tile_blends_the_neutral_half)
{
  Image *atlas = add_two_tile_curvature_atlas(*this->bmain, 16);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma, MA_MESH_MAP_CURVATURE, atlas));
  Image *normals = add_single_tile_normal_atlas(*this->bmain, 4);
  ASSERT_NE(normals, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma, MA_MESH_MAP_NORMAL_WORLD, normals));

  MaterialPaintLayer *row = add_generator_layer("Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE);
  ASSERT_NE(row, nullptr);
  set_param_int(*row,
                PAINT_LAYER_GEN_CURVATURE_MODE,
                int(PAINT_LAYER_GEN_CURVATURE_MODE_UNPROCESSED));
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_MICRO_INTENSITY, 0.5f);
  /* Narrow enough that every tap stays in the second tile, which has no normal bake. */
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_MICRO_RADIUS, 0.1f);
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_MICRO_SCALE, 1.0f);

  this->uv_offset_x = 1.0f;
  Vector<PaintMaterialCompositeImageLayer> layers;
  ASSERT_TRUE(BKE_paint_layers_composite_image_layers(*this->ma,
                                                      PAINT_MATERIAL_CHANNEL_BASE_COLOR,
                                                      layers,
                                                      false,
                                                      nullptr,
                                                      nullptr,
                                                      PAINT_TILE_NUMBER_BASE + 1));
  ASSERT_FALSE(layers.is_empty());
  ASSERT_TRUE(layers[0].gradient.enabled);
  const PaintMaterialCompositeGradient generator = layers[0].gradient;
  /* The same row with the micro detail off: the raw curvature the neutral half is blended over. */
  PaintMaterialCompositeGradient plain = generator;
  plain.params[PAINT_LAYER_GEN_CURVATURE_MICRO_INTENSITY] = 0.0f;

  for (const int t : IndexRange(kParityTexelsNum)) {
    const int x = kParityTexels[t][0];
    const int y = kParityTexels[t][1];
    float with_micro[4];
    float without_micro[4];
    ASSERT_TRUE(BKE_paint_material_generator_sample(generator, x, y, 4, 4, with_micro));
    ASSERT_TRUE(BKE_paint_material_generator_sample(plain, x, y, 4, 4, without_micro));
    EXPECT_NEAR(with_micro[0], without_micro[0] + (0.5f - without_micro[0]) * 0.5f, 1e-5f)
        << "texel " << x << "," << y;
    const RGBA graph = graph_pixel(PAINT_MATERIAL_CHANNEL_BASE_COLOR, x, y);
    EXPECT_NEAR(graph.r, with_micro[0], 1e-5f) << "texel " << x << "," << y;
    EXPECT_NEAR(graph.g, with_micro[1], 1e-5f) << "texel " << x << "," << y;
    EXPECT_NEAR(graph.b, with_micro[2], 1e-5f) << "texel " << x << "," << y;
  }
  this->uv_offset_x = 0.0f;
}

TEST_F(PaintLayersGraphEvalTest, curvature_defaults_match_the_bake)
{
  /* A ladder that really shrinks, so the defaults are checked with bands and levels present and
   * not only on the atlas alone. */
  Image *atlas = add_curvature_gradient_atlas(*this->bmain, 16);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma, MA_MESH_MAP_CURVATURE, atlas));

  MaterialPaintLayer *row = add_generator_layer("Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE);
  ASSERT_NE(row, nullptr);
  ASSERT_FLOAT_EQ(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_SHARP), 1.0f);
  ASSERT_FLOAT_EQ(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR), 0.0f);
  ASSERT_FLOAT_EQ(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE), 0.0f);
  ASSERT_FLOAT_EQ(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_MICRO_INTENSITY),
                  0.0f);

  const int mode = int(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_MODE));
  const float brightness = paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_BRIGHTNESS);
  const float contrast = paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_CONTRAST);
  const bool invert = paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_INVERT) != 0.0f;

  const auto check = [&](const char *what) {
    SCOPED_TRACE(what);
    for (const int t : IndexRange(kParityTexelsNum)) {
      const int x = kParityTexels[t][0];
      const int y = kParityTexels[t][1];
      /* All the weights at one make the telescopes add back up to the atlas, so the CPU factor
       * the row reads is exactly the baked Curvature value through the one shared tail. */
      const float expected = paint_layer_generator_curvature_apply(
          atlas_texel_value(atlas, x, y), mode, brightness, contrast, invert);
      float rgba[4];
      ASSERT_TRUE(sample_cpu_factor(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, x, y, rgba));
      EXPECT_NEAR(rgba[0], expected, 1e-5f) << "texel " << x << "," << y;
    }
    /* And the graph lays the same number the CPU does. */
    expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, 1e-5f);
  };

  /* No ladder yet: every level reads the atlas, which is the same value. */
  check("without levels");

  MaterialMeshMapSlot *slot = BKE_mesh_maps_slot_find(*this->ma, MA_MESH_MAP_CURVATURE);
  ASSERT_NE(slot, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*this->bmain, *this->ma, *slot));
  check("with levels");
}

TEST_F(PaintLayersGraphEvalTest,
       curvature_all_band_weights_zero_and_full_blur_lay_the_last_level)
{
  Image *atlas = add_curvature_gradient_atlas(*this->bmain, 16);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma, MA_MESH_MAP_CURVATURE, atlas));
  MaterialMeshMapSlot *slot = BKE_mesh_maps_slot_find(*this->ma, MA_MESH_MAP_CURVATURE);
  ASSERT_NE(slot, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*this->bmain, *this->ma, *slot));

  MaterialPaintLayer *row = add_generator_layer("Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE);
  ASSERT_NE(row, nullptr);
  for (const int index : {PAINT_LAYER_GEN_CURVATURE_SHARP,
                          PAINT_LAYER_GEN_CURVATURE_FINE,
                          PAINT_LAYER_GEN_CURVATURE_SOFT,
                          PAINT_LAYER_GEN_CURVATURE_MEDIUM,
                          PAINT_LAYER_GEN_CURVATURE_LARGE,
                          PAINT_LAYER_GEN_CURVATURE_BIG,
                          PAINT_LAYER_GEN_CURVATURE_HUGE}) {
    set_param(*row, index, 0.0f);
  }
  set_param(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR, 1.0f);
  /* Unprocessed reads the level itself, so the comparison below is the level's value and not its
   * side through a mode. */
  set_param_int(*row,
                PAINT_LAYER_GEN_CURVATURE_MODE,
                int(PAINT_LAYER_GEN_CURVATURE_MODE_UNPROCESSED));

  Image *smoothest = BKE_mesh_maps_curvature_level_image(*slot, PAINT_LAYERS_CURVATURE_LEVELS_NUM);
  ASSERT_NE(smoothest, nullptr);
  for (const int t : IndexRange(kParityTexelsNum)) {
    const int x = kParityTexels[t][0];
    const int y = kParityTexels[t][1];
    float rgba[4];
    ASSERT_TRUE(sample_cpu_factor(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, x, y, rgba));
    /* No band and a full blur: the background at the end of the ladder is all that is left. */
    EXPECT_TRUE(std::isfinite(rgba[0])) << "texel " << x << "," << y;
    EXPECT_NEAR(rgba[0], atlas_texel_value(smoothest, x, y), 1e-5f) << "texel " << x << "," << y;
  }
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, 1e-5f);
}

TEST_F(PaintLayersGraphEvalTest, curvature_levels_presence_changes_the_topology_hash)
{
  Image *atlas = add_curvature_gradient_atlas(*this->bmain, 16);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*this->ma, MA_MESH_MAP_CURVATURE, atlas));
  MaterialPaintLayer *row = add_generator_layer("Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE);
  ASSERT_NE(row, nullptr);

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
                          PAINT_LAYER_GEN_CURVATURE_MICRO_INTENSITY,
                          PAINT_LAYER_GEN_CURVATURE_MICRO_RADIUS,
                          PAINT_LAYER_GEN_CURVATURE_MICRO_SCALE}) {
    EXPECT_TRUE(paint_layer_generator_param_is_value(*row, index));
  }
  /* The band weights sit at one, so a row reads the unblurred atlas until edited. */
  EXPECT_FLOAT_EQ(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_SHARP), 1.0f);
  EXPECT_FLOAT_EQ(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_HUGE), 1.0f);
  EXPECT_FLOAT_EQ(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR), 0.0f);
  EXPECT_FLOAT_EQ(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE), 0.0f);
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
  /* The bake writes its atlases float, so the float read -- the copy's stride, the sampler and
   * the node's own read -- is its own check beside the byte one the other tests make. */
  const float grey[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(
      *this->ma, MA_MESH_MAP_CURVATURE, add_float_atlas(*this->bmain, "FloatCurvature", grey)));
  MaterialPaintLayer *row = add_generator_layer("Curvature", MA_PAINT_LAYER_GENERATOR_CURVATURE);
  ASSERT_NE(row, nullptr);
  const float tolerance = 1e-5f;
  expect_parity(*this, PAINT_MATERIAL_CHANNEL_BASE_COLOR, tolerance);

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

}  // namespace blender::bke::tests
