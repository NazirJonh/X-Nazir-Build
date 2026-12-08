/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/** \file
 * \ingroup bke
 *
 * Flattens a layer stack -- a chain of Mix nodes over Image Textures -- into one buffer.
 *
 * This is the interactive half of the pair that turns a material into a single buffer; the other
 * is the bake in `ED_material_bake.hh`. Which one applies is not a user choice but a property of
 * the graph, decided by #BKE_paint_material_source_resolve and by whether
 * #BKE_paint_material_composite_stack_from_material can express the channel as a layer stack:
 *
 * - A plain stack of image layers composites here, on the CPU, in milliseconds, and can be
 *   refreshed for a single rectangle. That is what makes a stroke show its own result on the
 *   composite canvas within a frame.
 * - Anything else -- procedural nodes, math, ramps -- has to go through the bake, which is
 *   general but costs a shader compile and an EEVEE job, and can only ever be recomputed whole.
 *
 * The two must never both be considered authoritative for the same channel: whenever a stack is
 * derived here the composite is the answer, and the bake is not consulted.
 *
 * Free of GPU and of #Object, like the resolver it builds on.
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "BLI_array.hh"
#include "BLI_function_ref.hh"
#include "BLI_hash.hh"
#include "BLI_index_range.hh"
#include "BLI_map.hh"
#include "BLI_math_matrix_types.hh"
#include "BLI_math_vector_types.hh"
#include "BLI_span.hh"
#include "BLI_vector.hh"

#include "BKE_paint_blend.hh"
#include "BKE_paint_layers_generator_registry.hh"
#include "BKE_paint_layers_slice.hh"
#include "BKE_paint_layers_tile.hh"
#include "BKE_paint_material_composite_surface.hh"

#include "DNA_scene_types.h"
#include "DNA_uuid_types.h"
#include "DNA_material_types.h"
#include "DNA_scene_types.h"

namespace blender {

namespace ocio {
class ColorSpace;
}
using ColorSpace = ocio::ColorSpace;

struct ColorBand;
struct CurveMapping;
struct ImBuf;
struct Image;
struct Main;
struct Object;
struct Mesh;
struct bNode;
struct bNodeTree;
struct ImageUser;
struct Material;
struct rcti;

/* #eMaterialPaintBlend, the codes past the Mix node's range, lives in BKE_paint_blend.hh. */

/**
 * How a layer combines with what is below it: every mode a Mix node offers.
 *
 * The values match the `MA_RAMP_*` codes the node itself stores, so the description's one table
 * (#BKE_paint_layers_blend_to_ramp) maps straight onto this and no second table can drift from it.
 * #NormalCombine is the one non-Mix operation and sits past the end of the ramp range.
 */
enum class CompositeBlend : int8_t {
  Mix = 0,          /* MA_RAMP_BLEND */
  Add = 1,          /* MA_RAMP_ADD */
  Multiply = 2,     /* MA_RAMP_MULT */
  Subtract = 3,     /* MA_RAMP_SUB */
  Screen = 4,       /* MA_RAMP_SCREEN */
  Divide = 5,       /* MA_RAMP_DIV */
  Difference = 6,   /* MA_RAMP_DIFF */
  Darken = 7,       /* MA_RAMP_DARK */
  Lighten = 8,      /* MA_RAMP_LIGHT */
  Overlay = 9,      /* MA_RAMP_OVERLAY */
  Dodge = 10,       /* MA_RAMP_DODGE */
  Burn = 11,        /* MA_RAMP_BURN */
  Hue = 12,         /* MA_RAMP_HUE */
  Saturation = 13,  /* MA_RAMP_SAT */
  Value = 14,       /* MA_RAMP_VAL */
  Color = 15,       /* MA_RAMP_COLOR */
  SoftLight = 16,   /* MA_RAMP_SOFT */
  LinearLight = 17, /* MA_RAMP_LINEAR */
  Exclusion = 18,   /* MA_RAMP_EXCLUSION */
  /**
   * Combine two tangent-space normal maps, rather than blending their encoded bytes.
   *
   * Encoded normals are not colours: averaging two of them channel by channel flattens the
   * relief instead of laying one over the other, which is why every layer stack that supports
   * normals has an operation of its own for it. This is the whiteout blend -- the detail map's
   * slope added to the base map's, renormalized -- which is what "overlay"/"add" means for a
   * normal layer.
   *
   * Nothing in a plain Mix chain selects this: a Mix node really does interpolate the encoded
   * values, and reproducing it any other way would make the composite disagree with the render.
   * It exists for the graph shapes that genuinely combine normals.
   */
  NormalCombine = 19,
  /**
   * The six modes past the Mix node's range (#MA_PAINT_BLEND_*): the same numbers here, so a row's
   * blend reaches the CPU and the group's `Mode` input without a translation that could drift.
   *
   * The GPU builds each of them out of nodes the group already uses -- Overlay with its two colours
   * exchanged is Hard Light, and the rest are Compare/Switch choices between branches that exist --
   * while the CPU writes the arithmetic directly (see #BKE_paint_blend_apply). The two
   * must agree texel for texel, which is what the parity tests in `paint_layers_graph_eval_test.cc`
   * hold them to.
   */
  HardLight = 20,
  VividLight = 21,
  PinLight = 22,
  LinearBurn = 23,
  LighterColor = 24,
  DarkerColor = 25,
};

static_assert(int(CompositeBlend::Mix) == MA_RAMP_BLEND);
static_assert(int(CompositeBlend::Exclusion) == MA_RAMP_EXCLUSION);
static_assert(int(CompositeBlend::HardLight) == MA_PAINT_BLEND_HARD_LIGHT);
static_assert(int(CompositeBlend::DarkerColor) == MA_PAINT_BLEND_DARKER_COLOR);

/**
 * The maximum number of scalar parameters any filter's fold can produce.
 * Wide enough for a Color Balance's folded triples, and for a kind whose schema carries a colour:
 * a colour lays its three channels across the three slots at its place in the schema order, which
 * keeps every kind within this many floats.
 */
inline constexpr int PAINT_MATERIAL_COMPOSITE_FILTER_PARAMS_NUM = 12;

/**
 * The most transform effects (a Transform Mapping, a Mirror) one map read composes: the CPU
 * resample builds one step per effect and the generated graph chains one per effect, so this is
 * the CPU and the graph's shared cap -- a description leaves the extras out, the way it leaves a
 * no-op effect out. The combined preview packs fewer still
 * (#PAINT_MATERIAL_COMBINED_INPUT_STEP_MAX) and refuses the row to the CPU past its own limit.
 */
inline constexpr int PAINT_MATERIAL_COMPOSITE_INPUT_TRANSFORM_MAX = 8;

/**
 * The most transform steps the combined preview's shader composes ahead of a row's own mapping.
 * The refusal reads it: past this many, the row falls to the CPU rather than shading a step as if
 * it were not there.
 */
inline constexpr int PAINT_MATERIAL_COMBINED_INPUT_STEP_MAX = 2;

/**
 * A flat colour standing in for a map, scene linear.
 *
 * A channel with no map reduces to a constant; carrying it here rather than manufacturing a
 * one-pixel image keeps the CPU path free of sampling. Its alpha is content alpha, never coverage
 * (see #PaintMaterialCompositeRowParams::color_alpha_coverage). Read by the linear evaluator only.
 */
struct PaintMaterialCompositeConstant {
  float constant_color[4] = {};
  bool has_constant_color = false;
  /**
   * The side of the logical canvas the row's stored map is a crop of (#PaintLayerContentRegions::
   * logical_side). Zero means the stored map is the logical canvas itself, which is every row that
   * is not a Curve Patch crop or ATLAS. A positive side says the map's own size is a crop (a SINGLE
   * region) or an atlas, and the composite canvas has to be the logical one instead: the crop's
   * Mapping then places the stored pixels on it, where reading the stored size as the canvas would
   * stretch them to fill it.
   */
  int content_logical_side = 0;
};

/**
 * What a projected read takes from the painted object, copied on the main thread so a background
 * bake never touches the evaluated object or mesh (see #PaintLayerSurfaceRef). Everything is
 * resolved for one object and one material: the slots that hold it, the matrices and the identity
 * hash the main-thread path would read from the object, so a hash taken from the snapshot equals
 * the one taken from the object. The snapshot is immutable once built, which is what lets the
 * composite's parallel tasks read it without a lock.
 *
 * Created by #BKE_paint_material_projection_snapshot_create, owned by whoever runs the bake, and
 * released on the main thread by #BKE_paint_material_projection_snapshot_free.
 */
struct PaintMaterialProjectionSnapshot {
  /** A controller Empty a row's frame may live in. */
  struct Controller {
    /** Compared, never dereferenced. */
    const Object *object = nullptr;
    uint32_t uid = 0;
    float4x4 object_to_world = float4x4::identity();
    float4x4 world_to_object = float4x4::identity();
  };

  /** The object the snapshot was taken of. Compared, never dereferenced. */
  const Object *object = nullptr;
  uint32_t object_uid = 0;
  /**
   * A shallow copy of the evaluated mesh (its arrays are shared, so a later edit of the original
   * copies on write and leaves this one alone), with the triangles and corner normals already
   * computed so no worker fills a lazy cache.
   */
  const Mesh *mesh = nullptr;
  /** The slot count of the object, and which of its slots hold the material. */
  int totcol = 0;
  Array<bool> slot_matches;
  float4x4 object_to_world = float4x4::identity();
  Vector<Controller> controllers;
  /** The render UV map the surface reads, and the mesh content hash the identity is built on. */
  std::string uv_map_name;
  /** The UDIM tile of the object's UVs (#BKE_paint_layers_gradient_surface_object_tile). */
  int uv_tile = 0;
  /**
   * The UDIM tiles of the UVs a bake of this object renders one by one, empty for the single-tile
   * scheme. A bake names the tile of every render itself; the list only lets a reader of the
   * snapshot tell which tiles are part of the bake instead of asking the mesh, which a worker may
   * not read.
   */
  Vector<int> uv_tiles;
  uint64_t content_hash = 0;
  /** #composite_projection_surface_identity of the object and the material. */
  uint64_t surface_identity = 0;

  /** The snapshot of \a controller, or null when the snapshot was taken without it. */
  const Controller *controller_find(const Object *controller) const
  {
    for (const Controller &candidate : this->controllers) {
      if (candidate.object == controller) {
        return &candidate;
      }
    }
    return nullptr;
  }
};

/**
 * Snapshot \a object (an evaluated object) for the rows of \a material, with the matrices of
 * \a controllers. Main thread only. Null when the object has no mesh the projection could read
 * (no UV, no triangles, an edit-mesh wrapper), in which case the caller bakes on the main thread.
 * \a uv_tiles are the tiles of the object's tile block (#PaintMaterialProjectionSnapshot::uv_tiles).
 */
PaintMaterialProjectionSnapshot *BKE_paint_material_projection_snapshot_create(
    const Object &object,
    const Material &material,
    Span<const Object *> controllers,
    Span<int> uv_tiles = {});

/** Release \a snapshot and its mesh. Main thread only; null is a no-op. */
void BKE_paint_material_projection_snapshot_free(PaintMaterialProjectionSnapshot *snapshot);

/**
 * The projection of a row's own map, as the CPU bake reads it.
 *
 * #object is the painted object whose UV space the bake writes and whose panel provides the
 * position and normal at each texel; null when no object was recorded (a material preview without
 * a paint context), in which case the bake produces a transparent map rather than reading the map
 * at the wrong UV.
 *
 * #object and #controller are the original objects, not evaluated copies: the bake writes the
 * original mesh's UV space, which is what painting edits. When a modifier changes the topology the
 * evaluated surface no longer matches that UV layout, so the projection follows the original mesh
 * and its transform.
 */
struct PaintMaterialCompositeProjection {
  bool present = false;
  /** #eMaterialPaintLayerMappingSpace. */
  int16_t space = 0;
  /** #eMaterialPaintLayerProjectionAxis. */
  int8_t axis = 0;
  /** #eMaterialPaintLayerProjectionCubeLayout. */
  int8_t cube_layout = 0;
  float center[3] = {};
  /** The frame's full extent per axis: the composite divides the offset by its half. */
  float size[3] = {1.0f, 1.0f, 1.0f};
  float rotation[3] = {};
  /**
   * A Decal frame derived from a UV point (a transform effect's) sets the radius its patch grows
   * to, in object units; zero keeps the radius the frame's size gives (a Decal row's).
   */
  float patch_radius = 0.0f;
  /** Face blend 0..1 of Box and Triplanar. */
  float blend = 0.0f;
  /** #eMaterialPaintLayerProjectionFlag: clip the projection to its frame. */
  bool clip = true;
  /** Limit the projection to a depth slab along the axis, of the frame's size on it. */
  bool depth = true;
  /** Fade the projection out on faces that turn away from the axis. */
  bool facing = true;
  /**
   * The facing weight's baked scale and offset: the frame-space normal component along the axis
   * runs through the same clamped Multiply Add and hermite the generated graph's Math nodes do.
   */
  float facing_scale = 0.0f;
  float facing_offset = 0.0f;
  /**
   * The per-axis image-aspect factors, applied to the frame-space position before the UV square
   * and the frame factor read it; the depth axis keeps one.
   */
  float aspect[3] = {1.0f, 1.0f, 1.0f};
  /**
   * The tiling of the map over the frame per UV axis: it multiplies the UV only, never the frame
   * factor, so the footprint stays the frame and the map repeats inside it.
   */
  float tiling[2] = {1.0f, 1.0f};
  /**
   * The destination UDIM tile of this bake, 1001 for the base tile. The source map is acquired and
   * sampled from the same tile when it is tiled.
   */
  int tile_number = PAINT_TILE_NUMBER_BASE;
  /** The source map is a tiled image: the shader wraps the projected UV inside the tile. */
  bool source_tiled = false;
  /** The painted object whose UV space the bake writes. */
  const Object *object = nullptr;
  /**
   * What a background bake reads of #object and #controller instead of dereferencing them. When
   * set, the bake never touches either object; #object stays as the identity to compare.
   */
  const PaintMaterialProjectionSnapshot *snapshot = nullptr;
  /** The object whose space the frame lives in, or null for the painted object's space. */
  const Object *controller = nullptr;
  /** The material whose slots restrict the baked triangles. */
  const Material *material = nullptr;
};

