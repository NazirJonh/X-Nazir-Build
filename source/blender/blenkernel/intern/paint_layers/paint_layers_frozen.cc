/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * Ownership of the frozen stack snapshot: allocation, size accounting and release, and the predicate
 * that decides whether the snapshot has to be per object.
 */

#include "BKE_paint_layers_frozen.hh"

#include <algorithm>
#include <cstdio>
#include <limits>
#include <memory>

#include "BLI_index_range.hh"
#include "BLI_listbase.h"
#include "BLI_map.hh"
#include "BLI_math_base.h"
#include "BLI_rect.h"
#include "BLI_set.hh"
#include "BLI_span.hh"
#include "BLI_string.h"
#include "BLI_string_ref.hh"
#include "BLI_uuid.h"

#include "MEM_guardedalloc.h"

#include "DNA_ID.h"
#include "DNA_material_types.h"
#include "DNA_mesh_types.h"
#include "DNA_object_types.h"

#include "BKE_idprop.hh"
#include "BKE_image.hh"
#include "BKE_lib_id.hh"
#include "BKE_library.hh"
#include "BKE_main.hh"
#include "BKE_material.hh"
#include "BKE_mesh.hh"
#include "BKE_node.hh"
#include "BKE_node_runtime.hh"
#include "BKE_node_tree_interface.hh"
#include "BKE_node_tree_update.hh"
#include "BKE_object.hh"
#include "BKE_paint.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_composite.hh"
#include "BKE_paint_layers_generate.hh"
#include "BKE_paint_layers_generator.hh"
#include "BKE_paint_layers_gradient_surface.hh"
#include "BKE_paint_layers_node_group.hh"
#include "BKE_paint_layers_source_graph.hh"
#include "BKE_paint_layers_target.hh"
#include "BKE_paint_layers_tile.hh"
#include "BKE_paint_material_composite.hh"
#include "BKE_paint_material_resolve.hh"
#include "BKE_report.hh"

#include "DEG_depsgraph.hh"
#include "DEG_depsgraph_query.hh"

#include "NOD_socket.hh"

#include "DNA_image_types.h"
#include "DNA_node_tree_interface_types.h"
#include "DNA_node_types.h"

/* The one place the set of channels the live generator wires is derived; Frozen must not keep a
 * second copy of that channel list. */
#include "paint_layers_bake_intern.hh"
#include "paint_layers_generate_intern.hh"
#include "paint_layers_intern.hh"

