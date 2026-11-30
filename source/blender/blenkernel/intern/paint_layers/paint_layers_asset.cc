/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 */

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

#include "BKE_paint_layers_asset.hh"

#include "BKE_asset.hh"
#include "BKE_idprop.hh"
#include "BKE_image.hh"
#include "BKE_lib_id.hh"
#include "BKE_main.hh"
#include "BKE_material.hh"
#include "BKE_paint_layers.hh"
/* The Frozen edit guard every stack-writing entry point consults. */
#include "BKE_paint_layers_frozen.hh"
/* The curve-patch object an asset Material carries has to land invalidated, the way the copy
 * and the import land it. */
#include "BKE_paint_layers_curve_patch_object.hh"
/* The edit verb that places the mask-landing chain item beside the item the drop aimed at. */
#include "BKE_paint_layers_edit.hh"
#include "BKE_paint_layers_import.hh"

#include "MEM_guardedalloc.h"

#include "BLI_function_ref.hh"
#include "BLI_index_range.hh"
#include "BLI_listbase.h"
#include "BLI_listbase_iterator.hh"
#include "BLI_set.hh"
#include "BLI_string.h"
#include "BLI_uuid.h"
#include "BLI_vector.hh"

#include "BLT_translation.hh"

#include "DNA_ID.h"
#include "DNA_image_types.h"
#include "DNA_material_types.h"
#include "DNA_scene_types.h"

#include "paint_layers_intern.hh"
#include "paint_layers_kind.hh"

