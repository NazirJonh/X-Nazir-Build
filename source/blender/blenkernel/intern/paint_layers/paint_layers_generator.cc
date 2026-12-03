/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 */

#include <algorithm>
#include <cmath>
#include <iterator>
#include <string>

#include "MEM_guardedalloc.h"

#include "BLI_index_range.hh"
#include "BLI_listbase_iterator.hh"
#include "BLI_math_base.h"
#include "BLI_math_constants.h"
#include "BLI_math_vector.h"
#include "BLI_string_ref.hh"
#include "BLI_utildefines.h"

#include "BKE_colorband.hh"
#include "BKE_global.hh"
#include "BKE_idprop.hh"
#include "BKE_lib_id.hh"
#include "BKE_mesh_maps.hh"
#include "BKE_mesh_maps_bake.hh"
#include "BKE_paint.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_edit.hh"
#include "BKE_paint_layers_frozen.hh"
#include "BKE_paint_layers_generator.hh"
#include "BKE_paint_layers_gradient.hh"
#include "BKE_paint_layers_node_group.hh"

#include "DNA_material_types.h"
#include "DNA_node_types.h"

#include "paint_layers_intern.hh"
#include "paint_layers_kind.hh"

namespace blender {

/* -------------------------------------------------------------------- */
/** \name The baked atlases a generator reads
 * \{ */

/* The one table the describe fetches a payload's atlases by, the CPU composite reads its channel
 * counts through and the GPU emissions name their image slots with. A new mesh-map generator is
 * one row here, beside its schema in `paint_layers_kind_generators.cc` and the two functions the
 * registry entry names. */
static constexpr MeshMapGeneratorSpec mesh_map_generator_specs[] = {
    /* The Curvature reads the world-space normals beside its baked curvature: the micro
     * curvature takes the differences of the normal atlas, so the payload carries that atlas in
     * its secondary slot. The normals are a vector map, which needs no flag of its own here: their
     * type is a vector one to the bake's own classification (#paint_layer_mesh_map_is_scalar),
     * which is what sizes the copy's three channels. */
    {MA_PAINT_LAYER_GENERATOR_CURVATURE, MA_MESH_MAP_CURVATURE, MA_MESH_MAP_NORMAL_WORLD, false},
    /* The plain mesh-map generators: one scalar atlas each, no secondary map. */
    {MA_PAINT_LAYER_GENERATOR_AMBIENT_OCCLUSION, MA_MESH_MAP_AO, -1, false},
    {MA_PAINT_LAYER_GENERATOR_EDGE, MA_MESH_MAP_EDGE, -1, false},
    /* The vector readers: the Object ID's per-object RGB means to the grey the row lays, the
     * world normals decode to the vector the Facing dots. Both atlases carry three channels. */
    {MA_PAINT_LAYER_GENERATOR_OBJECT_RANDOM, MA_MESH_MAP_ID_OBJECT, -1, true},
    {MA_PAINT_LAYER_GENERATOR_FACING, MA_MESH_MAP_NORMAL_WORLD, -1, true},
    /* The Thickness reads its own CPU-baked scalar atlas. */
    {MA_PAINT_LAYER_GENERATOR_THICKNESS, MA_MESH_MAP_THICKNESS, -1, false},
    /* The UV Border reads its own CPU-baked scalar distance atlas. */
    {MA_PAINT_LAYER_GENERATOR_UV_BORDER, MA_MESH_MAP_UV_BORDER, -1, false},
    {MA_PAINT_LAYER_GENERATOR_DIRT, MA_MESH_MAP_AO, -1, false},
    /* The Edge Wear weights its edges by the Ambient Occlusion, baked beside the Curvature its
     * own factor reads. */
    {MA_PAINT_LAYER_GENERATOR_EDGE_WEAR, MA_MESH_MAP_CURVATURE, MA_MESH_MAP_AO, false},
    {MA_PAINT_LAYER_GENERATOR_DUST, MA_MESH_MAP_NORMAL_WORLD, -1, true},
};

/* The table is keyed on the subtype: two rows of one kind would silently answer the find for
 * both. */
static_assert([]() {
  for (size_t a = 0; a < std::size(mesh_map_generator_specs); a++) {
    for (size_t b = 0; b < a; b++) {
      if (mesh_map_generator_specs[a].kind == mesh_map_generator_specs[b].kind) {
        return false;
      }
    }
  }
  return true;
}(),
            "Duplicate kind in the mesh-map generator spec table");

Span<MeshMapGeneratorSpec> paint_layer_mesh_map_generator_specs()
{
  return Span<MeshMapGeneratorSpec>(mesh_map_generator_specs,
                                    std::size(mesh_map_generator_specs));
}

const MeshMapGeneratorSpec *paint_layer_mesh_map_generator_spec_find(const int kind)
{
  for (const MeshMapGeneratorSpec &spec : mesh_map_generator_specs) {
    if (spec.kind == kind) {
      return &spec;
    }
  }
  return nullptr;
}

bool paint_layer_mesh_map_is_scalar(const int8_t type)
{
  /* The table classifies the types the mesh-map generators read. A type only a MESH_MAP row reads
   * -- the second normal, the material ID -- is answered by the bake's own classification, which
   * the parity test holds to the table's. */
  for (const MeshMapGeneratorSpec &spec : mesh_map_generator_specs) {
    if (spec.primary_map == type) {
      return !spec.vector_primary;
    }
  }
  return BKE_mesh_maps_bake_type_scalar(type);
}

int8_t BKE_paint_layers_generator_map_type_get(const MaterialPaintLayer &row)
{
  const MeshMapGeneratorSpec *spec = paint_layer_mesh_map_generator_spec_find(
      paint_layer_generator_kind_of(row));
  return (spec != nullptr) ? spec->primary_map : int8_t(-1);
}

int8_t BKE_paint_layers_generator_map_type_secondary_get(const MaterialPaintLayer &row)
{
  const MeshMapGeneratorSpec *spec = paint_layer_mesh_map_generator_spec_find(
      paint_layer_generator_kind_of(row));
  return (spec != nullptr) ? spec->secondary_map : int8_t(-1);
}

bool BKE_paint_layers_generator_kind_reads_atlas(const int16_t kind)
{
  return paint_layer_mesh_map_generator_spec_find(kind) != nullptr;
}

Image *BKE_paint_layers_generator_map_image_get(const Material &ma,
                                                const MaterialPaintLayer &row,
                                                const bool secondary)
{
  const int8_t type = secondary ? BKE_paint_layers_generator_map_type_secondary_get(row) :
                                  BKE_paint_layers_generator_map_type_get(row);
  if (type < 0) {
    return nullptr;
  }
  const MaterialMeshMapSlot *slot = BKE_mesh_maps_slot_find(ma, type);
  return (slot != nullptr) ? slot->image : nullptr;
}

void BKE_paint_layers_generator_map_image_set(Material &ma,
                                              const MaterialPaintLayer &row,
                                              const bool secondary,
                                              Image *image)
{
  const int8_t type = secondary ? BKE_paint_layers_generator_map_type_secondary_get(row) :
                                  BKE_paint_layers_generator_map_type_get(row);
  if (type < 0) {
    /* A kind that reads no atlas takes no image: the assignment would make a slot the describe and
     * the graph never read. */
    return;
  }
  Image *old_image = BKE_paint_layers_generator_map_image_get(ma, row, secondary);
  BKE_mesh_maps_slot_image_set(ma, type, image);
  /* A hand-assigned atlas is the generators' input before any bake or regeneration runs, so the
   * curvature ladder is built here to give the CPU composite and the graph the same levels a bake
   * leaves behind. The levels are Images of the main database, so a material assigned without one
   * (a script's temporary material) simply skips the build. */
  if (G_MAIN != nullptr) {
    if (MaterialMeshMapSlot *slot = BKE_mesh_maps_slot_find(ma, type)) {
      BKE_mesh_maps_curvature_levels_ensure(*G_MAIN, ma, *slot);
    }
  }
  /* The atlas is the bake's product and the generators' input: the CPU's atlas copies key on the
   * image's pixel version, and the generated graph hashes the slot's image presence and session
   * uid, so a swap has to move both. Tagging here is what makes a map assigned by hand rebuild the
   * graph like a bake does; the bake's own commit marks the pixels and bumps the version again. */
  if (BKE_paint_layers_generator_map_image_get(ma, row, secondary) != old_image) {
    BKE_paint_layers_tag_edited(ma);
  }
}

/** \} */

float3 paint_layer_generator_seed_offset(const int seed)
{
  const float s = float(seed);
  float x = s * 0.6180339887498948482f;
  x -= floorf(x);
  float y = s * 0.7548776662466927361f;
  y -= floorf(y);
  return {x, y, 0.0f};
}

float paint_layer_generator_scale_y_ratio(const float scale_x, const float scale_y, const bool locked)
{
  return (locked || scale_x <= 0.0f) ? 1.0f : scale_y / scale_x;
}

float3 paint_layer_generator_coordinate(float3 coordinate,
                                        const float scale_y,
                                        const float rotation_degrees,
                                        const float offset_x,
                                        const float offset_y,
                                        const int seed)
{
  const float radians = DEG2RADF(rotation_degrees);
  const float cos_r = cosf(radians);
  const float sin_r = sinf(radians);
  /* The turn the generated Vector Rotate node makes, the same one the row mapping's chain uses. */
  coordinate = {cos_r * coordinate.x - sin_r * coordinate.y,
                sin_r * coordinate.x + cos_r * coordinate.y,
                coordinate.z};
  /* The Mapping node of that same chain applies its Scale after the rotation, component by
   * component; the generator's is `(1, scale_y, 1)`, so the depth of a 3D pattern never turns. */
  coordinate *= float3(1.0f, scale_y, 1.0f);
  return coordinate + float3(offset_x, offset_y, 0.0f) + paint_layer_generator_seed_offset(seed);
}

float3 paint_layer_generator_noise_coordinate(float3 coordinate,
                                              const float scale,
                                              const float rotation_degrees,
                                              const float offset_x,
                                              const float offset_y,
                                              const int seed)
{
  /* The noise's own uniform scale, unlike the placement's Y-only shear; the atlas placement never
   * reaches this point, so the grunge moves on its own sliders. */
  coordinate *= std::max(scale, 0.0f);
  const float radians = DEG2RADF(rotation_degrees);
  const float cos_r = cosf(radians);
  const float sin_r = sinf(radians);
  coordinate = {cos_r * coordinate.x - sin_r * coordinate.y,
                sin_r * coordinate.x + cos_r * coordinate.y,
                coordinate.z};
  return coordinate + float3(offset_x, offset_y, 0.0f) + paint_layer_generator_seed_offset(seed);
}

bool paint_layer_generator_placement_is_identity(const float scale_y,
                                                 const float rotation_degrees,
                                                 const float offset_x,
                                                 const float offset_y,
                                                 const int seed)
{
  constexpr float epsilon = 1e-6f;
  return fabsf(scale_y - 1.0f) <= epsilon && fabsf(rotation_degrees) <= epsilon &&
         fabsf(offset_x) <= epsilon && fabsf(offset_y) <= epsilon && seed == 0;
}

namespace {

/** The rows laid over \a layer: its corrections and its mask items. */
template<typename LayerT, typename Fn> void generator_laid_row_foreach(LayerT &layer, const Fn &fn)
{
  for (LayerT &item : layer.mask_stack) {
    fn(item);
  }
  for (LayerT &effect : layer.effects) {
    fn(effect);
  }
}

/**
 * Whether \a row takes part in what is laid over it by evaluating itself per texel: an enabled
 * generator, which owns no map a cache could stand in for.
 */
bool generator_row_is_live(const MaterialPaintLayer &row)
{
  return (row.flag & MA_PAINT_LAYER_ENABLED) != 0 &&
         paint_layer_kind_has_flag(row, PAINT_LAYER_KIND_GENERATES);
}

/** Whether \a row belongs to \a ma's description: the guard every generator edit verb needs. */
bool generator_row_owned(Material &ma, const MaterialPaintLayer &row)
{
  return BKE_paint_layers_find(ma, row.marker) == &row;
}

/** Whether \a data is \a band itself or one of its stops. */
bool ramp_owns_data(const ColorBand &band, const void *data)
{
  if (data == &band) {
    return true;
  }
  for (const int i : IndexRange(band.tot)) {
    if (data == &band.data[i]) {
      return true;
    }
  }
  return false;
}

/**
 * Give \a row the storage its kind reads: the Gradient its payload, whose defaults include every
 * scalar channel's value ramp, and the schema kinds their parameter defaults, whose Ramp slot
 * allocates the row's own band.
 */
void generator_row_defaults_init(MaterialPaintLayer &row)
{
  if (row.kind_subtype == MA_PAINT_LAYER_GENERATOR_GRADIENT) {
    BKE_paint_layers_gradient_ensure(row);
    return;
  }
  paint_layer_kind_params_init(row);
  if (row.channels != nullptr) {
    for (const int i : IndexRange(row.channels_num)) {
      BKE_paint_layers_generator_channel_ramp_ensure(row.channels[i]);
    }
  }
}

/**
 * Drop the parameters of the kind \a row was: the schema of the kind it is now is the only one the
 * panel draws, and a parameter outside it would draw as one that edits nothing. The placement
 * every schema shares keeps the values it was given, and the smart-asset marks beside the
 * parameters are not parameters, so both stay.
 */
static void generator_kind_params_prune(MaterialPaintLayer &row)
{
  IDProperty *group = row.system_properties;
  const PaintLayerKindInfo *kind = paint_layer_kind_of(row);
  if (group == nullptr || group->type != IDP_GROUP || kind == nullptr) {
    return;
  }
  IDProperty *prop = static_cast<IDProperty *>(group->data.group.first);
  while (prop != nullptr) {
    IDProperty *next = prop->next;
    if (prop->type != IDP_GROUP) {
      bool in_schema = false;
      for (const int i : IndexRange(kind->params_num)) {
        if (STREQ(kind->params[i].name, prop->name)) {
          in_schema = true;
          break;
        }
      }
      if (!in_schema) {
        /* The Python layer type's own metadata and parameters (the reserved prefix, see
         * `bpy_extras.paint_layers`) belong to the row, not to its kind: a kind switch must not
         * drop the type identity or the user's values. */
        if (blender::StringRef(prop->name).startswith(BKE_PAINT_LAYER_TYPE_KEY_PREFIX)) {
          prop = next;
          continue;
        }
        IDP_RemoveFromGroup(group, prop);
        IDP_FreeProperty(prop);
      }
    }
    prop = next;
  }
}

/** Shared by the const and mutable getters; \a Row and \a Ramp carry the constness. */
template<typename Row, typename Ramp> Ramp *generator_channel_ramp_find(Row &row, int channel)
{
  if (!BKE_paint_layers_generator_supported(row) || channel == PAINT_MATERIAL_CHANNEL_NORMAL) {
    return nullptr;
  }
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
      eMaterialPaintChannel(channel));
  if (info.is_color) {
    /* A Gradient's band is in its payload; the schema kinds keep theirs in the row's ramp. */
    if (row.kind_subtype == MA_PAINT_LAYER_GENERATOR_GRADIENT) {
      return (row.gradient != nullptr) ? &row.gradient->ramp : nullptr;
    }
    return (row.ramp != nullptr) ? &row.ramp->band : nullptr;
  }
  auto *record = paint_layer_channel_find(row, channel);
  return (record != nullptr) ? record->gradient_ramp : nullptr;
}

}  // namespace