namespace blender {

namespace {
/** Whether any described layer of a channel of \a ma reads the surface's coordinates. Defined with
 * the stepped freeze below; the incremental path builds the same surfaces and asks the same
 * question. */
static bool freeze_stack_needs_surface(const Material &ma, Span<int> channels);
}  // namespace

/* #MaterialPaintLayerFrozen::channels is a DNA array with a literal bound (DNA cannot use the
 * C++ channel count). Keep the two in lockstep at compile time. */
static_assert(PAINT_MATERIAL_CHANNEL_NUM == 18,
              "MaterialPaintLayerFrozen::channels must match PAINT_MATERIAL_CHANNEL_NUM");

bool BKE_paint_layers_is_frozen(const Material &ma)
{
  return (ma.paint_layers_flag & MA_PAINT_LAYERS_FROZEN) != 0;
}

bool BKE_paint_layers_is_freezing(const Material &ma)
{
  return (ma.paint_layers_flag & MA_PAINT_LAYERS_FREEZING) != 0;
}

bool BKE_paint_layers_frozen_source_ready(const Material &ma)
{
  if (!BKE_paint_layers_source_graph_get(ma)) {
    return true;
  }
  if (BKE_paint_layers_source_cache_stale_get(ma)) {
    return false;
  }
  /* Only the channels the graph actually feeds need a cache: Normal, Height, Custom and AO are
   * never adopted from it, and an unlinked Source input reads a neutral constant. */
  PaintLayersSourceChannelFeed feeds[PAINT_MATERIAL_CHANNEL_NUM];
  const int feed_count = BKE_paint_layers_source_graph_feeds_find(
      ma, MutableSpan<PaintLayersSourceChannelFeed>(feeds, PAINT_MATERIAL_CHANNEL_NUM));
  for (int i = 0; i < feed_count; i++) {
    if (BKE_paint_layers_source_cache_image_get(ma, feeds[i].channel) == nullptr) {
      return false;
    }
  }
  return true;
}

bool BKE_paint_layers_frozen_material_row_ready(const Material &ma,
                                                const MaterialPaintLayer &row)
{
  if ((row.flag & MA_PAINT_LAYER_ENABLED) == 0) {
    return true;
  }
  if (BKE_paint_layers_bake_mode_get(row) == MA_PAINT_LAYER_BAKE_NEVER) {
    /* A row that needs a map and never renders one cannot be captured; one that needs none is
     * already complete. */
    return !BKE_paint_layers_material_row_needs_render(ma, row);
  }
  if (BKE_paint_layers_material_row_reads_render(row)) {
    /* A Canvas or narrowed row reads only its rendered maps, so a missing one means the row is not
     * ready. This predicate also covers partial renders and a moved source. */
    return !BKE_paint_layers_material_row_render_forced_wanted(ma, row);
  }
  /* A Live row's source group is what its shader shows; the CPU composite reads the rendered map
   * for each channel the group exposes. A channel the group does not expose is read from its map in
   * both the live graph and the composite, so a missing map shows nothing in either: waiting for it
   * would retry a render that will never create it (seen on the Height channel of a source group
   * that does not feed it), and freeze forever. */
  for (const int channel : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
    if (!BKE_paint_layers_material_channel_needs_render(ma, row, channel) ||
        !paint_layer_material_source_group_channel(ma, row, channel))
    {
      continue;
    }
    if (paint_layer_material_channel_source(
            ma, row, channel, PaintLayerMaterialUse::Composite)
            .kind == PaintLayerMaterialSourceKind::None)
    {
      return false;
    }
  }
  if (paint_layer_material_source_group_channel(ma, row, PAINT_MATERIAL_CHANNEL_ALPHA) &&
      paint_layer_material_coverage_source(ma, row, PaintLayerMaterialUse::Composite).kind ==
          PaintLayerMaterialCoverageKind::Pending)
  {
    return false;
  }
  return true;
}

bool BKE_paint_layers_frozen_material_rows_ready(const Material &ma)
{
  bool ready = true;
  BKE_paint_layers_foreach_source_row(ma, [&](const MaterialPaintLayer &row) {
    if (!BKE_paint_layers_frozen_material_row_ready(ma, row)) {
      ready = false;
      return false;
    }
    return true;
  });
  return ready;
}

bool BKE_paint_layers_frozen_material_rows_need_maps(const Material &ma)
{
  bool need_maps = false;
  BKE_paint_layers_foreach_source_row(ma, [&](const MaterialPaintLayer &row) {
    /* A Live row is evaluated from its source graph by the shader bake; only a row that lays its
     * rendered maps (Canvas or narrowed, whatever its mode) has to wait for one. */
    if ((row.flag & MA_PAINT_LAYER_ENABLED) == 0 ||
        !BKE_paint_layers_material_row_reads_render(row))
    {
      return true;
    }
    if (!BKE_paint_layers_frozen_material_row_ready(ma, row)) {
      need_maps = true;
      return false;
    }
    return true;
  });
  return need_maps;
}

/**
 * Whether a Live Material row's source graph supplies \a channel, the way the shader bake reads it.
 * The CPU description omits such a row while its maps have not landed, so it cannot be used to
 * decide whether a shader bake has anything to write for the channel.
 */
static bool frozen_channel_has_shader_content(const Material &ma, const int channel)
{
  bool found = false;
  BKE_paint_layers_foreach_source_row(ma, [&](const MaterialPaintLayer &row) {
    if ((row.flag & MA_PAINT_LAYER_ENABLED) == 0 ||
        row.source != MA_PAINT_LAYER_SOURCE_MATERIAL || row.material == nullptr ||
        BKE_paint_layers_material_row_reads_render(row))
    {
      return true;
    }
    if (paint_layer_material_source_group_channel(ma, row, channel)) {
      found = true;
      return false;
    }
    return true;
  });
  return found;
}

void BKE_paint_layers_frozen_response_fold(Material &ma)
{
  MaterialPaintLayerFrozen *frozen = BKE_paint_layers_frozen_ensure(ma);
  if (frozen->response_folded) {
    return;
  }
  /* The snapshot keeps the values the material is showing; the deltas are what has to become
   * neutral so no later value sync can move the locked nodes away from the frozen look. */
  frozen->response_bump_strength = BKE_paint_layers_bump_strength(ma);
  frozen->response_bump_distance = BKE_paint_layers_bump_distance(ma);
  frozen->response_normal_strength = BKE_paint_layers_normal_strength(ma);
  frozen->response_folded = 1;
  /* Write the values while the deltas still carry them: #paint_layers_response_nodes_sync reads
   * `1 + delta`, and the response nodes are skipped as a whole once the Frozen flag is set. */
  bke::paint_layers::paint_layers_response_nodes_sync(ma);
  ma.paint_layers_bump_strength_delta = 0.0f;
  ma.paint_layers_bump_distance_delta = 0.0f;
  ma.paint_layers_normal_strength_delta = 0.0f;
}

void BKE_paint_layers_frozen_response_restore(Material &ma)
{
  using namespace bke::paint_layers;
  MaterialPaintLayerFrozen *frozen = ma.paint_layers_frozen;
  if (frozen == nullptr || !frozen->response_folded) {
    return;
  }
  const auto restore_delta = [&](const ePaintLayersResponseValue value, const float stored) {
    const PaintLayersResponseValueInfo *info = bke::paint_layers::paint_layers_response_info(value);
    if (info == nullptr) {
      return;
    }
    bke::paint_layers::response_field_delta(ma, value) =
        clamp_f(stored, 0.0f, info->maximum) - 1.0f;
  };
  restore_delta(PAINT_LAYERS_RESPONSE_BUMP_STRENGTH, frozen->response_bump_strength);
  restore_delta(PAINT_LAYERS_RESPONSE_BUMP_DISTANCE, frozen->response_bump_distance);
  restore_delta(PAINT_LAYERS_RESPONSE_NORMAL_STRENGTH, frozen->response_normal_strength);
  /* Clear the mark before the sync: a second restore is then a no-op, whatever the nodes hold. */
  frozen->response_folded = 0;
  bke::paint_layers::paint_layers_response_nodes_sync(ma);
}

bool BKE_paint_layers_edit_allowed(const Material &ma)
{
  return !BKE_paint_layers_is_frozen(ma) && !BKE_paint_layers_is_freezing(ma);
}

bool BKE_paint_layers_edit_guard(const Material &ma, ReportList *reports)
{
  if (BKE_paint_layers_edit_allowed(ma)) {
    return true;
  }
  if (reports != nullptr) {
    if (BKE_paint_layers_is_freezing(ma)) {
      BKE_report(reports,
                 RPT_ERROR,
                 "Material stack is being frozen. Wait for the freeze to finish or cancel it.");
    }
    else {
      BKE_report(reports, RPT_ERROR, "Material stack is frozen. Turn off Frozen to edit it.");
    }
  }
  return false;
}

MaterialPaintLayerFrozen *BKE_paint_layers_frozen_ensure(Material &ma)
{
  if (ma.paint_layers_frozen == nullptr) {
    ma.paint_layers_frozen = MEM_new<MaterialPaintLayerFrozen>(__func__);
  }
  return ma.paint_layers_frozen;
}

/** The fixed prefix of the object property Frozen's per-object shader reads as its tile shift. */
static constexpr char PAINT_LAYERS_FROZEN_TILE_PREFIX[] = "paint_layer_frozen_tile_";

std::string BKE_paint_layers_frozen_tile_attribute_path(const Material &ma)
{
  return std::string(PAINT_LAYERS_FROZEN_TILE_PREFIX) + paint_layers_material_property_key(ma);
}

/** The `_v` companion that carries the row part of the shift, as in the row bake's own key. */
static constexpr char PAINT_LAYERS_FROZEN_TILE_ROW_SUFFIX[] = "_v";

std::string BKE_paint_layers_frozen_tile_row_attribute_path(const Material &ma)
{
  return BKE_paint_layers_frozen_tile_attribute_path(ma) + PAINT_LAYERS_FROZEN_TILE_ROW_SUFFIX;
}

/** Whether \a object names \a ma in one of its slots, on the object or on its data. */
static bool frozen_object_uses_material(Object &object, const Material &ma)
{
  for (int slot = 1; slot <= object.totcol; slot++) {
    if (BKE_object_material_get(&object, short(slot)) == &ma) {
      return true;
    }
  }
  return false;
}

/** The record of \a object in \a frozen, or null. */
static const MaterialPaintLayerFrozenObject *frozen_object_record_find(
    const MaterialPaintLayerFrozen &frozen, const Object *object)
{
  for (const MaterialPaintLayerFrozenObject &record : frozen.objects) {
    if (record.object == object) {
      return &record;
    }
  }
  return nullptr;
}

void BKE_paint_layers_frozen_objects_collect(Main &bmain,
                                             const Material &ma,
                                             Vector<Object *> &r_objects)
{
  /* Every object of the file, whatever its visibility: hide/render flags can change after the
   * freeze, and an object left out would sample the base tile. Slots are checked on the object and
   * on its data, which is where a shared material assignment lives. */
  for (Object &object : bmain.objects) {
    if (r_objects.contains(&object)) {
      continue;
    }
    if (frozen_object_uses_material(object, ma)) {
      r_objects.append(&object);
    }
  }
}

bool BKE_paint_layers_frozen_object_pending_for(const Material &ma, const Object &ob)
{
  if (!BKE_paint_layers_is_layered(ma) || !BKE_paint_layers_is_frozen(ma)) {
    return false;
  }
  const MaterialPaintLayerFrozen *frozen = ma.paint_layers_frozen;
  if (frozen == nullptr || frozen->scope != PAINT_LAYERS_FROZEN_SCOPE_PER_OBJECT) {
    return false;
  }
  if (!frozen_object_uses_material(const_cast<Object &>(ob), ma)) {
    return false;
  }
  return frozen_object_record_find(*frozen, &ob) == nullptr;
}

bool BKE_paint_layers_frozen_object_pending(const Object &ob)
{
  for (int slot = 1; slot <= ob.totcol; slot++) {
    const Material *ma = BKE_object_material_get(const_cast<Object *>(&ob), short(slot));
    if (ma != nullptr && BKE_paint_layers_frozen_object_pending_for(*ma, ob)) {
      return true;
    }
  }
  return false;
}

int BKE_paint_layers_frozen_pending_objects_count(const Main &bmain, const Material &ma)
{
  if (!BKE_paint_layers_is_layered(ma) || !BKE_paint_layers_is_frozen(ma) ||
      ma.paint_layers_frozen == nullptr ||
      ma.paint_layers_frozen->scope != PAINT_LAYERS_FROZEN_SCOPE_PER_OBJECT)
  {
    return 0;
  }
  int count = 0;
  for (const Object &ob : bmain.objects) {
    if (BKE_paint_layers_frozen_object_pending_for(ma, ob)) {
      count++;
    }
  }
  return count;
}

bool BKE_paint_layers_frozen_object_can_receive(const Object &ob)
{
  return ID_IS_EDITABLE(&ob.id) && !ID_IS_OVERRIDE_LIBRARY(&ob.id) && ob.type == OB_MESH &&
         ob.data != nullptr && GS(ob.data->name) == ID_ME;
}

int BKE_paint_layers_frozen_blocked_objects_count(const Main &bmain, const Material &ma)
{
  if (!BKE_paint_layers_is_layered(ma) || !BKE_paint_layers_is_frozen(ma) ||
      ma.paint_layers_frozen == nullptr ||
      ma.paint_layers_frozen->scope != PAINT_LAYERS_FROZEN_SCOPE_PER_OBJECT)
  {
    return 0;
  }
  int count = 0;
  for (const Object &ob : bmain.objects) {
    if (!BKE_paint_layers_frozen_object_can_receive(ob) &&
        BKE_paint_layers_frozen_object_pending_for(ma, ob))
    {
      count++;
    }
  }
  return count;
}

void BKE_paint_layers_frozen_free_data(Material &ma)
{
  MaterialPaintLayerFrozen *frozen = ma.paint_layers_frozen;
  if (frozen == nullptr) {
    return;
  }
  /* The tree and the channel images are ID references owned by someone else on this path. Null
   * them so this snapshot cannot free them later, then release only the owned sub-data. */
  frozen->tree = nullptr;
  for (MaterialPaintLayerFrozenChannel &channel : frozen->channels) {
    channel.image = nullptr;
  }
  /* The object records are owned nodes with no ID users (their #Object is the object's own ID). */
  MaterialPaintLayerFrozenObject *record = static_cast<MaterialPaintLayerFrozenObject *>(
      frozen->objects.first);
  while (record != nullptr) {
    MaterialPaintLayerFrozenObject *next = static_cast<MaterialPaintLayerFrozenObject *>(
        record->next);
    MEM_delete(record);
    record = next;
  }
  BLI_listbase_clear(&frozen->objects);
  MEM_delete(frozen);
  ma.paint_layers_frozen = nullptr;
}

void BKE_paint_layers_frozen_clear(Main &bmain, Material &ma)
{
  MaterialPaintLayerFrozen *frozen = ma.paint_layers_frozen;
  if (frozen == nullptr) {
    return;
  }
  /* The tree owns its nodes' references to the channel images, so release it first: a tree freed
   * after its images would walk pointers to already-freed IDs. */
  if (frozen->tree != nullptr) {
    BKE_id_free(&bmain, frozen->tree);
  }
  /* A damaged snapshot may name the same image from two channels; the collector de-duplicates so
   * an Unfreeze frees each image once instead of once per alias. */
  Vector<Image *> images;
  BKE_paint_layers_frozen_images_collect(ma, images);
  for (Image *image : images) {
    BKE_id_free(&bmain, image);
  }
  BKE_paint_layers_frozen_free_data(ma);
}

void BKE_paint_layers_frozen_instance_bind(Material &ma, bNodeTree &tree)
{
  if (ma.nodetree == nullptr) {
    return;
  }
  bNode *instance = bke::paint_layers::instance_find(ma, ma.paint_layers_owner_uid);
  if (instance == nullptr || instance->id == &tree.id) {
    return;
  }
  if (instance->id != nullptr) {
    id_us_min(instance->id);
  }
  instance->id = &tree.id;
  id_us_plus(instance->id);
  BKE_ntree_update_tag_node_property(ma.nodetree, instance);
}

namespace {

/** The bytes one float RGBA texel takes: the storage every frozen channel image is written with. */
constexpr uint64_t FROZEN_TEXEL_BYTES = 4 * 4;

/** The bytes one byte RGBA texel takes: the storage a byte frozen channel image uses. */
constexpr uint64_t FROZEN_BYTE_TEXEL_BYTES = 4;

/**
 * Rows one worker step composites before it releases the main thread. Large channels are split into
 * bands so the UI can redraw and the cancel flag is checked at a bounded interval instead of after
 * a whole 4K/8K channel composite.
 */
constexpr int FROZEN_COMPOSITE_BAND_ROWS = 256;

/**
 * Whether the channel image is stored as float rather than byte: a continuous value the shader reads
 * at full precision. It is the same rule the row bakes use -- #MaterialPaintChannelInfo::map_float
 * (Height) and #MaterialPaintChannelInfo::bake_float (every factor and Normal) -- so a frozen map
 * and the map the stack would have written have the same storage.
 */
static bool frozen_channel_is_float(const MaterialPaintChannelInfo &info)
{
  return info.map_float || info.bake_float;
}

/**
 * The output interface socket of \a tree named \a name, or null. The frozen tree copies the live
 * tree's interface, so this is the same lookup the frozen builder uses to find each channel's
 * `Result <ui_name>` output. \a tree must have a valid interface cache.
 */
static const bNodeTreeInterfaceSocket *frozen_interface_output_find(const bNodeTree &tree,
                                                                   const char *name)
{
  for (const bNodeTreeInterfaceSocket *socket : tree.interface_outputs()) {
    if (socket->name != nullptr && STREQ(socket->name, name)) {
      return socket;
    }
  }
  return nullptr;
}

/**
 * The size the composite of \a channel is described at, as #BKE_paint_layers_composite_image will
 * require of the destination. Falls back to the material's canvas when the description carries no
 * readable dimensions (a flat, map-less stack), then to the same 1024 "Scene Default" the stack's
 * other canvas readers use. False only when the description names a non-square map.
 */
static bool frozen_channel_dimensions(const Material &ma, const int channel, int &r_size)
{
  Vector<PaintMaterialCompositeImageLayer> layers;
  if (BKE_paint_layers_composite_image_layers(ma, channel, layers, /*describe_only=*/true)) {
    int width = 0;
    int height = 0;
    if (BKE_paint_material_composite_stack_dimensions(layers, width, height)) {
      if (width > 0 && width == height) {
        r_size = width;
        return true;
      }
      return false;
    }
  }
  const int canvas = int(ma.paint_layers_image_size);
  if (canvas > 0) {
    r_size = canvas;
    return true;
  }
  /* Zero is RNA's "Scene Default", the same fallback the stack's other canvas readers use. */
  r_size = 1024;
  return true;
}

/**
 * Whether \a image carries the tile block \a record names. A per-object shader samples the block
 * through the object's tile shift, so a block origin that is not in the image's UDIM grid would
 * read an empty tile.
 */
static bool frozen_image_has_tile(const Image &image, const int tile[2])
{
  if (image.source != IMA_SRC_TILED) {
    return false;
  }
  /* UDIM names ten columns, and the block origin is a column/row pair, not an arbitrary tile. */
  if (tile[0] < 0 || tile[0] >= 10 || tile[1] < 0) {
    return false;
  }
  const int tile_number = PAINT_TILE_NUMBER_BASE + tile[0] + 10 * tile[1];
  for (const ImageTile &image_tile : image.tiles) {
    if (image_tile.tile_number == tile_number) {
      return true;
    }
  }
  return false;
}

/** The tile edge a channel was written with, falling back to the snapshot's own size. */
static uint64_t frozen_channel_size(const int channel_size, const int16_t snapshot_size)
{
  if (channel_size > 0) {
    return uint64_t(channel_size);
  }
  return snapshot_size > 0 ? uint64_t(snapshot_size) : 0;
}

/** Whether \a ma is object-dependent because an object of \a objects carries a per-object mask
 * record for its owner uid (section 2 of the design checks this beside the stack walk). */
static bool frozen_objects_carry_mask_record(const Material &ma, const Span<Object *> objects)
{
  if (BLI_uuid_is_nil(ma.paint_layers_owner_uid)) {
    return false;
  }
  for (const Object *object : objects) {
    for (const ObjectPaintLayerMask &record : object->paint_layer_masks) {
      if (BLI_uuid_equal(record.owner_uid, ma.paint_layers_owner_uid)) {
        return true;
      }
    }
  }
  return false;
}

/** Set the integer property \a path of \a object_mut to \a value; true when it changed. */
static bool frozen_tile_property_int_set(Object &object_mut, const char *path, const int value)
{
  IDProperty *properties = IDP_EnsureProperties(&object_mut.id);
  IDProperty *property = IDP_GetPropertyFromGroup(properties, path);
  if (property == nullptr) {
    IDP_AddToGroup(properties, IDP_NewInt(value, path));
    return true;
  }
  if (property->type != IDP_INT || IDP_int_get(property) == value) {
    return false;
  }
  IDP_int_set(property, value);
  return true;
}

/** Remove the single property \a name from \a object_mut; true when there was one. */
static bool frozen_tile_property_remove(Object &object_mut, const char *name)
{
  IDProperty *properties = IDP_GetProperties(&object_mut.id);
  if (properties == nullptr) {
    return false;
  }
  IDProperty *property = IDP_GetPropertyFromGroup(properties, name);
  if (property == nullptr) {
    return false;
  }
  IDP_FreeFromGroup(properties, property);
  return true;
}

/**
 * Write the frozen tile shift of \a object into the two frozen properties. Frozen's own key, not
 * the row bake's: a freeze never touches the ordinary row-bake shifts.
 */
static void frozen_tile_object_shift_set(const Object &object,
                                         const char *path,
                                         const char *row_path,
                                         const int shift_x,
                                         const int shift_y)
{
  const Object *original = DEG_get_original(&object);
  Object *object_mut = const_cast<Object *>(original != nullptr ? original : &object);
  const bool changed_x = frozen_tile_property_int_set(*object_mut, path, shift_x);
  const bool changed_y = frozen_tile_property_int_set(*object_mut, row_path, shift_y);
  if (changed_x || changed_y) {
    /* The shader reads the properties through Attribute nodes: let the depsgraph copy them. */
    DEG_id_tag_update(&object_mut->id, ID_RECALC_SHADING);
  }
}

/**
 * Remove the frozen tile shift from every object the current snapshot records, and only that.
 * Unfreeze calls it before the snapshot is freed; a freeze that replaces a leftover snapshot calls
 * it so a partial build leaves no property behind.
 */
static void frozen_object_tile_properties_remove(const Material &ma)
{
  const MaterialPaintLayerFrozen *frozen = ma.paint_layers_frozen;
  if (frozen == nullptr || frozen->objects.first == nullptr) {
    return;
  }
  const std::string path = BKE_paint_layers_frozen_tile_attribute_path(ma);
  const std::string row_path = BKE_paint_layers_frozen_tile_row_attribute_path(ma);
  for (const MaterialPaintLayerFrozenObject &record : frozen->objects) {
    if (record.object == nullptr) {
      continue;
    }
    const Object *original = DEG_get_original(record.object);
    Object *object_mut = const_cast<Object *>(original != nullptr ? original : record.object);
    const bool removed_x = frozen_tile_property_remove(*object_mut, path.c_str());
    const bool removed_y = frozen_tile_property_remove(*object_mut, row_path.c_str());
    if (removed_x || removed_y) {
      DEG_id_tag_update(&object_mut->id, ID_RECALC_SHADING);
    }
  }
}

/** One occupied rectangle of the UDIM block grid. */
struct FrozenTileRect {
  int x = 0;
  int y = 0;
  int w = 1;
  int h = 1;
};

/**
 * The block size of \a record in tiles. The persisted size is the authority; a record written
 * before #MaterialPaintLayerFrozenObject::block_size existed (or a damaged one) derives the size
 * from the object's current UV bounds, and falls back to one tile when the object or its mesh is
 * gone: a conservative answer that only makes the free search more careful.
 */
static void frozen_record_block_size(const MaterialPaintLayerFrozenObject &record, int r_size[2])
{
  if (record.block_size[0] > 0 && record.block_size[1] > 0) {
    r_size[0] = record.block_size[0];
    r_size[1] = record.block_size[1];
    return;
  }
  r_size[0] = 1;
  r_size[1] = 1;
  const Object *object = record.object;
  if (object == nullptr || object->type != OB_MESH || object->data == nullptr ||
      GS(object->data->name) != ID_ME)
  {
    return;
  }
  const Mesh &mesh = *id_cast<const Mesh *>(object->data);
  const StringRefNull uv_name = BKE_paint_layers_gradient_uv_map_name(mesh);
  bool outside_udim = false;
  const Vector<int> uv_tiles = BKE_paint_layers_gradient_surface_uv_tiles(
      mesh, uv_name.c_str(), outside_udim);
  if (outside_udim || uv_tiles.is_empty()) {
    return;
  }
  int uv_min[2] = {10, 10};
  int uv_max[2] = {0, 0};
  for (const int tile : uv_tiles) {
    const int column = (tile - PAINT_TILE_NUMBER_BASE) % 10;
    const int row = (tile - PAINT_TILE_NUMBER_BASE) / 10;
    uv_min[0] = std::min(uv_min[0], column);
    uv_min[1] = std::min(uv_min[1], row);
    uv_max[0] = std::max(uv_max[0], column);
    uv_max[1] = std::max(uv_max[1], row);
  }
  r_size[0] = uv_max[0] - uv_min[0] + 1;
  r_size[1] = uv_max[1] - uv_min[1] + 1;
}

/**
 * Find an origin for a \a size block that overlaps none of \a occupied, stays inside the ten-column
 * grid and keeps the used plus new tile count within #BAKE_TILE_BLOCK_TILES_MAX. The first row
 * starts at column one, so a new block does not take tile 1001: it may be the snapshot's reserved
 * empty fallback, or the first object's block in a one-object snapshot. Later rows may use column
 * zero, matching the shelf packing of #paint_layers_bake_targets_blocks_assign.
 */
static bool frozen_block_find_free(const Span<FrozenTileRect> occupied,
                                   const int size[2],
                                   int r_origin[2])
{
  constexpr int columns = 10;
  const int w = size[0];
  const int h = size[1];
  if (w <= 0 || h <= 0 || w > columns || h > columns) {
    return false;
  }
  int tiles_used = 0;
  for (const FrozenTileRect &rect : occupied) {
    tiles_used += std::max(rect.w, 0) * std::max(rect.h, 0);
  }
  if (tiles_used + w * h > 100) {
    return false;
  }
  for (int row = 0; row + h <= columns; row++) {
    const int first_column = (row == 0) ? 1 : 0;
    for (int column = first_column; column + w <= columns; column++) {
      bool free = true;
      for (const FrozenTileRect &rect : occupied) {
        /* Half-open rectangle intersection. */
        if (column < rect.x + rect.w && rect.x < column + w && row < rect.y + rect.h &&
            rect.y < row + h)
        {
          free = false;
          break;
        }
      }
      if (free) {
        r_origin[0] = column;
        r_origin[1] = row;
        return true;
      }
    }
  }
  return false;
}

}  // namespace

bool BKE_paint_layers_frozen_validate(const Material &ma)
{
  /* Backend-agnostic by construction: the CPU composite and the shader bake both fill the same
   * #MaterialPaintLayerFrozen (one image per wired channel, one frozen tree, optional object
   * records). Nothing here reads how the pixels were produced, so a snapshot validates the same
   * whether it was frozen by a window (shader) or a background script (CPU). */
  if (!BKE_paint_layers_is_layered(ma) || !BKE_paint_layers_is_frozen(ma)) {
    return false;
  }
  const MaterialPaintLayerFrozen *frozen = ma.paint_layers_frozen;
  if (frozen == nullptr || frozen->tree == nullptr) {
    return false;
  }

  /* Two channels must never name one image: #BKE_paint_layers_frozen_clear frees every channel
   * image once, and an alias would make it free the same ID twice on Unfreeze. A damaged file can
   * carry one, so reject the snapshot here and let after_load drop it. */
  Set<const Image *> channel_images;
  for (const MaterialPaintLayerFrozenChannel &channel : frozen->channels) {
    if (channel.image == nullptr) {
      continue;
    }
    if (channel_images.contains(channel.image)) {
      return false;
    }
    channel_images.add(channel.image);
  }

  /* The instance is what renders: a snapshot the material's stack instance does not read would
   * leave the live tree in charge while the flag claims Frozen. */
  const bNode *instance = bke::paint_layers::instance_find(ma, ma.paint_layers_owner_uid);
  if (instance == nullptr || instance->id != &frozen->tree->id) {
    return false;
  }

  /* The snapshot names the stack description it was taken from. A mismatch means the stack moved
   * under the snapshot (an external edit, a damaged file, a copy that kept the source's hash), so
   * the pixels can no longer be trusted as "the stack at freeze time". */
  const Vector<int> wired_channels = bke::paint_layers::paint_layers_wired_channels(ma);
  const uint64_t stored_hash = uint64_t(frozen->stack_hash[0]) |
                               (uint64_t(frozen->stack_hash[1]) << 32);
  if (stored_hash != bke::paint_layers::paint_layers_root_topology_hash(ma, wired_channels)) {
    return false;
  }

  /* Every channel the live generator would route into the Principled needs its image and the
   * `Result <name>` output the frozen builder wires it into. The live set comes from the generator
   * itself, not from a second channel list here; Custom and AO are the two
   * #wire_instance_to_material deliberately leaves unwired. */
  bNodeTree &frozen_tree = *frozen->tree;
  frozen_tree.ensure_interface_cache();
  for (const int channel : wired_channels) {
    if (!bke::paint_layers::paint_layers_channel_is_wired(channel)) {
      continue;
    }
    if (channel < 0 || channel >= PAINT_MATERIAL_CHANNEL_NUM) {
      return false;
    }
    const MaterialPaintLayerFrozenChannel &frozen_channel = frozen->channels[channel];
    if (frozen_channel.image == nullptr || frozen_channel.size <= 0 ||
        frozen_channel.size_y <= 0)
    {
      return false;
    }
    const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
        eMaterialPaintChannel(channel));
    char result_name[64];
    SNPRINTF(result_name, "Result %s", info.ui_name);
    if (frozen_interface_output_find(frozen_tree, result_name) == nullptr) {
      return false;
    }
    int image_size_x = 0;
    int image_size_y = 0;
    BKE_image_get_size(frozen_channel.image, nullptr, &image_size_x, &image_size_y);
    if ((frozen_channel.size > 0 && image_size_x != frozen_channel.size) ||
        image_size_y != frozen_channel.size_y)
    {
      return false;
    }
  }