/**
 * The UV mapping of a row's own map (a Fill layer, correction or mask): when #enabled, the map is
 * read through the Mirror fold of the axes in #mirror_axes around #mirror_center, then
 * `uv' = (R * uv) * scale + offset` with Repeat edges, the transform the Vector Rotate and Mapping
 * nodes of the generated graph apply, with the fold's Vector Math nodes in front of them. Copied
 * from the description when the stack is derived; the resample happens while the buffers are
 * acquired, so the evaluator reads the remapped buffer and never sees these.
 */
struct PaintMaterialCompositeMapping {
  bool enabled = false;
  float offset[2] = {};
  float scale[2] = {1.0f, 1.0f};
  float rotation = 0.0f;
  /**
   * #eMaterialPaintLayerMappingWrap: what the resample does outside the unit UV square. An axis
   * that clips reads transparent there, and the map's alpha takes it out of the coverage.
   */
  int16_t wrap = 0;
  /**
   * The #MA_PAINT_LAYER_MAPPING_MIRROR_* axes the map folds around #mirror_center before the
   * transform: what either side of the center shows, both sides show. A tangent-space Normal's
   * component along a folded axis flips per texel, by the side of the center it reads from.
   */
  int16_t mirror_axes = 0;
  /** The UV point the fold reflects around, on every folded axis at once. */
  float mirror_center[2] = {0.5f, 0.5f};
  /**
   * The mapped map holds tangent-space normals (Normal channel): the resample also rotates and
   * flips the vectors, so the lighting follows the pattern.
   */
  bool tangent_normal = false;
  /** The row's projection; takes precedence over #enabled when #present. */
  PaintMaterialCompositeProjection projection;

  /** Whether \a axis (a #MA_PAINT_LAYER_MAPPING_MIRROR_* bit) folds. */
  bool mirror_axis(const int16_t axis) const
  {
    return (mirror_axes & axis) != 0;
  }
};

/**
 * One independent content island of a Curve Patch row in the CPU composite: where it lies in the
 * row's content UV and how a texel of it reads the row's stored atlas. #logical_rect is both the
 * island's place on the canvas and the mask that keeps it from spilling outside itself; #mapping
 * is the `Point` Mapping the generated graph inserts for the same region (logical UV -> storage
 * UV, Clip). Islands of one row never intersect, so a canvas texel reads at most one of them.
 */
struct PaintMaterialCompositeIsland {
  /** `min_u, min_v, max_u, max_v` in the row's content UV. */
  float logical_rect[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  /** The region's `uv' = uv * S.size / R.size + (S.min - R.min * S.size / R.size)`, Clip. */
  PaintMaterialCompositeMapping mapping;
};

/**
 * The composite's own name for the generator registry's schema cap
 * (#PAINT_LAYER_GENERATOR_PARAM_MAX in BKE_paint_layers_generator_registry.hh): the length of the
 * item's #params array, which carries every kind's schema.
 */
inline constexpr int PAINT_MATERIAL_COMPOSITE_GENERATOR_PARAM_MAX =
    PAINT_LAYER_GENERATOR_PARAM_MAX;

/**
 * A baked mesh-map atlas of a material, copied to an owned buffer a mesh-map generator's factor
 * reads: the Curvature, the Ambient Occlusion and the Edge read the scalar atlas' R (one channel);
 * the Object Random and the Facing read the RGB of their atlases (three channels). The copy is at
 * the atlas' own size, and the factor bilinearly reads it with Extend clamping, exactly what the
 * graph's Image Texture (also Extend) gives; the copy exists so a described payload can outlive
 * the image acquisition it was built from, the way a #PaintMaterialSurfaceMap outlives the mesh
 * it was rasterized from. Prepared by #BKE_paint_material_mesh_map_atlas_get.
 */
struct PaintMaterialMeshMapAtlas {
  /**
   * The atlas' channels, row-major, \a channels_num floats per atlas texel: the R of a scalar
   * atlas (#MA_MESH_MAP_AO, #MA_MESH_MAP_CURVATURE, #MA_MESH_MAP_EDGE), or the RGB of a vector
   * one (#MA_MESH_MAP_ID_OBJECT, #MA_MESH_MAP_NORMAL_WORLD), the alpha never copied.
   */
  Array<float> channels;
  /** 1 for a scalar atlas, 3 for a vector one. */
  int channels_num = 1;
  int width = 0;
  int height = 0;
  /**
   * The UDIM tile this copy read, the tile the describe named. A tile the atlas image has (the
   * bake writes one raster per tile) is copied on its own, and a UV row's coordinate is that
   * tile's own UV -- the composite works per tile, and the graph's Image Texture picks the same
   * tile by the UV's integer part -- so the factor samples the copy directly.
   */
  int tile_number = 0;
};

/**
 * The identity a mesh-map atlas copy is cached and hashed under: the image and its session uid,
 * the atlas type and UDIM tile, the image's pixel version, the size and the colorspace tag.
 * Compared field by field -- the caches key on this struct, not on a folded hash -- so a hash
 * collision can never serve a foreign atlas. #pixel_version is the version
 * #ImageRuntime::pixel_version keeps for caches of data derived from pixels: the bake commit and
 * every marked edit move it, so a re-bake or a hand-edited atlas is read again without probing
 * the texels.
 */
struct PaintLayersMeshMapAtlasKey {
  const Image *image = nullptr;
  uint64_t session_uid = 0;
  int16_t type = 0;
  int tile_number = 0;
  uint64_t pixel_version = 0;
  int width = 0;
  int height = 0;
  uint64_t colorspace_hash = 0;

  uint64_t hash() const
  {
    uint64_t h = get_default_hash(image, session_uid, uint64_t(type));
    h = get_default_hash(h, uint64_t(tile_number), pixel_version, uint64_t(width));
    return get_default_hash(h, uint64_t(height), colorspace_hash);
  }

  bool operator==(const PaintLayersMeshMapAtlasKey &other) const
  {
    return image == other.image && session_uid == other.session_uid && type == other.type &&
           tile_number == other.tile_number && pixel_version == other.pixel_version &&
           width == other.width && height == other.height &&
           colorspace_hash == other.colorspace_hash;
  }
};

/**
 * The mesh-map atlas copy a generator payload reads, beside the key the describe hashed it under:
 * the two travel together, so a describe and the hash it feeds cannot disagree about which buffer
 * was read. The key is the identity the caches and the stack hash read, so it is kept even after
 * the strong reference is dropped -- a payload that released its atlas still hashes as one that
 * read it, and the hash keeps moving when a re-bake does. The stack hash reads the key's folded
 * `hash()`, the caches the full key.
 */
struct PaintMaterialMeshMapAtlasRef {
  std::shared_ptr<const PaintMaterialMeshMapAtlas> atlas;
  /** The copy's key, kept when #atlas is dropped; moves the stack hash. */
  PaintLayersMeshMapAtlasKey key;
};

/**
 * The mesh-map atlas copies one composite pass shares, keyed by the atlas key the describe
 * hashes: the channels and the rows of one evaluation read a bake once, not once per described
 * payload. A caller that describes a single stack has nothing to share and passes none -- the
 * describe then copies fresh, exactly what a cache miss does. The described payload holds its
 * copy's strong reference, so nothing here outlives the stacks that need it, and a re-bake (the
 * pixel version moved) simply stops matching: the stale entries die with the payloads that were
 * made of them.
 */
struct PaintLayersMeshMapAtlasCache {
  Map<PaintLayersMeshMapAtlasKey, std::shared_ptr<const PaintMaterialMeshMapAtlas>> copies;
  /**
   * The #Main whose session-wide copy cache this pass shares
   * (#BKE_paint_layers_mesh_map_atlas_session_cache_ensure), or null for a pass that shares within
   * itself alone. The pass is the fast layer: its own map is read without a lock, and the
   * session's only answers a miss here.
   */
  Main *main_owner = nullptr;
};

/**
 * A procedural generator's payload, as the CPU evaluator reads it.
 *
 * The row has no map: its colour comes from a ramp at the factor the kind's pattern gives at the
 * texel's coordinate, and a scalar channel reads its own #scalar_ramp (grey stops) instead,
 * falling back to #scalar_start/#scalar_end when the record has no ramp. The Gradient is the kind
 * this item was written for and still keeps its line, midpoint, type and repeat in #payload; every
 * other generator -- a Noise, a Voronoi, a Checker -- reads its own parameters out of #params, in
 * its kind's schema order. #width and #height are the material's map size: the evaluator needs
 * them to turn a texel into the UV the shader would see.
 */
struct PaintMaterialCompositeGradient {
  bool enabled = false;
  /** The channel reads the ramp rather than the scalar value ramp. */
  bool color_channel = false;
  /** The channel's own value ramp, used for a scalar channel when #scalar_ramp_valid. */
  bool scalar_ramp_valid = false;
  ColorBand scalar_ramp = {};
  /** The channel's own ends, the fallback for a scalar channel with no value ramp. */
  float scalar_start = 0.0f;
  float scalar_end = 1.0f;
  /** The material's map size, in pixels: the evaluator's UV grid for a row with no map. */
  int width = 0;
  int height = 0;
  /** The description's payload: line, midpoint, type, repeat and ramp. Its DNA type has deleted
   * copy operations, so the two methods below copy it shallowly like every other DNA value. */
  MaterialPaintLayerGradient payload;
  /**
   * The #MaterialPaintLayer::kind_subtype naming the generator #payload belongs to, which the
   * sample dispatches through the generator table. The Gradient is the default so a caller that
   * fills the fields by hand reads as the generator its payload type is; a described payload
   * carries the row's own.
   */
  int16_t subtype = MA_PAINT_LAYER_GENERATOR_GRADIENT;
  /**
   * The per-object surface used for the exact 2D preview of Object/Generated rows. Null for a UV
   * row and while the approximate preview is shown; the shared pointer lets a layer outlive a cache
   * replacement.
   */
  std::shared_ptr<const PaintMaterialCompositeSurface> surface;
  /** #surface's key, also carried when the pointer has already been dropped; moves the stack hash. */
  uint64_t surface_key = 0;
  /**
   * The material's baked mesh-map atlas, for a mesh-map row's factor (the Curvature, the Ambient
   * Occlusion, the Edge, the Object Random and the Facing): the copy #mesh_map_atlas.key names,
   * null when no atlas is baked (the row lays nothing, like a MESH_MAP row without an image).
   * Which map the payload carries follows the row's subtype, so one field serves every atlas
   * generator. The shared pointer lets a payload outlive a cache replacement.
   */
  PaintMaterialMeshMapAtlasRef mesh_map_atlas;
  /**
   * The secondary atlas a compound factor weights by -- the Edge Wear's Ambient Occlusion beside
   * its Curvature -- null when no such bake exists (the weight reads as none, not a refused row).
   * The same copy-and-cache the primary carries;
   * #paint_layer_generator_mesh_map_atlas_type_secondary names the map a kind reads here.
   */
  PaintMaterialMeshMapAtlasRef mesh_map_atlas_secondary;
  /**
   * Whether the secondary atlas holds an image but no copy of the describe's tile: the tile is not
   * baked. The graph's Image Texture reads such a tile as its missing-tile colour, whose central
   * differences are zero, so the factor blends the neutral half; this flag keeps the CPU at that
   * same answer instead of skipping the micro detail.
   */
  bool mesh_map_atlas_secondary_missing_tile = false;
  /**
   * The curvature level ladder beside the atlas: `[0]` is level 1 and `[6]` level 7, the blurred
   * copies the bake writes. An entry with no copy makes the factor fall back to the atlas, so a
   * ladder that is only partly baked still reads a curvature. Other kinds leave these empty.
   */
  std::array<PaintMaterialMeshMapAtlasRef, PAINT_LAYERS_CURVATURE_LEVELS_NUM> mesh_map_levels;
  /** True when the coordinate is the UV texel itself rather than a surface sample. */
  bool approximate = true;
  /**
   * #eMaterialPaintLayerGradientSpace: the space the pattern sits in. A Gradient's is the payload's
   * own; every other generator's is the schema's first parameter, which the describe copies out
   * here so the evaluator reads one place.
   */
  int16_t space = MA_PAINT_LAYER_GRADIENT_SPACE_UV;
  /** The row's kind parameters in its schema's order, the placement in the first seven slots. */
  std::array<float, PAINT_MATERIAL_COMPOSITE_GENERATOR_PARAM_MAX> params = {};
  /**
   * The colour band a colour channel reads, for every generator but the Gradient (whose band is the
   * payload's own): the row's kind ramp, copied so the item outlives the row.
   */
  ColorBand color_ramp = {};
  bool color_ramp_valid = false;
  /**
   * A UV line under a projected row reads the frame's projected UV instead of the texel's own:
   * #projection holds the frame to project through, and the evaluators that can reach the painted
   * surface render the gradient through it (the ones that cannot keep the plain UV read).
   */
  bool projected = false;
  /** The frame a #projected line reads; meaningless otherwise. */
  PaintMaterialCompositeProjection projection;