bool BKE_paint_layers_generator_supported(const MaterialPaintLayer &layer)
{
  /* The static entry's flag, not the row's dynamic descriptor: this runs while a file is read,
   * before the stored #MaterialPaintLayer::kind_tree pointer has been remapped, and a dynamic
   * kind's lookup would follow it. Every generator kind is in the registry table -- the node-group
   * generator is entry 10 -- so the static answer is the one the descriptor would give. */
  const PaintLayerKindInfo *kind = paint_layer_kind_find(layer.source, layer.kind_subtype);
  return kind != nullptr && (kind->flags & PAINT_LAYER_KIND_GENERATES) != 0;
}

int BKE_paint_layers_generator_space_of(const MaterialPaintLayer &layer)
{
  if (!BKE_paint_layers_generator_supported(layer)) {
    return MA_PAINT_LAYER_GRADIENT_SPACE_UV;
  }
  return paint_layer_generator_space_of(layer);
}

bool BKE_paint_layers_generator_is_bakeable(const MaterialPaintLayer &layer)
{
  if (!BKE_paint_layers_generator_supported(layer)) {
    return true;
  }
  /* A Gradient's line, ramp and space are all in its payload; a row written before the payload
   * existed, or by a failed allocation, lays nothing the plan could evaluate. The other generators
   * need nothing but their row: their parameters are properties and their ramp a payload, both of
   * which the loader brings to defaults. */
  if (layer.kind_subtype == MA_PAINT_LAYER_GENERATOR_GRADIENT) {
    return layer.gradient != nullptr;
  }
  return true;
}

