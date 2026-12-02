/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * Internals shared by the Paint Layers description (`paint_layers.cc`), its branch copy and the
 * import between materials (`paint_layers_copy.cc`), and their tests. They live here rather than in
 * the public header because they are implementation details.
 */

#pragma once

#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>

#include "BLI_function_ref.hh"
#include "BLI_listbase_iterator.hh"
#include "BLI_math_base.h"
#include "BLI_span.hh"
#include "BLI_string_ref.hh"
#include "BLI_utildefines.h"
#include "BLI_uuid.h"
#include "BLI_vector.hh"

#include "BKE_mesh_maps.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_import.hh"
#include "BKE_paint_layers_node_group.hh"
#include "BKE_paint_layers_shader_bake.hh"
#include "BKE_paint_material_composite.hh"

#include "paint_layers_kind.hh"

#include "IMB_colormanagement.hh"

#include "DNA_image_types.h"
#include "DNA_material_types.h"
#include "DNA_scene_types.h"

/**
 * The `[PBR-Layers …]` trace messages are development diagnostics: useful while a layer edit is
 * traced, pure noise in a normal build. They stay compiled out unless this is set to 1, so a
 * debugger can turn them on without carrying the prints into a release.
 */
#ifndef PBR_LAYERS_DIAGNOSTICS
#  define PBR_LAYERS_DIAGNOSTICS 0
#endif
#if PBR_LAYERS_DIAGNOSTICS
#  define PBR_LAYERS_LOG(...) printf(__VA_ARGS__)
#else
#  define PBR_LAYERS_LOG(...) ((void)0)
#endif