  PaintMaterialCompositeGradient() = default;
  PaintMaterialCompositeGradient(const PaintMaterialCompositeGradient &other)
      : enabled(other.enabled),
        color_channel(other.color_channel),
        scalar_ramp_valid(other.scalar_ramp_valid),
        scalar_ramp(other.scalar_ramp),
        scalar_start(other.scalar_start),
        scalar_end(other.scalar_end),
        width(other.width),
        height(other.height),
        payload(dna::shallow_copy(other.payload)),
        subtype(other.subtype),
        surface(other.surface),
        surface_key(other.surface_key),
        mesh_map_atlas(other.mesh_map_atlas),
        mesh_map_atlas_secondary(other.mesh_map_atlas_secondary),
        mesh_map_atlas_secondary_missing_tile(other.mesh_map_atlas_secondary_missing_tile),
        mesh_map_levels(other.mesh_map_levels),
        approximate(other.approximate),
        space(other.space),
        params(other.params),
        color_ramp(other.color_ramp),
        color_ramp_valid(other.color_ramp_valid),
        projected(other.projected),
        projection(other.projection)
  {
  }
  PaintMaterialCompositeGradient(PaintMaterialCompositeGradient &&other) noexcept
      : enabled(other.enabled),
        color_channel(other.color_channel),
        scalar_ramp_valid(other.scalar_ramp_valid),
        scalar_ramp(other.scalar_ramp),
        scalar_start(other.scalar_start),
        scalar_end(other.scalar_end),
        width(other.width),
        height(other.height),
        payload(dna::shallow_copy(other.payload)),
        subtype(other.subtype),
        surface(std::move(other.surface)),
        surface_key(other.surface_key),
        mesh_map_atlas(std::move(other.mesh_map_atlas)),
        mesh_map_atlas_secondary(std::move(other.mesh_map_atlas_secondary)),
        mesh_map_atlas_secondary_missing_tile(other.mesh_map_atlas_secondary_missing_tile),
        mesh_map_levels(std::move(other.mesh_map_levels)),
        approximate(other.approximate),
        space(other.space),
        params(other.params),
        color_ramp(other.color_ramp),
        color_ramp_valid(other.color_ramp_valid),
        projected(other.projected),
        projection(std::move(other.projection))
  {
  }
  PaintMaterialCompositeGradient &operator=(const PaintMaterialCompositeGradient &other)
  {
    if (this != &other) {
      enabled = other.enabled;
      color_channel = other.color_channel;
      scalar_ramp_valid = other.scalar_ramp_valid;
      scalar_ramp = other.scalar_ramp;
      scalar_start = other.scalar_start;
      scalar_end = other.scalar_end;
      width = other.width;
      height = other.height;
      payload = dna::shallow_copy(other.payload);
      subtype = other.subtype;
      surface = other.surface;
      surface_key = other.surface_key;
      mesh_map_atlas = other.mesh_map_atlas;
      mesh_map_atlas_secondary = other.mesh_map_atlas_secondary;
      mesh_map_atlas_secondary_missing_tile = other.mesh_map_atlas_secondary_missing_tile;
      mesh_map_levels = other.mesh_map_levels;
      approximate = other.approximate;
      space = other.space;
      params = other.params;
      color_ramp = other.color_ramp;
      color_ramp_valid = other.color_ramp_valid;
      projected = other.projected;
      projection = other.projection;
    }
    return *this;
  }
  PaintMaterialCompositeGradient &operator=(PaintMaterialCompositeGradient &&other) noexcept
  {
    if (this != &other) {
      enabled = other.enabled;
      color_channel = other.color_channel;
      scalar_ramp_valid = other.scalar_ramp_valid;
      scalar_ramp = other.scalar_ramp;
      scalar_start = other.scalar_start;
      scalar_end = other.scalar_end;
      width = other.width;
      height = other.height;
      payload = dna::shallow_copy(other.payload);
      subtype = other.subtype;
      surface = std::move(other.surface);
      surface_key = other.surface_key;
      mesh_map_atlas = std::move(other.mesh_map_atlas);
      mesh_map_atlas_secondary = std::move(other.mesh_map_atlas_secondary);
      mesh_map_atlas_secondary_missing_tile = other.mesh_map_atlas_secondary_missing_tile;
      mesh_map_levels = std::move(other.mesh_map_levels);
      approximate = other.approximate;
      space = other.space;
      params = other.params;
      color_ramp = other.color_ramp;
      color_ramp_valid = other.color_ramp_valid;
      projected = other.projected;
      projection = std::move(other.projection);
    }
    return *this;
  }
};

/** A texel of an evaluation grid, for the items that are computed rather than read from a map. */
struct PaintMaterialCompositeTexel {
  int x = 0;
  int y = 0;
  /** The grid the texel is in; zero keeps the size the item was described with. */
  int width = 0;
  int height = 0;
};

/**
 * Evaluate \a generator at texel (\a x, \a y) into straight scene-linear RGBA. The placement, ramp
 * and scalar ends are the description's; the coordinate comes from the surface for Object/Generated
 * rows and from the texel's UV otherwise. Returns false when the sample lies outside the surface's
 * UV islands; \a r_rgba is then zeroed, so a row or correction lays nothing there.
 */
bool BKE_paint_material_generator_sample(const PaintMaterialCompositeGradient &generator,
                                         int x,
                                         int y,
                                         float r_rgba[4]);

/**
 * As above on a grid of \a width x \a height texels instead of the generator's own size: the grid of
 * the tile a stroke or an evaluation runs on.
 */
bool BKE_paint_material_generator_sample(const PaintMaterialCompositeGradient &generator,
                                         int x,
                                         int y,
                                         int width,
                                         int height,
                                         float r_rgba[4]);

/**
 * The colour a generator lays at \a coordinate, in the space the generator reads (UV rows pass
 * (u, v, 0)): the factor through the generator table, then the ramp or scalar ends. Straight
 * scene-linear RGBA. The one formula the texel evaluation and the projected render share.
 */
bool BKE_paint_material_generator_sample_coordinate(const PaintMaterialCompositeGradient &generator,
                                                    const float3 &coordinate,
                                                    float r_rgba[4]);

/**
 * The baked mesh-map atlas of \a ma's \a type slot at the UDIM tile \a tile_number, copied to an
 * owned buffer and cached, or a null reference when the slot holds no image. The returned key --
 * the image, the tile, its size, the image's pixel version and the colorspace tag, so a re-bake
 * or a re-tag moves it -- is the identity the caller folds into its own cache hashes; the payload
 * carries the same key beside the pointer, so a describe and the hash it feeds cannot disagree
 * about which buffer was read. \a cache is the pass the describe belongs to: its copies are
 * shared across the pass's channels and rows, and a pass naming a #Main looks the copy up in the
 * session's cross-pass cache before copying fresh.
 */
PaintMaterialMeshMapAtlasRef BKE_paint_material_mesh_map_atlas_get(const Material &ma,
                                                                   int8_t type,
                                                                   int tile_number,
                                                                   PaintLayersMeshMapAtlasCache *cache);

/**
 * The identity of \a ma's \a type atlas copy at \a tile_number, without reading its pixels: the
 * image, its session uid, the tile, the image's #ImageRuntime::pixel_version, the size and the
 * colorspace tag, or a null image when the slot holds no image (or no buffer it can read). A
 * description that only needs the identity -- the composite stack hash, a presence check -- asks
 * this rather than #BKE_paint_material_mesh_map_atlas_get, which copies the whole atlas.
 */
PaintLayersMeshMapAtlasKey BKE_paint_material_mesh_map_atlas_key_get(const Material &ma,
                                                                     int8_t type,
                                                                     int tile_number);

/**
 * The copy of \a image's atlas at \a tile_number, for a caller that already resolved the image --
 * a curvature level, which has no slot of its own. Behaves exactly like
 * #BKE_paint_material_mesh_map_atlas_get after its slot lookup, including the pass and session
 * caches.
 */
PaintMaterialMeshMapAtlasRef BKE_paint_material_mesh_map_atlas_image_get(
    const Image &image,
    int16_t type,
    int tile_number,
    PaintLayersMeshMapAtlasCache *cache);

/**
 * The identity of \a image's atlas copy at \a tile_number without reading its pixels, the
 * image-taking twin of #BKE_paint_material_mesh_map_atlas_key_get.
 */
PaintLayersMeshMapAtlasKey BKE_paint_material_mesh_map_atlas_image_key_get(const Image &image,
                                                                           int16_t type,
                                                                           int tile_number);

/** The Gradient-only name this sampler had before the other generators: kept so a caller written
 * against it still builds. */
inline bool BKE_paint_material_gradient_sample(const PaintMaterialCompositeGradient &generator,
                                                int x,
                                                int y,
                                                float r_rgba[4])
{
  return BKE_paint_material_generator_sample(generator, x, y, r_rgba);
}

inline bool BKE_paint_material_gradient_sample(const PaintMaterialCompositeGradient &generator,
                                                int x,
                                                int y,
                                                int width,
                                                int height,
                                                float r_rgba[4])
{
  return BKE_paint_material_generator_sample(generator, x, y, width, height, r_rgba);
}

/**
 * The F0 a Specular IOR Level of one stands for: `level = F0 / SPECULAR_LEVEL_F0_FULL`. The
 * specular-glossiness packing and the F0 map encoding read a specular colour into the channel by
 * this rule, and the specular converter bakes the same division into a level map, so every path
 * shares the one constant (0.08, the dielectric F0 at the default IOR of 1.5 doubled; a level of
 * 0.5 is 0.04, the engines' convention).
 */
constexpr float SPECULAR_LEVEL_F0_FULL = 0.08f;

/**
 * The Compare mode's gate: whether a record's height at a texel beats the height the rows below it
 * accumulated. Both are given as distances from the neutral level, the space every height mode
 * works in.
 *
 * The one statement of the rule on the CPU side: the row blend (#blend_row_height) and the won
 * mask the description renders for the row's other channels both call this, so the composite and
 * the mask cannot disagree about which layer a texel belongs to. The generated graph states the
 * same comparison as a LESS_THAN node (see the Height chain of the generator); the parity tests
 * hold the two together.
 */
inline bool height_compare_won(const float d_below, const float d_layer)
{
  return d_below < d_layer;
}

/**
 * One height mode's step, in the delta space of the neutral level: the whole formula of the Height
 * channel, and the only statement of it on the CPU side.
 *
 * `d_below = below - neutral`, `d_layer = (layer - neutral) * scale`, the step of \a height_blend
 * over them, encoded back as `+ neutral`. \a factor is clamped to [0, 1] here, as the colour
 * blends clamp theirs; nothing else clamps, so a float buffer keeps the overshoot a mode can
 * produce.
 *
 * \param height_blend: a #eMaterialPaintLayerHeightBlend; the inherit value and anything unknown
 *                      take the Mix step, which is what a corrupt description reads as.
 * \return the encoded height.
 */
float height_blend_step(int height_blend, float below, float layer, float scale, float factor);

/**
 * Render a projected UV gradient (\a gradient.projected) into the painted object's UV space as
 * straight scene-linear RGBA: the same walk a projected map's resample takes, with the ramp
 * evaluated at the frame's projected UV instead of a map sampled there. Null when the object, its
 * mesh or its render UV map is missing, in which case the caller keeps the plain UV read.
 */
ImBuf *BKE_paint_material_gradient_projected_render(
    const PaintMaterialCompositeGradient &gradient, int ref_width, int ref_height, int tile_number);

/**
 * What an image layer and its buffer twin share verbatim. The stack builders copy it as one value
 * (`static_cast<PaintMaterialCompositeRowParams &>(layer) = image_layer`), so a field added here
 * can never be forgotten in one of the copies. The values are plain data or owning pointers; the
 * slice pointers below are shared because the description owns them, not the cache.
 */
struct PaintMaterialCompositeRowParams : PaintMaterialCompositeConstant {
  /**
   * The layer's own map alpha multiplies into the factor, so a texel the map leaves transparent
   * shows what is below instead of covering it with the map's (black) color. Set for a painted
   * channel map; a constant covers by its opacity alone. Read by the linear evaluator only.
   */
  bool color_alpha_coverage = false;
  /** A Normal map authored in DirectX convention; convert its green channel to OpenGL before blend. */
  bool normal_directx = false;
  /**
   * What the row's map stores (#eMaterialPaintLayerMapEncoding): the conversion into the channel's
   * own scale happens while the map is read, before anything downstream sees the texel. Zero keeps
   * the map as it lies. With #MA_PAINT_LAYER_MAP_ENCODING_GLOSSINESS_ALPHA or
   * #MA_PAINT_LAYER_MAP_ENCODING_F0_GLOSSINESS_ALPHA the map's alpha is data and
   * #color_alpha_coverage is false: the row covers by its opacity and mask alone.
   */
  int8_t map_encoding = 0;
  /**
   * The mask is the image's alpha rather than its colour.
   *
   * Which output of the Image Texture the factor was taken from, and not a detail: a layer stack
   * routes the layer's own alpha into the factor, and reading its colour there instead would
   * modulate every layer by its own brightness.
   */
  bool mask_from_alpha = false;
  CompositeBlend blend = CompositeBlend::Mix;
  float opacity = 1.0f;
  /**
   * The row's Height record's own mode, a #eMaterialPaintLayerHeightBlend; only the Height
   * channel's description carries it (every other channel describes zero, the ordinary blend), so
   * the evaluator needs no channel of its own to tell the two apart. Zero keeps #blend.
   */
  int16_t height_blend = 0;
  /** The Height record's own scale (`1 + delta`), applied by the height modes alone. */
  float height_scale = 1.0f;
  /**
   * The row's Height record compares (#MA_PAINT_LAYER_HEIGHT_BLEND_COMPARE): its win or loss gates
   * every other channel of the row. Described on every channel, unlike #height_blend which only the
   * Height lane reads back, so a consumer that never evaluates the Height lane -- the GPU preview's
   * descriptor -- can still tell that this row's other channels depend on the comparison.
   */
  bool height_compare = false;
  /** How much of the mask applies; 0 ignores the mask entirely. */
  float mask_influence = 1.0f;
  bool enabled = true;
  /**
   * A folder: it has no map or constant of its own, only its children composited in isolation over
   * nothing. The folder then lays that straight colour over the rows below with its own blend,
   * opacity and mask, scaled by the coverage the children accumulated.
   */
  bool is_folder = false;
  /**
   * An unpainted Paint row kept alive only for the corrections laid over it: its constant covers
   * nothing, so the corrections bring coverage in instead of the row filling everything with black.
   */
  bool empty_base = false;
  /**
   * The material's own source-graph cache laid as the chain's bottom
   * (#BKE_paint_layers_source_cache_image_get): the stack's rows blend over it instead of over the
   * channel's neutral constant. Runtime description only -- nothing in the stack's DNA description
   * and nothing the row hashes read. The canvas-size walk skips it while a row map exists, since
   * the cache may sit at its own resolution below the maps.
   */
  bool is_source_cache = false;
  /**
   * The side of the square canvas of an #empty_base row whose corrections own no map to say it (Fill
   * and Material ones); 0 leaves the size to the first map found.
   */
  int empty_base_size = 0;
  /**
   * Whether the row's fourth component is its content alpha, raised by each correction by the over
   * model (`a = a + f * (1 - a)`), rather than the coverage it blends by. The Normal channel keeps
   * the colour's own; its blend-independent coverage is accumulated beside it (see
   * #BKE_paint_material_channel_tracks_coverage). The generated graph tracks the same quantity (see
   * #BKE_paint_material_channel_tracks_content_alpha).
   */
  bool tracks_content_alpha = false;
  /**
   * An adjustment (#eMaterialPaintLayerFilter, or 0 for none): the row has no colour of its own, its
   * colour is this filter applied to the stack below it, and it is laid over that stack by the
   * row's own blend, opacity and mask. Never inside a folder.
   */
  int16_t adjustment_filter = 0;
  /**
   * The adjustment's parameters in its kind's schema order; wide enough for a Color Balance's
   * folded triples (#PAINT_LAYER_COLOR_BALANCE_FOLDED_NUM), which no scalar schema reaches.
   */
  float adjustment_params[PAINT_MATERIAL_COMPOSITE_FILTER_PARAMS_NUM] = {};
  /** The Color Band a ramp filter (Color Ramp) reads, or null for every other filter. */
  const ColorBand *adjustment_ramp = nullptr;
  /** The curve mapping a curves filter (RGB Curves) reads, or null for every other filter. */
  const CurveMapping *adjustment_curves = nullptr;
  /**
   * An Anchor Point slice laid as a row: straight colour and content alpha, plus the coverage it
   * lays (a one-channel grey buffer, the colour RGBA). The description owns a reference (the slice
   * cache may evict and clear its own entry at any time), so the buffers live as long as this
   * description; empty for every other row. The colour rests as FP16 when the cache hits
   * (#PaintLayerSliceColor), the coverage stays one float per texel.
   */
  PaintLayerSliceColor anchor_point_color;
  std::shared_ptr<ImBuf> anchor_point_coverage;
  /** A description hash of the slice, folded into the stack hash in place of an Image uid. */
  uint64_t anchor_point_hash = 0;
  /**
   * The row's UV mapping, applied to its own map while the buffers are acquired. Shared by the
   * image layer and its buffer twin like the rest, though only the image layer's is read.
   */
  PaintMaterialCompositeMapping mapping;
};

/**
 * One content correction of a row, as data-blocks: a map laid over the row's colour before the row's
 * own blend, by `opacity * alpha(map)`; or, with #has_constant_color, a flat colour (a Fill
 * correction) laid by `opacity` alone, its alpha never part of the factor. A correction with neither
 * in the channel is not carried.
 */
struct PaintMaterialCompositeCorrection : PaintMaterialCompositeConstant {
  /**
   * A filter (#eMaterialPaintLayerFilter) instead of a map or a flat colour: the correction
   * changes the colour below it by `opacity` and lays no coverage. 0 for a laid correction.
   */
  int16_t filter = 0;
  /**
   * The filter's parameters in its kind's schema order; wide enough for a Color Balance's folded
   * triples (#PAINT_LAYER_COLOR_BALANCE_FOLDED_NUM), which no scalar schema reaches.
   */
  float filter_params[PAINT_MATERIAL_COMPOSITE_FILTER_PARAMS_NUM] = {};
  /** The Color Band a ramp filter (Color Ramp) reads, or null. */
  const ColorBand *filter_ramp = nullptr;
  /** The curve mapping a curves filter (RGB Curves) reads, or null. */
  const CurveMapping *filter_curves = nullptr;
  /**
   * The result of a CPU-computed filter (a Blur, a Noise) the effect cache computed: a float
   * RGBA buffer at the stack's dimensions, scene linear. Owned by this description (see
   * #PaintMaterialCompositeImageLayer::anchor_point_color); null for every other correction.
   */
  std::shared_ptr<ImBuf> effect_color = nullptr;
  /**
   * Where (0, 0) of #effect_color sits on the canvas. Zero for a buffer at the stack's own
   * dimensions; a bake render that knows its rectangle may hand over a cropped buffer instead, and
   * the evaluator then samples it through this origin. Only meaningful with #effect_cropped.
   */
  int effect_origin[2] = {0, 0};
  /**
   * Whether #effect_color is a cropped buffer rather than one of the stack's dimensions. A cropped
   * buffer is never resampled onto a reduced evaluation grid: it is borrowed as it is, and the
   * origin places it.
   */
  bool effect_cropped = false;
  /**
   * The maps the effect's input was rendered from. The effect reads no Image of its own, so the
   * composite cache subscribes to these to see a stroke on the row's map.
   */
  Vector<Image *> effect_images;
  /**
   * The map of a CPU-computed effect that owns its result (a bake of the effect's own), read in place
   * of #effect_color: the same lerp towards the effect's colour, the colour taken from the map. Null
   * while the effect's bake is stale or absent -- #effect_color is then the result.
   */
  Image *effect_image = nullptr;
  /**
   * The result in #effect_color or #effect_image is a layer with an alpha of its own (a Drop
   * Shadow), not a colour only: it is laid as a correction with a map alpha, `f = opacity x alpha`,
   * which raises the row's coverage and content alpha where the row had none.
   */
  bool effect_result_has_alpha = false;
  /**
   * The marker of the effect row this correction was made from, for a caller that has to name it --
   * the GPU result cache keys its texture on the effect instance, and a parameter hash cannot tell
   * two effects with the same parameters on two rows apart. For a Smart Filter chain's GPU-computed
   * member the marker is the composite one the unfolding built (the chain row's and the member's
   * markers hashed together), which is no row of the material at all -- #effect_member below names
   * the row the cache answer belongs to. Nil for every other correction.
   */
  bUUID effect_marker = {};
  /** A description hash of the effect's kind and parameters, folded into the stack hash. A chain
   * member's folds its composite marker and the instance's stored overrides too, so two instances
   * of one asset hash apart and an exposed-value edit retires the cached result. */
  uint64_t effect_hash = 0;
  /**
   * The Smart Filter chain row a GPU-computed member was unfolded from, and the definition member
   * row the correction was made from. A chain member is not a DNA row of the material the composite
   * runs on -- it lives in the definition the chain row reads -- so the marker-based lookups
   * (#BKE_paint_layers_find, #BKE_paint_layers_correction_owner) cannot resolve it, and the GPU
   * job walk reads the pair from here: the member for the kind flags, the definition tree and the
   * CPU answer, the chain row for the owner lookup and the prefix-aware input describe. Both
   * borrow into live DNA (the chain row holds a user on the definition), valid while the
   * description is -- the same terms #filter_ramp and #filter_curves borrow under. Null for every
   * correction made from a DNA row of the material.
   */
  const MaterialPaintLayer *effect_chain = nullptr;
  const MaterialPaintLayer *effect_member = nullptr;
  Image *image = nullptr;
  /**
   * A Text Decal effect's coverage map: the alpha of the rasterized text, read through the same
   * mapping and projection as #image. It scales the correction's factor on top of the colour's own
   * (the flat value, or the texture dropped on the channel), so the decal covers only where the
   * text is.
   */
  Image *coverage_image = nullptr;
  /** Null selects the default #ImageUser. Belongs to #coverage_image, not to #image. */
  const ImageUser *coverage_iuser = nullptr;
  /** Null selects the default #ImageUser. */
  const ImageUser *iuser = nullptr;
  /** Whether #image is a MESH_MAP atlas: resampled with Extend, no Mapping, alpha ignored. */
  bool is_mesh_map = false;
  /** Whether the atlas stores one scalar in R (AO, Curvature, Edge) rather than an RGB map. */
  bool is_mesh_map_scalar = false;
  CompositeBlend blend = CompositeBlend::Mix;
  /** The correction's effective opacity (enabled folded in). */
  float opacity = 1.0f;
  /** The correction's UV mapping, applied to its map while the buffers are acquired. */
  PaintMaterialCompositeMapping mapping;
  /**
   * The independent islands the correction's map is stored as, when it is a Curve Patch ATLAS
   * (#eMaterialPaintLayerContentLayout ATLAS): one entry per region, each with its own storage
   * Mapping, read instead of #mapping. Empty for every map stored whole.
   */
  Vector<PaintMaterialCompositeIsland> content_islands;
  /**
   * An Anchor Point slice read as a correction: straight colour and content alpha, with the
   * coverage it lays in #anchor_point_coverage. Owned by this description (see
   * #PaintMaterialCompositeImageLayer::anchor_point_color); empty otherwise. A CPU mask effect's
   * one-channel float grey rides #floats.
   */
  PaintLayerSliceColor grey_buffer;
  std::shared_ptr<ImBuf> anchor_point_coverage;
  /** The reader this correction lays, and whether it reads content or a mask. */
  bUUID anchor_point_reader = {};
  int8_t anchor_point_target = 0;
  /** The point the reader names, the slice's producer. */
  bUUID anchor_point_point = {};
  /** A baked reader's coverage map; the live path uses #anchor_point_coverage instead. */
  Image *anchor_point_coverage_image = nullptr;
  const ImageUser *anchor_point_coverage_iuser = nullptr;
  uint64_t anchor_point_hash = 0;
  /** See #PaintMaterialCompositeImageLayer::grey_input_images. */
  Vector<Image *> grey_input_images;
  /** A Gradient correction's payload; #enabled false for a map or a flat colour. */
  PaintMaterialCompositeGradient gradient;
};

/** A correction as the evaluator reads it: a buffer, or a flat colour when #ibuf is null. */
struct PaintMaterialCompositeCorrectionBuffer : PaintMaterialCompositeConstant {
  /** See #PaintMaterialCompositeCorrection::filter. */
  int16_t filter = 0;
  /** Wide enough for a Color Balance's folded triples, like the description's own array. */
  float filter_params[PAINT_MATERIAL_COMPOSITE_FILTER_PARAMS_NUM] = {};
  const ColorBand *filter_ramp = nullptr;
  const CurveMapping *filter_curves = nullptr;
  /** Borrowed from #PaintMaterialCompositeCorrection::effect_color, which keeps it alive. */
  ImBuf *effect_color = nullptr;
  /** See #PaintMaterialCompositeCorrection::effect_origin and #effect_cropped. */
  int effect_origin[2] = {0, 0};
  bool effect_cropped = false;
  /** Colorspace name of #effect_color's own buffer when it is an effect's map, or null. */
  const char *effect_colorspace_name = nullptr;
  /** See #PaintMaterialCompositeCorrection::effect_result_has_alpha. */
  bool effect_result_has_alpha = false;
  ImBuf *ibuf = nullptr;
  /** Colorspace name of #ibuf's own buffer, or null for scene linear. */
  const char *colorspace_name = nullptr;
  CompositeBlend blend = CompositeBlend::Mix;
  float opacity = 1.0f;
  /** A MESH_MAP atlas: its alpha is data, so the correction covers by its opacity alone. */
  bool is_mesh_map = false;
  /** Borrowed from #PaintMaterialCompositeCorrection::grey_buffer, which keeps it alive; null when
   * #grey_slice carries the slice instead (the two are exclusive). */
  ImBuf *grey_buffer = nullptr;
  /** The resting (FP16) form of the description's grey field when the slice hits; null for a float
   * slice. When set, #grey_buffer itself is null -- this points at that field's resting form. */
  const PaintLayerSliceColor *grey_slice = nullptr;
  ImBuf *anchor_point_coverage = nullptr;
  /** See #PaintMaterialCompositeCorrection::anchor_point_coverage_image. */
  ImBuf *anchor_point_coverage_ibuf = nullptr;
  const char *anchor_point_coverage_colorspace_name = nullptr;
  /** The decoded #PaintMaterialCompositeCorrection::coverage_image, or null. */
  ImBuf *coverage_ibuf = nullptr;
  const char *coverage_colorspace_name = nullptr;
  /** A Gradient correction's payload; #enabled false for a map or a constant. */
  PaintMaterialCompositeGradient gradient;
};

/**
 * One item of a row's mask stack, as data-blocks.
 *
 * The item lays its coverage over the mask's factor `M` (one before the first item) by its own
 * blend, the Mix node the generator builds: `M = blend(M, C, A * opacity)`, where `C` is the mean of
 * the map's RGB and `A` its alpha, or #constant_gray and one when the item has no map. The base
 * mask is the Multiply item, `M * (1 - A * opacity * (1 - C))`: an unpainted (transparent) texel
 * leaves the row visible, an opaque black one hides it. A mask correction names its own blend, Mix
 * by default, which says what the coverage is where the item covers. The row's coverage is scaled
 * by the final `M`.
 */
/** One colour a Color ID map-coverage operator matches, in the map's raw data space. */
struct PaintMaterialCompositeIdColor {
  float color[3] = {};
  /** The colour's own tolerance in Advanced mode; ignored unless #own_tolerance is set. */
  float tolerance = 0.5f;
  /** A disabled colour is skipped by the match. */
  bool enabled = true;
  /** Color ID Advanced mode: use #tolerance and a hard edge instead of the shared pair. */
  bool own_tolerance = false;
};

struct PaintMaterialCompositeMaskItem {
  /** The painted map, or null while the item is still a constant. */
  Image *image = nullptr;
  /** Null selects the default #ImageUser. */
  const ImageUser *iuser = nullptr;
  /** Whether #image is a MESH_MAP atlas: R is the grey, alpha is data, no Mapping. */
  bool is_mesh_map = false;
  /** Whether the atlas stores one scalar in R (AO, Curvature, Edge) rather than an RGB map. */
  bool is_mesh_map_scalar = false;
  /** The constant coverage, used while #image is null. */
  float constant_gray = 1.0f;
  /** The item's effective opacity (enabled folded in). */
  float opacity = 1.0f;
  /**
   * The contrast the item's coverage is reshaped around its half with, the multiplier itself (1 for
   * every file written before the option). The generator's nodes and the CPU mask apply
   * #BKE_paint_layers_mask_contrast_apply with it.
   */
  float contrast = 1.0f;
  /** How the item combines with the factor below it: the base mask's Multiply unless set. */
  CompositeBlend blend = CompositeBlend::Multiply;
  /** Reads the grey #C as `1 - C`, the alpha untouched; a mask correction's choice. */
  bool invert = false;
  /**
   * A filter (#eMaterialPaintLayerFilter) instead of a map or a grey: the item changes the factor
   * so far, `M = lerp(M, f(M), opacity)`. 0 for a laid item.
   */
  int16_t filter = 0;
  /** Wide enough for a Color Balance's folded triples, like the description's own array. */
  float filter_params[PAINT_MATERIAL_COMPOSITE_FILTER_PARAMS_NUM] = {};
  /** The Color Band a ramp filter (Color Ramp) reads, or null. */
  const ColorBand *filter_ramp = nullptr;
  /** The curve mapping a curves filter (RGB Curves) reads, or null. */
  const CurveMapping *filter_curves = nullptr;
  /** The item's UV mapping, applied to its map while the buffers are acquired. */
  PaintMaterialCompositeMapping mapping;