bool BKE_paint_layers_generator_is_shared_bakeable(const MaterialPaintLayer &layer)
{
  return BKE_paint_layers_generator_is_bakeable(layer) &&
         BKE_paint_layers_generator_space_of(layer) == MA_PAINT_LAYER_GRADIENT_SPACE_UV;
}

bool BKE_paint_layers_generator_subtree_is_bakeable(const MaterialPaintLayer &layer)
{
  if (!BKE_paint_layers_generator_is_bakeable(layer)) {
    return false;
  }
  for (const MaterialPaintLayer &child : layer.children) {
    if (!BKE_paint_layers_generator_subtree_is_bakeable(child)) {
      return false;
    }
  }
  for (const MaterialPaintLayer &effect : layer.effects) {
    if (!BKE_paint_layers_generator_subtree_is_bakeable(effect)) {
      return false;
    }
  }
  for (const MaterialPaintLayer &item : layer.mask_stack) {
    if (!BKE_paint_layers_generator_subtree_is_bakeable(item)) {
      return false;
    }
  }
  return true;
}

bool BKE_paint_layers_generator_subtree_is_shared_bakeable(const MaterialPaintLayer &layer)
{
  /* A row that is not a generator asks nothing of the space it reads, and a subtree of such rows
   * is one map for every object of the material: only a generator reading the surface breaks that.
   * A generator the bake cannot evaluate at all is refused here too, so a caller that pairs this
   * with the tile readiness never substitutes a cache it could not have made. */
  if (BKE_paint_layers_generator_supported(layer) &&
      !BKE_paint_layers_generator_is_shared_bakeable(layer))
  {
    return false;
  }
  /* A transform effect in its Decal frame walks the surface of the object it is shaded on: its map
   * is per object, like an Object generator's, and needs the object's surface to be rendered. */
  if (paint_layer_effect_acts_in_decal_frame(layer)) {
    return false;
  }
  /* A projected row with a CPU effect is baked per object too: the effect runs over what the
   * object's surface projects. So is a row whose CPU effect (its own or a child's) runs over a
   * projection that sits deeper in its subtree: the whole subtree is one picture of the surface.
   * Always false while #PAINT_LAYERS_BAKE_PROJECTED_EFFECT is off. */
  if (paint_layer_subtree_may_fold_into_bake(layer)) {
    return false;
  }
  for (const MaterialPaintLayer &child : layer.children) {
    if (!BKE_paint_layers_generator_subtree_is_shared_bakeable(child)) {
      return false;
    }
  }
  for (const MaterialPaintLayer &effect : layer.effects) {
    if (!BKE_paint_layers_generator_subtree_is_shared_bakeable(effect)) {
      return false;
    }
  }
  for (const MaterialPaintLayer &item : layer.mask_stack) {
    if (!BKE_paint_layers_generator_subtree_is_shared_bakeable(item)) {
      return false;
    }
  }
  return true;
}

