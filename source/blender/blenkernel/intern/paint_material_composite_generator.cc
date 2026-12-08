/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * The procedural generator as the CPU composite reads it: the per-texel sample of a generator's
 * payload, the pattern factors the generator table names, the count of the payloads an evaluation
 * lays, and the hash that moves the composite cache when one of them changes. The factor goes
 * through the generator table (#BKE_paint_layers_generator_find), so the composite never re-derives
 * one; the GPU counterpart of the sample is the emission in
 * `paint_layers_generate_build_generator.cc`.
 */

#include "BKE_paint_material_composite.hh"

#include "BKE_colorband.hh"
#include "BKE_image.hh"
#include "BKE_main.hh"
#include "BKE_mesh_maps.hh"
#include "BKE_paint_layers_generator.hh"
#include "BKE_paint_layers_generator_registry.hh"
#include "BKE_paint_layers_gradient.hh"

#include "BLI_array.hh"
#include "BLI_hash.hh"
#include "BLI_index_range.hh"
#include "BLI_math_base.h"
#include "BLI_math_base.hh"
#include "BLI_math_vector.h"
#include "BLI_math_vector.hh"
#include "BLI_noise.hh"
#include "BLI_procedural_texture.hh"
#include "BLI_span.hh"
#include "BLI_task.hh"
#include "BLI_utildefines.h"
#include "BLI_vector.hh"

#include "DNA_image_types.h"
#include "DNA_material_types.h"
#include "DNA_node_types.h"

#include "IMB_imbuf_types.hh"

#include "paint_layers/paint_layers_generator_registry_intern.hh"
#include "paint_layers/paint_layers_intern.hh"
#include "paint_layers/paint_layers_kind.hh"
#include "paint_layers/paint_layers_runtime_intern.hh"
#include "paint_material_composite_internal.hh"

#include <algorithm>
#include <array>
#include <mutex>

namespace blender {

/* -------------------------------------------------------------------- */
/** \name Procedural generator factors
 *
 * The factor a generator gives at a placed coordinate, and the colour it lays where no ramp could
 * express it. Each is the shader node's own multi-function body called through the same
 * #BLI_noise.hh and #BLI_procedural_texture.hh functions, with the node's own clamps; the
 * generated tree puts the same node in the same place, so the composite and the render cannot
 * fall out of step. A formula written here that the node does not have would break exactly that,
 * which is why the Checker, Brick and Wave bodies live in `BLI_procedural_texture.hh` and the
 * node files call them too. \{ */

/** A generator item's parameters, spelled short for the readers below. */
using GeneratorParams = std::array<float, PAINT_MATERIAL_COMPOSITE_GENERATOR_PARAM_MAX>;

/**
 * Whether the generator samples two-dimensionally: a UV row's coordinate carries the texel's Z,
 * which a node built with `dimensions == 2` ignores. An Object or Generated row reads the whole
 * vector, so the pattern sits in the mesh's volume.
 */
static bool generator_dimension_2d(const int16_t space)
{
  return space == MA_PAINT_LAYER_GRADIENT_SPACE_UV;
}

/**
 * One channel of a mesh-map atlas, bilinearly read at the texel-centre UV with Extend clamping --
 * the way the graph's Image Texture (also Extend) reads the same atlas, and the way
 * #composite_resample_mesh_map spells the mesh maps' read. The channel rides the interleaved
 * buffer, so the read starts at its offset and steps the atlas' own channel count. The bilinear
 * weights and the two reads per axis are the generic sampler's own, spelled out here because the
 * generic one writes every channel of the atlas out -- four floats for an RGBA -- and a single
 * float out parameter would take them all into the caller's stack.
 */
static float mesh_map_atlas_sample(const PaintMaterialMeshMapAtlas &atlas,
                                   const float u,
                                   const float v,
                                   const int channel)
{
  BLI_assert(channel >= 0 && channel < atlas.channels_num);
  BLI_assert(!atlas.channels.is_empty() && atlas.width > 0 && atlas.height > 0);
  const float su = u * float(atlas.width) - 0.5f;
  const float sv = v * float(atlas.height) - 0.5f;
  /* The generic sampler's #wrap_coord under Extend: inside the image the texel itself, past an
   * edge the edge texel, before the first the first. */
  const auto wrap_extend = [](const float x, const int size) {
    if (x >= 0.0f) {
      return (x < float(size)) ? int(x) : size - 1;
    }
    return 0;
  };
  const int x1 = wrap_extend(su, atlas.width);
  const int x2 = wrap_extend(su + 1.0f, atlas.width);
  const int y1 = wrap_extend(sv, atlas.height);
  const int y2 = wrap_extend(sv + 1.0f, atlas.height);
  const int64_t stride = atlas.channels_num;
  const auto texel = [&](const int x, const int y) {
    return atlas.channels.data() + (int64_t(atlas.width) * y + x) * stride + channel;
  };
  const float a = su - std::floor(su);
  const float b = sv - std::floor(sv);
  const float ma_mb = (1.0f - a) * (1.0f - b);
  const float a_mb = a * (1.0f - b);
  const float ma_b = (1.0f - a) * b;
  const float a_b = a * b;
  return ma_mb * texel(x1, y1)[0] + a_mb * texel(x2, y1)[0] + ma_b * texel(x1, y2)[0] +
         a_b * texel(x2, y2)[0];
}

static float generator_factor_noise(const GeneratorParams &params,
                                    const float3 &coordinate,
                                    const bool is_2d)
{
  const float scale = params[PAINT_LAYER_GEN_SCALE];
  const float detail = clamp_f(params[PAINT_LAYER_GEN_NOISE_DETAIL], 0.0f, 15.0f);
  const float roughness = std::max(params[PAINT_LAYER_GEN_NOISE_ROUGHNESS], 0.0f);
  const float lacunarity = params[PAINT_LAYER_GEN_NOISE_LACUNARITY];
  const float offset = params[PAINT_LAYER_GEN_NOISE_OFFSET];
  const float gain = params[PAINT_LAYER_GEN_NOISE_GAIN];
  const float distortion = params[PAINT_LAYER_GEN_NOISE_DISTORTION];
  const int type = int(params[PAINT_LAYER_GEN_NOISE_TYPE]);
  const bool normalize = params[PAINT_LAYER_GEN_NOISE_NORMALIZE] != 0.0f;
  /* The node evaluates the same sum in two and in three dimensions, and only the vector's rank
   * differs: the one call, spelled once, over the placed vector the dimension asks for. */
  const auto eval = [&](const auto &scaled) {
    return noise::perlin_fractal_distorted(
        scaled, detail, roughness, lacunarity, offset, gain, distortion, type, normalize);
  };
  if (is_2d) {
    return eval(float2(coordinate * scale));
  }
  return eval(coordinate * scale);
}

/** The Voronoi node's parameter block at the item's values, filled the way its multi-function
 * fills it per texel: the smoothness halved and clamped, the randomness clamped, the exponent read
 * only under the Minkowski metric. */
static noise::VoronoiParams generator_voronoi_params(const GeneratorParams &params)
{
  noise::VoronoiParams voronoi;
  voronoi.feature = int(params[PAINT_LAYER_GEN_VORONOI_FEATURE]);
  voronoi.metric = int(params[PAINT_LAYER_GEN_VORONOI_DISTANCE]);
  /* The node's own default: a switch of its own would only let the composite and the graph pick
   * different ranges for the distance. */
  voronoi.normalize = false;
  voronoi.scale = params[PAINT_LAYER_GEN_SCALE];
  voronoi.detail = params[PAINT_LAYER_GEN_VORONOI_DETAIL];
  voronoi.roughness = params[PAINT_LAYER_GEN_VORONOI_ROUGHNESS];
  voronoi.lacunarity = params[PAINT_LAYER_GEN_VORONOI_LACUNARITY];
  voronoi.smoothness = (voronoi.feature == SHD_VORONOI_SMOOTH_F1) ?
                           math::clamp(params[PAINT_LAYER_GEN_VORONOI_SMOOTHNESS] / 2.0f,
                                       0.0f,
                                       0.5f) :
                           0.0f;
  voronoi.exponent = (voronoi.metric == SHD_VORONOI_MINKOWSKI) ?
                         params[PAINT_LAYER_GEN_VORONOI_EXPONENT] :
                         0.0f;
  voronoi.randomness = math::clamp(params[PAINT_LAYER_GEN_VORONOI_RANDOMNESS], 0.0f, 1.0f);
  return voronoi;
}

/**
 * The F1/F2/Smooth-F1 answer of the Voronoi pattern at the placed \a coordinate: the output the
 * node's Color and Distance sockets carry, with \a cell_color choosing which of the two the
 * multi-function fills. The one block the factor and the own-colour sample share -- the reach,
 * the F2 scale and the max distance the two branches of the dimension spell out -- so the CPU
 * composite and the colour it lays cannot disagree about it. The Distance-to-Edge and N-Sphere
 * features answer outside this, as the factor's own branches below.
 */
static noise::VoronoiOutput generator_voronoi_eval(const GeneratorParams &params,
                                                   const float3 &coordinate,
                                                   const bool is_2d,
                                                   const bool cell_color)
{
  noise::VoronoiParams voronoi = generator_voronoi_params(params);
  const float3 scaled = coordinate * voronoi.scale;
  const float f2_scale = (voronoi.feature == SHD_VORONOI_F2) ? 2.0f : 1.0f;
  const float reach = 0.5f + 0.5f * voronoi.randomness;
  noise::VoronoiOutput output;
  if (is_2d) {
    voronoi.max_distance = noise::voronoi_distance(float2{0.0f, 0.0f},
                                                   float2(reach, reach),
                                                   voronoi) *
                           f2_scale;
    output = noise::fractal_voronoi_x_fx<float2>(voronoi, float2{scaled.x, scaled.y}, cell_color);
  }
  else {
    voronoi.max_distance = noise::voronoi_distance(float3{0.0f, 0.0f, 0.0f},
                                                   float3(reach, reach, reach),
                                                   voronoi) *
                           f2_scale;
    output = noise::fractal_voronoi_x_fx<float3>(voronoi, scaled, cell_color);
  }
  return output;
}

static float generator_factor_voronoi(const GeneratorParams &params,
                                      const float3 &coordinate,
                                      const bool is_2d)
{
  noise::VoronoiParams voronoi = generator_voronoi_params(params);

  if (voronoi.feature == SHD_VORONOI_N_SPHERE_RADIUS) {
    /* The Radius output is the whole of this feature: the tree wires the same socket. */
    return is_2d ? noise::voronoi_n_sphere_radius(voronoi, float2(coordinate * voronoi.scale)) :
                   noise::voronoi_n_sphere_radius(voronoi, coordinate * voronoi.scale);
  }
  if (voronoi.feature == SHD_VORONOI_DISTANCE_TO_EDGE) {
    voronoi.max_distance = 0.5f + 0.5f * voronoi.randomness;
    const float3 scaled = coordinate * voronoi.scale;
    return is_2d ?
               noise::fractal_voronoi_distance_to_edge<float2>(
                   voronoi, float2{scaled.x, scaled.y}) :
               noise::fractal_voronoi_distance_to_edge<float3>(voronoi, scaled);
  }
  const bool cell_color = int(params[PAINT_LAYER_GEN_VORONOI_OUTPUT]) ==
                          PAINT_LAYER_GEN_VORONOI_OUTPUT_CELL_COLOR;
  const noise::VoronoiOutput output = generator_voronoi_eval(params, coordinate, is_2d, cell_color);
  if (!cell_color) {
    return output.distance;
  }
  /* The cell's colour, read as the RGB to BW node reads it: the factor the ramp of a scalar
   * channel indexes. */
  return clamp_f(0.2126f * output.color.x + 0.7152f * output.color.y + 0.0722f * output.color.z,
                 0.0f,
                 1.0f);
}

/** The cell colour the Voronoi generator lays where a ramp would otherwise index, in straight
 * scene-linear RGBA. False for every other setting, which leaves the ramp's answer to the
 * caller. */
static bool generator_own_color(const GeneratorParams &params,
                                const float3 &coordinate,
                                const bool is_2d,
                                float r_rgba[4])
{
  if (int(params[PAINT_LAYER_GEN_VORONOI_OUTPUT]) != PAINT_LAYER_GEN_VORONOI_OUTPUT_CELL_COLOR) {
    return false;
  }
  noise::VoronoiParams voronoi = generator_voronoi_params(params);
  if (voronoi.feature == SHD_VORONOI_N_SPHERE_RADIUS ||
      voronoi.feature == SHD_VORONOI_DISTANCE_TO_EDGE)
  {
    /* Neither has a Color socket, so the switch cannot be on for them. */
    return false;
  }
  const noise::VoronoiOutput output = generator_voronoi_eval(params, coordinate, is_2d, true);
  r_rgba[0] = output.color.x;
  r_rgba[1] = output.color.y;
  r_rgba[2] = output.color.z;
  r_rgba[3] = 1.0f;
  return true;
}

/** The registry's #PaintLayerGeneratorInfo::own_color for the Voronoi: the same answer under the
 * item's own dimension, which the entry's caller carries in the payload. */
bool paint_layer_generator_voronoi_own_color(const PaintMaterialCompositeGradient &gradient,
                                             const float3 &coordinate,
                                             float r_rgba[4])
{
  return generator_own_color(
      gradient.params, coordinate, generator_dimension_2d(gradient.space), r_rgba);
}

static float generator_factor_checker(const GeneratorParams &params, const float3 &coordinate)
{
  return procedural_checker_factor(coordinate, params[PAINT_LAYER_GEN_SCALE]);
}

static float generator_factor_brick(const GeneratorParams &params, const float3 &coordinate)
{
  /* The node reads its Vector three-dimensionally whatever the size; a UV row leaves Z at zero,
   * which is the same answer the 2D form of every other generator gives. */
  return procedural_brick_factor(coordinate,
                                 params[PAINT_LAYER_GEN_SCALE],
                                 params[PAINT_LAYER_GEN_BRICK_MORTAR_SIZE],
                                 params[PAINT_LAYER_GEN_BRICK_MORTAR_SMOOTH],
                                 params[PAINT_LAYER_GEN_BRICK_BIAS],
                                 params[PAINT_LAYER_GEN_BRICK_WIDTH],
                                 params[PAINT_LAYER_GEN_BRICK_ROW_HEIGHT],
                                 params[PAINT_LAYER_GEN_BRICK_OFFSET],
                                 int(params[PAINT_LAYER_GEN_BRICK_OFFSET_FREQUENCY]),
                                 params[PAINT_LAYER_GEN_BRICK_SQUASH],
                                 int(params[PAINT_LAYER_GEN_BRICK_SQUASH_FREQUENCY]));
}

static float generator_factor_wave(const GeneratorParams &params,
                                   const float3 &coordinate,
                                   const bool is_2d)
{
  return procedural_wave_factor(is_2d ? float3(coordinate.x, coordinate.y, 0.0f) : coordinate,
                                params[PAINT_LAYER_GEN_SCALE],
                                params[PAINT_LAYER_GEN_WAVE_DISTORTION],
                                params[PAINT_LAYER_GEN_WAVE_DETAIL],
                                params[PAINT_LAYER_GEN_WAVE_DETAIL_SCALE],
                                params[PAINT_LAYER_GEN_WAVE_DETAIL_ROUGHNESS],
                                params[PAINT_LAYER_GEN_WAVE_PHASE_OFFSET],
                                eProceduralWaveType(int(params[PAINT_LAYER_GEN_WAVE_TYPE])),
                                int(params[PAINT_LAYER_GEN_WAVE_BANDS_DIRECTION]),
                                int(params[PAINT_LAYER_GEN_WAVE_RINGS_DIRECTION]),
                                eProceduralWaveProfile(int(params[PAINT_LAYER_GEN_WAVE_PROFILE])));
}

/** The CPU factors the generator table names: the pattern's ramp position at \a coordinate, each
 * reading its kind's parameters out of the composite's payload. The registry's entries point here,
 * so a new parametric generator is one of these plus its table row. */
float paint_layer_generator_noise_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                             const float3 &coordinate)
{
  return generator_factor_noise(
      gradient.params, coordinate, generator_dimension_2d(gradient.space));
}

float paint_layer_generator_voronoi_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                               const float3 &coordinate)
{
  return generator_factor_voronoi(
      gradient.params, coordinate, generator_dimension_2d(gradient.space));
}