namespace blender {

namespace {

/** Custom properties on the Material: what survives an append from an asset library. */
constexpr const char *ASSET_TYPE_PROP = "paint_asset_type";
constexpr const char *ASSET_VERSION_PROP = "paint_asset_version";
/** Version 2 carries the exposed-parameters list; a v1 asset reads as before, without one. */
constexpr int ASSET_VERSION = 2;
/** The instances group: one subgroup per drop, named by its id as a string (see the header). */
constexpr const char *ASSET_INSTANCES_PROP = PAINT_ASSET_INSTANCES_PROP_NAME;
/** The instance member repeating the id of its subgroup's name. */
constexpr const char *ASSET_INSTANCE_ID_PROP = "id";
/** The instance member numbering the same-asset instances of the material, from 1. */
constexpr const char *ASSET_INSTANCE_NUMBER_PROP = "number";
/** The one-instance label the format before instances wrote; read as instance 1. */
constexpr const char *ASSET_SOURCE_PROP = PAINT_ASSET_SOURCE_PROP_NAME;
/** A Smart asset always brings the channels its rows use; this is the one policy both paths use. */
constexpr uint16_t SMART_ASSET_IMPORT_FLAGS = PAINT_LAYER_IMPORT_ENABLE_SOURCE_CHANNELS |
                                             PAINT_LAYER_IMPORT_SKIP_CURVE_PATCH |
                                             PAINT_LAYER_IMPORT_SKIP_TEXT_DECAL;

/** The source-label member naming the material the instance came from. */
constexpr const char *ASSET_SOURCE_NAME_PROP = "name";
/** The source-label member naming the library file, empty for a local one. */
constexpr const char *ASSET_SOURCE_LIBRARY_PROP = "library";
/** The source-label member carrying the asset type of the import. */
constexpr const char *ASSET_SOURCE_TYPE_PROP = "type";
/** The source-label subgroup of the imported rows' markers, as a set of names. */
constexpr const char *ASSET_SOURCE_ROWS_PROP = "rows";
/** The Smart Mask record's member naming the row the mask landed on, as a marker string. */
constexpr const char *ASSET_SOURCE_MASK_TARGET_PROP = "mask_target";
/** The Smart Mask record's subgroup of the laid-down mask items' markers, as a set of names. */
constexpr const char *ASSET_SOURCE_MASK_ITEMS_PROP = "mask_items";
/** The Smart Mask record's member: 0 = Replace the target mask, 1 = Add Corrections. */
constexpr const char *ASSET_SOURCE_MASK_MODE_PROP = "mask_mode";

void id_properties_ensure(Material &ma)
{
  if (ma.id.properties == nullptr) {
    ma.id.properties = bke::idprop::create_group("properties").release();
  }
}

/** Whether \a type is one of the smart asset kinds; None and out-of-range values are not. */
bool asset_type_is_valid(const PaintLayerAssetType type)
{
  switch (type) {
    case PaintLayerAssetType::None:
      return false;
    case PaintLayerAssetType::Material:
    case PaintLayerAssetType::Layer:
    case PaintLayerAssetType::Mask:
    case PaintLayerAssetType::Filter:
      return true;
  }
  return false;
}

void id_property_set_int(IDProperty *group, const char *name, const int value)
{
  IDP_ReplaceInGroup(group, bke::idprop::create(name, value).release());
}

void id_property_remove(IDProperty *group, const char *name)
{
  if (group == nullptr) {
    return;
  }
  if (IDProperty *prop = IDP_GetPropertyFromGroup(group, name)) {
    IDP_FreeFromGroup(group, prop);
  }
}

/* -------------------------------------------------------------------- */
/** \name Instance records
 *
 * Reading and writing the instances group. Every read also answers for the one-instance
 * #ASSET_SOURCE_PROP of an older file, as instance 1, but never writes: the record and the reload
 * below are the only writers, and they migrate the old label on their way.
 * \{ */

/** The instances group of \a ma, or null when the material holds none. */
const IDProperty *instances_group_get(const Material &ma)
{
  if (ma.id.properties == nullptr || ma.id.properties->type != IDP_GROUP) {
    return nullptr;
  }
  const IDProperty *group = IDP_GetPropertyFromGroup(ma.id.properties, ASSET_INSTANCES_PROP);
  return (group != nullptr && group->type == IDP_GROUP) ? group : nullptr;
}

IDProperty *instances_group_get(Material &ma)
{
  if (ma.id.properties == nullptr || ma.id.properties->type != IDP_GROUP) {
    return nullptr;
  }
  IDProperty *group = IDP_GetPropertyFromGroup(ma.id.properties, ASSET_INSTANCES_PROP);
  return (group != nullptr && group->type == IDP_GROUP) ? group : nullptr;
}

/** The instances group of \a ma, created when missing. */
IDProperty *instances_group_ensure(Material &ma)
{
  id_properties_ensure(ma);
  if (IDProperty *group = instances_group_get(ma)) {
    return group;
  }
  IDProperty *group = bke::idprop::create_group(ASSET_INSTANCES_PROP).release();
  IDP_ReplaceInGroup(ma.id.properties, group);
  return group;
}

/** The one-instance label of an older file, or null. */
const IDProperty *legacy_source_group_get(const Material &ma)
{
  if (ma.id.properties == nullptr || ma.id.properties->type != IDP_GROUP) {
    return nullptr;
  }
  const IDProperty *group = IDP_GetPropertyFromGroup(ma.id.properties, ASSET_SOURCE_PROP);
  if (group == nullptr || group->type != IDP_GROUP) {
    return nullptr;
  }
  /* The name member is what made the old label valid; keep the same test. */
  const IDProperty *name = IDP_GetPropertyFromGroup(group, ASSET_SOURCE_NAME_PROP);
  return (name != nullptr && name->type == IDP_STRING) ? group : nullptr;
}

/** The id an instance subgroup carries, from its member or its name; 0 when neither says one. */
int instance_group_id(const IDProperty &group)
{
  if (const IDProperty *id = IDP_GetPropertyFromGroup(&group, ASSET_INSTANCE_ID_PROP);
      id != nullptr && id->type == IDP_INT)
  {
    return IDP_int_get(id);
  }
  return atoi(group.name);
}

/** The marker string \a group's mask record names the target row by, or null. */
const char *instance_mask_target_read(const IDProperty &group)
{
  const IDProperty *target = IDP_GetPropertyFromGroup(&group, ASSET_SOURCE_MASK_TARGET_PROP);
  return (target != nullptr && target->type == IDP_STRING) ? IDP_string_get(target) : nullptr;
}

/**
 * Read the source-label members \a group carries into \a r_info; the id is left alone. False when
 * the group names no source material, which made the old label invalid and keeps it that way.
 */
bool instance_info_source_read(const IDProperty &group, PaintLayerAssetInstanceInfo &r_info)
{
  const IDProperty *name = IDP_GetPropertyFromGroup(&group, ASSET_SOURCE_NAME_PROP);
  if (name == nullptr || name->type != IDP_STRING) {
    return false;
  }
  r_info.name = IDP_string_get(name);
  if (const IDProperty *number = IDP_GetPropertyFromGroup(&group, ASSET_INSTANCE_NUMBER_PROP);
      number != nullptr && number->type == IDP_INT)
  {
    r_info.number = IDP_int_get(number);
  }
  if (r_info.number <= 0) {
    /* The old format carries no number; the label still reads as a first drop. */
    r_info.number = 1;
  }
  if (const IDProperty *library = IDP_GetPropertyFromGroup(&group, ASSET_SOURCE_LIBRARY_PROP);
      library != nullptr && library->type == IDP_STRING)
  {
    r_info.library = IDP_string_get(library);
  }
  r_info.type = PaintLayerAssetType::Material;
  if (const IDProperty *type = IDP_GetPropertyFromGroup(&group, ASSET_SOURCE_TYPE_PROP);
      type != nullptr && type->type == IDP_INT &&
      asset_type_is_valid(PaintLayerAssetType(IDP_int_get(type))))
  {
    r_info.type = PaintLayerAssetType(IDP_int_get(type));
  }
  r_info.is_mask = (r_info.type == PaintLayerAssetType::Mask);
  if (r_info.is_mask) {
    if (const char *target = instance_mask_target_read(group)) {
      r_info.mask_target = target;
    }
  }
  return true;
}

/**
 * Read \a group as one instance's info. False when the group is not an instance record (no name,
 * no usable id), so a stray member of the group is skipped rather than drawn.
 */
bool instance_info_read(const IDProperty &group, PaintLayerAssetInstanceInfo &r_info)
{
  r_info = PaintLayerAssetInstanceInfo();
  if (!instance_info_source_read(group, r_info)) {
    return false;
  }
  r_info.id = instance_group_id(group);
  return r_info.id > 0;
}

/** The markers of \a group's instance: the top-level rows the drop laid down. */
void instance_rows_read(const IDProperty &group, Set<UUID> &r_markers)
{
  if (const IDProperty *rows = IDP_GetPropertyFromGroup(&group, ASSET_SOURCE_ROWS_PROP);
      rows != nullptr && rows->type == IDP_GROUP)
  {
    for (const IDProperty &row : rows->data.group) {
      bUUID parsed;
      if (BLI_uuid_parse_string(&parsed, row.name)) {
        r_markers.add(parsed);
      }
    }
  }
}

/** The markers of \a group's mask instance: the mask items that drop laid down. */
void instance_mask_items_read(const IDProperty &group, Set<UUID> &r_markers)
{
  if (const IDProperty *items = IDP_GetPropertyFromGroup(&group, ASSET_SOURCE_MASK_ITEMS_PROP);
      items != nullptr && items->type == IDP_GROUP)
  {
    for (const IDProperty &item : items->data.group) {
      bUUID parsed;
      if (BLI_uuid_parse_string(&parsed, item.name)) {
        r_markers.add(parsed);
      }
    }
  }
}

/** Whether \a group's mask instance was recorded as Add Corrections (0 is Replace, the default). */
bool instance_mask_mode_is_add(const IDProperty &group)
{
  const IDProperty *mode = IDP_GetPropertyFromGroup(&group, ASSET_SOURCE_MASK_MODE_PROP);
  return mode != nullptr && mode->type == IDP_INT && IDP_int_get(mode) == 1;
}

/** The next free instance id: one past the highest any record carries. */
int instance_id_next(const IDProperty &instances)
{
  int highest = 0;
  for (const IDProperty &group : instances.data.group) {
    if (group.type != IDP_GROUP) {
      continue;
    }
    highest = std::max(highest, instance_group_id(group));
  }
  return highest + 1;
}

/** The next number among the instances of one asset (name and library), from 1. */
int instance_number_next(const IDProperty &instances,
                         const StringRefNull name,
                         const StringRefNull library)
{
  int highest = 0;
  for (const IDProperty &group : instances.data.group) {
    if (group.type != IDP_GROUP) {
      continue;
    }
    const IDProperty *other_name = IDP_GetPropertyFromGroup(&group, ASSET_SOURCE_NAME_PROP);
    if (other_name == nullptr || other_name->type != IDP_STRING ||
        !STREQ(IDP_string_get(other_name), name.c_str()))
    {
      continue;
    }
    const IDProperty *other_library = IDP_GetPropertyFromGroup(&group, ASSET_SOURCE_LIBRARY_PROP);
    const char *other_library_str = (other_library != nullptr && other_library->type == IDP_STRING) ?
                                        IDP_string_get(other_library) :
                                        "";
    if (!STREQ(other_library_str, library.c_str())) {
      continue;
    }
    PaintLayerAssetInstanceInfo info;
    if (instance_info_read(group, info)) {
      highest = std::max(highest, info.number);
    }
  }
  return highest + 1;
}

/**
 * Move a one-instance #ASSET_SOURCE_PROP into the instances group, as instance 1, and remove the
 * old label. Called by the writers (a record, a reload), so a read of an old file stays clean and
 * the first write brings the data across.
 */
void legacy_instance_migrate(Material &ma)
{
  const IDProperty *legacy = legacy_source_group_get(ma);
  if (legacy == nullptr || instances_group_get(ma) != nullptr) {
    return;
  }
  PaintLayerAssetInstanceInfo info;
  if (!instance_info_source_read(*legacy, info)) {
    return;
  }
  info.id = 1;
  info.number = 1;
  IDProperty *group = bke::idprop::create_group("1").release();
  id_property_set_int(group, ASSET_INSTANCE_ID_PROP, 1);
  id_property_set_int(group, ASSET_INSTANCE_NUMBER_PROP, 1);
  IDP_ReplaceInGroup(group,
                     bke::idprop::create(ASSET_SOURCE_NAME_PROP, info.name).release());
  IDP_ReplaceInGroup(group,
                     bke::idprop::create(ASSET_SOURCE_LIBRARY_PROP, info.library).release());
  id_property_set_int(group, ASSET_SOURCE_TYPE_PROP, int(info.type));
  if (const IDProperty *rows = IDP_GetPropertyFromGroup(legacy, ASSET_SOURCE_ROWS_PROP)) {
    IDP_ReplaceInGroup(group, IDP_CopyProperty(rows));
  }
  IDP_ReplaceInGroup(instances_group_ensure(ma), group);
  id_property_remove(ma.id.properties, ASSET_SOURCE_PROP);
}

/** Replace \a instance's `rows` with the markers of \a imported_rows, keeping id and number. */
void instance_rows_update(Material &ma,
                          const int instance_id,
                          const Span<const MaterialPaintLayer *> imported_rows)
{
  legacy_instance_migrate(ma);
  IDProperty *instances = instances_group_get(ma);
  if (instances == nullptr) {
    return;
  }
  for (IDProperty &group : instances->data.group) {
    if (group.type != IDP_GROUP || instance_group_id(group) != instance_id) {
      continue;
    }
    IDProperty *rows = bke::idprop::create_group(ASSET_SOURCE_ROWS_PROP).release();
    for (const MaterialPaintLayer *row : imported_rows) {
      if (row == nullptr) {
        continue;
      }
      /* The marker is the one identity the row keeps through undo, save and a reload of the file;
       * formatted as the property's name, a group of them reads back as a set. */
      char marker[UUID_STRING_SIZE];
      BLI_uuid_format(marker, row->marker);
      IDP_ReplaceInGroup(rows, bke::idprop::create(marker, 1).release());
    }
    IDP_ReplaceInGroup(&group, rows);
    return;
  }
}

/** Replace \a instance's `mask_items` with the markers of \a imported_items, keeping the rest. */
void instance_mask_items_update(Material &ma,
                                const int instance_id,
                                const Span<const MaterialPaintLayer *> imported_items)
{
  IDProperty *instances = instances_group_get(ma);
  if (instances == nullptr) {
    return;
  }
  for (IDProperty &group : instances->data.group) {
    if (group.type != IDP_GROUP || instance_group_id(group) != instance_id) {
      continue;
    }
    /* The same marker-as-name trick the rows set uses, and no migrate: a mask instance never
     * existed in the one-instance format, so this record is already in the instances group. */
    IDProperty *items = bke::idprop::create_group(ASSET_SOURCE_MASK_ITEMS_PROP).release();
    for (const MaterialPaintLayer *item : imported_items) {
      if (item == nullptr) {
        continue;
      }
      char marker[UUID_STRING_SIZE];
      BLI_uuid_format(marker, item->marker);
      IDP_ReplaceInGroup(items, bke::idprop::create(marker, 1).release());
    }
    IDP_ReplaceInGroup(&group, items);
    return;
  }
}

/** \} */

/** Mirror one property into the asset metadata group, when the ID is already an asset. */
void asset_property_set(AssetMetaData *asset_data, const char *name, const int value)
{
  if (asset_data != nullptr) {
    BKE_asset_metadata_idprop_ensure(asset_data, bke::idprop::create(name, value).release());
  }
}

/** Mirror a whole group into the asset metadata, replacing the copy of an earlier build. */
void asset_property_group_set(AssetMetaData *asset_data, const IDProperty *group)
{
  if (asset_data != nullptr) {
    BKE_asset_metadata_idprop_ensure(asset_data, IDP_CopyProperty(group));
  }
}

/** Visit \a row and everything it owns: corrections, mask items and folder children. */
void paint_layer_asset_walk(const MaterialPaintLayer &row,
                            const FunctionRef<void(const MaterialPaintLayer &)> fn)
{
  fn(row);
  for (const MaterialPaintLayer &effect : row.effects) {
    paint_layer_asset_walk(effect, fn);
  }
  for (const MaterialPaintLayer &item : row.mask_stack) {
    paint_layer_asset_walk(item, fn);
  }
  for (const MaterialPaintLayer &child : row.children) {
    paint_layer_asset_walk(child, fn);
  }
}

/**
 * Visit every stack row of \a list at any depth, a folder's children included. A row for which \a
 * is_root answers true is handed to \a fn whole -- walking its subtree is the caller's job
 * (#paint_layer_asset_walk) -- and its children are not visited again: a root laid under another
 * root of the same instance would otherwise make the caller act on its items twice.
 */
void paint_layer_stack_walk_list(ListBaseT<MaterialPaintLayer> &list,
                                 const FunctionRef<bool(const MaterialPaintLayer &)> is_root,
                                 const FunctionRef<void(MaterialPaintLayer &)> fn)
{
  for (MaterialPaintLayer &row : list) {
    if (is_root(row)) {
      fn(row);
      continue;
    }
    if (BKE_paint_layers_is_folder(row)) {
      paint_layer_stack_walk_list(row.children, is_root, fn);
    }
  }
}

/** The marker subgroup of \a item's kind-property group, made when it has none. */
IDProperty *item_param_marks_ensure(MaterialPaintLayer &item)
{
  if (item.system_properties == nullptr) {
    item.system_properties = bke::idprop::create_group("kind").release();
  }
  IDProperty *marks = IDP_GetPropertyFromGroup(item.system_properties, ASSET_PARAMS_PROP_NAME);
  if (marks != nullptr && marks->type == IDP_GROUP) {
    return marks;
  }
  marks = bke::idprop::create_group(ASSET_PARAMS_PROP_NAME).release();
  IDP_ReplaceInGroup(item.system_properties, marks);
  return marks;
}

/** Collect every marker saved with \a rows; a reader pointed at one of them keeps its reference. */
void portability_markers_collect(const MaterialPaintLayer &row,
                                 const bool mask_only,
                                 Vector<bUUID> &r_markers)
{
  if (mask_only) {
    for (const MaterialPaintLayer &item : row.mask_stack) {
      r_markers.append(item.marker);
    }
    return;
  }
  r_markers.append(row.marker);
  for (const MaterialPaintLayer &item : row.mask_stack) {
    portability_markers_collect(item, false, r_markers);
  }
  for (const MaterialPaintLayer &effect : row.effects) {
    portability_markers_collect(effect, false, r_markers);
  }
  for (const MaterialPaintLayer &child : row.children) {
    portability_markers_collect(child, false, r_markers);
  }
}

bool portability_marker_saved(const Vector<bUUID> &markers, const bUUID &marker)
{
  for (const bUUID &saved : markers) {
    if (BLI_uuid_equal(saved, marker)) {
      return true;
    }
  }
  return false;
}

/** Account for one map once: a map carried by several records is still one image in the asset. */
void portability_image_note(const Image &image,
                            Set<const Image *> &r_seen,
                            PaintLayerAssetPortability &r_portability)
{
  if (!r_seen.add(&image)) {
    return;
  }
  switch (image.source) {
    case IMA_SRC_FILE:
    case IMA_SRC_TILED:
      /* A UDIM set reads its tiles from files just like a single file image does. */
      if (!BKE_image_has_packedfile(&image)) {
        r_portability.external_image_num++;
      }
      break;
    case IMA_SRC_SEQUENCE:
    case IMA_SRC_MOVIE:
    case IMA_SRC_VIEWER:
      r_portability.movie_image_num++;
      break;
    case IMA_SRC_GENERATED:
      break;
  }
}

void portability_walk(const MaterialPaintLayer &row,
                      const Vector<bUUID> &saved_markers,
                      Set<const Image *> &r_seen_images,
                      PaintLayerAssetPortability &r_portability)
{
  if (row.source == MA_PAINT_LAYER_SOURCE_CURVE_PATCH) {
    r_portability.curve_patch_num++;
  }
  if (row.source == MA_PAINT_LAYER_SOURCE_TEXT) {
    r_portability.text_decal_num++;
  }
  if (row.source == MA_PAINT_LAYER_SOURCE_MATERIAL && row.material != nullptr) {
    r_portability.material_source_num++;
  }
  /* A Mesh Map row travels as its atlas type alone, so the inserted row reads the target
   * material's baked maps. Counted to warn about, never to block the save. */
  if (row.source == MA_PAINT_LAYER_SOURCE_MESH_MAP) {
    r_portability.mesh_map_num++;
  }
  if ((row.object_mask_flag & MA_PAINT_LAYER_OBJECT_MASK_ACTIVE) != 0) {
    r_portability.object_mask_num++;
  }
  if (paint_layer_kind_reads_anchor_point(row) && !BLI_uuid_is_nil(row.anchor_point_source) &&
      !portability_marker_saved(saved_markers, row.anchor_point_source))
  {
    r_portability.foreign_reader_num++;
  }
  for (const int i : IndexRange(row.channels_num)) {
    if (row.channels[i].image != nullptr) {
      portability_image_note(*row.channels[i].image, r_seen_images, r_portability);
    }
  }

  for (const MaterialPaintLayer &item : row.mask_stack) {
    portability_walk(item, saved_markers, r_seen_images, r_portability);
  }
  for (const MaterialPaintLayer &effect : row.effects) {
    portability_walk(effect, saved_markers, r_seen_images, r_portability);
  }
  for (const MaterialPaintLayer &child : row.children) {
    portability_walk(child, saved_markers, r_seen_images, r_portability);
  }
}

void portability_mask_walk(const MaterialPaintLayer &row,
                           const Vector<bUUID> &saved_markers,
                           Set<const Image *> &r_seen_images,
                           PaintLayerAssetPortability &r_portability)
{
  for (const MaterialPaintLayer &item : row.mask_stack) {
    /* Only the mask stack is saved: the item's own content and children stay behind. */
    if (item.source == MA_PAINT_LAYER_SOURCE_CURVE_PATCH) {
      r_portability.curve_patch_num++;
    }
    if (item.source == MA_PAINT_LAYER_SOURCE_TEXT) {
      r_portability.text_decal_num++;
    }
    if (item.source == MA_PAINT_LAYER_SOURCE_MATERIAL && item.material != nullptr) {
      r_portability.material_source_num++;
    }
    if (item.source == MA_PAINT_LAYER_SOURCE_MESH_MAP) {
      r_portability.mesh_map_num++;
    }
    if ((item.object_mask_flag & MA_PAINT_LAYER_OBJECT_MASK_ACTIVE) != 0) {
      r_portability.object_mask_num++;
    }
    if (paint_layer_kind_reads_anchor_point(item) && !BLI_uuid_is_nil(item.anchor_point_source) &&
        !portability_marker_saved(saved_markers, item.anchor_point_source))
    {
      r_portability.foreign_reader_num++;
    }
    for (const int i : IndexRange(item.channels_num)) {
      if (item.channels[i].image != nullptr) {
        portability_image_note(*item.channels[i].image, r_seen_images, r_portability);
      }
    }
  }
}

/**
 * Judge the saved rows \a row-wise as a Smart Filter's members: each must be an effect row of the
 * pointwise shape the chain's unfolding lays (#paint_layer_effect_is_smart_filter_member), and a
 * folder in the saved set is a member the definition cannot hold at all. Everything refused is
 * counted into #PaintLayerAssetPortability::chain_unsupported_num; every member accepted is
 * counted into #chain_member_num, so a report can say what the save would have carried.
 *
 * The generic walk still runs for a Filter save (a Curve Patch or a Text Decal hiding under a
 * member is worth its own word), but the members are what blocks it: the definitions the chain
 * reads are effect rows, so their nested lists are empty and the generic counts answer for the
 * members alone anyway.
 */
static void portability_filter_members_walk(const Span<const MaterialPaintLayer *> rows,
                                            PaintLayerAssetPortability &r_portability)
{
  for (const MaterialPaintLayer *row : rows) {
    if (row == nullptr) {
      continue;
    }
    if (BKE_paint_layers_is_folder(*row) || !paint_layer_effect_is_smart_filter_member(*row)) {
      r_portability.chain_unsupported_num++;
      continue;
    }
    r_portability.chain_member_num++;
  }
}

}  // namespace

const char *BKE_paint_layers_asset_type_label(const PaintLayerAssetType type)
{
  switch (type) {
    case PaintLayerAssetType::Mask:
      return "Smart Mask";
    case PaintLayerAssetType::Layer:
      return "Smart Layer";
    case PaintLayerAssetType::Material:
      return "Smart Material";
    case PaintLayerAssetType::Filter:
      return "Smart Filter";
    case PaintLayerAssetType::None:
      break;
  }
  return "Smart Material";
}

PaintLayerAssetType BKE_paint_layers_asset_type_get(const Material &ma)
{
  const IDProperty *prop = nullptr;
  const IDProperty *version = nullptr;
  if (ma.id.properties != nullptr && ma.id.properties->type == IDP_GROUP) {
    prop = IDP_GetPropertyFromGroup(ma.id.properties, ASSET_TYPE_PROP);
    version = IDP_GetPropertyFromGroup(ma.id.properties, ASSET_VERSION_PROP);
  }
  if (prop == nullptr && ma.id.asset_data != nullptr) {
    prop = BKE_asset_metadata_idprop_find(ma.id.asset_data, ASSET_TYPE_PROP);
    version = BKE_asset_metadata_idprop_find(ma.id.asset_data, ASSET_VERSION_PROP);
  }
  if (prop == nullptr || prop->type != IDP_INT) {
    return PaintLayerAssetType::None;
  }
  if (version != nullptr && version->type == IDP_INT && IDP_int_get(version) > ASSET_VERSION) {
    return PaintLayerAssetType::None;
  }
  const int value = IDP_int_get(prop);
  if (!asset_type_is_valid(PaintLayerAssetType(value))) {
    return PaintLayerAssetType::None;
  }
  return PaintLayerAssetType(value);
}

bool BKE_paint_layers_asset_is_filter_definition(const Material &ma)
{
  return BKE_paint_layers_asset_type_get(ma) == PaintLayerAssetType::Filter;
}

const char *BKE_paint_layers_asset_default_catalog(const PaintLayerAssetType type)
{
  switch (type) {
    case PaintLayerAssetType::Mask:
      return "Paint/Smart Masks";
    case PaintLayerAssetType::Layer:
      return "Paint/Smart Layers";
    case PaintLayerAssetType::Material:
      return "Paint/Smart Materials";
    case PaintLayerAssetType::Filter:
      return "Paint/Smart Filters";
    default:
      return "";
  }
}

void BKE_paint_layers_asset_type_set(Material &ma, const PaintLayerAssetType type)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return;
  }
  id_properties_ensure(ma);
  id_property_set_int(ma.id.properties, ASSET_TYPE_PROP, int(type));
  id_property_set_int(ma.id.properties, ASSET_VERSION_PROP, ASSET_VERSION);

  asset_property_set(ma.id.asset_data, ASSET_TYPE_PROP, int(type));
  asset_property_set(ma.id.asset_data, ASSET_VERSION_PROP, ASSET_VERSION);
}