bool BKE_paint_layers_generator_subtree_holds_laid_generator(const MaterialPaintLayer &layer)
{
  bool holds = false;
  generator_laid_row_foreach(
      layer, [&](const MaterialPaintLayer &row) { holds = holds || generator_row_is_live(row); });
  /* A folder lays its children, and each of them its own corrections and mask items: a generator
   * anywhere below is one the folder's bake would fold in. */
  if (holds || !BKE_paint_layers_is_folder(layer)) {
    return holds;
  }
  for (const MaterialPaintLayer &child : layer.children) {
    if (BKE_paint_layers_generator_subtree_holds_laid_generator(child)) {
      return true;
    }
  }
  return false;
}

bool BKE_paint_layers_generator_subtree_holds_generated(const MaterialPaintLayer &layer)
{
  const auto reads_generated = [](const MaterialPaintLayer &row) {
    return BKE_paint_layers_generator_supported(row) &&
           BKE_paint_layers_generator_space_of(row) == MA_PAINT_LAYER_GRADIENT_SPACE_GENERATED;
  };
  /* The row itself counts too: a generator row baked on its own reads the orco grid. */
  bool holds = reads_generated(layer);
  generator_laid_row_foreach(
      layer, [&](const MaterialPaintLayer &row) { holds = holds || reads_generated(row); });
  /* A folder lays its children, and each of them its own corrections and mask items: a Generated
   * pattern anywhere below is one the folder's bake would fold in. */
  if (holds || !BKE_paint_layers_is_folder(layer)) {
    return holds;
  }
  for (const MaterialPaintLayer &child : layer.children) {
    if (BKE_paint_layers_generator_subtree_holds_generated(child)) {
      return true;
    }
  }
  return false;
}

