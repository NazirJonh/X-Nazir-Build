/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * What a Paint Layers row depends on. #paint_layer_dependencies is the single place that knows
 * which ID pointers a row holds, so the ID walk, the map collection and the map copy read one
 * list instead of each repeating the row's layout. A new kind registers its IDs here once.
 */

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "BLI_function_ref.hh"
#include "BLI_math_base_safe.h"
#include "BLI_math_vector_types.hh"
#include "BLI_span.hh"
#include "BLI_vector.hh"

#include "DNA_ID.h"
#include "DNA_material_types.h"
#include "DNA_scene_types.h"

#include "BKE_lib_query.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_generator_registry.hh"

/* Re-exports the shared filter formulas and parameter layouts, so callers keep one include. */
#include "../paint_layer_formula.hh"

namespace blender {

struct BlendDataReader;
struct BlendWriter;

enum class PaintLayerDependencyKind : uint8_t {
  /* A channel's paint map. */
  ImageMap = 0,
  /**
   * A map of the row's bake cache: generated from the description, so it is never packed on save
   * and a copy of the material gets its own.
   */
  BakeCache = 1,
  /** The material a Material row reads: a user of that material, never a map to paint. */
  SourceMaterial = 2,
  /**
   * The PaintVector container a Curve Patch row owns: its curves are the row's content, so it is
   * a dependency the way a source is, and the row's bake digests it.
   */
  CurvePatchVectors = 3,
  /** The brush snapshot a Curve Patch row owns (the row's tool state, digested by the bake). */
  BrushPreset = 4,
  /**
   * The object whose space a projected row's frame is placed in (usually an Empty). A user of the
   * object, never a map to paint; its transform reaches the shader through the node's ID
   * reference.
   */
  ProjectionObject = 5,
  /**
   * The Text object a Text Decal row bakes its raster from. A user of the object, never a map to
   * paint: its content only decides the pixels of the row's maps, so a change of it invalidates
   * the pixels and the ownership, not the shape of the generated graph.
   */
  TextDecalObject = 6,
  /**
   * The coverage map a Text Decal effect rasterizes its text into. Owned like a bake cache map:
   * its pixels are made from the Text object, so they invalidate the pixels but never the shape of
   * the generated graph, and it is never a stroke target.
   */
  TextDecalCoverage = 7,
  /**
   * The node tree a node-group kind reads as its definition: a shader tree shared by every
   * instance of the definition. The row is one of its users, the pointer is remapped on file read
   * and a copy takes its own user; an edit of the tree is topology, since the interface is the
   * row's parameter schema.
   */
  DefinitionTree = 8,
  /**
   * The mesh object whose space a Text Decal's 3D bend curve is written in. A user of the object,
   * never a map to paint: its transform changes where the projected curve lands, so it invalidates
   * pixels, not the shape of the generated graph.
   */
  TextDecalBendObject = 9,
};

/** What a change to the dependency invalidates. */
enum PaintLayerDependencyInfluence : uint8_t {
  PAINT_LAYER_DEP_TOPOLOGY = 1 << 0,
  PAINT_LAYER_DEP_PIXELS = 1 << 1,
  PAINT_LAYER_DEP_OWNERSHIP = 1 << 2,
};

struct PaintLayerDependency {
  /** Address of the pointer: the ID walk and the copy remap rewrite it in place. */
  ID **slot;
  PaintLayerDependencyKind kind;
  uint8_t influence;
  /** The channel the ID belongs to, or -1. */
  int8_t channel;
};

/* -------------------------------------------------------------------- */
/** \name Kind registry
 *
 * A row's kind is the pair (#MaterialPaintLayer::source, #MaterialPaintLayer::kind_subtype). The
 * table answers what a kind is and where it may sit; the behavior the generator and the CPU stack
 * share moves in here kind by kind, so a new kind is one entry rather than a branch per consumer.
 * \{ */

enum class PaintLayerKindCategory : uint8_t {
  /** Produces its own colour and coverage. */
  Source,
  /** Reads what is below it and changes it; produces no colour of its own. */
  Operator,
  /** Holds a stack of rows and lays their isolated result. */
  Container,
};

/** Bits of #PaintLayerKindInfo::allowed_roles, one per #eMaterialPaintLayerRole. */
inline constexpr uint8_t paint_layer_role_bit(const int role)
{
  return uint8_t(1u << role);
}

/**
 * The roles a kind that lays its own colour may take: a row of the stack, a content correction and
 * a mask item. The kinds that only read or only mask override it in the registry. Shared with the
 * generator schemas, which live in their own translation unit.
 */
inline constexpr uint8_t paint_layer_all_roles =
    paint_layer_role_bit(MA_PAINT_LAYER_ROLE_LAYER) |
    paint_layer_role_bit(MA_PAINT_LAYER_ROLE_EFFECT) |
    paint_layer_role_bit(MA_PAINT_LAYER_ROLE_MASK_ITEM);

enum class PaintLayerKindParamType : uint8_t {
  /** A float slider, the original and still most common kind. */
  Float = 0,
  /** An integer, stored in the row's system properties. */
  Int,
  /** An integer chosen from a fixed list; #PaintLayerKindParam::enum_items names the choices. */
  Enum,
  /** Four floats (RGB + alpha), stored as an array property. */
  Color,
  /** A ColorBand, kept in #MaterialPaintLayer::ramp rather than in the properties. */
  Ramp,
  /** An on/off checkbox, stored as an #IDP_BOOLEAN in the row's system properties. */
  Bool,
  /** A CurveMapping, kept in #MaterialPaintLayer::curves rather than in the properties. */
  Curves,
  /** A #MaterialPaintLayerColorBalance, kept in #MaterialPaintLayer::color_balance. */
  ColorBalance,
  /** A #MaterialPaintLayerChannelMixer, kept in #MaterialPaintLayer::channel_mixer. */
  ChannelMixer,
  /**
   * A float 3-vector (an offset, a direction, a location), stored as an array property like a
   * #Color is. The parameter packing widens it to three consecutive slots the way a Color is
   * widened, so a consumer that reads by schema index needs no new case.
   */
  Vector,
};

/**
 * The lifecycle of one kind of row payload (a color balance, a channel mixer): where the row's
 * pointer lives, and how to create, copy, hash, write and read the value behind it. The registry in
 * `paint_layers_kind.cc` is the one list a consumer walks, so a new payload is an entry there and a
 * kind's schema entry, not a branch in every copy, file and bake path.
 */
struct PaintLayerPayloadInfo {
  PaintLayerKindParamType type;
  /** Offset of the payload pointer in #MaterialPaintLayer, from `offsetof`. */
  size_t offset;
  void *(*create)();
  void (*destroy)(void *payload);
  void *(*copy)(const void *payload);
  uint64_t (*hash)(const void *payload);
  void (*write)(BlendWriter *writer, const void *payload);
  void (*read)(BlendDataReader *reader, void **slot);
  /** How an edit of the payload tags the material; null for a payload with no value edit. */
  void (*edited)(Material &ma);
};

/** One choice of an #PaintLayerKindParamType::Enum parameter. */
struct PaintLayerKindEnumItem {
  int value;
  const char *identifier;
  const char *label;
};

/**
 * One parameter of a kind. The schema lives with the kind; the value lives in the row's
 * #MaterialPaintLayer::system_properties under #name, and reads as the default while unset, so a
 * row never has to carry parameters it did not change.
 *
 * The fields after #max are type-specific and default to a plain float, so a kind that has only
 * float parameters writes the same five-field initializer it always did. A ramp has no value in
 * the properties: #MaterialPaintLayer::ramp holds it.
 */
struct PaintLayerKindParam {
  const char *name;
  const char *label;
  float default_value;
  float min;
  float max;
  PaintLayerKindParamType type = PaintLayerKindParamType::Float;
  /** The choices of an #PaintLayerKindParamType::Enum parameter, or null. */
  const PaintLayerKindEnumItem *enum_items = nullptr;
  int enum_items_num = 0;
  /** The default of a Color parameter. */
  float default_color[4] = {0.0f, 0.0f, 0.0f, 1.0f};
};

/** What a kind is, as far as the rules shared by the generator and the CPU stack care. */
enum PaintLayerKindFlag : uint32_t {
  /**
   * The kind lays the value it stores while it has no map (a Fill): a live record alone makes it
   * take part, as a correction it lays its flat colour, as a mask item its flat grey.
   */
  PAINT_LAYER_KIND_FLAT_VALUE = 1 << 0,
  /**
   * The kind changes the colour it reads instead of laying one of its own (a filter): as a
   * correction it works on its row's colour, as a layer on the stack below it, as a mask item on
   * the coverage so far. It owns no map and takes part through its channel records only.
   */
  PAINT_LAYER_KIND_ACTS_ON_BELOW = 1 << 1,
  /**
   * A map-driven mask coverage operator (Color ID, UV Island): it lays `match` from the map of its
   * Base Color record over the coverage below it, `cov = lerp(cov_below, cov_below * match,
   * opacity)`. Unlike #PAINT_LAYER_KIND_ACTS_ON_BELOW it owns a map, and unlike a laid mask item it
   * takes part whenever its element is enabled: a missing map samples as `match = 0` instead of
   * dropping the operator out. Its Base Color record is structural -- no user channel switch -- so
   * the element's visibility is the only thing that turns it on or off.
   */
  PAINT_LAYER_KIND_MAP_COVERAGE = 1 << 2,
  /**
   * The kind reads another ID instead of owning a map (a Material row): it has no channel records
   * of its own, so a stroke has nothing to write into and a new record would be one the kind never
   * reads. What it shows is decided from that ID, not from the row.
   */
  PAINT_LAYER_KIND_READS_SOURCE = 1 << 3,
  /**
   * An Anchor Point: an inert marker inside a row's effects or mask stack. It produces nothing of
   * its own; it publishes the slice of the row it sits in to every reader that names its marker.
   * The list it sits in decides whether it publishes content or the mask.
   */
  PAINT_LAYER_KIND_ANCHOR_POINT_MARK = 1 << 4,
  /**
   * An Anchor Point Reader: it lays the slice a marker publishes instead of owning a map. Like a
   * row that reads another material it has no channel records of its own; unlike one it reads the
   * same material, so it is not #PAINT_LAYER_KIND_READS_SOURCE (which is tied to
   * #MaterialPaintLayer::material).
   */
  PAINT_LAYER_KIND_READS_ANCHOR_POINT = 1 << 5,
  /**
   * The kind produces its colour and coverage procedurally (a Gradient): a live channel record
   * makes it take part, even without a map or a flat value. It owns no map, so a stroke has nothing
   * to write into; its values are its kind's payload and its channel records' endpoints.
   */
  PAINT_LAYER_KIND_GENERATES = 1 << 6,
  /**
   * A CPU-computed effect: the live graph cannot reproduce its result, so the effect cache computes
   * it for the CPU composite and the bake, and a row that carries one is baked for the live graph,
   * whatever its bake mode. A Blur is one because it reads a neighbourhood the graph has no node
   * for; a Noise is another because the graph's White Noise and the CPU hash are different
   * sequences. Such a kind exists only as a correction of a row's colour. The kernel reads no ID,
   * so the flag changes no dependency walk.
   */
  PAINT_LAYER_KIND_NEEDS_BAKE = 1 << 7,
  /**
   * A filter that reads the encoding of a Normal channel as numbers, not as a direction (a Normal
   * Convert), or lays a normal of its own (a Height To Normal): the only filters such a channel may
   * carry, where every other filter would corrupt the vector. Past the eighth bit, which is why the
   * flags are wider than a byte.
   */
  PAINT_LAYER_KIND_NORMAL_SAFE = 1 << 8,
  /**
   * A pointwise filter the combined preview shader has no branch for (a Deband, which needs the
   * texel coordinates, or a Normal Convert). The gather refuses the GPU path and falls back to the
   * CPU, so a new such kind cannot be silently shaded as a no-op.
   */
  PAINT_LAYER_KIND_NO_GPU_BRANCH = 1 << 9,
  /**
   * A #PAINT_LAYER_KIND_NEEDS_BAKE effect whose result the combined preview computes on the GPU: an
   * effect pass lays it into the GPU effect cache and the correction pass reads the result back, so
   * the stack no longer falls to the CPU. Every other such kind (a Fill Area, a Color Match) still
   * refuses the GPU path until its pass exists, so a phase adds the flag rather than editing the
   * refusal.
   *
   * The flag says nothing about the bake or the live graph: the row is still baked for those, and
   * the CPU kernel is still what the bake and the render read.
   */
  PAINT_LAYER_KIND_GPU_COMPUTED = 1 << 10,
  /**
   * A #PAINT_LAYER_KIND_NEEDS_BAKE kind whose kernel can leave a grey input colored (a Noise off
   * its monochrome mode, a Glow, a Color Match): laid as a mask item, its result is brought back
   * through the luminance, so the item lays one grey. The kind table decides, the way it decides
   * every other property of a kind, so a new kind cannot lay a colored mask silently.
   */
  PAINT_LAYER_KIND_MASK_NEEDS_LUMA = 1 << 11,
  /**
   * A transform effect (a Transform Mapping, a Mirror): it lays no colour and corrects none.
   * Instead it transforms the UV the row it hangs on reads its content at: every map the owner
   * samples goes through the effect's fold and transform first, wherever that read happens (the
   * generated graph's read sites, the CPU composite's resample and the combined preview's
   * #sample_map). It owns no map, and its parameters are its kind's schema, so it carries no
   * channel records and takes part through the owner's reads alone. Not
   * #PAINT_LAYER_KIND_ACTS_ON_BELOW: the pointwise correction path has nothing to do here, and a
   * kind without the flag is never asked to correct a colour.
   */
  PAINT_LAYER_KIND_TRANSFORMS_INPUT = 1 << 12,
  /**
   * The kind owns a map whose content is placed by the row's own projection frame rather than the
   * UV it would be painted at. A Text Decal is the first: its raster lives in the row's channel
   * maps, but the frame is what places the text on the surface. The generator and the CPU stack
   * read the map like any other; only the projection rules and the stroke target have to know.
   */
  PAINT_LAYER_KIND_PROJECTS_OWN_MAP = 1 << 13,
  /**
   * The kind owns a map that is generated from something else (a Text Decal's raster), so a stroke
   * would only be overwritten by the next regeneration. The target resolve refuses it in Content
   * and Mask mode alike with #PaintLayersTargetStatus::RowTakesNoStrokes.
   */
  PAINT_LAYER_KIND_NO_STROKES = 1 << 14,
  /**
   * A #PAINT_LAYER_KIND_NEEDS_BAKE effect whose result is a layer with an alpha of its own (a Drop
   * Shadow: straight colour, premultiplied in the effect cache's buffer, and the alpha it covers
   * by) instead of a colour only. The spreading kinds set it too -- Blur, Blur Directional and Glow
   * blur or lift the content alpha along with the colour, so the spread extends the row's coverage
   * instead of fading inside the original shape. Laid over a row it is a correction with a map
   * alpha: `f = opacity x alpha(map)` raises the row's coverage and content alpha, so it shows where
   * the row has none. Every kind without the flag keeps a colour-only result and an alpha of one. A
   * mask item takes no part in it: a mask effect's buffer has no alpha to cast from or to lay.
   */
  PAINT_LAYER_KIND_RESULT_HAS_ALPHA = 1 << 15,
  /**
   * A #PAINT_LAYER_KIND_NEEDS_BAKE effect whose result at a texel is fed by the whole canvas (a
   * distance field, a flood, a whole-canvas statistic) or by the canvas size (a block grid, the UV
   * a slot is sampled at, a world scale), so a stroke elsewhere moves it and the coverage culling
   * cannot skip its bake. #BKE_paint_layers_effect_reach reads this flag instead of naming the
   * kinds in its own list, so a new such kind sets the flag here -- the one place -- and a plan
   * evaluated at a one-texel bound can no longer classify it as pointwise by accident.
   *
   * This flag and #PAINT_LAYER_KIND_EFFECT_REGION_EXACT are orthogonal: this one is about
   * bake-culling reach (does a stroke elsewhere invalidate the result?), while REGION_EXACT is
   * about the geometry of the cache patch (can the kernel run on a small buffer?). A flood kind
   * such as Fill Area or Bevel needs the whole canvas to compute its result (hence WHOLE_MAP) yet
   * its CPU kernel is a local function of the buffer coordinates it receives (hence REGION_EXACT).
   * The compatibility of both flags on the same kind is confirmed in patch 02, which introduces
   * #paint_layer_effect_region_update_supported.
   */
  PAINT_LAYER_KIND_EFFECT_WHOLE_MAP = 1 << 16,
  /**
   * A #PAINT_LAYER_KIND_NEEDS_BAKE effect whose CPU kernel is a local function of the buffer
   * coordinates it is given: the region patch can run the whole kernel over a small buffer and copy
   * the interior back. The kinds that read the absolute texel coordinates or the buffer's own size
   * (a Noise's texel hash, a Pixelate's block grid, a Channel Split's UV, a Blur Slope's driver)
   * leave it off; a new effect kind leaves it off until proven local, which refuses the region
   * patch rather than laying a shifted result. The parameterizations that break the locality are
   * not the flag's to name: a Color Match's picked variation and a Height To Normal's world units
   * stay parameterized checks at the region gate
   * (#paint_layer_effect_region_update_supported).
   *
   * This flag and #PAINT_LAYER_KIND_EFFECT_WHOLE_MAP are orthogonal: see that flag's doc for the
   * reasoning.
   */
  PAINT_LAYER_KIND_EFFECT_REGION_EXACT = 1 << 17,
  /**
   * The kind's parameter schema lives on the definition the row reads rather than in the registry
   * table: a node-group kind's parameters are its tree's interface sockets, a chain's are the
   * exposed parameters of the definition's members. The static entry carries the flags, roles and
   * name that are true of every instance; the schema comes from #paint_layer_kind_of reading
   * #MaterialPaintLayer::kind_tree (or #MaterialPaintLayer::material for a chain) through the
   * dynamic descriptor. A caller that holds no row -- the add menus, the RNA enum tables -- sees
   * the static entry's empty schema, which is the truth it can state.
   */
  PAINT_LAYER_KIND_DYNAMIC_SCHEMA = 1 << 18,
};

struct PaintLayerKindInfo {
  /** Registry key: #MaterialPaintLayer::source and #MaterialPaintLayer::kind_subtype. */
  int8_t source;
  int16_t subtype;
  const char *name;
  PaintLayerKindCategory category;
  /** The roles the kind may take, from #paint_layer_role_bit. */
  uint8_t allowed_roles;
  /** The kind's parameters in a fixed order, or null for a kind with none. */
  const PaintLayerKindParam *params = nullptr;
  int params_num = 0;
  /** #PaintLayerKindFlag bits. */
  uint32_t flags = 0;
  /**
   * Whether the kind's map may be a stroke target. A #PAINT_LAYER_KIND_MAP_COVERAGE kind whose map
   * is reference-only (Color ID: an external ID Map) reports false, so the target resolve and the UI
   * refuse to select it for painting. Meaningless for a kind that owns no map.
   */
  bool map_paintable = false;
  /**
   * Why the kind takes no stroke (#PAINT_LAYER_KIND_NO_STROKES), for the UI that refuses one; null
   * for a kind whose maps a stroke may write. A new generated kind sets its own reason here instead
   * of adding an `if (source == ...)` at every refusal site.
   */
  const char *no_stroke_reason = nullptr;
  /**
   * The kind reads the image assigned to the row's #MaterialPaintLayer::effect_image (a Channel
   * Split's source map). The slot is the row's one image: the dependency walk reports it, the effect
   * cache keys on it and the UI offers the drop, all asking this one field, so a kind that reads
   * nothing answers null whatever a stale pointer holds.
   */
  bool reads_image_slot = false;
  /**
   * The channel whose content the kind reads as its input, when that is not the channel it works
   * in: a Height To Normal reads the Height, a Normal to Mask the Normal. -1 for a kind whose
   * input is the channel it hangs on. The one field the input describe, the filters rule and the
   * bake's canvas size ask, so a cross-channel kind is one registry entry rather than a branch per
   * consumer.
   */
  int8_t reads_channel = -1;
  /**
   * The kind lays into the colour channels alone, never into the channel it reads (a Normal to
   * Mask: its kernel consumes the normal's encoding and lays a grey). The record of the channel it
   * reads is then the input's switch -- an ordinary channel record the user toggles, added beside
   * the output ones -- rather than the row's content, so the filters rule and the add take their
   * input's existence from that record being live. A kind whose output does include the channel it
   * reads (a Height To Normal, which lays a Normal) keeps this off: its input is the row's content
   * and answers for itself.
   */
  bool writes_only_colour_channels = false;
};

/* The shared filter parameter layouts live in `paint_layer_formula.hh`. */

/** The positions of the Color Ramp filter's parameters in its schema; the ramp payload is last. */
enum PaintLayerColorRampParam : int {
  /** 0 ignores the alpha of the ramp stop, 1 multiplies the filter's strength by it. */
  PAINT_LAYER_COLOR_RAMP_AFFECT_ALPHA = 0,
  PAINT_LAYER_COLOR_RAMP_PARAM_NUM = 2,
};

/**
 * The positions of the Color Balance filter's folded triples in the 12-float layout the CPU
 * composite, the generated graph and the GPU push constants share: A is the slope of the linear
 * part, B its offset and E the power's exponent; each lands in the `.xyz` of its own float4.
 */
enum PaintLayerColorBalanceParam : int {
  PAINT_LAYER_COLOR_BALANCE_A = 0,
  PAINT_LAYER_COLOR_BALANCE_B = 4,
  PAINT_LAYER_COLOR_BALANCE_E = 8,
  /** The length the folded array needs; the triples' fourths ([3], [7], [11]) stay unused. */
  PAINT_LAYER_COLOR_BALANCE_FOLDED_NUM = 12,
};

/**
 * The three folded triples the Color Balance filter reads (A: slope/gain, B: offset/lift,
 * E: power/gamma).
 */
struct PaintLayerColorBalanceTriple {
  const char *suffix;
  int position;
};
inline constexpr int PAINT_LAYER_COLOR_BALANCE_TRIPLE_NUM = 3;
inline constexpr PaintLayerColorBalanceTriple
    PAINT_LAYER_COLOR_BALANCE_TRIPLES[PAINT_LAYER_COLOR_BALANCE_TRIPLE_NUM] = {
        {"Balance A", PAINT_LAYER_COLOR_BALANCE_A},
        {"Balance B", PAINT_LAYER_COLOR_BALANCE_B},
        {"Balance E", PAINT_LAYER_COLOR_BALANCE_E},
};

/**
 * The slots every generator's schema starts with, ahead of its own parameters: the placement of
 * the pattern. They are the positions of #eMaterialPaintLayerGeneratorParam, kept here so the code
 * that reads a placement names them without the DNA prefix.
 */
enum PaintLayerGeneratorPlacementParam : int {
  PAINT_LAYER_GEN_SPACE = MA_PAINT_LAYER_GENERATOR_PARAM_SPACE,
  PAINT_LAYER_GEN_SCALE = MA_PAINT_LAYER_GENERATOR_PARAM_SCALE,
  PAINT_LAYER_GEN_SCALE_Y = MA_PAINT_LAYER_GENERATOR_PARAM_SCALE_Y,
  PAINT_LAYER_GEN_ROTATION = MA_PAINT_LAYER_GENERATOR_PARAM_ROTATION,
  PAINT_LAYER_GEN_OFFSET_X = MA_PAINT_LAYER_GENERATOR_PARAM_OFFSET_X,
  PAINT_LAYER_GEN_OFFSET_Y = MA_PAINT_LAYER_GENERATOR_PARAM_OFFSET_Y,
  PAINT_LAYER_GEN_SEED = MA_PAINT_LAYER_GENERATOR_PARAM_SEED,
  PAINT_LAYER_GEN_SCALE_LOCK = MA_PAINT_LAYER_GENERATOR_PARAM_SCALE_LOCK,
  PAINT_LAYER_GEN_PLACEMENT_NUM = MA_PAINT_LAYER_GENERATOR_PARAM_PLACEMENT_NUM,
};

/** The choices of a generator's #PAINT_LAYER_GEN_SPACE parameter, the codes of its own enum. */
enum PaintLayerGeneratorSpace : int {
  PAINT_LAYER_GEN_SPACE_UV = MA_PAINT_LAYER_GRADIENT_SPACE_UV,
  PAINT_LAYER_GEN_SPACE_OBJECT = MA_PAINT_LAYER_GRADIENT_SPACE_OBJECT,
  PAINT_LAYER_GEN_SPACE_GENERATED = MA_PAINT_LAYER_GRADIENT_SPACE_GENERATED,
};

/** The off/on switch every boolean parameter of a generator's schema carries. */
enum PaintLayerGeneratorSwitch : int {
  PAINT_LAYER_GEN_OFF = 0,
  PAINT_LAYER_GEN_ON = 1,
};

/** The positions of the Noise generator's parameters in its schema; the ramp is last. */
enum PaintLayerGeneratorNoiseParam : int {
  /** The octave sum, one of the Noise node's own #eNodeNoiseTexture_Type codes. */
  PAINT_LAYER_GEN_NOISE_TYPE = PAINT_LAYER_GEN_PLACEMENT_NUM,
  /** Whether the sum is normalized to 0..1, the Noise node's own switch. */
  PAINT_LAYER_GEN_NOISE_NORMALIZE,
  PAINT_LAYER_GEN_NOISE_DETAIL,
  PAINT_LAYER_GEN_NOISE_ROUGHNESS,
  PAINT_LAYER_GEN_NOISE_LACUNARITY,
  PAINT_LAYER_GEN_NOISE_DISTORTION,
  /** The per-octave offset the ridged, hybrid and hetero-terrain sums read. */
  PAINT_LAYER_GEN_NOISE_OFFSET,
  /** The extra multiplier the ridged and hybrid sums read. */
  PAINT_LAYER_GEN_NOISE_GAIN,
  /** The shared global post controls, before the ramp. */
  PAINT_LAYER_GEN_NOISE_GLOBAL_BLUR,
  PAINT_LAYER_GEN_NOISE_GLOBAL_BALANCE,
  PAINT_LAYER_GEN_NOISE_GLOBAL_CONTRAST,
  PAINT_LAYER_GEN_NOISE_GLOBAL_INVERT,
  /** The colour ramp of a colour channel, in #MaterialPaintLayer::ramp. */
  PAINT_LAYER_GEN_NOISE_RAMP,
  PAINT_LAYER_GEN_NOISE_PARAM_NUM,
};
static_assert(PAINT_LAYER_GEN_NOISE_PARAM_NUM <= PAINT_LAYER_GENERATOR_PARAM_MAX);

/** The positions of the Voronoi generator's parameters in its schema; the ramp is last. */
enum PaintLayerGeneratorVoronoiParam : int {
  /** One of the Voronoi node's own #eNodeVoronoi_Type codes. */
  PAINT_LAYER_GEN_VORONOI_FEATURE = PAINT_LAYER_GEN_PLACEMENT_NUM,
  /** The distance metric, a #eNodeVoronoi_Dist code. */
  PAINT_LAYER_GEN_VORONOI_DISTANCE,
  PAINT_LAYER_GEN_VORONOI_RANDOMNESS,
  /** Whether the ramp reads the distance or the cell's own colour. */
  PAINT_LAYER_GEN_VORONOI_OUTPUT,
  PAINT_LAYER_GEN_VORONOI_DETAIL,
  PAINT_LAYER_GEN_VORONOI_ROUGHNESS,
  PAINT_LAYER_GEN_VORONOI_LACUNARITY,
  /** The falloff of a smooth F1, the Voronoi node's own smoothing. */
  PAINT_LAYER_GEN_VORONOI_SMOOTHNESS,
  /** The Minkowski exponent, read only under that metric. */
  PAINT_LAYER_GEN_VORONOI_EXPONENT,
  /** The shared global post controls, before the ramp. */
  PAINT_LAYER_GEN_VORONOI_GLOBAL_BLUR,
  PAINT_LAYER_GEN_VORONOI_GLOBAL_BALANCE,
  PAINT_LAYER_GEN_VORONOI_GLOBAL_CONTRAST,
  PAINT_LAYER_GEN_VORONOI_GLOBAL_INVERT,
  PAINT_LAYER_GEN_VORONOI_RAMP,
  PAINT_LAYER_GEN_VORONOI_PARAM_NUM,
};
static_assert(PAINT_LAYER_GEN_VORONOI_PARAM_NUM <= PAINT_LAYER_GENERATOR_PARAM_MAX);

/** What the Voronoi generator lays where its ramp would otherwise index. */
enum PaintLayerGeneratorVoronoiOutput : int {
  /** The distance through the ramp, the grey the pattern is made of. */
  PAINT_LAYER_GEN_VORONOI_OUTPUT_VALUE = 0,
  /** The cell's hashed colour, which no ramp could express. */
  PAINT_LAYER_GEN_VORONOI_OUTPUT_CELL_COLOR = 1,
};

/** The positions of the Checker generator's parameters in its schema. */
enum PaintLayerGeneratorCheckerParam : int {
  /** The checker has no pattern parameter of its own beyond the shared global controls. */
  PAINT_LAYER_GEN_CHECKER_GLOBAL_BLUR = PAINT_LAYER_GEN_PLACEMENT_NUM,
  PAINT_LAYER_GEN_CHECKER_GLOBAL_BALANCE,
  PAINT_LAYER_GEN_CHECKER_GLOBAL_CONTRAST,
  PAINT_LAYER_GEN_CHECKER_GLOBAL_INVERT,
  PAINT_LAYER_GEN_CHECKER_RAMP,
  PAINT_LAYER_GEN_CHECKER_PARAM_NUM,
};
static_assert(PAINT_LAYER_GEN_CHECKER_PARAM_NUM <= PAINT_LAYER_GENERATOR_PARAM_MAX);

/** The positions of the Brick generator's parameters in its schema; the ramp is last. */
enum PaintLayerGeneratorBrickParam : int {
  /** How far a row shifts along X, as a fraction of a brick's width. */
  PAINT_LAYER_GEN_BRICK_OFFSET = PAINT_LAYER_GEN_PLACEMENT_NUM,
  /** Every how many rows the shift applies. */
  PAINT_LAYER_GEN_BRICK_OFFSET_FREQUENCY,
  /** How much the rows where the shift applies are squashed. */
  PAINT_LAYER_GEN_BRICK_SQUASH,
  PAINT_LAYER_GEN_BRICK_SQUASH_FREQUENCY,
  PAINT_LAYER_GEN_BRICK_MORTAR_SIZE,
  PAINT_LAYER_GEN_BRICK_MORTAR_SMOOTH,
  /** Where a brick's tint sits between the two colours of the hash. */
  PAINT_LAYER_GEN_BRICK_BIAS,
  PAINT_LAYER_GEN_BRICK_WIDTH,
  PAINT_LAYER_GEN_BRICK_ROW_HEIGHT,
  PAINT_LAYER_GEN_BRICK_GLOBAL_BLUR,
  PAINT_LAYER_GEN_BRICK_GLOBAL_BALANCE,
  PAINT_LAYER_GEN_BRICK_GLOBAL_CONTRAST,
  PAINT_LAYER_GEN_BRICK_GLOBAL_INVERT,
  PAINT_LAYER_GEN_BRICK_RAMP,
  PAINT_LAYER_GEN_BRICK_PARAM_NUM,
};
static_assert(PAINT_LAYER_GEN_BRICK_PARAM_NUM <= PAINT_LAYER_GENERATOR_PARAM_MAX);

/** The positions of the Wave generator's parameters in its schema; the ramp is last. */
enum PaintLayerGeneratorWaveParam : int {
  /** Bands or rings, a #eNodeWave_Type code. */
  PAINT_LAYER_GEN_WAVE_TYPE = PAINT_LAYER_GEN_PLACEMENT_NUM,
  /** The axis the bands run along, a #eNodeWave_BandsDir code. */
  PAINT_LAYER_GEN_WAVE_BANDS_DIRECTION,
  /** The axis the rings open around, a #eNodeWave_RingsDir code. */
  PAINT_LAYER_GEN_WAVE_RINGS_DIRECTION,
  /** The profile across an iso-line, a #eNodeWave_Profile code. */
  PAINT_LAYER_GEN_WAVE_PROFILE,
  PAINT_LAYER_GEN_WAVE_DISTORTION,
  PAINT_LAYER_GEN_WAVE_DETAIL,
  PAINT_LAYER_GEN_WAVE_DETAIL_SCALE,
  PAINT_LAYER_GEN_WAVE_DETAIL_ROUGHNESS,
  /** Where the wave starts along its direction. */
  PAINT_LAYER_GEN_WAVE_PHASE_OFFSET,
  PAINT_LAYER_GEN_WAVE_GLOBAL_BLUR,
  PAINT_LAYER_GEN_WAVE_GLOBAL_BALANCE,
  PAINT_LAYER_GEN_WAVE_GLOBAL_CONTRAST,
  PAINT_LAYER_GEN_WAVE_GLOBAL_INVERT,
  PAINT_LAYER_GEN_WAVE_RAMP,
  PAINT_LAYER_GEN_WAVE_PARAM_NUM,
};
static_assert(PAINT_LAYER_GEN_WAVE_PARAM_NUM <= PAINT_LAYER_GENERATOR_PARAM_MAX);

/** The positions of the Scratches generator's parameters in its schema; the ramp is last. */
enum PaintLayerGeneratorScratchesParam : int {
  /** Half the width of a scratch, in the pattern's own units. */
  PAINT_LAYER_GEN_SCRATCHES_WIDTH = PAINT_LAYER_GEN_PLACEMENT_NUM,
  /** How far past the width the edge fades; zero is a hard line. */
  PAINT_LAYER_GEN_SCRATCHES_SOFTEN,
  /** How much the cells stretch along Y, so an edge becomes a long scratch. */
  PAINT_LAYER_GEN_SCRATCHES_STRETCH,
  PAINT_LAYER_GEN_SCRATCHES_RANDOMNESS,
  PAINT_LAYER_GEN_SCRATCHES_DETAIL,
  PAINT_LAYER_GEN_SCRATCHES_ROUGHNESS,
  PAINT_LAYER_GEN_SCRATCHES_LACUNARITY,
  PAINT_LAYER_GEN_SCRATCHES_GLOBAL_BLUR,
  PAINT_LAYER_GEN_SCRATCHES_GLOBAL_BALANCE,
  PAINT_LAYER_GEN_SCRATCHES_GLOBAL_CONTRAST,
  PAINT_LAYER_GEN_SCRATCHES_GLOBAL_INVERT,
  PAINT_LAYER_GEN_SCRATCHES_RAMP,
  PAINT_LAYER_GEN_SCRATCHES_PARAM_NUM,
};
static_assert(PAINT_LAYER_GEN_SCRATCHES_PARAM_NUM <= PAINT_LAYER_GENERATOR_PARAM_MAX);

/** The positions of the Weave generator's parameters in its schema; the ramp is last. */
enum PaintLayerGeneratorWeaveParam : int {
  /** The over/under step of the threads. */
  PAINT_LAYER_GEN_WEAVE_PATTERN = PAINT_LAYER_GEN_PLACEMENT_NUM,
  /** The width of a thread within its cell. */
  PAINT_LAYER_GEN_WEAVE_THREAD_WIDTH,
  /** The gap left between two threads of the same direction. */
  PAINT_LAYER_GEN_WEAVE_GAP,
  /** How far the edge of a thread fades. */
  PAINT_LAYER_GEN_WEAVE_SOFTEN,
  /** How far a noise shifts the threads off their grid. */
  PAINT_LAYER_GEN_WEAVE_JITTER,
  PAINT_LAYER_GEN_WEAVE_GLOBAL_BLUR,
  PAINT_LAYER_GEN_WEAVE_GLOBAL_BALANCE,
  PAINT_LAYER_GEN_WEAVE_GLOBAL_CONTRAST,
  PAINT_LAYER_GEN_WEAVE_GLOBAL_INVERT,
  PAINT_LAYER_GEN_WEAVE_RAMP,
  PAINT_LAYER_GEN_WEAVE_PARAM_NUM,
};
static_assert(PAINT_LAYER_GEN_WEAVE_PARAM_NUM <= PAINT_LAYER_GENERATOR_PARAM_MAX);

/** The over/under step of the Weave generator, the value of its pattern parameter. */
enum PaintLayerGeneratorWeavePattern : int {
  /** One over, one under: the cells alternate on every row. */
  PAINT_LAYER_GEN_WEAVE_PLAIN = 0,
  /** Two over, two under: the step slides along the rows. */
  PAINT_LAYER_GEN_WEAVE_TWILL = 1,
};

/** The positions of the Grunge generator's parameters in its schema; the ramp is last. */
enum PaintLayerGeneratorGrungeParam : int {
  /* The base noise is a normalized FBM, which is the shape the patches of dirt have and what the
   * shared group's node holds in its storage. A node cannot read a choice through a socket, so the
   * kind has no noise-type, normalize, offset or gain parameter to offer: the four would be sliders
   * that do nothing. */
  PAINT_LAYER_GEN_GRUNGE_DETAIL = PAINT_LAYER_GEN_PLACEMENT_NUM,
  PAINT_LAYER_GEN_GRUNGE_ROUGHNESS,
  PAINT_LAYER_GEN_GRUNGE_LACUNARITY,
  PAINT_LAYER_GEN_GRUNGE_DISTORTION,
  /** How far the second, higher-frequency noise moves the base one. */
  PAINT_LAYER_GEN_GRUNGE_VARIATION_STRENGTH,
  /** The scale of that second noise, on top of the generator's own scale. */
  PAINT_LAYER_GEN_GRUNGE_VARIATION_SCALE,
  /** Where the patch's edge sits along the modulated noise. */
  PAINT_LAYER_GEN_GRUNGE_THRESHOLD,
  /** How far past the threshold the edge fades. */
  PAINT_LAYER_GEN_GRUNGE_SOFTEN,
  PAINT_LAYER_GEN_GRUNGE_GLOBAL_BLUR,
  PAINT_LAYER_GEN_GRUNGE_GLOBAL_BALANCE,
  PAINT_LAYER_GEN_GRUNGE_GLOBAL_CONTRAST,
  PAINT_LAYER_GEN_GRUNGE_GLOBAL_INVERT,
  PAINT_LAYER_GEN_GRUNGE_RAMP,
  PAINT_LAYER_GEN_GRUNGE_PARAM_NUM,
};
static_assert(PAINT_LAYER_GEN_GRUNGE_PARAM_NUM <= PAINT_LAYER_GENERATOR_PARAM_MAX);

/** The positions of the Curvature generator's parameters in its schema; the ramp is last. */
enum PaintLayerGeneratorCurvatureParam : int {
  /** Which side of the curvature the pattern reads, a #PaintLayerGeneratorCurvatureMode code. */
  PAINT_LAYER_GEN_CURVATURE_MODE = PAINT_LAYER_GEN_PLACEMENT_NUM,
  /** The contrast around the half: 1.0 reads the curvature as it is. */
  PAINT_LAYER_GEN_CURVATURE_CONTRAST,
  /** The balance the mask is pushed by, before the contrast. */
  PAINT_LAYER_GEN_CURVATURE_BRIGHTNESS,
  /** Whether the pattern reads its negative. A shape parameter: the graph holds it. */
  PAINT_LAYER_GEN_CURVATURE_INVERT,
  /** The detail weights of the sizes [0, 1, 2, 4, 8, 16, 32] texels at 2K, 0..1 each. */
  PAINT_LAYER_GEN_CURVATURE_SHARP,
  PAINT_LAYER_GEN_CURVATURE_FINE,
  PAINT_LAYER_GEN_CURVATURE_SOFT,
  PAINT_LAYER_GEN_CURVATURE_MEDIUM,
  PAINT_LAYER_GEN_CURVATURE_LARGE,
  PAINT_LAYER_GEN_CURVATURE_BIG,
  PAINT_LAYER_GEN_CURVATURE_HUGE,
  /** The post-blur radius of the finished mask, 0 reading it as it is. */
  PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR,
  /** The range the finished mask is remapped through, 0..1 around the neutral half. */
  PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE,
  /** The range the remap keeps around its middle, 0 reading the whole range. */
  PAINT_LAYER_GEN_CURVATURE_GLOBAL_CONTRAST,
  /** Whether the finished mask reads its negative. A shape parameter: the graph holds it. */
  PAINT_LAYER_GEN_CURVATURE_GLOBAL_INVERT,
  /** The weight of the micro curvature the surface normals add. */
  PAINT_LAYER_GEN_CURVATURE_MICRO_INTENSITY,
  /** The radius of the normal difference read, in UV units. */
  PAINT_LAYER_GEN_CURVATURE_MICRO_RADIUS,
  /** The scale the normal differences are multiplied by. */
  PAINT_LAYER_GEN_CURVATURE_MICRO_SCALE,
  /** The colour ramp of a colour channel, in #MaterialPaintLayer::ramp. */
  PAINT_LAYER_GEN_CURVATURE_RAMP,
  PAINT_LAYER_GEN_CURVATURE_PARAM_NUM,
};
static_assert(PAINT_LAYER_GEN_CURVATURE_RAMP == PAINT_LAYER_GEN_CURVATURE_PARAM_NUM - 1);
static_assert(PAINT_LAYER_GEN_CURVATURE_PARAM_NUM <= PAINT_LAYER_GENERATOR_PARAM_MAX);

/** What the Curvature generator reads out of the accumulated sides: which one the mask shows. */
enum PaintLayerGeneratorCurvatureMode : int {
  /** The convex: what sticks out, the side a worn edge shows. */
  PAINT_LAYER_GEN_CURVATURE_MODE_EDGES = 0,
  /** The concave: the cavities a grime settles in. */
  PAINT_LAYER_GEN_CURVATURE_MODE_CAVITIES = 1,
  /** Both at once: the union of the two sides, white where either is. */
  PAINT_LAYER_GEN_CURVATURE_MODE_DUAL = 2,
  /** The signed difference of the sides around the neutral half. */
  PAINT_LAYER_GEN_CURVATURE_MODE_UNPROCESSED = 3,
};

/**
 * The positions the plain mesh-map generators share -- the Ambient Occlusion and the Edge (and,
 * beside them, the Object Random and the Facing): the baked atlas' value through the balance,
 * the contrast and the inversion, the ramp last. The levels sit one slot earlier than the
 * Curvature's, whose mode takes the first slot after the placement.
 */
enum PaintLayerGeneratorMeshMapParam : int {
  /** The local blur radius the atlas is averaged over, 0 reading the texel as it is. */
  PAINT_LAYER_GEN_MESH_MAP_BLUR = PAINT_LAYER_GEN_PLACEMENT_NUM,
  /** The range the atlas value is remapped through, 0.5 keeping the whole range. */
  PAINT_LAYER_GEN_MESH_MAP_BALANCE,
  /** The range the remap keeps around its middle, 0 reading the whole range. */
  PAINT_LAYER_GEN_MESH_MAP_CONTRAST,
  /** Whether the pattern reads its negative. A shape parameter: the graph holds it. */
  PAINT_LAYER_GEN_MESH_MAP_INVERT,
  /** The post-blur radius of the finished factor, 0 reading it as it is. */
  PAINT_LAYER_GEN_MESH_MAP_GLOBAL_BLUR,
  /** The range the finished factor is remapped through, 0.5 keeping the whole range. */
  PAINT_LAYER_GEN_MESH_MAP_GLOBAL_BALANCE,
  /** The range the global remap keeps around its middle, 0 reading the whole range. */
  PAINT_LAYER_GEN_MESH_MAP_GLOBAL_CONTRAST,
  /** Whether the finished factor reads its negative. A shape parameter: the graph holds it. */
  PAINT_LAYER_GEN_MESH_MAP_GLOBAL_INVERT,
  /** The colour ramp of a colour channel, in #MaterialPaintLayer::ramp. */
  PAINT_LAYER_GEN_MESH_MAP_RAMP,
  PAINT_LAYER_GEN_MESH_MAP_PARAM_NUM,
};
static_assert(PAINT_LAYER_GEN_MESH_MAP_PARAM_NUM <= PAINT_LAYER_GENERATOR_PARAM_MAX);

/** The positions of the Facing generator's parameters in its schema; the ramp is last. */
enum PaintLayerGeneratorFacingParam : int {
  /** The direction the baked world normals are dotted with, its three components. */
  PAINT_LAYER_GEN_FACING_DIR_X = PAINT_LAYER_GEN_PLACEMENT_NUM,
  PAINT_LAYER_GEN_FACING_DIR_Y,
  PAINT_LAYER_GEN_FACING_DIR_Z,
  /** How wide the alignment's falloff is: one reads the dot as it is, zero only the perfect. */
  PAINT_LAYER_GEN_FACING_ALIGN,
  PAINT_LAYER_GEN_FACING_CONTRAST,
  PAINT_LAYER_GEN_FACING_BRIGHTNESS,
  /** Whether the pattern reads its negative. A shape parameter: the graph holds it. */
  PAINT_LAYER_GEN_FACING_INVERT,
  PAINT_LAYER_GEN_FACING_GLOBAL_BLUR,
  PAINT_LAYER_GEN_FACING_GLOBAL_BALANCE,
  PAINT_LAYER_GEN_FACING_GLOBAL_CONTRAST,
  PAINT_LAYER_GEN_FACING_GLOBAL_INVERT,
  /** The colour ramp of a colour channel, in #MaterialPaintLayer::ramp. */
  PAINT_LAYER_GEN_FACING_RAMP,
  PAINT_LAYER_GEN_FACING_PARAM_NUM,
};
static_assert(PAINT_LAYER_GEN_FACING_PARAM_NUM <= PAINT_LAYER_GENERATOR_PARAM_MAX);

/** The axis a Position gradient runs along, the codes of its own enum. */
enum PaintLayerGeneratorPositionAxis : int {
  PAINT_LAYER_GEN_POSITION_AXIS_X = 0,
  PAINT_LAYER_GEN_POSITION_AXIS_Y = 1,
  PAINT_LAYER_GEN_POSITION_AXIS_Z = 2,
};

/** The positions of the Position generator's parameters in its schema; the ramp is last. */
enum PaintLayerGeneratorPositionParam : int {
  /** Which component of the placed coordinate the gradient runs along. */
  PAINT_LAYER_GEN_POSITION_AXIS = PAINT_LAYER_GEN_PLACEMENT_NUM,
  /** The coordinate the gradient reads zero at, in the row's space. */
  PAINT_LAYER_GEN_POSITION_START,
  /** The coordinate the gradient reads one at. */
  PAINT_LAYER_GEN_POSITION_END,
  PAINT_LAYER_GEN_POSITION_CONTRAST,
  PAINT_LAYER_GEN_POSITION_BRIGHTNESS,
  /** Whether the pattern reads its negative. A shape parameter: the graph holds it. */
  PAINT_LAYER_GEN_POSITION_INVERT,
  PAINT_LAYER_GEN_POSITION_GLOBAL_BLUR,
  PAINT_LAYER_GEN_POSITION_GLOBAL_BALANCE,
  PAINT_LAYER_GEN_POSITION_GLOBAL_CONTRAST,
  PAINT_LAYER_GEN_POSITION_GLOBAL_INVERT,
  /** The colour ramp of a colour channel, in #MaterialPaintLayer::ramp. */
  PAINT_LAYER_GEN_POSITION_RAMP,
  PAINT_LAYER_GEN_POSITION_PARAM_NUM,
};
static_assert(PAINT_LAYER_GEN_POSITION_PARAM_NUM <= PAINT_LAYER_GENERATOR_PARAM_MAX);

/**
 * The positions of the Dirt generator's parameters in its schema; the ramp is last. The noise is
 * the pattern's own grunge, its scale a parameter of its own -- the placement's scale reads the
 * atlas, not the noise's frequency.
 */
enum PaintLayerGeneratorDirtParam : int {
  PAINT_LAYER_GEN_DIRT_NOISE_SCALE = PAINT_LAYER_GEN_PLACEMENT_NUM,
  PAINT_LAYER_GEN_DIRT_NOISE_DETAIL,
  PAINT_LAYER_GEN_DIRT_NOISE_ROUGHNESS,
  PAINT_LAYER_GEN_DIRT_NOISE_DISTORTION,
  /** The noise's own turn about Z, independent of the atlas placement. */
  PAINT_LAYER_GEN_DIRT_NOISE_ROTATION,
  PAINT_LAYER_GEN_DIRT_NOISE_OFFSET_X,
  PAINT_LAYER_GEN_DIRT_NOISE_OFFSET_Y,
  /** A shape parameter: the seed's move is baked into the build's coordinate nodes. */
  PAINT_LAYER_GEN_DIRT_NOISE_SEED,
  /** Where the grunge's patches start along the noise. */
  PAINT_LAYER_GEN_DIRT_THRESHOLD,
  /** How far past the threshold the patch fades. */
  PAINT_LAYER_GEN_DIRT_SOFTEN,
  PAINT_LAYER_GEN_DIRT_CONTRAST,
  PAINT_LAYER_GEN_DIRT_BRIGHTNESS,
  /** Whether the pattern reads its negative. A shape parameter: the graph holds it. */
  PAINT_LAYER_GEN_DIRT_INVERT,
  PAINT_LAYER_GEN_DIRT_GLOBAL_BLUR,
  PAINT_LAYER_GEN_DIRT_GLOBAL_BALANCE,
  PAINT_LAYER_GEN_DIRT_GLOBAL_CONTRAST,
  PAINT_LAYER_GEN_DIRT_GLOBAL_INVERT,
  PAINT_LAYER_GEN_DIRT_RAMP,
  PAINT_LAYER_GEN_DIRT_PARAM_NUM,
};
static_assert(PAINT_LAYER_GEN_DIRT_PARAM_NUM <= PAINT_LAYER_GENERATOR_PARAM_MAX);

/** The positions of the Edge Wear generator's parameters in its schema; the ramp is last. */
enum PaintLayerGeneratorEdgeWearParam : int {
  /** Which side of the baked curvature the wear reads, a #PaintLayerGeneratorCurvatureMode code. */
  PAINT_LAYER_GEN_EDGE_WEAR_MODE = PAINT_LAYER_GEN_PLACEMENT_NUM,
  PAINT_LAYER_GEN_EDGE_WEAR_NOISE_SCALE,
  PAINT_LAYER_GEN_EDGE_WEAR_NOISE_DETAIL,
  PAINT_LAYER_GEN_EDGE_WEAR_NOISE_ROUGHNESS,
  PAINT_LAYER_GEN_EDGE_WEAR_NOISE_DISTORTION,
  /** The noise's own turn about Z, independent of the atlas placement. */
  PAINT_LAYER_GEN_EDGE_WEAR_NOISE_ROTATION,
  PAINT_LAYER_GEN_EDGE_WEAR_NOISE_OFFSET_X,
  PAINT_LAYER_GEN_EDGE_WEAR_NOISE_OFFSET_Y,
  /** A shape parameter: the seed's move is baked into the build's coordinate nodes. */
  PAINT_LAYER_GEN_EDGE_WEAR_NOISE_SEED,
  /** How strongly the grunge breaks the edge up: zero is a plain edge mask. */
  PAINT_LAYER_GEN_EDGE_WEAR_NOISE_MIX,
  PAINT_LAYER_GEN_EDGE_WEAR_THRESHOLD,
  PAINT_LAYER_GEN_EDGE_WEAR_SOFTEN,
  /** How strongly the occluded edges weigh: zero ignores the baked Ambient Occlusion. */
  PAINT_LAYER_GEN_EDGE_WEAR_AO_MIX,
  PAINT_LAYER_GEN_EDGE_WEAR_CONTRAST,
  PAINT_LAYER_GEN_EDGE_WEAR_BRIGHTNESS,
  /** Whether the pattern reads its negative. A shape parameter: the graph holds it. */
  PAINT_LAYER_GEN_EDGE_WEAR_INVERT,
  PAINT_LAYER_GEN_EDGE_WEAR_GLOBAL_BLUR,
  PAINT_LAYER_GEN_EDGE_WEAR_GLOBAL_BALANCE,
  PAINT_LAYER_GEN_EDGE_WEAR_GLOBAL_CONTRAST,
  PAINT_LAYER_GEN_EDGE_WEAR_GLOBAL_INVERT,
  PAINT_LAYER_GEN_EDGE_WEAR_RAMP,
  PAINT_LAYER_GEN_EDGE_WEAR_PARAM_NUM,
};
static_assert(PAINT_LAYER_GEN_EDGE_WEAR_PARAM_NUM <= PAINT_LAYER_GENERATOR_PARAM_MAX);

/** The positions of the Dust generator's parameters in its schema; the ramp is last. */
enum PaintLayerGeneratorDustParam : int {
  /** The direction the baked world normals face toward, its three components. */
  PAINT_LAYER_GEN_DUST_DIR_X = PAINT_LAYER_GEN_PLACEMENT_NUM,
  PAINT_LAYER_GEN_DUST_DIR_Y,
  PAINT_LAYER_GEN_DUST_DIR_Z,
  /** How wide the facing's falloff is, the Facing generator's own alignment. */
  PAINT_LAYER_GEN_DUST_ALIGN,
  PAINT_LAYER_GEN_DUST_NOISE_SCALE,
  PAINT_LAYER_GEN_DUST_NOISE_DETAIL,
  PAINT_LAYER_GEN_DUST_NOISE_ROUGHNESS,
  PAINT_LAYER_GEN_DUST_NOISE_DISTORTION,
  /** The noise's own turn about Z, independent of the atlas placement. */
  PAINT_LAYER_GEN_DUST_NOISE_ROTATION,
  PAINT_LAYER_GEN_DUST_NOISE_OFFSET_X,
  PAINT_LAYER_GEN_DUST_NOISE_OFFSET_Y,
  /** A shape parameter: the seed's move is baked into the build's coordinate nodes. */
  PAINT_LAYER_GEN_DUST_NOISE_SEED,
  /** How strongly the grunge breaks the settling up: zero is a plain facing mask. */
  PAINT_LAYER_GEN_DUST_NOISE_MIX,
  PAINT_LAYER_GEN_DUST_THRESHOLD,
  PAINT_LAYER_GEN_DUST_SOFTEN,
  PAINT_LAYER_GEN_DUST_CONTRAST,
  PAINT_LAYER_GEN_DUST_BRIGHTNESS,
  /** Whether the pattern reads its negative. A shape parameter: the graph holds it. */
  PAINT_LAYER_GEN_DUST_INVERT,
  PAINT_LAYER_GEN_DUST_GLOBAL_BLUR,
  PAINT_LAYER_GEN_DUST_GLOBAL_BALANCE,
  PAINT_LAYER_GEN_DUST_GLOBAL_CONTRAST,
  PAINT_LAYER_GEN_DUST_GLOBAL_INVERT,
  PAINT_LAYER_GEN_DUST_RAMP,
  PAINT_LAYER_GEN_DUST_PARAM_NUM,
};
static_assert(PAINT_LAYER_GEN_DUST_PARAM_NUM <= PAINT_LAYER_GENERATOR_PARAM_MAX);

/** The positions of the Magic generator's parameters in its schema; the ramp is last. */
enum PaintLayerGeneratorMagicParam : int {
  /** The pyramid's depth, the node's own #NodeTexMagic::depth storage. */
  PAINT_LAYER_GEN_MAGIC_DEPTH = PAINT_LAYER_GEN_PLACEMENT_NUM,
  /** The node's own Distortion input, the twist of the pyramid. */
  PAINT_LAYER_GEN_MAGIC_DISTORTION,
  PAINT_LAYER_GEN_MAGIC_GLOBAL_BLUR,
  PAINT_LAYER_GEN_MAGIC_GLOBAL_BALANCE,
  PAINT_LAYER_GEN_MAGIC_GLOBAL_CONTRAST,
  PAINT_LAYER_GEN_MAGIC_GLOBAL_INVERT,
  PAINT_LAYER_GEN_MAGIC_RAMP,
  PAINT_LAYER_GEN_MAGIC_PARAM_NUM,
};
static_assert(PAINT_LAYER_GEN_MAGIC_PARAM_NUM <= PAINT_LAYER_GENERATOR_PARAM_MAX);

/**
 * The levels tail every mesh-map and position generator shares: the pattern's value pushed into
 * a state by the balance, reshaped around the half by the contrast, then read through the
 * inversion. The one formula the CPU composite and the tests read; the generated graph builds
 * the same arithmetic node by node -- a clamped Add, a subtract-multiply-add of clamped Math
 * nodes, and the inversion's subtract.
 */
inline float paint_layer_generator_levels_apply(const float value,
                                                const float brightness,
                                                const float contrast,
                                                const bool invert)
{
  float shaped = std::clamp(value + brightness, 0.0f, 1.0f);
  shaped = std::clamp((shaped - 0.5f) * contrast + 0.5f, 0.0f, 1.0f);
  return invert ? 1.0f - shaped : shaped;
}

/**
 * The facing's own falloff, without the levels: the dot walked from the alignment's low edge to
 * the perfect alignment, the window the Facing generator and the Dust share. One at \a align of
 * one, which is what the dot itself is.
 */
inline float paint_layer_generator_facing_falloff(const float facing_dot, const float align)
{
  const float falloff = std::max(align, 1e-4f);
  return std::clamp((facing_dot - (1.0f - falloff)) / falloff, 0.0f, 1.0f);
}

/**
 * One texel of the Facing generator: the dot of the baked world normal with the row's (already
 * normalized) direction, fallen off by \a align -- one reads the dot as it is, zero asks for the
 * perfect alignment only -- then the levels tail. A back-facing texel, its dot negative, stays
 * at zero while \a align keeps to its range.
 */
inline float paint_layer_generator_facing_apply(const float facing_dot,
                                                const float align,
                                                const float brightness,
                                                const float contrast,
                                                const bool invert)
{
  return paint_layer_generator_levels_apply(
      paint_layer_generator_facing_falloff(facing_dot, align), brightness, contrast, invert);
}

/**
 * One texel of the Position generator: the coordinate's own component walked from \a start's
 * zero to \a end's one, then the levels tail. A reversed span walks the gradient backwards; an
 * empty one reads zero, the Math node's own rule for a zero divisor, so a degenerate range is
 * the low state and never a NaN. A span under the CPU's own 1e-9 is treated as empty, the same
 * threshold the graph's kill node uses.
 */
inline float paint_layer_generator_position_apply(const float coordinate_component,
                                                  const float start,
                                                  const float end,
                                                  const float brightness,
                                                  const float contrast,
                                                  const bool invert)
{
  const float span = end - start;
  const float walked = (std::abs(span) < 1e-9f) ?
                           0.0f :
                           std::clamp((coordinate_component - start) / span, 0.0f, 1.0f);
  return paint_layer_generator_levels_apply(walked, brightness, contrast, invert);
}

/**
 * The side of the baked curvature the \a mode asks for, before the levels tail: the one formula
 * the Curvature and the Edge Wear generators both read, and the graph builds node by node (the
 * #PAINT_LAYER_GEN_CURVATURE_MODE schema comment spells them). A curvature of the half -- what a
 * flat texel bakes -- is the neutral grey of every side.
 */
inline float paint_layer_generator_curvature_side(const float curvature, const int mode)
{
  switch (mode) {
    case PAINT_LAYER_GEN_CURVATURE_MODE_EDGES:
      return std::max((curvature - 0.5f) * 2.0f, 0.0f);
    case PAINT_LAYER_GEN_CURVATURE_MODE_CAVITIES:
      return std::max((0.5f - curvature) * 2.0f, 0.0f);
    case PAINT_LAYER_GEN_CURVATURE_MODE_DUAL:
      return std::abs(curvature - 0.5f) * 2.0f;
    default:
      /* Unprocessed: the baked value itself, no side taken. */
      return curvature;
  }
}

/**
 * The grunge window the three compound generators share: the noise walked through a smoothstep
 * from \a threshold to \a threshold + \a soften, the patches a dirt or a wear reads. The same
 * smoothstep the Histogram Scan spells, over the noise instead of a channel.
 */
inline float paint_layer_generator_grunge_window(const float noise,
                                                 const float threshold,
                                                 const float soften)
{
  const float span = std::max(soften, 1e-4f);
  const float t = std::clamp((noise - threshold) / span, 0.0f, 1.0f);
  return t * t * (3.0f - 2.0f * t);
}

/**
 * One texel of the Dirt generator: the occluded side of the baked Ambient Occlusion -- what a
 * cavity is, where grime settles -- patched by the grunge window of the row's noise, then the
 * levels tail. The atlas reads the UV and the noise its own transform, so the patches move with
 * the noise sliders alone.
 */
inline float paint_layer_generator_dirt_apply(const float occlusion,
                                              const float noise,
                                              const float threshold,
                                              const float soften,
                                              const float brightness,
                                              const float contrast,
                                              const bool invert)
{
  const float cavity = 1.0f - occlusion;
  const float grunge = paint_layer_generator_grunge_window(noise, threshold, soften);
  return paint_layer_generator_levels_apply(cavity * grunge, brightness, contrast, invert);
}

/**
 * One texel of the Edge Wear generator: the curvature's chosen side broken up by the grunge --
 * the noise mix walks a plain edge mask to the patchy one -- weighted toward the occluded edges
 * by the baked Ambient Occlusion, then the levels tail. The AO weight reads the multiplier
 * \c lerp(1, 1 - occlusion, ao_mix), so a zero keeps the curvature alone and a missing AO bake
 * reads as no weight at all.
 */
inline float paint_layer_generator_edge_wear_apply(const float curvature,
                                                   const int mode,
                                                   const float occlusion,
                                                   const float noise,
                                                   const float noise_mix,
                                                   const float threshold,
                                                   const float soften,
                                                   const float ao_mix,
                                                   const float brightness,
                                                   const float contrast,
                                                   const bool invert)
{
  const float edge = paint_layer_generator_curvature_side(curvature, mode);
  const float grunge = paint_layer_generator_grunge_window(noise, threshold, soften);
  const float broken = edge * ((1.0f - noise_mix) + noise_mix * grunge);
  const float weighted = broken * ((1.0f - ao_mix) + ao_mix * (1.0f - occlusion));
  return paint_layer_generator_levels_apply(weighted, brightness, contrast, invert);
}

/**
 * One texel of the Dust generator: the facing's falloff toward the row's direction, settled by
 * the grunge -- the noise mix walks a plain facing mask to the patchy one -- then the levels
 * tail. Where the Facing is the mask, the Dust is what settles on it unevenly.
 */
inline float paint_layer_generator_dust_apply(const float facing_dot,
                                              const float align,
                                              const float noise,
                                              const float noise_mix,
                                              const float threshold,
                                              const float soften,
                                              const float brightness,
                                              const float contrast,
                                              const bool invert)
{
  const float settled = paint_layer_generator_facing_falloff(facing_dot, align) *
                        ((1.0f - noise_mix) + noise_mix *
                            paint_layer_generator_grunge_window(noise, threshold, soften));
  return paint_layer_generator_levels_apply(settled, brightness, contrast, invert);
}

/**
 * The Curvature detail sizes: the baked atlas itself and six blurred radii, in texels at 2K. One
 * weight per size, the Sharp..Huge sliders. The seventh built level (64) is not read yet.
 */
constexpr int PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM = 7;
constexpr float PAINT_LAYER_GEN_CURVATURE_SIZES[PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM] = {
    0.0f, 1.0f, 2.0f, 4.0f, 8.0f, 16.0f, 32.0f};
static_assert(PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM <= PAINT_LAYERS_CURVATURE_LEVELS_NUM);

/** The falloff the weights start at: sharp details strong, broad shapes faint. */
constexpr float PAINT_LAYER_GEN_CURVATURE_DEFAULT_WEIGHTS[PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM] = {
    1.0f, 0.85f, 0.7f, 0.55f, 0.4f, 0.25f, 0.15f};

/**
 * The response of the baked atlas itself: its signed deviation from the neutral half, clamped so
 * an out-of-range bake cannot overdrive the accumulation.
 */
inline float paint_layer_generator_curvature_response_atlas(const float red)
{
  return std::clamp((red - 0.5f) * 2.0f, -1.0f, 1.0f);
}

/**
 * The response a blurred level carries: the stored `0.5 + 0.5 * response` decoded back to -1..1.
 * The level builder already applied the detail gain and the clamp, so no gain is read here.
 */
inline float paint_layer_generator_curvature_response_level(const float red)
{
  return red * 2.0f - 1.0f;
}

/**
 * The signed divergence the micro detail adds to the finest response: the central differences of
 * the horizontal and the vertical world-normal taps, scaled and clamped to -1..1. \a right_x and
 * \a left_x are the decoded normals' X at u + r and u - r, \a up_y and \a down_y their Y at v + r
 * and v - r. A convex bump reads positive (the edges side) and a concave dent negative (the
 * cavities side).
 */
inline float paint_layer_generator_curvature_micro_divergence(const float right_x,
                                                              const float left_x,
                                                              const float up_y,
                                                              const float down_y,
                                                              const float scale)
{
  return std::clamp(((right_x - left_x) + (up_y - down_y)) * scale, -1.0f, 1.0f);
}

/**
 * The finest response with the micro detail added: the atlas's own \a response_atlas plus the
 * \a intensity weight of the signed \a divergence, clamped so the micro term cannot overdrive the
 * accumulation. The graph builds the same sum before its accumulation.
 */
inline float paint_layer_generator_curvature_response_finest(const float response_atlas,
                                                             const float divergence,
                                                             const float intensity)
{
  return std::clamp(response_atlas + intensity * divergence, -1.0f, 1.0f);
}

/**
 * Accumulate one size's \a response into the separate edge and cavity masks: a screen union, so a
 * size can only add to its side and never cancel another. \a weight outside 0..1 is clamped; a
 * positive response feeds the edges, a negative one the cavities.
 */
inline void paint_layer_generator_curvature_accumulate(float &edges,
                                                       float &cavities,
                                                       const float response,
                                                       const float weight)
{
  const float w = std::clamp(weight, 0.0f, 1.0f);
  const float positive = std::max(response, 0.0f);
  const float negative = std::min(response, 0.0f);
  edges = 1.0f - (1.0f - edges) * (1.0f - w * positive);
  cavities = 1.0f - (1.0f - cavities) * (1.0f + w * negative);
}

/**
 * The mask the \a mode reads out of the two accumulated sides: Edges and Cavities alone, Dual as
 * their union, Unprocessed as the signed difference around the neutral half.
 */
inline float paint_layer_generator_curvature_mode(const float edges,
                                                  const float cavities,
                                                  const int mode)
{
  switch (mode) {
    case PAINT_LAYER_GEN_CURVATURE_MODE_EDGES:
      return edges;
    case PAINT_LAYER_GEN_CURVATURE_MODE_CAVITIES:
      return cavities;
    case PAINT_LAYER_GEN_CURVATURE_MODE_DUAL:
      return 1.0f - (1.0f - edges) * (1.0f - cavities);
    default:
      /* Unprocessed: the signed difference of the two sides, neutral at the half. */
      return 0.5f + 0.5f * (edges - cavities);
  }
}

/**
 * The Curvature factor before the local levels tail: every size's \a response accumulated by its
 * \a weight and read through \a mode. The one formula the CPU composite and the generated graph
 * both spell.
 */
inline float paint_layer_generator_curvature_factor(
    const float responses[PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM],
    const float weights[PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM],
    const int mode)
{
  float edges = 0.0f;
  float cavities = 0.0f;
  for (int i = 0; i < PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM; i++) {
    paint_layer_generator_curvature_accumulate(edges, cavities, responses[i], weights[i]);
  }
  return paint_layer_generator_curvature_mode(edges, cavities, mode);
}

/**
 * The per-size responses a row reads: the atlas at size zero, then the six blurred levels. A level
 * that is missing (the ladder is absent or invalid) answers the atlas's own response, so every
 * size falls back to the bake rather than to a black or neutral placeholder.
 * \a level_present names the L1..L7 copies; only the first six are read by the seven weights.
 */
inline void paint_layer_generator_curvature_responses(
    const float atlas_red,
    const float level_reds[PAINT_LAYERS_CURVATURE_LEVELS_NUM],
    const bool level_present[PAINT_LAYERS_CURVATURE_LEVELS_NUM],
    float r_responses[PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM])
{
  const float response_atlas = paint_layer_generator_curvature_response_atlas(atlas_red);
  r_responses[0] = response_atlas;
  for (int i = 0; i < PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM - 1; i++) {
    r_responses[i + 1] = level_present[i] ?
                             paint_layer_generator_curvature_response_level(level_reds[i]) :
                             response_atlas;
  }
}

/**
 * The UV radius the Global Blur reaches at a normalized \a blur: 72 texels at 2K, the reference
 * radius TextureCraft's GeneratorGlobal uses. The graph multiplies this constant by the row's
 * uniform blur input, so a movement inside `blur > 0` needs no rebuild.
 */
constexpr float PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR_RADIUS_UV = 72.0f / 2048.0f;

/** The blur radius a normalized \a blur reads, clamped to its 0..1 range. */
inline float paint_layer_generator_curvature_blur_radius(const float blur)
{
  return std::clamp(blur, 0.0f, 1.0f) * PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR_RADIUS_UV;
}

/**
 * The global balance and contrast: the finished mask remapped through the range \a balance keeps,
 * then narrowed around that range's middle by \a contrast. \a balance is -1..1 around the neutral
 * half, \a contrast 0..1 where zero keeps the whole range. A range that collapses (balance at
 * either end, or a contrast of one) reads the step around the middle instead of dividing by zero:
 * white above it, black below it.
 */
inline float paint_layer_generator_curvature_range_remap(const float value,
                                                         const float balance,
                                                         const float contrast)
{
  const float balance01 = std::clamp(0.5f + 0.5f * balance, 0.0f, 1.0f);
  const float low = std::max(1.0f - 2.0f * balance01, 0.0f);
  const float high = std::min(2.0f - 2.0f * balance01, 1.0f);
  const float middle = (low + high) * 0.5f;
  const float keep = 1.0f - std::clamp(contrast, 0.0f, 1.0f);
  const float first = middle - (middle - low) * keep;
  const float last = middle + (high - middle) * keep;
  const float span = last - first;
  if (span < 1e-6f) {
    /* The step is the limit of the remap: the middle itself belongs to the white side. */
    return (value >= middle) ? 1.0f : 0.0f;
  }
  return std::clamp((value - first) / span, 0.0f, 1.0f);
}

/** The radius a normalized global blur reaches at 2K: 72 texels, the SP/TextureCraft reference. */
constexpr float PAINT_LAYER_GEN_GLOBAL_BLUR_RADIUS_UV = 72.0f / 2048.0f;

/** The radius a unit of the map generators' local blur reaches at 2K: 12 texels. */
constexpr float PAINT_LAYER_GEN_LOCAL_BLUR_RADIUS_UV = 12.0f / 2048.0f;

/** The range the local blur reads: 0..4 maps to 0..12 texels at 2K. */
inline float paint_layer_generator_local_blur_radius(const float blur)
{
  return std::clamp(blur, 0.0f, 4.0f) / 4.0f * PAINT_LAYER_GEN_LOCAL_BLUR_RADIUS_UV;
}

/** The balance the range remap reads: the 0..1 slider walked back to -1..1 around the middle. */
inline float paint_layer_generator_balance01_to_remap(const float balance01)
{
  return 2.0f * std::clamp(balance01, 0.0f, 1.0f) - 1.0f;
}

/**
 * The shared global tail every generator reads: the finished factor remapped through the range
 * \a balance01 keeps (0.5 neutral), narrowed by \a contrast, then optionally inverted. The exact
 * counterpart of #paint_layer_generator_curvature_range_remap with the slider's own 0..1 balance.
 */
inline float paint_layer_generator_global_apply(const float value,
                                                const float balance01,
                                                const float contrast,
                                                const bool invert)
{
  const float mapped = paint_layer_generator_curvature_range_remap(
      value, paint_layer_generator_balance01_to_remap(balance01), contrast);
  return invert ? 1.0f - mapped : mapped;
}

/** The schema positions of the shared global controls of a generator kind; -1 when absent. */
struct PaintLayerGeneratorGlobalParamIndices {
  int blur = -1;
  int balance = -1;
  int contrast = -1;
  int invert = -1;
};

/**
 * The positions of `global_blur`, `global_balance`, `global_contrast` and `global_invert` in
 * \a kind's schema, looked up by the stable parameter names. A kind without them -- the Gradient,
 * a dynamic schema -- answers -1 fields.
 */
PaintLayerGeneratorGlobalParamIndices paint_layer_generator_global_param_indices(int kind);

/**
 * One mesh-map generator's atlas contract: the baked maps its factor reads, and whether the
 * primary one is a vector. The one table the describe fetches a payload's atlases by, the CPU
 * composite reads its channel counts through and the GPU emissions name their image slots with,
 * so a kind and its maps cannot drift apart -- a new mesh-map generator is one row here, beside
 * its schema and its two functions.
 */
struct MeshMapGeneratorSpec {
  /** The #eMaterialPaintLayerGenerator subtype the row describes. */
  int kind;
  /** The #eMaterialMeshMapType the factor's primary atlas is baked to, or -1 for none. */
  int8_t primary_map;
  /** The atlas the factor reads \a beside its primary, or -1 for none. */
  int8_t secondary_map;
  /** The primary atlas is a vector one: three channels rather than one. */
  bool vector_primary;
};

/** Every mesh-map generator's spec, in subtype order. */
Span<MeshMapGeneratorSpec> paint_layer_mesh_map_generator_specs();

/** The spec of \a kind, or null when the kind reads no atlas (the patterns of the coordinates). */
const MeshMapGeneratorSpec *paint_layer_mesh_map_generator_spec_find(int kind);

/**
 * The baked mesh-map atlas a generator's factor reads, or -1 for the kinds that read no atlas
 * (the patterns of the coordinates). The one mapping the describe fetches the payload's atlas by
 * and the CPU factors read through, so a kind and its map cannot drift apart.
 */
inline int8_t paint_layer_generator_mesh_map_atlas_type(const int kind)
{
  const MeshMapGeneratorSpec *spec = paint_layer_mesh_map_generator_spec_find(kind);
  return (spec != nullptr) ? spec->primary_map : int8_t(-1);
}

/**
 * The baked mesh-map atlas a generator's factor reads \a beside its primary, or -1 for the kinds
 * that read one map: the Edge Wear weights its edges by the Ambient Occlusion, whose atlas lives
 * beside the Curvature's in the payload. A missing secondary bake is a missing weight, not a
 * refused row -- the describe fetches it best-effort.
 */
inline int8_t paint_layer_generator_mesh_map_atlas_type_secondary(const int kind)
{
  const MeshMapGeneratorSpec *spec = paint_layer_mesh_map_generator_spec_find(kind);
  return (spec != nullptr) ? spec->secondary_map : int8_t(-1);
}

/* -------------------------------------------------------------------- */
/** \name Generator parameters and the nodes they drive
 *
 * Which of a generator's parameters are values the group carries as inputs, and which decide the
 * nodes built -- the same question the generator and the CPU composite answer together. \{ */

/** Bumped whenever the rule below changes what of a pattern generator's parameters is structure, so
 * a group built under the old rule is rebuilt rather than reused with the wrong shape. */
constexpr uint64_t PAINT_LAYER_GENERATOR_TOPOLOGY_HASH_VERSION = 0x3;

/** The #eMaterialPaintLayerGenerator a generating row is, or #MA_PAINT_LAYER_GENERATOR_GRADIENT
 * for a row that generates nothing. */
int paint_layer_generator_kind_of(const MaterialPaintLayer &row);

/** Whether \a kind is one of the patterns a single shader node makes, as against the Gradient's own
 * line or a compound pattern built as a shared node group. */
bool paint_layer_generator_is_single_node(int kind);

/** Whether \a kind is one of the patterns that are a graph of their own -- a shared node group the
 * row instantiates, whose arithmetic the CPU composite mirrors statement for statement. */
bool paint_layer_generator_is_compound(int kind);

/** The space a generating row reads its coordinate in: #eMaterialPaintLayerGradientSpace, from the
 * payload for a Gradient and from the schema's first parameter for every other kind. */
int paint_layer_generator_space_of(const MaterialPaintLayer &row);

/** Whether \a index is one of the placement parameters the mapping chain's three vector inputs
 * carry -- the Y ratio, the turn and the two offsets. */
bool paint_layer_generator_param_is_placement(int index);

/**
 * The Y ratio of a generator row's placement: its absolute Y scale over its X scale, or one while
 * Lock Scale is on (see #paint_layer_generator_scale_y_ratio). What the CPU composite and the
 * generated Scale input both read, so the two cannot shear the pattern differently.
 */
float paint_layer_generator_scale_y_ratio(const MaterialPaintLayer &row);

/**
 * The socket of the pattern's node that \a index drives, or null when the parameter rides no
 * socket: a placement one, the space, the seed, a choice the node keeps in its storage, or a socket
 * the node's own signature leaves out for the feature or type chosen now.
 */
const char *paint_layer_generator_param_socket(const MaterialPaintLayer &row, int index);

/**
 * Whether the row's kind still reads the schema parameter \a index under the choices made now: a
 * conditional socket the node's signature leaves out is dead until the choice comes back (a
 * Minkowski-only Exponent, the Offset of a noise type that reads none), and the Wave reads only
 * the direction its type asks. The UI hides the dead ones; the placement, the seed and every
 * choice the node keeps in its storage are read whatever the state.
 */
bool paint_layer_generator_param_is_active(const MaterialPaintLayer &row, int index);

/**
 * Whether the parameter \a index is a socket the node leaves out for the choice made now (a Noise's
 * Offset and Gain outside the hybrid types, a Voronoi's Smoothness outside the smooth feature). It
 * reads nothing until that choice changes, and the choice is hashed itself, so the build need not
 * follow its value.
 */
bool paint_layer_generator_param_is_dormant(const MaterialPaintLayer &row, int index);

/** Whether an edit of \a index is a value edit: a socket of the pattern's node or the mapping
 * chain carries it, so no node is added, dropped or reconfigured. */
bool paint_layer_generator_param_is_value(const MaterialPaintLayer &row, int index);

/** Whether \a row's pattern lays a colour of its own rather than an index into the row's band: the
 * Voronoi cell colour, the one setting the graph reads off the node's Color socket. The CPU
 * composite's counterpart is the colour it returns before ever touching the band. */
bool paint_layer_generator_has_own_color(const MaterialPaintLayer &row);

/** \} */

/** The positions of a map-coverage operator's parameters in its schema. */
enum PaintLayerCoverageParam : int {
  /** How far a sample may differ from a stored colour and still match (max-channel). */
  PAINT_LAYER_COVERAGE_TOLERANCE = 0,
  /** The width of the falloff past the tolerance; zero reads as a hard edge. */
  PAINT_LAYER_COVERAGE_SOFTNESS = 1,
  PAINT_LAYER_COVERAGE_PARAM_NUM = 2,
};

/** What the Drop Shadow filter reads its silhouette from, the value of its
 * #PAINT_LAYER_DROP_SHADOW_SOURCE parameter. The same source the Bevel reads its borders by. */
enum PaintLayerDropShadowSource : int {
  /** The content's own alpha: a paint stroke casts a shadow off what it covers. */
  PAINT_LAYER_DROP_SHADOW_SOURCE_ALPHA = 0,
  /** The scene-linear luminance: the dark side of the content is the shape that casts. A mask
   * item reads this one, for the grey the mask lays carries no alpha of its own. */
  PAINT_LAYER_DROP_SHADOW_SOURCE_LUMINANCE = 1,
};

/** The positions of the Drop Shadow filter's parameters in its schema. */
enum PaintLayerDropShadowParam : int {
  PAINT_LAYER_DROP_SHADOW_SOURCE = 0,
  /** The angle the shadow is cast toward, in degrees, counter-clockwise off the +X of the map. */
  PAINT_LAYER_DROP_SHADOW_ANGLE = 1,
  /** Whole texels the shadow silhouette is offset by. */
  PAINT_LAYER_DROP_SHADOW_DISTANCE = 2,
  /** Whole texels the box blur of the shadow edge reaches. */
  PAINT_LAYER_DROP_SHADOW_SIZE = 3,
  /** Whole texels the silhouette grows (positive) or shrinks (negative) before the blur. */
  PAINT_LAYER_DROP_SHADOW_SPREAD = 4,
  PAINT_LAYER_DROP_SHADOW_OPACITY = 5,
  PAINT_LAYER_DROP_SHADOW_COLOR = 6,
  PAINT_LAYER_DROP_SHADOW_PARAM_NUM = 7,
};

/** Where the Mask Outline's band sits about the border, the value of its
 * #PAINT_LAYER_MASK_OUTLINE_POSITION parameter. */
enum PaintLayerMaskOutlinePosition : int {
  /** The band lies outside the border: the shape itself stays clear of it. */
  PAINT_LAYER_MASK_OUTLINE_OUTSIDE = 0,
  /** The band lies inside the border: what the shape covers keeps only the rim. */
  PAINT_LAYER_MASK_OUTLINE_INSIDE = 1,
  /** The band lies on both sides of the border, the nearer rim winning where they cross. */
  PAINT_LAYER_MASK_OUTLINE_DOUBLE = 2,
};

/** The positions of the Mask Outline filter's parameters in its schema. */
enum PaintLayerMaskOutlineParam : int {
  PAINT_LAYER_MASK_OUTLINE_POSITION = 0,
  /** On: what the threshold's dark side of the shape holds is the inside. */
  PAINT_LAYER_MASK_OUTLINE_START_BLACK = 1,
  /** The grey the border of the shape is read at. */
  PAINT_LAYER_MASK_OUTLINE_THRESHOLD = 2,
  /** Whole texels the band takes to fall from the border to zero. */
  PAINT_LAYER_MASK_OUTLINE_WIDTH = 3,
  /** Whole texels of the box blur laid over the finished band; zero leaves it as it is. */
  PAINT_LAYER_MASK_OUTLINE_BLUR = 4,
  /** How far the falloff bends from a line to the smoothstep, one being the smoothstep. */
  PAINT_LAYER_MASK_OUTLINE_SHAPE = 5,
  /** What a content row's shape is read from, a #PaintLayerDropShadowSource. A mask item always
   * reads the luminance. */
  PAINT_LAYER_MASK_OUTLINE_SOURCE = 6,
  /** The colour of the ring a content row lays; a mask's band is a grey of itself. */
  PAINT_LAYER_MASK_OUTLINE_COLOR = 7,
  PAINT_LAYER_MASK_OUTLINE_PARAM_NUM = 8,
};

/** What the Fill Area filter reads its border from, the value of its #PAINT_LAYER_FILL_AREA_SOURCE
 * parameter. The same source the Bevel and the Drop Shadow read their shapes by. */
enum PaintLayerFillAreaSource : int {
  /** The content's own alpha: a stroke's outline is the border the fill closes against. */
  PAINT_LAYER_FILL_AREA_SOURCE_ALPHA = 0,
  /** The scene-linear luminance: the dark side of the content is the border. A mask item reads
   * this one, for the grey the mask lays carries no alpha of its own. */
  PAINT_LAYER_FILL_AREA_SOURCE_LUMINANCE = 1,
};

/** What a region open at the map's border does, the value of its
 * #PAINT_LAYER_FILL_AREA_UV_BORDER parameter. */
enum PaintLayerFillAreaUvBorder : int {
  /** A region open at the border fills against it: the border closes what runs off the map. */
  PAINT_LAYER_FILL_AREA_UV_BORDER_FILL = 0,
  /** A region open at the border stays open: only what the border closes off is filled. */
  PAINT_LAYER_FILL_AREA_UV_BORDER_IGNORE = 1,
};

/** What the enclosed region takes, the value of its #PAINT_LAYER_FILL_AREA_COLOR_MODE parameter. */
enum PaintLayerFillAreaColorMode : int {
  /** The border's own colours, diffused inward by the iterations. */
  PAINT_LAYER_FILL_AREA_COLOR_MODE_SOURCE = 0,
  /** The solid colour the fill carries, the diffusion left out. */
  PAINT_LAYER_FILL_AREA_COLOR_MODE_SOLID = 1,
};

/** The positions of the Fill Area filter's parameters in its schema. */
enum PaintLayerFillAreaParam : int {
  PAINT_LAYER_FILL_AREA_SOURCE = 0,
  /** The value the border of the shape is read at. */
  PAINT_LAYER_FILL_AREA_THRESHOLD = 1,
  /** On: the regions themselves are laid as a grey ramp instead of the fill. */
  PAINT_LAYER_FILL_AREA_DEBUG = 2,
  PAINT_LAYER_FILL_AREA_UV_BORDER = 3,
  PAINT_LAYER_FILL_AREA_COLOR_MODE = 4,
  PAINT_LAYER_FILL_AREA_COLOR = 5,
  /** Whole texels of the box blur laid over the finished fill; zero leaves it as it is. */
  PAINT_LAYER_FILL_AREA_BLUR = 6,
  /** The diffusion passes the fill walks; more reach farther in, at the cost of the passes. */
  PAINT_LAYER_FILL_AREA_ITERATIONS = 7,
  PAINT_LAYER_FILL_AREA_PARAM_NUM = 8,
};

/** The channel of the slot image a Channel Split extracts, the value of its
 * #PAINT_LAYER_CHANNEL_SPLIT_CHANNEL parameter. */
enum PaintLayerChannelSplitChannel : int {
  PAINT_LAYER_CHANNEL_SPLIT_RED = 0,
  PAINT_LAYER_CHANNEL_SPLIT_GREEN = 1,
  PAINT_LAYER_CHANNEL_SPLIT_BLUE = 2,
  PAINT_LAYER_CHANNEL_SPLIT_ALPHA = 3,
};

/** The positions of the Channel Split filter's parameters in its schema. */
enum PaintLayerChannelSplitParam : int {
  /** The channel of the slot's image the split lays as a grey. */
  PAINT_LAYER_CHANNEL_SPLIT_CHANNEL = 0,
  PAINT_LAYER_CHANNEL_SPLIT_PARAM_NUM = 1,
};

/** The positions of the Height To Normal filter's parameters in its schema. */
enum PaintLayerHeightToNormalParam : int {
  /** The gradients' multiplier, when the scale is not the world units' one. */
  PAINT_LAYER_HEIGHT_TO_NORMAL_STRENGTH = 0,
  /** On: the gradients scale by the physical size the surface and the depth name, so the normal
   * stops reading the resolution the map was laid at. */
  PAINT_LAYER_HEIGHT_TO_NORMAL_WORLD_UNITS = 1,
  /** The width of the surface the map covers, in centimetres, when the world units read. */
  PAINT_LAYER_HEIGHT_TO_NORMAL_SURFACE_SIZE = 2,
  /** The height range the map's delta covers, in centimetres, when the world units read. */
  PAINT_LAYER_HEIGHT_TO_NORMAL_HEIGHT_DEPTH = 3,
  /** On: the green flips, the DirectX encoding, for a normal the project reads the other way. */
  PAINT_LAYER_HEIGHT_TO_NORMAL_FLIP_GREEN = 4,
  PAINT_LAYER_HEIGHT_TO_NORMAL_PARAM_NUM = 5,
};

/** The positions of the Smoothstep filter's parameters in its schema. */
enum PaintLayerSmoothstepParam : int {
  /** The low edge of the extracted range. */
  PAINT_LAYER_SMOOTHSTEP_MINIMUM = 0,
  /** The high edge of the extracted range. */
  PAINT_LAYER_SMOOTHSTEP_MAXIMUM = 1,
  PAINT_LAYER_SMOOTHSTEP_PARAM_NUM = 2,
};

/** The positions of the Contrast Luminosity filter's parameters in its schema. */
enum PaintLayerContrastLuminosityParam : int {
  /** The contrast the middle scales by: zero is the value as it is, one doubles its distance. */
  PAINT_LAYER_CONTRAST_LUMINOSITY_CONTRAST = 0,
  /** The shift every channel takes, a brightness the middle carries. */
  PAINT_LAYER_CONTRAST_LUMINOSITY_LUMINOSITY = 1,
  PAINT_LAYER_CONTRAST_LUMINOSITY_PARAM_NUM = 2,
};

/** The positions of the Height Adjust filter's parameters in its schema. */
enum PaintLayerHeightAdjustParam : int {
  /** On: the value flips before the offset reads it. */
  PAINT_LAYER_HEIGHT_ADJUST_INVERT = 0,
  /** What the height value rises or falls by, before the multiply reads it. */
  PAINT_LAYER_HEIGHT_ADJUST_OFFSET = 1,
  /** What the offset result scales by: a zero annihilates the value at that point. */
  PAINT_LAYER_HEIGHT_ADJUST_MULTIPLY = 2,
  PAINT_LAYER_HEIGHT_ADJUST_PARAM_NUM = 3,
};

/** The positions of the Pixelate filter's parameters in its schema. */
enum PaintLayerPixelateParam : int {
  /** The pixel count the map cuts into per side: more pixels, smaller blocks. */
  PAINT_LAYER_PIXELATE_AMOUNT = 0,
  PAINT_LAYER_PIXELATE_PARAM_NUM = 1,
};

/** Where the Blur Slope reads its driver from, the value of its source-mode parameter. */
enum PaintLayerSlopeSource : int {
  /** The filter's own seeded noise, tiled by the source tilling. */
  PAINT_LAYER_SLOPE_SOURCE_NOISE = 0,
  /** The content the filter reads, the same map the kernel is laid over. */
  PAINT_LAYER_SLOPE_SOURCE_PREVIOUS_INPUT = 1,
};

/** What the Blur Slope's walk accumulates, the value of its #PAINT_LAYER_BLUR_SLOPE_BLENDING
 * parameter. */
enum PaintLayerBlurSlopeBlending : int {
  /** The samples average: the anisotropic blur the walk is. */
  PAINT_LAYER_BLUR_SLOPE_BLENDING_BLUR = 0,
  /** The samples take the minimum: the walk eats the edges away. */
  PAINT_LAYER_BLUR_SLOPE_BLENDING_MIN = 1,
  /** The samples take the maximum: the walk smears the white out. */
  PAINT_LAYER_BLUR_SLOPE_BLENDING_MAX = 2,
};

/** The positions of the Blur Slope filter's parameters in its schema. */
enum PaintLayerBlurSlopeParam : int {
  PAINT_LAYER_BLUR_SLOPE_SEED = 0,
  /** Texels the walk spans at most, along the slope. */
  PAINT_LAYER_BLUR_SLOPE_INTENSITY = 1,
  /** The samples the walk takes: the quality, at the cost of the speed. */
  PAINT_LAYER_BLUR_SLOPE_QUALITY = 2,
  PAINT_LAYER_BLUR_SLOPE_BLENDING = 3,
  PAINT_LAYER_BLUR_SLOPE_SOURCE_MODE = 4,
  PAINT_LAYER_BLUR_SLOPE_SOURCE_BLUR = 5,
  /** The midpoint the source shifts by, toward black or white. */
  PAINT_LAYER_BLUR_SLOPE_SOURCE_POSITION = 6,
  PAINT_LAYER_BLUR_SLOPE_SOURCE_CONTRAST = 7,
  PAINT_LAYER_BLUR_SLOPE_SOURCE_TILLING = 8,
  PAINT_LAYER_BLUR_SLOPE_PARAM_NUM = 9,
};

/**
 * The Color Ramp filter applied to \a rgb in place: the colour's luminance indexes \a band, and the
 * ramp's colour replaces the colour. Returns the multiplier of the filter's strength: 1, or the
 * alpha of the ramp colour found when \a use_alpha is set.
 */
float paint_layer_color_ramp_apply(const ColorBand &band, bool use_alpha, float rgb[3]);

/**
 * The RGB Curves filter applied to \a rgb in place, at full strength: the RGB Curves shader node's
 * own function, each channel through its curve with no white balancing (the node's GPU and
 * multi-function evaluations ignore the levels). The mapping's tables must be built
 * (#BKE_curvemapping_init) when this runs. Alpha is untouched.
 */
void paint_layer_curves_apply(const CurveMapping &curve_mapping, float rgb[3]);

/**
 * The shader's own lookup in the table #paint_layer_curves_lut_build (BKE_paint_layers_composite.hh)
 * made, as a CPU reference.
 */
void paint_layer_curves_lut_eval(Span<float4> texels, int width, float rgb[3]);

/**
 * The shader's own lookup in the table #paint_layer_color_ramp_lut_build made, as a CPU reference.
 * \a constant selects the nearest texel, which is what a CONSTANT band lays; otherwise the two
 * neighbours are linearly interpolated. Returns the filter's strength multiplier: the stop's alpha
 * when \a use_alpha is set, one otherwise.
 */
float paint_layer_color_ramp_lut_eval(Span<float4> texels,
                                      int width,
                                      bool constant,
                                      bool use_alpha,
                                      float rgb[3]);

/** The kernel of the Glow filter, the value of its #PAINT_LAYER_GLOW_MODE parameter. */
enum PaintLayerGlowMode : int {
  /** Three box passes: a soft, gaussian-like falloff. */
  PAINT_LAYER_GLOW_SOFT = 0,
  /** One box pass: a hard-edged falloff. */
  PAINT_LAYER_GLOW_PRECISE = 1,
};

/** The positions of the Glow filter's parameters in its schema. */
enum PaintLayerGlowParam : int {
  PAINT_LAYER_GLOW_MODE = 0,
  /** Whole texels: the kernel's half reach. */
  PAINT_LAYER_GLOW_WIDTH = 1,
  /** The luminance the glow starts at: a higher value chokes the source to its bright core. */
  PAINT_LAYER_GLOW_SPREAD = 2,
  PAINT_LAYER_GLOW_OPACITY = 3,
  PAINT_LAYER_GLOW_COLOR = 4,
  PAINT_LAYER_GLOW_PARAM_NUM = 5,
};

/** What the Bevel filter reads its border from, the value of its #PAINT_LAYER_BEVEL_SOURCE
 * parameter. */
enum PaintLayerBevelSource : int {
  /** The content's own alpha: a row painted edge to edge has no border and is one everywhere. */
  PAINT_LAYER_BEVEL_SOURCE_ALPHA = 0,
  /** The scene-linear luminance, the one the Glow and the Noise read: the dark side of the content
   * is the border the ramp rises from. */
  PAINT_LAYER_BEVEL_SOURCE_LUMINANCE = 1,
};

/** The corner metric of the Bevel filter, the value of its #PAINT_LAYER_BEVEL_CORNER parameter. */
enum PaintLayerBevelCorner : int {
  /** The chamfer 3-4 walk: an approximation of the Euclidean distance that rounds the corners. */
  PAINT_LAYER_BEVEL_ROUND = 0,
  /** The chessboard walk: the corners stay square. */
  PAINT_LAYER_BEVEL_ANGULAR = 1,
};

/** The positions of the Bevel filter's parameters in its schema. */
enum PaintLayerBevelParam : int {
  PAINT_LAYER_BEVEL_SOURCE = 0,
  /** Whole texels the ramp takes to rise from the border to one. */
  PAINT_LAYER_BEVEL_DISTANCE = 1,
  PAINT_LAYER_BEVEL_CORNER = 2,
  /** Whole texels of the box blur laid over the finished ramp; zero leaves it as it is. */
  PAINT_LAYER_BEVEL_SMOOTH = 3,
  PAINT_LAYER_BEVEL_PARAM_NUM = 4,
};

/** The positions of the Color Match filter's parameters in its schema. */
enum PaintLayerColorMatchParam : int {
  /** On: the source colour is the picked one; off: the average of the input itself. */
  PAINT_LAYER_COLOR_MATCH_SOURCE_PICKED = 0,
  PAINT_LAYER_COLOR_MATCH_SOURCE_COLOR = 1,
  PAINT_LAYER_COLOR_MATCH_TARGET_COLOR = 2,
  /** On: a per-texel jitter of the three amounts below is laid over the grade. */
  PAINT_LAYER_COLOR_MATCH_VARIATION = 3,
  /** The jitter's reach in turns of hue. */
  PAINT_LAYER_COLOR_MATCH_VARIATION_HUE = 4,
  PAINT_LAYER_COLOR_MATCH_VARIATION_CHROMA = 5,
  PAINT_LAYER_COLOR_MATCH_VARIATION_LUMA = 6,
  PAINT_LAYER_COLOR_MATCH_PARAM_NUM = 7,
};

/** The per-texel jitter a Color Match lays over the grade: the reach in turns of hue and in shares
 * of chroma and luma. Zero amounts leave the jitter out. */
struct PaintLayerColorMatchVariation {
  float hue = 0.0f;
  float chroma = 0.0f;
  float luma = 0.0f;
};

/**
 * The Color Match grade applied to one texel \a rgb in place: each HSL component moves by the
 * target's difference from the source's, then the variation jitters it from a hash of the texel
 * (\a x, \a y). Zero amounts leave the jitter out.
 */
void paint_layer_color_match_apply(const float source_color[3],
                                   const float target_color[3],
                                   const PaintLayerColorMatchVariation &variation,
                                   int x,
                                   int y,
                                   float rgb[3]);

/** The two modes of the Deband filter. */
enum PaintLayerDebandMode : int {
  /** A triangular noise under the quantization step, breaking the bands up. */
  PAINT_LAYER_DEBAND_DEBAND = 0,
  /** The colour rounded to fewer bits, the same triangular noise on top. */
  PAINT_LAYER_DEBAND_DITHER = 1,
};

/** The positions of the Deband filter's parameters in its schema. */
enum PaintLayerDebandParam : int {
  PAINT_LAYER_DEBAND_MODE = 0,
  /** Whole bits the colour keeps: 16 is the identity's neighbourhood, 4 the coarsest. */
  PAINT_LAYER_DEBAND_BITS = 1,
  /** Which pattern of the hash family the texels read. */
  PAINT_LAYER_DEBAND_SEED = 2,
  PAINT_LAYER_DEBAND_PARAM_NUM = 3,
};

/**
 * One uniform of the Deband filter's triangular pair, from the shared
 * #paint_layer_texel_hash_uniform: the salt keeps the two passes and the three channels apart.
 */
float paint_layer_deband_noise(int x, int y, int seed, int channel, int pass);

/**
 * The Deband/Dither filter applied to \a rgb in place at the texel \a texel_xy: a triangular
 * (difference of two uniforms) noise of one quantization step, either under the colour itself or
 * under a rounding to `bits` levels, clamped to [0, 1] as the addon's clip does. A texel pointer of
 * null reads the origin, the stand-in for the callers that have no position.
 */
void paint_layer_deband_apply(float rgb[3],
                              const float params[PAINT_LAYER_DEBAND_PARAM_NUM],
                              const int texel_xy[2]);

/** The Normal Convert filter's modes, over the encoded [0, 1] channels. */
enum PaintLayerNormalConvertMode : int {
  /** The DirectX green flipped into the OpenGL one: `g = 1 - g`. */
  PAINT_LAYER_NORMAL_CONVERT_DX_TO_GL = 0,
  /** The same flip the other way. */
  PAINT_LAYER_NORMAL_CONVERT_GL_TO_DX = 1,
  /** A two-channel map's blue rebuilt from the other two: `z = sqrt(max(1 - x² - y², 0))`. */
  PAINT_LAYER_NORMAL_CONVERT_REBUILD_Z = 2,
  /** The blue channel dropped, leaving the two-channel form. */
  PAINT_LAYER_NORMAL_CONVERT_CLEAR_Z = 3,
  /** The scene-linear values encoded as sRGB, the IEC 61966-2.1 broken line. */
  PAINT_LAYER_NORMAL_CONVERT_LINEAR_TO_SRGB = 4,
  /** The sRGB values decoded to scene linear, the same broken line backwards. */
  PAINT_LAYER_NORMAL_CONVERT_SRGB_TO_LINEAR = 5,
};

/** The positions of the Normal Convert filter's parameters in its schema. */
enum PaintLayerNormalConvertParam : int {
  PAINT_LAYER_NORMAL_CONVERT_MODE = 0,
  /** On: the result decoded, brought back to unit length and encoded again. */
  PAINT_LAYER_NORMAL_CONVERT_NORMALIZE = 1,
  PAINT_LAYER_NORMAL_CONVERT_PARAM_NUM = 2,
};

/**
 * The Normal Convert filter applied to \a rgb in place, over the encoded channels: the mode's
 * conversion, then the optional normalize, which decodes, brings the vector back to unit length
 * (a length under 1e-10 stands for it) and encodes again. Alpha is not part of \a rgb and so
 * stays untouched.
 */
void paint_layer_normal_convert_apply(float rgb[3],
                                      const float params[PAINT_LAYER_NORMAL_CONVERT_PARAM_NUM]);

/**
 * The value of the parameter \a index of \a row's kind: the stored one, or the schema's default.
 * A row whose kind has no such parameter reads 0. The storage is the row's system properties, which
 * only this and #paint_layer_kind_param_set touch.
 */
float paint_layer_kind_param_get(const MaterialPaintLayer &row, int index);

/**
 * Store every parameter of \a row's kind at its default, with the schema's range and label as UI
 * data, so the UI can list them before any has been edited. Parameters already stored are kept.
 */
void paint_layer_kind_params_init(MaterialPaintLayer &row);

/** Store the parameter \a index, clamped to the schema's range. False for an unknown index. */
bool paint_layer_kind_param_set(MaterialPaintLayer &row, int index, float value);

/** The type of parameter \a index, or Float for an unknown one. */
PaintLayerKindParamType paint_layer_kind_param_type(const MaterialPaintLayer &row, int index);

/** The integer value of parameter \a index, clamped to the schema's range. */
int paint_layer_kind_param_int_get(const MaterialPaintLayer &row, int index);
bool paint_layer_kind_param_int_set(MaterialPaintLayer &row, int index, int value);

/** The boolean value of parameter \a index, or the schema default for an unknown one. */
bool paint_layer_kind_param_bool_get(const MaterialPaintLayer &row, int index);
bool paint_layer_kind_param_bool_set(MaterialPaintLayer &row, int index, bool value);

/** The RGBA value of a Color parameter \a index, or the schema default for an unknown one. */
void paint_layer_kind_param_color_get(const MaterialPaintLayer &row,
                                      int index,
                                      float r_color[4]);
bool paint_layer_kind_param_color_set(MaterialPaintLayer &row,
                                      int index,
                                      const float color[4]);

/**
 * The float[3] value of a Vector parameter \a index, or the schema default for an unknown one.
 * The storage is an array property like a Color's; the packing widens it to three consecutive
 * slots the way a Color is widened, so the readers of the packed array need no new case.
 */
void paint_layer_kind_param_vector_get(const MaterialPaintLayer &row,
                                       int index,
                                       float r_vector[3]);
bool paint_layer_kind_param_vector_set(MaterialPaintLayer &row,
                                       int index,
                                       const float vector[3]);

/** Whether \a row's kind has a Ramp parameter (the Color Ramp filter). */
bool paint_layer_kind_has_ramp_param(const MaterialPaintLayer &row);

/**
 * The row's ramp payload, allocated with the default black-to-white band when it has none. Only a
 * kind with a Ramp parameter gets one; returns null for every other kind.
 */
struct MaterialPaintLayerRamp *BKE_paint_layers_ramp_ensure(MaterialPaintLayer &row);

/** The row's ramp band, or null when it has no ramp payload. */
const struct ColorBand *BKE_paint_layers_ramp_get(const MaterialPaintLayer &row);

/** A hash of every ramp stop, for the bake and composite caches. */
uint64_t paint_layer_ramp_hash(const struct ColorBand &band);

/** Whether \a row's kind has a Curves parameter (the RGB Curves filter). */
bool paint_layer_kind_has_curves_param(const MaterialPaintLayer &row);

/**
 * The row's curves payload, allocated with a flat 0..1 four-curve mapping when it has none. Only a
 * kind with a Curves parameter gets one; returns null for every other kind.
 */
struct MaterialPaintLayerCurves *BKE_paint_layers_curves_ensure(MaterialPaintLayer &row);

/** The row's curve mapping, or null when it has no curves payload. */
const struct CurveMapping *BKE_paint_layers_curves_get(const MaterialPaintLayer &row);

/**
 * Sync \a ma's generated curves nodes with the row's curve mapping, in place, and mark the bake
 * accordingly. \a bmain is the main the tree updates run against. Called from the RNA update of
 * the mapping pointer, which the curve widget fires after every edit of it; during a point drag
 * (inside #BKE_paint_layers_curves_live_begin) the bake flags are left alone.
 * \return true when \a data is a row's curve mapping, whether or not the sync succeeded.
 */
bool BKE_paint_layers_curves_edited(Main &bmain, Material &ma, const void *data);

/** A hash of the curves' shape, levels and tone, for the bake and composite caches. */
uint64_t paint_layer_curves_hash(const struct CurveMapping &curve_mapping);

/* -------------------------------------------------------------------- */
/** \name Kind payload registry
 *
 * One list owns every pointer payload a kind keeps outside #MaterialPaintLayer::system_properties
 * (a color balance, a channel mixer). The consumers walk it instead of naming each payload, so a
 * third payload is a #PaintLayerPayloadInfo entry and a schema entry of its kind.
 * \{ */

/** Whether \a row's kind has a parameter of \a type (a payload kind has exactly one). */
bool paint_layer_kind_has_payload_param(const MaterialPaintLayer &row,
                                        PaintLayerKindParamType type);

/** The registry entry of \a type, or null when no payload of that type is registered. */
const PaintLayerPayloadInfo *paint_layer_payload_info(PaintLayerKindParamType type);

/** The row's payload of \a type, created with its neutral defaults when it has none. */
void *paint_layer_payload_ensure(MaterialPaintLayer &row, PaintLayerKindParamType type);

/** Free every registered payload \a row holds and clear its pointer. */
void paint_layer_payload_free(MaterialPaintLayer &row);

/** Copy every registered payload of \a src into \a dst, allocating a duplicate of each. */
void paint_layer_payload_copy(const MaterialPaintLayer &src, MaterialPaintLayer &dst);

/**
 * Copy the Text Decal payload of \a src onto \a dst as owned sub-data. The Text object is shared,
 * because the content belongs to it; \a take_object_user adds the copy's user where the caller's
 * copy path does not add it through the row's dependencies. The coverage map is never shared: a
 * copy starts without one and rebuilds its own raster.
 */
void paint_layer_text_decal_copy(MaterialPaintLayer &dst,
                                 const MaterialPaintLayer &src,
                                 bool take_object_user);

/** A hash of every payload \a row holds, for the bake and composite caches. */
uint64_t paint_layer_payload_hash(const MaterialPaintLayer &row);

/** Write every payload \a row holds, in registry order, each as its own DNA struct. */
void paint_layer_payload_write(BlendWriter &writer, const MaterialPaintLayer &layer);

/** Read every payload of \a layer, giving a kind that supports one its defaults when absent. */
void paint_layer_payload_read(BlendDataReader &reader, MaterialPaintLayer &layer);

/**
 * Tag \a ma when \a data is the payload of \a type of any row, its mask items, effects or children,
 * through the registry entry's edit rule. Returns whether the payload was found.
 */
bool paint_layer_payload_edited(Material &ma, const void *data, PaintLayerKindParamType type);

/** \} */

/** Whether \a row's kind has a Color Balance parameter (the Color Balance filter). */
bool paint_layer_kind_has_color_balance_param(const MaterialPaintLayer &row);

/**
 * The row's color balance payload, or the neutral one when the row has none.
 * The neutral payload is owned by this function, so callers never manufacture their own.
 */
const MaterialPaintLayerColorBalance &paint_layer_color_balance_or_neutral(
    const MaterialPaintLayer &row);

/**
 * Fold \a balance into the 12 numbers both the CPU composite and the generated graph read: the
 * per-channel triples of `out_i = pow(max(c_i * A_i + B_i, 0), E_i)` laid at
 * #PaintLayerColorBalanceParam's positions. The one place that knows the formulas — its callers
 * are the CPU description, the graph builder and the GPU gather, none of which re-derives them.
 */
void paint_layer_color_balance_fold(const MaterialPaintLayerColorBalance &balance,
                                    float r_params[PAINT_LAYER_COLOR_BALANCE_FOLDED_NUM]);

/**
 * The Color Balance filter applied to \a rgb in place, at full strength, through the same fold the
 * CPU composite and the graph read. The C++ reference the parity tests compare against.
 */
void paint_layer_color_balance_apply(const MaterialPaintLayerColorBalance &balance, float rgb[3]);

/** A hash of the balance's method and every stored value, for the bake cache. */
uint64_t paint_layer_color_balance_hash(const MaterialPaintLayerColorBalance &balance);

/** Whether \a row's kind has a Channel Mixer parameter (the Channel Mixer filter). */
bool paint_layer_kind_has_channel_mixer_param(const MaterialPaintLayer &row);

/** The row's matrix, or null when it has no channel-mixer payload. */
const struct MaterialPaintLayerChannelMixer *BKE_paint_layers_channel_mixer_get(
    const MaterialPaintLayer &row);

/* The Channel Mixer's fold, vector read-out and apply live in `paint_layer_formula.hh`. */

/** A hash of every stored value of the matrix, for the bake cache. */
uint64_t paint_layer_channel_mixer_hash(const MaterialPaintLayerChannelMixer &mixer);

/**
 * The position of the parameter \a name in \a row's kind's schema, or -1 when the kind has no
 * parameter of that name. The exposed-parameters list stores the position, so a rebuild of the
 * list names the same parameter the row's own schema has.
 */
int paint_layer_kind_param_index(const MaterialPaintLayer &row, const char *name);

/** The kind of \a row, or null when the file names one this build does not know. */
const PaintLayerKindInfo *paint_layer_kind_find(int8_t source, int16_t subtype);

/**
 * The kind schemas of the procedural generators, which #paint_layer_kind_find walks right after
 * the registry's own. Defined in `paint_layers_kind_generators.cc`, beside the generator table the
 * schemas answer for, so a generator's schema and its descriptor are read together.
 */
Span<const PaintLayerKindInfo> paint_layer_kind_generator_kinds();

/**
 * The eight placement entries every generator schema starts with, the DNA's order; the dynamic
 * generator schema (a node-group pattern) opens its own schema with them. Defined in
 * `paint_layers_kind_generators.cc`, beside the macro that spells them.
 */
Span<const PaintLayerKindParam> paint_layer_generator_placement_params();

/**
 * The ramp entry every generator schema ends with: the payload lives in
 * #MaterialPaintLayer::ramp, so the entry carries no storage. Defined in
 * `paint_layers_kind_generators.cc`.
 */
const PaintLayerKindParam *paint_layer_generator_ramp_param();

/**
 * The shared Global block every generator schema carries before its ramp: `global_blur`,
 * `global_balance`, `global_contrast`, `global_invert`. The dynamic node-group schema appends it
 * between the tree's own parameters and the ramp. Defined in `paint_layers_kind_generators.cc`.
 */
Span<const PaintLayerKindParam> paint_layer_generator_global_params();

/**
 * The kind of \a row: #paint_layer_kind_find's static answer, except for the kinds flagged
 * #PAINT_LAYER_KIND_DYNAMIC_SCHEMA, whose parameter schema lives on the definition the row reads
 * (a node group's interface, a chain definition's members) rather than in the registry table.
 * Those answer with the dynamic descriptor built from #MaterialPaintLayer::kind_tree (or
 * #MaterialPaintLayer::material for a chain), cached and invalidated with the definition; a row
 * whose definition is missing or malformed answers the static entry with its empty schema.
 *
 * Every parameter reader walks here, so a dynamic kind needs no branch beside it -- but a caller
 * that only has (source, subtype), with no row to read a definition from, keeps answering from
 * #paint_layer_kind_find. Defined in `paint_layers_kind_dynamic.cc`.
 */
const PaintLayerKindInfo *paint_layer_kind_of(const MaterialPaintLayer &row);

/**
 * The dynamic kind descriptor of \a row, or null when the row's kind is not a dynamic one or its
 * definition is gone. The descriptor is built from the definition and cached; the caller treats it
 * exactly like a static schema.
 */
const PaintLayerKindInfo *paint_layer_kind_dynamic_of(const MaterialPaintLayer &row);

/** Whether \a row's kind may take the role the row has; false for an unknown kind. */
bool paint_layer_kind_role_allowed(const MaterialPaintLayer &row);

/** Whether \a row's kind has \a flag; an unknown kind has none. */
inline bool paint_layer_kind_has_flag(const MaterialPaintLayer &row, const PaintLayerKindFlag flag)
{
  const PaintLayerKindInfo *info = paint_layer_kind_of(row);
  return info != nullptr && (info->flags & flag) != 0;
}

/** Whether \a row is a map-driven mask coverage operator (Color ID or UV Island). */
inline bool paint_layer_kind_is_map_coverage(const MaterialPaintLayer &row)
{
  return paint_layer_kind_has_flag(row, PAINT_LAYER_KIND_MAP_COVERAGE);
}

/** Whether \a row is a transform effect (a Transform Mapping or a Mirror): it transforms the UV
 * the row it hangs on reads its content at, instead of correcting a colour. */
inline bool paint_layer_kind_transforms_input(const MaterialPaintLayer &row)
{
  return paint_layer_kind_has_flag(row, PAINT_LAYER_KIND_TRANSFORMS_INPUT);
}

/** The channel \a row's kernel reads instead of the channel it hangs on, or -1 for one that reads
 * the channel it works in. The registry's one answer, so the input describe, the filters rule, the
 * bake and the anchor reading cannot name a cross-channel kind differently. */
inline int paint_layer_effect_reads_channel(const MaterialPaintLayer &row)
{
  const PaintLayerKindInfo *info = paint_layer_kind_of(row);
  return (info != nullptr) ? int(info->reads_channel) : -1;
}

/** Whether \a row reads the Height the stack lays, not the channel it hangs on. */
inline bool paint_layer_effect_reads_height(const MaterialPaintLayer &row)
{
  return paint_layer_effect_reads_channel(row) == PAINT_MATERIAL_CHANNEL_HEIGHT;
}

/** Whether \a row lays into the colour channels alone, never into the channel it reads (a Normal
 * to Mask); its input is then a channel record of its own, the switch the kernel stands or falls
 * by. */
inline bool paint_layer_kind_writes_only_colour_channels(const MaterialPaintLayer &row)
{
  const PaintLayerKindInfo *info = paint_layer_kind_of(row);
  return info != nullptr && info->writes_only_colour_channels;
}

/** Whether \a row's kind computes a result with an alpha of its own (a Drop Shadow). */
inline bool paint_layer_kind_result_has_alpha(const MaterialPaintLayer &row)
{
  return paint_layer_kind_has_flag(row, PAINT_LAYER_KIND_RESULT_HAS_ALPHA);
}

/** Whether the effect kind \a filter's result at a texel is fed by the whole canvas or by the
 * canvas size (#PAINT_LAYER_KIND_EFFECT_WHOLE_MAP), so the coverage culling cannot skip its bake.
 * False for a kind the registry does not name, which the plan classifies on its own. */
inline bool paint_layer_effect_whole_map(const int16_t filter)
{
  const PaintLayerKindInfo *info = paint_layer_kind_find(MA_PAINT_LAYER_SOURCE_FILTER, filter);
  return info != nullptr && (info->flags & PAINT_LAYER_KIND_EFFECT_WHOLE_MAP) != 0;
}

/** Whether \a row's kind is a local function of the buffer coordinates it is given
 * (#PAINT_LAYER_KIND_EFFECT_REGION_EXACT), so the region patch may run the whole kernel over a
 * small buffer. False for a kind the registry does not name: a new kind leaves the flag off until
 * proven local, which refuses the region patch rather than laying a shifted result. The
 * parameterizations that break the locality stay parameterized checks at the region gate. */
inline bool paint_layer_effect_region_exact(const MaterialPaintLayer &row)
{
  const PaintLayerKindInfo *info = paint_layer_kind_of(row);
  return info != nullptr && (info->flags & PAINT_LAYER_KIND_EFFECT_REGION_EXACT) != 0;
}

/** Whether \a row is the inert Anchor Point marker. */
inline bool paint_layer_kind_is_anchor_point_marker(const MaterialPaintLayer &row)
{
  return paint_layer_kind_has_flag(row, PAINT_LAYER_KIND_ANCHOR_POINT_MARK);
}

/** Whether \a row reads a slice an Anchor Point publishes. */
inline bool paint_layer_kind_reads_anchor_point(const MaterialPaintLayer &row)
{
  return paint_layer_kind_has_flag(row, PAINT_LAYER_KIND_READS_ANCHOR_POINT);
}

/** Whether \a row's kind allows its map to be a stroke target; false for an unknown kind. */
inline bool paint_layer_kind_map_paintable(const MaterialPaintLayer &row)
{
  const PaintLayerKindInfo *info = paint_layer_kind_of(row);
  return info != nullptr && info->map_paintable;
}

/**
 * Report the IDs \a row itself holds, not those of its mask items, effects or children: the
 * consumers already recurse over those lists in their own order.
 *
 * A map-coverage operator reads one structural map, in its Base Color record: reporting that record
 * alone (rather than walking every record) keeps the ID walk, the map collection and the map copy
 * in step with what the kind actually samples.
 */
inline void paint_layer_dependencies(MaterialPaintLayer &row,
                                     const FunctionRef<void(PaintLayerDependency &)> fn)
{
  /* The source first: it is what a Material row is, and the bake below is built from it. */
  if (row.material != nullptr || row.source == MA_PAINT_LAYER_SOURCE_MATERIAL) {
    PaintLayerDependency dep{reinterpret_cast<ID **>(&row.material),
                             PaintLayerDependencyKind::SourceMaterial,
                             PAINT_LAYER_DEP_TOPOLOGY | PAINT_LAYER_DEP_PIXELS |
                                 PAINT_LAYER_DEP_OWNERSHIP,
                             -1};
    fn(dep);
  }
  /* A Curve Patch row owns its curve container and brush snapshot outright: both are reported
   * with owner semantics, like the material of a Material row. */
  if (row.curve_patch != nullptr) {
    if (row.curve_patch->vectors != nullptr) {
      PaintLayerDependency dep{reinterpret_cast<ID **>(&row.curve_patch->vectors),
                               PaintLayerDependencyKind::CurvePatchVectors,
                               PAINT_LAYER_DEP_TOPOLOGY | PAINT_LAYER_DEP_PIXELS |
                                   PAINT_LAYER_DEP_OWNERSHIP,
                               -1};
      fn(dep);
    }
    if (row.curve_patch->brush != nullptr) {
      PaintLayerDependency dep{reinterpret_cast<ID **>(&row.curve_patch->brush),
                               PaintLayerDependencyKind::BrushPreset,
                               PAINT_LAYER_DEP_TOPOLOGY | PAINT_LAYER_DEP_PIXELS |
                                   PAINT_LAYER_DEP_OWNERSHIP,
                               -1};
      fn(dep);
    }
  }
  /* The node-group kind's definition: the tree is a user the row keeps alive, and its interface is
   * the parameter schema, so a different tree (or an edit of it) rebuilds the row. */
  if (row.kind_tree != nullptr) {
    PaintLayerDependency dep{reinterpret_cast<ID **>(&row.kind_tree),
                             PaintLayerDependencyKind::DefinitionTree,
                             PAINT_LAYER_DEP_TOPOLOGY | PAINT_LAYER_DEP_OWNERSHIP,
                             -1};
    fn(dep);
  }
  /* The frame controller: its own transform is read by the generated Texture Coordinate node, so a
   * pointer change is topology and the object must stay alive while the row names it. */
  if (row.projection_object != nullptr) {
    PaintLayerDependency dep{reinterpret_cast<ID **>(&row.projection_object),
                             PaintLayerDependencyKind::ProjectionObject,
                             PAINT_LAYER_DEP_TOPOLOGY | PAINT_LAYER_DEP_OWNERSHIP,
                             -1};
    fn(dep);
  }
  /* The Text Decal's source: its content is baked into the row's maps, so the row keeps it alive
   * and its pixels invalidate the baked raster. The text does not change the structure of the
   * generated graph, so unlike a projection controller it is not topology. */
  if (row.text_decal != nullptr && row.text_decal->text_object != nullptr) {
    PaintLayerDependency dep{reinterpret_cast<ID **>(&row.text_decal->text_object),
                             PaintLayerDependencyKind::TextDecalObject,
                             PAINT_LAYER_DEP_PIXELS | PAINT_LAYER_DEP_OWNERSHIP,
                             -1};
    fn(dep);
  }
  /* The object the 3D bend curve is written in: a pinned user, so the text does not have to
   * re-guess "the first mesh that uses the material" on every refresh. Its transform reaches the
   * projected curve, so it invalidates pixels; it does not change the generated graph. */
  if (row.text_decal != nullptr && row.text_decal->bend_painted_object != nullptr) {
    PaintLayerDependency dep{reinterpret_cast<ID **>(&row.text_decal->bend_painted_object),
                             PaintLayerDependencyKind::TextDecalBendObject,
                             PAINT_LAYER_DEP_PIXELS | PAINT_LAYER_DEP_OWNERSHIP,
                             -1};
    fn(dep);
  }
  if (row.text_decal != nullptr && row.text_decal->coverage != nullptr) {
    /* Topology too: the generated graph samples the map, so a new one rebuilds the row. */
    PaintLayerDependency dep{reinterpret_cast<ID **>(&row.text_decal->coverage),
                             PaintLayerDependencyKind::TextDecalCoverage,
                             PAINT_LAYER_DEP_TOPOLOGY | PAINT_LAYER_DEP_PIXELS |
                                 PAINT_LAYER_DEP_OWNERSHIP,
                             -1};
    fn(dep);
  }
  /* The bend curve is a row marker (#MaterialPaintLayerText::bend_curve_row), not a pointer: the
   * curve row owns its own container, so the text row walks no user on it. The bake cache follows:
   * the colour maps by channel, then the shared coverage map. */
  if (row.bake != nullptr) {
    for (int i = 0; i < PAINT_MATERIAL_CHANNEL_NUM; i++) {
      PaintLayerDependency dep{reinterpret_cast<ID **>(&row.bake->images[i]),
                               PaintLayerDependencyKind::BakeCache,
                               PAINT_LAYER_DEP_PIXELS | PAINT_LAYER_DEP_OWNERSHIP,
                               int8_t(i)};
      fn(dep);
    }
    PaintLayerDependency coverage_dep{reinterpret_cast<ID **>(&row.bake->coverage),
                                      PaintLayerDependencyKind::BakeCache,
                                      PAINT_LAYER_DEP_PIXELS | PAINT_LAYER_DEP_OWNERSHIP,
                                      -1};
    fn(coverage_dep);
  }
  if (paint_layer_kind_is_map_coverage(row)) {
    for (int i = 0; i < row.channels_num; i++) {
      MaterialPaintLayerChannel &record = row.channels[i];
      if (record.channel != PAINT_MATERIAL_CHANNEL_BASE_COLOR) {
        continue;
      }
      /* The slot is the stored `Image *`, which shares its address with the `ID *` it starts with. */
      PaintLayerDependency dep{reinterpret_cast<ID **>(&record.image),
                               PaintLayerDependencyKind::ImageMap,
                               PAINT_LAYER_DEP_PIXELS | PAINT_LAYER_DEP_OWNERSHIP,
                               int8_t(record.channel)};
      fn(dep);
      return;
    }
    return;
  }
  /* A kind that reads the row's own slot (a Channel Split) reports it the way a map-coverage
   * operator reports its map: the slot is the one map the kernel samples, so the pixels move the
   * caches that read it and the row keeps the image alive. */
  if (const PaintLayerKindInfo *info = paint_layer_kind_of(row);
      info != nullptr && info->reads_image_slot)
  {
    PaintLayerDependency dep{reinterpret_cast<ID **>(&row.effect_image),
                             PaintLayerDependencyKind::ImageMap,
                             PAINT_LAYER_DEP_PIXELS | PAINT_LAYER_DEP_OWNERSHIP,
                             -1};
    fn(dep);
  }
  for (int i = 0; i < row.channels_num; i++) {
    MaterialPaintLayerChannel &record = row.channels[i];
    /* The slot is the stored `Image *`, which shares its address with the `ID *` it starts with. */
    PaintLayerDependency dep{reinterpret_cast<ID **>(&record.image),
                             PaintLayerDependencyKind::ImageMap,
                             PAINT_LAYER_DEP_PIXELS | PAINT_LAYER_DEP_OWNERSHIP,
                             int8_t(record.channel)};
    fn(dep);
  }
}

/** Read-only counterpart: the callee must not write through the slot. */
inline void paint_layer_dependencies(const MaterialPaintLayer &row,
                                     const FunctionRef<void(const PaintLayerDependency &)> fn)
{
  paint_layer_dependencies(const_cast<MaterialPaintLayer &>(row),
                           [&](PaintLayerDependency &dep) { fn(dep); });
}

/** \} */

/** The ID walk flags a dependency is reported with. */
inline LibraryForeachIDCallbackFlag paint_layer_dependency_foreach_flag(const PaintLayerDependency &dep)
{
  switch (dep.kind) {
    case PaintLayerDependencyKind::ImageMap:
    case PaintLayerDependencyKind::BakeCache:
    case PaintLayerDependencyKind::SourceMaterial:
    case PaintLayerDependencyKind::CurvePatchVectors:
    case PaintLayerDependencyKind::BrushPreset:
    case PaintLayerDependencyKind::ProjectionObject:
    case PaintLayerDependencyKind::TextDecalObject:
    case PaintLayerDependencyKind::TextDecalCoverage:
    case PaintLayerDependencyKind::TextDecalBendObject:
    case PaintLayerDependencyKind::DefinitionTree:
      return IDWALK_CB_USER;
  }
  return IDWALK_CB_NOP;
}

}  // namespace blender