  if (frozen->scope != PAINT_LAYERS_FROZEN_SCOPE_PER_OBJECT) {
    return true;
  }

  /* A per-object snapshot is only renderable when every object has a tile block and every channel
   * image carries it. Zero records is the "per object with nothing to freeze" state the freeze
   * pipeline refuses; a loaded file must not keep it frozen. */
  if (frozen->objects.first == nullptr) {
    return false;
  }
  for (const MaterialPaintLayerFrozenObject &record : frozen->objects) {
    /* The object is the record's identity: a null one would sample a block nobody owns. */
    if (record.object == nullptr) {
      return false;
    }
    for (const MaterialPaintLayerFrozenChannel &channel : frozen->channels) {
      if (channel.image == nullptr) {
        continue;
      }
      if (!frozen_image_has_tile(*channel.image, record.tile)) {
        return false;
      }
    }
  }
  return true;
}

/**
 * Point the material's instance off the snapshot's tree, back at the live tree when there is one.
 * Called when the snapshot is being dropped at load time or when a freeze fails after the instance
 * was already swapped onto the frozen tree: the live tree is either current or about to be rebuilt
 * (the caller sets #MA_PAINT_LAYERS_REGEN), and the regeneration repoints the instance itself when
 * even the live tree has to be recreated. The instance's ID user moves with the pointer: the
 * snapshot's tree loses the user the instance held, and the live tree gains one.
 */
static void frozen_instance_detach(Material &ma, const MaterialPaintLayerFrozen &frozen)
{
  if (ma.nodetree == nullptr || frozen.tree == nullptr) {
    return;
  }
  bNode *instance = bke::paint_layers::instance_find(ma, ma.paint_layers_owner_uid);
  if (instance == nullptr || instance->id != &frozen.tree->id) {
    return;
  }
  if (instance->id != nullptr) {
    id_us_min(instance->id);
  }
  instance->id = (ma.paint_layers_tree != nullptr) ? &ma.paint_layers_tree->id : nullptr;
  if (instance->id != nullptr) {
    id_us_plus(instance->id);
  }
  BKE_ntree_update_tag_node_property(ma.nodetree, instance);
}