MaterialPaintLayer *BKE_paint_layers_generator_add(Material &ma,
                                                   const eMaterialPaintLayerGenerator generator,
                                                   const char *name,
                                                   MaterialPaintLayer *anchor,
                                                   const PaintLayerPlace place)
{
  const PaintLayerKindInfo *kind = paint_layer_kind_find(MA_PAINT_LAYER_SOURCE_GENERATOR,
                                                         generator);
  if (kind == nullptr ||
      (kind->allowed_roles & paint_layer_role_bit(MA_PAINT_LAYER_ROLE_LAYER)) == 0)
  {
    return nullptr;
  }
  const std::string default_name = BKE_paint_layers_unique_default_name(ma, kind->name);
  MaterialPaintLayer *layer = BKE_paint_layers_add(
      ma, name != nullptr ? name : default_name.c_str(), anchor, place);
  if (layer == nullptr) {
    return nullptr;
  }
  layer->source = MA_PAINT_LAYER_SOURCE_GENERATOR;
  layer->kind_subtype = generator;
  generator_row_defaults_init(*layer);
  /* It starts in the first channel of the material's set, which is Base Color unless the user
   * removed it. Another channel is switched on like a Fill's. */
  const uint32_t set = BKE_paint_layers_channel_set_mask_get(ma);
  for (const int channel : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
    if (channel != PAINT_MATERIAL_CHANNEL_NORMAL && (set & (uint32_t(1) << channel)) != 0) {
      MaterialPaintLayerChannel *record = BKE_paint_layers_channel_add(
          ma, layer, eMaterialPaintChannel(channel));
      const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
          eMaterialPaintChannel(channel));
      if (record != nullptr && !info.is_color) {
        /* A scalar channel's value ramp spans the channel's whole range; a fresh record is all
         * zero, which would make the row a flat zero. */
        BKE_paint_layers_generator_set_channel_scalars(
            ma, *layer, eMaterialPaintChannel(channel), info.value_min, info.value_max);
      }
      break;
    }
  }
  /* The source, the kind and the record change what the graph builds: the Add's own tag was too
   * early. The space the pattern reads decides the shape of the cache, so the row's first map is
   * created now and the first bake only fills pixels. */
  paint_layers_bake_precreate_texture(ma, *layer);
  BKE_paint_layers_tag_edited(ma);
  return layer;
}