namespace blender {

struct Image;
struct ImageUser;
struct ImBuf;
struct Main;
struct Material;
struct MaterialPaintChannelInfo;
struct MaterialPaintLayerBake;
struct Mesh;
struct Object;
struct Scene;
struct ViewLayer;
struct bNode;
struct bNodeSocket;

/**
 * Whether a #eMaterialMeshMapType is scalar -- its R is the whole value -- rather than an RGB map.
 *
 * A scalar atlas (AO, Curvature, Edge, Thickness) contributes its R spread across the channel's
 * RGB; an RGB atlas (Normal, the two IDs, Bent Normal, Packing) contributes its stored RGB as-is.
 * The one classification the generator and the CPU composite share, so a scalar map cannot render
 * grey on one side and coloured on the other. Answered from the mesh-map generators' spec table
 * for the types the generators read (#paint_layer_mesh_map_generator_specs), and by the bake's own
 * classification (#BKE_mesh_maps_bake_type_scalar) for the types only a MESH_MAP row reads.
 */
bool paint_layer_mesh_map_is_scalar(const int8_t type);

/**
 * The atlas a MESH_MAP \a layer reads, when one is assigned, or null.
 *
 * A MESH_MAP row reads the material's atlas slot for its #MaterialPaintLayer::mesh_map_type and
 * its #MaterialPaintLayer::mesh_map_slot_uid; every channel of the row reads the same Image. The
 * one definition the generator and the CPU composite both use, so the two cannot disagree about
 * whether the row contributes at all. Null -- no slot or no image -- means the row contributes
 * nothing on either side. A copy that was removed leaves the row empty instead of silently
 * reading another copy's atlas.
 */
inline Image *paint_layer_mesh_map_image(const Material &ma, const MaterialPaintLayer &layer)
{
  if (layer.source != MA_PAINT_LAYER_SOURCE_MESH_MAP) {
    return nullptr;
  }
  /* A row names its atlas copy; zero is the type's primary, which #find returns first. */
  if (layer.mesh_map_slot_uid == 0) {
    const MaterialMeshMapSlot *slot = BKE_mesh_maps_slot_find(ma, layer.mesh_map_type);
    return slot != nullptr ? slot->image : nullptr;
  }
  const MaterialMeshMapSlot *slot = BKE_mesh_maps_slot_find_uid(
      ma, layer.mesh_map_type, layer.mesh_map_slot_uid);
  return slot != nullptr ? slot->image : nullptr;
}

/**
 * Whether \a layer is a Material row that shows maps rendered from its source in \a channel: the
 * row has its colour map for the channel, the map is not outside the material's channel set, the
 * mode is not Never and the maps still belong to the row (the structural hash). A map the source
 * has since moved on from still shows until the new one lands. \a r_color receives the colour map.
 * Safe on evaluated copies: it reads the row alone.
 */
bool paint_layer_row_material_map(const Material &ma,
                                  const MaterialPaintLayer &layer,
                                  int channel,
                                  Image **r_color);

/**
 * Whether the maps of the Material row \a layer are the row's to show: it has a bake of the
 * source it reads, at the side it asks for, for the channels the material asks for, and the mode
 * is not Never. The structural half of validity; reads the row alone.
 */
bool paint_layer_row_material_shown(const Material &ma, const MaterialPaintLayer &layer);

/** Where a Material row's colour in one channel comes from. */
enum class PaintLayerMaterialSourceKind : int8_t {
  /** The row lays nothing in the channel (yet). */
  None = 0,
  /** The map rendered from the source (#paint_layer_row_material_map). */
  Baked,
  /** The source's plain value: a live input of the row's group, so editing it never rebuilds. */
  LiveConstant,
  /** The source's own Image Texture, shown without the source's graph around it. */
  LiveImage,
  /**
   * The source's graph, copied into a node group of its own that the row instantiates: shown live
   * in the generated graph, never in the CPU composite, which cannot evaluate a shader.
   */
  SourceGroup,
};

/** Who is asking what a Material row lays: the shader graph or the CPU composite. */
enum class PaintLayerMaterialUse : int8_t {
  /** The CPU composite (the Image Editor, paint slots, a folder's cache): maps and live textures.
   */
  Composite = 0,
  /** The generated graph: also the source's own graph through its group. */
  Graph,
};

struct PaintLayerMaterialSource {
  PaintLayerMaterialSourceKind kind = PaintLayerMaterialSourceKind::None;
  /** #LiveConstant: the value; its alpha is one. */
  float constant[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  /** #LiveImage: the source's image; #Baked: the rendered map. */
  Image *image = nullptr;
  /** #LiveImage: the node's own image user and node, for its sampling settings. */
  const ImageUser *iuser = nullptr;
  const bNode *node = nullptr;
};

/**
 * What the Material row \a row lays in the colour \a channel. Per channel and in this order: the
 * source's plain value, the source's plain Image Texture, the map rendered from the source. The
 * answer for a channel does not depend on the others, so a source with a texture in one channel
 * and a graph in the next shows the texture live and the graph from its render.
 */
PaintLayerMaterialSource paint_layer_material_channel_source(
    const Material &ma,
    const MaterialPaintLayer &row,
    int channel,
    PaintLayerMaterialUse use = PaintLayerMaterialUse::Graph);

/** Where a Material row's coverage (the source's transparency) comes from. */
enum class PaintLayerMaterialCoverageKind : int8_t {
  /** The source has no transparency: the row covers by its opacity alone. */
  Full = 0,
  /** The source's Alpha is a plain value: a live input of the row's group. */
  LiveConstant,
  /** The source's Alpha is the Alpha output of its own Image Texture. */
  LiveAlpha,
  /** The map rendered from the source (a grey: its three channels carry the coverage). */
  Baked,
  /** The source's Alpha graph, from its group (#PaintLayerMaterialSourceKind::SourceGroup). */
  SourceGroup,
  /** The coverage has to be rendered and is not yet: the row takes part in nothing meanwhile. */
  Pending,
};

struct PaintLayerMaterialCoverage {
  PaintLayerMaterialCoverageKind kind = PaintLayerMaterialCoverageKind::Full;
  float constant = 1.0f;
  Image *image = nullptr;
  const ImageUser *iuser = nullptr;
  const bNode *node = nullptr;
};

PaintLayerMaterialCoverage paint_layer_material_coverage_source(
    const Material &ma,
    const MaterialPaintLayer &row,
    PaintLayerMaterialUse use = PaintLayerMaterialUse::Graph);

/**
 * The baked canvas map a canvas Material row (#BKE_paint_layers_material_row_is_canvas) reads in
 * the colour \a channel: the map its render made, or null while nothing is baked. The role decides
 * which map that is -- a mask item keeps its grey in the Base Color record of its own bake, a row
 * and a correction read the channel they are asked for -- so a caller of the composer or the
 * generator asks here instead of reading #MaterialPaintLayerBake::images by hand.
 */
Image *paint_layer_material_canvas_image(const Material &ma,
                                         const MaterialPaintLayer &row,
                                         const int channel);

/**
 * Whether the Material row \a row takes part in the colour \a channel: it has a source in the
 * channel (#paint_layer_material_channel_source) and its coverage is ready. The one test for the
 * generator and the CPU composite.
 */
bool paint_layer_row_reads_source(const Material &ma, const MaterialPaintLayer &row, int channel);

/**
 * A hash of the mask of \a row built up to its item \a stop: every item before it with its blend,
 * opacity, flags, parameters and maps, in order. The row's own visibility and opacity are left out,
 * as a slice's are.
 */
uint64_t paint_layer_mask_prefix_hash(const Material &ma,
                                      const MaterialPaintLayer &row,
                                      const MaterialPaintLayer &stop);

/**
 * A hash of everything a slice is made from: the source row, the corrections or mask items above
 * the marker, values, settings, mappings and the images by session uid. No pixels: an edit to a
 * map does not change it, a change of what the slice is made of does.
 */
uint64_t paint_layer_anchor_point_slice_hash(const Material &ma,
                                             const MaterialPaintLayer &reader,
                                             int channel);

/**
 * Render the slice \a reader names in \a channel into two buffers: the straight colour with its
 * content alpha, and the coverage it lays. A mask point read as content gives a grey with alpha one
 * and full coverage. The buffers are in the source row's pixel space, scene linear.
 *
 * \a r_color is the slice's resting colour (#PaintLayerSliceColor): a complete render is kept by
 * the slice cache as FP16, and its first caller still receives the float buffer it was rendered
 * into; a later hit hands the FP16 storage over as it is. \a r_coverage is one float per texel and
 * always a float #ImBuf. A complete render (\a dst_rect is null) is kept by the cache, which hands
 * the same storage out again for an unchanged description; the cache holds a reference only, so a
 * caller that keeps the result alive across a cache clear (or an eviction) still has valid pixels.
 * A partial render (\a dst_rect) writes the requested rectangle into a float colour buffer, leaves
 * the rest zero, and is never cached.
 *
 * \param dimensions_only: resolve and size the slice, allocating and rendering nothing; returns
 * true with both buffers null when the slice exists. A caller finding the stack dimensions uses
 * this instead of rendering a 1x1 rectangle, whose nested readers would still allocate their whole
 * buffers.
 * \param context: the object a projected row of the slice reads its surface from, and the UDIM
 * tile the slice renders: every map of the source row is read on that tile, and the buffers are
 * that tile's canvas. Each tile is its own cache entry.
 */
bool BKE_paint_layers_slice_render(const Material &ma,
                                   const MaterialPaintLayer &reader,
                                   int channel,
                                   PaintLayerSliceColor *r_color,
                                   std::shared_ptr<ImBuf> *r_coverage,
                                   const int *dst_rect,
                                   bool dimensions_only,
                                   const PaintLayerTileContext &context);

/** Drop every cached slice. Buffers still referenced by a description stay alive. For tests and
 * teardown: a stroke on a source map needs no clear, as the cache key holds the pixel versions of
 * the maps the slice reads (#ImageRuntime::pixel_version). */
void paint_layer_anchor_point_slice_cache_clear();

/** Bytes the cache currently accounts for; for tests of the eviction policy. */
size_t paint_layer_anchor_point_slice_cache_bytes();

/** Number of entries the cache holds; for tests of the eviction policy. */
int paint_layer_anchor_point_slice_cache_entry_count();

/** Override the byte budget. Tests use a small one; the cache never frees a buffer a description
 * still references, it only stops holding it. */
void paint_layer_anchor_point_slice_cache_set_budget(size_t bytes);

/** The byte budget currently in force; for a test guard that restores it. */
size_t paint_layer_anchor_point_slice_cache_budget();

/** Bytes the effect cache currently accounts for; for tests of the keying and the eviction. */
size_t paint_layer_effect_cache_bytes();

/** Number of entries the effect cache holds; for tests of the keying and the eviction. */
int paint_layer_effect_cache_entry_count();

/** Cropped partial effect computes so far; for tests proving a bake took the partial path. */
size_t paint_layer_effect_partial_compute_count();

/** Override the effect cache's byte budget; tests use a small one. */
void paint_layer_effect_cache_set_budget(size_t bytes);

/** The effect cache's byte budget currently in force; for a test guard that restores it. */
size_t paint_layer_effect_cache_budget();

/** Bytes the GPU effect cache accounts for; for tests of the keying and the eviction. */
size_t paint_layer_effect_gpu_cache_bytes();

/** Number of entries the GPU effect cache holds; for tests of the keying and the eviction. */
int paint_layer_effect_gpu_cache_entry_count();

/** Override the GPU effect cache's byte budget; tests use a small one. */
void paint_layer_effect_gpu_cache_set_budget(size_t bytes);

/** The GPU effect cache's byte budget currently in force; for a test guard that restores it. */
size_t paint_layer_effect_gpu_cache_budget();

/**
 * The maps the slice \a reader reads was rendered from, for the composite cache to subscribe to:
 * the slice hash holds no pixels, so a stroke on the source reaches the cache through these.
 */
void BKE_paint_layers_anchor_point_slice_images(const Material &ma,
                                                const MaterialPaintLayer &reader,
                                                blender::Vector<Image *> &r_images);

/**
 * The maps the mask built up to the mask effect \a effect of \a row was rendered from: the base
 * mask's and every mask item before the effect's own, nested readers included. The grey the effect
 * computes holds no pixels of its own in any key, so a stroke on any of them reaches the caches
 * through these.
 */
void BKE_paint_layers_mask_effect_input_images(const Material &ma,
                                               const MaterialPaintLayer &row,
                                               const MaterialPaintLayer &effect,
                                               blender::Vector<Image *> &r_images);

/**
 * Whether the transform effect \a item (a Transform Mapping or a Mirror) moves anything: its
 * mapping is on and is not the identity, or it wraps or folds. The same test as
 * #BKE_paint_layers_mapping_remaps, without the Material the owner lookup of that one needs, so
 * the predicates below can stay Material-free.
 */
inline bool paint_layer_transform_moves(const MaterialPaintLayer &item)
{
  return BKE_paint_layers_mapping_enabled_get(item) &&
         (!BKE_paint_layers_mapping_is_identity(item) ||
          BKE_paint_layers_mapping_wrap_get(item) != MA_PAINT_LAYER_MAPPING_WRAP_REPEAT ||
          BKE_paint_layers_mapping_mirror_get(item) != 0);
}

/**
 * Whether \a layer owns the Mirror fold: it is the Mirror effect itself. The fold belongs to that
 * effect alone -- it works with every projection, so a content row's own mapping leaves the fold to
 * it -- and a stale bit an older file holds on such a row reads as off
 * (#BKE_paint_layers_mapping_mirror_enabled_get). One statement for the setters, the getters and
 * the bake hash, so a new transform kind cannot make them disagree.
 */
inline bool paint_layer_owns_mirror_fold(const MaterialPaintLayer &layer)
{
  return paint_layer_kind_transforms_input(layer) &&
         layer.kind_subtype == MA_PAINT_LAYER_FILTER_MIRROR;
}

/**
 * Whether the mask item \a item is a transform effect that moves the grey the mask has built up to
 * it. It acts in UV only: the Decal frame of a content effect walks the surface of the painted
 * object, which a mask grey computed on the canvas has no access to (see
 * #BKE_paint_layers_effect_space_supported). One that moves nothing lays nothing.
 */
inline bool paint_layer_mask_item_is_transform(const MaterialPaintLayer &item)
{
  return item.role == MA_PAINT_LAYER_ROLE_MASK_ITEM && paint_layer_kind_transforms_input(item) &&
         paint_layer_transform_moves(item);
}

/**
 * Whether the mask item \a item carries a CPU-computed effect of its own: an element the mask
 * effect cache computes a grey for, and the bake plan bakes one into a map of its own, the way it
 * bakes a reader's slice. A transform effect in the mask is one: it resamples the accumulated grey,
 * which no pointwise node of the live graph can do.
 */
inline bool paint_layer_mask_item_bakes_effect(const MaterialPaintLayer &item)
{
  return item.role == MA_PAINT_LAYER_ROLE_MASK_ITEM &&
         (paint_layer_kind_has_flag(item, PAINT_LAYER_KIND_NEEDS_BAKE) ||
          paint_layer_mask_item_is_transform(item));
}

/**
 * The map the mask effect item \a item lays when its bake stands: the grey the bake holds, read
 * like a painted item's map. Null when the item carries no CPU-computed effect, its bake is stale
 * or the grey's map is not written yet (the transitional state before the first bake). The one
 * test for the topology hash, the generator, the CPU composite and the planner, so the four cannot
 * disagree about whether the item reads a map of its own.
 */
inline Image *paint_layer_mask_effect_bake_map(const Material &ma, const MaterialPaintLayer &item)
{
  return paint_layer_mask_item_bakes_effect(item) && BKE_paint_layers_bake_is_valid(ma, item) &&
                 item.bake != nullptr ?
             item.bake->images[PAINT_MATERIAL_CHANNEL_BASE_COLOR] :
             nullptr;
}

/**
 * Whether the content correction \a effect, a correction that reads a material, lays anything in
 * \a channel: the source supplies the channel, and its transparency is a plain value or none. A
 * source whose transparency is a map (or a graph) is not laid by a correction yet, since the
 * correction has no coverage of its own to carry one; it lays nothing here, on the generator's
 * side and the CPU's alike. A plain value is no tangent normal, so it lays nothing in Normal
 * either.
 */
bool paint_layer_correction_reads_source(const Material &ma,
                                         const MaterialPaintLayer &effect,
                                         int channel);

/**
 * Whether the mask correction \a item, a mask item that reads a material, lays anything: its grey
 * is the mean of the source's Base Color (its plain value, its plain texture or the map rendered
 * from it, exactly as a painted item's map is read), and the source's transparency is a plain
 * value or none. A mask is no channel, so the material's channel set does not decide it. A source
 * whose transparency is a map (or a graph) lays nothing, on the generator's side and the CPU's
 * alike.
 */
bool paint_layer_mask_reads_source(const Material &ma, const MaterialPaintLayer &item);

/**
 * The channel of the source whose grey the mask correction \a item lays: the lowest bit of
 * #MaterialPaintLayer::mask_source_channels, Base Color while none is set or the bit names a
 * channel a grey cannot be taken from.
 */
int paint_layer_mask_source_channel(const MaterialPaintLayer &item);

/**
 * Whether the graph of \a row's source in \a channel can be copied into a group: the Principled
 * BSDF is reached through groups the wrapper can copy (#BKE_paint_layers_source_group_wrappable),
 * and the source supplies the channel as a graph (the Normal as the encoded map the chain reads).
 * The coverage is asked as the alpha channel.
 */
bool paint_layer_material_source_group_channel(const Material &ma,
                                               const MaterialPaintLayer &row,
                                               int channel);

/**
 * The uncached walk behind #BKE_paint_layers_source_reads_uv, which memoizes it with the rest of
 * the source's resolve. Only the levels the source group copies are looked at (the root tree and
 * the groups on the path to the Principled BSDF), since a group beside the path is shared, not
 * mapped.
 */
bool paint_layer_source_reads_uv_compute(const Material &source);

/**
 * Whether \a row has a channel that only a rendered map can show in Auto: it needs a render and
 * the source group does not supply it. Such a row is rendered while it is edited, after the
 * source-edit delay, since nothing live stands in for the map.
 */
bool paint_layer_material_row_needs_map(const Material &ma, const MaterialPaintLayer &row);

/**
 * Compare the shape every Material row of \a ma gives its group with the one it gave when it was
 * last seen, and mark \a ma for regeneration when a source edit changed it. Main thread, at the
 * regeneration point. \return whether anything moved.
 */
bool BKE_paint_layers_material_sources_notice(Material &ma);

/**
 * A hash of the shape the Material row \a row gives its group: which source each channel and the
 * coverage come from, and which image a live one reads. It moves when a source edit changes what
 * the generator builds (a channel turning from a value into a texture), never when only a value
 * moves.
 */
uint64_t paint_layer_material_live_signature(const Material &ma, const MaterialPaintLayer &row);

/**
 * The record of \a layer's channels array that stands for \a channel, or null when it has none.
 *
 * The participation rules built on this are shared by every reader of the description, so a row
 * cannot take part in a channel on one side and not on the other.
 */
inline const MaterialPaintLayerChannel *paint_layer_channel_find(const MaterialPaintLayer &layer,
                                                                 const int channel)
{
  for (int i = 0; i < layer.channels_num; i++) {
    if (layer.channels[i].channel == channel) {
      return &layer.channels[i];
    }
  }
  return nullptr;
}

/** Mutable counterpart of #paint_layer_channel_find. */
inline MaterialPaintLayerChannel *paint_layer_channel_find(MaterialPaintLayer &layer,
                                                           const int channel)
{
  return const_cast<MaterialPaintLayerChannel *>(
      paint_layer_channel_find(const_cast<const MaterialPaintLayer &>(layer), channel));
}

/** Whether \a layer is a row of \a ma's stack, an item of one row's mask stack or one of its
 * content corrections: the rows the channel, enabled and opacity edits may touch. Structural
 * edits (move, duplicate, source) stay on #paint_layer_in_stack.
 */
bool paint_layer_owned(const Material &ma, const MaterialPaintLayer *layer);

/**
 * Whether \a record is a live channel: not null and #MA_PAINT_LAYER_CHANNEL_ENABLED.
 *
 * #MA_PAINT_LAYER_CHANNEL_DISABLED keeps the record and its map but unlinks the channel, so the row
 * takes part nowhere while the map stays in the file; #MA_PAINT_LAYER_CHANNEL_ABSENT has no map at
 * all. Every reader of the description shares this one predicate, so a row cannot take part in a
 * channel on one side and drop out on the other.
 */
inline bool paint_layer_channel_live(const MaterialPaintLayerChannel *record)
{
  return record != nullptr && record->state == MA_PAINT_LAYER_CHANNEL_ENABLED;
}

/**
 * Whether \a record lays something down: it is live and carries a map, or a flat value with some
 * alpha. A map covers by its own alpha; a flat value only takes part when it has any, so an
 * unpainted row stays out of the generated graph exactly as it stays out of the CPU stack.
 *
 * The one place the rule is written: the generator's participation test and the CPU adapter both
 * call it, so a row cannot take part on one side and drop out on the other.
 */
inline bool paint_layer_channel_contributes(const MaterialPaintLayerChannel *record)
{
  return paint_layer_channel_live(record) && (record->image != nullptr || record->value[3] > 0.0f);
}

/* -------------------------------------------------------------------- */
/** \name Map Encoding
 *
 * What a record's map stores (#eMaterialPaintLayerMapEncoding) and the one statement of the
 * read-time conversion. The CPU composite, the generated graph and the GPU preview all ask these
 * -- none of them may spell the formulas out for itself, or the three would drift.
 *
 * The conversion runs where the map's texels enter the stack (see
 * #paint_layer_map_to_channel_value), so everything downstream -- corrections, masks, blending,
 * bake, palette -- sees channel values. Non-linear blend modes therefore happen in the channel's
 * space, on purpose: rows that read their maps differently must still blend in one space.
 * \{ */

/**
 * The scene luminance of \a rgb: the weights the RGB to BW nodes use, from the scene's own
 * coefficients (#IMB_colormanagement_get_luminance).
 */
inline float paint_layer_map_luminance(const float rgb[3])
{
  return IMB_colormanagement_get_luminance(rgb);
}

/** What the record's map stores. */
inline eMaterialPaintLayerMapEncoding paint_layer_map_encoding_get(
    const MaterialPaintLayerChannel &record)
{
  const int8_t encoding = record.map_encoding;
  if (encoding < int8_t(MA_PAINT_LAYER_MAP_ENCODING_CHANNEL) ||
      encoding > int8_t(MA_PAINT_LAYER_MAP_ENCODING_F0_GLOSSINESS_ALPHA))
  {
    /* A file from a newer build: read the map as it lies rather than guess a conversion. */
    return MA_PAINT_LAYER_MAP_ENCODING_CHANNEL;
  }
  return eMaterialPaintLayerMapEncoding(encoding);
}

/** Whether the record's Roughness map is glossiness in its RGB. */
inline bool paint_layer_map_is_glossiness(const MaterialPaintLayerChannel *record)
{
  return record != nullptr && record->image != nullptr &&
         paint_layer_map_encoding_get(*record) == MA_PAINT_LAYER_MAP_ENCODING_GLOSSINESS;
}

/** Whether the record's map carries glossiness in its alpha (the spec-gloss packing). */
inline bool paint_layer_map_glossiness_from_alpha(const MaterialPaintLayerChannel *record)
{
  return record != nullptr && record->image != nullptr &&
         paint_layer_map_encoding_get(*record) == MA_PAINT_LAYER_MAP_ENCODING_GLOSSINESS_ALPHA;
}

/** Whether the record's Specular map is the specular colour (the F0). */
inline bool paint_layer_map_specular_is_f0(const MaterialPaintLayerChannel *record)
{
  if (record == nullptr || record->image == nullptr) {
    return false;
  }
  const eMaterialPaintLayerMapEncoding encoding = paint_layer_map_encoding_get(*record);
  return encoding == MA_PAINT_LAYER_MAP_ENCODING_F0 ||
         encoding == MA_PAINT_LAYER_MAP_ENCODING_F0_GLOSSINESS_ALPHA;
}

/**
 * Whether the record's map alpha is data the channel reads (glossiness) rather than coverage.
 * The row then covers by its opacity and mask alone: a spec-gloss texel with `a = 0.2` must not
 * make the row half transparent, it makes it glossy.
 */
inline bool paint_layer_map_alpha_is_data(const MaterialPaintLayerChannel *record)
{
  if (record == nullptr || record->image == nullptr) {
    return false;
  }
  const eMaterialPaintLayerMapEncoding encoding = paint_layer_map_encoding_get(*record);
  return encoding == MA_PAINT_LAYER_MAP_ENCODING_GLOSSINESS_ALPHA ||
         encoding == MA_PAINT_LAYER_MAP_ENCODING_F0_GLOSSINESS_ALPHA;
}

/**
 * Convert one map texel into the channel's value, in place, by \a encoding. The map's RGBA comes
 * as scene-linear floats exactly as the map's readers decode it (a stored byte over 255 for a data
 * map, decoded for a colour map), and leaves as the channel's scale:
 *
 * - `GLOSSINESS`: `roughness = 1 - rgb`, the texel's own alpha kept (it stays the coverage);
 * - `GLOSSINESS_ALPHA`: `roughness = 1 - a`, the RGB carrying the value grey and the alpha one
 *   (the caller reads the coverage from `#paint_layer_map_alpha_is_data` instead);
 * - `F0`, `F0_GLOSSINESS_ALPHA`: `level = clamp(luma(rgb) / 0.08, 0, 1)` in the RGB, the alpha
 *   kept (coverage) for the former and one for the latter;
 * - `CHANNEL` and anything unknown: the texel over as it is.
 *
 * The level clamps here, on the texel, so the composite and the byte-wide bake cannot disagree.
 */
inline void paint_layer_map_to_channel_value(const eMaterialPaintLayerMapEncoding encoding,
                                             float rgba[4])
{
  switch (encoding) {
    case MA_PAINT_LAYER_MAP_ENCODING_GLOSSINESS: {
      rgba[0] = 1.0f - rgba[0];
      rgba[1] = 1.0f - rgba[1];
      rgba[2] = 1.0f - rgba[2];
      break;
    }
    case MA_PAINT_LAYER_MAP_ENCODING_GLOSSINESS_ALPHA: {
      const float roughness = 1.0f - clamp_f(rgba[3], 0.0f, 1.0f);
      rgba[0] = roughness;
      rgba[1] = roughness;
      rgba[2] = roughness;
      rgba[3] = 1.0f;
      break;
    }
    case MA_PAINT_LAYER_MAP_ENCODING_F0: {
      const float level = clamp_f(
          paint_layer_map_luminance(rgba) / SPECULAR_LEVEL_F0_FULL, 0.0f, 1.0f);
      rgba[0] = level;
      rgba[1] = level;
      rgba[2] = level;
      break;
    }
    case MA_PAINT_LAYER_MAP_ENCODING_F0_GLOSSINESS_ALPHA: {
      const float level = clamp_f(
          paint_layer_map_luminance(rgba) / SPECULAR_LEVEL_F0_FULL, 0.0f, 1.0f);
      rgba[0] = level;
      rgba[1] = level;
      rgba[2] = level;
      rgba[3] = 1.0f;
      break;
    }
    case MA_PAINT_LAYER_MAP_ENCODING_CHANNEL:
      break;
  }
}

/** The conversion of \a record's map encoding: the one form the readers of a record use. */
inline void paint_layer_map_to_channel_value(const MaterialPaintLayerChannel &record, float rgba[4])
{
  paint_layer_map_to_channel_value(paint_layer_map_encoding_get(record), rgba);
}

/** \} */

/**
 * Whether \a channel is filtered out by \a ma's global paint channel set.
 *
 * A channel absent from #Material::paint_layers_channels takes part nowhere; the record and its map
 * stay on the row, so re-adding the channel brings it back untouched. The participation helpers
 * below and the CPU adapter share this one predicate, so a row cannot take part on one side and
 * drop out on the other.
 */
inline bool paint_layer_channel_filtered(const Material &ma, const int channel)
{
  return !BKE_paint_layers_channel_in_set(ma, eMaterialPaintChannel(channel));
}

/**
 * Whether \a layer takes part in \a channel, from the row rather than the record alone.
 *
 * A Fill lays its constant whatever its channels' alpha, so a live record always takes part; every
 * other row follows #paint_layer_channel_contributes (a map, or a flat value with some alpha). A
 * channel the material's global set leaves out takes part nowhere, whatever the record says. The
 * generator's participation test and the CPU adapter both call this, so a Fill cannot take part on
 * one side and drop out on the other.
 */
inline bool paint_layer_channel_contributes(const Material &ma,
                                            const MaterialPaintLayer &layer,
                                            const MaterialPaintLayerChannel *record)
{
  if (record == nullptr || paint_layer_channel_filtered(ma, record->channel)) {
    return false;
  }
  /* The Height record a row was told to stop writing takes part nowhere, whatever its map or flat
   * value says: the row leaves the Height chain of the graph and of the CPU stack alike. */
  if (record->channel == PAINT_MATERIAL_CHANNEL_HEIGHT &&
      (layer.channel_settings[PAINT_MATERIAL_CHANNEL_HEIGHT].height_flag &
       MA_PAINT_LAYER_CHANNEL_HEIGHT_WRITE_SKIP) != 0)
  {
    return false;
  }
  if (paint_layer_kind_has_flag(layer, PAINT_LAYER_KIND_FLAT_VALUE)) {
    return paint_layer_channel_live(record);
  }
  /* A generator has no map or flat alpha: its live record is the whole condition. A tangent normal
   * is not a colour a ramp can produce, so Normal takes no part in a generator whatever the record
   * says. */
  if (paint_layer_kind_has_flag(layer, PAINT_LAYER_KIND_GENERATES)) {
    return paint_layer_channel_live(record) && record->channel != PAINT_MATERIAL_CHANNEL_NORMAL;
  }
  /* A mesh-map row's map is the material's shared atlas, never the channel record's own image. */
  if (layer.source == MA_PAINT_LAYER_SOURCE_MESH_MAP) {
    return paint_layer_channel_live(record) && paint_layer_mesh_map_image(ma, layer) != nullptr;
  }
  return paint_layer_channel_contributes(record);
}

/**
 * Whether the content correction \a effect lays anything in \a channel, in a channel the material's
 * set keeps.
 *
 * A live record with a map lays that map, whatever the correction's source. Without one a Paint
 * correction (the Image source) lays nothing however its value reads, and a Fill correction (the
 * Constant source) lays its flat colour -- except in Normal, where a flat value is not a tangent
 * normal and the Normal Combine would read it as a tilt. The one rule for the generator and the CPU
 * adapter.
 */
inline bool paint_layer_effect_lays(const Material &ma,
                                    const MaterialPaintLayer &effect,
                                    const int channel)
{
  if (paint_layer_channel_filtered(ma, channel)) {
    return false;
  }
  /* A correction that reads an Anchor Point lays the slice it names, exactly as a row does. */
  if (paint_layer_kind_reads_anchor_point(effect)) {
    return paint_layer_row_reads_anchor_point(ma, effect, channel);
  }
  /* A correction that reads a material has no records: what it lays is what its source supplies.
   */
  if (paint_layer_kind_has_flag(effect, PAINT_LAYER_KIND_READS_SOURCE)) {
    return paint_layer_correction_reads_source(ma, effect, channel);
  }
  const MaterialPaintLayerChannel *record = paint_layer_channel_find(effect, channel);
  if (!paint_layer_channel_live(record)) {
    return false;
  }
  /* A mesh-map correction reads the material's shared atlas; its record carries no image. */
  if (effect.source == MA_PAINT_LAYER_SOURCE_MESH_MAP) {
    return paint_layer_mesh_map_image(ma, effect) != nullptr;
  }
  if (paint_layer_kind_has_flag(effect, PAINT_LAYER_KIND_GENERATES)) {
    /* A generator correction produces its colour and coverage itself; Normal is not a colour. */
    return channel != PAINT_MATERIAL_CHANNEL_NORMAL;
  }
  if (record->image != nullptr) {
    return true;
  }
  return paint_layer_kind_has_flag(effect, PAINT_LAYER_KIND_FLAT_VALUE) &&
         channel != PAINT_MATERIAL_CHANNEL_NORMAL;
}

/**
 * Whether the correction \a effect is a filter: it changes the colour the row has so far instead of
 * laying a map or a flat colour over it. A filter lays no coverage, so it is deliberately not part
 * of #paint_layer_effect_lays: it never makes a row take part in a channel or keeps an empty row
 * alive.
 */
inline bool paint_layer_effect_is_filter(const MaterialPaintLayer &effect)
{
  return paint_layer_kind_has_flag(effect, PAINT_LAYER_KIND_ACTS_ON_BELOW);
}

/**
 * Whether \a effect is a Smart Filter chain (#MA_PAINT_LAYER_FILTER_CHAIN in the filter source):
 * one row standing for a definition material whose effect rows the composite unfolds.
 *
 * The subtype only names a kind inside its source -- 47 is the chain in the Filter source and an
 * unknown subtype in every other -- so both halves are read. The live graph has no chain case, which
 * is why a row carrying one is baked; this predicate is that one test, so the bake, the projection
 * fold and the input creation cannot disagree about the shape.
 */
inline bool paint_layer_effect_is_chain(const MaterialPaintLayer &effect)
{
  return effect.source == MA_PAINT_LAYER_SOURCE_FILTER &&
         effect.kind_subtype == MA_PAINT_LAYER_FILTER_CHAIN;
}

/**
 * Whether \a row can be a member of a Smart Filter chain: a pointwise colour correction, or a
 * #PAINT_LAYER_KIND_GPU_COMPUTED one the chain unfolds as an effect correction of its own.
 *
 * The test is the portability contract of a Smart Filter asset and the defensive filter of the
 * unfolding at once, so the two can never disagree about what travels: the row is an effect whose
 * source is a filter, its kind acts on the colour below it, and none of the flags price it out -- a
 * #PAINT_LAYER_KIND_NEEDS_BAKE kind reads a neighbourhood or owns its result (a Blur), so the
 * pointwise branch cannot lay it and it is refused, *unless* the kind is also
 * #PAINT_LAYER_KIND_GPU_COMPUTED (the combined preview lays an effect pass for it) or it is the
 * node-group filter shape (#paint_layer_effect_is_precomputed_result, whose answer the effect stage
 * uploads from the CPU cache): both travel as effect corrections keyed on composite markers, the
 * shape #composite_effect_append_chain lays. A #PAINT_LAYER_KIND_NEEDS_BAKE kind with neither -- a
 * kernel the preview has no pass for and no precomputed answer for (a Normal to Mask, and any kind
 * still to come) -- stays out, and the contract holds on purpose: a chain member is either pointwise
 * or has a per-member GPU answer, because the per-member effect path below *does* work for the other
 * kind on the CPU, but the GPU refusal matrix would then reject whole stacks for it, and a chain
 * that saves fine and always previews on the CPU is not a thing v3 wants to hand out. A
 * #PAINT_LAYER_KIND_TRANSFORMS_INPUT kind moves the UV instead of correcting a colour, a
 * #PAINT_LAYER_KIND_MAP_COVERAGE kind lays coverage from a map, an Anchor Point marker or reader
 * names a slice rather than a colour, and a kind that reads the row's image slot
 * (#PaintLayerKindInfo::reads_image_slot, a Channel Split) carries pixels the definition would have
 * to bring along. A nested chain (the #MA_PAINT_LAYER_FILTER_CHAIN kind itself) is excluded too:
 * this build unfolds one level, and a chain of chains is a composite plan of its own.
 *
 * Every excluded shape would still save fine as a Smart Material; only the chain refuses them. The
 * mask form of the chain (see #composite_mask_item_chain) additionally skips every CPU-computed
 * member this test lets through: a mask item has no effect stage of its own to read a result
 * texture from.
 */
inline bool paint_layer_effect_is_smart_filter_member(const MaterialPaintLayer &row)
{
  if (row.role != MA_PAINT_LAYER_ROLE_EFFECT || row.source != MA_PAINT_LAYER_SOURCE_FILTER) {
    return false;
  }
  if (paint_layer_effect_is_chain(row)) {
    return false;
  }
  if (!paint_layer_kind_has_flag(row, PAINT_LAYER_KIND_ACTS_ON_BELOW)) {
    return false;
  }
  /* The node-group filter is spelled directly rather than through
   * #paint_layer_effect_is_precomputed_result: that predicate is defined below this point, and the
   * condition here is its kind half alone -- a #PAINT_LAYER_KIND_NEEDS_BAKE row is CPU-computed by
   * definition, so subtype == MA_PAINT_LAYER_FILTER_NODE_GROUP is the whole difference. */
  if (paint_layer_kind_has_flag(row, PAINT_LAYER_KIND_NEEDS_BAKE) &&
      !paint_layer_kind_has_flag(row, PAINT_LAYER_KIND_GPU_COMPUTED) &&
      row.kind_subtype != MA_PAINT_LAYER_FILTER_NODE_GROUP)
  {
    return false;
  }
  if (paint_layer_kind_has_flag(row, PAINT_LAYER_KIND_TRANSFORMS_INPUT) ||
      paint_layer_kind_has_flag(row, PAINT_LAYER_KIND_MAP_COVERAGE) ||
      paint_layer_kind_has_flag(row, PAINT_LAYER_KIND_READS_ANCHOR_POINT) ||
      paint_layer_kind_is_anchor_point_marker(row))
  {
    return false;
  }
  const PaintLayerKindInfo *info = paint_layer_kind_of(row);
  return info != nullptr && !info->reads_image_slot;
}

/**
 * Whether the filter \a effect (a correction or an adjustment) changes the colour in \a channel.
 * The channels a filter works in are the live records of its row, the same switches a layer has:
 * the record carries no map, only the choice. A tangent normal is not a colour a per-channel
 * function may touch, so Normal is left alone whatever the record says -- except by a filter that
 * reads the encoding as numbers (#PAINT_LAYER_KIND_NORMAL_SAFE, a Normal Convert) or lays one (a
 * Height To Normal), which filters the Normal alone: on any other channel it would write a normal
 * into a colour. The one rule for the generator, the CPU adapter and the topology hash.
 */
inline bool paint_layer_effect_filters(const Material &ma,
                                       const MaterialPaintLayer &effect,
                                       const int channel)
{
  if (!(paint_layer_effect_is_filter(effect) && !paint_layer_channel_filtered(ma, channel) &&
        (channel != PAINT_MATERIAL_CHANNEL_NORMAL ||
         paint_layer_kind_has_flag(effect, PAINT_LAYER_KIND_NORMAL_SAFE)) &&
        (channel == PAINT_MATERIAL_CHANNEL_NORMAL || !paint_layer_effect_reads_height(effect)) &&
        paint_layer_channel_live(paint_layer_channel_find(effect, channel))))
  {
    return false;
  }
  /* A kind whose output stays colour-only consumes the channel it reads and never takes part in
   * it (a Normal to Mask: the Normal's encoding is what it reads, the grey is what it lays, so the
   * shared rule above already refuses the Normal channel too). Its input must exist for any
   * channel to take part: the record of the channel it reads is the input's switch, the one the
   * one-click add enables beside the output records. */
  if (paint_layer_kind_writes_only_colour_channels(effect)) {
    const int reads = paint_layer_effect_reads_channel(effect);
    return channel != reads &&
           paint_layer_channel_live(paint_layer_channel_find(effect,
                                                             eMaterialPaintChannel(reads)));
  }
  return true;
}

/**
 * The channel whose content \a effect reads as its input when it works in \a channel: its own, or
 * the one its kind's registry entry names (#PaintLayerKindInfo::reads_channel, the Height for a
 * Height To Normal, the Normal for a Normal to Mask). The one answer for the input describe and
 * the bake's canvas size, so neither can read a channel the other does not.
 */
inline int paint_layer_effect_input_channel(const MaterialPaintLayer &effect, const int channel)
{
  const int reads = paint_layer_effect_reads_channel(effect);
  if (reads >= 0) {
    /* A cross-channel kind reads the row's content in its input channel whatever output channel
     * it works on: its own record, or the slice an Anchor Point reader row lays from its source. */
    return reads;
  }
  return channel;
}

/**
 * The nearest texel of a \a src_side canvas for \a texel of a \a dst_side-wide one: each axis
 * stretched independently, the read clamped into the source. The one resample a whole canvas
 * takes when it lands whole somewhere else -- a slice into a mask effect's grey canvas, a grey
 * into a bake map -- so the callers cannot disagree about the rounding.
 */
inline int paint_layer_nearest_resample_texel(const int texel, const int dst_side, const int src_side)
{
  return min_ii(int(int64_t(texel) * src_side / dst_side), src_side - 1);
}

/**
 * Whether the correction \a effect is CPU-computed: the live graph cannot reproduce its result,
 * either because it reads a neighbourhood of the row's map (a Blur) or because its sequence is not
 * the graph's (a Noise). The effect cache computes it for the CPU composite and the bake, and a row
 * that carries one is baked for the live graph.
 */
inline bool paint_layer_effect_is_cpu_computed(const MaterialPaintLayer &effect)
{
  return paint_layer_kind_has_flag(effect, PAINT_LAYER_KIND_NEEDS_BAKE);
}

/**
 * The filter's parameters in its schema order, as the CPU composite reads them. Shared with the
 * bake's coverage culling (`paint_layers_bake_coverage.cc`), which resolves the effect's
 * #EffectReach from the pass plan the same numbers build; defined in `paint_layers_composite.cc`
 * beside the fold that fills them.
 */
void paint_layer_effect_filter_params(
    const MaterialPaintLayer &effect,
    float (&r_params)[PAINT_MATERIAL_COMPOSITE_FILTER_PARAMS_NUM]);

/**
 * The storage key of one chain-instance parameter override: the definition member's marker,
 * formatted as a UUID string, then the member schema's parameter name, joined by a colon.
 *
 * This is the contract between the three places that touch a chain's values: the dynamic
 * descriptor names its aggregate parameters by the key (so the instance's panel and the typed
 * accessors read and write it), the Smart Filter insert seeds the instance's values under it, and
 * the composite unfolding reads the overrides back with it. One formatter, so none of the three can
 * drift into a different spelling. Defined in `paint_layers_kind_dynamic.cc`, beside the builder
 * that first established the format.
 */
std::string paint_layer_chain_member_param_key(const bUUID &member_marker,
                                               const StringRefNull param_name);

/**
 * The number of descriptors the dynamic kind cache holds keyed and live (the retired ones its
 * append-only model keeps for in-flight readers aside): a test's window into a cache that is
 * otherwise `paint_layers_kind_dynamic.cc`'s own static. A freed definition must leave it where
 * it found it -- the forget hooks retire its descriptors -- or the cache would grow with every
 * material a session dropped.
 */
int paint_layer_kind_dynamic_descriptor_count();

/**
 * Whether the CPU-computed \a effect of \a row owns the map of its result: a row that no bake of its
 * own can stand in for (a Material row, whose maps are its rendered source, or an Anchor Point
 * reader, whose bake is the slice) cannot hold the effect inside its cache the way a painted row
 * does, so the effect keeps its result in a bake of its own, the way a mask effect item does. The
 * live graph lays that map over the row's content and the CPU composite reads it instead of the
 * effect cache. The one question for the hash, the planner, the graph and the composite, so they
 * cannot disagree about where such an effect's result lives.
 *
 * A projected row is left out: its source is read through the surface, which the effect's canvas
 * computation cannot reproduce, so the effect stays without a live form there.
 */
inline bool paint_layer_effect_owns_result(const Material &ma,
                                           const MaterialPaintLayer &row,
                                           const MaterialPaintLayer &effect)
{
  return effect.role == MA_PAINT_LAYER_ROLE_EFFECT && paint_layer_effect_is_cpu_computed(effect) &&
         (paint_layer_kind_has_flag(row, PAINT_LAYER_KIND_READS_SOURCE) ||
          paint_layer_kind_reads_anchor_point(row)) &&
         !BKE_paint_layers_projection_applies(ma, row);
}

/**
 * #paint_layer_effect_owns_result for a caller that holds the effect alone: the row it hangs on is
 * looked up. False for anything that is not a content correction of a stack row.
 */
inline bool paint_layer_is_owned_effect(const Material &ma, const MaterialPaintLayer &effect)
{
  if (effect.role != MA_PAINT_LAYER_ROLE_EFFECT || !paint_layer_effect_is_cpu_computed(effect)) {
    return false;
  }
  const MaterialPaintLayer *row = BKE_paint_layers_correction_owner(ma, effect);
  return row != nullptr && paint_layer_effect_owns_result(ma, *row, effect);
}

/**
 * The map the effect \a effect lays in \a channel when it owns its result and its bake stands: the
 * result the bake holds, read like a painted map. Null when the effect owns nothing, its bake is
 * stale or the channel has no map yet (the transitional state before the first bake). The one test
 * for the topology hash, the generator, the CPU composite and the planner.
 */
inline Image *paint_layer_owned_effect_bake_map(const Material &ma,
                                                const MaterialPaintLayer &effect,
                                                const int channel)
{
  if (channel < 0 || channel >= PAINT_MATERIAL_CHANNEL_NUM || effect.bake == nullptr ||
      effect.bake->images[channel] == nullptr)
  {
    return nullptr;
  }
  return (paint_layer_is_owned_effect(ma, effect) && BKE_paint_layers_bake_is_valid(ma, effect)) ?
             effect.bake->images[channel] :
             nullptr;
}

/**
 * The same question for an effect row the preview has to answer: a #PAINT_LAYER_KIND_GPU_COMPUTED kind
 * is one the gather lays an effect pass for, so it must not queue a pass the shader has no case for.
 */
inline bool paint_layer_effect_is_gpu_computed(const MaterialPaintLayer &effect)
{
  return paint_layer_kind_has_flag(effect, PAINT_LAYER_KIND_GPU_COMPUTED);
}

/**
 * The same question for a bare #eMaterialPaintLayerFilter subtype, as a composite description
 * carries it: a filter cell knows its subtype but not the row it came from.
 */
inline bool paint_layer_filter_is_cpu_computed(const int16_t filter)
{
  const PaintLayerKindInfo *info = paint_layer_kind_find(MA_PAINT_LAYER_SOURCE_FILTER, filter);
  return info != nullptr && (info->flags & PAINT_LAYER_KIND_NEEDS_BAKE) != 0;
}

/**
 * Whether the combined preview computes this CPU-computed effect itself: an effect pass lays its
 * result into the GPU effect cache and the correction pass reads that back, so the stack no longer
 * falls to the CPU. Every other #PAINT_LAYER_KIND_NEEDS_BAKE kind keeps refusing until its pass
 * exists, so a phase sets the flag on the kind instead of editing the refusal.
 */
inline bool paint_layer_filter_is_gpu_computed(const int16_t filter)
{
  const PaintLayerKindInfo *info = paint_layer_kind_find(MA_PAINT_LAYER_SOURCE_FILTER, filter);
  return info != nullptr && (info->flags & PAINT_LAYER_KIND_GPU_COMPUTED) != 0;
}

/**
 * Whether the GPU preview serves this CPU-computed kind from the CPU effect cache's buffer instead
 * of an effect pass of its own: the user's node-group filter (a #MA_PAINT_LAYER_FILTER_NODE_GROUP)
 * has no GPU branch, but its kernel runs through the shader-bake backend over the same described
 * input the effect cache renders, so the cache's buffer *is* the answer -- uploading it is parity
 * by construction, not an approximation. The effect-row form of
 * #paint_layer_filter_is_gpu_computed's question, kept beside the other two so the refusal, the
 * job walk and the kinds stay one rule.
 */
inline bool paint_layer_effect_is_precomputed_result(const MaterialPaintLayer &effect)
{
  return paint_layer_effect_is_cpu_computed(effect) &&
         effect.kind_subtype == MA_PAINT_LAYER_FILTER_NODE_GROUP;
}

/**
 * The same question for a bare filter subtype, as a correction of a description carries it: the
 * correction names the kind, not the row. One answer with the effect-row form above, so a stack is
 * never refused on one side and queued on the other.
 */
inline bool paint_layer_filter_is_precomputed_result(const int16_t filter)
{
  return paint_layer_filter_is_cpu_computed(filter) && filter == MA_PAINT_LAYER_FILTER_NODE_GROUP;
}

/**
 * Whether the node-group filter \a effect can actually answer where it sits: the shader-bake
 * backend is registered and the row still names its definition tree. The kernel leaves the buffer
 * as it came when either is missing (#paint_layer_effect_kernel_apply's no-op branch), and the GPU
 * path must refuse rather than upload that unchanged buffer as the effect's result -- the CPU
 * preview answers instead, which skips the answer the same way. The one check the GPU job and the
 * tests read, so the parity reason lives in one place.
 */
inline bool paint_layer_effect_node_group_can_compute(const MaterialPaintLayer &effect)
{
  if (effect.kind_subtype != MA_PAINT_LAYER_FILTER_NODE_GROUP) {
    return false;
  }
  const PaintLayerShaderBakeHooks *hooks = BKE_paint_layers_shader_bake_hooks_get();
  return hooks != nullptr && hooks->render != nullptr && effect.kind_tree != nullptr;
}

/**
 * Whether the transform \a effect would act in its own Decal frame: enabled, remapping and holding a
 * frame. The live graph has no form for it (it walks the surface), so the row that carries one is
 * baked for the viewport like a Blur is. It is the Material-free half of
 * #BKE_paint_layers_effect_decal_applies, which also needs the owner not to be projected: this one
 * can err only toward "not projected", and the bake then renders the effect for nothing, never
 * the other way round. Kept out of #paint_layer_effect_is_cpu_computed on purpose: the effect is no
 * #PAINT_LAYER_KIND_NEEDS_BAKE kind, so the effect cache and the graph's skip rules stay as they are.
 */
inline bool paint_layer_effect_acts_in_decal_frame(const MaterialPaintLayer &effect)
{
  return (effect.flag & MA_PAINT_LAYER_ENABLED) != 0 && paint_layer_kind_transforms_input(effect) &&
         effect.mapping.space == MA_PAINT_LAYER_MAPPING_SPACE_DECAL &&
         paint_layer_transform_moves(effect);
}

/**
 * Switch for baking a projected row that carries a CPU-computed effect per object (the effect runs
 * over the projected content, so the map depends on the object's surface), the way a Decal effect
 * is baked. The bake block on such rows is lifted in #bake_own_mapping_folds and
 * #bake_mapping_blocks; a projected row without a CPU-computed effect stays live and blocked.
 * A CPU-computed effect anywhere in a row's subtree lifts the block of the projections nested
 * under it too (#paint_layer_subtree_may_fold_into_bake).
 */
inline constexpr bool PAINT_LAYERS_BAKE_PROJECTED_EFFECT = true;

/**
 * Material-free half of #paint_layer_row_folds_into_bake: \a row holds a frame, an enabled effect
 * the live graph cannot lay (a CPU-computed kind or a chain, in its effects or its mask), and is no
 * row that keeps its effects apart (a Material row or an Anchor Point reader, see
 * #paint_layer_effect_owns_result). It can err only toward "projected", so the caller asks for a
 * surface at worst for nothing, never the other way round.
 */
inline bool paint_layer_row_may_fold_into_bake(const MaterialPaintLayer &row)
{
  if (!PAINT_LAYERS_BAKE_PROJECTED_EFFECT || row.role != MA_PAINT_LAYER_ROLE_LAYER ||
      row.projection == nullptr || paint_layer_kind_has_flag(row, PAINT_LAYER_KIND_READS_SOURCE) ||
      paint_layer_kind_reads_anchor_point(row))
  {
    return false;
  }
  for (const MaterialPaintLayer &effect : row.effects) {
    if ((effect.flag & MA_PAINT_LAYER_ENABLED) != 0 &&
        (paint_layer_effect_is_cpu_computed(effect) || paint_layer_effect_is_chain(effect)))
    {
      return true;
    }
  }
  /* A chain in the mask bakes the whole row (#paint_layer_row_bakes_content), so a projected row
   * carrying one needs the surface for that bake as well. */
  for (const MaterialPaintLayer &item : row.mask_stack) {
    if ((item.flag & MA_PAINT_LAYER_ENABLED) != 0 && paint_layer_effect_is_chain(item)) {
      return true;
    }
  }
  return false;
}

/**
 * Whether the projection of \a row is folded into its bake: a projected row with a CPU-computed
 * effect, whose map is rendered per object. The one question for the bake hash, the surface need,
 * the heavy test and the planner, so they cannot disagree.
 */
inline bool paint_layer_row_folds_into_bake(const Material &ma, const MaterialPaintLayer &row)
{
  return paint_layer_row_may_fold_into_bake(row) && BKE_paint_layers_projection_applies(ma, row);
}

/**
 * Whether \a row carries a CPU-computed effect anywhere in its content corrections. The mask and
 * the children come with the row's bake either way (such a kind only ever corrects a row's colour,
 * so it cannot be a mask item), and it is the row itself that has to be baked for the live graph to
 * stop building it as nodes.
 */
inline bool paint_layer_row_needs_bake(const MaterialPaintLayer &row)
{
  /* A node-group source row has no live graph answer of its own: the bake map is what the graph
   * lays, so the row asks for the bake the way a CPU-computed effect does. Only a row of the
   * stack reads its own kind here; an effect of the same kind is laid from the row bake that
   * carrying it already asks for. */
  if (row.role == MA_PAINT_LAYER_ROLE_LAYER &&
      paint_layer_kind_has_flag(row, PAINT_LAYER_KIND_NEEDS_BAKE))
  {
    return true;
  }
  for (const MaterialPaintLayer &effect : row.effects) {
    /* A chain has no live graph case either: its members are the corrections, and the graph builds
     * them from the definition at composite time, not from the row. Without the bake the viewport
     * would silently lay the row without the chain. */
    if (paint_layer_effect_is_cpu_computed(effect) ||
        paint_layer_effect_acts_in_decal_frame(effect) ||
        paint_layer_effect_is_chain(effect))
    {
      return true;
    }
  }
  /* A chain as a mask item unfolds into pointwise mask filters the composite describes, but the
   * live graph builds mask filters from its own cases and has no chain case: the row's bake is
   * what the graph lays, and the bake folds the mask whole. */
  for (const MaterialPaintLayer &item : row.mask_stack) {
    if (paint_layer_effect_is_chain(item)) {
      return true;
    }
  }
  return false;
}

/**
 * Whether \a row's bake holds its *content* alone: the colour of the row after its effects (and of
 * its children, when it is a folder), while its mask, its opacity and its blend stay live over the
 * substituted map. The effect is computed before the mask is laid (see
 * #BKE_paint_layers_effect_input_describe), so nothing of the bake depends on the mask: an edit of the
 * mask, of the opacity or of the visibility must neither move the bake's hash nor subscribe the
 * bake to those maps. Every other row's bake is the whole row as it looks, mask included.
 *
 * The one question every layer of the answer asks -- the hash, the subscription, the render, the
 * substitution and the graph -- so the four cannot disagree about what such a cache holds. Only a
 * row that is baked for its own sake counts: a child of another row's bake is rendered with its
 * mask inside, because the parent's cache is a picture of the stack as it looks.
 *
 * A row whose mask holds a Smart Filter chain is the one exception: the live graph has no chain
 * case, so the mask cannot stay live over a content-only map -- the bake holds the whole row.
 */
inline bool paint_layer_row_bakes_content(const MaterialPaintLayer &row)
{
  /* A chain in the row's mask has no live graph case (#paint_layer_row_needs_bake): the mask it
   * unfolds can only come from the bake, so the bake holds the whole row instead of its content
   * alone. A content bake would leave the live mask output building a chain it cannot express. */
  for (const MaterialPaintLayer &item : row.mask_stack) {
    if (paint_layer_effect_is_chain(item)) {
      return false;
    }
  }
  return paint_layer_row_needs_bake(row);
}

/**
 * The scope a bake of \a row is rendered at, with the baking context folded in: a row baked for
 * its own sake takes #paint_layer_row_bakes_content's answer, while a child of another row's bake
 * is rendered with its mask inside, being part of the picture that cache holds. Every question
 * about what a bake holds goes through this one wrapper, so a caller cannot forget the child half
 * of the answer.
 */
inline PaintLayerBakeScope paint_layer_bake_scope(const MaterialPaintLayer &row,
                                                  const bool is_child)
{
  if (is_child) {
    return PaintLayerBakeScope::Child;
  }
  return paint_layer_row_bakes_content(row) ? PaintLayerBakeScope::ContentOnly :
                                              PaintLayerBakeScope::WholeRow;
}

/**
 * Whether \a row or a row under it (its children) carries an enabled effect the live graph cannot
 * lay -- a CPU-computed effect or a Smart Filter chain, in its effects or its mask: the one reason a
 * bake folds the projections of nested rows (see #paint_layer_subtree_may_fold_into_bake). A
 * projected stack with no such effect keeps its live graph, so the Auto bake does not start for
 * stacks that never had one. A row that keeps its effects apart (a Material row, an Anchor Point
 * reader) bakes them on their own, outside this subtree's picture.
 */
inline bool paint_layer_subtree_has_cpu_effect(const MaterialPaintLayer &row)
{
  if (paint_layer_kind_has_flag(row, PAINT_LAYER_KIND_READS_SOURCE) ||
      paint_layer_kind_reads_anchor_point(row))
  {
    return false;
  }
  for (const MaterialPaintLayer &effect : row.effects) {
    if ((effect.flag & MA_PAINT_LAYER_ENABLED) != 0 &&
        (paint_layer_effect_is_cpu_computed(effect) || paint_layer_effect_is_chain(effect)))
    {
      return true;
    }
  }
  for (const MaterialPaintLayer &item : row.mask_stack) {
    if ((item.flag & MA_PAINT_LAYER_ENABLED) != 0 && paint_layer_effect_is_chain(item)) {
      return true;
    }
  }
  for (const MaterialPaintLayer &child : row.children) {
    if (paint_layer_subtree_has_cpu_effect(child)) {
      return true;
    }
  }
  return false;
}

/**
 * Material-free half of "the frame of \a node is read in a bake": \a node holds a frame in a space
 * other than UV. It can err only toward "projected" (the payload may not support it), which asks for
 * a surface at worst for nothing. A transform effect's Decal frame is its own business
 * (#paint_layer_effect_acts_in_decal_frame).
 */
inline bool paint_layer_node_holds_frame(const MaterialPaintLayer &node)
{
  return node.projection != nullptr && node.mapping.space != MA_PAINT_LAYER_MAPPING_SPACE_UV &&
         !paint_layer_kind_transforms_input(node) &&
         !paint_layer_kind_has_flag(node, PAINT_LAYER_KIND_READS_SOURCE) &&
         !paint_layer_kind_reads_anchor_point(node);
}

/**
 * Whether \a node or anything a bake of it renders holds a frame: its corrections, its mask items
 * and its children. The own mask of a content bake (#PaintLayerBakeScope::ContentOnly) is laid live
 * over the map, so a frame there needs no surface, exactly as it does not block the bake
 * (#BKE_paint_layers_bake_blocked); a nested row's mask is inside the picture and counts.
 */
inline bool paint_layer_subtree_holds_frame(const MaterialPaintLayer &node, const bool is_child)
{
  if (paint_layer_node_holds_frame(node)) {
    return true;
  }
  for (const MaterialPaintLayer &effect : node.effects) {
    if (paint_layer_subtree_holds_frame(effect, true)) {
      return true;
    }
  }
  if (paint_layer_bake_scope(node, is_child) != PaintLayerBakeScope::ContentOnly) {
    for (const MaterialPaintLayer &item : node.mask_stack) {
      if (paint_layer_subtree_holds_frame(item, true)) {
        return true;
      }
    }
  }
  for (const MaterialPaintLayer &child : node.children) {
    if (paint_layer_subtree_holds_frame(child, true)) {
      return true;
    }
  }
  return false;
}

/**
 * Material-free: the bake of \a row folds projections into its maps, so it is rendered per object.
 * That is the row of #paint_layer_row_may_fold_into_bake, or one whose subtree has a CPU-computed
 * effect and a frame anywhere in what the bake renders (a child, a nested correction, a mask item
 * of a child, a Text Decal): the effect then runs over what the object's surface projects, however
 * deep the frame sits. Like its single-row half it can err only toward "projected".
 */
inline bool paint_layer_subtree_may_fold_into_bake(const MaterialPaintLayer &row)
{
  if (!PAINT_LAYERS_BAKE_PROJECTED_EFFECT) {
    return false;
  }
  if (paint_layer_row_may_fold_into_bake(row)) {
    return true;
  }
  return paint_layer_subtree_has_cpu_effect(row) && paint_layer_subtree_holds_frame(row, false);
}

/**
 * Whether the projection of \a node is folded into the bake of the row it is rendered in.
 * \a cpu_in_subtree is #paint_layer_subtree_has_cpu_effect of that bake's own row: a nested node
 * has no CPU effect of its own to ask. The one question for the bake hash, the block, the surface
 * need and the identity, so they cannot disagree.
 */
inline bool paint_layer_node_folds_into_bake(const Material &ma,
                                             const MaterialPaintLayer &node,
                                             const bool cpu_in_subtree)
{
  if (paint_layer_row_folds_into_bake(ma, node)) {
    return true;
  }
  return PAINT_LAYERS_BAKE_PROJECTED_EFFECT && cpu_in_subtree &&
         paint_layer_node_holds_frame(node) && BKE_paint_layers_projection_applies(ma, node);
}

/**
 * The value of a row's opacity input: the row's visibility alone when its group was built from a
 * bake of the whole row (the bake already holds the opacity), the full effective opacity otherwise
 * -- a live row's, or a content bake's over which the opacity is laid live. Shared by the input
 * creation and the value sync, so the two cannot drift apart.
 */
inline float paint_layer_row_opacity_input_value(const MaterialPaintLayer &layer,
                                                 const int channel,
                                                 const float scale,
                                                 const bool visibility_only)
{
  return (visibility_only ?
              ((layer.flag & MA_PAINT_LAYER_ENABLED) != 0 ? 1.0f : 0.0f) :
              BKE_paint_layers_channel_opacity_effective(layer, channel)) *
         scale;
}

/**
 * Whether \a row is an adjustment: a filter that is a row of the stack and works on the stack below
 * it, with the row's own opacity, blend and mask, instead of on a row's colour.
 */
inline bool paint_layer_row_is_adjustment(const MaterialPaintLayer &row)
{
  return paint_layer_effect_is_filter(row) && row.role == MA_PAINT_LAYER_ROLE_LAYER;
}

/** Whether the adjustment \a row changes the stack in \a channel; the rule of a filter. */
inline bool paint_layer_adjustment_acts(const Material &ma,
                                        const MaterialPaintLayer &row,
                                        const int channel)
{
  return paint_layer_row_is_adjustment(row) && paint_layer_effect_filters(ma, row, channel);
}

/** The name a correction goes by in generated sockets when it has none of its own. */
inline const char *paint_layer_effect_label(const MaterialPaintLayer &effect)
{
  if (effect.name[0] != '\0') {
    return effect.name;
  }
  if (effect.source == MA_PAINT_LAYER_SOURCE_MATERIAL) {
    return "Material Correction";
  }
  return effect.source == MA_PAINT_LAYER_SOURCE_CONSTANT ? "Correction Fill" : "Correction Paint";
}

/** Whether any content correction of \a layer lays a map in \a channel. */
inline bool paint_layer_effects_lay(const Material &ma,
                                    const MaterialPaintLayer &layer,
                                    const int channel)
{
  for (const MaterialPaintLayer &effect : layer.effects) {
    if (paint_layer_effect_lays(ma, effect, channel)) {
      return true;
    }
    /* A filter lays no coverage, except a kind that reads a slot image and lays a layer of its own
     * (a Channel Split): its map comes from the image, so it keeps an unpainted row alive. */
    const PaintLayerKindInfo *kind = paint_layer_kind_of(effect);
    if (kind != nullptr && kind->reads_image_slot &&
        (kind->flags & PAINT_LAYER_KIND_RESULT_HAS_ALPHA) != 0 && effect.effect_image != nullptr &&
        paint_layer_effect_filters(ma, effect, channel))
    {
      return true;
    }
    /* The same for a kind whose input is another channel of the row (a Normal to Mask): its grey
     * comes from the channel it reads, so it keeps the row alive in an output channel the row has
     * no content in -- a Fill with only a Normal texture still gets a Height or an Ambient
     * Occlusion out of it. The input has to exist, or the effect would read nothing. */
    const int reads = paint_layer_effect_reads_channel(effect);
    if (reads >= 0 && channel != reads && paint_layer_kind_writes_only_colour_channels(effect) &&
        (kind->flags & PAINT_LAYER_KIND_RESULT_HAS_ALPHA) != 0 &&
        (paint_layer_channel_contributes(ma, layer, paint_layer_channel_find(layer, reads)) ||
         paint_layer_row_reads_source(ma, layer, reads) ||
         paint_layer_row_reads_anchor_point(ma, layer, reads)) &&
        paint_layer_effect_filters(ma, effect, channel))
    {
      return true;
    }
  }
  return false;
}

/**
 * Whether a Height To Normal of \a layer lays a normal in \a channel out of the Height the row lays:
 * the one cross-channel effect, so the row has to take part in the Normal channel without a Normal
 * record of its own (a Fill with a Height texture only). The effect works in Normal alone and needs a
 * Height the row contributes, or it would read nothing. The row keeps its own opacity, mask and
 * blend there; its coverage is whole, as a Fill's is.
 */
inline bool paint_layer_effects_derive(const Material &ma,
                                       const MaterialPaintLayer &layer,
                                       const int channel)
{
  if (channel != PAINT_MATERIAL_CHANNEL_NORMAL ||
      !paint_layer_channel_contributes(
          ma, layer, paint_layer_channel_find(layer, PAINT_MATERIAL_CHANNEL_HEIGHT)))
  {
    return false;
  }
  for (const MaterialPaintLayer &effect : layer.effects) {
    if (paint_layer_effect_reads_height(effect) && paint_layer_effect_filters(ma, effect, channel)) {
      return true;
    }
  }
  return false;
}

/**
 * Whether a leaf row takes part in \a channel: through its own record, or only through the
 * corrections laid over it (an unpainted Paint row kept alive for them, #paint_layer_row_empty_base).
 * The generator's participation test and the CPU adapter both call this one predicate.
 */
inline bool paint_layer_row_participates(const Material &ma,
                                         const MaterialPaintLayer &layer,
                                         const int channel)
{
  /* A node-group source reads its definition, not records and not a material: it participates
   * when the definition is assigned, whatever the bake has rendered yet -- the describe that
   * follows answers for the bake's presence. A per-channel source takes part in the channels its
   * tree names alone; the one-answer contract (`Result`-only) participates everywhere. */
  if (layer.source == MA_PAINT_LAYER_SOURCE_NODE_GROUP && layer.kind_tree != nullptr &&
      (layer.flag & MA_PAINT_LAYER_ENABLED) != 0)
  {
    bool per_channel[PAINT_MATERIAL_CHANNEL_NUM];
    if (!BKE_paint_layers_node_group_source_channels(
            layer.kind_tree, MutableSpan<bool>(per_channel, PAINT_MATERIAL_CHANNEL_NUM)) ||
        (channel >= 0 && channel < PAINT_MATERIAL_CHANNEL_NUM && per_channel[channel]))
    {
      return true;
    }
  }
  return paint_layer_channel_contributes(ma, layer, paint_layer_channel_find(layer, channel)) ||
         paint_layer_effects_lay(ma, layer, channel) ||
         paint_layer_effects_derive(ma, layer, channel) ||
         paint_layer_adjustment_acts(ma, layer, channel) ||
         paint_layer_row_reads_source(ma, layer, channel) ||
         paint_layer_row_reads_anchor_point(ma, layer, channel);
}

/**
 * Whether a row is only there for its corrections in \a channel: it carries no map and no flat
 * value with alpha (or its record is switched off), so on its own it would cover nothing. Its
 * coverage then starts at zero and the corrections bring it in, instead of the row filling the
 * channel with its empty (black) constant.
 */
inline bool paint_layer_row_empty_base(const Material &ma,
                                       const MaterialPaintLayer &layer,
                                       const int channel)
{
  return !paint_layer_channel_contributes(ma, layer, paint_layer_channel_find(layer, channel)) &&
         !paint_layer_row_reads_source(ma, layer, channel) &&
         !paint_layer_row_reads_anchor_point(ma, layer, channel) &&
         paint_layer_effects_lay(ma, layer, channel);
}

/**
 * Whether \a item is a Fill that is not the row's base mask: a Fill correction when it is a mask
 * item. The base mask carries the same flat-value kind, which is what this tells apart. A Fill row
 * (not a mask item) also answers true; callers that mean mask items check the role first.
 *
 * A Fill correction lays the texture it was given, or its constant grey: it has no map of its own
 * for a stroke to write into. The target resolver refuses it in Mask mode, and the mapping rules
 * treat it like any other Fill -- mapped before it carries a map -- while the base mask takes the
 * Mask-mode stroke but no mapping.
 */
inline bool paint_layer_mask_item_is_fill_correction(const MaterialPaintLayer &item)
{
  return paint_layer_kind_has_flag(item, PAINT_LAYER_KIND_FLAT_VALUE) &&
         (item.flag & MA_PAINT_LAYER_MASK_BASE) == 0;
}

/**
 * Whether the mask item \a item lays coverage over its row's factor.
 *
 * The base mask always does: its Base Color record is a coverage of its own, a constant until a
 * stroke gives it a map. A mask correction over it lays its live record's map, or its flat grey when
 * it is a Fill; a Paint mask correction with no map yet lays nothing, so a fresh one changes no
 * pixel. The generator, the CPU adapter and the topology hash all ask this one rule.
 */
inline bool paint_layer_mask_item_lays(const MaterialPaintLayer &item)
{
  if ((item.flag & MA_PAINT_LAYER_MASK_BASE) != 0) {
    return true;
  }
  /* A map-coverage operator takes part whenever its element is enabled, even with no map: the
   * missing map samples as `match = 0` rather than dropping the operator out (that would be a
   * pass-through, the opposite of the operator's restriction). See #paint_layer_map_coverage_has_map. */
  if (paint_layer_kind_is_map_coverage(item)) {
    return true;
  }
  /* A filter item changes the coverage built so far: it has no map or grey of its own and so no
   * record, and what it changes is the opacity's business. */
  if (paint_layer_effect_is_filter(item)) {
    return true;
  }
  /* A transform item owns no record either: it lays the moved grey it computes. */
  if (paint_layer_mask_item_is_transform(item)) {
    return true;
  }
  const MaterialPaintLayerChannel *record = paint_layer_channel_find(
      item, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  /* A mesh-map mask item reads the material's atlas; its record carries no image. */
  if (item.source == MA_PAINT_LAYER_SOURCE_MESH_MAP) {
    return paint_layer_channel_live(record);
  }
  return paint_layer_channel_live(record) &&
         (record->image != nullptr || paint_layer_kind_has_flag(item, PAINT_LAYER_KIND_FLAT_VALUE) ||
          paint_layer_kind_has_flag(item, PAINT_LAYER_KIND_GENERATES));
}

/**
 * Whether the generating \a row lays anything.
 *
 * A mesh-map generator (the Curvature and its kind) reads the material's baked atlas, so it lays
 * only once that bake stands; every other generator (the Gradient and the patterns of the
 * coordinates) builds its factor from nodes alone and lays always. The one place the rule is
 * written: the graph's emission, the CPU describe, the mask walk and the topology hash all ask
 * this, so a row without its bake cannot lay on one side and stay out on the other. A missing
 * secondary atlas is not asked here: it weighs best-effort, it never refuses the row.
 */
inline bool paint_layer_generator_lays(const Material &ma, const MaterialPaintLayer &row)
{
  if (!paint_layer_kind_has_flag(row, PAINT_LAYER_KIND_GENERATES)) {
    return false;
  }
  const int8_t atlas_type = paint_layer_generator_mesh_map_atlas_type(
      paint_layer_generator_kind_of(row));
  if (atlas_type < 0) {
    return true;
  }
  /* An atlas lives in the stack's UV space: the kind's schema offers UV alone, so a row a file
   * carries with another space is corrupted data. It refuses the same way on the CPU describe, the
   * graph's emission and the mask walk, which all ask this rule, rather than sampling the atlas by
   * an Object or Generated coordinate on both sides. */
  if (paint_layer_generator_space_of(row) != MA_PAINT_LAYER_GRADIENT_SPACE_UV) {
    return false;
  }
  const MaterialMeshMapSlot *slot = BKE_mesh_maps_slot_find(ma, atlas_type);
  return slot != nullptr && slot->image != nullptr;
}

/**
 * As above, asked of a material: an item that reads a material has no record, so what it lays is
 * decided from its source (#paint_layer_mask_reads_source). The generator, the CPU adapter and the
 * topology hash ask this one.
 */
inline bool paint_layer_mask_item_lays(const Material &ma, const MaterialPaintLayer &item)
{
  /* A CPU-computed kind that reads an Anchor Point (a Normal to Mask) lays a grey it computes
   * from the slice, not the slice itself: its input is the input channel of the slice its Anchor
   * Point references, and what it lays is what the kernel makes of it -- the answer the mask
   * effect cache and the bake give. It carries the reader flag for the source picker and the
   * slice subscriptions, so it stands ahead of the reader branch, which would otherwise hand it
   * to #paint_layer_row_reads_anchor_point, the rule for elements that lay the raw slice. */
  if (paint_layer_kind_reads_anchor_point(item) && paint_layer_mask_item_bakes_effect(item)) {
    const PaintLayerAnchorPointRef ref = paint_layer_anchor_point_resolve(ma, item);
    return ref.issue == PaintLayerAnchorPointIssue::None &&
           ref.target == PaintLayerAnchorPointTarget::Content;
  }
  if (paint_layer_kind_reads_anchor_point(item)) {
    return paint_layer_row_reads_anchor_point(
        ma, item, paint_layer_anchor_point_mask_read_channel(ma, item));
  }
  if (paint_layer_kind_has_flag(item, PAINT_LAYER_KIND_READS_SOURCE)) {
    return paint_layer_mask_reads_source(ma, item);
  }
  if (paint_layer_kind_has_flag(item, PAINT_LAYER_KIND_GENERATES)) {
    /* A mesh-map generator in the mask lays only once its bake stands, exactly as it does as a row:
     * answering the kind flag alone would build an item whose emission is empty, which used to
     * discard the whole mask. */
    return paint_layer_generator_lays(ma, item);
  }
  return paint_layer_mask_item_lays(item);
}

/** The Base Color record a map-coverage operator \a item samples, or null when it has none. */
inline const MaterialPaintLayerChannel *paint_layer_map_coverage_record(
    const MaterialPaintLayer &item)
{
  return paint_layer_channel_find(item, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
}

/**
 * Whether the map-coverage operator \a item has a map to sample.
 *
 * A record the user switched off (#MA_PAINT_LAYER_CHANNEL_DISABLED) counts as no map, exactly like
 * an absent one: the kind has no user channel switch, so `DISABLED` is the only way a saved file or
 * an edit expresses "the map is gone", and both must read as `match = 0` rather than as an error.
 * The operator takes part either way (see #paint_layer_mask_item_lays); this only decides whether it
 * matches anything.
 */
inline bool paint_layer_map_coverage_has_map(const MaterialPaintLayer &item)
{
  const MaterialPaintLayerChannel *record = paint_layer_map_coverage_record(item);
  return paint_layer_channel_live(record) && record->image != nullptr;
}

/** How many Color ID colours \a item carries; zero for every other kind. */
inline int paint_layer_id_color_count(const MaterialPaintLayer &item)
{
  return item.id_colors.count();
}

/**
 * The constant coverage a mask item's Base Color \a record carries: the mean of its RGB, clamped.
 * The CPU composite and the generator's value input read the one number, so the two cannot
 * disagree about what a constant mask hides.
 */
inline float paint_layer_mask_constant(const MaterialPaintLayerChannel &record)
{
  const float mean = (record.value[0] + record.value[1] + record.value[2]) / 3.0f;
  return clamp_f(mean, 0.0f, 1.0f);
}

/**
 * Whether the mask item \a item reads its coverage as `1 - C`, its map's grey or its flat grey
 * alike, the base mask included. The generator, the CPU adapter and the topology hash all ask this
 * one rule.
 */
inline bool paint_layer_mask_item_inverted(const MaterialPaintLayer &item)
{
  const MaterialPaintLayerChannel *record = paint_layer_channel_find(
      item, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  return record != nullptr && (record->flag & MA_PAINT_LAYER_CHANNEL_INVERT) != 0;
}

/**
 * Whether the map-coverage item \a item outputs its match scaled by its constant value instead of
 * the plain White/Black result. The value itself is the record's grey, the standard gradient value.
 */
inline bool paint_layer_mask_item_gradient(const MaterialPaintLayer &item)
{
  return (item.flag & MA_PAINT_LAYER_MASK_ITEM_GRADIENT) != 0;
}

/** Whether the Color ID item compares each colour with its own tolerance. */
inline bool paint_layer_mask_item_color_id_advanced(const MaterialPaintLayer &item)
{
  return (item.flag & MA_PAINT_LAYER_MASK_ITEM_COLOR_ID_ADVANCED) != 0;
}

/** Whether the output map carries its coverage in the alpha channel. */
inline bool paint_layer_mask_item_alpha_background(const MaterialPaintLayer &item)
{
  return (item.flag & MA_PAINT_LAYER_MASK_ITEM_ALPHA_BACKGROUND) != 0;
}

/**
 * The engine blend code a description blend stands for: a `MA_RAMP_*` code for every mode a Mix
 * node expresses, and a #MA_PAINT_BLEND_* code for the six it does not.
 *
 * The one table the generator, the ".PBR Blend" group's `Mode` input and the CPU's
 * #BKE_paint_blend_apply all read, so a blend cannot mean two different things.
 * #MA_PAINT_LAYER_BLEND_NORMAL_COMBINE is not a Mix mode and has no ramp code; it answers
 * #MA_RAMP_BLEND, and the Normal channel never reaches this with it.
 *
 * NOTE: an extended code is not a valid `NodeShaderMix::blend_type`. A caller wiring a plain Mix
 * node has to route the mode through the blend group instead, or refuse it;
 * #BKE_paint_layers_blend_is_extended is the test.
 */
int BKE_paint_layers_blend_to_ramp(eMaterialPaintLayerBlend blend);

/** Whether \a blend names one of the modes a Mix node cannot express. */
bool BKE_paint_layers_blend_is_extended(eMaterialPaintLayerBlend blend);

/**
 * The code-level twin of #BKE_paint_layers_blend_is_extended: whether \a ramp_blend (the output of
 * #BKE_paint_layers_blend_to_ramp) is one of the extended #eMaterialPaintBlend codes a plain Mix
 * node cannot hold. Every "is this mode past the Mix node's range" test goes through here, so the
 * boundary lives in one place.
 */
bool paint_blend_code_is_extended(int ramp_blend);

namespace bke::paint_layers {

/**
 * Whether the author graph's feed for \a channel is adopted into a `Source <channel>` input of the
 * generated tree. Normal and Height never are: their author Normal Map and Bump chain stays on the
 * Principled, and adopting it under the stack would apply its tangent transform a second time --
 * the stack wires its own response chain beside it instead. The one statement of the rule, so the
 * wired channels, the root's interface, the wiring step and the cache readers cannot drift apart
 * on it.
 */
bool source_channel_adoptable(int channel);

/**
 * How much of a row's blend mode is graph shape rather than a node property: the Normal channel's
 * Replace (a different node) and, for a folder, whether it still inlines. Everything else is the
 * `blend_type` of an existing Mix node, kept current by the generator's blend sync.
 */
uint64_t paint_layer_blend_shape(const MaterialPaintLayer &layer);

/**
 * Whether \a layer's \a channel would build a blend node at all in the generator: the Normal
 * channel combines normals instead, an inlined folder's own blend has nowhere to live, and a
 * channel the row does not take part in builds nothing. Runtime blend-tier records are only kept
 * for eligible channels, so the topology hash and the timer never react to a blend that cannot
 * change a node.
 */
bool paint_layer_blend_dynamic_eligible(const Material &ma,
                                        const MaterialPaintLayer &layer,
                                        int channel);

/**
 * A socket of a shared blend group instance by its fixed interface identifier, or by its public
 * name when the interface was authored differently.
 *
 * #bke::node_find_socket matches identifiers, not display names, and the group's identifiers
 * (`Socket_N`) are not its names (`Factor`, `A`, `B`, `Mode`, `Result`). The generator and the
 * blend sync both need the same rule, so it lives here once.
 */
bNodeSocket *paint_layers_blend_group_socket(bNode &instance,
                                             const char *name,
                                             const char *identifier);

/** The bit mask of \a layer's eligible channels currently in the runtime blend tier. */
uint64_t paint_layer_blend_dynamic_mask(const Material &ma, const MaterialPaintLayer &layer);

/** Whether any row, folder or correction of \a ma is currently in the runtime blend tier. */
bool paint_layers_blend_any_dynamic(const Material &ma);

/**
 * Runtime blend-tier state, keyed by the material's session uid and the row's marker. A record
 * means "this channel is being scrubbed": its blend is built with the shared dynamic group, and
 * the record is dropped once its deadline passes. Nothing here is saved to a file.
 */
bool paint_layers_blend_tier_is_dynamic(const Material &ma, const bUUID marker, int channel);
void paint_layers_blend_tier_note(const Material &ma, const bUUID marker, int channel);
void paint_layers_blend_tier_forget(const Material &ma, const bUUID marker, int channel);
void paint_layers_blend_tier_forget_row(const Material &ma, const bUUID marker);
/**
 * Drop records of \a ma whose row or channel no longer builds a blend node. Structural edits other
 * than the blend setters (a folder gaining a mask, a row deleted) can make a channel ineligible; the
 * regeneration point calls this so a stale record cannot pull the channel back into the tier.
 */
void paint_layers_blend_tier_prune(Material &ma);

}  // namespace bke::paint_layers

/**
 * Create a paint-layer map of \a size with the stack's one convention: a straight-alpha byte
 * buffer, 32 planes, the given colour filled in, Non-Color data when \a is_color is false. The
 * channel edit that attaches it is the caller's, so a map for a Text Decal row -- whose size is
 * the payload's, not the material's map size -- is made by the same maker a stroke target uses.
 */
Image *paint_layers_map_create(Main &bmain,
                               const char *name,
                               const int size,
                               const bool is_color,
                               const float rgba[4],
                               const bool tiled = false,
                               const bool is_float = false);

/* -------------------------------------------------------------------- */
/** \name Row bake
 *
 * What the bake (`paint_layers_bake.cc`) shares with the code that reads the description. A baked
 * row is one decision, #paint_layer_row_substituted, which the generator and the CPU composite both
 * ask, so a row cannot be a cache on one side and live on the other.
 * \{ */

/** The cap on the nodes an AUTO row may cost live; a row that would add more is baked. */
constexpr int PAINT_LAYERS_AUTO_BAKE_NODES = 36;

/**
 * What a row that is not due does with the bake it carries, decided by #bake_row_is_due and
 * carried out by the planner, which is the only caller that may free (it holds the #Main).
 */
enum class BakeRowRelease : int8_t {
  /** The bake is the row's own and stays. */
  Keep = 0,
  /**
   * The maps are stale beyond substitution (the row reads per-object geometry now): they go, but
   * the record stays -- it keeps the mode the user chose and the size the bake used.
   */
  ReleaseMaps,
  /** The whole structure goes; only #BakeMaterialRuntime remembers the size. */
  FreeStructure,
};

struct PaintLayersBakeView;

/**
 * Whether \a layer is a row the planner has to bake now: a candidate, not switched off or hidden,
 * not the row being edited, with no valid bake, and -- for AUTO -- heavy enough and, for a folder,
 * nested deep enough to be worth a cache. \a view is the view an Object or Generated row is baked
 * for (an issue of NO_CONTEXT when the caller has no scene). \a r_release carries a bake the rules no longer want
 * (#BakeRowRelease).
 */
bool bake_row_is_due(const Material &ma,
                     const MaterialPaintLayer &layer,
                     const PaintLayersBakeView &view,
                     BakeRowRelease &r_release);

/**
 * Whether the Anchor Point Reader \a reader takes its slice from the bake in its mode right now:
 * Never stays live, Always bakes, and Auto bakes only over the live limits or with an object mask
 * in the slice (which Auto keeps live, so the mask follows each object).
 */
bool paint_layer_anchor_point_reader_baked(const Material &ma,
                                           const MaterialPaintLayer &reader);

/** What a child whose valid bake stands in costs its parent's weight: one map, like one channel. */
constexpr int PAINT_LAYERS_BAKED_CHILD_WEIGHT = 6;

/**
 * Whether the bake of \a layer stands in for the row right now: it is a Layer row (never a filter
 * or a Pass Through folder), its mode is not Never, nothing inside it keeps it live (a mapping, an
 * object mask) and the stored bake is valid (#BKE_paint_layers_bake_is_valid). The one test for the
 * generator, the CPU composite and the topology hash.
 *
 * What the cache stands in for is a second question, answered by #paint_layer_row_bakes_content: a
 * row that carries a CPU-computed effect is substituted by its content, with its mask and its
 * opacity live over the map, while every other row is substituted whole.
 */
bool paint_layer_row_substituted(const Material &ma, const MaterialPaintLayer &layer);

/**
 * Whether \a layer is substituted and its bake holds a map for \a channel: the row then takes part
 * in the channel through that map and nothing else. \a r_color receives the colour map.
 */
bool paint_layer_row_baked_channel(const Material &ma,
                                   const MaterialPaintLayer &layer,
                                   int channel,
                                   Image **r_color);

/**
 * Whether the bake read back in \a channel keeps, in its colour map's alpha, the content alpha the
 * live row laid, so whoever reads the bake covers by it again.
 *
 * The bake folds the content alpha out of the coverage it stores (#bake_common_from_channel
 * recovers the common factor as `coverage / content alpha`), so the coverage map no longer carries
 * it and the reader multiplies the colour map's alpha back: a folder's bake holds its subtree's
 * composite, a generator lays no map and keeps its emission's alpha (a Gradient's ramp) in the
 * colour map alone, and a painted row keeps its map's own alpha. A flat constant laid none and
 * covers by the shared coverage alone, as it does live.
 *
 * The alpha-is-data encodings need no term: the encoding is only ever set on a row that owns a
 * map, whose bake has already folded the data out and stored an alpha of one, so multiplying by it
 * changes nothing. The generated graph and the CPU composite read the same bake, so both ask this
 * one predicate rather than spelling the rule out where they read it.
 *
 * \a record is the row's record in \a channel, found once by the caller.
 */
inline bool paint_layer_bake_color_alpha_is_coverage(const MaterialPaintLayer &layer,
                                                     const MaterialPaintLayerChannel *record)
{
  return BKE_paint_layers_is_folder(layer) ||
         paint_layer_kind_has_flag(layer, PAINT_LAYER_KIND_GENERATES) ||
         (record != nullptr && record->image != nullptr);
}

/**
 * Whether the description no longer matches the shape the generated root was built for: a value
 * edit that picks nodes (a node's stored choice, a seed) has to rebuild, which the value path never
 * asks for on its own because it leaves out #MA_PAINT_LAYERS_REGEN, the only thing that calls the
 * regeneration at all.
 */
bool BKE_paint_layers_tree_shape_moved(const Material &ma);

/**
 * Start (or restart) the partial-update subscription over the maps \a layer's bake depends on.
 * Called when a bake is written, so pixel edits to those maps are noticed by
 * #BKE_paint_layers_bake_notice_changes.
 */
void BKE_paint_layers_bake_subscribe(Material &ma, MaterialPaintLayer &layer);

/**
 * After a memfile decode: clear the bake hash of every row whose maps the decode re-read as other
 * data-blocks than the pass that stamped the hash wrote (see #BakeMapRef). Without it a map that
 * came back from the file keeps being shown as the current result of this session's inputs -- an
 * undo of a resize leaves the restored, older colours on screen and no bake asks for them again.
 *
 * Must run on the main thread, after the decode's dangling pointers were cleared.
 * \return whether any hash was cleared.
 */
bool BKE_paint_layers_bake_restored_maps_invalidate(Material &ma);

/**
 * Whether the maps \a layer's bake holds are still the ones its hash was stamped on (see
 * #BakeMapRef). False when an undo or a reload re-read one as another data-block with other
 * pixels, even though the hash stored beside the row still matches: validity asks this, so a
 * restored map stops being shown as the current result and the planner fills it again.
 */
bool BKE_paint_layers_bake_maps_are_current(const Material &ma, const MaterialPaintLayer &layer);

/**
 * Write \a values (straight RGBA floats) into \a image, encoding each texel the way the map's own
 * buffer keeps it -- the transformation the worker job applies to a render before it holds it.
 * Exposed so the bake tests can hold the job's write to the same code a synchronous bake runs.
 */
void bake_write_image(Image &image,
                      const float *values,
                      const bool is_color,
                      const int *rect,
                      const int tile_number = 0);

/** As #bake_write_image, for the coverage map's grey. Exposed for the bake tests. */
void bake_write_coverage_image(Image &image,
                               const float *coverage,
                               const int *rect,
                               const int tile_number = 0);

/**
 * Drain \a ma's subscriptions: a pixel edit to a source map marks its row's bake changed, the
 * material stale and its generated graph for a rebuild (the row is no longer substituted).
 */
void BKE_paint_layers_bake_notice_changes(Material &ma);

/**
 * The union of the pixel rectangles \a layer's source maps changed in since its last bake, as
 * (xmin, xmax, ymin, ymax); false when nothing is known (the first bake, a full-update answer).
 * The planner uses it to re-bake only the changed tile-sized rectangle.
 */
bool BKE_paint_layers_bake_changed_region(const Material &ma,
                                          const MaterialPaintLayer &layer,
                                          int r_region[4]);

/**
 * Whether \a layer's subtree reads the geometry of the object it is shaded on: it holds an Object
 * or a Generated Gradient, so its cache is per object and needs the surface of each.
 */
bool paint_layers_bake_subtree_needs_surface(const MaterialPaintLayer &layer);

/**
 * Whether the bake of \a node reads the surface of the object it is made for, so it is made per
 * object (a tile of the maps for each object and UDIM tile) instead of as one map for every object.
 * The one question for every kind of bake node, so the planner, the due and candidate checks, the
 * validity test, the identity and the graph cannot disagree about it:
 * - a stack row: #paint_layers_bake_subtree_needs_surface, as it always was;
 * - a mask effect item (#paint_layer_mask_item_bakes_effect): a projected item stands before it in
 *   its mask, so the grey it blurs is the surface's, not the canvas's;
 * - an effect that owns its result (#paint_layer_is_owned_effect): the row it filters is projected.
 *   Such an effect owns nothing today (#paint_layer_effect_owns_result leaves projected rows out), so
 *   this is false until that restriction is lifted; the question is asked here already so the lift
 *   needs no second predicate.
 */
bool paint_layers_bake_node_reads_surface(const Material &ma, const MaterialPaintLayer &node);

/**
 * One object an Object or Generated bake renders for, resolved from the evaluated depsgraph of the
 * scene and view layer the bake was started for.
 *
 * The pointers are evaluated data: they live only while that depsgraph is not updated, and they
 * never reach the worker -- which reads the surface rasterized from them
 * (#PaintMaterialCompositeSurface) and nothing else.
 */
struct PaintLayersBakeTarget {
  /** The evaluated object: its object-space and generated coordinates are the shader's. */
  const Object *object = nullptr;
  const Mesh *mesh = nullptr;
  /** #ID.session_uid, stable while the file is open and across the worker. */
  uint32_t object_uid = 0;
  uint32_t mesh_uid = 0;
  /** The UV map the shader reads, borrowed from #mesh. */
  const char *uv_map_name = nullptr;
  /**
   * The tile block of the object in the bake's UDIM maps, set by #paint_layers_bake_view_resolve.
   * #uv_tiles is empty for the single-tile scheme every bake had before blocks (one tile per
   * object, 1001 + index, the one UV tile #BKE_paint_layers_gradient_surface_uv_tile names); the
   * rest is then the plain index placement.
   *
   * Otherwise #uv_tiles lists the UDIM tiles of the UVs that hold geometry, #uv_tile_min is the
   * (column, row) of the lowest of them and #block_size the bounding box of them in tiles. The
   * block is a rigid translation of that box: UV tile (c, r) lands in image tile
   * `block_origin + (c, r) - uv_tile_min`, which is what lets the shader move the whole UV by one
   * constant per object.
   */
  Vector<int> uv_tiles;
  int uv_tile_min[2] = {0, 0};
  int block_size[2] = {1, 1};
  int block_origin[2] = {0, 0};
};

/**
 * The objects of \a ma in one scene and view layer, resolved once per plan, job creation or
 * commit. Every row of the material reads the same objects: resolving the list per row would walk
 * the depsgraph again for each of them.
 */
struct PaintLayersBakeView {
  Vector<PaintLayersBakeTarget> objects;
  /**
   * Every mesh object of the view, whether or not it uses the material. The tile-index property is
   * keyed on the material, so a stale index must be removed even after the material left the
   * object's slots.
   */
  Vector<const Object *> meshes;
  /** #ePaintLayersBakeObjectIssue: why the list is short, or that it is usable. */
  int issue = PAINT_LAYERS_BAKE_OBJECTS_OK;
  /**
   * The material holds a row that folds a projection and the objects' UV tiles could not be given
   * blocks (see #PAINT_LAYERS_BAKE_OBJECTS_TILES): such a row stays live, every other row keeps the
   * single-tile scheme.
   */
  bool tiles_limited = false;
};

struct PaintLayersBakeTargets {
  Vector<PaintLayersBakeTarget> objects;
  /** #ePaintLayersBakeObjectIssue: why the list is short, or that it is usable. */
  int issue = PAINT_LAYERS_BAKE_OBJECTS_OK;
};

/**
 * Resolve the mesh objects shaded with \a ma in \a scene and \a view_layer only (never by walking
 * every object of \a bmain). The same pass drops tile-index properties whose material no longer
 * exists; the keys of all layered materials of \a bmain are collected once. Main thread; the
 * targets hold evaluated pointers that live while the depsgraph is not updated. No surface identity
 * is computed here: it is only needed where a bake is compared with the geometry it was rendered
 * from.
 */
void paint_layers_bake_view_resolve(const Material &ma,
                                    Main *bmain,
                                    const Scene *scene,
                                    const ViewLayer *view_layer,
                                    PaintLayersBakeView &r_view);

/**
 * Resolve the targets an Object or Generated bake of \a layer uses from the already resolved
 * \a view: no object geometry (a UV row) leaves the list empty and the issue OK. \a size is the
 * row's bake side, checked against the size cap and the material's memory budget.
 */
void paint_layers_bake_targets_resolve(const Material &ma,
                                       const MaterialPaintLayer &layer,
                                       const PaintLayersBakeView &view,
                                       int size,
                                       PaintLayersBakeTargets &r_targets);

/** #BKE_paint_layers_gradient_surface_identity of \a target at \a size. */
uint64_t paint_layers_bake_target_identity(const PaintLayersBakeTarget &target, int size);

/**
 * The identity of \a target stored in the tile of \a layer's bake: the surface identity above, and
 * for a row that folds a projection (see #paint_layer_row_folds_into_bake), or a mask effect item
 * whose grey reads the surface (#paint_layers_bake_node_reads_surface), the material slot
 * signature too. Every other row gets exactly the surface identity, as the tile hash is saved.
 */
uint64_t paint_layers_bake_row_identity(const Material &ma,
                                        const MaterialPaintLayer &layer,
                                        const PaintLayersBakeTarget &target,
                                        int size);

/**
 * The 16-hex-digit key a material's per-object tile properties are named with, derived from its
 * stable owner UUID (or its name when it has none). The row bake and Frozen share it and differ in
 * the prefix of the property path alone, so the two schemes can never collide.
 */
std::string paint_layers_material_property_key(const Material &ma);

/**
 * The object property path the generated graph reads with an Attribute node
 * (`SHD_ATTRIBUTE_OBJECT`) to learn which UDIM tile of the row's bake belongs to the object being
 * shaded.
 */
std::string paint_layers_bake_tile_attribute_path(const Material &ma);

/**
 * The companion property of #paint_layers_bake_tile_attribute_path that holds the row shift of the
 * object's tile block, read by a second Attribute node. An object with no such property shifts by
 * zero rows, which is every object of a bake written before tile blocks.
 */
std::string paint_layers_bake_tile_row_attribute_path(const Material &ma);

/** Drop \a bake's per-object tile records, e.g. when its maps were cleared or copied. */
void paint_layers_bake_tiles_clear(MaterialPaintLayerBake &bake);

/**
 * Remove \a ma's tile-index property from every mesh object in `G_MAIN` once no row of the material
 * has a tile left. Used where no scene or view layer is at hand (a row removed, a bake cleared from
 * the UI); the property is keyed on the material, so it is stale on every object by then.
 */
void paint_layers_bake_tile_indices_clear_all(const Material &ma);

/** Remove \a ma's tile-index property from \a object, e.g. when its last slot naming \a ma goes. */
void paint_layers_bake_tile_index_remove_from_object(Object &object, const Material &ma);

/**
 * Remove \a ma's tile-index property from every mesh object of `G_MAIN`. Used when the material
 * itself is freed: its key can no longer be looked up, so every copy of it is stale. \a tag_objects
 * is false when called from ID teardown, where no depsgraph update may be scheduled.
 */
void paint_layers_bake_tile_indices_remove_everywhere(const Material &ma,
                                                      bool tag_objects = true);

/**
 * Create the cache maps a new Gradient will read, before its first bake: plain maps for a UV
 * Gradient, the first tile of a tiled map for an Object or Generated one. \a edited may be the
 * Gradient row itself or a correction or mask item; the maps go to the row that is baked (the
 * item's owner), since an item has no cache of its own.
 *
 * Called from the gradient edit paths, which run on an original of the local #Main: the guard
 * inside refuses anything else, and the maps are held by the row's DNA bake structure, so the undo
 * step that captures the edit captures them with it.
 */
void paint_layers_bake_precreate_texture(Material &ma, MaterialPaintLayer &edited);

/**
 * Whether moving the active marker from \a old_marker to \a new_marker leaves a bake due, read
 * after the marker moved: what the next plan would find among the rows the switch stops deferring.
 * The caller uses it to decide whether the switch has to tag the material at all. Only the old
 * marker's ancestor path is walked.
 */
bool paint_layers_bake_pending_after_switch(const Material &ma,
                                            const bUUID &old_marker,
                                            const bUUID &new_marker);

/**
 * Allocate \a layer's bake cache if it has none and return it, without marking anything: the
 * caller owns the edit and tags the description itself.
 */
MaterialPaintLayerBake *BKE_paint_layers_bake_struct_ensure(MaterialPaintLayer &layer);

/**
 * Point \a layer's baked map for \a channel at \a image (negative \a channel is its coverage
 * map), maintaining the image's user count.
 */
bool BKE_paint_layers_bake_set_map(Material &ma,
                                   MaterialPaintLayer &layer,
                                   int channel,
                                   Image *image);

/** \} */

/** Drop the bake of every reader that no longer resolves. Called after an edit that can change a
 * reference: a point or source row was deleted, or a reader was re-targeted. */
void paint_layer_anchor_point_release_broken_bakes(Material &ma);

/* -------------------------------------------------------------------- */
/** \name Row copying and import internals
 *
 * Shared by `paint_layers.cc` and `paint_layers_copy.cc`. These stay out of the public header:
 * they expose linkage only, not a contract other modules may depend on.
 * \{ */

using PaintLayerList = ListBaseT<MaterialPaintLayer>;

/** Old marker -> new marker of a copied branch; linear, a branch is a handful of rows. */
using PaintLayerMarkerMap = Vector<std::pair<bUUID, bUUID>>;

/** Copy policy shared by the branch and item copies; defaults keep the ordinary duplicate as is. */
struct PaintLayerCopyOptions {
  /** #PaintLayerImportFlag bits, for an import across a material boundary. */
  uint16_t flags = 0;
  /** Receives the number of Curve Patch items left out, when the skip flag is set. */
  int *r_dropped_curve_patches = nullptr;
  /** Receives the number of Text Decal items left out, when the skip flag is set. */
  int *r_dropped_text_decals = nullptr;
  /** How the maps of the copied records travel; the legacy copy by default. */
  PaintLayerImageImportPolicy image_policy = PaintLayerImageImportPolicy::Copy;
  /** Receives the number of painted maps left behind, when the policy is Strip. */
  int *r_stripped_maps = nullptr;
  /**
   * Copy the texture a non-painting row (a Fill or a Fill correction) has assigned to it even when
   * the policy would share or strip it: the asset has to carry the texture, it is not painted data.
   */
  bool copy_assigned_maps = false;
  /**
   * Share the texture a non-painting row (a Fill or a Fill correction) reads, whatever the image is
   * (generated, dirty or an asset): no stroke goes into it, so the copy has no reason to own one.
   */
  bool share_assigned_maps = false;
  /**
   * Share the channel maps of the copied row itself (one more user) instead of copying them: a
   * decal's image is one content every copy shows. The maps of its masks and corrections stay
   * copies of their own either way.
   */
  bool share_row_maps = false;
};

/**
 * A copy of the map \a source with its pixels: the settings come from `BKE_id_copy`, the buffer is
 * carried over for a painted map, whose pixels exist nowhere else. Used by the ordinary duplicate,
 * the import and copy-on-paint.
 */
Image *paint_layer_image_duplicate(Main &bmain, Image &source);

/** Whether \a layer is a row of \a ma's stack, at any depth. */
bool paint_layer_in_stack(const Material &ma, const MaterialPaintLayer *layer);

/**
 * Whether \a anchor can take a row by \a place: it is a row of \a ma's stack, and Into names a
 * folder. Nothing here promotes a plain row to a folder -- its maps would be ignored and the
 * painted result would silently disappear -- so a UI that drops "into" a plain row groups instead.
 */
bool paint_layer_anchor_valid(const Material &ma,
                              const MaterialPaintLayer *anchor,
                              PaintLayerPlace place);

/**
 * Link the unlinked or detached \a layer into \a ma's stack: appended on top for a null \a anchor,
 * otherwise next to \a anchor by \a place, or inside it for Into. \a anchor must already be
 * validated (#paint_layer_anchor_valid).
 */
void paint_layer_link(Material &ma,
                      MaterialPaintLayer *layer,
                      MaterialPaintLayer *anchor,
                      PaintLayerPlace place);

/**
 * A detached row with the usual defaults and a marker unique within \a ma. It is not linked yet:
 * #BKE_paint_layers_add links it into the stack.
 */
MaterialPaintLayer *paint_layer_alloc(const Material &ma, const char *name);

/** The new marker copied for \a old, or \a old when the copy stayed outside the branch. */
bUUID paint_layer_marker_remap(const PaintLayerMarkerMap &map, const bUUID &old);

/** Point the readers of \a row and everything below it at the copied markers in \a map. */
void paint_layer_anchor_point_refs_remap(MaterialPaintLayer &row,
                                         const PaintLayerMarkerMap &map);

/**
 * Clear the reference of the copied reader \a row when its point is not part of \a ma: a copy
 * from another material would otherwise show a permanent NotFound issue.
 */
void paint_layer_anchor_point_foreign_ref_clear(Material &ma, MaterialPaintLayer &row);

/**
 * An unlinked copy of the mask item or correction \a item: a marker of its own and maps of its own,
 * for the same reason as the channel maps.
 */
MaterialPaintLayer *paint_layer_item_duplicate(
    Main &bmain,
    Material &ma,
    const MaterialPaintLayer &item,
    PaintLayerMarkerMap *r_map = nullptr,
    const PaintLayerCopyOptions &options = {});

/**
 * Fill the linked \a dst with a copy of \a src's own state, its mask and, for a folder, its
 * children, each row with a marker of its own. \a dst is linked into \a ma before this runs, so
 * every marker handed out here is unique against it and against the rows copied before.
 */
void paint_layer_branch_duplicate(Main &bmain,
                                  Material &ma,
                                  MaterialPaintLayer &dst,
                                  const MaterialPaintLayer &src,
                                  PaintLayerMarkerMap *r_map = nullptr,
                                  const PaintLayerCopyOptions &options = {});

/** \} */

/* -------------------------------------------------------------------- */
/** \name Neighborhood effect kernels
 * \{ */

/** A private copy of \a source, for an update of a buffer someone else still reads. */
std::shared_ptr<ImBuf> paint_layer_anchor_slice_buffer_clone(const ImBuf &source);

/**
 * Whether the kernel of \a effect is a local function of the input's neighbourhood, so the effect
 * cache may patch a region instead of recomputing the canvas (see
 * `paint_layer_effect_region_compute` in `paint_layers_composite.cc`). The mask effect cache asks
 * the same question before it patches an item's grey: both caches must refuse the same kinds.
 */
bool paint_layer_effect_region_update_supported(const MaterialPaintLayer &effect);

/** The scene-linear luminance of each texel of \a buffer written to all three colour channels. The
 * mask effects whose kernels can leave the grey colored (a Noise off its monochrome mode, a Glow,
 * a Color Match) bring their result back through it, so the item lays one grey. */
void paint_layer_effect_to_luminance(ImBuf &buffer);

/**
 * The kernel of \a effect over \a buffer in place, at full strength, RGB only -- except for a kind
 * with #PAINT_LAYER_KIND_RESULT_HAS_ALPHA, whose result is a layer: premultiplied colour and the
 * alpha it covers by. \a for_mask is a mask item's grey, which has no alpha and takes the
 * colour-only result of every kind. \a tile_number is the tile the buffer stands for: a kernel
 * that samples an image of its own (a Channel Split's slot) reads the same UDIM tile the buffer
 * was computed on. Callers name both explicitly: a tile defaulted to the base one would silently
 * read the wrong UDIM tile.
 *
 * \a parameters_override replaces #MaterialPaintLayer::system_properties as the parameters the
 * node-group kernel reads: a Smart Filter chain member is not a row of the material the composite
 * runs on, and the instance's exposed values are stored on the chain row under the member keys, so
 * the unfolding hands the kernel the member's own properties with those overrides folded in
 * (#composite_chain_member_parameters). Null -- every call but the chain member's -- reads the
 * effect's own properties, exactly as the direct effect always has.
 *
 * \return whether the kernel answered. A kernel that reads no definition always does; a
 * node-group filter whose backend is missing, or whose ask landed off the main thread, leaves
 * \a buffer as it came and answers false -- and the caller must treat the buffer as no answer at
 * all rather than a result, caching which would file the input back as if it were the effect's
 * output.
 */
bool paint_layer_effect_kernel_apply(ImBuf &buffer,
                                     const MaterialPaintLayer &effect,
                                     bool for_mask,
                                     int tile_number,
                                     const IDProperty *parameters_override = nullptr);

/**
 * The image the \a effect's kind reads from the row's own slot (#MaterialPaintLayer::effect_image),
 * or null: the kind table decides, so a kind that reads no slot answers null whatever a stale
 * pointer holds, and a kind that does answer the slot while no image is assigned.
 */
inline Image *paint_layer_effect_slot_image(const MaterialPaintLayer &effect)
{
  const PaintLayerKindInfo *kind = paint_layer_kind_of(effect);
  return (kind != nullptr && kind->reads_image_slot) ? effect.effect_image : nullptr;
}

/**
 * Add the \a effect's slot image (#paint_layer_effect_slot_image) to \a r_images when it has one
 * that is not listed yet: the one place every pixel subscription list takes the slot, so a new
 * reader of it cannot forget the de-duplication.
 */
inline void paint_layer_effect_slot_image_append(const MaterialPaintLayer &effect,
                                                 blender::Vector<Image *> &r_images)
{
  Image *slot = paint_layer_effect_slot_image(effect);
  if (slot != nullptr && !r_images.contains(slot)) {
    r_images.append(slot);
  }
}

/**
 * Append to \a r_images every map whose pixel edits make \a effect's result stale: whatever
 * \a collect_input appends for the effect's input, plus the kind's own slot image. The one place
 * the slot's subscription is taken, so a new reader of an effect input cannot forget it.
 */
inline void paint_layer_effect_input_images_append(
    const MaterialPaintLayer &effect,
    blender::Vector<Image *> &r_images,
    const blender::FunctionRef<void(blender::Vector<Image *> &)> collect_input)
{
  collect_input(r_images);
  paint_layer_effect_slot_image_append(effect, r_images);
}

/**
 * Fold the identity of \a effect's slot image (#paint_layer_effect_slot_image) into \a hash, when
 * it has one. The one place the slot's identity enters a hash, so every reader of an effect input
 * keys on it; the pixels stay the subscriptions' business.
 */
inline void paint_layer_effect_hash_mix_slot(uint64_t &hash, const MaterialPaintLayer &effect)
{
  const Image *slot = paint_layer_effect_slot_image(effect);
  if (slot == nullptr) {
    return;
  }
  hash ^= uint64_t(slot->id.session_uid);
  hash *= 1099511628211ull;
}

/**
 * The size an effect's buffer is computed at: the input stack's own canvas while its maps exist,
 * else the size of \a effect's slot image on \a tile_number. A kind that reads a slot lays its
 * result from that image alone, so a row with no map yet (nothing painted) must not leave it empty.
 * \a r_from_slot is true when the slot gave the size, which tells the caller the input has no
 * content to render.
 * \return false when neither the stack nor the slot has a size.
 */
bool paint_layer_effect_dimensions_resolve(
    blender::Span<PaintMaterialCompositeImageLayer> input,
    const MaterialPaintLayer &effect,
    int tile_number,
    int &r_width,
    int &r_height,
    bool &r_from_slot);

/**
 * Compute the result of \a effect, which owns it (#paint_layer_effect_owns_result), on \a row's
 * content in \a channel for \a tile_number, ignoring the bake it keeps: the entry of the effect
 * cache answers when it can, and is computed from the description as it is now when it cannot (the
 * key folds the input's scalar content, the row's mapping included, so an entry keyed before such
 * an edit misses). The buffer is float RGBA, premultiplied, at the input's size. Null when the
 * input cannot be rendered.
 *
 * \param changed_region: the rectangle the caller (a bake that knows the stroke's region) offers
 * for a regional update of a live cache entry, in the input's texel grid, or null for the old
 * terms -- any map change recomputes the whole buffer. The rectangle actually patched is the one
 * the entry's own staleness names, read from the maps themselves; the offered band decides what
 * the caller learns about the answer, not what is patched. Offer it only when the bake's staleness
 * is exactly that band of map-pixel edits -- a staleness the bake hash moved for (a parameter, a
 * mapping) must come as null, for the answer to be written whole.
 * \param r_valid_region: the rectangle of the answer that a map-writing caller can lay from it.
 * The answer is current as a whole whichever way the compute answered, so an offered band comes
 * back grown by the halo and clamped to the canvas -- the band the caller's map is missing, plus
 * what the kernel reads past it. The whole canvas when no band was offered, when the band cannot
 * be narrowed (the maps reach the canvas through a remapping), or after a full compute. Empty when
 * the offered band was empty (nothing moved that a write could narrow) or the compute failed.
 */
std::shared_ptr<ImBuf> paint_layer_owned_effect_result_compute(const Material &ma,
                                                               const MaterialPaintLayer &row,
                                                               const MaterialPaintLayer &effect,
                                                               int channel,
                                                               int tile_number,
                                                               const rcti *changed_region =
                                                                   nullptr,
                                                               rcti *r_valid_region = nullptr);

/**
 * Drop the cache's entry of the effect \a effect in \a channel: the explicit reset a caller makes
 * when it takes the result over and wants the entry gone. The bake does not drop the entry it
 * computed through -- that entry is the base the next regional patch builds on, and only the
 * cache's LRU budget retires it -- so only the worker job's whole-map commit resets it here. The
 * compute above never drops an entry before it runs: its key sees everything an edit of the row's
 * mapping or of the effects below moves.
 */
void paint_layer_owned_effect_cache_drop(const Material &ma,
                                         const MaterialPaintLayer &effect,
                                         int channel,
                                         int tile_number);

/**
 * Append to \a r_images the maps the input of \a effect (which owns its result) is rendered from,
 * over every channel the effect filters: the maps whose pixel edits make its bake stale.
 */
void paint_layer_owned_effect_input_images(const Material &ma,
                                           const MaterialPaintLayer &row,
                                           const MaterialPaintLayer &effect,
                                           blender::Vector<Image *> &r_images);

/**
 * A hash of the description of the input \a effect (which owns its result) is computed from, over
 * every channel it filters: the row's source and its mapping, the effects below, and the maps by
 * identity. Never renders anything. The effect's own parameters are not part of it (the bake's hash
 * folds them), and neither is its visibility.
 */
uint64_t paint_layer_owned_effect_input_hash(const Material &ma,
                                             const MaterialPaintLayer &row,
                                             const MaterialPaintLayer &effect);

/** \} */

/* -------------------------------------------------------------------- */
/** \name Mask effect (a CPU-computed kind as a mask item)
 * \{ */

/**
 * The grey the CPU-computed mask effect \a effect lays over its row's mask: the mask built up to
 * the item, its kernel applied, one entry per (material, item, tile, parameters) in the mask
 * effect cache. The buffer is canvas grey at the row's dimensions for \a tile_number, scene
 * linear, opaque.
 *
 * \param describe_only: learn nothing but the maps the input reads (into \a r_images) -- the
 *        combined preview refuses these kinds and falls back to the CPU.
 * \param r_images: the maps the input was rendered from; the caches subscribe to them, so a stroke
 *        on any of them reaches the entry.
 * \param tile_number: the UDIM tile the grey is computed for; a caller of the base tile names it.
 * \param painted_object: the surface a projected item before \a effect is read through. Without
 *        one such an item reads as nothing, which is all a caller with no surface (a shared bake)
 *        can have; the entry is then keyed apart from the one computed over a surface.
 * \param changed_region: the rectangle a caller (a bake that knows the stroke's region) offers for
 *        the regional update; null keeps the old terms, where any map change recomputes the whole
 *        buffer. The rectangle actually patched is the one the entry's own staleness names, which
 *        the cache reads from the maps themselves; the offered band decides what the caller learns
 *        about the answer, not what is patched.
 * \param r_valid_region: the rectangle of the answer a map-writing caller can lay from it. The
 *        answer is current as a whole whichever way the cycle answered, so an offered band comes
 *        back grown by the halo and clamped to the canvas -- the band the caller's map is missing,
 *        plus what the kernel reads past it. The whole canvas when no band was offered, when the
 *        band cannot be narrowed (the maps reach the canvas through a remapping or the item reads
 *        an Anchor Point's slice), or after a full compute. Empty when the offered band was empty
 *        or the compute failed.
 * \return null when the input could not be rendered or \a describe_only was asked.
 */
std::shared_ptr<ImBuf> paint_layer_mask_effect_buffer_get(
    const Material &ma,
    const MaterialPaintLayer &row,
    const MaterialPaintLayer &effect,
    const bool describe_only,
    blender::Vector<Image *> *r_images,
    int tile_number,
    PaintLayerSurfaceRef painted_object = nullptr,
    const rcti *changed_region = nullptr,
    rcti *r_valid_region = nullptr);

/**
 * Fingerprint of the projected items of \a row's mask before \a stop, as \a painted_object sees
 * them (frame, mapping, controller matrices, the surface). Zero when none of them projects, so a
 * mask with no projected item keys as it always did.
 */
uint64_t paint_layer_mask_prefix_projection_hash(const Material &ma,
                                                 const MaterialPaintLayer &row,
                                                 const MaterialPaintLayer &stop,
                                                 int tile_number,
                                                 PaintLayerSurfaceRef painted_object);

/**
 * Fingerprint of the projection \a row reads its \a channel map through, as \a painted_object sees
 * it. Zero when \a row does not project. A grey computed from another row's slice (a Normal to
 * Mask) is keyed by it, as one computed from a projected item of the mask is by
 * #paint_layer_mask_prefix_projection_hash: the same slice reads another surface per object.
 */
uint64_t paint_layer_row_projection_hash(const Material &ma,
                                         const MaterialPaintLayer &row,
                                         int channel,
                                         int tile_number,
                                         PaintLayerSurfaceRef painted_object);

/**
 * The UV step of the transform item \a item of a mask (#paint_layer_mask_item_is_transform), in the
 * vocabulary the content effects' steps use. False, leaving \a r_step alone, when the item is not
 * a transform in the mask or moves nothing.
 */
bool paint_layer_mask_transform_step_get(const MaterialPaintLayer &item,
                                         PaintMaterialCompositeMapping &r_step);

/**
 * Drop the cache's entry of the mask effect \a effect: for an explicit reset of the item (it was
 * removed, or its grey is being recomputed from scratch). A bake write no longer drops it -- the
 * live grey is the base the next regional patch builds on, and only the cache's LRU budget retires
 * it (see #bake_mask_effect_row_write).
 *
 * \param tile_number: the tile and \param painted_object the surface the entry was computed for
 *        (see #paint_layer_mask_effect_buffer_get): the key has to be the one the compute used, or
 *        the drop finds nothing. The defaults are the shared grey's, computed with no surface.
 */
void paint_layer_mask_effect_cache_drop(const Material &ma,
                                        const MaterialPaintLayer &row,
                                        const MaterialPaintLayer &effect,
                                        int tile_number = PAINT_TILE_NUMBER_BASE,
                                        PaintLayerSurfaceRef painted_object = nullptr);

/** \} */

/* -------------------------------------------------------------------- */
/** \name Mask effect cache test hooks
 * \{ */

/** Bytes the mask effect cache currently accounts for; for tests of the eviction policy. */
size_t paint_layer_mask_effect_cache_bytes();

/** Number of entries the mask effect cache holds; for tests of the keying and the eviction. */
int paint_layer_mask_effect_cache_entry_count();

/** Override the mask effect cache's byte budget; tests use a small one. */
void paint_layer_mask_effect_cache_set_budget(size_t bytes);

/** The mask effect cache's byte budget currently in force; for a test guard that restores it. */
size_t paint_layer_mask_effect_cache_budget();

/** \} */

}  // namespace blender
