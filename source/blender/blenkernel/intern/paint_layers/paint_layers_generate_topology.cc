/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * Topology hashes of a layered material's generated trees.
 *
 * A row's group and the root are a function of the description's structure alone. Their values
 * (opacity, a Fill constant, the enabled flag) are group inputs and never move these hashes, which
 * is what lets a value edit keep every group and only sync the values
 * (#BKE_paint_layers_values_sync).
 */

#include "BKE_paint_layers_generate.hh"

#include <bit>

#include "BLI_hash.hh"
#include "BLI_listbase_iterator.hh"
#include "BLI_span.hh"
#include "BLI_string_ref.hh"
#include "BLI_uuid.h"

#include "BKE_idprop.hh"
#include "BKE_mesh_maps.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_gradient.hh"

#include "DNA_ID.h"
#include "DNA_image_types.h"
#include "DNA_material_types.h"
#include "DNA_node_types.h"
#include "DNA_object_types.h"
#include "DNA_uuid_types.h"

#include "paint_layers_generate_intern.hh"
#include "paint_layers_generate_layout.hh"
#include "paint_layers_intern.hh"

namespace blender::bke::paint_layers {

/* -------------------------------------------------------------------- */
/** \name Hash accumulation
 * \{ */

uint64_t topology_hash_mix(const uint64_t hash, const uint64_t value)
{
  /* Why not #get_default_hash(hash, value): that XORs its arguments, so the fold would be
   * commutative and reordering rows would leave the root hash -- and the generated chain -- as it
   * was. */
  return hash ^ (value + 0x9e3779b97f4a7c15ull + (hash << 6) + (hash >> 2));
}

void topology_hash_string(uint64_t &hash, const char *text)
{
  hash = topology_hash_mix(hash, (text != nullptr) ? get_default_hash(StringRef(text)) : 0);
}

void topology_hash_uid(uint64_t &hash, const bUUID &uid)
{
  hash = topology_hash_mix(hash, UUID(uid).hash());
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Stored hashes
 * \{ */

void tree_hash_set(bNodeTree &tree, const char *low_key, const char *high_key, const uint64_t hash)
{
  prop_int_set(tree.id.properties, low_key, int(uint32_t(hash & 0xFFFFFFFFu)));
  prop_int_set(tree.id.properties, high_key, int(uint32_t(hash >> 32)));
}

bool tree_hash_get(bNodeTree &tree, const char *low_key, const char *high_key, uint64_t &r_hash)
{
  const IDProperty *props = IDP_GetProperties(&tree.id);
  if (props == nullptr) {
    return false;
  }
  const IDProperty *low = IDP_GetPropertyTypeFromGroup(props, low_key, IDP_INT);
  const IDProperty *high = IDP_GetPropertyTypeFromGroup(props, high_key, IDP_INT);
  if (low == nullptr || high == nullptr) {
    return false;
  }
  r_hash = (uint64_t(uint32_t(IDP_int_get(high))) << 32) | uint64_t(uint32_t(IDP_int_get(low)));
  return true;
}

void tree_hash_clear(bNodeTree &tree)
{
  IDProperty *props = IDP_GetProperties(&tree.id);
  if (props == nullptr) {
    return;
  }
  for (const char *key : {TREE_TOPOLOGY_LOW_PROP,
                          TREE_TOPOLOGY_HIGH_PROP,
                          TREE_ROOT_TOPOLOGY_LOW_PROP,
                          TREE_ROOT_TOPOLOGY_HIGH_PROP,
                          TREE_SOURCE_STRUCTURE_LOW_PROP,
                          TREE_SOURCE_STRUCTURE_HIGH_PROP})
  {
    if (IDProperty *prop = IDP_GetPropertyFromGroup(props, key)) {
      IDP_FreeFromGroup(props, prop);
    }
  }
}

void tree_topology_hash_set(bNodeTree &tree, const uint64_t hash)
{
  tree_hash_set(tree, TREE_TOPOLOGY_LOW_PROP, TREE_TOPOLOGY_HIGH_PROP, hash);
}

bool tree_topology_hash_get(bNodeTree &tree, uint64_t &r_hash)
{
  return tree_hash_get(tree, TREE_TOPOLOGY_LOW_PROP, TREE_TOPOLOGY_HIGH_PROP, r_hash);
}

void tree_root_hash_set(bNodeTree &tree, const uint64_t hash)
{
  tree_hash_set(tree, TREE_ROOT_TOPOLOGY_LOW_PROP, TREE_ROOT_TOPOLOGY_HIGH_PROP, hash);
}

bool tree_root_hash_get(bNodeTree &tree, uint64_t &r_hash)
{
  return tree_hash_get(tree, TREE_ROOT_TOPOLOGY_LOW_PROP, TREE_ROOT_TOPOLOGY_HIGH_PROP, r_hash);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Topology of a row and of the root
 * \{ */

/**
 * Mix what the UV wrap decides into \a hash: nothing while the wrap repeats on both axes (or the
 * mapping does not apply), the mode otherwise. A clip adds the factor's nodes; Repeat mixes
 * nothing, so a row that never clips hashes as it did before the option existed. A projected row
 * hashes every non-Repeat mode too: it builds no clip factor, but its map's image extension is
 * set from the wrap at build time, so a wrap switch has to clear the kept group.
 */
static void mapping_wrap_hash_mix(uint64_t &hash, const Material &ma, const MaterialPaintLayer &row)
{
  const int16_t wrap = BKE_paint_layers_mapping_wrap_get(row);
  if (wrap == MA_PAINT_LAYER_MAPPING_WRAP_REPEAT) {
    return;
  }
  if (BKE_paint_layers_projection_applies(ma, row) || BKE_paint_layers_mapping_remaps(ma, row)) {
    hash = topology_hash_mix(hash, 0x100 + uint64_t(wrap));
  }
}

/**
 * The shape of the Mirror fold's node chain, mixed into the topology hash while an axis folds. The
 * hash is what decides whether a saved tree is rebuilt, so the chain gaining, losing or rewiring a
 * node means bumping this -- otherwise a file built by the older chain keeps its wiring.
 * 2: the fold hands the transform its folded UV through #MappingChain::fold_out, and biases the
 * side signs so a texel sitting on the fold line reads as +1 -- "at or beyond the center" -- on
 * all three paths (graph, CPU resample, compute shader).
 * 3: the fold's add is a MULTIPLY_ADD carrying the per-axis direction (the negative fold), and
 * the side sign scales by that direction.
 */
static constexpr uint64_t MAPPING_MIRROR_CHAIN_VERSION = 3;

/**
 * Mix which axes the row's Mirror fold runs on into \a hash: nothing while the mapping does not
 * apply, the axis mask otherwise (nonzero only when the row is the Mirror effect itself). The
 * fold's nodes and its per-texel Normal flip exist per axis, so the axes are structure; the center
 * is a value the fold reads and never moves the hash.
 */
static void mapping_mirror_hash_mix(uint64_t &hash, const Material &ma, const MaterialPaintLayer &row)
{
  if (BKE_paint_layers_mapping_applies(ma, row)) {
    const int16_t axes = BKE_paint_layers_mapping_mirror_get(row);
    hash = topology_hash_mix(hash, uint64_t(axes));
    if (axes != 0) {
      hash = topology_hash_mix(hash, MAPPING_MIRROR_CHAIN_VERSION);
    }
  }
}

/**
 * Mix everything a row's UV mapping decides into \a hash, in one fixed order: whether it remaps,
 * the wrap, the mirror axes. Every row kind goes through here so a new mapping option cannot be
 * hashed in some places and forgotten in others. Rows without wrap or mirror hash as before.
 */
static void mapping_topology_hash_mix(uint64_t &hash,
                                      const Material &ma,
                                      const MaterialPaintLayer &row)
{
  hash = topology_hash_mix(hash, BKE_paint_layers_mapping_remaps(ma, row) ? 1 : 0);
  mapping_wrap_hash_mix(hash, ma, row);
  mapping_mirror_hash_mix(hash, ma, row);
}

/**
 * Mix the stored content layout of a Curve Patch row into \a hash. A layout is structure: it
 * inserts the crop Mapping and the outside-the-rectangle mask into every map read of the row, so a
 * set or a clear must not keep a tree built without them. SINGLE keeps the stage-A payload (flag,
 * rectangle, logical side) and its old hash. ATLAS mixes a marker, the region count, the atlas
 * size and every logical and storage rectangle: one branch per region, so a moved region or a
 * different pack must rebuild. The normalized rects already carry the content density, so
 * #content_logical_side is deliberately not hashed; #content_map_size is zero for an ATLAS and is
 * mixed only to keep the trailer identical to the stage-A branch. A stale layout is cleared by the
 * sync before the tree is hashed, and hashing only a set layout keeps every FULL row's hash
 * unchanged.
 */
static void content_crop_topology_hash_mix(uint64_t &hash, const MaterialPaintLayer &row)
{
  if (row.source != MA_PAINT_LAYER_SOURCE_CURVE_PATCH || row.curve_patch == nullptr) {
    return;
  }
  const MaterialPaintLayerCurvePatch &payload = *row.curve_patch;
  /* An ATLAS records regions instead of a stage-A rectangle and deliberately leaves the CROPPED
   * flag clear, so the old flag gate below cannot be the whole decision. Every region and the atlas
   * size decide the per-region branches, so all of them are structure. */
  if (payload.content_layout == MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS) {
    hash = topology_hash_mix(hash, 0x43544C53u);
    hash = topology_hash_mix(hash, uint64_t(uint32_t(payload.content_region_num)));
    hash = topology_hash_mix(hash, uint64_t(uint32_t(payload.content_atlas_size[0])));
    hash = topology_hash_mix(hash, uint64_t(uint32_t(payload.content_atlas_size[1])));
    for (int i = 0; i < payload.content_region_num && i < MA_CURVE_PATCH_CONTENT_REGION_MAX;
         i++)
    {
      for (int j = 0; j < 4; j++) {
        hash = topology_hash_mix(hash, std::bit_cast<uint32_t>(payload.content_logical_rect[i][j]));
        hash = topology_hash_mix(hash, std::bit_cast<uint32_t>(payload.content_storage_rect[i][j]));
      }
    }
    /* Zero for an ATLAS: the stage-A map side belongs to the stage-A payload, and the density an
     * ATLAS keeps is #content_logical_side. Mixed anyway so this branch ends exactly like the
     * stage-A one, and the side deliberately stays out of the hash: the graph reads the normalized
     * logical and storage rectangles, which already express the density. */
    hash = topology_hash_mix(hash, uint64_t(uint32_t(payload.content_map_size)));
    return;
  }
  if ((payload.content_flag & MA_CURVE_PATCH_CONTENT_CROPPED) == 0) {
    return;
  }
  /* A version marker so a future change to the crop nodes moves every existing cropped row. */
  hash = topology_hash_mix(hash, 0x43524F50u);
  for (int i = 0; i < 4; i++) {
    hash = topology_hash_mix(hash, std::bit_cast<uint32_t>(payload.content_rect[i]));
  }
  hash = topology_hash_mix(hash, uint64_t(uint32_t(payload.content_map_size)));
}

/**
 * Mix what a projection builds into \a hash: the space, the axis and the atlas layout pick the UV
 * math and the node count of the projected read, and the controller's name names the Texture
 * Coordinate. The frame values, blend and clip are value inputs the sync writes in place, so a
 * slider move or a gizmo drag never rebuilds.
 *
 * Every row kind that can carry a projection goes through here -- a row, a content correction and
 * a mask item alike -- so a new projection option cannot be hashed in some places and forgotten in
 * others: a projection a hash does not see keeps the group built without its nodes, and the row
 * then reads its map at the raw UV however the frame is placed.
 */
static void projection_topology_hash_mix(uint64_t &hash,
                                         const Material &ma,
                                         const MaterialPaintLayer &row)
{
  if (!BKE_paint_layers_projection_applies(ma, row)) {
    return;
  }
  hash = topology_hash_mix(hash, PAINT_LAYER_PROJECTION_HASH_VERSION);
  hash = topology_hash_mix(hash, 0x700 + uint64_t(uint16_t(row.mapping.space)));
  hash = topology_hash_mix(hash, uint64_t(uint8_t(BKE_paint_layers_projection_axis_get(row))));
  hash = topology_hash_mix(
      hash, uint64_t(uint8_t(BKE_paint_layers_projection_cube_layout_get(row))));
  if (row.projection_object != nullptr) {
    topology_hash_string(hash, row.projection_object->id.name);
  }
}

/**
 * Which point a reader names, and whether the reference resolves: the tap sockets are only built
 * for a valid reference. \a tag tells the places a reader can sit in apart.
 *
 * A reader of a content point also hashes which channels the source takes part in, as that is its
 * interface: a group gets one input per tap the source publishes, and a mask reader wires the
 * coverage of the first participating channel. A source that gained or lost a channel changes
 * both, even though the reference itself did not move. \a channels_tag separates those places.
 */
static void topology_hash_anchor_point_reader(uint64_t &hash,
                                              const Material &ma,
                                              const MaterialPaintLayer &reader,
                                              const Span<int> wired_channels,
                                              const uint64_t tag,
                                              const uint64_t channels_tag,
                                              const bool is_mask_item = false)
{
  const PaintLayerAnchorPointRef ref = paint_layer_anchor_point_resolve(ma, reader);
  hash = topology_hash_mix(hash, tag);
  topology_hash_uid(hash, reader.anchor_point_source);
  hash = topology_hash_mix(hash, uint64_t(ref.issue));
  hash = topology_hash_mix(hash, uint64_t(ref.target));
  if (ref.issue != PaintLayerAnchorPointIssue::None || ref.source_row == nullptr ||
      ref.target != PaintLayerAnchorPointTarget::Content)
  {
    return;
  }
  hash = topology_hash_mix(hash, channels_tag);
  if (is_mask_item) {
    hash = topology_hash_mix(hash,
                             uint64_t(paint_layer_anchor_point_mask_read_channel(ma, reader)));
  }
  for (const int channel : wired_channels) {
    hash = topology_hash_mix(hash, uint64_t(channel));
    hash = topology_hash_mix(hash, row_participates(ma, *ref.source_row, channel) ? 1 : 0);
  }
}

/** A marker is a Group Output only while something reads it. */
static void topology_hash_anchor_point_marker(uint64_t &hash,
                                              const Material &ma,
                                              const MaterialPaintLayer &marker,
                                              const uint64_t tag)
{
  hash = topology_hash_mix(hash, tag);
  hash = topology_hash_mix(hash, paint_layer_anchor_point_is_read(ma, marker.marker) ? 1 : 0);
}

/**
 * Mix what a Gradient payload decides the nodes: its space picks the coordinate output, and the
 * ramp decides *which* ColorRamp shader runs. The stop positions and colors do not: the node reads
 * them as uniforms or texture content, so a data edit is synced in place
 * (#paint_layers_gradient_ramp_sync) and compiles nothing.
 */
static void gradient_payload_hash_mix(uint64_t &hash, const MaterialPaintLayer &row)
{
  if (!BKE_paint_layers_gradient_supported(row) || row.gradient == nullptr) {
    return;
  }
  hash = topology_hash_mix(hash, BKE_PAINT_LAYERS_GRADIENT_HASH_VERSION);
  hash = topology_hash_mix(hash, uint64_t(uint8_t(row.gradient->space)));
  hash = topology_hash_mix(hash, BKE_paint_layers_gradient_ramp_shape_hash(row.gradient->ramp));
  for (const int i : IndexRange(row.channels_num)) {
    const MaterialPaintLayerChannel &record = row.channels[i];
    if (record.gradient_ramp == nullptr) {
      continue;
    }
    hash = topology_hash_mix(hash, uint64_t(uint8_t(record.channel)));
    hash = topology_hash_mix(hash,
                             BKE_paint_layers_gradient_ramp_shape_hash(*record.gradient_ramp));
  }
}

/**
 * Mix what a pattern generator (anything but a Gradient) decides the nodes. The space picks the
 * coordinate output and the dimension the texture node stores; the Seed and the choices kept in
 * the node's storage (a Noise's type, a Voronoi's feature, a Brick's offsets) pick which sockets
 * exist; and a parameter whose socket the current choice leaves out has nothing to link, so it
 * too is structure. What is left -- the placement and the parameters a socket reads -- is synced
 * in place. The row's colour band and its Enum choices are folded by #filter_payload_hash_mix; a
 * Gradient's own payload is folded by #gradient_payload_hash_mix.
 */
static void generator_topology_hash_mix(uint64_t &hash,
                                        const Material &ma,
                                        const MaterialPaintLayer &row)
{
  if (paint_layer_generator_kind_of(row) == MA_PAINT_LAYER_GENERATOR_GRADIENT) {
    return;
  }
  const PaintLayerKindInfo *info = paint_layer_kind_of(row);
  if (info == nullptr) {
    return;
  }
  hash = topology_hash_mix(hash, PAINT_LAYER_GENERATOR_TOPOLOGY_HASH_VERSION);
  hash = topology_hash_mix(hash, uint64_t(paint_layer_generator_space_of(row)));
  /* A mesh-map generator builds its atlas read only once the bake stands, so the presence of the
   * primary and secondary atlases is structure: a bake appearing is a rebuild, or the row would
   * stay empty until something else moved it (#paint_layer_generator_lays). Which image an atlas
   * is, is structure too: a re-bake into the same image changes no node, but a bake at another
   * resolution or a map assigned by hand mints a new image, and the read cannot be synced in place
   * -- the session uid is hashed so the rebuild reads the new atlas without a rename of the same
   * image rebuilding for nothing. The pixels are not structure: those follow the bake's own
   * freshness. */
  if (const MeshMapGeneratorSpec *spec = paint_layer_mesh_map_generator_spec_find(
          paint_layer_generator_kind_of(row));
      spec != nullptr)
  {
    for (const int8_t atlas_type : {spec->primary_map, spec->secondary_map}) {
      if (atlas_type < 0) {
        continue;
      }
      const MaterialMeshMapSlot *slot = BKE_mesh_maps_slot_find(ma, atlas_type);
      hash = topology_hash_mix(hash, (slot != nullptr && slot->image != nullptr) ? 1 : 0);
      if (slot != nullptr && slot->image != nullptr) {
        hash = topology_hash_mix(hash, uint64_t(slot->image->id.session_uid));
      }
    }
    /* The Curvature's blurred levels are structure like its atlas: the build lays one Image
     * Texture per level it reads, so a ladder appearing (or being rebuilt into new images) has to
     * move the hash, or the group would keep reading the levels it was built against. Only a valid
     * ladder is read by the build, so only a valid one contributes its images. */
    if (spec->kind == MA_PAINT_LAYER_GENERATOR_CURVATURE) {
      const MaterialMeshMapSlot *slot = BKE_mesh_maps_slot_find(ma, MA_MESH_MAP_CURVATURE);
      const bool levels_valid = slot != nullptr && BKE_mesh_maps_curvature_levels_valid(*slot);
      hash = topology_hash_mix(hash, levels_valid ? 1 : 0);
      if (levels_valid) {
        for (const int i : IndexRange(PAINT_LAYERS_CURVATURE_LEVELS_NUM)) {
          const Image *level = BKE_mesh_maps_curvature_level_image(*slot, i + 1);
          hash = topology_hash_mix(hash, (level != nullptr) ? 1 : 0);
          if (level != nullptr) {
            hash = topology_hash_mix(hash, uint64_t(level->id.session_uid));
          }
        }
      }
      /* The Global Blur is a shape gate rather than a value: at zero the build lays no blur nodes,
       * above it it lays the nine tap copies. Only the crossing is structure -- the radius itself
       * rides the row group's input, so a movement inside `> 0` must not rebuild. */
      hash = topology_hash_mix(
          hash,
          (paint_layer_kind_param_get(row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR) > 0.0f) ? 1 : 0);
    }
  }
  /* Every generator's shared global blur is the same shape gate: at zero the build lays no blur
   * nodes, above it it lays nine tap copies. The crossing alone is structure; the radius rides the
   * row group's value input. */
  {
    const int blur_i = paint_layer_kind_param_index(row, "global_blur");
    if (blur_i >= 0) {
      hash = topology_hash_mix(
          hash, (paint_layer_kind_param_get(row, blur_i) > 0.0f) ? 1 : 0);
    }
    /* The map generators' local blur is the same gate: zero reads one atlas texel, above it the
     * build lays nine reads. */
    const int local_blur_i = paint_layer_kind_param_index(row, "blur");
    if (local_blur_i >= 0) {
      hash = topology_hash_mix(
          hash, (paint_layer_kind_param_get(row, local_blur_i) > 0.0f) ? 1 : 0);
    }
  }
  for (const int i : IndexRange(info->params_num)) {
    if (!paint_layer_generator_param_is_value(row, i) &&
        !paint_layer_generator_param_is_dormant(row, i))
    {
      hash = topology_hash_mix(hash, uint64_t(i));
      /* The bits, not a cast: a stored choice that is a fraction (the Brick's offset and squash)
       * would truncate to 0 and a change of it would leave the shape, and so the build, as it was. */
      hash = topology_hash_mix(
          hash, uint64_t(std::bit_cast<uint32_t>(paint_layer_kind_param_get(row, i))));
    }
  }
  /* A scalar channel's value ramp lives in a ColorRamp node's storage; a Gradient's are folded
   * above, and these are the same nodes for a pattern row. Only the shader shape is structure: the
   * stops are copied into the node in place (#paint_layers_gradient_ramp_sync). */
  for (const int i : IndexRange(row.channels_num)) {
    const MaterialPaintLayerChannel &record = row.channels[i];
    if (record.gradient_ramp == nullptr) {
      continue;
    }
    hash = topology_hash_mix(hash, uint64_t(uint8_t(record.channel)));
    hash = topology_hash_mix(hash,
                             BKE_paint_layers_gradient_ramp_shape_hash(*record.gradient_ramp));
  }
}

/**
 * Mix a filter's payload: what it decides about the nodes rather than reads as a value. A Color
 * Band lives in a ColorRamp node's storage, not in a socket, so a stop or an interpolation edit
 * changes the node itself and the group must be rebuilt, not synced in place. The RGB Curves
 * filter's mapping is deliberately absent: the generated node carries a copy of it in its storage,
 * but an edit of a point is a value there, not a different node — the curves sync updates the
 * storage in place (#paint_layers_curves_sync), so the shape is not part of the graph. The Math
 * filter's operation and clamp are the same kind of decision as the ColorRamp's: they pick which
 * Math nodes the generator builds and what flags they carry, so an edit of either is a different
 * graph while the operands stay value inputs.
 */
static void filter_payload_hash_mix(uint64_t &hash, const MaterialPaintLayer &row)
{
  if (row.ramp != nullptr && paint_layer_kind_has_ramp_param(row)) {
    /* Only the shader shape is structure: the stops are copied into the node in place
     * (#paint_layers_gradient_ramp_sync). */
    hash = topology_hash_mix(hash, BKE_paint_layers_gradient_ramp_shape_hash(row.ramp->band));
  }
  if (row.kind_subtype == MA_PAINT_LAYER_FILTER_MATH) {
    /* A salt first, so the operation cannot read like a payload the shape already carries. */
    hash = topology_hash_mix(hash, 0x700);
    hash = topology_hash_mix(hash,
                             uint64_t(paint_layer_kind_param_int_get(
                                 row, PAINT_LAYER_MATH_OPERATION)));
    /* The clamp decides whether the scalar Math nodes carry their Use Clamp flag, so it is
     * structure like the operation; the operands are the nodes' inputs, not the shape. */
    hash = topology_hash_mix(
        hash, uint64_t(paint_layer_kind_param_bool_get(row, PAINT_LAYER_MATH_CLAMP)));
  }
  /* Every Enum parameter of a filter picks which nodes the generator builds (a Deband's mode, a
   * Normal Convert's mode), unlike the float and integer values the graph reads as inputs. A
   * CPU-computed kind never reaches the live graph, so its choices (a Blur's shape) must not
   * rebuild it. */
  if (row.source == MA_PAINT_LAYER_SOURCE_FILTER) {
    const PaintLayerKindInfo *info = paint_layer_kind_of(row);
    if (info != nullptr && (info->flags & PAINT_LAYER_KIND_NEEDS_BAKE) == 0) {
      for (const int i : IndexRange(info->params_num)) {
        if (info->params[i].type == PaintLayerKindParamType::Enum) {
          hash = topology_hash_mix(hash, 0x701 + uint64_t(i));
          hash = topology_hash_mix(hash, uint64_t(paint_layer_kind_param_get(row, i)));
        }
      }
    }
  }
}

/**
 * Bumped when what a mask item's built chain holds changes shape: the contrast chain is built
 * whatever the value is, so a tree made before it existed has to rebuild once to grow the nodes.
 */
constexpr uint64_t MASK_CONTRAST_TOPOLOGY_VERSION = 0x702;

/**
 * The shape of \a layer's mask: one for every channel of the row, so the same nodes reach every
 * channel chain and the walk needs no channel of its own beyond what a mask item's reader names.
 *
 * Shared by the live row and by a row built from a bake of its *content* alone, over which the mask
 * stays live; a bake of the whole row holds the mask inside and hashes none of it.
 */
static void topology_mask_hash_mix(uint64_t &hash,
                                   const Material &ma,
                                   const MaterialPaintLayer &layer,
                                   const Span<int> wired_channels)
{
  /* A mask is nodes (an Image Texture and its grey chain against a value input), so its presence
   * and whether it has a map are structure; its constant, opacity and enabled flag are inputs. */
  if (const MaterialPaintLayer *mask = BKE_paint_layers_mask_base(layer)) {
    hash = topology_hash_mix(hash, 1);
    hash = topology_hash_mix(hash, MASK_CONTRAST_TOPOLOGY_VERSION);
    /* The inversion is a node of its own. */
    hash = topology_hash_mix(hash, paint_layer_mask_item_inverted(*mask) ? 1 : 0);
    mapping_topology_hash_mix(hash, ma, *mask);
    projection_topology_hash_mix(hash, ma, *mask);
    const MaterialPaintLayerChannel *record = paint_layer_channel_find(
        *mask, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
    if (record != nullptr && record->image != nullptr) {
      /* A map, not which image: swapping maps is synced in place (see #paint_layers_maps_sync). */
      hash = topology_hash_mix(hash, 1);
    }
    else {
      hash = topology_hash_mix(hash, 0);
    }
  }
  else {
    hash = topology_hash_mix(hash, 0);
  }
  /* A mask correction is nodes of its own (a map and its grey chain against a value input, and a
   * Mix whose mode is a node property), so its place and whether it has a map are structure; its
   * constant, blend, opacity and enabled flag are inputs. One that lays nothing yet has no nodes. */
  for (const MaterialPaintLayer &item : layer.mask_stack) {
    if ((item.flag & MA_PAINT_LAYER_MASK_BASE) != 0) {
      continue;
    }
    topology_hash_uid(hash, item.marker);
    if (paint_layer_kind_is_anchor_point_marker(item)) {
      topology_hash_anchor_point_marker(hash, ma, item, 0x603);
      continue;
    }
    /* The contrast chain is built for every item that lays, whatever its value is. */
    hash = topology_hash_mix(hash, MASK_CONTRAST_TOPOLOGY_VERSION);
    if (paint_layer_kind_reads_anchor_point(item)) {
      topology_hash_anchor_point_reader(hash, ma, item, wired_channels, 0x606, 0x607, true);
      /* A Normal to Mask is a baked mask effect as well as a reader: its grey is the bake's, laid
       * by a map read, and the presence of that bake is topology -- the fold the reader's continue
       * skips past (see the baked-effect branch below). */
      if (paint_layer_mask_item_bakes_effect(item)) {
        hash = topology_hash_mix(hash,
                                 paint_layer_mask_effect_bake_map(ma, item) != nullptr ? 1 : 0);
      }
      continue;
    }
    /* A filter item is nodes of its own, and which filter decides them. */
    hash = topology_hash_mix(hash, uint64_t(uint8_t(item.source)));
    if (item.source == MA_PAINT_LAYER_SOURCE_MESH_MAP) {
      /* Which geometry map the row reads is topology: another map is another node. */
      hash = topology_hash_mix(hash, uint64_t(uint8_t(item.mesh_map_type)));
    }
    hash = topology_hash_mix(hash, uint64_t(uint16_t(item.kind_subtype)));
    /* A map-coverage item builds one comparison per stored colour, so the count is structure; each
     * colour's value and enabled flag are inputs the graph reads, so they stay out of the hash. */
    if (paint_layer_kind_is_map_coverage(item)) {
      hash = topology_hash_mix(hash, 0x300 + uint64_t(item.id_colors.count()));
      /* Advanced Color ID grows one tolerance input per colour. */
      hash = topology_hash_mix(hash, paint_layer_mask_item_color_id_advanced(item) ? 1 : 0);
    }
    /* The inversion is a node of its own. */
    hash = topology_hash_mix(hash, paint_layer_mask_item_inverted(item) ? 1 : 0);
    if (paint_layer_mask_item_bakes_effect(item)) {
      /* The item builds as a map read only once its bake stands: the presence of the grey is
       * topology, the map's pixels are not (those follow the bake's own freshness). */
      const Image *effect_bake = paint_layer_mask_effect_bake_map(ma, item);
      /* A grey baked per object is a tiled map read through the object's tile shift: other nodes
       * than a shared map's, so the shape of the bake is topology too. Zero extra for a shared map,
       * which keeps its hash. */
      hash = topology_hash_mix(hash,
                               effect_bake == nullptr ? 0 :
                               effect_bake->source == IMA_SRC_TILED ? 3 :
                                                                      1);
    }
    mapping_topology_hash_mix(hash, ma, item);
    projection_topology_hash_mix(hash, ma, item);
    gradient_payload_hash_mix(hash, item);
    generator_topology_hash_mix(hash, ma, item);
    filter_payload_hash_mix(hash, item);
    const MaterialPaintLayerChannel *record = paint_layer_channel_find(
        item, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
    if (paint_layer_kind_has_flag(item, PAINT_LAYER_KIND_READS_SOURCE)) {
      /* The nodes follow the source, as a Material row's do; the values are inputs. */
      hash = topology_hash_mix(hash, 0x502);
      hash = topology_hash_mix(hash,
                               paint_layer_mask_item_lays(ma, item) ?
                                   paint_layer_material_live_signature(ma, item) :
                                   0);
    }
    else if (!paint_layer_mask_item_lays(item) || record == nullptr) {
      hash = topology_hash_mix(hash, 0);
    }
    else if (record->image != nullptr) {
      /* A map, not which image: swapping maps is synced in place (see #paint_layers_maps_sync). */
      hash = topology_hash_mix(hash, 2);
    }
    else {
      hash = topology_hash_mix(hash, 1);
    }
  }
}

uint64_t paint_layers_layer_topology_hash(const Material &ma,
                                          const MaterialPaintLayer &layer,
                                          const Span<int> wired_channels,
                                          const PaintLayerFormMap &forms)
{
  uint64_t hash = 0;
  hash = topology_hash_mix(hash, uint64_t(layout::kLayoutVersion));
  /* Source and blend decide the nodes; the enabled flag and every value are inputs, so they are
   * deliberately absent. A blend mode is structure only through #paint_layer_blend_shape: the
   * mode itself is the `blend_type` of an existing Mix node, kept current by the blend sync. */
  hash = topology_hash_mix(hash, uint64_t(uint8_t(layer.source)));
  if (layer.source == MA_PAINT_LAYER_SOURCE_MESH_MAP) {
    /* Which geometry map the row reads is topology: another map is another node. */
    hash = topology_hash_mix(hash, uint64_t(uint8_t(layer.mesh_map_type)));
  }
  /* Which filter an adjustment is decides its nodes; its parameters are inputs. */
  hash = topology_hash_mix(hash, uint64_t(uint16_t(layer.kind_subtype)));
  gradient_payload_hash_mix(hash, layer);
  generator_topology_hash_mix(hash, ma, layer);
  filter_payload_hash_mix(hash, layer);
  hash = topology_hash_mix(hash, paint_layer_blend_shape(layer));
  /* The runtime tier changes which node a participating channel gets (the dynamic group against a
   * static Mix). Mixing its mask here keeps that transition out of #paint_layer_blend_shape, where
   * it would also move for channels nothing builds. */
  hash = topology_hash_mix(hash, paint_layer_blend_dynamic_mask(ma, layer));
  /* The name is not structure: it names the row's group and nothing of it reaches the shader, so
   * renaming only renames the group (#LayerTreeFactory::layer_tree_get), never rebuilds it. */
  /* An applied mapping is a Mapping node and its inputs; its values are inputs, so only whether it
   * applies is structure. The same answer builds the interface, so the two cannot disagree. */
  mapping_topology_hash_mix(hash, ma, layer);
  projection_topology_hash_mix(hash, ma, layer);
  content_crop_topology_hash_mix(hash, layer);
  /* A row inside an isolating folder is built in the isolated form, with sockets of its own. */
  hash = topology_hash_mix(hash, forms.lookup_default(&layer, {}).in_isolating_folder ? 1 : 0);
  /* A Pass Through folder builds no group, an isolating one does: the mode is structure, although
   * what decides it (mask, blend, opacity) is not all in the hash below. */
  hash = topology_hash_mix(hash, BKE_paint_layers_folder_is_pass_through(layer) ? 1 : 0);
  if ((layer.object_mask_flag & MA_PAINT_LAYER_OBJECT_MASK_ACTIVE) != 0) {
    /* Mixed only when set, so every row without an object mask keeps its hash. The mode picks the
     * Attribute field and the tile nodes. The owner uid is in the Attribute node's name, so a
     * material copy with a fresh uid rebuilds. */
    hash = topology_hash_mix(hash, 0x200 + uint64_t(uint8_t(layer.object_mask_type)));
    topology_hash_uid(hash, ma.paint_layers_owner_uid);
  }
  /* The Height record's effective mode is nodes of its own: the delta-space chain for a mode, and
   * for Compare the won mask multiplied into every other channel's factor. The scale is an input,
   * not structure. A row built from its bake takes the same chain over its baked map, so both
   * shapes are hashed on the one rule. */
  if (wired_channels.contains(PAINT_MATERIAL_CHANNEL_HEIGHT) &&
      (row_participates(ma, layer, PAINT_MATERIAL_CHANNEL_HEIGHT) ||
       paint_layer_row_baked_channel(ma, layer, PAINT_MATERIAL_CHANNEL_HEIGHT, nullptr)))
  {
    const int height_blend = BKE_paint_layers_channel_height_blend_effective(
        layer, PAINT_MATERIAL_CHANNEL_HEIGHT);
    hash = topology_hash_mix(hash, 0x800 + uint64_t(uint8_t(height_blend)));
  }
  if (paint_layer_row_substituted(ma, layer)) {
    /* A row built from its bake is built from the bake's maps alone: which channels have one, which
     * maps, and whether the live row had a map of its own (its alpha then covers) is structure; the
     * corrections and the rest of the description are inside the bake.
     *
     * A row built from a bake of its *content* alone is the exception on the mask: that mask is laid
     * live over the map, so its nodes are part of the shape here too. */
    const bool content_bake = paint_layer_bake_scope(layer, false) ==
                              PaintLayerBakeScope::ContentOnly;
    hash = topology_hash_mix(hash, content_bake ? 0x401 : 0x400);
    for (const int channel : wired_channels) {
      hash = topology_hash_mix(hash, uint64_t(channel));
      Image *baked = nullptr;
      if (paint_layer_row_baked_channel(ma, layer, channel, &baked)) {
        topology_hash_string(hash, baked->id.name);
        const MaterialPaintLayerChannel *record = paint_layer_channel_find(layer, channel);
        hash = topology_hash_mix(hash, (record != nullptr && record->image != nullptr) ? 1 : 0);
      }
      else {
        hash = topology_hash_mix(hash, 0);
      }
    }
    topology_hash_string(hash, layer.bake->coverage->id.name);
    if (content_bake) {
      topology_mask_hash_mix(hash, ma, layer, wired_channels);
    }
    return hash;
  }
  for (const int channel : wired_channels) {
    hash = topology_hash_mix(hash, uint64_t(channel));
    hash = topology_hash_mix(hash, row_participates(ma, layer, channel) ? 1 : 0);
    /* A map and a flat value are different nodes (an Image Texture against a value input), but one
     * image against another is the same node: the row group keeps its shape and
     * #paint_layers_maps_sync writes the new image pointer. Only whether a map is there, and the
     * DirectX flip of the Normal channel, are structure. */
    const MaterialPaintLayerChannel *record = paint_layer_channel_find(layer, channel);
    if (record != nullptr && record->image != nullptr) {
      hash = topology_hash_mix(hash, 1);
      /* The DirectX green flip is nodes of its own. */
      if (channel == PAINT_MATERIAL_CHANNEL_NORMAL) {
        hash = topology_hash_mix(
            hash, (record->flag & MA_PAINT_LAYER_CHANNEL_NORMAL_DIRECTX) != 0 ? 1 : 0);
      }
      /* A map encoding is nodes of its own too: the gloss inversion, the alpha grey, the F0 level
       * chain, and the coverage the spec-gloss packing leaves unwired. */
      hash = topology_hash_mix(hash, uint64_t(uint8_t(paint_layer_map_encoding_get(*record))));
    }
    else {
      hash = topology_hash_mix(hash, 0);
    }
  }
  if (paint_layer_kind_has_flag(layer, PAINT_LAYER_KIND_READS_SOURCE)) {
    /* A Material row's nodes follow its source: which channels are a value, a texture or a
     * rendered map, which image each reads and how, and the same for the coverage. The values are
     * inputs. */
    hash = topology_hash_mix(hash, 0x500);
    hash = topology_hash_mix(hash, paint_layer_material_live_signature(ma, layer));
  }
  if (paint_layer_kind_reads_anchor_point(layer)) {
    /* Which point a reader names, and whether the reference resolves: the tap sockets are only
     * built for a valid reference. The values above and below the marker are inputs. */
    topology_hash_anchor_point_reader(hash, ma, layer, wired_channels, 0x600, 0x604);
  }
  /* A content correction is nodes of its own (a map, a Mix and a coverage fold) in each channel it
   * lays a map in, so which ones do, and which map, is structure; its opacity is an input. Its
   * marker names those inputs, so a removed and re-added correction is a different shape. */
  for (const MaterialPaintLayer &effect : layer.effects) {
    topology_hash_uid(hash, effect.marker);
    if (paint_layer_kind_transforms_input(effect)) {
      /* A transform effect has no opacity input to carry its enabled flag: switched off, its chain,
       * its clip and its Normal remap are simply not built, so the flag is structure here. Its
       * space is structure too: a Decal step is laid by the CPU/GPU paths and leaves the graph,
       * while a UV step is a chain of its own. */
      hash = topology_hash_mix(hash, (effect.flag & MA_PAINT_LAYER_ENABLED) != 0 ? 1 : 0);
      hash = topology_hash_mix(hash, effect.mapping.space);
    }
    if (paint_layer_kind_is_anchor_point_marker(effect)) {
      /* A marker is a Group Output only while something reads it; which point that is, and where,
       * is structure. Its own marker is above, so moving it moves this hash. */
      topology_hash_anchor_point_marker(hash, ma, effect, 0x601);
      continue;
    }
    /* The correction's own mode is a node property; only Replace changes the node. */
    hash = topology_hash_mix(hash, paint_layer_blend_shape(effect));
    /* A correction in the runtime tier builds the dynamic group in the channels it lays. */
    hash = topology_hash_mix(hash, paint_layer_blend_dynamic_mask(ma, effect));
    /* A flat colour and a map are different nodes, so the source is structure. */
    hash = topology_hash_mix(hash, uint64_t(uint8_t(effect.source)));
    if (effect.source == MA_PAINT_LAYER_SOURCE_MESH_MAP) {
      /* Which geometry map the row reads is topology: another map is another node. */
      hash = topology_hash_mix(hash, uint64_t(uint8_t(effect.mesh_map_type)));
    }
    /* Which filter it is decides its nodes; its parameters are inputs. */
    hash = topology_hash_mix(hash, uint64_t(uint16_t(effect.kind_subtype)));
    mapping_topology_hash_mix(hash, ma, effect);
    projection_topology_hash_mix(hash, ma, effect);
    content_crop_topology_hash_mix(hash, effect);
    gradient_payload_hash_mix(hash, effect);
    generator_topology_hash_mix(hash, ma, effect);
    filter_payload_hash_mix(hash, effect);
    if (effect.source == MA_PAINT_LAYER_SOURCE_TEXT && effect.text_decal != nullptr &&
        effect.text_decal->coverage != nullptr)
    {
      /* The decal's text is a node of its own that scales every channel it lays; which map it
       * is is structure, as a bake's coverage map is. */
      topology_hash_string(hash, effect.text_decal->coverage->id.name);
    }
    const bool reads_source = paint_layer_kind_has_flag(effect, PAINT_LAYER_KIND_READS_SOURCE);
    if (reads_source) {
      /* A correction that reads a material has nodes that follow its source, as a Material row's
       * do: which channels are a value, a texture, a rendered map or the source's graph, and which
       * image each reads and how. The values are inputs. */
      hash = topology_hash_mix(hash, 0x501);
      hash = topology_hash_mix(hash, paint_layer_material_live_signature(ma, effect));
    }
    const bool reads_anchor_point = paint_layer_kind_reads_anchor_point(effect);
    if (reads_anchor_point) {
      topology_hash_anchor_point_reader(hash, ma, effect, wired_channels, 0x602, 0x605);
    }
    for (const int channel : wired_channels) {
      hash = topology_hash_mix(hash, paint_layer_effect_filters(ma, effect, channel) ? 1 : 0);
      if (paint_layer_effect_owns_result(ma, layer, effect)) {
        /* The effect builds as a map read only once its bake stands in the channel: the presence of
         * the map is topology, its pixels are not (those follow the bake's own freshness) and
         * neither is the effect's visibility, which is the opacity input's value. */
        hash = topology_hash_mix(
            hash, paint_layer_owned_effect_bake_map(ma, effect, channel) != nullptr ? 0x4 : 0x5);
      }
      if (paint_layer_effect_lays(ma, effect, channel)) {
        /* A reader has no records either: what it lays is the slice it names. */
        const MaterialPaintLayerChannel *record = paint_layer_channel_find(effect, channel);
        if (reads_source || reads_anchor_point) {
          hash = topology_hash_mix(hash, 2);
        }
        else if (record->image != nullptr) {
          /* A map, not which image: swapping maps on the same node is synced in place
           * (#paint_layers_maps_sync). Distinct from the flat-colour code below. */
          hash = topology_hash_mix(hash, 3);
        }
        else {
          /* A flat colour: an input, not a node that names anything. */
          hash = topology_hash_mix(hash, 1);
        }
      }
      else {
        hash = topology_hash_mix(hash, 0);
      }
      /* A row kept only for its corrections starts from zero coverage instead of its constant. */
      hash = topology_hash_mix(hash, paint_layer_row_empty_base(ma, layer, channel) ? 1 : 0);
    }
  }
  /* A mask is nodes (an Image Texture and its grey chain against a value input), so its presence
   * and whether it has a map are structure; its constant, opacity and enabled flag are inputs. */
  topology_mask_hash_mix(hash, ma, layer, wired_channels);
  return hash;
}

uint64_t paint_layer_blend_shape(const MaterialPaintLayer &layer)
{
  /* A mask item's blend is the type of its coverage Mix, which its row always builds. */
  if (layer.role == MA_PAINT_LAYER_ROLE_MASK_ITEM) {
    return 0;
  }
  /* Replace is a Mix where the Normal channel otherwise builds the combine group. */
  uint64_t shape = BKE_paint_layers_normal_replace(layer) ? 1 : 0;
  /* An inlined folder has no group of its own, so its own blend has nowhere to live. */
  if (BKE_paint_layers_is_folder(layer)) {
    shape = shape * 2 + (BKE_paint_layers_folder_is_pass_through(layer) ? 1 : 0);
  }
  return shape;
}

uint64_t paint_layers_root_topology_hash(const Material &ma, const Span<int> wired_channels)
{
  uint64_t hash = 0;
  hash = topology_hash_mix(hash, uint64_t(layout::kLayoutVersion));
  /* The source-graph mode changes the shape of every chain (a `Source <channel>` interface input
   * and a Group Input bottom instead of a constant), so it is part of the root's structure even
   * when the wired channels read the same: a material whose rows already wire the whole set would
   * otherwise keep its root across a conversion. The mix is a no-op for a plain stack, whose hashes
   * stay what earlier versions wrote. */
  if ((ma.paint_layers_flag & MA_PAINT_LAYERS_SOURCE_GRAPH) != 0) {
    hash = topology_hash_mix(hash, 0x9E3779B97F4A7C15ull);
  }
  for (const int channel : wired_channels) {
    hash = topology_hash_mix(hash, uint64_t(channel));
  }
  /* The rows in order, each with its own topology: adding, removing or reordering a row moves this,
   * a value edit does not. A row that takes part in no wired channel builds no group and is left
   * out, so a change to it cannot make the root rebuild for nothing. */
  const PaintLayerFormMap forms = paint_layers_form_map(ma);
  BKE_paint_layers_foreach(
      ma, [&](const MaterialPaintLayer &layer, const MaterialPaintLayer *parent) -> bool {
        bool participates = false;
        for (const int channel : wired_channels) {
          if (row_participates(ma, layer, channel)) {
            participates = true;
            break;
          }
        }
        if (!participates) {
          return true;
        }
        /* The parent is part of the shape: moving a row into or out of a folder rewires the chain
         * even when the order of the rows does not change. */
        topology_hash_uid(hash, layer.marker);
        topology_hash_uid(hash, parent != nullptr ? parent->marker : bUUID{});
        hash = topology_hash_mix(hash,
                                 paint_layers_layer_topology_hash(ma, layer, wired_channels, forms));
        return true;
      });
  return hash;
}

/** \} */

}  // namespace blender::bke::paint_layers