/**
 * Seed the definition a node-group generator reads when its switch left the row without one: the
 * kind's template tree (#BKE_paint_layers_node_group_template_ensure), named after the row and
 * assigned like the Add operator assigns its own. The Node Group generator is the one generic kind
 * the properties panel can flip, so the flip leaves a definition to edit in the Shader Editor
 * rather than an empty dynamic schema the panel has nothing to draw from.
 *
 * The switch itself is never rolled back here: a tree that cannot be built or one the assignment
 * refuses (the latter is the template's own validator, so unreachable in practice) leaves the row
 * inert exactly as a switch without a #Main does, which the UI reports as a missing definition.
 * The source-layer and filter kinds get no such seeding through the generic paths on purpose: a
 * script may want to assign a tree of its own, and the Add operator is the UI path for those.
 */
static void paint_layer_generator_node_group_seed(Main &bmain,
                                                  Material &ma,
                                                  MaterialPaintLayer &row)
{
  bNodeTree *tree = BKE_paint_layers_node_group_template_ensure(
      bmain, PaintLayerNodeGroupTemplateKind::Generator, row.name);
  if (tree == nullptr) {
    return;
  }
  if (!BKE_paint_layers_kind_tree_set(ma, &row, tree)) {
    /* The assignment was refused, so the template never gained a user: it leaves the file instead
     * of sitting orphaned in `Main`. */
    BKE_id_free(&bmain, &tree->id);
    return;
  }
  /* The row holds its own user on the definition now; drop the creation user the new tree came
   * with, so the instances are the only owners (the Add operator drops it the same way). */
  id_us_min(&tree->id);
}