bool BKE_paint_layers_frozen_freeze_object(Main & /*bmain*/,
                                           Material &ma,
                                           Object &ob,
                                           ReportList *reports)
{
  if (!BKE_paint_layers_is_layered(ma)) {
    BKE_report(reports, RPT_ERROR, "Only a Stack Layers material can hold frozen tiles");
    return false;
  }
  if (!BKE_paint_layers_is_frozen(ma)) {
    BKE_report(reports, RPT_ERROR, "The material stack is not frozen");
    return false;
  }
  MaterialPaintLayerFrozen *frozen = ma.paint_layers_frozen;
  if (frozen == nullptr || frozen->scope != PAINT_LAYERS_FROZEN_SCOPE_PER_OBJECT) {
    BKE_report(reports,
               RPT_ERROR,
               "The frozen snapshot has no per-object tile blocks to add an object to");
    return false;
  }
  if (!ID_IS_EDITABLE(&ma.id) || ID_IS_OVERRIDE_LIBRARY(&ma.id)) {
    BKE_report(reports, RPT_ERROR, "A linked material cannot receive frozen object tiles");
    return false;
  }
  /* A damaged snapshot is not a base to grow: a new block would land next to data that does not
   * render. The load-time validation would clear it, so refuse rather than mix states. */
  if (!BKE_paint_layers_frozen_validate(ma)) {
    BKE_report(reports, RPT_ERROR, "The frozen snapshot is damaged and cannot take another object");
    return false;
  }
  if (!ID_IS_EDITABLE(&ob.id) || ID_IS_OVERRIDE_LIBRARY(&ob.id)) {
    BKE_report(reports,
               RPT_ERROR,
               "The object is linked or overridden and cannot store a frozen tile shift");
    return false;
  }
  if (ob.type != OB_MESH || ob.data == nullptr || GS(ob.data->name) != ID_ME) {
    BKE_report(reports, RPT_ERROR, "The object has no UV surface for a per-object frozen stack");
    return false;
  }
  /* The record is the object's identity; an object that no longer names the material has no block
   * to own, and one that already has a record is not pending. */
  if (!frozen_object_uses_material(ob, ma)) {
    BKE_report(reports, RPT_ERROR, "The object does not use this material");
    return false;
  }
  if (frozen_object_record_find(*frozen, &ob) != nullptr) {
    BKE_report(reports, RPT_ERROR, "The object already has a frozen tile");
    return false;
  }

  const Mesh &mesh = *id_cast<const Mesh *>(ob.data);
  PaintLayersBakeTarget target;
  target.object = &ob;
  target.mesh = &mesh;
  const StringRefNull uv_name = BKE_paint_layers_gradient_uv_map_name(mesh);
  target.uv_map_name = uv_name.c_str();
  bool outside_udim = false;
  target.uv_tiles = BKE_paint_layers_gradient_surface_uv_tiles(
      mesh, target.uv_map_name, outside_udim);
  if (outside_udim) {
    BKE_report(reports, RPT_ERROR, "The object's UVs lie outside the UDIM grid");
    return false;
  }
  int uv_min[2] = {10, 10};
  int uv_max[2] = {0, 0};
  for (const int tile : target.uv_tiles) {
    const int column = (tile - PAINT_TILE_NUMBER_BASE) % 10;
    const int row = (tile - PAINT_TILE_NUMBER_BASE) / 10;
    uv_min[0] = std::min(uv_min[0], column);
    uv_min[1] = std::min(uv_min[1], row);
    uv_max[0] = std::max(uv_max[0], column);
    uv_max[1] = std::max(uv_max[1], row);
  }
  if (target.uv_tiles.is_empty()) {
    /* The tile helper answers the base tile for a mesh without a UV map, so this is defensive; keep
     * the block route instead of the single-tile fallback of #bake_target_tile_pairs. */
    target.uv_tiles.append(PAINT_TILE_NUMBER_BASE);
    uv_min[0] = uv_min[1] = 0;
    target.block_size[0] = target.block_size[1] = 1;
  }
  else {
    target.block_size[0] = uv_max[0] - uv_min[0] + 1;
    target.block_size[1] = uv_max[1] - uv_min[1] + 1;
  }
  target.uv_tile_min[0] = uv_min[0];
  target.uv_tile_min[1] = uv_min[1];

  /* The rectangles the existing records own: their persisted block size, or the UV bounds of a
   * record written before block_size existed. */
  Vector<FrozenTileRect> occupied;
  for (const MaterialPaintLayerFrozenObject &record : frozen->objects) {
    int size[2];
    frozen_record_block_size(record, size);
    FrozenTileRect rect;
    rect.x = record.tile[0];
    rect.y = record.tile[1];
    rect.w = size[0];
    rect.h = size[1];
    occupied.append(rect);
  }
  int origin[2];
  if (!frozen_block_find_free(occupied, target.block_size, origin)) {
    BKE_report(reports,
               RPT_ERROR,
               "No free UDIM block is left in the frozen snapshot for this object");
    return false;
  }
  target.block_origin[0] = origin[0];
  target.block_origin[1] = origin[1];

  /* The channel images are shared by every record: the new block has to land in each of them. */
  Vector<int> channels;
  for (const int channel : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
    const Image *image = frozen->channels[channel].image;
    if (image == nullptr) {
      continue;
    }
    if (image->source != IMA_SRC_TILED) {
      BKE_report(reports, RPT_ERROR, "A frozen channel image is not a tiled map");
      return false;
    }
    channels.append(channel);
  }
  if (channels.is_empty()) {
    BKE_report(reports, RPT_ERROR, "The frozen snapshot has no channel image to write into");
    return false;
  }

  Vector<int> block_tiles;
  for (const int row : IndexRange(target.block_size[1])) {
    for (const int column : IndexRange(target.block_size[0])) {
      block_tiles.append(PAINT_TILE_NUMBER_BASE + (origin[0] + column) + 10 * (origin[1] + row));
    }
  }

  /* Tiles this call created, so a later failure can take exactly them back. A tile that already
   * existed is left in place: no record points at this block yet, so an unused leftover cannot be
   * sampled. */
  struct CreatedTile {
    Image *image;
    int number;
  };
  Vector<CreatedTile> created;
  const auto rollback = [&]() {
    for (const CreatedTile &tile : created) {
      ImageTile *image_tile = BKE_image_get_tile(tile.image, tile.number);
      if (image_tile != nullptr) {
        BKE_image_remove_tile(tile.image, image_tile);
      }
    }
    created.clear();
  };

  for (const int channel : channels) {
    Image &image = *frozen->channels[channel].image;
    const int size_x = frozen->channels[channel].size > 0 ? frozen->channels[channel].size :
                                                            int(frozen->size);
    const int size_y = frozen->channels[channel].size_y > 0 ? frozen->channels[channel].size_y :
                                                              int(frozen->size_y);
    if (size_x <= 0 || size_y <= 0) {
      rollback();
      BKE_report(reports, RPT_ERROR, "A frozen channel image has no tile size");
      return false;
    }
    for (const int tile_number : block_tiles) {
      if (BKE_image_get_tile(&image, tile_number) != nullptr) {
        continue;
      }
      if (!BKE_paint_layers_map_coverage_tile_ensure(image, tile_number, size_x, size_y)) {
        rollback();
        BKE_report(reports, RPT_ERROR, "A frozen channel image tile could not be created");
        return false;
      }
      created.append({&image, tile_number});
    }
  }

  const Vector<PaintLayersBakeTilePair> pairs = bake_target_tile_pairs(target, 0);
  /* An Object/Generated generator reads the object's coordinates, which only the surface carries;
   * without it the composite would read the texel's UV and lay a wrong (often flat) row. Build the
   * surfaces this block needs once, on this (main) thread, before the channels read them. */
  Map<int, std::shared_ptr<const PaintMaterialCompositeSurface>> pair_surfaces;
  if (freeze_stack_needs_surface(ma, channels)) {
    if (ob.modifiers.first != nullptr) {
      /* Same limitation as the bulk preparation: this entry point has no evaluated mesh, so the
       * surface describes the original geometry. */
      BKE_reportf(reports,
                  RPT_WARNING,
                  "Object %s has modifiers; its frozen Object/Generated surface is built from the "
                  "original mesh and may not match the evaluated view",
                  ob.id.name + 2);
    }
    int surface_size = 0;
    for (const int channel : channels) {
      surface_size = std::max(surface_size,
                              frozen->channels[channel].size > 0 ?
                                  int(frozen->channels[channel].size) :
                                  int(frozen->size));
    }
    const int padding = BKE_paint_composite_island_padding(surface_size);
    bool need_generated = false;
    BKE_paint_layers_foreach(
        ma, [&](const MaterialPaintLayer &row, const MaterialPaintLayer * /*parent*/) {
          if (BKE_paint_layers_generator_subtree_holds_generated(row)) {
            need_generated = true;
            return false;
          }
          return true;
        });
    for (const PaintLayersBakeTilePair &pair : pairs) {
      std::shared_ptr<const PaintMaterialCompositeSurface> surface =
          BKE_paint_layers_gradient_surface_build(ob,
                                                  *target.mesh,
                                                  target.uv_map_name,
                                                  surface_size,
                                                  padding,
                                                  need_generated,
                                                  pair.uv_tile);
      if (surface != nullptr) {
        pair_surfaces.add(pair.uv_tile, std::move(surface));
      }
    }
    if (pair_surfaces.is_empty()) {
      BKE_reportf(reports,
                  RPT_WARNING,
                  "The object surface for the frozen snapshot could not be built; its "
                  "Object/Generated generators use the UV approximation");
    }
  }
  for (const int channel : channels) {
    Image &image = *frozen->channels[channel].image;
    const int size_x = frozen->channels[channel].size > 0 ? frozen->channels[channel].size :
                                                            int(frozen->size);
    const int size_y = frozen->channels[channel].size_y > 0 ? frozen->channels[channel].size_y :
                                                              int(frozen->size_y);
    for (const PaintLayersBakeTilePair &pair : pairs) {
      std::shared_ptr<const PaintMaterialCompositeSurface> surface;
      if (const std::shared_ptr<const PaintMaterialCompositeSurface> *found =
              pair_surfaces.lookup_ptr(pair.uv_tile))
      {
        surface = *found;
      }
      /* The recorded channel size is the canvas for a channel whose stack has no map-backed layer
       * to describe one (a Fill-only channel), so the composite never guesses. */
      if (!BKE_paint_layers_composite_image(ma,
                                            channel,
                                            image,
                                            nullptr,
                                            reports,
                                            pair.image_tile,
                                            &ob,
                                            pair.uv_tile,
                                            size_x,
                                            size_y,
                                            surface))
      {
        rollback();
        BKE_report(reports, RPT_ERROR, "Could not composite the object into the frozen snapshot");
        return false;
      }
    }
  }

  /* Every fallible step has passed: the record, the shift and the shading tag commit together. */
  auto *record = MEM_new<MaterialPaintLayerFrozenObject>(__func__);
  record->object = &ob;
  record->tile[0] = origin[0];
  record->tile[1] = origin[1];
  record->block_size[0] = target.block_size[0];
  record->block_size[1] = target.block_size[1];
  BLI_addtail(&frozen->objects, record);

  const std::string path = BKE_paint_layers_frozen_tile_attribute_path(ma);
  const std::string row_path = BKE_paint_layers_frozen_tile_row_attribute_path(ma);
  frozen_tile_object_shift_set(ob,
                               path.c_str(),
                               row_path.c_str(),
                               origin[0] - target.uv_tile_min[0],
                               origin[1] - target.uv_tile_min[1]);
  DEG_id_tag_update(&ma.id, ID_RECALC_SHADING);
  return true;
}

void BKE_paint_layers_frozen_after_load(Material &ma)
{
  /* A linked or override material's snapshot belongs to another file: validate nothing and write
   * nothing back into it. Reading it is the library's job; this session must not repair it in
   * memory and silently diverge from the library. */
  if (!ID_IS_EDITABLE(&ma.id) || ID_IS_OVERRIDE_LIBRARY(&ma.id)) {
    return;
  }
  MaterialPaintLayerFrozen *frozen = ma.paint_layers_frozen;
  const bool was_frozen = BKE_paint_layers_is_frozen(ma);

  /* A file written before the snapshot was persisted, or one whose flag was lost (an interrupted
   * freeze): neither has an authoritative snapshot. A leftover one is released so it cannot be
   * picked up by a later freeze as if it were current. */
  if (frozen == nullptr || !was_frozen) {
    ma.paint_layers_flag &= ~(MA_PAINT_LAYERS_FROZEN | MA_PAINT_LAYERS_FREEZING);
    if (frozen != nullptr) {
      frozen_instance_detach(ma, *frozen);
      /* A file can carry a snapshot without its flag (an interrupted build). Any response values it
       * folded are restored first, like the damaged-snapshot path below: the saved deltas are the
       * zeroes freeze wrote, so releasing the snapshot without the restore would change the live
       * look. The flag is already clear, which is what lets the sync write the nodes again. */
      BKE_paint_layers_frozen_response_restore(ma);
      BKE_paint_layers_frozen_free_data(ma);
    }
    if (was_frozen) {
      /* The flag claimed a snapshot that is not there; the live stack has to be built again. */
      ma.paint_layers_flag |= MA_PAINT_LAYERS_REGEN;
    }
    return;
  }

  /* An object record is the persistent identity its tile block was made for. A record whose object
   * did not survive the load, or that was reassigned away from this material, would sample a block
   * that no longer belongs to it: drop it. */
  MaterialPaintLayerFrozenObject *record = static_cast<MaterialPaintLayerFrozenObject *>(
      frozen->objects.first);
  while (record != nullptr) {
    MaterialPaintLayerFrozenObject *next = static_cast<MaterialPaintLayerFrozenObject *>(
        record->next);
    if (record->object == nullptr || !frozen_object_uses_material(*record->object, ma)) {
      BLI_remlink(&frozen->objects, record);
      MEM_delete(record);
    }
    record = next;
  }

  /* A valid snapshot is what renders; the live stack stays untouched. The backend that produced
   * the pixels is irrelevant from here on: CPU and shader snapshots have the same DNA shape. */
  if (BKE_paint_layers_frozen_validate(ma)) {
    return;
  }

  /* A damaged snapshot never renders. The flag goes first, so no guard or tag can see a frozen
   * material without data, then the response values the snapshot folded are restored (the deltas it
   * saved are the zeroes freeze wrote) and the snapshot is released with the live stack rebuild
   * scheduled: a missing frozen tree, a missing channel image, or a per-object snapshot that lost
   * every record all wait for a later freeze rather than being repaired with a second tree here. */
  ma.paint_layers_flag &= ~(MA_PAINT_LAYERS_FROZEN | MA_PAINT_LAYERS_FREEZING);
  const int previous_pass = int(frozen->view_pass_prev);
  frozen_instance_detach(ma, *frozen);
  BKE_paint_layers_frozen_response_restore(ma);
  BKE_paint_layers_frozen_free_data(ma);
  ma.paint_layers_flag |= MA_PAINT_LAYERS_REGEN;
  /* The dropped snapshot no longer forces Combined: give the remembered pass back, as unfreeze
   * does, so a damaged file does not silently keep the frozen pass. */
  if (previous_pass != PAINT_LAYER_PASS_COMBINED &&
      BKE_paint_layers_view_pass_set(ma, previous_pass))
  {
    BKE_paint_layers_view_pass_sync(nullptr, ma);
  }
}

void BKE_paint_layers_frozen_images_collect(const Material &ma, Vector<Image *> &r_images)
{
  const MaterialPaintLayerFrozen *frozen = ma.paint_layers_frozen;
  if (frozen == nullptr) {
    return;
  }
  /* The channel images are shared by every object record, so the records contribute nothing here.
   * A channel the snapshot does not carry (Custom, AO) is null and is skipped. */
  for (const MaterialPaintLayerFrozenChannel &channel : frozen->channels) {
    if (channel.image == nullptr || r_images.contains(channel.image)) {
      continue;
    }
    r_images.append(channel.image);
  }
}

uint64_t BKE_paint_layers_frozen_size_bytes(const Material &ma)
{
  const MaterialPaintLayerFrozen *frozen = ma.paint_layers_frozen;
  if (frozen == nullptr) {
    return 0;
  }
  /* One RGBA texel per channel image, in the channel's own storage: a byte map takes four bytes and
   * a float map sixteen. Only images that exist count: a channel the snapshot does not carry (Custom,
   * AO) contributes nothing. */
  uint64_t total = 0;
  for (const int channel_index : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
    const MaterialPaintLayerFrozenChannel &channel = frozen->channels[channel_index];
    if (channel.image == nullptr) {
      continue;
    }
    const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
        eMaterialPaintChannel(channel_index));
    const uint64_t texel_bytes = frozen_channel_is_float(info) ? FROZEN_TEXEL_BYTES :
                                                                  FROZEN_BYTE_TEXEL_BYTES;
    const uint64_t size_x = frozen_channel_size(channel.size, frozen->size);
    const uint64_t size_y = frozen_channel_size(channel.size_y, frozen->size_y);
    /* Every tile the image actually owns, so a multi-tile per-object block and the stack's own
     * tiles are both counted; counting records alone understated a UDIM snapshot. */
    const uint64_t tiles = (channel.image->source == IMA_SRC_TILED) ?
                               uint64_t(BLI_listbase_count(&channel.image->tiles)) :
                               1;
    total += size_x * size_y * texel_bytes * tiles;
  }
  return total;
}

/**
 * The stepped freeze behind #BKE_paint_layers_freeze and the window's progress job. Everything that
 * only allocates or validates runs in #BKE_paint_layers_freeze_state_create; the queue of channel
 * composites is drained one item per step, and the commit is the last main-thread call.
 */
struct PaintLayersFreezeState {
  /** One channel composite the stepped freeze still owes: a stack tile, or one object's tile. */
  struct WorkItem {
    int channel = 0;
    /** Index into #targets, or -1 for a shared composite that takes no object. */
    int object_index = -1;
    /** The source tile the stack reads; -1 means the destination tile. */
    int uv_tile = -1;
    int image_tile = PAINT_TILE_NUMBER_BASE;
    /** One horizontal band of the destination tile; `y1 == y0` means the whole tile. */
    int y0 = 0;
    int y1 = 0;
  };