void BKE_paint_layers_asset_metadata_apply(Material &asset,
                                           const PaintLayerAssetType type,
                                           const StringRef description,
                                           const bUUID &catalog_id,
                                           const StringRef catalog_simple_name)
{
  if (!BKE_paint_layers_edit_guard(asset, nullptr)) {
    return;
  }
  /* Mirror the tag into the asset metadata now that it exists, so the Asset Browser sees it too. */
  BKE_paint_layers_asset_type_set(asset, type);
  AssetMetaData *meta = asset.id.asset_data;
  if (meta == nullptr) {
    return;
  }
  if (meta->description != nullptr) {
    MEM_delete_void(static_cast<void *>(meta->description));
    meta->description = nullptr;
  }
  const std::string description_text =
      description.is_empty() ? "Smart paint asset saved from a layered material's stack" :
                               std::string(description);
  meta->description = BLI_strdup(description_text.c_str());
  BKE_asset_metadata_tag_ensure(meta, "Paint");
  BKE_asset_metadata_tag_ensure(meta, BKE_paint_layers_asset_type_label(type));
  BKE_asset_metadata_catalog_id_set(
      meta, catalog_id, std::string(catalog_simple_name).c_str());
}

void BKE_paint_layers_asset_type_clear(Material &ma)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return;
  }
  id_property_remove(ma.id.properties, ASSET_TYPE_PROP);
  id_property_remove(ma.id.properties, ASSET_VERSION_PROP);
  if (ma.id.asset_data != nullptr) {
    id_property_remove(ma.id.asset_data->properties, ASSET_TYPE_PROP);
    id_property_remove(ma.id.asset_data->properties, ASSET_VERSION_PROP);
  }
}

PaintLayerAssetPortability BKE_paint_layers_asset_portability_check(
    const Material & /*source*/,
    const Span<const MaterialPaintLayer *> rows,
    const PaintLayerAssetType type)
{
  PaintLayerAssetPortability portability;
  Vector<bUUID> saved_markers;
  const bool mask_only = (type == PaintLayerAssetType::Mask);
  for (const MaterialPaintLayer *row : rows) {
    if (row != nullptr) {
      portability_markers_collect(*row, mask_only, saved_markers);
    }
  }

  Set<const Image *> seen_images;
  for (const MaterialPaintLayer *row : rows) {
    if (row == nullptr) {
      continue;
    }
    if (mask_only) {
      portability_mask_walk(*row, saved_markers, seen_images, portability);
    }
    else {
      portability_walk(*row, saved_markers, seen_images, portability);
    }
  }
  /* A Filter save is judged on its members, not on what hangs under them: the saved rows are the
   * effect rows the chain definition holds, so the member walk above is the walk that counts. */
  if (type == PaintLayerAssetType::Filter) {
    portability_filter_members_walk(rows, portability);
  }
  return portability;
}

/* -------------------------------------------------------------------- */
/** \name Smart Filter definition
 *
 * A Filter asset's rows are effect rows: the chain definition is the asset material's stack read
 * as a list of corrections, which is what the dynamic chain descriptor walks and what the
 * composite unfolding lays. The ordinary rows import cannot build that -- it validates its rows
 * against the source's stack lists, and a correction hangs on a row's effects list, not on a
 * stack list -- so the definition is copied here, member by member, with the same item copy every
 * other import path uses.
 * \{ */

/**
 * Copy the Smart Filter members \a rows into \a asset's stack, unlinked copies placed at the root
 * in the saved order. Every member keeps its role and its kind -- the copy is the plain item
 * duplicate, markers of their own, maps of their own -- so the definition reads exactly like the
 * stack the user built the chain from. The asset's channel set is widened to every channel the
 * members work in first: the composite unfolding judges each member against the definition
 * material's set, and a set without a member's channel would silently drop that member from every
 * instance.
 *
 * The members' pointwise shapes were judged before this ran (the portability walk the create
 * refuses on), so what arrives here is only ever what the unfolding can lay. \a image_policy is
 * the save's painted-map policy, the same one the other types' imports carry.
 */
static bool paint_layer_filter_members_copy(Main &bmain,
                                            Material &asset,
                                            const Span<const MaterialPaintLayer *> rows,
                                            const PaintLayerImageImportPolicy image_policy)
{
  uint32_t member_channels = 0;
  for (const MaterialPaintLayer *row : rows) {
    if (row == nullptr) {
      return false;
    }
    for (const int i : IndexRange(row->channels_num)) {
      const int channel = row->channels[i].channel;
      if (channel >= 0 && channel < PAINT_MATERIAL_CHANNEL_NUM) {
        member_channels |= uint32_t(1) << channel;
      }
    }
  }
  if (member_channels != 0) {
    BKE_paint_layers_channel_set_mask_set(asset,
                                          BKE_paint_layers_channel_set_mask_get(asset) |
                                              member_channels);
  }

  PaintLayerMarkerMap marker_map;
  PaintLayerCopyOptions copy_options;
  /* The same flags a Smart asset import carries: the members bring no Curve Patch and no Text
   * Decal (both refused by the member walk), and their maps follow the save's policy. */
  copy_options.flags = SMART_ASSET_IMPORT_FLAGS;
  copy_options.image_policy = image_policy;
  copy_options.copy_assigned_maps = true;
  for (const MaterialPaintLayer *row : rows) {
    MaterialPaintLayer *copy = paint_layer_item_duplicate(bmain, asset, *row, &marker_map,
                                                          copy_options);
    if (copy == nullptr) {
      /* A half-copied definition would lay a chain the asset does not describe: the create
       * frees the asset material on a false answer, so the copies made so far go with it. */
      return false;
    }
    BLI_addtail(&asset.paint_layers, copy);
    paint_layer_anchor_point_refs_remap(*copy, marker_map);
    paint_layer_anchor_point_foreign_ref_clear(asset, *copy);
  }
  if (BLI_listbase_is_empty(&asset.paint_layers)) {
    return false;
  }
  asset.paint_layers_flag |= MA_PAINT_LAYERED;
  BKE_paint_layers_text_decal_invalidate(asset);
  BKE_paint_layers_curve_patch_object_invalidate(asset);
  BKE_paint_layers_tag_edited(asset);
  return true;
}

/** \} */

Material *BKE_paint_layers_asset_create(Main &bmain,
                                        Material &source,
                                        const Span<const MaterialPaintLayer *> rows,
                                        const PaintLayerAssetType type,
                                        const char *name,
                                        const PaintLayerImageImportPolicy image_policy,
                                        PaintLayerImportResult *r_result)
{
  if (rows.is_empty() || !asset_type_is_valid(type)) {
    return nullptr;
  }
  if ((type == PaintLayerAssetType::Mask || type == PaintLayerAssetType::Layer) &&
      rows.size() != 1)
  {
    return nullptr;
  }
  for (const MaterialPaintLayer *row : rows) {
    if (row == nullptr) {
      return nullptr;
    }
    /* A Filter save's rows are the definition's members -- effect rows hanging on their owner
     * rows' effects lists, which no stack list owns. Every other type saves stack rows, and a
     * row the source's stack does not hold is foreign to it. Whether the members qualify at all
     * is the portability walk's answer below. */
    if (type != PaintLayerAssetType::Filter &&
        BKE_paint_layers_owner_list(source, *row) == nullptr)
    {
      return nullptr;
    }
  }
  /* A Filter save out of a Smart Filter definition is refused here, not judged: the rows that
   * live in a definition are already a chain's members, and saving them again would build a
   * definition out of a definition -- a chain of chains, which this build does not unfold (the
   * member walk below would refuse a chain row among the members, but the members of a
   * definition carry no corrections for it to judge, so the save would pass by reading nothing).
   * The editor's save operator reports the refusal in its own words before reaching this. */
  if (type == PaintLayerAssetType::Filter && BKE_paint_layers_asset_is_filter_definition(source)) {
    return nullptr;
  }
  /* Curve Patch payload is private tool state and its curves live in the source geometry; the
   * core refuses before any ID is created, so a caller cannot leak an asset material. For a
   * Filter save this is also where a non-conforming member (a Blur, a transform, a plain layer
   * saved as a member) is refused: the chain's unfolding cannot lay it. */
  if (BKE_paint_layers_asset_portability_check(source, rows, type).blocking()) {
    return nullptr;
  }
  if (type == PaintLayerAssetType::Mask && BKE_paint_layers_mask_branch_has_anchor(*rows[0])) {
    return nullptr;
  }

  char default_name[MAX_ID_NAME - 2];
  if (name == nullptr || name[0] == '\0') {
    STRNCPY(default_name, BKE_paint_layers_asset_type_label(type));
    name = default_name;
  }

  Material *asset = BKE_material_add(&bmain, name);
  if (asset == nullptr) {
    return nullptr;
  }

  bool ok = false;
  if (type == PaintLayerAssetType::Mask) {
    /* A Material needs a row to own the mask, but the row's own content is not the asset: the
     * import below copies the mask stack and nothing else. The row is the asset's one container. */
    MaterialPaintLayer *holder = BKE_paint_layers_add(
        *asset, rows[0]->name, nullptr, PaintLayerPlace::Above);
    if (holder != nullptr) {
      /* The mask has nothing to hide on the asset's own preview unless the row under it shows
       * something: a flat white fill makes the preview read as the mask's coverage. It is not
       * imported: a Smart Mask brings #mask_stack alone. */
      holder->source = MA_PAINT_LAYER_SOURCE_CONSTANT;
      if (BKE_paint_layers_channel_add(*asset, holder, PAINT_MATERIAL_CHANNEL_BASE_COLOR) !=
          nullptr)
      {
        const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        BKE_paint_layers_channel_set_value(
            *asset, holder, PAINT_MATERIAL_CHANNEL_BASE_COLOR, white);
      }
    }
    PaintLayerImportParams params;
    params.mode = PaintLayerImportMode::Mask;
    params.anchor = holder;
    /* Mask mode copies the mask stack only. The skip flag still applies to a Curve Patch correction
     * in that stack; the source-channel flag has no meaning here. */
    params.flags = SMART_ASSET_IMPORT_FLAGS;
    params.image_policy = image_policy;
    /* A Fill correction's map is a texture the user assigned, not painted data: the asset has to
     * carry it whatever the painted-map policy says. */
    params.copy_assigned_maps = true;
    ok = holder != nullptr &&
         BKE_paint_layers_import_rows(bmain, *asset, source, rows, params, r_result);
  }
  else if (type == PaintLayerAssetType::Filter) {
    /* The definition's members are effect rows: no holder row and no rows import, the copies go
     * straight into the asset's stack, roles kept (see the section above). The members' pointwise
     * shapes were the portability walk's to refuse; arriving here, the caller is guaranteed a
     * definition the chain descriptor and the unfolding both read. */
    ok = paint_layer_filter_members_copy(bmain, *asset, rows, image_policy);
  }
  else {
    PaintLayerImportParams params;
    params.mode = PaintLayerImportMode::Rows;
    params.place = PaintLayerPlace::Above;
    params.flags = SMART_ASSET_IMPORT_FLAGS;
    params.image_policy = image_policy;
    /* Textures assigned to a Fill row or correction travel with the asset, unlike painted maps,
     * which the policy may strip. */
    params.copy_assigned_maps = true;
    ok = BKE_paint_layers_import_rows(bmain, *asset, source, rows, params, r_result);
  }

  if (!ok) {
    BKE_id_free(&bmain, asset);
    return nullptr;
  }

  /* A source that was itself a smart asset marked its exposed parameters on the way in; the new
   * asset is not an instance of anything, so the labels go before its own list is built. */
  BKE_paint_layers_asset_params_unbind(*asset);
  /* Tag the asset now, so a material that is never marked still reads as a Smart asset. */
  BKE_paint_layers_asset_type_set(*asset, type);
  BKE_paint_layers_asset_params_expose(*asset);
  return asset;
}