bool BKE_paint_layers_generator_kind_set(Material &ma,
                                         MaterialPaintLayer &row,
                                         const eMaterialPaintLayerGenerator generator,
                                         Main *bmain)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  /* The base mask owns no kind of its own: it is the Multiply item of the row's mask, a constant
   * until a stroke gives it a map, and the graph builds it from the record without a generator's
   * branch. A kind there would lay in the CPU composite alone, so the assignment is refused at the
   * one entry the RNA and the operators share. */
  if ((row.flag & MA_PAINT_LAYER_MASK_BASE) != 0) {
    return false;
  }
  if (!generator_row_owned(ma, row) || !BKE_paint_layers_generator_supported(row)) {
    return false;
  }
  const PaintLayerKindInfo *kind = paint_layer_kind_find(MA_PAINT_LAYER_SOURCE_GENERATOR,
                                                         generator);
  if (kind == nullptr || (kind->allowed_roles & paint_layer_role_bit(row.role)) == 0) {
    return false;
  }
  if (row.kind_subtype == generator) {
    /* Idempotent: a second call also fills a cache that was released earlier. */
    paint_layers_bake_precreate_texture(ma, row);
    return true;
  }
  row.kind_subtype = generator;
  /* The channel records are the row's participation in the material's channels and stay as they
   * are; only the storages the new kind reads are made. A Gradient keeps the payload it was given
   * -- nothing reads it while the row is another kind, and switching back restores the line. */
  /* The parameters the new kind's schema does not hold are dropped, so the panel draws the new
   * schema and nothing else. A Gradient reads none of the group, so switching to it keeps the
   * parameters for the switch back, like the payload does. */
  if (generator != MA_PAINT_LAYER_GENERATOR_GRADIENT) {
    generator_kind_params_prune(row);
  }
  generator_row_defaults_init(row);
  /* Two kinds can read the same space, and two can differ: asking the bake for the shape this kind
   * uses is cheap when it already has it, and a map of the wrong shape is replaced by the next bake
   * whatever this call leaves. */
  paint_layers_bake_precreate_texture(ma, row);
  BKE_paint_layers_tag_edited(ma);
  /* The switch is done and the row tagged; the definition it reads is the last thing it gets, the
   * way the Add operator makes the row first and assigns the template after. The assignment seeds
   * the parameters from the tree's interface and tags again, and a row that already reads a tree
   * keeps it: switching is a kind change, never a definition change. */
  if (bmain != nullptr && generator == MA_PAINT_LAYER_GENERATOR_NODE_GROUP &&
      row.kind_tree == nullptr)
  {
    paint_layer_generator_node_group_seed(*bmain, ma, row);
  }
  return true;
}

const ColorBand *BKE_paint_layers_generator_channel_ramp_get(const MaterialPaintLayer &row,
                                                             const int channel)
{
  return generator_channel_ramp_find<const MaterialPaintLayer, const ColorBand>(row, channel);
}

ColorBand *BKE_paint_layers_generator_channel_ramp_get(MaterialPaintLayer &row, const int channel)
{
  return generator_channel_ramp_find<MaterialPaintLayer, ColorBand>(row, channel);
}

ColorBand *BKE_paint_layers_generator_channel_ramp_ensure(MaterialPaintLayerChannel &record)
{
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
      eMaterialPaintChannel(record.channel));
  if (info.is_color || record.channel == PAINT_MATERIAL_CHANNEL_NORMAL) {
    return nullptr;
  }
  if (record.gradient_ramp == nullptr) {
    record.gradient_ramp = MEM_new<ColorBand>(__func__);
    BKE_colorband_init(record.gradient_ramp, true);
    /* Existing files had two ends and no ramp: seed the ramp with them instead of resetting the
     * channel to black-to-white. */
    BKE_paint_layers_generator_channel_ramp_ends_set(*record.gradient_ramp,
                                                     eMaterialPaintChannel(record.channel),
                                                     record.value[0],
                                                     record.value[1]);
  }
  return record.gradient_ramp;
}