  /**
   * A map-driven mask coverage operator (#MA_PAINT_LAYER_FILTER_COLOR_ID / _UV_ISLAND), or 0 for a
   * laid or filter item. It lays `match` from #coverage_image: `M = M * lerp(1, match, opacity)`.
   * A missing map is `match = 0` (the operator still takes part); the element's visibility is the
   * only switch, and its absence is folded into #opacity by the describe step.
   */
  int16_t map_coverage = 0;
  /** The operator's map (the item's Base Color record image), or null when it has none. */
  Image *coverage_image = nullptr;
  /** Null selects the default #ImageUser. */
  const ImageUser *coverage_iuser = nullptr;
  /** How far a sample may differ from a colour and still match (max-channel), 0..1. */
  float coverage_tolerance = 0.0f;
  /** The width of the falloff past the tolerance; zero is a hard edge. */
  float coverage_softness = 0.0f;
  /** The scale the match is multiplied by (the item's Gradient value, one for White/Black). */
  float coverage_output = 1.0f;
  /** The colours the Color ID operator matches; the enabled ones decide the match. */
  Vector<PaintMaterialCompositeIdColor> coverage_colors;
  /** The operator's UV mapping, applied to its map while the buffers are acquired. */
  PaintMaterialCompositeMapping coverage_mapping;
  /**
   * An Anchor Point slice read as a mask item, or a CPU-computed mask effect's grey. A slice is a
   * grey RGBA buffer; the mask effect cache keeps one scalar float per texel (`channels = 1`), and
   * the evaluator reads both as a grey. Owned by this description (see
   * #PaintMaterialCompositeImageLayer::anchor_point_color). The slice rests as FP16 when the cache
   * hits. Empty for every other item.
   */
  PaintLayerSliceColor grey_buffer;
  /**
   * The CPU-computed kind whose grey this item lays (#PAINT_LAYER_KIND_NEEDS_BAKE), or 0 for
   * every other item. The grey itself rides #grey_buffer; the field is what the combined
   * preview's refusal reads, so a stack carrying one falls to the CPU instead of shading the
   * item as a no-op.
   */
  int16_t effect_filter = 0;
  /** The reader this mask item lays, and whether it reads content or a mask. */
  bUUID anchor_point_reader = {};
  int8_t anchor_point_target = 0;
  /** The point the reader names, the slice's producer. */
  bUUID anchor_point_point = {};
  uint64_t anchor_point_hash = 0;
  /** The channel a mask reader of a content point takes its coverage from: the first one the
   * source takes part in (#paint_layer_anchor_point_mask_read_channel). */
  int anchor_point_read_channel = 0;
  /** See #PaintMaterialCompositeImageLayer::grey_input_images. */
  Vector<Image *> grey_input_images;
  /** A Gradient mask item's payload; #enabled false for a map or a constant. */
  PaintMaterialCompositeGradient gradient;
};

/** One layer of a stack, as data-blocks. This is what a material resolves to. */
struct PaintMaterialCompositeImageLayer : PaintMaterialCompositeRowParams {
  /**
   * The maps an Anchor Point slice laid by this layer's reader (the layer itself, its corrections
   * or its mask items) was rendered from. The slice hash does not hold pixels, so the cache has to
   * subscribe to these to see a stroke on the source.
   */
  Vector<Image *> grey_input_images;
  /** The reader this layer is, and whether it reads content or a mask. */
  bUUID anchor_point_reader = {};
  int8_t anchor_point_target = 0;
  /** The point the reader names, the slice's producer. */
  bUUID anchor_point_point = {};
  /** Markers of this row whose slices a reader lays: the GPU captures these after the matching
   * effect/mask step. Empty for every row without a read point. Not read by the GPU slots yet: the
   * slot pass captures by the reader's own #anchor_point_point. */
  Vector<bUUID> anchor_point_content_producers;
  Vector<bUUID> anchor_point_mask_producers;
  /**
   * The row's UV mapping cuts away part of the canvas, and its coverage has to follow: a Material
   * row covers by its source's transparency, not by the alpha of its map, so a map texel that a
   * clipping wrap leaves transparent would still lay its black over the rows below. When set, the
   * acquisition folds `inside(transformed_uv)` into the row's coverage (see #mapping), which is the
   * same 0/1 factor the generated graph multiplies in. Only ever set for a Material row with a
   * clipping wrap; a Fill or painted row already clips through its map's alpha.
   */
  bool mapping_clips_coverage = false;
  /**
   * The transforms the row's transform effects (a Transform Mapping, a Mirror) lay over its own
   * content: one entry per enabled #PAINT_LAYER_KIND_TRANSFORMS_INPUT effect, in the effects
   * list's order, each in the vocabulary of #PaintMaterialCompositeMapping with #enabled set and
   * #projection absent, and a no-op effect left out. The acquisition reads the row's own maps
   * through these steps first and the row's #mapping last, the order the generated graph composes
   * the same effects in. A correction or a mask item keeps its own placement: the transform moves
   * what the row itself lays, not what is stamped over it.
   */
  Vector<PaintMaterialCompositeMapping> input_transforms;
  /**
   * The independent islands the row's own map is stored as, when it is a Curve Patch ATLAS: one
   * entry per region, each with its own storage Mapping, read instead of #mapping. The evaluator
   * reads exactly the island whose #logical_rect holds a texel and leaves the texels outside every
   * island transparent; the row's opacity, blend and masks are laid once, over the whole map.
   * Empty for every map stored whole.
   */
  Vector<PaintMaterialCompositeIsland> content_islands;
  /**
   * A MESH_MAP row: #color_image is the material's shared atlas, read with Extend and no Mapping,
   * and #color_alpha_coverage stays false (the atlas alpha is data, not painted coverage).
   */
  bool is_mesh_map = false;
  /** Whether the atlas stores one scalar in R (AO, Curvature, Edge) rather than an RGB map. */
  bool is_mesh_map_scalar = false;
  Image *color_image = nullptr;
  /**
   * The slot map an effect's kernel samples itself (a Channel Split's image), or null: the
   * description names it beside the effect's own input maps, so the GPU pass binds it for the
   * slot-fetch pass and keys the cached result on its identity, which no map version of the input
   * carries. Filled by #BKE_paint_layers_effect_input_describe, read by the gather and the GPU
   * key's scalar fingerprint.
   */
  Image *slot_image = nullptr;
  /**
   * The image node's own #ImageUser, or null. Owned by the material: copy it before acquiring a
   * buffer, since acquisition writes to it.
   */
  const ImageUser *color_iuser = nullptr;
  /** Modulates #opacity per pixel. Null when the layer's factor is a plain value. */
  Image *mask_image = nullptr;
  const ImageUser *mask_iuser = nullptr;
  /** The row's mask items, bottom to top; each multiplies the factor. */
  Vector<PaintMaterialCompositeMaskItem> mask_items;
  /** The corrections blended onto the row's colour, bottom to top. */
  Vector<PaintMaterialCompositeCorrection> content_corrections;
  /** A Gradient generator's payload; #enabled false for every row with a map or constant. */
  PaintMaterialCompositeGradient gradient;
  /**
   * The Compare mask of the row's Height record: 1 where the row's height is greater than the
   * height the rows below it accumulated, 0 where it lost -- the factor every other channel of
   * the row is laid by is multiplied with. Rendered by the description (the Height channel is
   * described for the prefix below the row and the row's own content), owned by it like an Anchor
   * Point slice, and borrowed by the evaluator's layer. One channel, since a gate has no colour.
   * Null for every row that does not Compare.
   *
   * The mask is channel-independent but a description is per channel: a pass that describes
   * several channels of one material shares the rendered mask between them (#
   * PaintLayersHeightWonCache in `BKE_paint_layers_composite.hh`), which is why it is rendered
   * here, when the caller rebuilds, and not at evaluation time. What that cache still leaves is a
   * re-render per pass; a memo keyed on the description's hash would remove it, and is not needed
   * while the pass is the only unit that rebuilds.
   */
  std::shared_ptr<ImBuf> height_won;
  /**
   * A folder's own stack, bottom to top. A std::vector rather than a #Vector: the element type is
   * the one being defined here, and #Vector needs its size.
   */
  std::vector<PaintMaterialCompositeImageLayer> children;
};

/** A mask item as the evaluator reads it: a buffer, or a constant when #ibuf is null. */
struct PaintMaterialCompositeMaskBuffer {
  ImBuf *ibuf = nullptr;
  /** Colorspace name of #ibuf's own buffer, or null for scene linear. */
  const char *colorspace_name = nullptr;
  /** A MESH_MAP atlas: R is the grey, its alpha is ignored, no Mapping was applied. */
  bool is_mesh_map = false;
  /** Whether the atlas stores one scalar in R (AO, Curvature, Edge) rather than an RGB map. */
  bool is_mesh_map_scalar = false;
  float constant_gray = 1.0f;
  float opacity = 1.0f;
  /** The contrast the item's coverage is reshaped around its half with (1 is the identity). */
  float contrast = 1.0f;
  CompositeBlend blend = CompositeBlend::Multiply;
  bool invert = false;
  /** See #PaintMaterialCompositeMaskItem::filter. */
  int16_t filter = 0;
  /** Wide enough for a Color Balance's folded triples, like the description's own array. */
  float filter_params[PAINT_MATERIAL_COMPOSITE_FILTER_PARAMS_NUM] = {};
  const ColorBand *filter_ramp = nullptr;
  const CurveMapping *filter_curves = nullptr;
  /** See #PaintMaterialCompositeMaskItem::map_coverage. */
  int16_t map_coverage = 0;
  /** The operator's map as a buffer, or null when it has none. */
  ImBuf *coverage_ibuf = nullptr;
  /** Colorspace name of #coverage_ibuf's own buffer, or null for scene linear. */
  const char *coverage_colorspace_name = nullptr;
  float coverage_tolerance = 0.0f;
  float coverage_softness = 0.0f;
  /** See #PaintMaterialCompositeMaskItem::coverage_output. */
  float coverage_output = 1.0f;
  Vector<PaintMaterialCompositeIdColor> coverage_colors;
  /** Borrowed from #PaintMaterialCompositeMaskItem::grey_buffer, which keeps it alive; null when
   * #grey_slice carries the slice instead (the two are exclusive). */
  ImBuf *grey_buffer = nullptr;
  /** The resting (FP16) form of the description's grey field when the slice hits; null for a float
   * slice. When set, #grey_buffer itself is null -- this points at that field's resting form. */
  const PaintLayerSliceColor *grey_slice = nullptr;
  /** A Gradient mask item's payload; #enabled false for a map or a constant. */
  PaintMaterialCompositeGradient gradient;
  /** See #PaintMaterialCompositeMaskItem::effect_filter. Such an item with no sample is a
   * pass-through: it lays a grey that is not computed (yet), never its constant. */
  int16_t effect_filter = 0;
};

/** One layer of a stack, as buffers. This is what the evaluator reads. */
struct PaintMaterialCompositeLayer : PaintMaterialCompositeRowParams {
  /** Byte or float RGBA, matching the stack dimensions; null for a constant layer. */
  ImBuf *color_ibuf = nullptr;
  /**
   * The FP16 resting form of an Anchor Point slice laid as this row, or null when the colour is a
   * float buffer. Borrowed from #PaintMaterialCompositeImageLayer::anchor_point_color (or the
   * evaluation's own reduced-grid resample of it); the evaluator decodes it tile by tile.
   */
  const PaintLayerSliceColor *color_slice = nullptr;
  ImBuf *mask_ibuf = nullptr;
  /**
   * Colorspace names of #color_ibuf / #mask_ibuf's own buffers, resolved once at acquisition, or
   * null for scene linear. Taken from the buffer the linear evaluator actually reads, never from
   * the #Image setting, which can disagree with the buffer that was handed over.
   */
  const char *color_colorspace_name = nullptr;
  const char *mask_colorspace_name = nullptr;
  /** The row's mask items, bottom to top. */
  Vector<PaintMaterialCompositeMaskBuffer> mask_items;
  /** The corrections blended onto the row's colour, bottom to top. */
  Vector<PaintMaterialCompositeCorrectionBuffer> content_corrections;
  /** A Gradient generator's payload, copied from the image layer. */
  PaintMaterialCompositeGradient gradient;
  /** Borrowed from #PaintMaterialCompositeImageLayer::height_won, which keeps it alive. */
  ImBuf *height_won_ibuf = nullptr;
  /** A folder's own stack, bottom to top; see #PaintMaterialCompositeImageLayer::children. */
  std::vector<PaintMaterialCompositeLayer> children;
};

/**
 * Whether the fourth component of a row's colour in \a channel is its content alpha, which the
 * corrections laid over the row raise by the over model: every channel that shows a painted map
 * except Normal, whose fourth component is the colour chain's own.
 *
 * The CPU composite tracks it per pixel, and the generated graph tracks the same quantity as a
 * scalar chain beside the colour (`Below/Result Content Alpha <channel>` of every row group, and a
 * Compose Color Alpha at each result). The shader itself ignores the alpha of a colour socket, so
 * nothing reads the chain until the graph is evaluated into a map -- a bake, or a comparison with
 * the CPU -- which is exactly what it is kept for: without it the graph's fourth component is the
 * colour chain's own, which a Mix lerps and an isolating folder's divide drops.
 */
bool BKE_paint_material_channel_tracks_content_alpha(eMaterialPaintChannel channel);

/**
 * Whether \a channel publishes a blend-independent coverage: how much of the canvas its rows lay,
 * `coverage += factor * (1 - coverage)`, whatever the channel's own blend does with the fourth
 * component. Every channel does: the generated graph exposes it as `Result Coverage <channel>`, and
 * the display composites accumulate it into the fourth component so the transparency checker reads
 * the map holes and the canvas the stack left uncovered.
 */
bool BKE_paint_material_channel_tracks_coverage(eMaterialPaintChannel channel);

/**
 * The match a map-driven mask coverage operator lays from one sampled texel.
 *
 * #map_coverage names the operator (#MA_PAINT_LAYER_FILTER_UV_ISLAND or _COLOR_ID); \a rgb is the
 * texel in the map's raw data space, the same space the stored colours live in. UV Island reads the
 * red channel as a scalar; Color ID matches the nearest enabled colour within \a tolerance and fades
 * over \a softness past it (max-channel distance), and no enabled colour means no match. An entry
 * with #PaintMaterialCompositeIdColor::own_tolerance uses its own tolerance and a hard edge. The one
 * rule the CPU composite here and the strokes share, so the two cannot disagree about what a mask
 * hides; a missing map is handled by the caller (\a rgb all zero reads as `match = 0` for UV Island
 * but is not relied on for Color ID).
 */
float BKE_paint_material_coverage_match(int16_t map_coverage,
                                        const float rgb[3],
                                        float tolerance,
                                        float softness,
                                        Span<PaintMaterialCompositeIdColor> colors);

/**
 * The scalar factor a row's mask items lay at one texel of the evaluation.
 *
 * The one arithmetic the linear composite and the strokes share: the composite calls it per pixel
 * while it lays a row down, and a stroke calls it to know which texels its own row's mask hides, so
 * the canvas a stroke paints and the canvas the render shows cannot disagree about what a mask
 * covers. The factor starts at one and every item combines with what the items below it left,
 * bottom to top (see #PaintMaterialCompositeMaskItem).
 *
 * \param items: the row's mask items, bottom to top.
 * \param item_samples: item \a i's decoded texel (straight scene-linear RGBA, `pixel_index * 4`
 *                      floats into it), or null when the item has no map.
 * \param item_half_samples: item \a i's resting FP16 RGBA texel (four `uint16_t` per texel at
 *                          `pixel_index * 4`), or null. Read only when \a item_samples[i] is null,
 *                          so a decoded float sample always wins. A half buffer is a slice still at
 *                          rest: this is the read that keeps it from being materialized.
 * \param coverage_samples: item \a i's decoded coverage-map texel, or null (a map-driven operator
 *                          without a readable map samples as `match = 0`).
 * \param pixel_index: the texel index (row-major) to read both sample arrays at.
 * \param texel: where a Gradient item is evaluated. A Gradient has no map to read a sample from, so
 *               its ramp is computed here instead of being stored for the whole canvas. Unused by
 *               every other item.
 */
float BKE_paint_material_mask_factor_eval(Span<PaintMaterialCompositeMaskBuffer> items,
                                          Span<const float *> item_samples,
                                          Span<const uint16_t *> item_half_samples,
                                          Span<const float *> coverage_samples,
                                          int64_t pixel_index,
                                          const PaintMaterialCompositeTexel &texel = {});

/**
 * The same evaluation without an FP16 sample span: every item reads its float sample, exactly as
 * #BKE_paint_material_mask_factor_eval did before half slices were read per texel.
 */
float BKE_paint_material_mask_factor_eval(Span<PaintMaterialCompositeMaskBuffer> items,
                                          Span<const float *> item_samples,
                                          Span<const float *> coverage_samples,
                                          int64_t pixel_index,
                                          const PaintMaterialCompositeTexel &texel = {});

/**
 * Acquire \a image's map for UDIM \a tile_number, decode it to straight scene-linear float RGBA,
 * and resample it to \a ref_width x \a ref_height through \a mapping when the mapping applies.
 *
 * The pixels are the ones #BKE_paint_material_mask_factor_eval reads: the same decode and the same
 * mapping resample the linear composite applies while it acquires a stack, so a mask sampled here
 * is the mask the render hides with. The caller owns the returned buffer and frees it with
 * #IMB_freeImBuf. Null when the map cannot be read.
 */
ImBuf *BKE_paint_material_mask_map_acquire(Image *image,
                                           int tile_number,
                                           const PaintMaterialCompositeMapping *mapping,
                                           int ref_width,
                                           int ref_height);

/**
 * The same acquisition as #BKE_paint_material_mask_map_acquire, but decoded as data: the buffer's
 * colorspace is ignored and the texels are read as stored, without changing \a image's own
 * colorspace. A kind that reads channel values (a Channel Split's ORM map) uses this, so assigning
 * an sRGB-tagged image does not retag an image other users may read as colour.
 */
ImBuf *BKE_paint_material_mask_map_acquire_data(Image *image,
                                                int tile_number,
                                                const PaintMaterialCompositeMapping *mapping,
                                                int ref_width,
                                                int ref_height);

/**
 * Resample \a src onto a \a width x \a height grid through the UV \a steps (the transform effects'
 * vocabulary of #PaintMaterialCompositeMapping, a Decal step ignored), the transform a map read
 * goes through, as a float RGBA buffer the caller owns and frees with #IMB_freeImBuf. Null when the
 * steps are the identity -- the caller keeps \a src -- or the source cannot be read.
 */
ImBuf *BKE_paint_material_composite_buffer_remap(const ImBuf *src,
                                                 int width,
                                                 int height,
                                                 Span<PaintMaterialCompositeMapping> steps);

/** Layers bottom to top: index 0 is composited first and everything else lands on top of it. */
struct PaintMaterialCompositeStack {
  Vector<PaintMaterialCompositeLayer> layers;
  int width = 0;
  int height = 0;
  /**
   * The value the linear evaluation starts from, before the first row:
   * #BKE_paint_layers_channel_bottom_color for a description-driven stack. When #has_bottom_color is
   * false the buffer starts transparent.
   */
  float bottom_color[4] = {};
  bool has_bottom_color = false;
  /**
   * Whether the fourth component written by each row is the channel's coverage (`a' = a + f * (1 -
   * a)`) rather than the colour's own alpha. The display composites set it; a bake or an export
   * leaves it false and keeps the content alpha.
   */
  bool coverage_alpha = false;
};

struct PaintMaterialCompositeEvalStats {
  double elapsed_seconds = 0.0;
  int layers_evaluated = 0;
  int64_t pixels_processed = 0;
  /**
   * How many Gradient payloads (rows, corrections and mask items) the evaluation laid, and an upper
   * bound on the texels that cost: each one samples its line and ramp per texel rather than reading
   * a map, so this is the part of `pixels_processed` a UV-line drag pays for again on every step.
   *
   * An upper bound because every Gradient is counted as covering the whole evaluated area, while a
   * row clipping it, a zero opacity or an island the Gradient has no surface for lays less of it.
   *
   * The exact figure is what a drag costs, but telling the two apart would mean walking the stack
   * again per texel; the number is read against the timer to say whether the Gradient is the cost at
   * all, and for that an upper bound that never underestimates it is the honest answer.
   */
  int gradient_items = 0;
  int64_t gradient_samples = 0;
};

/**
 * The part of a \a width x \a height buffer an evaluation has to write into \a r_area: all of it, or
 * \a region clipped to it.
 *
 * \return false when nothing of \a region is inside the buffer, so the composite is already
 * correct and there is nothing to write.
 */
bool BKE_paint_material_composite_area_get(int width,
                                           int height,
                                           const rcti *region,
                                           rcti &r_area);

/**
 * Where a linear evaluation lands: a window of float RGBA texels.
 *
 * \a pixels starts at the first texel of the area being written (the region clipped to the frame,
 * see #BKE_paint_material_composite_area_get; the whole frame without a region) and runs to the end
 * of the storage; \a row_stride is the distance between two rows, in floats. One type covers the
 * three callers: a whole frame, a buffer that holds just the area, and the area of a frame in
 * place (an ImBuf), so the cost of refreshing a small region never depends on the frame's size.
 * The evaluation refuses a target too small for the area, it never writes out of it.
 */
struct PaintMaterialCompositeLinearTarget {
  MutableSpan<float> pixels;
  int64_t row_stride = 0;