float paint_layer_generator_checker_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                               const float3 &coordinate)
{
  return generator_factor_checker(gradient.params, coordinate);
}

float paint_layer_generator_brick_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                             const float3 &coordinate)
{
  return generator_factor_brick(gradient.params, coordinate);
}

float paint_layer_generator_wave_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                            const float3 &coordinate)
{
  return generator_factor_wave(
      gradient.params, coordinate, generator_dimension_2d(gradient.space));
}

float paint_layer_generator_scratches_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                                  const float3 &coordinate)
{
  return BKE_paint_material_scratches_factor(
      coordinate, gradient.params, generator_dimension_2d(gradient.space));
}

float paint_layer_generator_weave_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                              const float3 &coordinate)
{
  return BKE_paint_material_weave_factor(
      coordinate, gradient.params, generator_dimension_2d(gradient.space));
}

float paint_layer_generator_grunge_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                               const float3 &coordinate)
{
  return BKE_paint_material_grunge_factor(
      coordinate, gradient.params, generator_dimension_2d(gradient.space));
}

/** The Curvature factor at one placed UV, before the global blur and the global range remap:
 * the sizes accumulated, the micro detail the world-space normals add to the finest response,
 * read through the mode, then the local brightness/contrast/inversion tail. The one per-tap
 * formula the 9-tap blur averages and the graph spells node by node. */