/** Whether \a item or anything attached to it is an Anchor Point or a reader. */
static bool paint_layer_has_anchor_point(const MaterialPaintLayer &item)
{
  if (BKE_paint_layers_is_anchor_point(item) || BKE_paint_layers_reads_anchor_point(item)) {
    return true;
  }
  for (const MaterialPaintLayer &effect : item.effects) {
    if (paint_layer_has_anchor_point(effect)) {
      return true;
    }
  }
  for (const MaterialPaintLayer &nested : item.mask_stack) {
    if (paint_layer_has_anchor_point(nested)) {
      return true;
    }
  }
  return false;
}

bool BKE_paint_layers_mask_branch_has_anchor(const MaterialPaintLayer &row)
{
  for (const MaterialPaintLayer &item : row.mask_stack) {
    if (paint_layer_has_anchor_point(item)) {
      return true;
    }
  }
  return false;
}

const MaterialPaintLayer *BKE_paint_layers_asset_mask_holder_find(const Material &asset)
{
  for (const MaterialPaintLayer &row : asset.paint_layers) {
    if (row.mask_stack.first != nullptr) {
      return &row;
    }
  }
  return nullptr;
}

/* -------------------------------------------------------------------- */
/** \name Smart Filter instance
 *
 * A Filter asset imports nothing: the drop lays one chain row on the target row and the asset
 * material stays the definition both the descriptor and the composite read through it. The values
 * the instance carries are seeded here from the asset's exposed-parameters list, one override per
 * exposed (member, parameter), keyed the way the descriptor named the aggregate parameter -- so
 * the instance's panel edits the same property the unfolding reads back.
 * \{ */

/**
 * Seed the chain instance's exposed parameter values from \a asset.
 *
 * The asset's list is keyed by member name, each entry one integer per exposed parameter named
 * after it and carrying its position in the member's own schema -- the shape
 * #BKE_paint_layers_asset_params_expose built. Every entry is checked against the member's live
 * schema the way an import marks its copies: a position that no longer names that parameter is a
 * stale label and is skipped, not guessed. Two members of one name share an entry, and each of
 * them is seeded from its own stored value -- the entry says what is offered, not what it is.
 *
 * The value is the member's current one, read through its typed accessor at the entry's position
 * (a schema default where nothing is stored), and written into the instance's own properties under
 * the member key the dynamic descriptor named. The typed setters create the property with the
 * schema's range and label as UI data, so the instance's aggregate panel draws without another
 * step. Payload parameters -- a ramp, the curves, a color balance, a channel mixer -- are not
 * seeded (v1): their values live in the member's payloads, the unfolding passes those through
 * whole, and an instance override of them has no reader.
 *
 * Every seeded parameter is also marked the way an imported row is (an Int 1 in the instance's
 * binding-marker group), so the Smart-asset instance panel lists the aggregate parameters with
 * their per-instance switches like any other import's.
 */
static void paint_layer_filter_instance_params_seed(MaterialPaintLayer &instance, const Material &asset)
{
  const IDProperty *exposed = BKE_paint_layers_asset_params_get(asset);
  const PaintLayerKindInfo *instance_kind = paint_layer_kind_of(instance);
  if (exposed == nullptr || instance_kind == nullptr) {
    return;
  }
  for (const MaterialPaintLayer &member : asset.paint_layers) {
    const IDProperty *entry = IDP_GetPropertyFromGroup(exposed, member.name);
    if (entry == nullptr || entry->type != IDP_GROUP) {
      continue;
    }
    const PaintLayerKindInfo *member_kind = paint_layer_kind_of(member);
    if (member_kind == nullptr) {
      continue;
    }
    for (const IDProperty &mark : entry->data.group) {
      if (mark.type != IDP_INT) {
        continue;
      }
      const int position = IDP_int_get(&mark);
      if (position < 0 || position >= member_kind->params_num ||
          strcmp(member_kind->params[position].name, mark.name) != 0)
      {
        continue;
      }
      const PaintLayerKindParam &param = member_kind->params[position];
      switch (param.type) {
        case PaintLayerKindParamType::Ramp:
        case PaintLayerKindParamType::Curves:
        case PaintLayerKindParamType::ColorBalance:
        case PaintLayerKindParamType::ChannelMixer:
          /* Not offered to the instance in v1: the member's payload is the value, and the
           * unfolding carries it whole. The aggregate entry still names it, so the panel of the
           * asset itself keeps its switch; the instance reads the member's payload either way. */
          continue;
        default:
          break;
      }
      const std::string key = paint_layer_chain_member_param_key(member.marker, param.name);
      const int aggregate = paint_layer_kind_param_index(instance, key.c_str());
      if (aggregate < 0) {
        /* The instance's schema names no such member: the definition moved since the list was
         * built, and a value with no slot to land in is dropped, not misfiled. */
        continue;
      }
      switch (param.type) {
        case PaintLayerKindParamType::Int:
        case PaintLayerKindParamType::Enum:
          paint_layer_kind_param_int_set(instance, aggregate,
                                         paint_layer_kind_param_int_get(member, position));
          break;
        case PaintLayerKindParamType::Bool:
          paint_layer_kind_param_bool_set(instance, aggregate,
                                          paint_layer_kind_param_bool_get(member, position));
          break;
        case PaintLayerKindParamType::Color: {
          float color[4];
          paint_layer_kind_param_color_get(member, position, color);
          paint_layer_kind_param_color_set(instance, aggregate, color);
          break;
        }
        case PaintLayerKindParamType::Vector: {
          float vector[3];
          paint_layer_kind_param_vector_get(member, position, vector);
          paint_layer_kind_param_vector_set(instance, aggregate, vector);
          break;
        }
        default:
          paint_layer_kind_param_set(instance, aggregate,
                                     paint_layer_kind_param_get(member, position));
          break;
      }
      IDP_ReplaceInGroup(item_param_marks_ensure(instance),
                         bke::idprop::create(key, 1).release());
    }
  }
}

/**
 * Whether \a anchor is the aim of a Smart Filter's mask landing: one of a row's mask corrections,
 * the base mask included out. The base has no listing of its own (the stack walk skips it), so a
 * drop can never aim at it; a script that names it asks for the content landing on the row, which
 * a stack-row anchor names directly.
 */
static bool paint_layer_anchor_is_mask_landing(const MaterialPaintLayer *anchor)
{
  return anchor != nullptr && anchor->role == MA_PAINT_LAYER_ROLE_MASK_ITEM &&
         (anchor->flag & MA_PAINT_LAYER_MASK_BASE) == 0;
}

/**
 * Whether the mask form of a Smart Filter can lay \a asset: every effect row of the definition is
 * a pointwise member the mask unfolding describes (#composite_mask_item_chain).
 *
 * The mask form skips a CPU-computed member on purpose: a mask item has no effect stage to read the
 * member's result texture from, and folding a Blur or a node-group filter as a pointwise mask
 * filter would shade it as a no-op. The save-time contract lets such a member into a definition (the
 * content form lays it), so the mask landing has to refuse the definition instead of laying a chain
 * with members silently missing.
 */
static bool paint_layer_filter_mask_landable(const Material &asset)
{
  bool any = false;
  for (const MaterialPaintLayer &member : asset.paint_layers) {
    if (member.role != MA_PAINT_LAYER_ROLE_EFFECT) {
      /* A definition holds effect rows only; a hand-made one with another shape has no mask
       * landing either. */
      return false;
    }
    if (!paint_layer_effect_is_smart_filter_member(member) ||
        paint_layer_effect_is_cpu_computed(member))
    {
      return false;
    }
    any = true;
  }
  return any;
}

/**
 * Lay the Smart Filter instance as a mask item: one chain row on the mask \a anchor_item belongs
 * to, named after the asset and reading the asset material as its definition -- the mask form of
 * the content landing below, the composite unfolding the definition's members over the mask grey
 * the way the mask filters fold. The kind table allows the chain the mask role, and the row bake
 * already carries a row whose mask holds a chain (#paint_layer_row_needs_bake), so the laid item
 * is baked with its row like any mask filter.
 *
 * The mask folds over a base mask, and #BKE_paint_layers_mask_filter_add asks for one: the add
 * path that lands a mask correction makes it first (white, changing nothing until the item does),
 * and the same pair is made here. The definition link is a material user like the content
 * landing's, and the instance's values are seeded from the asset's exposed list through the same
 * helper, so the aggregate panel reads the mask landing like the content one. The item is moved
 * beside the one the drop aimed at afterwards, so the line the drop drew names the place it landed
 * at; a move that cannot place it (the aim vanished under the write) leaves it at the tail the add
 * laid it at, which is the landing the place would have asked for anyway.
 *
 * \a r_result names the row the user sees: #first is the target row (a mask item has no ordinal of
 * its own, and the undo step highlights what the drop landed on), #rows one, and the chain item is
 * in #imported_mask_items -- the shape a Smart Mask instance records, so the mask landing's record
 * names its target and its item the same way.
 */
static bool paint_layer_filter_mask_instance_insert(Material &dst,
                                                    Material &asset,
                                                    MaterialPaintLayer &anchor_item,
                                                    const PaintLayerPlace place,
                                                    PaintLayerImportResult *r_result)
{
  MaterialPaintLayer *target = BKE_paint_layers_mask_item_owner(dst, anchor_item);
  if (target == nullptr) {
    return false;
  }
  /* Like any mask correction, the chain folds over the base mask: made first, white, so it
   * changes nothing until the item does. */
  if (BKE_paint_layers_mask_base(*target) == nullptr &&
      BKE_paint_layers_mask_add(dst, target, 1.0f) == nullptr)
  {
    return false;
  }
  MaterialPaintLayer *instance = BKE_paint_layers_mask_filter_add(
      dst, target, MA_PAINT_LAYER_FILTER_CHAIN, asset.id.name + 2);
  if (instance == nullptr) {
    return false;
  }
  /* The chain reads its definition through the row's material pointer, shared between the
   * instances of the asset: the user count is the one a Source Material row's pointer takes, and
   * releasing the item releases it. */
  instance->material = &asset;
  id_us_plus(&asset.id);
  /* The seed runs after the link: the aggregate schema the values are filed under resolves
   * through the definition. */
  paint_layer_filter_instance_params_seed(*instance, asset);
  /* Beside the aimed item: the drop's line named the seam, and a mask item has no place of its own
   * beyond that (Into reads as above, the way a one-line row's middle reads as a side). */
  const PaintLayerPlace move_place =
      (place == PaintLayerPlace::Below) ? PaintLayerPlace::Below : PaintLayerPlace::Above;
  BKE_paint_layers_edit_move(dst, *instance, &anchor_item, move_place);
  /* The filter add tagged the empty chain item; the definition link, the seeded values and the
   * move came after, so the description the composite reads is tagged here once more. */
  BKE_paint_layers_tag_edited(dst);

  if (r_result != nullptr) {
    *r_result = {};
    r_result->first = target;
    r_result->rows = 1;
    r_result->imported_mask_items.append(instance);
  }
  return true;
}