  /** A whole `width`-wide frame, rows packed: for an evaluation without a region. */
  static PaintMaterialCompositeLinearTarget frame(MutableSpan<float> storage, int width);
  /** A buffer holding exactly \a area, rows packed: `area_width * area_height * 4` floats. */
  static PaintMaterialCompositeLinearTarget packed(MutableSpan<float> storage, const rcti &area);
  /** The \a area of a `width`-wide frame in place: offset to its corner, the frame's stride. */
  static PaintMaterialCompositeLinearTarget in_frame(MutableSpan<float> storage,
                                                     int width,
                                                     const rcti &area);
};

/**
 * One buffer an evaluation holds: an acquired image, or a resample the evaluation made and owns
 * (#image null tells the two apart).
 *
 * The holder is the session below, which keeps them for the whole life of a stack rather than for
 * one evaluation; nothing outside a session reads or releases one.
 */
struct CompositeImageLock {
  Image *image = nullptr;
  ImBuf *ibuf = nullptr;
  void *lock = nullptr;
  /** An evaluation-owned resample of a half slice, held for the session's lifetime. */
  std::shared_ptr<PaintLayerSliceColor> slice;
};

/**
 * A stack whose buffers are already acquired, ready to be evaluated region by region.
 *
 * Opening a session does what one whole-frame evaluation does before it writes a texel: the stack
 * is sized, every layer's map is acquired and every mapped one is resampled onto the evaluation
 * grid (#composite_resample_mapped). Every #eval after that only evaluates a region of that grid,
 * so a caller that renders many regions of one stack -- a mask rendered a strip of rows at a time
 * -- pays the acquisition and the resample once instead of once per region.
 *
 * The images stay locked, and the resamples alive, until the session is destroyed: the same span an
 * evaluation holds them for on its own. A session is move-only, since it owns the locks; the caller
 * keeps the #PaintMaterialCompositeImageLayer descriptions it was opened over alive for as long as
 * it lives, as those own the slices the layers borrow.
 *
 * \param bottom_color: the value the stack starts from, or null to start transparent.
 * \param eval_width, eval_height: the grid to evaluate at rather than the stack's own dimensions,
 *                                 exactly as #BKE_paint_material_composite_eval_images_linear
 *                                 reads them; zero keeps the stack's.
 * \param coverage_alpha: write the channel's coverage into the fourth component of every row
 *                        instead of the colour's own alpha; false keeps the content alpha.
 */
class PaintMaterialCompositeLinearSession {
  Vector<CompositeImageLock> locks_;
  PaintMaterialCompositeStack stack_;
  /** The Gradient payloads of the stack, which #eval reports through the stats. */
  int gradient_items_ = 0;
  /** Whether the stack could be built and acquired at all. */
  bool ok_ = false;