static float curvature_factor_at(const PaintMaterialCompositeGradient &gradient,
                                 const float3 &coordinate)
{
  const PaintMaterialMeshMapAtlas *atlas = gradient.mesh_map_atlas.atlas.get();
  if (atlas == nullptr || atlas->channels.is_empty() || atlas->width <= 0 || atlas->height <= 0) {
    /* No atlas baked: the describe refuses such a row, so this only guards a hand-built item. */
    return 0.0f;
  }
  const auto sample_red = [&](const PaintMaterialMeshMapAtlas &map) {
    if (map.channels.is_empty() || map.width <= 0 || map.height <= 0) {
      return 0.0f;
    }
    return mesh_map_atlas_sample(map, coordinate.x, coordinate.y, 0);
  };
  /* The sizes: the atlas itself and the six blurred levels. A level this payload does not carry
   * -- no ladder, or one the describe refused as invalid -- answers the atlas's own response, so
   * the whole accumulation reads the bake rather than a black or neutral placeholder. */
  float level_reds[PAINT_LAYERS_CURVATURE_LEVELS_NUM];
  bool level_present[PAINT_LAYERS_CURVATURE_LEVELS_NUM];
  for (const int i : IndexRange(PAINT_LAYERS_CURVATURE_LEVELS_NUM)) {
    const PaintMaterialMeshMapAtlas *level = gradient.mesh_map_levels[i].atlas.get();
    level_present[i] = level != nullptr;
    level_reds[i] = (level != nullptr) ? sample_red(*level) : 0.0f;
  }
  float responses[PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM];
  paint_layer_generator_curvature_responses(
      sample_red(*atlas), level_reds, level_present, responses);

  /* The micro detail: the world-space normals beside the bake, sampled at four taps around the
   * placed UV. A missing secondary atlas or a zero intensity leaves the finest response alone --
   * the describe copies the normals only when the detail is on, and the graph builds no branch
   * without the atlas. */
  const float micro_intensity = gradient.params[PAINT_LAYER_GEN_CURVATURE_MICRO_INTENSITY];
  const PaintMaterialMeshMapAtlas *secondary = gradient.mesh_map_atlas_secondary.atlas.get();
  if (micro_intensity > 0.0f && secondary != nullptr && secondary->channels_num >= 2 &&
      secondary->width > 0 && secondary->height > 0)
  {
    const float radius = gradient.params[PAINT_LAYER_GEN_CURVATURE_MICRO_RADIUS];
    const float scale = gradient.params[PAINT_LAYER_GEN_CURVATURE_MICRO_SCALE];
    const auto sample_normal = [&](const float u, const float v, const int channel) {
      return mesh_map_atlas_sample(*secondary, u, v, channel) * 2.0f - 1.0f;
    };
    const float right_x = sample_normal(coordinate.x + radius, coordinate.y, 0);
    const float left_x = sample_normal(coordinate.x - radius, coordinate.y, 0);
    const float up_y = sample_normal(coordinate.x, coordinate.y + radius, 1);
    const float down_y = sample_normal(coordinate.x, coordinate.y - radius, 1);
    const float divergence = paint_layer_generator_curvature_micro_divergence(
        right_x, left_x, up_y, down_y, scale);
    responses[0] = paint_layer_generator_curvature_response_finest(
        responses[0], divergence, micro_intensity);
  }

  const float weights[PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM] = {
      gradient.params[PAINT_LAYER_GEN_CURVATURE_SHARP],
      gradient.params[PAINT_LAYER_GEN_CURVATURE_FINE],
      gradient.params[PAINT_LAYER_GEN_CURVATURE_SOFT],
      gradient.params[PAINT_LAYER_GEN_CURVATURE_MEDIUM],
      gradient.params[PAINT_LAYER_GEN_CURVATURE_LARGE],
      gradient.params[PAINT_LAYER_GEN_CURVATURE_BIG],
      gradient.params[PAINT_LAYER_GEN_CURVATURE_HUGE]};
  const float curvature = paint_layer_generator_curvature_factor(
      responses, weights, int(gradient.params[PAINT_LAYER_GEN_CURVATURE_MODE]));

  /* The local tail the row shares with every generator: brightness, contrast, inversion. The
   * micro detail already sits in the finest response above; the global blur is the 9-tap
   * post-pass. */
  return paint_layer_generator_levels_apply(
      curvature,
      gradient.params[PAINT_LAYER_GEN_CURVATURE_BRIGHTNESS],
      gradient.params[PAINT_LAYER_GEN_CURVATURE_CONTRAST],
      gradient.params[PAINT_LAYER_GEN_CURVATURE_INVERT] != 0.0f);
}

float paint_layer_generator_curvature_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                                 const float3 &coordinate)
{
  const PaintMaterialMeshMapAtlas *atlas = gradient.mesh_map_atlas.atlas.get();
  if (atlas == nullptr || atlas->channels.is_empty() || atlas->width <= 0 || atlas->height <= 0) {
    return 0.0f;
  }
  /* The global blur: a 3x3 box of taps over the finished factor, one radius/2 apart. At zero the
   * taps collapse onto the centre and the factor is read once; at any radius above zero all nine
   * taps are averaged, the shape the graph builds. */
  const float blur = std::clamp(gradient.params[PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR], 0.0f, 1.0f);
  float curvature;
  if (blur > 0.0f) {
    const float step = paint_layer_generator_curvature_blur_radius(blur) * 0.5f;
    float sum = 0.0f;
    for (const int dy : {-1, 0, 1}) {
      for (const int dx : {-1, 0, 1}) {
        sum += curvature_factor_at(
            gradient, coordinate + float3(float(dx) * step, float(dy) * step, 0.0f));
      }
    }
    curvature = sum / 9.0f;
  }
  else {
    curvature = curvature_factor_at(gradient, coordinate);
  }
  return paint_layer_generator_global_apply(
      curvature,
      gradient.params[PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE],
      gradient.params[PAINT_LAYER_GEN_CURVATURE_GLOBAL_CONTRAST],
      gradient.params[PAINT_LAYER_GEN_CURVATURE_GLOBAL_INVERT] != 0.0f);
}

/**
 * The shared factor of the plain mesh-map generators: the atlas read at the placed UV -- the
 * scalar atlas' R for the Ambient Occlusion and the Edge, the mean of the Object ID's per-object
 * colour for the Object Random -- through the balance, the contrast and the inversion the kind's
 * schema lays out at the shared positions. The levels are the one tail the CPU stages and the
 * graph's nodes both spell; the atlas is read the way the graph's Image Texture (Extend) reads it,
 * the texel-centre convention clamped at the border.
 */
static float generator_mesh_map_factor(const PaintMaterialCompositeGradient &gradient,
                                       const float3 &coordinate,
                                       const bool mean_rgb)
{
  const PaintMaterialMeshMapAtlas *atlas = gradient.mesh_map_atlas.atlas.get();
  if (atlas == nullptr || atlas->channels.is_empty() || atlas->width <= 0 || atlas->height <= 0) {
    return 0.0f;
  }
  const auto sample_value = [&](const float u, const float v) -> float {
    if (mean_rgb) {
      const float r = mesh_map_atlas_sample(*atlas, u, v, 0);
      const float g = mesh_map_atlas_sample(*atlas, u, v, 1);
      const float b = mesh_map_atlas_sample(*atlas, u, v, 2);
      return (r + g + b) / 3.0f;
    }
    return mesh_map_atlas_sample(*atlas, u, v, 0);
  };

  /* The local blur: a 3x3 average of the atlas read, one local radius/2 apart, before the local
   * balance/contrast remap. At zero the texel is read once. */
  const float blur = gradient.params[PAINT_LAYER_GEN_MESH_MAP_BLUR];
  float value;
  if (blur > 0.0f) {
    const float step = paint_layer_generator_local_blur_radius(blur) * 0.5f;
    float sum = 0.0f;
    for (const int dy : {-1, 0, 1}) {
      for (const int dx : {-1, 0, 1}) {
        sum += sample_value(coordinate.x + float(dx) * step, coordinate.y + float(dy) * step);
      }
    }
    value = sum / 9.0f;
  }
  else {
    value = sample_value(coordinate.x, coordinate.y);
  }

  value = paint_layer_generator_curvature_range_remap(
      value,
      paint_layer_generator_balance01_to_remap(
          gradient.params[PAINT_LAYER_GEN_MESH_MAP_BALANCE]),
      gradient.params[PAINT_LAYER_GEN_MESH_MAP_CONTRAST]);
  return (gradient.params[PAINT_LAYER_GEN_MESH_MAP_INVERT] != 0.0f) ? 1.0f - value : value;
}