void BKE_paint_layers_generator_channel_ramp_ends_set(ColorBand &ramp,
                                                      const eMaterialPaintChannel channel,
                                                      const float start,
                                                      const float end)
{
  if (ramp.tot <= 0) {
    return;
  }
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(channel);
  const float first = BKE_paint_material_t_from_value(info.value_min, info.value_max, start);
  const float last = BKE_paint_material_t_from_value(info.value_min, info.value_max, end);
  const auto set_grey = [](CBData &stop, const float value) {
    stop.r = stop.g = stop.b = value;
    stop.a = 1.0f;
  };
  set_grey(ramp.data[0], first);
  set_grey(ramp.data[ramp.tot - 1], last);
}

float BKE_paint_layers_generator_channel_ramp_end_get(const ColorBand &ramp,
                                                      const eMaterialPaintChannel channel,
                                                      const bool end)
{
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(channel);
  const CBData &stop = ramp.data[end ? std::max<int>(ramp.tot - 1, 0) : 0];
  return BKE_paint_material_value_from_t(info.value_min, info.value_max, stop.r);
}

bool BKE_paint_layers_generator_set_channel_scalars(Material &ma,
                                                    MaterialPaintLayer &row,
                                                    const eMaterialPaintChannel channel,
                                                    const float start,
                                                    const float end)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!std::isfinite(start) || !std::isfinite(end) ||
      !BKE_paint_layers_generator_supported(row))
  {
    return false;
  }
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(channel);
  if (info.is_color || channel == PAINT_MATERIAL_CHANNEL_NORMAL) {
    return false;
  }
  MaterialPaintLayerChannel *record = paint_layer_channel_find(row, channel);
  if (record == nullptr) {
    return false;
  }
  record->value[0] = clamp_f(start, info.value_min, info.value_max);
  record->value[1] = clamp_f(end, info.value_min, info.value_max);
  /* Keep the ramp's outer stops equal to the two ends the RNA properties expose. Its inner stops
   * stay as the user left them. */
  if (ColorBand *ramp = BKE_paint_layers_generator_channel_ramp_ensure(*record)) {
    BKE_paint_layers_generator_channel_ramp_ends_set(
        *ramp, channel, record->value[0], record->value[1]);
    BKE_paint_layers_generator_ramp_edited(ma, ramp);
  }
  BKE_paint_layers_tag_value_edited(ma);
  return true;
}

bool BKE_paint_layers_generator_ramp_edited(Material &ma, const void *data)
{
  if (data == nullptr) {
    return false;
  }
  bool found = false;
  BKE_paint_layers_foreach(
      ma, [&](const MaterialPaintLayer &row, const MaterialPaintLayer * /*parent*/) -> bool {
        const auto test_row = [&](const MaterialPaintLayer &ramp_row) {
          if (ramp_row.ramp != nullptr && ramp_owns_data(ramp_row.ramp->band, data)) {
            found = true;
            return;
          }
          if (ramp_row.gradient != nullptr && ramp_owns_data(ramp_row.gradient->ramp, data)) {
            found = true;
            return;
          }
          for (const int i :
               IndexRange(ramp_row.channels != nullptr ? ramp_row.channels_num : 0))
          {
            const ColorBand *channel_ramp = ramp_row.channels[i].gradient_ramp;
            if (channel_ramp != nullptr && ramp_owns_data(*channel_ramp, data)) {
              found = true;
              return;
            }
          }
        };
        test_row(row);
        generator_laid_row_foreach(row, test_row);
        return !found;
      });
  if (!found) {
    return false;
  }
  /* The ramp reads as uniforms or a band texture in the shader, so a stop or a color edit is data,
   * not a different graph: the kept regeneration copies it into the node storage
   * (#paint_layers_gradient_ramp_sync). Only a change of the shader shape rebuilds. A baked row or
   * folder that contains one still has to be rendered again: the bake reads the ramp's pixels. */
  ma.paint_layers_flag |= MA_PAINT_LAYERS_BAKE_STALE;
  BKE_paint_layers_tag_edited(ma);
  /* After the tag, which clears it: any other edit that follows clears it again, so the kept
   * regeneration only trusts a ramp edit that was the sole reason for it. */
  ma.paint_layers_flag |= MA_PAINT_LAYERS_RAMP_ONLY;
  return true;
}

}  // namespace blender