/**
 * Lay the Smart Filter instance: one chain row, added as \a anchor's correction by the table-driven
 * add path (#BKE_paint_layers_filter_add accepts the chain kind, its roles allowing the effect role
 * only), named after the asset and reading the asset material as its definition.
 *
 * An anchor that names one of a row's mask corrections is the mask landing instead
 * (#paint_layer_filter_mask_instance_insert): the chain goes on that row's mask as one item.
 *
 * The definition link is a material user like a Material row's source is: the pointer with a user
 * of its own, released with the row. The instance's values are seeded from the asset's exposed
 * list before the instance record is left to the caller -- the drop action records what
 * #PaintLayerImportResult::imported names, and the chain row is what this insert laid, so the
 * record names it and a reload or Make Unique finds it again.
 *
 * \a r_result names the row the user sees: #first is the target row (an effect row has no ordinal
 * of its own, and the undo step highlights what the drop landed on), #rows one.
 */
static bool paint_layer_filter_instance_insert(Material &dst,
                                               Material &asset,
                                               MaterialPaintLayer *anchor,
                                               const PaintLayerPlace place,
                                               PaintLayerImportResult *r_result)
{
  if (paint_layer_anchor_is_mask_landing(anchor)) {
    return paint_layer_filter_mask_instance_insert(dst, asset, *anchor, place, r_result);
  }
  MaterialPaintLayer *instance = BKE_paint_layers_filter_add(
      dst, anchor, MA_PAINT_LAYER_FILTER_CHAIN, asset.id.name + 2);
  if (instance == nullptr) {
    return false;
  }
  /* The chain reads its definition through the row's material pointer, shared between the
   * instances of the asset: the user count is the one a Source Material row's pointer takes, and
   * releasing the row releases it. */
  instance->material = &asset;
  id_us_plus(&asset.id);
  /* The seed runs after the link: the aggregate schema the values are filed under resolves
   * through the definition. */
  paint_layer_filter_instance_params_seed(*instance, asset);
  /* The filter add tagged the empty chain row; the definition link and the seeded values came
   * after, so the description the composite reads is tagged here once more. */
  BKE_paint_layers_tag_edited(dst);

  if (r_result != nullptr) {
    *r_result = {};
    r_result->first = anchor;
    r_result->rows = 1;
    r_result->imported.append(instance);
  }
  return true;
}

/** \} */

bool BKE_paint_layers_asset_can_insert(const Material &dst,
                                       const Material &asset,
                                       const MaterialPaintLayer *anchor,
                                       const PaintLayerPlace place,
                                       const char **r_reason)
{
  if (r_reason != nullptr) {
    *r_reason = nullptr;
  }
  const auto fail = [&](const char *reason) {
    if (r_reason != nullptr) {
      *r_reason = reason;
    }
    return false;
  };

  const PaintLayerAssetType type = BKE_paint_layers_asset_type_get(asset);
  if (type == PaintLayerAssetType::None) {
    return fail(TIP_("That material is not a Smart asset"));
  }
  if (BKE_paint_layers_asset_is_filter_definition(dst)) {
    /* The destination's stack is a Smart Filter definition: its root rows are the chain's saved
     * member corrections, not a working stack. No smart asset lands there -- a Filter would hang
     * its chain row on a member (a definition inside a definition, which the unfolding of the
     * outer chain never reads), and a row-holding type would import working rows between the
     * members, where the descriptor skips them and a re-save of the definition refuses them. The
     * asset itself stays usable: it lands in any ordinary layered material. */
    return fail(TIP_("That material is a Smart Filter definition; its stack is not a working stack"));
  }
  if (type == PaintLayerAssetType::Filter) {
    /* A Smart Filter lands ON something, and the aim names which: a stack row takes the chain as
     * its content correction (the place is not read there -- no row is laid beside anything), and
     * one of a row's mask corrections takes it as a mask item of the mask they belong to. The add
     * paths are #BKE_paint_layers_filter_add and #BKE_paint_layers_mask_filter_add, whose own
     * rules (the target in the stack, the kind's roles, the base mask) are the last word; this
     * predicate is what a drop gesture asks first, so it answers what the two can see.
     *
     * The mask landing is the same gesture the image drop reads off the aim: a line beside a mask
     * correction means the mask, a line beside the row means the content. The base mask aims at
     * nothing -- the stack walk skips it, so a drop cannot name it, and a script asking for it by
     * the row itself gets the content landing a stack-row anchor names. A definition member is
     * refused as the target of either landing (the unfolding reads the member's kind and payloads
     * alone, and the definition is the asset's), on top of the definition-material refusal above.
     */
    if (!BKE_paint_layers_is_layered(dst)) {
      return fail(TIP_("A Smart Filter needs a layered material to land in"));
    }
    if (asset.paint_layers.first == nullptr) {
      return fail(TIP_("That Smart Filter holds no effects"));
    }
    if (paint_layer_anchor_is_mask_landing(anchor)) {
      const MaterialPaintLayer *target = BKE_paint_layers_mask_item_owner(dst, *anchor);
      if (target == nullptr) {
        return fail(TIP_("A Smart Filter lands on the mask of a layer of the stack"));
      }
      if (BKE_paint_layers_asset_row_is_definition_member(*target)) {
        return fail(TIP_(
            "That layer is a saved member of a Smart Filter definition and takes no corrections"));
      }
      if (!paint_layer_filter_mask_landable(asset)) {
        return fail(TIP_(
            "This Smart Filter uses effects that cannot be applied to a mask; apply it to the layer "
            "instead"));
      }
      return true;
    }
    if (anchor == nullptr || BKE_paint_layers_owner_list(dst, *anchor) == nullptr) {
      return fail(TIP_("A Smart Filter needs a layer of the stack to correct"));
    }
    if (BKE_paint_layers_asset_row_is_definition_member(*anchor)) {
      return fail(TIP_(
          "That layer is a saved member of a Smart Filter definition and takes no corrections"));
    }
    return true;
  }
  if (anchor != nullptr && BKE_paint_layers_owner_list(dst, *anchor) == nullptr) {
    return fail(TIP_("A Smart asset can only land beside a layer of the stack"));
  }
  if (place == PaintLayerPlace::Into && anchor == nullptr) {
    return fail(TIP_("A layer dropped inside needs a folder to land in"));
  }
  if (place == PaintLayerPlace::Into && !BKE_paint_layers_is_folder(*anchor)) {
    return fail(TIP_("Only a folder can take a layer inside it"));
  }

  if (type == PaintLayerAssetType::Mask) {
    if (anchor == nullptr) {
      return fail(TIP_("A Smart Mask needs a layer to land on"));
    }
    const MaterialPaintLayer *holder = BKE_paint_layers_asset_mask_holder_find(asset);
    if (holder == nullptr) {
      return fail(TIP_("That Smart Mask has no mask to apply"));
    }
    if (BKE_paint_layers_mask_branch_has_anchor(*holder)) {
      return fail(TIP_("That Smart Mask contains Anchor Point rows and cannot be applied"));
    }
    return true;
  }

  if (asset.paint_layers.first == nullptr) {
    return fail(TIP_("That Smart asset holds no layers"));
  }
  return true;
}

bool BKE_paint_layers_asset_insert(Main &bmain,
                                   Material &dst,
                                   Material &asset,
                                   MaterialPaintLayer *anchor,
                                   const PaintLayerPlace place,
                                   PaintLayerImportResult *r_result,
                                   const bool append_mask)
{
  if (!BKE_paint_layers_edit_guard(dst, nullptr)) {
    return false;
  }
  if (!BKE_paint_layers_asset_can_insert(dst, asset, anchor, place)) {
    return false;
  }

  const PaintLayerAssetType type = BKE_paint_layers_asset_type_get(asset);
  if (type == PaintLayerAssetType::Filter) {
    /* A Filter asset imports no rows: the insert is the single chain row on the target -- the
     * target's content correction, or one mask item of its mask when the anchor names a mask
     * correction (see the section above), seeded with the instance's values either way. The place
     * is read only by the mask landing, which lays beside the aimed item. */
    return paint_layer_filter_instance_insert(dst, asset, anchor, place, r_result);
  }

  Vector<const MaterialPaintLayer *> rows;
  if (type == PaintLayerAssetType::Mask) {
    rows.append(BKE_paint_layers_asset_mask_holder_find(asset));
  }
  else {
    for (const MaterialPaintLayer &row : asset.paint_layers) {
      rows.append(&row);
    }
  }

  PaintLayerImportParams params;
  params.mode = (type == PaintLayerAssetType::Mask) ? PaintLayerImportMode::Mask :
                                                      PaintLayerImportMode::Rows;
  params.anchor = anchor;
  params.place = place;
  params.flags = SMART_ASSET_IMPORT_FLAGS;
  if (type == PaintLayerAssetType::Mask && append_mask) {
    params.flags |= PAINT_LAYER_IMPORT_APPEND_MASK;
  }
  params.image_policy = PaintLayerImageImportPolicy::Share;

  PaintLayerImportResult result;
  if (!BKE_paint_layers_import_rows(bmain, dst, asset, rows.as_span(), params, &result)) {
    return false;
  }
  if (r_result != nullptr) {
    *r_result = result;
  }
  return true;
}

/* -------------------------------------------------------------------- */
/** \name Exposed parameters
 * \{ */

const IDProperty *BKE_paint_layers_asset_params_get(const Material &ma)
{
  const IDProperty *prop = nullptr;
  if (ma.id.properties != nullptr && ma.id.properties->type == IDP_GROUP) {
    prop = IDP_GetPropertyFromGroup(ma.id.properties, ASSET_PARAMS_PROP_NAME);
  }
  if (prop == nullptr && ma.id.asset_data != nullptr) {
    prop = BKE_asset_metadata_idprop_find(ma.id.asset_data, ASSET_PARAMS_PROP_NAME);
  }
  if (prop == nullptr || prop->type != IDP_GROUP) {
    return nullptr;
  }
  return prop;
}

bool BKE_paint_layers_asset_params_has(const Material &ma)
{
  return BKE_paint_layers_asset_params_get(ma) != nullptr;
}

void BKE_paint_layers_asset_params_expose(Material &ma)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return;
  }
  id_properties_ensure(ma);
  /* The author's own selection lives in the list a first build wrote: a re-save that rebuilt from
   * scratch would expose everything again and reset every parameter the author trimmed on the
   * asset's panel. An entry for an item the stack still holds is that item's choice -- the
   * parameters it does not name stayed unexposed by hand -- so only an item the list has no entry
   * for is new to it and arrives with everything exposed; entries of items gone from the stack
   * are simply not rebuilt. */
  const IDProperty *previous = BKE_paint_layers_asset_params_get(ma);
  IDProperty *params = bke::idprop::create_group(ASSET_PARAMS_PROP_NAME).release();
  const auto collect = [&](const MaterialPaintLayer &item) {
    const PaintLayerKindInfo *kind = paint_layer_kind_of(item);
    if (kind == nullptr || kind->params_num == 0) {
      return;
    }
    const IDProperty *previous_entry =
        (previous != nullptr) ? IDP_GetPropertyFromGroup(previous, item.name) : nullptr;
    if (previous_entry != nullptr && previous_entry->type != IDP_GROUP) {
      previous_entry = nullptr;
    }
    /* Two items of one name share an entry: the label keys on the name that survives a copy, and
     * the first of them to keep a parameter decides the entry's shape. */
    IDProperty *entry = IDP_GetPropertyFromGroup(params, item.name);
    for (const int i : IndexRange(kind->params_num)) {
      /* A known item's unlisted parameter is the author's trimming, not an omission: it stays a
       * plain local on import. The listed ones are rewritten with the position the current schema
       * has them at, so a schema that moved still binds the same parameter. */
      if (previous_entry != nullptr &&
          IDP_GetPropertyFromGroup(previous_entry, kind->params[i].name) == nullptr)
      {
        continue;
      }
      /* The entry is made only when something goes into it: a known item with every parameter
       * trimmed stays without one, the way expose_set leaves it. */
      if (entry == nullptr) {
        entry = bke::idprop::create_group(item.name).release();
        IDP_ReplaceInGroup(params, entry);
      }
      IDP_ReplaceInGroup(entry, bke::idprop::create(kind->params[i].name, i).release());
    }
  };
  for (const MaterialPaintLayer &row : ma.paint_layers) {
    paint_layer_asset_walk(row, collect);
  }
  IDProperty *previous_own = IDP_GetPropertyFromGroup(ma.id.properties, ASSET_PARAMS_PROP_NAME);
  if (previous_own != nullptr) {
    IDP_FreeFromGroup(ma.id.properties, previous_own);
  }
  IDP_ReplaceInGroup(ma.id.properties, params);
  asset_property_group_set(ma.id.asset_data, params);
}