  Main *bmain = nullptr;
  Material *ma = nullptr;
  /** Owned: the reason a step refused, moved into the caller's list when it is done. */
  ReportList reports;
  MaterialPaintLayerFrozen *frozen = nullptr;
  /** The IDs the state created; the material owns them after commit, but a deleted material cannot
   * free them, so the state keeps its own references for the material_gone path. */
  Vector<Image *> channel_images;
  bNodeTree *tree = nullptr;
  Vector<int> wired_channels;
  /** The tiles the stack itself uses. Shared scope writes these; per-object scope does not. */
  Vector<int> tiles;
  Vector<PaintLayersBakeTarget> targets;
  Vector<WorkItem> work;
  int work_index = 0;
  PaintLayersFreezeBackend backend = PaintLayersFreezeBackend::CpuComposite;
  /** The channels a shader bake has to fill; empty for the CPU composite. */
  Vector<PaintLayersFreezeTarget> bake_targets;
  /** The renders a per-object shader bake owes, one per (object, UV tile); empty otherwise. */
  Vector<PaintLayersFreezeObjectTarget> object_targets;
  /**
   * The per-object surfaces the CPU composite evaluates Object/Generated generators through, keyed
   * by (object index into #targets, UV tile). Empty when no described row, correction or mask item
   * reads a non-UV coordinate, or for the shader backend, which builds its own surfaces. Keeping
   * them here is what lets the CPU fallback bake such a generator with the object's own coordinates
   * instead of the texel's UV, which is the approximation that made a Gradient row vanish.
   */
  Map<std::pair<int, int>, std::shared_ptr<const PaintMaterialCompositeSurface>> surfaces;
  int previous_pass = PAINT_LAYER_PASS_COMBINED;
  int snapshot_size = 0;
  bool per_object = false;
  bool tiled = false;
  /** Whether this state created the snapshot it must release on failure or abort. */
  bool snapshot_owned = false;
  /** Whether the runtime #MA_PAINT_LAYERS_FREEZING lock is this state's to clear. */
  bool freezing_set = false;
  /** Whether the view pass was moved to Combined and has to be put back. */
  bool view_pass_moved = false;
  /** Whether the live alpha checker was armed when the freeze started: the snapshot must not
   * contain the painting aid, and an abort puts the display back. */
  bool alpha_checker_was_on = false;

  enum class Stage {
    /** Create() is filling the state; never observed by a caller. */
    Prepare,
    Composite,
    /** Waiting for the caller's shader bake; only a shader state stops here. */
    Bake,
    Finish,
    Done,
    Failed,
    Aborted,
  };
  Stage stage = Stage::Prepare;
  bool succeeded = false;
};