 public:
  /** An empty session: nothing is held and #ok reports false. */
  PaintMaterialCompositeLinearSession() = default;
  PaintMaterialCompositeLinearSession(PaintMaterialCompositeLinearSession &&other);
  PaintMaterialCompositeLinearSession &operator=(PaintMaterialCompositeLinearSession &&other);
  PaintMaterialCompositeLinearSession(const PaintMaterialCompositeLinearSession &) = delete;
  PaintMaterialCompositeLinearSession &operator=(const PaintMaterialCompositeLinearSession &) =
      delete;
  ~PaintMaterialCompositeLinearSession();

  /** Open a session over \a image_layers, the whole-frame path of the linear evaluation. */
  static PaintMaterialCompositeLinearSession session_open(
      Span<PaintMaterialCompositeImageLayer> image_layers,
      const float bottom_color[4] = nullptr,
      int eval_width = 0,
      int eval_height = 0,
      bool coverage_alpha = false);

  /**
   * Open a session over the single row \a row, at the row's own size: what
   * #BKE_paint_material_composite_eval_row_content renders. The row has to outlive the session.
   */
  static PaintMaterialCompositeLinearSession session_open_row(
      const PaintMaterialCompositeImageLayer &row, int eval_width = 0, int eval_height = 0);

  /** Whether the stack was built: false leaves nothing to evaluate. */
  bool ok() const
  {
    return ok_;
  }

  /**
   * Evaluate the held stack into \a target, or the \a region of it.
   *
   * \param r_stats: filled exactly as #BKE_paint_material_composite_eval_images_linear fills it,
   *                 the Gradient counts included, so a caller can keep reporting the cost of the
   *                 whole stack while evaluating a part of it.
   * \return false when the stack was not built, or as #BKE_paint_material_composite_eval_linear
   *         refuses \a target.
   */
  bool eval(const PaintMaterialCompositeLinearTarget &target,
            const rcti *region = nullptr,
            PaintMaterialCompositeEvalStats *r_stats = nullptr);