bool BKE_paint_layers_asset_param_is_exposed(const Material &ma,
                                             const MaterialPaintLayer &item,
                                             const char *param_name)
{
  const IDProperty *params = BKE_paint_layers_asset_params_get(ma);
  if (params == nullptr) {
    return false;
  }
  const IDProperty *entry = IDP_GetPropertyFromGroup(params, item.name);
  return entry != nullptr && entry->type == IDP_GROUP &&
         IDP_GetPropertyFromGroup(entry, param_name) != nullptr;
}

void BKE_paint_layers_asset_param_expose_set(Material &ma,
                                             const MaterialPaintLayer &item,
                                             const char *param_name,
                                             const bool expose)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return;
  }
  /* The list in the material's own custom properties is the one an import reads; the asset
   * metadata only mirrors it for the browser. No list here means the material is not a smart
   * asset, and there is nothing to select on. */
  if (ma.id.properties == nullptr || ma.id.properties->type != IDP_GROUP) {
    return;
  }
  IDProperty *params = IDP_GetPropertyFromGroup(ma.id.properties, ASSET_PARAMS_PROP_NAME);
  if (params == nullptr || params->type != IDP_GROUP) {
    return;
  }
  const int position = paint_layer_kind_param_index(item, param_name);
  if (position < 0) {
    return;
  }
  IDProperty *entry = IDP_GetPropertyFromGroup(params, item.name);
  if (!expose) {
    if (entry != nullptr && entry->type == IDP_GROUP) {
      if (IDProperty *mark = IDP_GetPropertyFromGroup(entry, param_name)) {
        IDP_FreeFromGroup(entry, mark);
      }
      /* An item with nothing left to expose has no entry: the import walks entries, not items. */
      if (BLI_listbase_is_empty(&entry->data.group)) {
        IDP_FreeFromGroup(params, entry);
      }
    }
  }
  else {
    if (entry == nullptr || entry->type != IDP_GROUP) {
      entry = bke::idprop::create_group(item.name).release();
      IDP_ReplaceInGroup(params, entry);
    }
    IDP_ReplaceInGroup(entry, bke::idprop::create(param_name, position).release());
  }
  asset_property_group_set(ma.id.asset_data, params);
}

void BKE_paint_layers_asset_params_mark_imported(
    const Material &src, const Span<const MaterialPaintLayer *> items)
{
  const IDProperty *asset_params = BKE_paint_layers_asset_params_get(src);
  if (asset_params == nullptr) {
    return;
  }
  const auto mark = [&](const MaterialPaintLayer &item) {
    const IDProperty *entry = IDP_GetPropertyFromGroup(asset_params, item.name);
    if (entry == nullptr || entry->type != IDP_GROUP) {
      return;
    }
    const PaintLayerKindInfo *kind = paint_layer_kind_of(item);
    if (kind == nullptr) {
      return;
    }
    for (const IDProperty &mark : entry->data.group) {
      /* The mark's value is the position the asset's schema had the parameter at; the copy's own
       * schema has to still name it there, so a list built by another build exposes nothing. */
      if (mark.type != IDP_INT) {
        continue;
      }
      const int position = IDP_int_get(&mark);
      if (position < 0 || position >= kind->params_num ||
          strcmp(kind->params[position].name, mark.name) != 0)
      {
        continue;
      }
      IDP_ReplaceInGroup(item_param_marks_ensure(const_cast<MaterialPaintLayer &>(item)),
                         bke::idprop::create(mark.name, 1).release());
    }
  };
  for (const MaterialPaintLayer *item : items) {
    if (item != nullptr) {
      paint_layer_asset_walk(*item, mark);
    }
  }
}

void BKE_paint_layers_asset_params_unbind(Material &ma, const int instance_id)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return;
  }
  /* An id of 0 is never a record's: it names every instance, the asset-create path that must not
   * leave a label of a material that is an asset of its own. */
  const bool unbind_all = (instance_id <= 0);
  Set<UUID> bound_markers;
  Set<UUID> bound_mask_items;
  if (!unbind_all) {
    const IDProperty *instance = BKE_paint_layers_asset_instance_find(ma, instance_id);
    if (instance == nullptr) {
      /* No such instance: nothing to end, and the other instances stay bound. */
      return;
    }
    /* One of the two sets is empty: a record names either rows (a row drop) or mask items (a
     * Smart Mask drop), never both. */
    instance_rows_read(*instance, bound_markers);
    instance_mask_items_read(*instance, bound_mask_items);
  }
  const auto unbind = [&](const MaterialPaintLayer &row) {
    if (row.system_properties == nullptr) {
      return;
    }
    MaterialPaintLayer &item = const_cast<MaterialPaintLayer &>(row);
    if (IDProperty *marks = IDP_GetPropertyFromGroup(item.system_properties,
                                                     ASSET_PARAMS_PROP_NAME))
    {
      IDP_FreeFromGroup(item.system_properties, marks);
    }
  };
  /* A root is unbound together with everything under it, at any depth: a drop Into a folder lays
   * its rows nested, and the walk hands each root's subtree whole, so a root laid under another
   * root of the same instance is not visited twice. */
  paint_layer_stack_walk_list(
      ma.paint_layers,
      [&](const MaterialPaintLayer &row) {
        return unbind_all || bound_markers.contains(UUID(row.marker));
      },
      [&](MaterialPaintLayer &row) { paint_layer_asset_walk(row, unbind); });

  if (!bound_mask_items.is_empty()) {
    /* A Smart Mask instance's items live on their target row's mask, which the stack walk above
     * does not reach: the items the record names are unbound wherever they survived. A mask item
     * owns nothing nested, but the walk keeps the unbind one visit per item either way. */
    for (MaterialPaintLayer &row : ma.paint_layers) {
      for (MaterialPaintLayer &item : row.mask_stack) {
        if (bound_mask_items.contains(UUID(item.marker))) {
          paint_layer_asset_walk(item, unbind);
        }
      }
    }
  }

  if (!unbind_all) {
    /* Drop this instance's record, and the group with it when nothing is bound any more. */
    IDProperty *instances = instances_group_get(ma);
    if (instances == nullptr) {
      /* The one-instance format: instance 1 is the old label itself. */
      id_property_remove(ma.id.properties, ASSET_SOURCE_PROP);
      return;
    }
    for (IDProperty &group : instances->data.group) {
      if (group.type == IDP_GROUP && instance_group_id(group) == instance_id) {
        IDP_FreeFromGroup(instances, &group);
        break;
      }
    }
    if (BLI_listbase_is_empty(&instances->data.group)) {
      id_property_remove(ma.id.properties, ASSET_INSTANCES_PROP);
    }
    return;
  }

  /* The whole binding ends: the records go, in either format they may exist in. */
  id_property_remove(ma.id.properties, ASSET_INSTANCES_PROP);
  id_property_remove(ma.id.properties, ASSET_SOURCE_PROP);
}

/** The exposed marker of \a item's parameter \a param_name, or null when the item carries none. */
static const IDProperty *item_param_mark_find(const MaterialPaintLayer &item,
                                              const char *param_name)
{
  if (item.system_properties == nullptr || item.system_properties->type != IDP_GROUP) {
    return nullptr;
  }
  const IDProperty *marks = IDP_GetPropertyFromGroup(item.system_properties,
                                                     ASSET_PARAMS_PROP_NAME);
  if (marks == nullptr || marks->type != IDP_GROUP) {
    return nullptr;
  }
  return IDP_GetPropertyFromGroup(marks, param_name);
}

bool BKE_paint_layers_item_param_is_exposed(const MaterialPaintLayer &item, const char *param_name)
{
  const IDProperty *mark = item_param_mark_find(item, param_name);
  if (mark == nullptr) {
    return false;
  }
  /* Only an Int 0 mark is the switched-off state of this instance; an import writes Int 1 and
   * older files may carry a mark without a usable value, which all read as active. */
  return (mark->type != IDP_INT) || (IDP_int_get(mark) != 0);
}

bool BKE_paint_layers_item_param_is_offered(const MaterialPaintLayer &item, const char *param_name)
{
  return item_param_mark_find(item, param_name) != nullptr;
}

void BKE_paint_layers_item_param_enabled_set(MaterialPaintLayer &item,
                                             const char *param_name,
                                             const bool enabled)
{
  if (item.system_properties == nullptr || item.system_properties->type != IDP_GROUP) {
    return;
  }
  IDProperty *marks = IDP_GetPropertyFromGroup(item.system_properties, ASSET_PARAMS_PROP_NAME);
  if (marks == nullptr || marks->type != IDP_GROUP) {
    return;
  }
  IDProperty *mark = IDP_GetPropertyFromGroup(marks, param_name);
  /* Not offered (or a mark of an unexpected shape): nothing to switch, and no mark is made -- the
   * import lays the marks, the panel only flips the ones already there. */
  if (mark == nullptr || mark->type != IDP_INT) {
    return;
  }
  IDP_int_set(mark, enabled ? 1 : 0);
}

/** \} */

bool BKE_paint_layers_asset_instances_any(const Material &ma)
{
  if (const IDProperty *instances = instances_group_get(ma)) {
    /* Only records count; an emptied group is no instance. */
    for (const IDProperty &group : instances->data.group) {
      if (group.type == IDP_GROUP) {
        return true;
      }
    }
  }
  return legacy_source_group_get(ma) != nullptr;
}

const IDProperty *BKE_paint_layers_asset_instance_find(const Material &ma, const int instance_id)
{
  if (const IDProperty *instances = instances_group_get(ma)) {
    for (const IDProperty &group : instances->data.group) {
      if (group.type == IDP_GROUP && instance_group_id(group) == instance_id) {
        return &group;
      }
    }
    return nullptr;
  }
  /* The one-instance format reads as instance 1. */
  return (instance_id == 1) ? legacy_source_group_get(ma) : nullptr;
}

void BKE_paint_layers_asset_instances_foreach(
    const Material &ma, const FunctionRef<bool(const PaintLayerAssetInstanceInfo &)> fn)
{
  if (const IDProperty *instances = instances_group_get(ma)) {
    for (const IDProperty &group : instances->data.group) {
      if (group.type != IDP_GROUP) {
        continue;
      }
      PaintLayerAssetInstanceInfo info;
      if (!instance_info_read(group, info)) {
        continue;
      }
      if (!fn(info)) {
        return;
      }
    }
    return;
  }
  if (const IDProperty *legacy = legacy_source_group_get(ma)) {
    PaintLayerAssetInstanceInfo info;
    if (instance_info_source_read(*legacy, info)) {
      info.id = 1;
      info.number = 1;
      fn(info);
    }
  }
}

int BKE_paint_layers_asset_instance_of_marker(const Material &ma, const bUUID &marker)
{
  char formatted[UUID_STRING_SIZE];
  BLI_uuid_format(formatted, marker);
  if (const IDProperty *instances = instances_group_get(ma)) {
    for (const IDProperty &group : instances->data.group) {
      if (group.type != IDP_GROUP) {
        continue;
      }
      if (const IDProperty *rows = IDP_GetPropertyFromGroup(&group, ASSET_SOURCE_ROWS_PROP);
          rows != nullptr && rows->type == IDP_GROUP &&
          IDP_GetPropertyFromGroup(rows, formatted) != nullptr)
      {
        return instance_group_id(group);
      }
    }
    return -1;
  }
  if (const IDProperty *legacy = legacy_source_group_get(ma)) {
    if (const IDProperty *rows = IDP_GetPropertyFromGroup(legacy, ASSET_SOURCE_ROWS_PROP);
        rows != nullptr && rows->type == IDP_GROUP &&
        IDP_GetPropertyFromGroup(rows, formatted) != nullptr)
    {
      return 1;
    }
  }
  return -1;
}

int BKE_paint_layers_asset_instance_of_mask_item(const Material &ma, const bUUID &marker)
{
  char formatted[UUID_STRING_SIZE];
  BLI_uuid_format(formatted, marker);
  /* A mask record only exists in the instances group: the one-instance format never recorded a
   * Smart Mask drop, so there is no legacy label to answer for one. */
  if (const IDProperty *instances = instances_group_get(ma)) {
    for (const IDProperty &group : instances->data.group) {
      if (group.type != IDP_GROUP) {
        continue;
      }
      if (const IDProperty *items = IDP_GetPropertyFromGroup(&group, ASSET_SOURCE_MASK_ITEMS_PROP);
          items != nullptr && items->type == IDP_GROUP &&
          IDP_GetPropertyFromGroup(items, formatted) != nullptr)
      {
        return instance_group_id(group);
      }
    }
  }
  return -1;
}