namespace {

/**
 * Whether the object of \a target_index still is the object (and the mesh) the freeze resolved. The
 * worker holds the main thread only around a step; between steps an operator can delete the object
 * or replace its mesh, which would leave the next composite reading freed data.
 */
static bool freeze_state_target_alive(const PaintLayersFreezeState &state, const int target_index)
{
  const PaintLayersBakeTarget &target = state.targets[target_index];
  if (target.object == nullptr || target.mesh == nullptr) {
    return false;
  }
  for (const Object &object : state.bmain->objects) {
    if (&object != target.object) {
      continue;
    }
    return object.id.session_uid == target.object_uid && object.data != nullptr &&
           object.data->session_uid == target.mesh_uid;
  }
  return false;
}

/** Put the remembered view pass back, after a failure or an abort moved it to Combined. */
static void freeze_state_restore_view_pass(PaintLayersFreezeState &state)
{
  if (state.previous_pass == PAINT_LAYER_PASS_COMBINED) {
    return;
  }
  if (BKE_paint_layers_view_pass_set(*state.ma, state.previous_pass)) {
    BKE_paint_layers_view_pass_sync(state.bmain, *state.ma);
  }
}

/** Free the IDs this state still owns directly, without touching a material that may be gone. */
static void freeze_state_free_owned_ids(PaintLayersFreezeState &state)
{
  if (state.tree != nullptr) {
    BKE_id_free(state.bmain, state.tree);
    state.tree = nullptr;
  }
  for (Image *image : state.channel_images) {
    if (image != nullptr) {
      BKE_id_free(state.bmain, image);
    }
  }
  state.channel_images.clear();
}

/**
 * Release everything the state built without committing it: the instance is taken off the frozen
 * tree, the response values and view pass are restored, the shifts of any block already recorded are
 * removed, and the snapshot, its tree and its images are freed. The material is left live.
 */
static void freeze_state_cleanup(PaintLayersFreezeState &state)
{
  Material &ma = *state.ma;
  if (state.freezing_set) {
    /* The runtime lock goes first: the restore calls below are internal and must not be refused by
     * a guard, and the live tree has to be rebuilt from the values this abort puts back. */
    ma.paint_layers_flag &= ~MA_PAINT_LAYERS_FREEZING;
    ma.paint_layers_flag |= MA_PAINT_LAYERS_REGEN;
    state.freezing_set = false;
  }
  if (state.snapshot_owned) {
    if (ma.paint_layers_frozen != nullptr) {
      BKE_paint_layers_frozen_response_restore(ma);
      frozen_object_tile_properties_remove(ma);
      /* The instance may already read the frozen tree: detach it before that tree is freed, or the
       * material would keep a pointer to freed memory. */
      if (ma.paint_layers_frozen->tree != nullptr) {
        frozen_instance_detach(ma, *ma.paint_layers_frozen);
      }
      BKE_paint_layers_frozen_clear(*state.bmain, ma);
    }
    else {
      /* The snapshot struct is already gone (a material free that nulled it first); the state's
       * own references are the only place its IDs can still be released from. */
      freeze_state_free_owned_ids(state);
    }
  }
  /* The material-owned clear above freed these when it ran; clear the state's duplicate references
   * so the material_gone path cannot free them twice. */
  state.tree = nullptr;
  state.channel_images.clear();
  state.bake_targets.clear();
  state.object_targets.clear();
  state.surfaces.clear();
  state.frozen = nullptr;
  state.snapshot_owned = false;
  if (state.view_pass_moved) {
    state.view_pass_moved = false;
    freeze_state_restore_view_pass(state);
  }
  if (state.alpha_checker_was_on) {
    state.alpha_checker_was_on = false;
    BKE_paint_layers_alpha_checker_set(state.bmain, ma, true);
  }
}

/** End the state as failed, reporting \a message and leaving the material live. */
static void freeze_state_fail(PaintLayersFreezeState &state, const char *message)
{
  BKE_report(&state.reports, RPT_ERROR, message);
  freeze_state_cleanup(state);
  state.stage = PaintLayersFreezeState::Stage::Failed;
  state.succeeded = false;
}

/** The terminal commit: build the frozen tree, swap the instance, write the shifts and set Frozen. */
static void freeze_state_finish(PaintLayersFreezeState &state)
{
  Material &ma = *state.ma;
  MaterialPaintLayerFrozen &frozen = *state.frozen;
  /* Runtime-only diagnostic: the backend names how the pixels were produced, the scope says whether
   * one shared block set or one block per object was laid. Neither is stored in DNA. */
  /* The worker ran between prepare and this main-thread commit: an object can have been deleted or
   * had its mesh replaced. Check before any pointer from prepare reaches the record list or the
   * shift write. */
  if (state.per_object) {
    for (const int target_index : state.targets.index_range()) {
      if (!freeze_state_target_alive(state, target_index)) {
        freeze_state_fail(state,
                          "An object the freeze was reading was changed or removed; the material "
                          "stays live");
        return;
      }
    }
  }
  frozen.size = int16_t(state.snapshot_size);
  frozen.size_y = int16_t(state.snapshot_size);
  /* The live generator's own description hash: the same value a regeneration compares its stored
   * root against, so it names the description the pixels were taken from. */
  const uint64_t stack_hash = bke::paint_layers::paint_layers_root_topology_hash(
      ma, state.wired_channels);
  frozen.stack_hash[0] = uint32_t(stack_hash & 0xFFFFFFFFu);
  frozen.stack_hash[1] = uint32_t(stack_hash >> 32);
  frozen.view_pass_prev = int16_t(state.previous_pass);

  /* The builder returns a tree created with one user, and that user is the material's: storing it
   * here must not add another. A failure from this point frees it through the snapshot. */
  bNodeTree *tree = BKE_paint_layers_frozen_tree_build(*state.bmain, ma, frozen);
  if (tree == nullptr) {
    freeze_state_fail(state, "The frozen stack tree could not be built");
    return;
  }
  frozen.tree = tree;
  state.tree = tree;

  bNode *instance = bke::paint_layers::instance_find(ma, ma.paint_layers_owner_uid);
  if (instance == nullptr) {
    freeze_state_fail(state, "The material has no stack instance to swap onto the frozen tree");
    return;
  }
  const Vector<bke::paint_layers::PaintLayersSourceLink> source_links =
      bke::paint_layers::source_links_capture(ma);
  if (instance->id != nullptr) {
    id_us_min(instance->id);
  }
  instance->id = &tree->id;
  /* The instance's own user, beside the snapshot's: unfreeze releases this one before the snapshot
   * frees the tree. */
  id_us_plus(&tree->id);
  bke::paint_layers::instance_uid_set(*instance, ma.paint_layers_owner_uid);
  BKE_ntree_update_tag_node_property(ma.nodetree, instance);

  /* The instance now reads the frozen tree, which carries the live tree's interface identifiers.
   * Re-run the wiring and the source links by name anyway, so a socket whose identifier moved is
   * still routed. */
  nodes::update_node_declaration_and_sockets(*ma.nodetree, *instance);
  bke::paint_layers::source_links_restore(ma, *instance, source_links);
  PaintLayersRegenerateReport wire_report;
  bke::paint_layers::wire_instance_to_material(ma, *tree, *instance, wire_report);
  BKE_ntree_update_after_single_tree_change(*state.bmain, *ma.nodetree);

  /* The records and the shifts are written only once every other step succeeded, so a refused
   * freeze leaves neither behind. The key is Frozen's own; the row-bake shifts are untouched. */
  if (state.per_object) {
    const std::string path = BKE_paint_layers_frozen_tile_attribute_path(ma);
    const std::string row_path = BKE_paint_layers_frozen_tile_row_attribute_path(ma);
    for (const PaintLayersBakeTarget &target : state.targets) {
      auto *record = MEM_new<MaterialPaintLayerFrozenObject>(__func__);
      record->object = const_cast<Object *>(target.object);
      record->tile[0] = target.block_origin[0];
      record->tile[1] = target.block_origin[1];
      record->block_size[0] = target.block_size[0];
      record->block_size[1] = target.block_size[1];
      BLI_addtail(&frozen.objects, record);

      /* Editability was checked before the snapshot was built: the shift cannot fail from here. */
      frozen_tile_object_shift_set(*target.object,
                                   path.c_str(),
                                   row_path.c_str(),
                                   target.block_origin[0] - target.uv_tile_min[0],
                                   target.block_origin[1] - target.uv_tile_min[1]);
    }
  }

  /* Only now, with every image written, the tree built, the instance swapped and the object shifts
   * written, is the material Frozen. A pending bake, preview or live-only rebuild is meaningless
   * for a snapshot; BAKE_CANCELLED is left alone so a cancelled bake's own state is not rewritten. */
  ma.paint_layers_flag &= ~(MA_PAINT_LAYERS_BAKE_STALE | MA_PAINT_LAYERS_BAKE_SCHEDULED |
                            MA_PAINT_LAYERS_PREVIEW_WANTED | MA_PAINT_LAYERS_VALUES_ONLY |
                            MA_PAINT_LAYERS_RAMP_ONLY | MA_PAINT_LAYERS_FREEZING);
  ma.paint_layers_flag |= MA_PAINT_LAYERS_FROZEN;
  state.freezing_set = false;
  DEG_id_tag_update(&tree->id, ID_RECALC_SYNC_TO_EVAL);
  DEG_id_tag_update(&ma.id, ID_RECALC_SHADING | ID_RECALC_SYNC_TO_EVAL);
  state.tree = nullptr;
  state.channel_images.clear();
  state.bake_targets.clear();
  state.object_targets.clear();
  state.surfaces.clear();
  state.stage = PaintLayersFreezeState::Stage::Done;
  state.succeeded = true;
}

/**
 * Whether \a generator reads a coordinate the texel's own UV cannot stand in for. A UV generator
 * already reads the texel's UV; an Object or Generated one needs the surface's position or orco.
 */
static bool freeze_generator_needs_surface(const PaintMaterialCompositeGradient &generator)
{
  return generator.enabled && generator.space != MA_PAINT_LAYER_GRADIENT_SPACE_UV;
}

/** Whether \a layer, or anything it holds, lays a generator that needs the object's coordinates. */
static bool freeze_described_layer_needs_surface(const PaintMaterialCompositeImageLayer &layer)
{
  if (freeze_generator_needs_surface(layer.gradient)) {
    return true;
  }
  for (const PaintMaterialCompositeCorrection &correction : layer.content_corrections) {
    if (freeze_generator_needs_surface(correction.gradient)) {
      return true;
    }
  }
  for (const PaintMaterialCompositeMaskItem &item : layer.mask_items) {
    if (freeze_generator_needs_surface(item.gradient)) {
      return true;
    }
  }
  for (const PaintMaterialCompositeImageLayer &child : layer.children) {
    if (freeze_described_layer_needs_surface(child)) {
      return true;
    }
  }
  return false;
}

/** Whether any described layer of a channel of \a ma reads the surface's coordinates. */
static bool freeze_stack_needs_surface(const Material &ma, const Span<int> channels)
{
  for (const int channel : channels) {
    Vector<PaintMaterialCompositeImageLayer> described;
    if (!BKE_paint_layers_composite_image_layers(
            ma, channel, described, /*describe_only=*/true))
    {
      continue;
    }
    for (const PaintMaterialCompositeImageLayer &layer : described) {
      if (freeze_described_layer_needs_surface(layer)) {
        return true;
      }
    }
  }
  return false;
}

/**
 * Fill the state up to the first composite: validate, move the view pass, lay the blocks, allocate
 * every channel image and its tiles, and queue the composites. On any refusal the state is already
 * failed and the material is live.
 */
static void freeze_state_prepare(PaintLayersFreezeState &state)
{
  Main &bmain = *state.bmain;
  Material &ma = *state.ma;
  const bool shader_bake = state.backend == PaintLayersFreezeBackend::ShaderBake;

  if (!BKE_paint_layers_is_layered(ma)) {
    freeze_state_fail(state, "Only a Stack Layers material can be frozen");
    return;
  }
  if (BKE_paint_layers_is_frozen(ma)) {
    freeze_state_fail(state, "The material stack is already frozen");
    return;
  }
  if (BKE_paint_layers_is_freezing(ma)) {
    freeze_state_fail(state, "The material stack is already being frozen");
    return;
  }
  /* The snapshot has to composite the stack as it is now. A description edit that only moves the
   * generated shape (a stored choice, a seed) can leave the live tree behind without a rebuild tag,
   * so rebuild it before its pixels, its interface and its wiring are captured. */
  if (BKE_paint_layers_tree_shape_moved(ma)) {
    if (!BKE_paint_layers_regenerate(bmain, ma)) {
      freeze_state_fail(state, "The stack could not be regenerated before freezing");
      return;
    }
  }
  /* A linked or override material's trees belong to another file: its snapshot could not be saved
   * back or swapped without writing to a datablock this session does not own. */
  if (!ID_IS_EDITABLE(&ma.id) || ID_IS_OVERRIDE_LIBRARY(&ma.id)) {
    freeze_state_fail(state, "A linked material cannot be frozen");
    return;
  }
  /* The frozen tree takes its interface from the live generated tree, and the instance it is
   * swapped into is that regeneration's. Without both there is nothing to snapshot. */
  if (ma.nodetree == nullptr || ma.paint_layers_tree == nullptr) {
    freeze_state_fail(state, "The material has no generated stack to freeze");
    return;
  }
  ChannelUnavailableReason reason = ChannelUnavailableReason::None;
  if (BKE_paint_material_principled_find(ma, reason) == nullptr) {
    freeze_state_fail(state,
                      "The material has no Principled BSDF for the frozen stack to wire into");
    return;
  }
  /* A source-graph stack composites over its cache; a stale or missing cache would freeze a wrong
   * bottom for good. Refuse before anything is allocated or the view pass moves. */
  if (!BKE_paint_layers_frozen_source_ready(ma)) {
    freeze_state_fail(state,
                      "The material's source graph cache is not up to date; update it before "
                      "freezing");
    return;
  }
  /* The CPU composite reads a rendered map for every channel a Material row's source supplies as a
   * graph (or as an image it cannot show directly). A row whose map has not landed is omitted from
   * the channel description, which would freeze the stack without it. The editor's freeze paths
   * start the due row renders and wait for them; a call that cannot has to be refused rather than
   * capture the wrong stack.
   *
   * The shader bake evaluates a Live row's source graph itself, so only a Canvas or narrowed row --
   * one that lays its own rendered maps -- has to wait for a render. */
  const bool rows_block_freeze = shader_bake ?
                                     BKE_paint_layers_frozen_material_rows_need_maps(ma) :
                                     !BKE_paint_layers_frozen_material_rows_ready(ma);
  if (rows_block_freeze) {
    freeze_state_fail(
        state,
        shader_bake ?
            "A Material layer that lays a rendered map has no source render; update that layer and "
            "freeze again" :
            "A Material layer's source render is not available; update that layer (or switch it to "
            "Canvas mode) and freeze again");
    return;
  }

  /* The stack itself must not move from here on: the snapshot composites the live tree, and the
   * material is not Frozen yet, so an edit or a regeneration would change what the pixels describe.
   * Every edit path refuses through #BKE_paint_layers_edit_guard and every tag is dropped; cleanup
   * and the commit are the only places that clear this lock. */
  ma.paint_layers_flag |= MA_PAINT_LAYERS_FREEZING;
  state.freezing_set = true;

  /* A snapshot without the flag is a leftover from an interrupted build; it is not authoritative
   * and would mix with the one made here. Any shifts it wrote are Frozen's own, so they go too. A
   * folded response state it left behind is deliberately not read: the live deltas are what this
   * freeze captures, and the user may have edited them since the snapshot was abandoned. */
  if (ma.paint_layers_frozen != nullptr) {
    /* An interrupted build may have left the instance on the leftover tree; detach it before the
     * tree is freed. */
    if (ma.paint_layers_frozen->tree != nullptr) {
      frozen_instance_detach(ma, *ma.paint_layers_frozen);
    }
    frozen_object_tile_properties_remove(ma);
    BKE_paint_layers_frozen_clear(bmain, ma);
  }

  state.wired_channels = bke::paint_layers::paint_layers_wired_channels(ma);
  BKE_paint_layers_stack_tiles_collect(ma, state.tiles);
  const bool stack_tiled = BKE_paint_layers_stack_is_tiled(state.tiles);

  /* Objects are collected for the per-object mask check and, when the snapshot turns out to be per
   * object, for the blocks. Shared scope never uses them. */
  Vector<Object *> objects;
  BKE_paint_layers_frozen_objects_collect(bmain, ma, objects);
  state.per_object = BKE_paint_layers_stack_object_dependent(ma) ||
                     frozen_objects_carry_mask_record(ma, objects);
  /* A per-object snapshot samples a block, which only a tiled image can hold. A stack that owned a
   * single tile is then made tiled for the snapshot. */
  state.tiled = stack_tiled || state.per_object;

  /* A freeze started from Sculpt Mode has the display checker armed. It is a painting aid, not
   * part of the stack, and the shader bake would capture it: disarm it before any pixel is made. */
  state.alpha_checker_was_on = BKE_paint_layers_alpha_checker_get(ma);
  if (state.alpha_checker_was_on) {
    BKE_paint_layers_alpha_checker_set(&bmain, ma, false);
  }

  /* View passes are a live-stack feature: the snapshot must be shown combined. The previous pass is
   * remembered in the snapshot and restored by unfreeze (and by a failure or abort). */
  state.previous_pass = BKE_paint_layers_view_pass_get(ma);
  const bool pass_set = BKE_paint_layers_view_pass_set(ma, PAINT_LAYER_PASS_COMBINED);
  if (pass_set) {
    state.view_pass_moved = true;
  }
  if (!pass_set || !BKE_paint_layers_view_pass_sync(&bmain, ma)) {
    freeze_state_fail(state, "The view pass could not be switched to Combined");
    return;
  }

  state.frozen = BKE_paint_layers_frozen_ensure(ma);
  state.snapshot_owned = true;

  /* The Height/Normal composite reads the response nodes, so the snapshot values have to be in
   * them before the first channel is written. A later failure restores the deltas in cleanup. */
  BKE_paint_layers_frozen_response_fold(ma);

  /* Per-object scope lays one block per object, with the row bake's own placement rule. The targets
   * hold the original object and mesh: this BKE entry point has no depsgraph, so the evaluated mesh
   * a bake would see cannot be obtained here. A stack whose Object/Generated generators need a
   * surface is therefore built from the original mesh; an object with modifiers can make that
   * surface describe pre-deformation coordinates, which the warning below states out loud. */
  Vector<int> block_tiles;
  if (state.per_object) {
    const bool needs_surface = freeze_stack_needs_surface(ma, state.wired_channels);
    for (Object *object : objects) {
      /* The shift is written into the object's ID properties, which a linked or override object
       * does not own. Refuse before any image, tree or instance is created, so the failure path has
       * nothing to unwind. */
      if (!ID_IS_EDITABLE(&object->id) || ID_IS_OVERRIDE_LIBRARY(&object->id)) {
        char message[256];
        SNPRINTF(message,
                 "Object %s is linked or overridden and cannot store a frozen tile shift",
                 object->id.name + 2);
        freeze_state_fail(state, message);
        return;
      }
      if (object->type != OB_MESH || object->data == nullptr ||
          GS(object->data->name) != ID_ME)
      {
        /* Per-object scope promises a tile for every referencing object; an object this build
         * cannot place would silently sample the base tile, so the freeze is refused instead. */
        char message[256];
        SNPRINTF(message,
                 "Object %s has no UV surface for a per-object frozen stack",
                 object->id.name + 2);
        freeze_state_fail(state, message);
        return;
      }
      const Mesh &mesh = *id_cast<const Mesh *>(object->data);
      if (needs_surface && object->modifiers.first != nullptr) {
        /* The surface this object's Object/Generated generators read is built from this original
         * mesh, not the evaluated one. A deforming modifier makes that coordinate pre-deformation
         * and the frozen pixels can differ from the live view: say so rather than freeze silently
         * wrong coordinates. The stack is still frozen; only the report marks the limitation. */
        BKE_reportf(&state.reports,
                    RPT_WARNING,
                    "Object %s has modifiers; its frozen Object/Generated surface is built from the "
                    "original mesh and may not match the evaluated view",
                    object->id.name + 2);
      }
      PaintLayersBakeTarget target;
      target.object = object;
      target.object_uid = object->id.session_uid;
      target.mesh = &mesh;
      target.mesh_uid = mesh.id.session_uid;
      target.uv_map_name = BKE_paint_layers_gradient_uv_map_name(mesh).c_str();
      state.targets.append(target);
    }
    if (state.targets.is_empty()) {
      /* A per-object snapshot with no object to place has nothing to make correct; the design
       * refuses it rather than silently freezing a shared image. */
      freeze_state_fail(state, "No object uses the material to freeze per object");
      return;
    }
    /* The blocks start at column one (tile 1002) when there is more than one object, so tile 1001
     * stays the defined empty fallback for an object that has no block yet. A single object's block
     * takes 1001 itself: nothing else can sample it, and a lone material should not need a UDIM
     * grid for a picture that fits one tile. */
    const int block_start_column = (state.targets.size() > 1) ? 1 : 0;
    if (!paint_layers_bake_targets_blocks_assign(state.targets, block_start_column)) {
      /* Same refusal the row bake uses: never downgrade to shared, because a shared image is wrong
       * for an object-dependent stack. */
      freeze_state_fail(state, "The objects do not fit the frozen tile grid");
      return;
    }
    block_tiles = bake_targets_image_tiles(state.targets);

    if (shader_bake) {
      /* A per-object shader bake is one render per (object, UV tile): the surface of that tile is
       * rasterized through the proxy and its pixels land in the object's block tile. Derived here,
       * from the placement above, so the editor never has to redo the block arithmetic. */
      for (const int object_index : state.targets.index_range()) {
        const PaintLayersBakeTarget &target = state.targets[object_index];
        for (const PaintLayersBakeTilePair &pair : bake_target_tile_pairs(target, object_index)) {
          PaintLayersFreezeObjectTarget object_target;
          object_target.object = const_cast<Object *>(target.object);
          object_target.uv_map_name = target.uv_map_name;
          object_target.uv_tile = pair.uv_tile;
          object_target.image_tile = pair.image_tile;
          state.object_targets.append(object_target);
        }
      }
    }
  }

  /* The tiles a channel image has to hold: the stack's own, plus every tile of every block. A
   * per-object image also keeps tile 1001 free as the defined empty fallback when the blocks start
   * beside it; a single object's block is 1001 itself, so there is no empty tile to reserve. */
  Vector<int> image_tiles = state.tiles;
  if (state.per_object && !image_tiles.contains(PAINT_TILE_NUMBER_BASE)) {
    image_tiles.append(PAINT_TILE_NUMBER_BASE);
  }
  for (const int tile_number : block_tiles) {
    if (!image_tiles.contains(tile_number)) {
      image_tiles.append(tile_number);
    }
  }

  state.frozen->scope = state.per_object ? PAINT_LAYERS_FROZEN_SCOPE_PER_OBJECT :
                                           PAINT_LAYERS_FROZEN_SCOPE_SHARED;

  for (const int channel : state.wired_channels) {
    if (!bke::paint_layers::paint_layers_channel_is_wired(channel) || channel < 0 ||
        channel >= PAINT_MATERIAL_CHANNEL_NUM)
    {
      continue;
    }
    int size = 0;
    if (!frozen_channel_dimensions(ma, channel, size)) {
      freeze_state_fail(state,
                        "The stack has no channel image size to freeze at; set one in the "
                        "Freeze settings");
      return;
    }
    if (state.snapshot_size == 0) {
      state.snapshot_size = size;
    }
    const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
        eMaterialPaintChannel(channel));
    /* A source-graph stack wires a channel that has no row and no cache as its neutral constant.
     * Such a channel has nothing to composite: leave the image at the channel's neutral fill
     * instead of refusing a stack the live shader renders. */
    Vector<PaintMaterialCompositeImageLayer> probe_layers;
    const bool channel_has_layers = BKE_paint_layers_composite_image_layers(
        ma, channel, probe_layers, /*describe_only=*/true);
    /* A shader bake renders the material itself: a Live Material row is a source even while its
     * CPU maps are missing, which is the case this backend exists for. */
    const bool channel_bakeable =
        channel_has_layers || (shader_bake && frozen_channel_has_shader_content(ma, channel));
    /* A shader bake writes into the snapshot's own images, which all record one square size in
     * #MaterialPaintLayerFrozen::size. A channel described at another size cannot land there, so the
     * bake is refused before an image is made for it. The editor falls back to the CPU composite on
     * this refusal; a silent bake would write scaled pixels. The compare is against the first baked
     * channel, not #snapshot_size: a neutral channel only seeds the commit's fallback size and has
     * nothing to bake. */
    if (shader_bake && channel_bakeable && !state.bake_targets.is_empty() &&
        size != state.bake_targets.first().size)
    {
      freeze_state_fail(state, "The shader freeze needs every channel at one size");
      return;
    }
    char name[192];
    SNPRINTF(name, "Frozen %s %s", ma.id.name + 2, info.ui_name);
    /* The image has to have a real buffer before #BKE_paint_layers_composite_image writes it; the
     * maker the stack uses for its own maps is the one that gives it the channel's storage. A
     * channel with layers leaves untouched tiles transparent; a channel with nothing to composite
     * is the neutral constant the live shader would wire, so its fill is that value. */
    float fill[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    if (!channel_bakeable) {
      const float neutral = BKE_paint_material_channel_default_value(
          eMaterialPaintChannel(channel));
      fill[0] = fill[1] = fill[2] = neutral;
      fill[3] = 1.0f;
    }
    Image *image = paint_layers_map_create(bmain,
                                           name,
                                           size,
                                           info.is_color,
                                           fill,
                                           state.tiled,
                                           frozen_channel_is_float(info));
    if (image == nullptr) {
      freeze_state_fail(state, "The frozen channel image could not be created");
      return;
    }
    state.frozen->channels[channel].image = image;
    state.channel_images.append(image);
    state.frozen->channels[channel].size = size;
    state.frozen->channels[channel].size_y = size;
    /* The bake fills exactly these images; a channel without layers holds its neutral fill already
     * and is left out, so the bake does not overwrite it with a transmissive zero. */
    if (shader_bake && channel_bakeable) {
      state.bake_targets.append(PaintLayersFreezeTarget{channel, image, size});
    }
    if (state.tiled) {
      /* The first tile is created with the image; the rest carry the same canvas and format. */
      for (const int tile_number : image_tiles) {
        if (tile_number == PAINT_TILE_NUMBER_BASE) {
          continue;
        }
        if (!BKE_paint_layers_map_coverage_tile_ensure(*image, tile_number, size, size)) {
          freeze_state_fail(state, "A frozen channel image tile could not be created");
          return;
        }
      }
    }
    if (!channel_bakeable) {
      /* Nothing to composite: the neutral fill above is the whole result. */
      continue;
    }
    if (shader_bake) {
      /* The bake writes these pixels; the state only waits for it (see
       * #BKE_paint_layers_freeze_state_bake_finish). */
      continue;
    }
    /* Queue one tile in bands, so a worker step never holds the main thread for a whole large
     * channel: each band is a partial-region composite of the destination tile. */
    const auto queue_tile = [&](const int object_index, const int uv_tile, const int image_tile) {
      if (size <= FROZEN_COMPOSITE_BAND_ROWS) {
        PaintLayersFreezeState::WorkItem item;
        item.channel = channel;
        item.object_index = object_index;
        item.uv_tile = uv_tile;
        item.image_tile = image_tile;
        state.work.append(item);
        return;
      }
      for (int y = 0; y < size; y += FROZEN_COMPOSITE_BAND_ROWS) {
        PaintLayersFreezeState::WorkItem item;
        item.channel = channel;
        item.object_index = object_index;
        item.uv_tile = uv_tile;
        item.image_tile = image_tile;
        item.y0 = y;
        item.y1 = std::min(y + FROZEN_COMPOSITE_BAND_ROWS, size);
        state.work.append(item);
      }
    };
    if (!state.per_object) {
      /* Every tile the stack itself uses is written: shared scope means one image valid for every
       * object, not only the base block. */
      for (const int tile_number : state.tiles) {
        queue_tile(-1, /*uv_tile=*/-1, tile_number);
      }
      continue;
    }
    /* Each object's composite is read on its own UV tile and written into its own block: the block
     * tile is not where the stack's source maps live, so both are handed over. The object lets a
     * projected row or a per-object mask read that surface. */
    for (const int object_index : state.targets.index_range()) {
      const PaintLayersBakeTarget &target = state.targets[object_index];
      for (const PaintLayersBakeTilePair &pair : bake_target_tile_pairs(target, object_index)) {
        queue_tile(object_index, pair.uv_tile, pair.image_tile);
      }
    }
  }
  if (state.snapshot_size <= 0) {
    freeze_state_fail(state, "The stack has no channel that can be frozen");
    return;
  }
  /* A shared snapshot has no object surface: an Object/Generated generator would read the texel's
   * UV and lay a constant (often wrong) row. The shared composite cannot carry one object's
   * coordinates, so state the approximation instead of freezing it silently. */
  if (!shader_bake && !state.per_object &&
      freeze_stack_needs_surface(ma, state.wired_channels))
  {
    BKE_reportf(&state.reports,
                RPT_WARNING,
                "The shared frozen snapshot cannot carry an object surface; its Object/Generated "
                "generators use the UV approximation");
  }
  /* The CPU composite is the fallback for a stack the shader proxy cannot carry (a per-object
   * stack above the proxy's side limit, or coordinates it cannot retarget). Its evaluator still
   * needs the object's coordinates for an Object/Generated generator: without a surface it reads
   * the texel's UV, which turns a Gradient row into a constant and can hide it completely. The
   * surface is built here, on the main thread, and lives with the state until the commit. */
  if (!shader_bake && state.per_object &&
      freeze_stack_needs_surface(ma, state.wired_channels))
  {
    const int surface_size = state.snapshot_size;
    const int padding = BKE_paint_composite_island_padding(surface_size);
    bool need_generated = false;
    BKE_paint_layers_foreach(
        ma, [&](const MaterialPaintLayer &row, const MaterialPaintLayer * /*parent*/) {
          if (BKE_paint_layers_generator_subtree_holds_generated(row)) {
            need_generated = true;
            return false;
          }
          return true;
        });
    bool surface_failed = false;
    for (const int object_index : state.targets.index_range()) {
      const PaintLayersBakeTarget &target = state.targets[object_index];
      for (const PaintLayersBakeTilePair &pair : bake_target_tile_pairs(target, object_index)) {
        std::shared_ptr<const PaintMaterialCompositeSurface> surface =
            BKE_paint_layers_gradient_surface_build(*target.object,
                                                    *target.mesh,
                                                    target.uv_map_name,
                                                    surface_size,
                                                    padding,
                                                    need_generated,
                                                    pair.uv_tile);
        if (surface == nullptr) {
          /* The exact coordinates are not available: keep the UV approximation the composite used
           * before instead of refusing a stack that can still be frozen. Said out loud, because
           * that approximation is what can make such a row read wrong. */
          BKE_reportf(&state.reports,
                      RPT_WARNING,
                      "The object surface for the frozen snapshot could not be built; its "
                      "Object/Generated generators use the UV approximation");
          surface_failed = true;
          break;
        }
        state.surfaces.add({object_index, pair.uv_tile}, std::move(surface));
      }
      if (surface_failed) {
        state.surfaces.clear();
        break;
      }
    }
  }
  if (shader_bake && state.bake_targets.is_empty()) {
    /* Every wired channel is already its neutral fill: there is nothing for a shader bake to write,
     * and waiting would leave a job that can never land. */
    freeze_state_fail(state, "The stack has no channel that the shader bake can fill");
    return;
  }
  if (state.snapshot_size > std::numeric_limits<int16_t>::max()) {
    /* The snapshot records its fallback size in a 16-bit field; a larger stack must not be
     * truncated into it. Refuse instead of writing a wrong size. */
    freeze_state_fail(state, "The frozen snapshot is too large to record its tile size");
    return;
  }

  if (shader_bake) {
    /* Nothing is queued: the caller's bake writes the images and reports back through
     * #BKE_paint_layers_freeze_state_bake_finish. */
    state.stage = PaintLayersFreezeState::Stage::Bake;
    return;
  }
  state.stage = state.work.is_empty() ? PaintLayersFreezeState::Stage::Finish :
                                        PaintLayersFreezeState::Stage::Composite;
}

}  // namespace