  /**
   * Render the held single row's content into straight scene-linear colour and the coverage it
   * lays by, exactly as #BKE_paint_material_composite_eval_row_content does. False for a stack
   * that is not one row, or a region the row's size leaves empty.
   */
  bool eval_row_content(const rcti *region,
                        int channel,
                        float *r_color_rgba,
                        float *r_coverage_gray);
};

/**
 * Composite \a stack into \a target as straight scene-linear float RGBA.
 *
 * Every source sample is first decoded out of its own buffer's colorspace (see the layers'
 * `*_colorspace_name`), then the rows are mixed in scene linear the way the shader mixes them; a
 * premultiplied float buffer is straightened before it is read. Byte and float buffers and
 * constant layers are accepted, the evaluation starts from the stack's bottom colour and does no
 * encoding: that is the caller's job when it writes a byte map.
 *
 * \param region: when given, only this rectangle (clipped to the frame) is written and the rest of
 *                the frame is left alone; \a target has to describe exactly that area. A dab
 *                touches a few thousand pixels, so refreshing only those keeps the cost of a
 *                stroke independent of the canvas resolution.
 * \return false when the stack is empty, dimensions disagree, a buffer is unusable or \a target is
 *         too small for the area.
 */
bool BKE_paint_material_composite_eval_linear(const PaintMaterialCompositeStack &stack,
                                              const PaintMaterialCompositeLinearTarget &target,
                                              const rcti *region = nullptr,
                                              PaintMaterialCompositeEvalStats *r_stats = nullptr);

/**
 * Acquire the layer buffers, evaluate through #BKE_paint_material_composite_eval_linear, and
 * release them again: the linear counterpart of #BKE_paint_material_composite_eval_images, for a
 * caller that will encode the scene-linear result itself (an export, a test that compares against
 * the shader's own linear space).
 *
 * \param bottom_color: the value the stack starts from, or null to start transparent.
 * \param eval_width, eval_height: evaluate at this grid rather than at the stack's own dimensions.
 *                                   Zero keeps the stack's. A Gradient is analytic in the texel's
 *                                   UV, so a reduced grid samples the same line directly instead of
 *                                   resampling a result; maps are read through a resample onto the
 *                                   grid. The low-resolution twin of a full evaluation for an
 *                                   interactive preview -- see
 *                                   #BKE_paint_material_composite_cache_ensure.
 * \param coverage_alpha: write the channel's coverage into the fourth component of every row
 *                        instead of the colour's own alpha. The display composites set it; a bake
 *                        or an export leaves it false and keeps the content alpha.
 */
bool BKE_paint_material_composite_eval_images_linear(
    Span<PaintMaterialCompositeImageLayer> image_layers,
    const PaintMaterialCompositeLinearTarget &target,
    const rcti *region = nullptr,
    PaintMaterialCompositeEvalStats *r_stats = nullptr,
    const float bottom_color[4] = nullptr,
    int eval_width = 0,
    int eval_height = 0,
    bool coverage_alpha = false);

/**
 * Render one row to straight scene-linear colour and the coverage it lays by, both before the
 * row's neighbours are involved: the content a bake of the row stores.
 *
 * \a r_color_rgba holds four floats per texel of \a region (the whole row when null) and carries
 * the row's content alpha in the fourth when the channel tracks one (always for Normal), one
 * otherwise. \a r_coverage_gray is `opacity x factor` per texel. The row is composited as an
 * isolated layer over nothing, a folder through its children, with its corrections and mask.
 *
 * \return false when the row has no content to render in \a channel or the buffers cannot be read.
 */
bool BKE_paint_material_composite_eval_row_content(const PaintMaterialCompositeImageLayer &row,
                                                   float *r_color_rgba,
                                                   float *r_coverage_gray,
                                                   const rcti *region,
                                                   int channel,
                                                   int eval_width = 0,
                                                   int eval_height = 0);

/**
 * Whether scene-linear values must be converted to or from \a colorspace: it is a known colour
 * space that is neither a data space nor scene linear. False for null.
 */
bool BKE_paint_material_composite_colorspace_is_converted(const ColorSpace *colorspace);

/**
 * Write the scene-linear \a linear result of an evaluation as bytes into \a r_dst.
 *
 * \a linear holds exactly \a area, rows packed (see #PaintMaterialCompositeLinearTarget::packed);
 * it is encoded in place into \a r_dst's own colorspace first, so a preview and a saved map are the
 * same pixels. Only \a area of \a r_dst is written. \a linear is clobbered.
 */
void BKE_paint_material_composite_linear_to_byte(MutableSpan<float> linear,
                                                 const rcti &area,
                                                 ImBuf &r_dst);

/**
 * Acquire every layer's buffer, evaluate, and release the locks again.
 *
 * The evaluation is the linear one (#BKE_paint_material_composite_eval_linear): every source is
 * decoded out of its own colorspace, float buffers and constant layers are accepted, and the result
 * is encoded into \a composite_ibuf's colorspace with #BKE_paint_material_composite_linear_to_byte.
 * The scratch is the size of the area written, never of the frame.
 *
 * The layer images are acquired for the duration of the evaluation only. Nothing is written back
 * to them, so a caller holding no lock of its own is safe here.
 *
 * \param bottom_color: the value the stack starts from, or null to start transparent.
 * \param eval_width, eval_height: evaluate at this grid rather than at the stack's own dimensions,
 *                                 exactly as #BKE_paint_material_composite_eval_images_linear does.
 *                                 \a composite_ibuf has to be of this size then.
 * \param coverage_alpha: write the channel's coverage into the fourth component, exactly as
 *                        #BKE_paint_material_composite_eval_images_linear reads it.
 *
 * \return false when the stack cannot be evaluated, which includes a \a composite_ibuf that is not
 *         a byte RGBA of the evaluated dimensions.
 */
bool BKE_paint_material_composite_eval_images(
    Span<PaintMaterialCompositeImageLayer> image_layers,
    ImBuf *composite_ibuf,
    const rcti *region = nullptr,
    PaintMaterialCompositeEvalStats *r_stats = nullptr,
    const float bottom_color[4] = nullptr,
    int eval_width = 0,
    int eval_height = 0,
    bool coverage_alpha = false);

/**
 * Dimensions of the composite, taken from the bottom-most enabled layer.
 *
 * Layers of differing sizes are not composited: a stack whose layers disagree is rejected by the
 * evaluator rather than resampled, since a resample would silently change the pixels a stroke is
 * about to be compared against.
 *
 * \param use_logical_canvas: when true (the default), a cropped or ATLAS map sizes the stack by
 *                            the logical canvas its Mapping places it on
 *                            (#PaintMaterialCompositeImageLayer::content_logical_side), which is
 *                            the grid the composite evaluates on: a 512-side crop of a 4096 canvas
 *                            is a 4096 canvas the crop covers part of. A caller that asks for the
 *                            stored buffer size instead -- the row's own bake side, the scale a
 *                            bake band is carried through, a sampler that reads the stored map --
 *                            passes false and gets the map's, or the atlas', own dimensions.
 * \return false when no enabled layer has a readable buffer.
 */
bool BKE_paint_material_composite_stack_dimensions(
    Span<PaintMaterialCompositeImageLayer> image_layers,
    int &r_width,
    int &r_height,
    bool use_logical_canvas = true);

/**
 * The layer stack \a channel of \a ma is built from, or false when it is not a layer stack.
 *
 * Walks the same graph, through the same reroutes, muted nodes and group instances, as
 * #BKE_paint_material_source_resolve: the chain of Mix nodes feeding the channel's Principled
 * input, each mixing an Image Texture over what is below it. A single Image Texture is a stack of
 * one. Anything the walk does not recognize -- an unsupported blend mode, a factor that is neither
 * a value nor an image, a node that is not a Mix -- makes the whole channel non-compositable, and
 * the caller falls back to the bake.
 *
 * Unlike the bake, this needs no group path: it only reads data-block pointers out of the nodes it
 * finds, and never has to route a socket back out to the root tree.
 *
 * A channel with no graph to walk -- Ambient Occlusion has no Principled input at all, and
 * #PAINT_LAYER_MAP_MASK is not a channel -- is instead assembled from the layers themselves: the
 * order, blending and masking come from the channel that does have a chain, and each layer's map
 * for \a channel is found by #Image.paint_layer_id and #Image.paint_layer_channel. That is the
 * whole reason those two fields exist; a user who bakes an AO map per layer has no node link that
 * could express the same thing.
 *
 * Cheap enough for a redraw, like the resolver: it allocates only \a r_layers and touches no
 * pixels -- but not free, and the fallback is the expensive half. Deriving a channel from the
 * layers costs a graph walk per channel until one resolves, plus a pass over the file's images;
 * a caller in a loop over materials should say so with \a allow_layer_map_fallback.
 *
 * \param allow_layer_map_fallback: when false, only a channel that is really wired into the graph
 *                                  resolves, and one assembled from #Image.paint_layer_id tags
 *                                  reports false instead. For a caller that is asking *which*
 *                                  material a stack belongs to rather than what it is made of:
 *                                  the wired channel already names the material, and the tagged
 *                                  maps hang off the layers it found.
 */
bool BKE_paint_material_composite_stack_from_material(
    const Main &bmain,
    const Material &ma,
    int channel,
    Vector<PaintMaterialCompositeImageLayer> &r_layers,
    bool allow_layer_map_fallback = true);

/**
 * The shader node group that lays one tangent-space normal map over another, created on demand.
 *
 * Exists so that a normal stack can be *authored* in a way the compositor is able to reproduce.
 * A plain Mix node interpolates encoded normals, which is a legitimate "replace" but flattens
 * relief when it is meant to accumulate; the correct operation is #CompositeBlend::NormalCombine,
 * and nothing in a stock node graph expresses it. Rather than guess that some Mix node "really
 * means" a normal combine -- which would make the composite disagree with the render -- the
 * engine offers this group and recognizes it again by an ID property, so the two agree by
 * construction whichever of them a viewer is looking at.
 *
 * Its inputs are `A` (below), `B` (the layer) and `Factor`; its output is `Result`. The group is
 * shared: a second call returns the one already in \a bmain.
 */
bNodeTree *BKE_paint_material_normal_combine_group_ensure(Main &bmain);

/** Whether \a node is an instance of #BKE_paint_material_normal_combine_group_ensure's group. */
bool BKE_paint_material_is_normal_combine_group(const bNode &node);

/**
 * The shader node group that blends two colours by a runtime blend mode, created on demand.
 *
 * Exists so that changing a layer's blend mode is a value edit rather than a different node type:
 * the mode is an integer input, and every mode is built once inside the group. Its inputs are
 * `Factor` (the row's coverage), `A` (below), `B` (the row) and `Mode` (the `MA_RAMP_*` code); its
 * output is `Result`. The group is shared: a second call returns the one already in \a bmain.
 */
bNodeTree *BKE_paint_material_blend_group_ensure(Main &bmain);

/** Whether \a node is an instance of #BKE_paint_material_blend_group_ensure's group. */
bool BKE_paint_material_is_blend_group(const bNode &node);

/**
 * The shared group that turns a 3D coordinate and a gradient's line into its ramp position:
 * `Factor(Coordinate, Start, End, Midpoint, Type, Repeat)`. Built once per file and shared by every
 * Gradient row, so the Hermite midpoint and the repeat folding exist in one place; the generated
 * graph and the CPU composite use the same formula. The socket's identifier stays `Socket_0` for
 * compatibility with the groups already in files; UV rows pass `(u, v, 0)`.
 */
bNodeTree *BKE_paint_material_gradient_group_ensure(Main &bmain);

/** Whether \a node is an instance of #BKE_paint_material_gradient_group_ensure's group. */
bool BKE_paint_material_is_gradient_group(const bNode &node);

/**
 * A generator row's schema values, in the order its kind documents them. The graph reads a compound
 * generator's through the row group's inputs, and the CPU's copy of the same pattern reads it
 * through this -- one spelling of which parameter is which, so a schema edit cannot reach one side
 * and not the other.
 */
using PaintMaterialGeneratorParams = std::array<float, PAINT_MATERIAL_COMPOSITE_GENERATOR_PARAM_MAX>;

/**
 * The shared groups that lay the compound generators' patterns, one per dimension: a 2D and a 3D
 * Voronoi or Noise hash their coordinates differently, so the two cannot share a group. Each takes
 * the row's already-placed Coordinate and its parameters and gives back the Factor the row's ramp
 * indexes -- and each has a #BKE_paint_material_scratches_factor-style copy in this header, built
 * statement for statement out of the same arithmetic. A UV row hands the group (u, v, 0).
 * \{ */

bNodeTree *BKE_paint_material_scratches_group_ensure(Main &bmain, bool is_2d);
bNodeTree *BKE_paint_material_weave_group_ensure(Main &bmain, bool is_2d);
bNodeTree *BKE_paint_material_grunge_group_ensure(Main &bmain, bool is_2d);

/** Whether \a node is an instance of one of the two groups of that pattern. */
bool BKE_paint_material_is_scratches_group(const bNode &node);
bool BKE_paint_material_is_weave_group(const bNode &node);
bool BKE_paint_material_is_grunge_group(const bNode &node);

/** The Scratches' factor: the Voronoi cell edge of a coordinate stretched along Y, read through a
 * threshold of \a width and \a soften. */
float BKE_paint_material_scratches_factor(const float3 &placed,
                                          const PaintMaterialGeneratorParams &params,
                                          bool is_2d);

/** The Weave's factor: which of the two thread directions lies on top of the cell the coordinate is
 * in, with the thread's own edges faded. */
float BKE_paint_material_weave_factor(const float3 &placed,
                                      const PaintMaterialGeneratorParams &params,
                                      bool is_2d);

/** The Grunge's factor: a noise modulated by a second, coarser one, thresholded into patches. */
float BKE_paint_material_grunge_factor(const float3 &placed,
                                       const PaintMaterialGeneratorParams &params,
                                       bool is_2d);

/** \} */

/**
 * The passes a layered material offers, in the order they are listed to the user.
 *
 * Values are #eMaterialPaintChannel plus #PAINT_LAYER_MAP_MASK. A fixed list rather than one
 * derived from the material: a pass is something the material *can* have, and the user picks it
 * before the maps behind it necessarily exist. Whether a given pass resolves to anything is
 * answered by #BKE_paint_material_composite_stack_from_material.
 */
Span<int> BKE_paint_material_composite_passes();

/**
 * The passes the Image Editor offers as *display* modes, in the order they are listed.
 *
 * #BKE_paint_material_composite_passes plus #PAINT_LAYER_PASS_COMBINED at the front. A second list
 * rather than a widened one because every consumer of the role list treats its values as roles --
 * indexing a per-channel array, looking the value up in the channel descriptor table, resolving a
 * layer map -- and none of that is meaningful for a display mode. Only code that populates a
 * selector or cycles the shown pass should use this one.
 *
 * The two lists are kept in sync by hand and a test asserts that they agree.
 */
Span<int> BKE_paint_material_display_passes();

/**
 * The maps of the paint layer \a layer_id, indexed by role (channel, or #PAINT_LAYER_MAP_MASK).
 *
 * A channel wired into \a ma is answered from its stack: the layer is already identified there, so
 * its map for that channel needs no #Image.paint_layer_channel tag and works for any material a
 * stroke can paint. The tag answers the rest -- Ambient Occlusion and the mask, which no node link
 * mentions.
 *
 * Entries the layer has no map for stay null, which is what lets the canvas list show a channel
 * the active layer does not author yet without pretending it is selectable.
 */
void BKE_paint_material_layer_maps_get(const Main &bmain,
                                       const Material &ma,
                                       const bUUID &layer_id,
                                       MutableSpan<Image *> r_maps);

/**
 * Hash of everything about \a image_layers that changes the composited pixels except the pixels
 * themselves -- which images, in which order, with which blend, opacity and mask.
 *
 * Image *contents* are deliberately not in here; there is no content version to hash. An edit to a
 * layer's pixels is found instead by #BKE_paint_material_composite_cache_ensure, which polls each
 * source image's partial-update log.
 */
uint64_t BKE_paint_material_composite_stack_hash(
    Span<PaintMaterialCompositeImageLayer> image_layers);

/**
 * The composite of \a channel of \a ma, recomputing whatever part of it is out of date.
 *
 * Synchronous: unlike a bake this is a few milliseconds, and a whole-buffer rebuild only happens
 * when the stack itself changed. A stroke's own edits are refreshed as rectangles.
 *
 * Pixel changes are detected, not reported: the cache subscribes to each source image's
 * partial-update log and polls it here. A caller that edits a layer's pixels therefore has nothing
 * to tell this cache, and -- the reason it works that way -- a caller that tags the image ID for
 * unrelated reasons can no longer turn a known rectangle into "the whole canvas".
 * #BKE_paint_material_composite_cache_invalidate remains for the other kind of change: the stack's
 * own description.
 *
 * The returned buffer is owned by the cache and stays valid until the next call for a different
 * material or a #BKE_paint_material_composite_cache_free_all. Do not free it.
 *
 * \param r_revision: incremented every time the pixels are recomputed, so a consumer that uploads
 *                    them somewhere -- the image editor's GPU texture -- can tell whether its copy
 *                    is still current without comparing buffers. Never zero for a live composite.
 * \param r_changed_region: the rectangle recomputed by this call, the whole buffer when it was
 *                          rebuilt entirely, and empty when nothing was. A consumer that derives
 *                          its own pixels from this composite -- the Combined preview -- needs it
 *                          to keep its own refresh proportional to the edit.
 * \param channel: a role rather than an #eMaterialPaintChannel: #PAINT_LAYER_MAP_MASK is cached
 *                 like any other pass and is not a channel, which is also why
 *                 #BKE_paint_material_composite_stack_from_material takes an `int`.
 * \param full_layers: when given, \a image_layers is a description made *without* the pixels of its
 *                     Anchor Point slices (see `describe_only` of
 *                     #BKE_paint_layers_composite_image_layers): enough for the hash, the size
 *                     and the subscriptions, which is all an unchanged composite needs. The
 *                     function is called, and only then, when the composite has to be evaluated,
 *                     and fills the same stack with the slices rendered. Rendering them on every
 *                     call would cost a canvas-sized evaluation per frame for a composite that is
 *                     served from the cache.
 * \param output_size: the size to store the composite at, when the caller has already decided one
 *                     -- the gather's octave, picked once for every channel of a preview that is
 *                     being dragged. The cache keeps no hysteresis of its own: a per-entry one would
 *                     let two channels of the same material settle on two different octaves, and the
 *                     preview that reads them both would then have to drop one. A power-of-two
 *                     fraction of the canvas is taken as an octave of it and anything else -- zero,
 *                     a size the canvas no longer divides -- as the canvas itself. A Gradient
 *                     samples its line directly at the octave's own UVs, so a reduced composite is
 *                     the same formula at fewer texels, not a resample of one.
 * \param budget_canvas: the largest canvas the caller's set of composites is made at, when it
 *                     describes several channels of one material. The budget grows to hold one
 *                     composite per channel at this size (see #composite_cache_enforce_budget);
 *                     without it a channel whose own stack happens to be smaller -- a cropped
 *                     Curve Patch row shrinks a scalar channel's map, for instance -- would lower
 *                     the floor below what the set needs, and the set would evict itself every
 *                     redraw. Zero means "the stack being requested is the canvas".
 * \param fallback_canvas: the canvas to composite into when \a image_layers describes no
 *                     dimensions at all -- a stack of constant rows with no map (and no Gradient,
 *                     source cache or declared base size). Such a stack has no size of its own, so
 *                     a caller that knows the canvas it stands for -- the editor's own, or the
 *                     canonical size the gather picked for the other channels -- names it here; it
 *                     is used as an explicit evaluation grid, the same way
 *                     #BKE_paint_layers_composite_image takes `eval_width`/`eval_height`. Zero
 *                     keeps the old answer: a stack with no dimensions cannot be composited. The
 *                     fallback is ignored whenever the stack describes dimensions of its own.
 * \param tile_number: the UDIM tile the composite is of. The layers describe their maps through it
 *                     (see the `tile_number` of #BKE_paint_layers_composite_image_layers), so the
 *                     caller compositing a canvas tile by tile gets an entry -- and a buffer -- per
 *                     tile instead of one shared buffer that always shows the base tile.
 * \param float_output: store the composite as **float** RGBA in straight scene-linear, unclamped,
 *                      rather than as the byte, display-referred canvas the channel passes show.
 *                      The Combined preview asks for this on the color channels: it shades
 *                      scene-referred like the viewport's live graph, so a filter that overshoots
 *                      (Exposure, Add) has to keep its values above one instead of clipping at the
 *                      byte encode. A float and a byte entry of one channel are cached apart, and
 *                      an entry keeps its format until it is dropped. Alpha stays straight, like
 *                      the byte canvas; the float data carries no colorspace encoding.
 * \return null when the stack cannot be composited, which is the caller's cue to fall back.
 */
ImBuf *BKE_paint_material_composite_cache_ensure(
    const Material &ma,
    int channel,
    Span<PaintMaterialCompositeImageLayer> image_layers,
    uint64_t stack_hash,
    uint64_t *r_revision = nullptr,
    PaintMaterialCompositeEvalStats *r_stats = nullptr,
    rcti *r_changed_region = nullptr,
    FunctionRef<bool(Vector<PaintMaterialCompositeImageLayer> &)> full_layers = {},
    const int2 &output_size = int2(0),
    int tile_number = PAINT_TILE_NUMBER_AUTO,
    bool float_output = false,
    const int2 &budget_canvas = int2(0),
    const int2 &fallback_canvas = int2(0));

/**
 * Mark the whole composite of \a ma out of date, or of every material when \a ma is null.
 *
 * Marks rather than drops, for the same reason the bake cache does: a caller asking for the buffer
 * in between must get the previous pixels rather than nothing.
 *
 * Called wherever the material itself changed -- its node tree was edited -- and, with a null
 * material, after an undo step that may have moved pixels under the cache without any of the
 * per-image tags being able to report it.
 */
void BKE_paint_material_composite_cache_invalidate(const Material *ma);

/**
 * Drop every cached composite of \a ma, freeing its buffers.
 *
 * Called when the material is freed. The cache is keyed on #ID.session_uid, so an entry left
 * behind would never be looked up again and would hold its buffer until the budget happened to
 * evict it; this is what a cache stored on the material itself would have got for free, and the
 * price of keeping it in one place instead -- see the note on #CompositeCache.
 */
void BKE_paint_material_composite_cache_free_material(const Material &ma);

/** Drop every cached composite. For teardown and for file load. */
void BKE_paint_material_composite_cache_free_all();

/**
 * Apply #UserDef::paint_layers_cache_budget_mb to the composite and Combined preview caches. Called
 * when the preferences load and when the preference changes; with the preference unset both caches
 * fall back to their built-in defaults. The paint layer caches take the same preference through
 * #BKE_paint_layers_cache_budgets_sync_from_userdef, and the stroke correction cache reads it when
 * it evicts.
 */
void BKE_paint_material_cache_budgets_sync_from_userdef();

/** Whether a composite of \a channel of \a ma is currently cached. Exists for tests. */
bool BKE_paint_material_composite_cache_contains(const Material &ma,
                                                 int channel,
                                                 bool float_output = false);

/**
 * The cached composite of \a channel of \a ma without recomputing anything, or null when nothing is
 * cached. The throttle of the interactive Gradient preview is the caller: it keeps the previous
 * pixels on screen between refreshes instead of rebuilding them for every mouse step.
 *
 * \param float_output: ask for the float entry of the channel rather than its byte one; the two are
 *                      cached apart, exactly as for #BKE_paint_material_composite_cache_ensure.
 *
 * The returned buffer is owned by the cache; do not free it, and reference it if it outlives the
 * next cache call, exactly as for #BKE_paint_material_composite_cache_ensure.
 */
ImBuf *BKE_paint_material_composite_cache_peek(const Material &ma,
                                               int channel,
                                               uint64_t *r_revision = nullptr,
                                               bool float_output = false);

/**
 * The canvas of \a channel of \a ma and the size its cached buffer is stored at, which is a
 * power-of-two fraction of that canvas.
 *
 * Answering the canvas separately from the buffer is what keeps the Image Editor's view still: a
 * channel pass shown while a Gradient handle is dragged is cached at an octave, and every caller of
 * #ED_space_image_get_size -- the view setup, the zoom, the UV under the cursor -- would otherwise
 * measure the octave and shrink the image out from under the drag.
 *
 * The output size comes with it because the drag's own octave is chosen from what the previous frame
 * used, and this entry is where that is remembered.
 *
 * \param float_output: measure the float entry of the channel rather than its byte one; the two are
 *                      cached apart and can sit at different octaves.
 *
 * \return false when nothing of that channel is cached, which is the caller's cue to measure
 *         whatever it would have measured anyway.
 */
bool BKE_paint_material_composite_cache_sizes_get(const Material &ma,
                                                 int channel,
                                                 int2 &r_canvas,
                                                 int2 &r_output,
                                                 bool float_output = false);

/**
 * The identity of a surface map. No pointers: the evaluated and the original copy of an object
 * share a #ID.session_uid, and the mesh is told apart by content, so a sculpt step that moves
 * vertices without changing the topology still invalidates the entry.
 */
struct PaintMaterialSurfaceMapKey {
  uint32_t object_uid = 0;
  uint32_t material_uid = 0;
  int tile_number = 0;
  int width = 0;
  int height = 0;
  int verts_num = 0;
  int faces_num = 0;
  int corners_num = 0;
  /** Positions, face offsets, corner verts, UVs, material indices, corner normals, slot matches. */
  uint64_t content_hash = 0;