float paint_layer_generator_ambient_occlusion_cpu_factor(
    const PaintMaterialCompositeGradient &gradient, const float3 &coordinate)
{
  return generator_mesh_map_factor(gradient, coordinate, false);
}

float paint_layer_generator_edge_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                            const float3 &coordinate)
{
  return generator_mesh_map_factor(gradient, coordinate, false);
}

float paint_layer_generator_object_random_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                                     const float3 &coordinate)
{
  return generator_mesh_map_factor(gradient, coordinate, true);
}

float paint_layer_generator_thickness_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                                 const float3 &coordinate)
{
  return generator_mesh_map_factor(gradient, coordinate, false);
}

float paint_layer_generator_uv_border_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                                 const float3 &coordinate)
{
  /* The map stores the distance (zero at the seam); the schema's Invert defaults to on for this
   * kind, so the plain read through the levels lands the border mask the reference generator
   * lays -- white at the seam, fading inward -- and Invert off reads the distance itself. */
  return generator_mesh_map_factor(gradient, coordinate, false);
}

/**
 * The compound generators' grunge noise: the FBM the graph's own noise node evaluates at the
 * noise coordinate itself -- the raw coordinate scaled, turned, moved and seeded, independent of
 * the atlas placement. The clamps are the node's own, the ones the Noise generator's factor
 * already mirrors.
 */
static float generator_compound_noise(const PaintMaterialCompositeGradient &gradient,
                                      const float3 &coordinate,
                                      const int scale_i,
                                      const int detail_i,
                                      const int roughness_i,
                                      const int distortion_i,
                                      const int rotation_i,
                                      const int offset_x_i,
                                      const int offset_y_i,
                                      const int seed_i)
{
  const float scale = std::max(gradient.params[scale_i], 0.01f);
  const float detail = clamp_f(gradient.params[detail_i], 0.0f, 15.0f);
  const float roughness = std::max(gradient.params[roughness_i], 0.0f);
  const float distortion = std::max(gradient.params[distortion_i], 0.0f);
  const float3 noise_coordinate = paint_layer_generator_noise_coordinate(
      coordinate,
      scale,
      gradient.params[rotation_i],
      gradient.params[offset_x_i],
      gradient.params[offset_y_i],
      int(gradient.params[seed_i]));
  return noise::perlin_fractal_distorted(float2(noise_coordinate.x, noise_coordinate.y),
                                         detail,
                                         roughness,
                                         2.0f,
                                         0.0f,
                                         1.0f,
                                         distortion,
                                         SHD_NOISE_FBM,
                                         true);
}

float paint_layer_generator_dirt_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                            const float3 &coordinate)
{
  const PaintMaterialMeshMapAtlas *atlas = gradient.mesh_map_atlas.atlas.get();
  if (atlas == nullptr || atlas->channels.is_empty() || atlas->width <= 0 || atlas->height <= 0) {
    return 0.0f;
  }
  const float occlusion = mesh_map_atlas_sample(*atlas, coordinate.x, coordinate.y, 0);
  const float noise = generator_compound_noise(gradient,
                                               coordinate,
                                               PAINT_LAYER_GEN_DIRT_NOISE_SCALE,
                                               PAINT_LAYER_GEN_DIRT_NOISE_DETAIL,
                                               PAINT_LAYER_GEN_DIRT_NOISE_ROUGHNESS,
                                               PAINT_LAYER_GEN_DIRT_NOISE_DISTORTION,
                                               PAINT_LAYER_GEN_DIRT_NOISE_ROTATION,
                                               PAINT_LAYER_GEN_DIRT_NOISE_OFFSET_X,
                                               PAINT_LAYER_GEN_DIRT_NOISE_OFFSET_Y,
                                               PAINT_LAYER_GEN_DIRT_NOISE_SEED);
  return paint_layer_generator_dirt_apply(
      occlusion,
      noise,
      gradient.params[PAINT_LAYER_GEN_DIRT_THRESHOLD],
      gradient.params[PAINT_LAYER_GEN_DIRT_SOFTEN],
      gradient.params[PAINT_LAYER_GEN_DIRT_BRIGHTNESS],
      gradient.params[PAINT_LAYER_GEN_DIRT_CONTRAST],
      gradient.params[PAINT_LAYER_GEN_DIRT_INVERT] != 0.0f);
}

float paint_layer_generator_edge_wear_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                                 const float3 &coordinate)
{
  const PaintMaterialMeshMapAtlas *atlas = gradient.mesh_map_atlas.atlas.get();
  if (atlas == nullptr || atlas->channels.is_empty() || atlas->width <= 0 || atlas->height <= 0) {
    return 0.0f;
  }
  const float curvature = mesh_map_atlas_sample(*atlas, coordinate.x, coordinate.y, 0);
  /* The AO weight reads best-effort: a bake not laid yet is no weight at all, the graph's answer
   * to its empty image node. */
  float occlusion = 0.0f;
  if (const PaintMaterialMeshMapAtlas *secondary = gradient.mesh_map_atlas_secondary.atlas.get();
      secondary != nullptr && !secondary->channels.is_empty() && secondary->width > 0 &&
      secondary->height > 0)
  {
    occlusion = mesh_map_atlas_sample(*secondary, coordinate.x, coordinate.y, 0);
  }
  const float noise = generator_compound_noise(gradient,
                                               coordinate,
                                               PAINT_LAYER_GEN_EDGE_WEAR_NOISE_SCALE,
                                               PAINT_LAYER_GEN_EDGE_WEAR_NOISE_DETAIL,
                                               PAINT_LAYER_GEN_EDGE_WEAR_NOISE_ROUGHNESS,
                                               PAINT_LAYER_GEN_EDGE_WEAR_NOISE_DISTORTION,
                                               PAINT_LAYER_GEN_EDGE_WEAR_NOISE_ROTATION,
                                               PAINT_LAYER_GEN_EDGE_WEAR_NOISE_OFFSET_X,
                                               PAINT_LAYER_GEN_EDGE_WEAR_NOISE_OFFSET_Y,
                                               PAINT_LAYER_GEN_EDGE_WEAR_NOISE_SEED);
  return paint_layer_generator_edge_wear_apply(
      curvature,
      int(gradient.params[PAINT_LAYER_GEN_EDGE_WEAR_MODE]),
      occlusion,
      noise,
      gradient.params[PAINT_LAYER_GEN_EDGE_WEAR_NOISE_MIX],
      gradient.params[PAINT_LAYER_GEN_EDGE_WEAR_THRESHOLD],
      gradient.params[PAINT_LAYER_GEN_EDGE_WEAR_SOFTEN],
      gradient.params[PAINT_LAYER_GEN_EDGE_WEAR_AO_MIX],
      gradient.params[PAINT_LAYER_GEN_EDGE_WEAR_BRIGHTNESS],
      gradient.params[PAINT_LAYER_GEN_EDGE_WEAR_CONTRAST],
      gradient.params[PAINT_LAYER_GEN_EDGE_WEAR_INVERT] != 0.0f);
}