PaintLayersFreezeState *BKE_paint_layers_freeze_state_create(Main &bmain,
                                                             Material &ma,
                                                             PaintLayersFreezeBackend backend)
{
  auto *state = MEM_new<PaintLayersFreezeState>(__func__);
  state->bmain = &bmain;
  state->ma = &ma;
  state->backend = backend;
  BKE_reports_init(&state->reports, RPT_STORE);
  freeze_state_prepare(*state);
  return state;
}

bool BKE_paint_layers_freeze_state_bake_pending(const PaintLayersFreezeState &state)
{
  return state.stage == PaintLayersFreezeState::Stage::Bake;
}

bool BKE_paint_layers_freeze_state_per_object(const PaintLayersFreezeState &state)
{
  return state.per_object;
}

int BKE_paint_layers_freeze_state_size(const PaintLayersFreezeState &state)
{
  /* The size the bake has to write, not the snapshot's fallback: a neutral low-index channel may
   * have seeded #snapshot_size from the material canvas without taking part in the bake. */
  return state.bake_targets.is_empty() ? 0 : state.bake_targets.first().size;
}

Span<const PaintLayersFreezeTarget> BKE_paint_layers_freeze_state_targets(
    const PaintLayersFreezeState &state)
{
  return Span<const PaintLayersFreezeTarget>(state.bake_targets.data(),
                                             state.bake_targets.size());
}

Span<const PaintLayersFreezeObjectTarget> BKE_paint_layers_freeze_state_object_targets(
    const PaintLayersFreezeState &state)
{
  return Span<const PaintLayersFreezeObjectTarget>(state.object_targets.data(),
                                                   state.object_targets.size());
}

Span<const int> BKE_paint_layers_freeze_state_tiles(const PaintLayersFreezeState &state)
{
  return Span<const int>(state.tiles.data(), state.tiles.size());
}

void BKE_paint_layers_freeze_state_bake_finish(PaintLayersFreezeState &state, const bool landed)
{
  if (!BKE_paint_layers_freeze_state_bake_pending(state)) {
    return;
  }
  if (landed) {
    /* Every target image holds baked pixels: same gate the CPU composite ends on, so
     * composites_done() and commit() work unchanged. */
    state.stage = PaintLayersFreezeState::Stage::Finish;
    return;
  }
  freeze_state_fail(state, "The shader bake did not produce every frozen channel");
}

void BKE_paint_layers_freeze_state_step(PaintLayersFreezeState &state)
{
  if (BKE_paint_layers_freeze_state_finished(state)) {
    return;
  }
  if (state.stage == PaintLayersFreezeState::Stage::Bake) {
    /* The bake is the caller's; a step must not fall through to the composite queue. */
    return;
  }
  if (state.stage == PaintLayersFreezeState::Stage::Prepare) {
    state.stage = state.work.is_empty() ? PaintLayersFreezeState::Stage::Finish :
                                          PaintLayersFreezeState::Stage::Composite;
  }
  if (state.stage == PaintLayersFreezeState::Stage::Composite) {
    if (state.work_index >= state.work.size()) {
      state.stage = PaintLayersFreezeState::Stage::Finish;
    }
    else {
      const PaintLayersFreezeState::WorkItem &item = state.work[state.work_index];
      state.work_index++;
      if ((state.work_index % 16) == 1) {
      }
      Material &ma = *state.ma;
      if (item.object_index >= 0 && !freeze_state_target_alive(state, item.object_index)) {
        freeze_state_fail(state,
                          "An object the freeze was reading was changed or removed; the material "
                          "stays live");
        return;
      }
      Image &image = *state.frozen->channels[item.channel].image;
      const Object *object = (item.object_index >= 0) ?
                                 state.targets[item.object_index].object :
                                 nullptr;
      rcti region;
      const rcti *region_ptr = nullptr;
      if (item.y1 > item.y0) {
        /* The band spans the whole width and rows [y0, y1). `rcti` stores xmin, xmax, ymin, ymax
         * in that order, so the bounds are named here instead of relying on a positional brace
         * init: an order slip made the region empty and the composite a silent no-op. */
        BLI_rcti_init(
            &region, 0, state.frozen->channels[item.channel].size, item.y0, item.y1);
        region_ptr = &region;
      }
      /* The exact coordinates a per-object CPU composite needs for its Object/Generated
       * generators, when the preparation built them for this object tile. */
      std::shared_ptr<const PaintMaterialCompositeSurface> surface;
      if (item.object_index >= 0) {
        if (const std::shared_ptr<const PaintMaterialCompositeSurface> *found =
                state.surfaces.lookup_ptr({item.object_index, item.uv_tile}))
        {
          surface = *found;
        }
      }
      if (!BKE_paint_layers_composite_image(ma,
                                            item.channel,
                                            image,
                                            region_ptr,
                                            &state.reports,
                                            item.image_tile,
                                            object,
                                            item.uv_tile,
                                            state.frozen->channels[item.channel].size,
                                            state.frozen->channels[item.channel].size_y,
                                            surface))
      {
        freeze_state_fail(state, "A stack channel could not be composited into the snapshot");
        return;
      }
      if (state.work_index >= state.work.size()) {
        state.stage = PaintLayersFreezeState::Stage::Finish;
      }
    }
  }
}

bool BKE_paint_layers_freeze_state_finished(const PaintLayersFreezeState &state)
{
  return state.stage == PaintLayersFreezeState::Stage::Done ||
         state.stage == PaintLayersFreezeState::Stage::Failed ||
         state.stage == PaintLayersFreezeState::Stage::Aborted;
}

bool BKE_paint_layers_freeze_state_succeeded(const PaintLayersFreezeState &state)
{
  return state.succeeded;
}

float BKE_paint_layers_freeze_state_progress(const PaintLayersFreezeState &state)
{
  if (state.stage == PaintLayersFreezeState::Stage::Done ||
      state.stage == PaintLayersFreezeState::Stage::Finish)
  {
    return 1.0f;
  }
  if (state.stage == PaintLayersFreezeState::Stage::Bake) {
    /* The external bake job owns the progress bar; the state itself has nothing to drive. */
    return 0.0f;
  }
  if (state.stage != PaintLayersFreezeState::Stage::Composite || state.work.is_empty()) {
    return 0.0f;
  }
  return std::min(1.0f, float(state.work_index) / float(state.work.size()));
}