/**
 * The instance of the nearest root at or above \a candidate on the path toward the row named by
 * \a row_marker, or -1 while the path has named no root yet. \a nearest is the nearest root seen
 * above \a candidate; keeping it makes the row's answer the root closest to it, not the top-level
 * one.
 */
static int paint_layer_instance_nearest_root(const Material &ma,
                                             const MaterialPaintLayer &candidate,
                                             const bUUID &row_marker,
                                             const int nearest)
{
  const int own_id = BKE_paint_layers_asset_instance_of_marker(ma, candidate.marker);
  const int nearest_here = (own_id != -1) ? own_id : nearest;
  if (BLI_uuid_equal(candidate.marker, row_marker)) {
    return nearest_here;
  }
  if (BKE_paint_layers_is_folder(candidate)) {
    for (const MaterialPaintLayer &child : candidate.children) {
      /* Markers are unique within a material, so at most one child holds the row. */
      if (BKE_paint_layers_subtree_contains(child, row_marker)) {
        return paint_layer_instance_nearest_root(ma, child, row_marker, nearest_here);
      }
    }
  }
  /* Unreachable for a row the stack holds: the walk only descends toward it. */
  return nearest_here;
}

int BKE_paint_layers_asset_instance_of_row(const Material &ma, const MaterialPaintLayer &row)
{
  if (BKE_paint_layers_owner_list(ma, row) == nullptr) {
    /* A row off the stack lists is a correction or a mask item, which no row walk reaches. The
     * one such row an instance record names directly is a Smart Filter's chain instance: the
     * insert laid it as the target's correction and recorded it the way a root is recorded, so
     * the marker answers on its own. Every other correction matches nothing, as before. */
    return BKE_paint_layers_asset_instance_of_marker(ma, row.marker);
  }
  /* The records name roots at any depth -- a drop Into a folder lays its rows nested -- so the
   * row's instance is the one of the nearest ancestor that is a root, the row itself included. A
   * const row has no parent lookup to climb by, so the walk descends toward it from the top
   * instead; a row lifted out of its root passes no root and answers -1. */
  for (const MaterialPaintLayer &top : ma.paint_layers) {
    if (BKE_paint_layers_subtree_contains(top, row.marker)) {
      return paint_layer_instance_nearest_root(ma, top, row.marker, -1);
    }
  }
  return -1;
}

std::string BKE_paint_layers_asset_instance_label(const Material &ma, const int instance_id)
{
  const IDProperty *group = BKE_paint_layers_asset_instance_find(ma, instance_id);
  if (group == nullptr) {
    return "";
  }
  PaintLayerAssetInstanceInfo info;
  if (instances_group_get(ma) != nullptr) {
    if (!instance_info_read(*group, info)) {
      return "";
    }
  }
  else {
    /* The old label carries no id; the instance it reads as is 1. */
    if (!instance_info_source_read(*group, info)) {
      return "";
    }
    info.id = 1;
    info.number = 1;
  }
  return info.label();
}

int BKE_paint_layers_asset_instance_record(Material &ma,
                                           const Material &source,
                                           const PaintLayerAssetType type,
                                           const Span<const MaterialPaintLayer *> imported_rows)
{
  /* No instance id is 0, so a refusal returns a value no record can carry. */
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return 0;
  }
  /* A drop is a write: the one-instance label of an older file becomes instance 1 here, so this
   * drop reads as #2 instead of replacing it. */
  legacy_instance_migrate(ma);
  IDProperty *instances = instances_group_ensure(ma);

  const std::string source_name(source.id.name + 2);
  const char *source_library = (source.id.lib != nullptr) ? source.id.lib->filepath : "";
  const int id = instance_id_next(*instances);
  const int number = instance_number_next(*instances, source_name, source_library);

  IDProperty *group = bke::idprop::create_group(std::to_string(id)).release();
  id_property_set_int(group, ASSET_INSTANCE_ID_PROP, id);
  id_property_set_int(group, ASSET_INSTANCE_NUMBER_PROP, number);
  IDP_ReplaceInGroup(group, bke::idprop::create(ASSET_SOURCE_NAME_PROP, source_name).release());
  IDP_ReplaceInGroup(group,
                     bke::idprop::create(ASSET_SOURCE_LIBRARY_PROP, StringRefNull(source_library))
                         .release());
  id_property_set_int(group, ASSET_SOURCE_TYPE_PROP, int(type));
  IDProperty *rows = bke::idprop::create_group(ASSET_SOURCE_ROWS_PROP).release();
  for (const MaterialPaintLayer *row : imported_rows) {
    if (row == nullptr) {
      continue;
    }
    char marker[UUID_STRING_SIZE];
    BLI_uuid_format(marker, row->marker);
    IDP_ReplaceInGroup(rows, bke::idprop::create(marker, 1).release());
  }
  IDP_ReplaceInGroup(group, rows);
  IDP_ReplaceInGroup(instances, group);
  return id;
}

int BKE_paint_layers_asset_instance_record_mask(Material &ma,
                                                const Material &source,
                                                const MaterialPaintLayer &target,
                                                const bool add_corrections,
                                                const Span<const MaterialPaintLayer *> imported_items)
{
  /* No instance id is 0, so a refusal returns a value no record can carry. */
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return 0;
  }
  /* The same numbering a row drop uses: the mask instance reads as "<name> #<next>" beside them.
   * A one-instance label of an older file becomes instance 1 on this first write, the same way. */
  legacy_instance_migrate(ma);
  IDProperty *instances = instances_group_ensure(ma);

  const std::string source_name(source.id.name + 2);
  const char *source_library = (source.id.lib != nullptr) ? source.id.lib->filepath : "";
  const int id = instance_id_next(*instances);
  const int number = instance_number_next(*instances, source_name, source_library);

  IDProperty *group = bke::idprop::create_group(std::to_string(id)).release();
  id_property_set_int(group, ASSET_INSTANCE_ID_PROP, id);
  id_property_set_int(group, ASSET_INSTANCE_NUMBER_PROP, number);
  IDP_ReplaceInGroup(group, bke::idprop::create(ASSET_SOURCE_NAME_PROP, source_name).release());
  IDP_ReplaceInGroup(group,
                     bke::idprop::create(ASSET_SOURCE_LIBRARY_PROP, StringRefNull(source_library))
                         .release());
  id_property_set_int(group, ASSET_SOURCE_TYPE_PROP, int(PaintLayerAssetType::Mask));
  /* The target row keeps answering for whatever row instance it belonged to: the mask record
   * names it as a member, never in a `rows` set. */
  char target_marker[UUID_STRING_SIZE];
  BLI_uuid_format(target_marker, target.marker);
  IDP_ReplaceInGroup(
      group, bke::idprop::create(ASSET_SOURCE_MASK_TARGET_PROP, target_marker).release());
  id_property_set_int(group, ASSET_SOURCE_MASK_MODE_PROP, add_corrections ? 1 : 0);
  IDProperty *items = bke::idprop::create_group(ASSET_SOURCE_MASK_ITEMS_PROP).release();
  for (const MaterialPaintLayer *item : imported_items) {
    if (item == nullptr) {
      continue;
    }
    char marker[UUID_STRING_SIZE];
    BLI_uuid_format(marker, item->marker);
    IDP_ReplaceInGroup(items, bke::idprop::create(marker, 1).release());
  }
  IDP_ReplaceInGroup(group, items);
  IDP_ReplaceInGroup(instances, group);
  return id;
}

int BKE_paint_layers_asset_instance_record_filter_mask(
    Material &ma,
    const Material &source,
    const MaterialPaintLayer &target,
    const Span<const MaterialPaintLayer *> imported_items)
{
  /* No instance id is 0, so a refusal returns a value no record can carry. */
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return 0;
  }
  /* The same record a Smart Mask drop leaves, for a Smart Filter's mask landing: the instance
   * names the target row by its marker (as `mask_target`, never in a `rows` set, so the row keeps
   * answering for whatever row instance it belonged to) and the laid chain item by its marker (as
   * `mask_items`), and the type member carries #PaintLayerAssetType::Filter -- so the instance
   * panel lists the drop, a Make Unique ends its binding through the items' parameter markers,
   * and a future mask reload can find the target row and the item this landing laid. The mode is
   * recorded as Add Corrections: the landing lays the chain over the mask the target already has
   * (making the base mask white when there was none) and replaces nothing.
   *
   * A reload of this instance is deliberately a no-op in this version: the reload refuses a
   * Filter-typed instance outright (a chain has no rows to re-import, and laying the definition's
   * members as stack rows would lay nothing), before it reads any of the mask members here. The
   * record is the finding aid that reload will need, not a contract the current reload answers.
   */
  legacy_instance_migrate(ma);
  IDProperty *instances = instances_group_ensure(ma);

  const std::string source_name(source.id.name + 2);
  const char *source_library = (source.id.lib != nullptr) ? source.id.lib->filepath : "";
  const int id = instance_id_next(*instances);
  const int number = instance_number_next(*instances, source_name, source_library);

  IDProperty *group = bke::idprop::create_group(std::to_string(id)).release();
  id_property_set_int(group, ASSET_INSTANCE_ID_PROP, id);
  id_property_set_int(group, ASSET_INSTANCE_NUMBER_PROP, number);
  IDP_ReplaceInGroup(group, bke::idprop::create(ASSET_SOURCE_NAME_PROP, source_name).release());
  IDP_ReplaceInGroup(group,
                     bke::idprop::create(ASSET_SOURCE_LIBRARY_PROP, StringRefNull(source_library))
                         .release());
  id_property_set_int(group, ASSET_SOURCE_TYPE_PROP, int(PaintLayerAssetType::Filter));
  char target_marker[UUID_STRING_SIZE];
  BLI_uuid_format(target_marker, target.marker);
  IDP_ReplaceInGroup(
      group, bke::idprop::create(ASSET_SOURCE_MASK_TARGET_PROP, target_marker).release());
  id_property_set_int(group, ASSET_SOURCE_MASK_MODE_PROP, 1);
  IDProperty *items = bke::idprop::create_group(ASSET_SOURCE_MASK_ITEMS_PROP).release();
  for (const MaterialPaintLayer *item : imported_items) {
    if (item == nullptr) {
      continue;
    }
    char marker[UUID_STRING_SIZE];
    BLI_uuid_format(marker, item->marker);
    IDP_ReplaceInGroup(items, bke::idprop::create(marker, 1).release());
  }
  IDP_ReplaceInGroup(group, items);
  IDP_ReplaceInGroup(instances, group);
  return id;
}