float paint_layer_generator_dust_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                            const float3 &coordinate)
{
  const PaintMaterialMeshMapAtlas *atlas = gradient.mesh_map_atlas.atlas.get();
  if (atlas == nullptr || atlas->channels.is_empty() || atlas->width <= 0 || atlas->height <= 0) {
    return 0.0f;
  }
  /* The Dust's facing reads the same packed world normal the Facing's does, decoded the same
   * way: two and minus one walk the stored colour back to the vector, before the dot. */
  const float3 sampled = (float3(mesh_map_atlas_sample(*atlas, coordinate.x, coordinate.y, 0),
                                 mesh_map_atlas_sample(*atlas, coordinate.x, coordinate.y, 1),
                                 mesh_map_atlas_sample(*atlas, coordinate.x, coordinate.y, 2)) *
                              2.0f -
                          float3(1.0f));
  float3 direction = float3(gradient.params[PAINT_LAYER_GEN_DUST_DIR_X],
                            gradient.params[PAINT_LAYER_GEN_DUST_DIR_Y],
                            gradient.params[PAINT_LAYER_GEN_DUST_DIR_Z]);
  /* The same normalize the graph's node gives: a zero direction stays zero, the dot zero. */
  normalize_v3(direction);
  const float facing = dot_v3v3(sampled, direction);
  const float noise = generator_compound_noise(gradient,
                                               coordinate,
                                               PAINT_LAYER_GEN_DUST_NOISE_SCALE,
                                               PAINT_LAYER_GEN_DUST_NOISE_DETAIL,
                                               PAINT_LAYER_GEN_DUST_NOISE_ROUGHNESS,
                                               PAINT_LAYER_GEN_DUST_NOISE_DISTORTION,
                                               PAINT_LAYER_GEN_DUST_NOISE_ROTATION,
                                               PAINT_LAYER_GEN_DUST_NOISE_OFFSET_X,
                                               PAINT_LAYER_GEN_DUST_NOISE_OFFSET_Y,
                                               PAINT_LAYER_GEN_DUST_NOISE_SEED);
  return paint_layer_generator_dust_apply(
      facing,
      gradient.params[PAINT_LAYER_GEN_DUST_ALIGN],
      noise,
      gradient.params[PAINT_LAYER_GEN_DUST_NOISE_MIX],
      gradient.params[PAINT_LAYER_GEN_DUST_THRESHOLD],
      gradient.params[PAINT_LAYER_GEN_DUST_SOFTEN],
      gradient.params[PAINT_LAYER_GEN_DUST_BRIGHTNESS],
      gradient.params[PAINT_LAYER_GEN_DUST_CONTRAST],
      gradient.params[PAINT_LAYER_GEN_DUST_INVERT] != 0.0f);
}

float paint_layer_generator_magic_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                             const float3 &coordinate)
{
  const int depth = clamp_i(int(gradient.params[PAINT_LAYER_GEN_MAGIC_DEPTH]), 0, 10);
  /* The Fac the node's own socket gives: the mean of the pyramid's colour. */
  const float3 color = procedural_magic_color(
      coordinate * gradient.params[PAINT_LAYER_GEN_SCALE],
      gradient.params[PAINT_LAYER_GEN_MAGIC_DISTORTION],
      depth);
  return (color.x + color.y + color.z) / 3.0f;
}

float paint_layer_generator_facing_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                              const float3 &coordinate)
{
  const PaintMaterialMeshMapAtlas *atlas = gradient.mesh_map_atlas.atlas.get();
  if (atlas == nullptr || atlas->channels.is_empty() || atlas->width <= 0 || atlas->height <= 0) {
    return 0.0f;
  }
  /* The baked world normal at the placed UV, dotted with the row's direction. The bake stores
   * the normal packed, 0.5 n + 0.5 a component, so the read walks two and minus one back to the
   * vector before the dot -- the packed colour dotted as it is would carry the offset the
   * packing adds, and only a straight-down axis would land near the truth by accident. A
   * bilinear read of unit normals drifts below unit, and the graph's Dot Product reads the same
   * interpolated vector, so neither side renormalizes it. The direction is normalized on both
   * sides: its length is not a width the user tunes, the falloff is. */
  const float3 sampled = (float3(mesh_map_atlas_sample(*atlas, coordinate.x, coordinate.y, 0),
                                 mesh_map_atlas_sample(*atlas, coordinate.x, coordinate.y, 1),
                                 mesh_map_atlas_sample(*atlas, coordinate.x, coordinate.y, 2)) *
                              2.0f -
                          float3(1.0f));
  float3 direction = float3(gradient.params[PAINT_LAYER_GEN_FACING_DIR_X],
                            gradient.params[PAINT_LAYER_GEN_FACING_DIR_Y],
                            gradient.params[PAINT_LAYER_GEN_FACING_DIR_Z]);
  /* A zero direction stays zero through the normalize, the graph's Normalize the same, and the
   * dot of it asks nothing of the faces -- the levels tail reads the zero like any other dot. */
  normalize_v3(direction);
  const float facing = dot_v3v3(sampled, direction);
  return paint_layer_generator_facing_apply(
      facing,
      gradient.params[PAINT_LAYER_GEN_FACING_ALIGN],
      gradient.params[PAINT_LAYER_GEN_FACING_BRIGHTNESS],
      gradient.params[PAINT_LAYER_GEN_FACING_CONTRAST],
      gradient.params[PAINT_LAYER_GEN_FACING_INVERT] != 0.0f);
}