  bool operator==(const PaintMaterialSurfaceMapKey &other) const = default;
};

/** Texels per row of #PaintMaterialSurfaceMap::tri_basis, a texture the GPU reads by `texelFetch`. */
constexpr int PAINT_MATERIAL_SURFACE_TRI_BASIS_WIDTH = 2048;
/** The most triangles the id in #PaintMaterialSurfaceMap::normal's `w` can name exactly (a float
 * holds integers up to 2^24); a triangle past it has no tangent basis on the GPU. */
constexpr int PAINT_MATERIAL_SURFACE_TRI_BASIS_MAX = (1 << 24) - 1;

/**
 * The painted surface per texel of one UDIM tile: the object-space position (w = 1 on a texel a
 * triangle or the island padding owns, else 0) and the interpolated, not normalized corner normal.
 * Both are in the painted object's space, exactly the `p` and `n_interp` the CPU projection bake
 * reads before applying a controller. Row-major, `y * width + x`, texel centre at `(x + 0.5) / width`.
 *
 * The normal's `w` is the id (corner triangle index + 1, 0 for none) of the triangle that owns the
 * texel, the key into #tri_basis: a tangent basis per triangle is 32 bytes, where one per texel
 * would be 128 to 256 MiB more at 4K.
 */
struct PaintMaterialSurfaceMap {
  PaintMaterialSurfaceMapKey key;
  int width = 0;
  int height = 0;
  Array<float4> position;
  Array<float4> normal;
  /**
   * Two texels per triangle id, `PAINT_MATERIAL_SURFACE_TRI_BASIS_WIDTH` per row, texel pair `id`
   * at `2 * id`: the object-space tangent (xyz, w = 1) and bitangent (xyz, w = 0) of the triangle's
   * UV gradient, the exact basis `composite_resample_projected` converts a tangent-space Normal
   * with. Pair 0, and a triangle with a degenerate UV mapping, is all zero. Released with the
   * arrays above.
   */
  Array<float4> tri_basis;
  /** True once #BKE_paint_material_surface_map_texels_release dropped the arrays above: the entry
   * keeps its key (so a hit is still recognized) but holds no texels. */
  bool texels_released = false;
};

/**
 * The cached surface map of \a object restricted to the slots holding \a material (every slot when
 * null), at \a width by \a height for \a tile_number. An LRU store bounded by the sum of the maps'
 * bytes keeps the entries: asking for another target adds one and evicts the least recently used
 * ones, and a rebuilt map of one target replaces its stale instance (the content hash in the key
 * moves with the mesh). Null when the object has no mesh, render UV map, triangle or matching
 * slot. The returned map stays valid for its holder after a replacement or
 * #BKE_paint_material_surface_map_free.
 *
 * \param need_texels: false for a caller that only needs the identity of the entry because it already
 *        holds the texels elsewhere (the GPU upload): a hit on an entry whose texels were released is
 *        returned as it is. With true (the default) such an entry is rebuilt, so the arrays are
 *        always filled.
 */
std::shared_ptr<const PaintMaterialSurfaceMap> BKE_paint_material_surface_map_get(
    const Object *object,
    const Material *material,
    int width,
    int height,
    int tile_number,
    bool need_texels = true);

/**
 * Free the position, normal and triangle basis arrays of \a map when it is in the cache store, once
 * a consumer has copied them elsewhere (the GPU upload: the first two are 0.5 GiB at 4K). Main thread only, and only
 * for a holder that no longer reads the arrays. No-op for a map that is not in the store.
 */
void BKE_paint_material_surface_map_texels_release(
    const std::shared_ptr<const PaintMaterialSurfaceMap> &map);

/** Drop the cached surface map (mesh change, file close, leaving the paint context). */
void BKE_paint_material_surface_map_free();

}  // namespace blender