PaintLayerAssetReloadResult BKE_paint_layers_asset_reload(Main &bmain,
                                                          Material &ma,
                                                          const int instance_id)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return PaintLayerAssetReloadResult::ImportFailed;
  }
  const IDProperty *instance = BKE_paint_layers_asset_instance_find(ma, instance_id);
  if (instance == nullptr) {
    return PaintLayerAssetReloadResult::NoSource;
  }
  const IDProperty *name_prop = IDP_GetPropertyFromGroup(instance, ASSET_SOURCE_NAME_PROP);
  const IDProperty *library_prop = IDP_GetPropertyFromGroup(instance, ASSET_SOURCE_LIBRARY_PROP);
  const char *source_name = IDP_string_get(name_prop);
  const char *source_library = (library_prop != nullptr && library_prop->type == IDP_STRING) ?
                                   IDP_string_get(library_prop) :
                                   "";

  /* The source is the material of that name in that library; a smart asset keeps its name through
   * an append, and a linked one keeps its library, so the pair finds it again after a save. */
  Material *source = nullptr;
  for (Material &candidate : bmain.materials) {
    if (!STREQ(candidate.id.name + 2, source_name)) {
      continue;
    }
    const char *candidate_library = (candidate.id.lib != nullptr) ? candidate.id.lib->filepath : "";
    if (STREQ(candidate_library, source_library)) {
      source = &candidate;
      break;
    }
  }
  if (source == nullptr) {
    return PaintLayerAssetReloadResult::SourceMissing;
  }
  if (source == &ma) {
    return PaintLayerAssetReloadResult::ImportFailed;
  }

  /* The captured values are keyed by the item name the label survives with, in the order the
   * schema reads them, so the re-apply can walk the fresh copies the same way. The kind's
   * parameters are floats in this version; a schema that grows typed parameters extends the
   * record with its type and value. */
  struct CarriedParam {
    std::string name;
    float scalar;
    /* The instance's on/off state of P24b: captured for every offered parameter, and the value
     * only for an active one -- a switched-off parameter follows the asset across the reload. */
    bool enabled;
  };
  struct CarriedItem {
    std::string name;
    Vector<CarriedParam> params;
  };
  Vector<CarriedItem> carried;
  Set<UUID> reload_markers;
  /* The recorded type decides what a reload replaces: the rows a row drop laid down, or the whole
   * mask of the one row a Smart Mask landed on. */
  const IDProperty *type_prop = IDP_GetPropertyFromGroup(instance, ASSET_SOURCE_TYPE_PROP);
  const bool mask_reload = (type_prop != nullptr && type_prop->type == IDP_INT &&
                            IDP_int_get(type_prop) == int(PaintLayerAssetType::Mask));
  /* A Filter instance laid no rows to replace: its one chain row is a correction reading the
   * definition, and the reload's rows import would lay the definition's members as stack rows,
   * which nothing then consumes. Refused rather than mangled; a chain reload (delete the instance
   * row, lay a fresh one, carry the overrides over) rides on the insert path in a later pass. */
  if (type_prop != nullptr && type_prop->type == IDP_INT &&
      IDP_int_get(type_prop) == int(PaintLayerAssetType::Filter))
  {
    return PaintLayerAssetReloadResult::ImportFailed;
  }
  /* The row the mask landed on, and whether the instance adds its corrections instead of
   * replacing the mask; only read for a mask reload. */
  MaterialPaintLayer *mask_target_row = nullptr;
  bool mask_add = false;
  if (mask_reload) {
    mask_add = instance_mask_mode_is_add(*instance);
    instance_mask_items_read(*instance, reload_markers);
    const char *target_str = instance_mask_target_read(*instance);
    bUUID target_marker;
    if (target_str == nullptr || !BLI_uuid_parse_string(&target_marker, target_str)) {
      return PaintLayerAssetReloadResult::ImportFailed;
    }
    mask_target_row = BKE_paint_layers_find(ma, target_marker);
    if (mask_target_row == nullptr) {
      /* The row the mask landed on is gone: there is nothing left to reload onto, and this is the
       * one refusal that answers before any change is made. */
      return PaintLayerAssetReloadResult::ImportFailed;
    }
  }
  else {
    instance_rows_read(*instance, reload_markers);
  }
  /* Only this instance's rows are captured: the other instances' values are theirs, and the rows
   * go away with the delete. */
  const auto capture = [&](const MaterialPaintLayer &item) {
    const PaintLayerKindInfo *kind = paint_layer_kind_of(item);
    if (kind == nullptr || kind->params_num == 0) {
      return;
    }
    CarriedItem recorded;
    for (const int i : IndexRange(kind->params_num)) {
      const PaintLayerKindParam &param = kind->params[i];
      /* The on/off flag is captured for every offered parameter, active or not: the user's
       * switch on this instance survives the reload too. */
      if (!BKE_paint_layers_item_param_is_offered(item, param.name)) {
        continue;
      }
      CarriedParam recorded_param{};
      recorded_param.name = param.name;
      recorded_param.enabled = BKE_paint_layers_item_param_is_exposed(item, param.name);
      /* A switched-off parameter carries no value: the fresh copy takes the asset's own. */
      if (recorded_param.enabled) {
        recorded_param.scalar = paint_layer_kind_param_get(item, i);
      }
      recorded.params.append(recorded_param);
    }
    if (!recorded.params.is_empty()) {
      recorded.name = item.name;
      carried.append(std::move(recorded));
    }
  };
  bool found_any = false;
  /* The roots in walk order: the first one names the list the fresh rows seam into. */
  Vector<MaterialPaintLayer *> roots;
  if (mask_reload) {
    /* The mask items are what the instance follows; the target row's own parameters are not part
     * of the asset. A mask the user emptied or replaced still reloads: the import lays the
     * asset's items fresh the way the original drop did, only with nothing carried over. */
    for (MaterialPaintLayer &item : mask_target_row->mask_stack) {
      if (reload_markers.contains(UUID(item.marker))) {
        paint_layer_asset_walk(item, capture);
      }
    }
    found_any = true;
  }
  else {
    /* Capture first, and only from this instance's rows: the other instances' values are theirs,
     * and the rows go away with the delete. A root is any row the record names, at any depth, and
     * the walk hands its subtree whole, so an item is captured once even when the user nested a
     * root under a root. */
    paint_layer_stack_walk_list(
        ma.paint_layers,
        [&](const MaterialPaintLayer &row) { return reload_markers.contains(UUID(row.marker)); },
        [&](MaterialPaintLayer &row) {
          found_any = true;
          roots.append(&row);
          paint_layer_asset_walk(row, capture);
        });
  }
  if (!found_any) {
    return PaintLayerAssetReloadResult::ImportFailed;
  }
  if (mask_reload) {
    /* Refused before the delete below: an asset whose mask is gone would otherwise cost the
     * instance its items and give nothing back. */
    const MaterialPaintLayer *source_holder = BKE_paint_layers_asset_mask_holder_find(*source);
    if (source_holder == nullptr || source_holder->mask_stack.first == nullptr) {
      return PaintLayerAssetReloadResult::ImportFailed;
    }
  }
  else if (source->paint_layers.first == nullptr) {
    return PaintLayerAssetReloadResult::ImportFailed;
  }

  /* The place to lay the fresh rows into: the seam between the block and its surviving
   * neighbours, so a reload does not hoist the rows to the top of the stack. The roots may sit in
   * different lists -- a drop Into a folder lays them nested, a row the user lifted out hangs on
   * the top level -- and the block of the first root's list is what keeps its place; roots in the
   * other lists go away with the delete like any row of theirs. A mask reload lays no rows: its
   * place is the target row's mask, and no seam is looked for. */
  MaterialPaintLayer *anchor = nullptr;
  PaintLayerPlace place = PaintLayerPlace::Above;
  if (!mask_reload) {
    ListBaseT<MaterialPaintLayer> *block_list = BKE_paint_layers_owner_list(ma, *roots[0]);
    if (block_list != nullptr) {
      MaterialPaintLayer *row_below_block = nullptr;
      for (MaterialPaintLayer &row : *block_list) {
        if (reload_markers.contains(UUID(row.marker))) {
          break;
        }
        row_below_block = &row;
      }
      if (row_below_block == nullptr) {
        /* The block sits at the bottom of its list: anchor on the first row above it, if one
         * survives. A row still named by the record is part of the block, whatever its place. */
        bool in_block = false;
        for (MaterialPaintLayer &row : *block_list) {
          if (reload_markers.contains(UUID(row.marker))) {
            in_block = true;
            continue;
          }
          if (in_block) {
            anchor = &row;
            place = PaintLayerPlace::Below;
            break;
          }
        }
      }
      else {
        /* The rows before the first root are not roots of the instance, so the anchor never is
         * one of the rows being replaced. */
        anchor = row_below_block;
        place = PaintLayerPlace::Above;
      }
    }
    if (anchor == nullptr) {
      /* No seam in the list -- the block filled it: lay the fresh rows back into the folder that
       * held them, when that folder survives the delete (a root does not); otherwise the top of
       * the stack. */
      MaterialPaintLayer *parent = BKE_paint_layers_parent(ma, *roots[0]);
      if (parent != nullptr && !reload_markers.contains(UUID(parent->marker))) {
        anchor = parent;
        place = PaintLayerPlace::Into;
      }
    }
  }

  /* Delete, then import fresh: the import refuses a half state, and the carried values are safe
   * on this side of the delete. A root nested under another root of the instance goes away with
   * the outer one, so the lookup after it answers null and the removal is skipped. A Replace mask
   * reload deletes nothing here: the mask import replaces the target's whole mask, the way the
   * original drop laid it; Add Corrections deletes only the items this instance laid down, so the
   * corrections the target got any other way survive the reload. */
  if (mask_reload) {
    if (mask_add) {
      for (const bUUID &marker : reload_markers) {
        MaterialPaintLayer *item = BKE_paint_layers_find(ma, marker);
        if (item == nullptr) {
          continue;
        }
        if ((item->flag & MA_PAINT_LAYER_MASK_BASE) != 0) {
          /* The drop landed on an empty mask and its first item became the base: the whole mask
           * is the instance's own, so it goes as one and the fresh import lays a new base. */
          BKE_paint_layers_mask_remove(ma, BKE_paint_layers_mask_item_owner(ma, *item));
          continue;
        }
        BKE_paint_layers_mask_item_remove(ma, item);
      }
    }
  }
  else {
    for (const bUUID &marker : reload_markers) {
      if (MaterialPaintLayer *row = BKE_paint_layers_find(ma, marker)) {
        BKE_paint_layers_remove(ma, row);
      }
    }
  }

  PaintLayerImportParams params;
  params.anchor = anchor;
  params.place = place;
  params.flags = SMART_ASSET_IMPORT_FLAGS;
  params.image_policy = PaintLayerImageImportPolicy::Share;
  PaintLayerImportResult result;
  if (mask_reload) {
    /* The same import a drop performs: the asset's mask lands on the target row the record still
     * names, its external maps shared by reference. */
    const MaterialPaintLayer *holder = BKE_paint_layers_asset_mask_holder_find(*source);
    if (holder == nullptr || holder->mask_stack.first == nullptr) {
      return PaintLayerAssetReloadResult::ImportFailed;
    }
    params.mode = PaintLayerImportMode::Mask;
    params.anchor = mask_target_row;
    if (mask_add) {
      params.flags |= PAINT_LAYER_IMPORT_APPEND_MASK;
    }
    const MaterialPaintLayer *holder_ptr = holder;
    if (!BKE_paint_layers_import_rows(
            bmain, ma, *source, Span<const MaterialPaintLayer *>(&holder_ptr, 1), params, &result))
    {
      return PaintLayerAssetReloadResult::ImportFailed;
    }
    /* The record stays as it was recorded -- id, number, source, target, mode -- and only names
     * the fresh items, or the next reload would find none of them any more. */
    instance_mask_items_update(ma, instance_id, result.imported_mask_items.as_span());
  }
  else {
    Vector<const MaterialPaintLayer *> source_rows;
    for (const MaterialPaintLayer &row : source->paint_layers) {
      source_rows.append(&row);
    }
    if (source_rows.is_empty()) {
      return PaintLayerAssetReloadResult::ImportFailed;
    }
    /* The same import a drop performs: the asset's channels come along, its Curve Patch effects do
     * not, and its external maps are shared by reference. The instance is not an asset, so the
     * textures a Fill reads are not copied with their pixels the way an asset save copies them. */
    if (!BKE_paint_layers_import_rows(bmain, ma, *source, source_rows, params, &result)) {
      return PaintLayerAssetReloadResult::ImportFailed;
    }
    /* The fresh rows carry fresh markers: the record has to name them, or the next reload would
     * find none of its rows any more. The id, number and source label stay as they were. */
    instance_rows_update(ma, instance_id, result.imported.as_span());
  }

  /* The values the user changed come back on top of the fresh copies, found by the parameter's
   * name: the schema may have grown since the asset was saved, and a name that no longer exists
   * is skipped, not applied. */
  const auto reapply = [&](const MaterialPaintLayer &walked) {
    MaterialPaintLayer &item = const_cast<MaterialPaintLayer &>(walked);
    const PaintLayerKindInfo *kind = paint_layer_kind_of(item);
    if (kind == nullptr) {
      return;
    }
    for (const CarriedItem &recorded : carried) {
      if (recorded.name != item.name) {
        continue;
      }
      for (const CarriedParam &recorded_param : recorded.params) {
        /* A parameter the asset no longer offers has no fresh mark to carry anything into: the
         * fresh copy takes the asset's own value, and the carried one is dropped with the other
         * local edits. */
        if (!BKE_paint_layers_item_param_is_offered(item, recorded_param.name.c_str())) {
          continue;
        }
        /* The user switched the parameter off on this instance: restore the switch, and leave the
         * fresh copy at the asset's own value -- carrying the old one would edit a parameter the
         * panel greys out. The import marked it Int 1, so only the off state needs writing. */
        if (!recorded_param.enabled) {
          BKE_paint_layers_item_param_enabled_set(item, recorded_param.name.c_str(), false);
          continue;
        }
        for (const int i : IndexRange(kind->params_num)) {
          if (strcmp(kind->params[i].name, recorded_param.name.c_str()) != 0) {
            continue;
          }
          paint_layer_kind_param_set(item, i, recorded_param.scalar);
          break;
        }
      }
    }
  };
  if (mask_reload) {
    /* The import laid the fresh items on the target's mask: they are the copies the carried
     * values go back over, by name. */
    for (MaterialPaintLayer *item : result.imported_mask_items) {
      if (item != nullptr) {
        paint_layer_asset_walk(*item, reapply);
      }
    }
  }
  else {
    for (MaterialPaintLayer *row : result.imported) {
      if (row != nullptr) {
        paint_layer_asset_walk(*row, reapply);
      }
    }
  }

  BKE_paint_layers_tag_edited(ma);
  return PaintLayerAssetReloadResult::Reloaded;
}

/** \} */

}  // namespace blender