float paint_layer_generator_position_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                                const float3 &coordinate)
{
  /* The axis component of the placed coordinate -- the object-space position or the Generated
   * orco, whichever the row's space names -- between the range's two ends. The 2D preview of an
   * approximate row reads the texel UV here, which is the closest answer it has. */
  const int axis = clamp_i(int(gradient.params[PAINT_LAYER_GEN_POSITION_AXIS]), 0, 2);
  return paint_layer_generator_position_apply(
      coordinate[axis],
      gradient.params[PAINT_LAYER_GEN_POSITION_START],
      gradient.params[PAINT_LAYER_GEN_POSITION_END],
      gradient.params[PAINT_LAYER_GEN_POSITION_BRIGHTNESS],
      gradient.params[PAINT_LAYER_GEN_POSITION_CONTRAST],
      gradient.params[PAINT_LAYER_GEN_POSITION_INVERT] != 0.0f);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name The mesh-map generators' atlas
 *
 * The baked mesh maps the mesh-map generators read: the material's shared atlas of one type
 * (#paint_layer_generator_mesh_map_atlas_type names it per kind), copied to an owned
 * channel buffer a describe can hand its payload and the payload can hand its factor. The copies
 * a composite pass shares live in the pass's #PaintLayersMeshMapAtlasCache, keyed by the image,
 * its tile, the image's #ImageRuntime::pixel_version and the colorspace tag: a re-bake writes new
 * pixels in place and marks them, so the next describe reads the new bake rather than the old one
 * without probing the texels. The described payload holds its copy's strong reference, so a copy
 * lives exactly as long as the stacks that were made of it. A pass naming a #Main also reads the
 * session's own weak map of the same key (#PaintLayersMeshMapAtlasSessionCache), so a copy one
 * describe left serves the describes after it without a fresh pixel copy.
 * \{ */

/** The atlas' copied channels, read into the owned buffer the factor bilinearly samples. A
 * scalar atlas contributes its R alone; a vector one its RGB. The bytes are read raw over 255
 * -- what the graph's Image Texture gives a Non-Color image -- so the two sides agree whatever
 * the atlas' storage; the bake makes its atlases float anyway.
 *
 * NOTE: The whole tile is copied, one channel or three, although the factor may read only a part
 * of it: that is a deliberate compromise for a preview cache, and the copy could be narrowed to
 * the rectangle actually read if the memory ever matters. */
static Array<float> mesh_map_atlas_read(const ImBuf &ibuf, const int channels_num)
{
  const int64_t pixels = int64_t(ibuf.x) * int64_t(ibuf.y);
  /* Both storages step the buffer's own channel count, as the read of the same buffer does. */
  const int channels = (ibuf.channels == 0) ? 4 : ibuf.channels;
  if (channels < channels_num) {
    /* A vector atlas assigned as a scalar image has fewer channels than the kind reads: an empty
     * read refuses the row instead of stepping past the buffer's channels. */
    return {};
  }
  Array<float> values(pixels * size_t(channels_num));
  if (ibuf.float_buffer.data != nullptr) {
    const float *data = ibuf.float_buffer.data;
    threading::parallel_for(IndexRange(pixels), 4096, [&](const IndexRange range) {
      for (const int64_t i : range) {
        for (const int c : IndexRange(channels_num)) {
          values[i * channels_num + c] = data[i * channels + c];
        }
      }
    });
  }
  else if (ibuf.byte_buffer.data != nullptr) {
    const uchar *data = ibuf.byte_buffer.data;
    threading::parallel_for(IndexRange(pixels), 4096, [&](const IndexRange range) {
      for (const int64_t i : range) {
        for (const int c : IndexRange(channels_num)) {
          values[i * channels_num + c] = float(data[i * channels + c]) / 255.0f;
        }
      }
    });
  }
  else {
    /* No pixels yet: an empty read is the "nothing baked" answer, and the caller answers null. */
    return {};
  }
  return values;
}

/**
 * The identity of the atlas copy \a image holds at \a tile_number, read off \a ibuf: the image, its
 * session uid, the atlas type and tile, the image's #ImageRuntime::pixel_version, the size and the
 * colorspace tag. Compared field by field in the caches (#PaintLayersMeshMapAtlasKey), so a hash
 * collision cannot serve a foreign atlas. The colorspace tag rides it: the copy is read raw, which
 * agrees with the graph's Image Texture only while the atlas stays the data image the bake created
 * it as, so a re-tagged image must not serve the copy read under the old tag. The pixel version is
 * what a re-bake or a marked edit moves -- the same version the paint caches of this module key on
 * -- so no probe of the texels is needed. The identity carries the image's session uid as well as
 * its address: a freed image's address can be reused by a new one of the same size and version, and
 * the uid cannot collide across images of one file. These copies are a preview cache, never the
 * authority on what the bake holds.
 */
static PaintLayersMeshMapAtlasKey mesh_map_atlas_key_from_ibuf(const Image &image,
                                                               const int16_t type,
                                                               const int tile_number,
                                                               const ImBuf &ibuf)
{
  PaintLayersMeshMapAtlasKey key;
  key.image = &image;
  key.session_uid = image.id.session_uid;
  key.type = type;
  key.tile_number = tile_number;
  key.pixel_version = (image.runtime != nullptr) ?
                          image.runtime->pixel_version.load(std::memory_order_relaxed) :
                          0;
  key.width = ibuf.x;
  key.height = ibuf.y;
  key.colorspace_hash = hash_string(image.colorspace_settings.name);
  return key;
}

PaintLayersMeshMapAtlasKey BKE_paint_material_mesh_map_atlas_image_key_get(const Image &image,
                                                                           const int16_t type,
                                                                           const int tile_number)
{
  /* The image API reads through a mutable handle; the copy itself never writes the image. */
  Image *mutable_image = const_cast<Image *>(&image);
  ImageUser iuser;
  BKE_imageuser_default(&iuser);
  iuser.tile = tile_number;
  void *lock = nullptr;
  ImBuf *ibuf = BKE_image_acquire_ibuf(mutable_image, &iuser, &lock);
  if (ibuf == nullptr || ibuf->x <= 0 || ibuf->y <= 0) {
    if (ibuf != nullptr) {
      BKE_image_release_ibuf(mutable_image, ibuf, lock);
    }
    return {};
  }
  const PaintLayersMeshMapAtlasKey key = mesh_map_atlas_key_from_ibuf(
      image, type, tile_number, *ibuf);
  BKE_image_release_ibuf(mutable_image, ibuf, lock);
  return key;
}

PaintLayersMeshMapAtlasKey BKE_paint_material_mesh_map_atlas_key_get(const Material &ma,
                                                                     const int8_t type,
                                                                     const int tile_number)
{
  const MaterialMeshMapSlot *slot = BKE_mesh_maps_slot_find(ma, type);
  Image *image = (slot != nullptr) ? slot->image : nullptr;
  if (image == nullptr) {
    return {};
  }
  return BKE_paint_material_mesh_map_atlas_image_key_get(*image, type, tile_number);
}

/**
 * The session's cross-pass cache of the mesh-map atlas copies (#PaintLayersMeshMapAtlasSessionCache,
 * owned by the #Main's #PaintLayersRuntime): the copies the describes of every pass of this file
 * share, weakly, expired ones dropped as their lookup answers them. Freed on #BKE_main_clear by
 * #BKE_paint_layers_runtime_free, which is also the file-load reset.
 */
static PaintMaterialMeshMapAtlasRef mesh_map_atlas_copy_get(
    const Image &image,
    const int16_t type,
    const int tile_number,
    PaintLayersMeshMapAtlasCache *cache)
{
  /* The image API reads through a mutable handle; the copy itself never writes the image. */
  Image *mutable_image = const_cast<Image *>(&image);
  /* A scalar atlas' value is its R alone; a vector one carries three channels. The classification
   * reads the mesh-map generators' spec table, the same answer the describe's own fetch and the
   * GPU emissions read. */
  const int channels_num = paint_layer_mesh_map_is_scalar(type) ? 1 : 3;

  ImageUser iuser;
  BKE_imageuser_default(&iuser);
  /* The tile the describe composites: the bake writes one raster per UDIM tile, and the copy the
   * factor samples is that tile's own -- the composite reads its texels in the tile's own UV, and
   * the graph's Image Texture picks the same raster by the UV's integer part, so the two sides
   * read the same one. A plain atlas ignores the tile, as the acquisition does. */
  iuser.tile = tile_number;
  void *lock = nullptr;
  ImBuf *ibuf = BKE_image_acquire_ibuf(mutable_image, &iuser, &lock);
  if (ibuf == nullptr || ibuf->x <= 0 || ibuf->y <= 0) {
    if (ibuf != nullptr) {
      BKE_image_release_ibuf(mutable_image, ibuf, lock);
    }
    return {};
  }
  /* The identity of the copy, field by field (#PaintLayersMeshMapAtlasKey), so a hash collision
   * cannot serve a foreign atlas. See #mesh_map_atlas_key_from_ibuf for what makes it move. */
  const PaintLayersMeshMapAtlasKey key = mesh_map_atlas_key_from_ibuf(
      image, type, tile_number, *ibuf);
  /* The pass's copies are touched from the describe phase, which one thread walks, so the map
   * needs no lock of its own; the image lock below guards only the buffer read. */
  if (cache != nullptr) {
    if (const std::shared_ptr<const PaintMaterialMeshMapAtlas> *found =
            cache->copies.lookup_ptr(key))
    {
      BKE_image_release_ibuf(mutable_image, ibuf, lock);
      return {*found, key};
    }
  }
  /* The session's cache beside the pass: the copies the describes of every pass of this file share.
   * The entries are weak -- the payload's strong reference is what keeps a copy's memory alive --
   * and expired ones are dropped as their lookup answers them. The mutex guards lookup and insert
   * alone; the pixel copy below runs outside it, under the image lock only. */
  PaintLayersMeshMapAtlasSessionCache *main_cache = nullptr;
  if (cache != nullptr && cache->main_owner != nullptr) {
    /* The runtime creates the cache lazily, so a Main naming a pass always has one. */
    main_cache = BKE_paint_layers_mesh_map_atlas_session_cache_ensure(*cache->main_owner);
    BLI_assert(main_cache != nullptr);
    if (main_cache != nullptr) {
      std::lock_guard<std::mutex> main_lock(main_cache->mutex);
      if (std::weak_ptr<const PaintMaterialMeshMapAtlas> *weak = main_cache->copies.lookup_ptr(key))
      {
        std::shared_ptr<const PaintMaterialMeshMapAtlas> cached = weak->lock();
        if (cached != nullptr) {
          /* Seed the pass's map, so the next lookup of this pass skips the mutex again. */
          cache->copies.add(key, cached);
          BKE_image_release_ibuf(mutable_image, ibuf, lock);
          return {std::move(cached), key};
        }
        main_cache->copies.remove(key);
      }
    }
  }
  auto atlas = std::make_shared<PaintMaterialMeshMapAtlas>();
  atlas->channels = mesh_map_atlas_read(*ibuf, channels_num);
  atlas->channels_num = channels_num;
  atlas->width = ibuf->x;
  atlas->height = ibuf->y;
  atlas->tile_number = tile_number;
  BKE_image_release_ibuf(mutable_image, ibuf, lock);
  if (atlas->channels.is_empty()) {
    return {};
  }
  if (cache != nullptr) {
    cache->copies.add(key, atlas);
  }
  if (main_cache != nullptr) {
    std::lock_guard<std::mutex> main_lock(main_cache->mutex);
    /* An old key carries an old pixel version and is never asked for again, so a long session of
     * re-bakes would keep its expired weak entries forever: sweep them as a new copy goes in. */
    main_cache->copies.remove_if([](auto item) { return item.value.expired(); });
    main_cache->copies.add_overwrite(key, atlas);
  }
  return {std::move(atlas), key};
}

PaintMaterialMeshMapAtlasRef BKE_paint_material_mesh_map_atlas_image_get(
    const Image &image,
    const int16_t type,
    const int tile_number,
    PaintLayersMeshMapAtlasCache *cache)
{
  return mesh_map_atlas_copy_get(image, type, tile_number, cache);
}

PaintMaterialMeshMapAtlasRef BKE_paint_material_mesh_map_atlas_get(
    const Material &ma,
    const int8_t type,
    const int tile_number,
    PaintLayersMeshMapAtlasCache *cache)
{
  const MaterialMeshMapSlot *slot = BKE_mesh_maps_slot_find(ma, type);
  Image *image = (slot != nullptr) ? slot->image : nullptr;
  if (image == nullptr) {
    return {};
  }
  return mesh_map_atlas_copy_get(*image, type, tile_number, cache);
}

/** \} */

bool BKE_paint_material_generator_sample(const PaintMaterialCompositeGradient &generator,
                                         const int x,
                                         const int y,
                                         float r_rgba[4])
{
  return BKE_paint_material_generator_sample(
      generator, x, y, generator.width, generator.height, r_rgba);
}

bool BKE_paint_material_generator_sample(const PaintMaterialCompositeGradient &generator,
                                         const int x,
                                         const int y,
                                         const int grid_width,
                                         const int grid_height,
                                         float r_rgba[4])
{
  const int width = std::max(grid_width, 1);
  const int height = std::max(grid_height, 1);
  const float u = (float(x) + 0.5f) / float(width);
  const float v = (float(y) + 0.5f) / float(height);
  float3 coordinate;
  if (generator.approximate || generator.surface == nullptr) {
    /* No surface: the texel's own UV is the coordinate. A UV row always reads this way. */
    coordinate = float3(u, v, 0.0f);
  }
  else if (generator.space == MA_PAINT_LAYER_GRADIENT_SPACE_GENERATED) {
    /* Generated reads the texel's orco, which is not the object-space position once a deformer
     * moved it; #sample_generated prefers the stored CD_ORCO and only falls back to the bbox
     * normalization. */
    if (!generator.surface->sample_generated(float2(u, v), coordinate)) {
      zero_v4(r_rgba);
      return false;
    }
  }
  else if (!generator.surface->sample(float2(u, v), coordinate)) {
    zero_v4(r_rgba);
    return false;
  }
  return BKE_paint_material_generator_sample_coordinate(generator, coordinate, r_rgba);
}

/**
 * The factor before the ramp at \a coordinate: the placement chain and the kind's own CPU formula,
 * without the shared global tail. The 9-tap global blur calls this at its shifted raw
 * coordinates, so the offset lands before placement and the pattern moves in its own space.
 */
static float generator_factor_at(const PaintMaterialCompositeGradient &generator,
                                 const float3 &coordinate)
{
  const bool is_gradient = generator.subtype == MA_PAINT_LAYER_GENERATOR_GRADIENT;
  const PaintLayerGeneratorInfo *entry = BKE_paint_layers_generator_find(generator.subtype);
  const bool placed_by_kind = entry != nullptr &&
                              (entry->flags & PAINT_LAYER_GENERATOR_NO_PLACEMENT) == 0;
  const float3 placed = (is_gradient || !placed_by_kind) ?
                            coordinate :
                            paint_layer_generator_coordinate(
                                coordinate,
                                paint_layer_generator_scale_y_ratio(
                                    generator.params[PAINT_LAYER_GEN_SCALE],
                                    generator.params[PAINT_LAYER_GEN_SCALE_Y],
                                    generator.params[PAINT_LAYER_GEN_SCALE_LOCK] != 0.0f),
                                generator.params[PAINT_LAYER_GEN_ROTATION],
                                generator.params[PAINT_LAYER_GEN_OFFSET_X],
                                generator.params[PAINT_LAYER_GEN_OFFSET_Y],
                                int(generator.params[PAINT_LAYER_GEN_SEED]));
  float t;
  if (entry != nullptr && entry->cpu_factor != nullptr) {
    t = entry->cpu_factor(generator, placed);
    if (!is_gradient) {
      t = clamp_f(t, 0.0f, 1.0f);
    }
  }
  else if (entry != nullptr) {
    t = 0.0f;
  }
  else {
    BLI_assert_msg(false, "Unknown paint layer generator subtype");
    t = BKE_paint_layers_gradient_factor(generator.payload, coordinate);
  }
  return t;
}

bool BKE_paint_material_generator_sample_coordinate(const PaintMaterialCompositeGradient &generator,
                                                    const float3 &coordinate,
                                                    float r_rgba[4])
{
  const bool is_gradient = generator.subtype == MA_PAINT_LAYER_GENERATOR_GRADIENT;
  /* The ramp position comes through the generator table: the subtype names the CPU factor, as the
   * generated graph reads its own through the shared group. The explicit Gradient call is the way
   * out for a subtype this build does not know -- a file from a newer one -- where the payload is
   * still a Gradient's and reading it as one is the closest answer; the describe refuses such a
   * row before it gets here, so the path only guards a hand-built item. */
  const PaintLayerGeneratorInfo *entry = BKE_paint_layers_generator_find(generator.subtype);
  /* A kind that does not place reads its raw coordinate: the atlas lives in the stack's UV and the
   * pattern's own transform (a compound kind's noise) applies its sliders itself, so the generic
   * placement must not move either. */
  const bool placed_by_kind = entry != nullptr &&
                              (entry->flags & PAINT_LAYER_GENERATOR_NO_PLACEMENT) == 0;
  const float3 placed = (is_gradient || !placed_by_kind) ?
                            coordinate :
                            paint_layer_generator_coordinate(
                                coordinate,
                                paint_layer_generator_scale_y_ratio(
                                    generator.params[PAINT_LAYER_GEN_SCALE],
                                    generator.params[PAINT_LAYER_GEN_SCALE_Y],
                                    generator.params[PAINT_LAYER_GEN_SCALE_LOCK] != 0.0f),
                                generator.params[PAINT_LAYER_GEN_ROTATION],
                                generator.params[PAINT_LAYER_GEN_OFFSET_X],
                                generator.params[PAINT_LAYER_GEN_OFFSET_Y],
                                int(generator.params[PAINT_LAYER_GEN_SEED]));
  float t;
  if (entry != nullptr && entry->cpu_factor != nullptr) {
    const int kind = int(generator.subtype);
    /* The Curvature factors its own global tail in its CPU formula; every other pattern gets the
     * shared one around the raw factor here, so the 9-tap blur shifts the coordinate before
     * placement and the range remap and inversion read the finished factor. */
    if (!is_gradient && kind != MA_PAINT_LAYER_GENERATOR_CURVATURE) {
      const PaintLayerGeneratorGlobalParamIndices global =
          paint_layer_generator_global_param_indices(kind);
      if (global.blur >= 0) {
        const float blur = std::clamp(generator.params[global.blur], 0.0f, 1.0f);
        if (blur > 0.0f) {
          const float step = blur * PAINT_LAYER_GEN_GLOBAL_BLUR_RADIUS_UV * 0.5f;
          float sum = 0.0f;
          for (const int dy : {-1, 0, 1}) {
            for (const int dx : {-1, 0, 1}) {
              sum += generator_factor_at(
                  generator,
                  coordinate + float3(float(dx) * step, float(dy) * step, 0.0f));
            }
          }
          t = sum / 9.0f;
        }
        else {
          t = generator_factor_at(generator, coordinate);
        }
        t = paint_layer_generator_global_apply(
            t,
            generator.params[global.balance],
            generator.params[global.contrast],
            generator.params[global.invert] != 0.0f);
      }
      else {
        t = entry->cpu_factor(generator, placed);
      }
    }
    else {
      t = entry->cpu_factor(generator, placed);
    }
    if (!is_gradient) {
      /* A pattern's factor is a ramp position, and the ramp reads 0..1; the Gradient's line is
       * left alone, its own ramp lays the whole of it. */
      t = clamp_f(t, 0.0f, 1.0f);
    }
  }
  else if (entry != nullptr) {
    /* The kind answers its factor through the shader-bake and has no CPU formula; the describe
     * refuses such a row before it reaches here, so this only guards a hand-built item. */
    t = 0.0f;
  }
  else {
    BLI_assert_msg(false, "Unknown paint layer generator subtype");
    t = BKE_paint_layers_gradient_factor(generator.payload, coordinate);
  }
  if (generator.color_channel) {
    if (is_gradient) {
      BKE_paint_layers_gradient_color(generator.payload, t, r_rgba);
      return true;
    }
    /* The colour the entry's own_color answers before any ramp is asked -- the Voronoi cell
     * colour, under the parameter state the entry's own math checks. */
    if (entry != nullptr && entry->own_color != nullptr &&
        entry->own_color(generator, placed, r_rgba))
    {
      return true;
    }
    if (generator.color_ramp_valid && generator.color_ramp.tot > 0) {
      BKE_colorband_evaluate(&generator.color_ramp, t, r_rgba);
      return true;
    }
    /* A row with no band of its own lays the factor as a grey, which is what a graph with no
     * Color Ramp node reads: the factor into all three of an RGB. */
    r_rgba[0] = r_rgba[1] = r_rgba[2] = t;
    r_rgba[3] = 1.0f;
    return true;
  }
  if (generator.scalar_ramp_valid) {
    /* The channel's grey value ramp: red carries the value, the alpha stays one. */
    float rgba[4];
    BKE_colorband_evaluate(&generator.scalar_ramp, t, rgba);
    r_rgba[0] = r_rgba[1] = r_rgba[2] = rgba[0];
    r_rgba[3] = 1.0f;
    return true;
  }
  const float value = generator.scalar_start + (generator.scalar_end - generator.scalar_start) * t;
  r_rgba[0] = r_rgba[1] = r_rgba[2] = value;
  r_rgba[3] = 1.0f;
  return true;
}

const char *BKE_paint_layers_generator_gpu_mask_unsupported_reason(
    const PaintMaterialCompositeGradient &gradient)
{
  if (!gradient.enabled) {
    return nullptr;
  }
  if (gradient.projected) {
    /* A projected line reads the painted surface's frame once, into a buffer the CPU composite
     * samples; the mask pass evaluates the pattern at the canvas UV, so a projected item would be
     * laid at the wrong place. The whole stack falls back to the CPU that can render the frame. */
    return "a projected generator mask item is not laid by the GPU path";
  }
  switch (int(gradient.subtype)) {
    /* The kinds the mask shader ports: their whole factor is a formula of the parameters, a band
     * lookup and (for the mesh-map family) bilinear atlas reads. A Gradient whose payload lost its
     * band lays white on the CPU as well, which the shader's "no table" branch reproduces. */
    case MA_PAINT_LAYER_GENERATOR_GRADIENT:
      return nullptr;
    case MA_PAINT_LAYER_GENERATOR_CHECKER:
    case MA_PAINT_LAYER_GENERATOR_BRICK:
    case MA_PAINT_LAYER_GENERATOR_CURVATURE:
    case MA_PAINT_LAYER_GENERATOR_AMBIENT_OCCLUSION:
    case MA_PAINT_LAYER_GENERATOR_EDGE:
    case MA_PAINT_LAYER_GENERATOR_OBJECT_RANDOM:
    case MA_PAINT_LAYER_GENERATOR_FACING:
    case MA_PAINT_LAYER_GENERATOR_POSITION:
    case MA_PAINT_LAYER_GENERATOR_THICKNESS:
    case MA_PAINT_LAYER_GENERATOR_UV_BORDER:
    case MA_PAINT_LAYER_GENERATOR_MAGIC:
    /* The Perlin family and the compounds built on it: the mask shader ports the lookup3 hash and
     * the Perlin fractal sums of `BLI_noise.hh`, so these read the same octaves and seeded offsets
     * as the CPU factor. Wave reads the same fBm for its detail, and Dirt/Edge Wear/Dust read a
     * mesh-map atlas beside it. */
    case MA_PAINT_LAYER_GENERATOR_NOISE:
    case MA_PAINT_LAYER_GENERATOR_WAVE:
    case MA_PAINT_LAYER_GENERATOR_WEAVE:
    case MA_PAINT_LAYER_GENERATOR_GRUNGE:
    case MA_PAINT_LAYER_GENERATOR_DIRT:
    case MA_PAINT_LAYER_GENERATOR_EDGE_WEAR:
    case MA_PAINT_LAYER_GENERATOR_DUST:
      return nullptr;
    /* The Voronoi family has no GLSL port of `noise::fractal_voronoi_*` in the mask shader yet, so
     * a quiet black would be the only answer; the whole stack falls back to the CPU. */
    case MA_PAINT_LAYER_GENERATOR_VORONOI:
    case MA_PAINT_LAYER_GENERATOR_SCRATCHES:
      return "a Voronoi generator mask item has no GPU shader port yet";
    case MA_PAINT_LAYER_GENERATOR_NODE_GROUP:
      /* The node-group pattern has no CPU factor: the CPU answers it from the shader-bake map, which
       * a mask item reaches through the source path, not through this one. */
      return "a Node Group generator mask item has no pattern the mask pass could evaluate";
    default:
      return "an unknown generator mask item is not laid by the GPU path";
  }
}

/** How many generator payloads \a image_layers lays: a row, a correction and a mask item each
 * sample its line and ramp per texel, so their count is the part of an evaluation a line drag pays
 * for again on every step. */
int composite_stack_generator_count(Span<PaintMaterialCompositeImageLayer> image_layers)
{
  int count = 0;
  for (const PaintMaterialCompositeImageLayer &layer : image_layers) {
    if (layer.gradient.enabled) {
      count++;
    }
    for (const PaintMaterialCompositeCorrection &correction : layer.content_corrections) {
      if (correction.gradient.enabled) {
        count++;
      }
    }
    for (const PaintMaterialCompositeMaskItem &item : layer.mask_items) {
      if (item.gradient.enabled) {
        count++;
      }
    }
    if (layer.is_folder) {
      count += composite_stack_generator_count(
          Span<PaintMaterialCompositeImageLayer>(layer.children.data(),
                                                 int64_t(layer.children.size())));
    }
  }
  return count;
}

/**
 * Fold a generator into \a hash: every parameter moves the composited pixels. The payload, the
 * surface and the scalar ends belong to the Gradient; the subtype, the space and the schema's
 * parameters belong to every generator, and a colour ramp of its own to all but the Gradient.
 */
uint64_t composite_generator_hash(uint64_t hash, const PaintMaterialCompositeGradient &gradient)
{
  if (!gradient.enabled) {
    return hash;
  }
  hash = get_default_hash(hash,
                          gradient.color_channel,
                          int(gradient.subtype),
                          int(gradient.space),
                          int(gradient.payload.space));
  hash = get_default_hash(hash,
                          int(gradient.payload.type),
                          int(gradient.payload.repeat),
                          gradient.payload.start[0],
                          gradient.payload.start[1]);
  hash = get_default_hash(hash,
                          gradient.payload.start[2],
                          gradient.payload.end[0],
                          gradient.payload.end[1],
                          gradient.payload.end[2]);
  hash = get_default_hash(hash, BKE_paint_layers_gradient_midpoint_effective(gradient.payload));
  /* The approximate and exact variants must not share a cache entry. The content revision, unlike
   * the identity key, changes when a notifier forces the same object/UV/size surface to be
   * rebuilt. */
  hash = get_default_hash(hash,
                          gradient.surface_key,
                          gradient.approximate,
                          gradient.surface ? gradient.surface->revision : 0);
  /* The mesh-map generators' atlas: the key names the pixels the factor reads, so a re-bake of
   * the mesh map moves the hash like an edit of the row's own map does. */
  hash = get_default_hash(hash,
                          gradient.mesh_map_atlas.key.hash(),
                          gradient.mesh_map_atlas_secondary.key.hash());
  /* An atlas without this tile and a row without the atlas lay different pixels, although both
   * hash an empty secondary key: the missing-tile answer rides the hash of its own. */
  hash = get_default_hash(hash, gradient.mesh_map_atlas_secondary_missing_tile);
  /* The curvature ladder's copies are pixels the factor reads: a re-bake of a level moves the
   * hash the way the atlas' own does. */
  for (const PaintMaterialMeshMapAtlasRef &level : gradient.mesh_map_levels) {
    hash = get_default_hash(hash, level.key.hash());
  }
  hash = get_default_hash(hash,
                          gradient.scalar_start,
                          gradient.scalar_end,
                          gradient.width,
                          gradient.height);
  hash = get_default_hash(hash, gradient.scalar_ramp_valid);
  if (gradient.scalar_ramp_valid) {
    hash = get_default_hash(hash, BKE_paint_layers_gradient_ramp_hash(gradient.scalar_ramp));
  }
  /* Only the Gradient reads a band out of its payload; the other generators use the item's own
   * \a color_ramp, which a row's Color Ramp editor writes. */
  hash = get_default_hash(hash, gradient.color_ramp_valid);
  if (gradient.color_ramp_valid) {
    hash = get_default_hash(hash, paint_layer_ramp_hash(gradient.color_ramp));
  }
  if (gradient.projected) {
    /* A projected line reads the frame, so the frame's every value moves the cached pixels. */
    hash = composite_projection_hash(hash, gradient.projection);
  }
  hash = get_default_hash(hash, BKE_paint_layers_gradient_ramp_hash(gradient.payload.ramp));
  if (gradient.subtype != MA_PAINT_LAYER_GENERATOR_GRADIENT) {
    /* Every schema parameter reaches a factor of the composite, so every one has to move the
     * hash. Trailing slots stay zero for the kinds with fewer parameters, which costs a few
     * multiplications and saves the hash from having to know each schema's length. */
    for (const float param : gradient.params) {
      hash = get_default_hash(hash, param);
    }
  }
  return hash;
}

}  // namespace blender