bool BKE_paint_layers_freeze_state_composites_done(const PaintLayersFreezeState &state)
{
  return !BKE_paint_layers_freeze_state_finished(state) &&
         state.stage == PaintLayersFreezeState::Stage::Finish;
}

void BKE_paint_layers_freeze_state_commit(PaintLayersFreezeState &state)
{
  if (!BKE_paint_layers_freeze_state_composites_done(state)) {
    return;
  }
  freeze_state_finish(state);
}

void BKE_paint_layers_freeze_state_reports_move(PaintLayersFreezeState &state,
                                                ReportList *reports)
{
  if (reports != nullptr) {
    BKE_reports_move_to_reports(reports, &state.reports);
  }
}

void BKE_paint_layers_freeze_state_abort(PaintLayersFreezeState &state)
{
  if (BKE_paint_layers_freeze_state_finished(state)) {
    return;
  }
  freeze_state_cleanup(state);
  state.stage = PaintLayersFreezeState::Stage::Aborted;
  state.succeeded = false;
}

void BKE_paint_layers_freeze_state_free(PaintLayersFreezeState &state)
{
  BKE_reports_free(&state.reports);
  MEM_delete(&state);
}

void BKE_paint_layers_freeze_state_material_gone(PaintLayersFreezeState &state)
{
  if (state.stage == PaintLayersFreezeState::Stage::Done) {
    /* A committed snapshot belongs to the (now deleted) material; nothing is ours to free. */
    state.tree = nullptr;
    state.channel_images.clear();
    state.surfaces.clear();
  }
  else {
    freeze_state_free_owned_ids(state);
  }
  state.frozen = nullptr;
  state.ma = nullptr;
  state.freezing_set = false;
  state.snapshot_owned = false;
  state.bake_targets.clear();
  state.object_targets.clear();
  state.stage = PaintLayersFreezeState::Stage::Aborted;
  state.succeeded = false;
}

bool BKE_paint_layers_freeze(Main &bmain, Material &ma, ReportList *reports)
{
  PaintLayersFreezeState *state = BKE_paint_layers_freeze_state_create(bmain, ma);
  /* Every step makes progress, and a failure finishes the state: the bounded loop is a safety net
   * against a future step that forgets to move, not part of the contract. */
  const int64_t step_limit = int64_t(state->work.size()) + 8;
  for (int64_t step = 0; step < step_limit && !BKE_paint_layers_freeze_state_finished(*state) &&
                         !BKE_paint_layers_freeze_state_composites_done(*state);
       step++)
  {
    BKE_paint_layers_freeze_state_step(*state);
  }
  if (BKE_paint_layers_freeze_state_composites_done(*state)) {
    BKE_paint_layers_freeze_state_commit(*state);
  }
  if (!BKE_paint_layers_freeze_state_finished(*state)) {
    BKE_paint_layers_freeze_state_abort(*state);
  }
  const bool succeeded = BKE_paint_layers_freeze_state_succeeded(*state);
  BKE_paint_layers_freeze_state_reports_move(*state, reports);
  BKE_paint_layers_freeze_state_free(*state);
  if (succeeded) {
    /* This wrapper is the synchronous CPU backend: it composites the stack itself rather than
     * baking the material shader, so its pixels can differ from what the viewport showed. */
    BKE_report(reports,
               RPT_INFO,
               "Frozen with the CPU composite; the result may differ from the viewport");
  }
  return succeeded;
}
/** Whether an object still painting \a ma is in Sculpt Mode, so unfreeze should re-arm the live
 * display checker that the snapshot's freeze had disarmed. */
static bool frozen_material_used_in_sculpt_mode(Main &bmain, const Material &ma)
{
  for (Object &object : bmain.objects) {
    if ((object.mode & OB_MODE_SCULPT) == 0) {
      continue;
    }
    for (int slot = 1; slot <= object.totcol; slot++) {
      if (BKE_object_material_get(&object, short(slot)) == &ma) {
        return true;
      }
    }
  }
  return false;
}

bool BKE_paint_layers_unfreeze(Main &bmain, Material &ma, ReportList *reports)
{  if (!ID_IS_EDITABLE(&ma.id) || ID_IS_OVERRIDE_LIBRARY(&ma.id)) {
    BKE_report(reports, RPT_ERROR, "A linked material cannot be unfrozen");
    return false;
  }
  /* A freeze job in flight owns the snapshot it is still building; freeing it here would leave the
   * worker with dangling images. The bit on a material that is already Frozen is stale state and is
   * cleared below. */
  if (BKE_paint_layers_is_freezing(ma) && !BKE_paint_layers_is_frozen(ma)) {
    BKE_report(reports, RPT_ERROR, "A freeze is in progress; wait for it to finish or cancel it.");
    return false;
  }

  /* The flag goes first: from here on every guard and tag treats the material as live, which is what
   * makes a damaged snapshot recoverable rather than trapping the user. A freeze job in flight could
   * not be unfrozen from the UI (the operator sees Frozen only after commit), so a leftover runtime
   * lock here is stale state; drop it too. */
  ma.paint_layers_flag &= ~(MA_PAINT_LAYERS_FROZEN | MA_PAINT_LAYERS_FREEZING);

  /* The response values frozen with the snapshot become the live deltas again; the Frozen flag is
   * already clear, so the sync is allowed to write them. */
  BKE_paint_layers_frozen_response_restore(ma);

  MaterialPaintLayerFrozen *frozen = ma.paint_layers_frozen;
  const bNodeTree *frozen_tree = (frozen != nullptr) ? frozen->tree : nullptr;
  const int previous_pass = (frozen != nullptr) ? int(frozen->view_pass_prev) :
                                                  PAINT_LAYER_PASS_COMBINED;

  bNode *instance = (ma.nodetree != nullptr) ?
                        bke::paint_layers::instance_find(ma, ma.paint_layers_owner_uid) :
                        nullptr;
  const Vector<bke::paint_layers::PaintLayersSourceLink> source_links =
      bke::paint_layers::source_links_capture(ma);

  /* Point the instance back before the frozen tree is freed. Detaching first is what keeps a damaged
   * snapshot -- a missing live tree, a null frozen tree -- from leaving the instance on freed data:
   * with no live tree the instance is simply unset and the regeneration rebuilds it. */
  if (instance != nullptr) {
    if (ma.paint_layers_tree != nullptr) {
      if (instance->id != &ma.paint_layers_tree->id) {
        if (instance->id != nullptr) {
          id_us_min(instance->id);
        }
        instance->id = &ma.paint_layers_tree->id;
        id_us_plus(&ma.paint_layers_tree->id);
        BKE_ntree_update_tag_node_property(ma.nodetree, instance);
      }
    }
    else if (instance->id != nullptr && frozen_tree != nullptr &&
             instance->id == &frozen_tree->id)
    {
      id_us_min(instance->id);
      instance->id = nullptr;
      BKE_ntree_update_tag_node_property(ma.nodetree, instance);
    }
  }

  if (instance != nullptr && ma.paint_layers_tree != nullptr) {
    nodes::update_node_declaration_and_sockets(*ma.nodetree, *instance);
    bke::paint_layers::source_links_restore(ma, *instance, source_links);
  }

  /* Remove the frozen tile shifts from every object the snapshot recorded, before the records are
   * freed. Only Frozen's own properties go: the row-bake shifts stay. */
  frozen_object_tile_properties_remove(ma);

  /* The snapshot owns its tree and images with one user each; the instance's user was released
   * above, and the tree frees its image-node users before the images go. */
  if (frozen != nullptr) {
    BKE_paint_layers_frozen_clear(bmain, ma);
  }

  /* The live stack returns: schedule its rebuild and show it again. */
  BKE_paint_layers_tag_edited(ma);
  if (previous_pass != PAINT_LAYER_PASS_COMBINED &&
      BKE_paint_layers_view_pass_set(ma, previous_pass))
  {
    BKE_paint_layers_view_pass_sync(&bmain, ma);
  }
  /* The snapshot's freeze disarmed the painting checker; an object still in Sculpt Mode wants it
   * back for the live stack. */
  if (frozen_material_used_in_sculpt_mode(bmain, ma)) {
    BKE_paint_layers_alpha_checker_set(&bmain, ma, true);
  }
  if (ma.nodetree != nullptr) {
    BKE_ntree_update_tag_all(ma.nodetree);
    BKE_ntree_update_after_single_tree_change(bmain, *ma.nodetree);
    DEG_id_tag_update(&ma.nodetree->id, ID_RECALC_SYNC_TO_EVAL);
  }
  DEG_id_tag_update(&ma.id, ID_RECALC_SHADING | ID_RECALC_SYNC_TO_EVAL);
  return true;
}

namespace {

/** Depth limit of the source-material recursion: a file cannot legally contain a cycle (the Add
 * and the picker refuse one), but a damaged description must not recurse forever. */
constexpr int PAINT_LAYERS_OBJECT_DEPENDENT_DEPTH_MAX = 8;

static bool paint_layers_stack_is_object_dependent(const Material &ma, int depth);

/**
 * Whether \a row itself reads the object, its surface or its render: the generic cases every row
 * carries, whatever its source.
 */
static bool paint_layers_row_reads_object(const Material &ma,
                                          const MaterialPaintLayer &row,
                                          const int depth)
{
  if (BKE_paint_layers_projection_applies(ma, row)) {
    return true;
  }
  /* A Mesh Map row reads the owning object's geometry atlas. */
  if (row.source == MA_PAINT_LAYER_SOURCE_MESH_MAP) {
    return true;
  }
  /* A Material row whose source is shown through a render (a canvas or a narrowed row) reads the
   * object's surface, not the source's live graph at the row's UV. */
  if (BKE_paint_layers_material_row_reads_render(row)) {
    return true;
  }
  if (BKE_paint_layers_material_row_is_canvas(row)) {
    return true;
  }
  /* A generator in Object or Generated space reads the surface the material is shaded on. */
  if (BKE_paint_layers_generator_supported(row) &&
      BKE_paint_layers_generator_space_of(row) != MA_PAINT_LAYER_GRADIENT_SPACE_UV)
  {
    return true;
  }
  /* A node-group kind whose definition reads the object (an Object Info, a Camera or a Light Path
   * node anywhere in the group, nested groups included). */
  if (row.kind_tree != nullptr &&
      BKE_paint_layers_node_group_shape(row.kind_tree).object_dependent)
  {
    return true;
  }
  switch (row.source) {
    case MA_PAINT_LAYER_SOURCE_MATERIAL:
      /* A live Material row shows its source's stack, so it inherits that stack's dependence. A
       * missing source reads nothing; the rows above already answered the render cases. */
      if (row.material != nullptr &&
          paint_layers_stack_is_object_dependent(*row.material, depth + 1))
      {
        return true;
      }
      break;
    case MA_PAINT_LAYER_SOURCE_IMAGE:
    case MA_PAINT_LAYER_SOURCE_CONSTANT:
    case MA_PAINT_LAYER_SOURCE_NODE_GROUP:
    case MA_PAINT_LAYER_SOURCE_STACK:
    case MA_PAINT_LAYER_SOURCE_FILTER:
    case MA_PAINT_LAYER_SOURCE_ANCHOR_POINT:
    case MA_PAINT_LAYER_SOURCE_GENERATOR:
    case MA_PAINT_LAYER_SOURCE_CURVE_PATCH:
    case MA_PAINT_LAYER_SOURCE_TEXT:
      /* Nothing in these sources reads the shaded object by itself. An Anchor Point reads another
       * row of this stack, which the walk visits on its own. */
      break;
    default:
      /* A source this build does not classify: assume it reads the object rather than freeze a
       * shared image that is wrong for some of them. */
      return true;
  }
  return false;
}

/** A row, plus the corrections and mask items it owns. Effects and mask items hold no sublists of
 * their own, so one level is the whole of them. */
static bool paint_layers_branch_reads_object(const Material &ma,
                                             const MaterialPaintLayer &row,
                                             const int depth)
{
  if (paint_layers_row_reads_object(ma, row, depth)) {
    return true;
  }
  for (const MaterialPaintLayer &effect : row.effects) {
    if (paint_layers_row_reads_object(ma, effect, depth)) {
      return true;
    }
  }
  for (const MaterialPaintLayer &item : row.mask_stack) {
    if (paint_layers_row_reads_object(ma, item, depth)) {
      return true;
    }
  }
  return false;
}

static bool paint_layers_stack_is_object_dependent(const Material &ma, const int depth)
{
  if (depth > PAINT_LAYERS_OBJECT_DEPENDENT_DEPTH_MAX) {
    return true;
  }
  /* The material's own shader graph can feed a channel from the object or the camera. */
  if ((ma.paint_layers_flag & MA_PAINT_LAYERS_SOURCE_GRAPH) != 0 &&
      BKE_paint_layers_source_graph_object_dependent(ma))
  {
    return true;
  }
  bool dependent = false;
  /* #BKE_paint_layers_foreach visits the rows and the children of folders, depth first; mask items
   * are not rows of the stack, so each visited row's own lists are checked beside it. */
  BKE_paint_layers_foreach(
      ma, [&](const MaterialPaintLayer &row, const MaterialPaintLayer * /*parent*/) {
        if (paint_layers_branch_reads_object(ma, row, depth)) {
          dependent = true;
          return false;
        }
        return true;
      });
  return dependent;
}

}  // namespace

bool BKE_paint_layers_stack_object_dependent(const Material &ma)
{
  return paint_layers_stack_is_object_dependent(ma, 0);
}

}  // namespace blender
