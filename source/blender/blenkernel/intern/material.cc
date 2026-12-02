/* SPDX-FileCopyrightText: 2001-2002 NaN Holding BV. All rights reserved.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 */

#include <algorithm>
#include <cmath>
#include <cstring>
#include <optional>

#include "BLI_utildefines.h"
#include "CLG_log.h"

#include "MEM_guardedalloc.h"

/* Allow using deprecated functionality for .blend file I/O. */
#define DNA_DEPRECATED_ALLOW

#include "DNA_ID.h"
#include "DNA_brush_types.h"
#include "DNA_curve_types.h"
#include "DNA_curves_types.h"
#include "DNA_gpencil_legacy_types.h"
#include "DNA_grease_pencil_types.h"
#include "DNA_image_types.h"
#include "DNA_material_types.h"
#include "DNA_meta_types.h"
#include "DNA_node_types.h"
#include "DNA_object_types.h"
#include "DNA_particle_types.h"
#include "DNA_pointcloud_types.h"
#include "DNA_scene_types.h"
#include "DNA_userdef_types.h"
#include "DNA_volume_types.h"

#include "BLI_array_utils.h"
#include "BLI_enum_flags.hh"
#include "BLI_listbase.h"
#include "BLI_map.hh"
#include "BLI_math_color.h"
#include "BLI_math_color_blend.h"
#include "BLI_math_vector.h"
#include "BLI_set.hh"
#include "BLI_string.h"
#include "BLI_vector.hh"

#include "BLT_translation.hh"

#include "BKE_anim_data.hh"
#include "BKE_attribute.h"
#include "BKE_attribute.hh"
#include "BKE_brush.hh"
#include "BKE_colortools.hh"
#include "BKE_curve.hh"
#include "BKE_curves.hh"
#include "BKE_displist.h"
#include "BKE_editmesh.hh"
#include "BKE_grease_pencil.hh"
#include "BKE_icons.hh"
#include "BKE_idprop.hh"
#include "BKE_idtype.hh"
#include "BKE_image.hh"
#include "BKE_image_paint_selection.hh"
#include "BKE_lib_id.hh"
#include "BKE_lib_query.hh"
#include "BKE_library.hh"
#include "BKE_main.hh"
#include "BKE_material.hh"
#include "BKE_mesh.hh"
#include "BKE_mesh_maps.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BKE_object.hh"
#include "BKE_object_types.hh"
#include "BKE_paint.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_curve_patch_object.hh"
#include "BKE_paint_layers_frozen.hh"
#include "BKE_paint_layers_generate.hh"
#include "BKE_paint_layers_generator.hh"
#include "BKE_paint_layers_gradient.hh"
#include "BKE_paint_layers_node_group.hh"
#include "BKE_paint_layers_shader_bake.hh"
#include "BKE_paint_layers_source_graph.hh"
#include "BKE_paint_layers_target.hh"
#include "BKE_paint_material_combined.hh"
#include "BKE_paint_layers_composite.hh"
#include "BKE_paint_material_composite.hh"
#include "BKE_paint_vector.hh"
#include "BKE_pointcloud.hh"
#include "BKE_preview_image.hh"
#include "BKE_scene.hh"
#include "BKE_vfont.hh"

#include "paint_layers/paint_layers_intern.hh"
#include "paint_layers/paint_layers_kind.hh"

#include "DEG_depsgraph.hh"
#include "DEG_depsgraph_build.hh"
#include "DEG_depsgraph_query.hh"

#include "GPU_material.hh"

#include "NOD_shader.h"

#include "BLO_read_write.hh"

namespace blender {

static CLG_LogRef LOG = {"material"};

static void material_init_data(ID *id)
{
  Material *material = id_cast<Material *>(id);
  INIT_DEFAULT_STRUCT_AFTER(material, id);

  material->nodetree = bke::node_tree_add_tree_embedded(
      nullptr, &material->id, "Shader Nodetree", "ShaderNodeTree");
}

/* -------------------------------------------------------------------- */
/** \name Paint layer description
 *
 * The DNA description of the paint layer stack (`Material::paint_layers`) is plain sub-data of the
 * material: it is never shared between materials, and its ID references (`Image`) are owned
 * elsewhere. The helpers below are the single place that knows how to free, copy, walk and
 * serialize it.
 * \{ */

void BKE_material_paint_layer_free(MaterialPaintLayer *layer)
{
  for (MaterialPaintLayer &item : layer->mask_stack.items_mutable()) {
    BKE_material_paint_layer_free(&item);
  }
  layer->mask_stack = {nullptr, nullptr};
  for (MaterialPaintLayer &effect : layer->effects.items_mutable()) {
    BKE_material_paint_layer_free(&effect);
  }
  layer->effects = {nullptr, nullptr};
  for (MaterialPaintLayer &child : layer->children.items_mutable()) {
    BKE_material_paint_layer_free(&child);
  }
  layer->children = {nullptr, nullptr};
  /* The Color ID colours are plain sub-data with no ID references, so they are freed outright. */
  layer->id_colors.free_no_destruct();
  /* The gradient payload owns the channels' value ramps, so it goes before their array. */
  BKE_paint_layers_gradient_free(*layer);
  MEM_SAFE_DELETE(layer->channels);
  layer->channels_num = 0;
  /* The maps of the bake cache are released like the channel maps, by the generic free pass; the
   * tile records are owned nodes with no ID users and go with the bake record. */
  if (layer->bake != nullptr) {
    paint_layers_bake_tiles_clear(*layer->bake);
    MEM_delete(layer->bake);
    layer->bake = nullptr;
  }
  /* The payload IDs' users were released by the generic free pass through
   * #paint_layer_dependencies (the pointers are already null by the time this runs); the payload
   * block itself is owned sub-data like the records. */
  if (layer->curve_patch != nullptr) {
    MEM_delete(layer->curve_patch);
    layer->curve_patch = nullptr;
  }
  /* The Text object's user was released by the generic free pass through #paint_layer_dependencies
   * (the pointer is already null by the time this runs); the payload block itself is owned sub-data
   * like the records. */
  if (layer->text_decal != nullptr) {
    MEM_delete(layer->text_decal);
    layer->text_decal = nullptr;
  }
  MEM_SAFE_DELETE(layer->ramp);
  if (layer->curves != nullptr) {
    /* The curves' points and tables are heap data the wrapper owns by value. */
    BKE_curvemapping_free_data(&layer->curves->curve_mapping);
    MEM_SAFE_DELETE(layer->curves);
  }
  /* The registered payloads are plain numbers or flat arrays: no heap data of their own. */
  paint_layer_payload_free(*layer);
  /* The projection frame is plain sub-data; its controller object is a user released by the
   * generic free pass through #material_paint_layer_foreach_id. */
  MEM_SAFE_DELETE(layer->projection);
  /* The ID users of the parameters are released by the generic free pass through
   * #material_paint_layer_foreach_id, like the channel maps. */
  if (layer->system_properties != nullptr) {
    IDP_FreeProperty_ex(layer->system_properties, false);
    layer->system_properties = nullptr;
  }
  MEM_delete(layer);
}

static void material_paint_layers_free(Material &material)
{
  BKE_paint_layers_bake_runtime_free(material);
  for (MaterialPaintLayer &layer : material.paint_layers.items_mutable()) {
    BKE_material_paint_layer_free(&layer);
  }
  material.paint_layers = {nullptr, nullptr};
  BKE_mesh_maps_material_slots_free(material);
  BKE_mesh_maps_id_colors_free(material);
}

/**
 * The copy of a Curve Patch row owns duplicates of the payload IDs: the curve container and the
 * brush snapshot are the row's private content and tool state, never shared between materials.
 * The copies arrive with one user each; the generic copy pass adds the new row's own user on top,
 * so the construction user is dropped first and the final count is exactly the row's reference.
 */
static void paint_layer_curve_patch_copy(Main *bmain,
                                         const int flag,
                                         MaterialPaintLayer &dst,
                                         const MaterialPaintLayer &src)
{
  if (src.curve_patch == nullptr) {
    return;
  }
  MaterialPaintLayerCurvePatch *payload = MEM_new<MaterialPaintLayerCurvePatch>(__func__);
  dst.curve_patch = payload;
  /* Evaluated copies included: the overlay and the picking read the Space from the copy, and the
   * default would show 2D (UV) curves as object-space ones in the 3D Viewport. */
  payload->space = src.curve_patch->space;
  payload->stored_space = src.curve_patch->stored_space;
  const bool count_users = (flag & LIB_ID_CREATE_NO_USER_REFCOUNT) == 0 &&
                           (flag & LIB_ID_CREATE_NO_MAIN) == 0;
  if (!count_users || bmain == nullptr) {
    /* An evaluated (or otherwise user-count-less) copy shares the pointers; the walk does not
     * count users either. */
    payload->vectors = src.curve_patch->vectors;
    payload->brush = src.curve_patch->brush;
    return;
  }
  const int copy_flag = LIB_ID_COPY_NO_ANIMDATA | LIB_ID_COPY_NO_PREVIEW;
  if (src.curve_patch->vectors != nullptr) {
    payload->vectors = id_cast<PaintVector *>(
        BKE_id_copy_ex(bmain, &src.curve_patch->vectors->id, nullptr, copy_flag));
    if (payload->vectors != nullptr) {
      id_us_min(&payload->vectors->id);
    }
  }
  if (src.curve_patch->brush != nullptr) {
    payload->brush = id_cast<Brush *>(
        BKE_id_copy_ex(bmain, &src.curve_patch->brush->id, nullptr, copy_flag));
    if (payload->brush != nullptr) {
      id_us_min(&payload->brush->id);
      /* The brush copy carries the stock fake user; the payload owns its snapshot one to one, so
       * the copy's row is its only user (see
       * #BKE_paint_layers_curve_patch_brush_set). */
      id_fake_user_clear(&payload->brush->id);
      /* Two materials must not edit one Tex through their two snapshots. */
      BKE_brush_textures_unshare(*bmain, *payload->brush);
    }
  }
}

/**
 * The copy of a Text Decal row shares the Text object: the content belongs to the object, so every
 * row reading it bakes the same raster and the object keeps its other users. The generic copy pass
 * adds the copy's own user through the row's dependencies.
 */
static MaterialPaintLayer *material_paint_layer_copy(Main *bmain,
                                                     const int flag,
                                                     const MaterialPaintLayer &src)
{
  MaterialPaintLayer *dst = static_cast<MaterialPaintLayer *>(MEM_dupalloc(&src));
  dst->next = nullptr;
  dst->prev = nullptr;
  /* The bake cache is the row's own: a copy keeps the pointers and the generic copy pass adds the
   * users; the generated-tree copy then gives it maps of its own (see maps_copy). */
  dst->bake = (src.bake != nullptr) ? static_cast<MaterialPaintLayerBake *>(MEM_dupalloc(src.bake)) :
                                      nullptr;
  if (dst->bake != nullptr) {
    /* The tile records are owned nodes, not flat data: a shallow copy would free them twice. The
     * copy starts without per-object coverage and the planner fills it in again. */
    BLI_listbase_clear(&dst->bake->tiles);
    dst->bake->object_count = 0;
  }
  /* The generator payload is plain sub-data owned by the row, so the copy gets one of its own. */
  BKE_paint_layers_gradient_copy(*dst, src);
  dst->ramp = (src.ramp != nullptr) ? static_cast<MaterialPaintLayerRamp *>(MEM_dupalloc(src.ramp)) :
                                      nullptr;
  if (src.curves != nullptr) {
    dst->curves = static_cast<MaterialPaintLayerCurves *>(MEM_dupalloc(src.curves));
    /* The duplicate carried the source's point and table pointers: deep-copy them, tables included
     * when they were built. */
    BKE_curvemapping_copy_data(&dst->curves->curve_mapping, &src.curves->curve_mapping);
  }
  paint_layer_payload_copy(src, *dst);
  /* The projection frame is plain sub-data too; its controller pointer is remapped and its user
   * added by the generic copy pass. */
  dst->projection = (src.projection != nullptr) ?
                        static_cast<MaterialPaintLayerProjection *>(MEM_dupalloc(src.projection)) :
                        nullptr;
  /* Like the channel maps, the users of ID parameters are added by the generic copy pass. */
  if (src.system_properties != nullptr) {
    dst->system_properties = IDP_CopyProperty_ex(src.system_properties,
                                                 LIB_ID_CREATE_NO_USER_REFCOUNT);
  }
  dst->channels = nullptr;
  dst->channels_num = 0;
  if (src.channels != nullptr && src.channels_num > 0) {
    dst->channels = static_cast<MaterialPaintLayerChannel *>(MEM_dupalloc(src.channels));
    dst->channels_num = src.channels_num;
    /* A gradient value ramp is owned sub-data, like a map. */
    for (const int i : IndexRange(dst->channels_num)) {
      dst->channels[i].gradient_ramp = (src.channels[i].gradient_ramp != nullptr) ?
                                           static_cast<ColorBand *>(MEM_dupalloc(
                                               src.channels[i].gradient_ramp)) :
                                           nullptr;
    }
  }
  dst->curve_patch = nullptr;
  paint_layer_curve_patch_copy(bmain, flag, *dst, src);
  dst->text_decal = nullptr;
  paint_layer_text_decal_copy(*dst, src, false);
  /* The duplicate above copied the list heads: the items and children are owned sub-data, so each
   * gets its own. */
  dst->mask_stack = {nullptr, nullptr};
  for (const MaterialPaintLayer &item : src.mask_stack) {
    BLI_addtail(&dst->mask_stack, material_paint_layer_copy(bmain, flag, item));
  }
  dst->effects = {nullptr, nullptr};
  for (const MaterialPaintLayer &effect : src.effects) {
    BLI_addtail(&dst->effects, material_paint_layer_copy(bmain, flag, effect));
  }
  dst->children = {nullptr, nullptr};
  for (const MaterialPaintLayer &child : src.children) {
    BLI_addtail(&dst->children, material_paint_layer_copy(bmain, flag, child));
  }
  /* The copied list head above points at the source's colours; they are owned sub-data like the
   * items, so each gets a copy of its own. */
  dst->id_colors = {nullptr, nullptr};
  for (const MaterialPaintLayerIdColor &color : src.id_colors) {
    MaterialPaintLayerIdColor *copy = MEM_new<MaterialPaintLayerIdColor>(__func__);
    copy_v3_v3(copy->color, color.color);
    copy->tolerance = color.tolerance;
    copy->flag = color.flag;
    BLI_addtail(&dst->id_colors, copy);
  }
  return dst;
}

static void material_paint_layer_foreach_id(MaterialPaintLayer *layer, LibraryForeachIDData *data)
{
  /* The macros return from the enclosing function to honor an iteration stop, which a lambda would
   * swallow, so the stop is checked by hand here and once more after the walk. */
  paint_layer_dependencies(*layer, [&](PaintLayerDependency &dep) {
    if (!BKE_lib_query_foreachid_iter_stop(data)) {
      BKE_lib_query_foreachid_process(data, dep.slot, paint_layer_dependency_foreach_flag(dep));
    }
  });
  if (BKE_lib_query_foreachid_iter_stop(data)) {
    return;
  }
  BKE_LIB_FOREACHID_PROCESS_FUNCTION_CALL(
      data, IDP_foreach_property(layer->system_properties, IDP_TYPE_FILTER_ID, [&](IDProperty *prop) {
        BKE_lib_query_idpropertiesForeachIDLink_callback(prop, data);
      }));
  for (MaterialPaintLayer &item : layer->mask_stack) {
    material_paint_layer_foreach_id(&item, data);
  }
  for (MaterialPaintLayer &effect : layer->effects) {
    material_paint_layer_foreach_id(&effect, data);
  }
  for (MaterialPaintLayer &child : layer->children) {
    material_paint_layer_foreach_id(&child, data);
  }
}

/** Write \a layer's channel records and, recursively, its mask stack and its children. */
static void material_paint_layer_blend_write(BlendWriter *writer, const MaterialPaintLayer &layer)
{
  if (layer.channels != nullptr && layer.channels_num > 0) {
    writer->write_struct_array(layer.channels_num, layer.channels);
    /* A generator's scalar channels each own a value ramp; written in record order. */
    for (const int i : IndexRange(layer.channels_num)) {
      if (layer.channels[i].gradient_ramp != nullptr) {
        writer->write_struct(layer.channels[i].gradient_ramp);
      }
    }
  }
  if (layer.bake != nullptr) {
    writer->write_struct(layer.bake);
    /* The tile records are owned nodes, not flat data of the bake struct: write them as their own
     * list, in the same order the reader expects. */
    writer->write_struct_list(&layer.bake->tiles);
  }
  if (layer.gradient != nullptr) {
    writer->write_struct(layer.gradient);
  }
  if (layer.curve_patch != nullptr) {
    writer->write_struct(layer.curve_patch);
  }
  if (layer.text_decal != nullptr) {
    writer->write_struct(layer.text_decal);
  }
  if (layer.ramp != nullptr) {
    writer->write_struct(layer.ramp);
  }
  if (layer.curves != nullptr) {
    /* The wrapper carries the CurveMapping by value; the points are the heap arrays BKE owns. */
    writer->write_struct(layer.curves);
    BKE_curvemapping_curves_blend_write(writer, &layer.curves->curve_mapping);
  }
  paint_layer_payload_write(*writer, layer);
  if (layer.projection != nullptr) {
    writer->write_struct(layer.projection);
  }
  if (layer.system_properties != nullptr) {
    IDP_BlendWrite(writer, layer.system_properties);
  }
  writer->write_struct_list(&layer.id_colors);
  writer->write_struct_list(&layer.mask_stack);
  for (const MaterialPaintLayer &item : layer.mask_stack) {
    material_paint_layer_blend_write(writer, item);
  }
  writer->write_struct_list(&layer.effects);
  for (const MaterialPaintLayer &effect : layer.effects) {
    material_paint_layer_blend_write(writer, effect);
  }
  writer->write_struct_list(&layer.children);
  for (const MaterialPaintLayer &child : layer.children) {
    material_paint_layer_blend_write(writer, child);
  }
}

static void material_paint_layers_blend_write(BlendWriter *writer, const Material &material)
{
  writer->write_struct_list(&material.paint_layers);
  for (const MaterialPaintLayer &layer : material.paint_layers) {
    material_paint_layer_blend_write(writer, layer);
  }
  writer->write_struct_list(&material.mesh_map_slots);
  writer->write_struct_list(&material.mesh_map_id_colors);

  /* The frozen snapshot's struct and object records are owned sub-data, written in that order and
   * read back the same way. Its tree and channel images are IDs in Main: the struct references them
   * and the ID writer stores them, so they are never written here. */
  if (material.paint_layers_frozen != nullptr) {
    writer->write_struct(material.paint_layers_frozen);
    writer->write_struct_list(&material.paint_layers_frozen->objects);
  }
}

static void material_paint_layer_blend_read(BlendDataReader *reader, MaterialPaintLayer &layer)
{
  if (layer.channels != nullptr) {
    BLO_read_array_and_validate_size(reader, &layer.channels, &layer.channels_num);
    /* Read in the order the writer wrote them; a record without a ramp has no struct in the file. */
    for (const int i : IndexRange(layer.channels_num)) {
      BLO_read_struct(reader, ColorBand, &layer.channels[i].gradient_ramp);
    }
  }
  else {
    /* A corrupt file can carry a count without the matching array; a non-zero count with a null
     * pointer would make later readers dereference null. Do not trust the file's count. */
    layer.channels_num = 0;
  }
  BLO_read_struct(reader, MaterialPaintLayerBake, &layer.bake);
  if (layer.bake != nullptr) {
    /* The list belongs to the bake struct, so it is read only when that struct was written. An old
     * file has no list and leaves the pointer null, which the reader accepts. */
    BLO_read_struct_list(reader, MaterialPaintLayerBakeTile, &layer.bake->tiles);
  }
  BLO_read_struct(reader, MaterialPaintLayerGradient, &layer.gradient);
  if (BKE_paint_layers_gradient_supported(layer)) {
    /* A generator row written before the payload or its ramp existed (or by a failed allocation):
     * give it the defaults so the generated graph and the CPU have something to read. */
    BKE_paint_layers_gradient_ensure(layer);
  }
  BLO_read_struct(reader, MaterialPaintLayerRamp, &layer.ramp);
  if (BKE_paint_layers_generator_supported(layer) &&
      layer.kind_subtype != MA_PAINT_LAYER_GENERATOR_NODE_GROUP)
  {
    /* A generator of a kind whose colour band arrived after the file was written gets the default
     * black-to-white ramp. Its parameters need nothing here: a property the file does not carry
     * reads as the schema's default. A Gradient answers false to the ramp check inside, as its band
     * lives in the payload above. A node-group generator's schema lives on the definition's tree,
     * whose pointer lib-link has not remapped yet; the ramp the row carries is read from the file
     * with the payload, and one a row never had is ensured when its definition is assigned (the
     * params init), not here. */
    BKE_paint_layers_ramp_ensure(layer);
  }
  BLO_read_struct(reader, MaterialPaintLayerCurves, &layer.curves);
  if (layer.curves != nullptr) {
    /* The load brings the points back and leaves the tables null: rebuild them. */
    BKE_curvemapping_blend_read(reader, &layer.curves->curve_mapping);
    BKE_curvemapping_init(&layer.curves->curve_mapping);
  }
  paint_layer_payload_read(*reader, layer);
  if (layer.bake != nullptr && !BLO_read_data_is_undo(reader)) {
    /* The bake maps are generated images whose pixels the file does not keep, and the pixel-edit
     * subscription that vouches for them is runtime only. A loaded bake therefore proves nothing:
     * clearing the hash makes the first plan bake the row again. A memfile undo keeps the images
     * (their buffers survive in the session), so it keeps the hash too. */
    layer.bake->hash[0] = 0;
    layer.bake->hash[1] = 0;
    /* The tile records name objects by #ID.session_uid, which a new session assigns anew. The maps
     * they describe are not kept either, so keeping the records would let a stale uid stand for an
     * unrelated object. A memfile undo stays in the session and keeps them. */
    paint_layers_bake_tiles_clear(*layer.bake);
  }
  BLO_read_struct(reader, MaterialPaintLayerCurvePatch, &layer.curve_patch);
  BLO_read_struct(reader, MaterialPaintLayerText, &layer.text_decal);
  BLO_read_struct(reader, MaterialPaintLayerProjection, &layer.projection);
  if (layer.mapping.space == MA_PAINT_LAYER_MAPPING_SPACE_UV) {
    /* The frame is on-demand: a file that came back to UV space should not carry one. */
    MEM_SAFE_DELETE(layer.projection);
  }
  else {
    BKE_paint_layers_projection_ensure(layer);
  }
  BLO_read_struct(reader, IDProperty, &layer.system_properties);
  IDP_BlendDataRead(reader, &layer.system_properties);
  BLO_read_struct_list(reader, MaterialPaintLayerIdColor, &layer.id_colors);
  BLO_read_struct_list(reader, MaterialPaintLayer, &layer.mask_stack);
  for (MaterialPaintLayer &item : layer.mask_stack) {
    material_paint_layer_blend_read(reader, item);
  }
  BLO_read_struct_list(reader, MaterialPaintLayer, &layer.effects);
  for (MaterialPaintLayer &effect : layer.effects) {
    material_paint_layer_blend_read(reader, effect);
  }
  BLO_read_struct_list(reader, MaterialPaintLayer, &layer.children);
  for (MaterialPaintLayer &child : layer.children) {
    material_paint_layer_blend_read(reader, child);
  }
}

static void material_paint_layers_blend_read(BlendDataReader *reader, Material &material)
{
  /* The pending-bake and cancel marks are derived state; a file never carries them. The scheduled
   * mark belongs to the editor's debounce timer and `wmJob`s, which a file does not carry across a
   * save either: a file saved while a bake was armed or running must not load back permanently
   * stale with nothing left to clear the mark. The source-cache stale mark likewise: it is
   * re-derived from the stored hash once the trees are up (see
   * #BKE_paint_layers_source_cache_validate). */
  material.paint_layers_flag &=
      ~(MA_PAINT_LAYERS_BAKE_STALE | MA_PAINT_LAYERS_BAKE_CANCELLED |
        MA_PAINT_LAYERS_BAKE_SCHEDULED | MA_PAINT_LAYERS_PREVIEW_WANTED |
        MA_PAINT_LAYERS_VALUES_ONLY | MA_PAINT_LAYERS_RAMP_ONLY | MA_PAINT_LAYERS_SOURCE_STALE |
        MA_PAINT_LAYERS_FREEZING);
  if (!BLO_read_data_is_undo(reader)) {
    /* The paint-mode alpha checker belongs to the live mode, not to the material: a file saved
     * while painting must not bring the checker back as a render-time effect. An undo keeps it, so
     * Ctrl+Z in the middle of a stroke does not drop the display aid. */
    material.paint_layers_flag &= ~MA_PAINT_LAYERS_ALPHA_CHECKER;
  }
  BLO_read_struct_list(reader, MaterialPaintLayer, &material.paint_layers);
  for (MaterialPaintLayer &layer : material.paint_layers) {
    material_paint_layer_blend_read(reader, layer);
  }
  BLO_read_struct_list(reader, MaterialMeshMapSlot, &material.mesh_map_slots);
  BLO_read_struct_list(reader, MaterialMeshMapIdColor, &material.mesh_map_id_colors);

  /* Written after the description by #material_paint_layers_blend_write, in the same order: the
   * snapshot struct, then its object records. A file that predates the snapshot leaves the pointer
   * null and reads as live; the flag is left as the file has it, so a snapshot that fails to read is
   * dropped by #BKE_paint_layers_frozen_after_load rather than silently at this stage. */
  BLO_read_struct(reader, MaterialPaintLayerFrozen, &material.paint_layers_frozen);
  if (material.paint_layers_frozen != nullptr) {
    BLO_read_struct_list(
        reader, MaterialPaintLayerFrozenObject, &material.paint_layers_frozen->objects);
  }
}

/** \} */

/**
 * The frozen snapshot's struct and object records are owned sub-data and are never shared between
 * materials: even an evaluated copy gets its own, so its `foreach_id` walk cannot mutate the
 * original. A real copy also owns duplicates of the channel images and the tree; an evaluated (or
 * otherwise user-count-less) copy keeps the original's ID pointers, because those IDs belong to the
 * original and the copy must not free them.
 *
 * #BKE_id_copy hands back a reference of its own; the generic copy pass that runs after copy_data
 * adds the single reference the material owns for each IDWALK_CB_USER pointer, so the construction
 * reference is dropped here.
 */
static void material_paint_layers_frozen_copy(Main *bmain,
                                              const int flag,
                                              Material &dst,
                                              const Material &src)
{
  MaterialPaintLayerFrozen *frozen_src = src.paint_layers_frozen;
  if (frozen_src == nullptr) {
    /* The source carries the flag without a snapshot (a damaged file, or an interrupted build):
     * a copy must stay live, or it would be Frozen with nothing to render. */
    dst.paint_layers_frozen = nullptr;
    dst.paint_layers_flag &= ~(MA_PAINT_LAYERS_FROZEN | MA_PAINT_LAYERS_FREEZING);
    return;
  }
  if ((src.paint_layers_flag & MA_PAINT_LAYERS_FROZEN) == 0) {
    /* A snapshot without the flag is the leftover of an interrupted build, not something the
     * source renders from. Do not hand it to the copy: it would render the stale snapshot while
     * its own stack still looks live and editable. The IDs belong to the source, so only drop the
     * duplicate. */
    dst.paint_layers_frozen = nullptr;
    dst.paint_layers_flag &= ~(MA_PAINT_LAYERS_FROZEN | MA_PAINT_LAYERS_FREEZING);
    return;
  }

  MaterialPaintLayerFrozen *frozen = static_cast<MaterialPaintLayerFrozen *>(
      MEM_dupalloc(frozen_src));
  /* The duplicate carried the source's list heads: the records are owned sub-data, so each gets
   * one of its own. */
  frozen->objects = {nullptr, nullptr};
  for (const MaterialPaintLayerFrozenObject &record_src : frozen_src->objects) {
    MaterialPaintLayerFrozenObject *record = static_cast<MaterialPaintLayerFrozenObject *>(
        MEM_dupalloc(&record_src));
    record->next = nullptr;
    record->prev = nullptr;
    BLI_addtail(&frozen->objects, record);
  }

  constexpr int view_flags = LIB_ID_CREATE_NO_MAIN | LIB_ID_CREATE_NO_USER_REFCOUNT |
                             LIB_ID_COPY_SET_COPIED_ON_WRITE;
  const bool owns_ids = bmain != nullptr && (flag & view_flags) == 0;
  if (!owns_ids) {
    /* The channel images and the tree are the original's IDs; the duplicate keeps the pointers. */
    dst.paint_layers_frozen = frozen;
    return;
  }

  /* A per-object snapshot is keyed by the source material's owner uid and by Object properties.
   * The copy has a fresh uid and no properties of its own, so the duplicated snapshot would sample
   * blocks that no longer belong to it: keep the copy live instead. #BKE_paint_layers_generate_copy_data
   * already gave it a correct copy of the live tree. */
  if (frozen_src->scope == PAINT_LAYERS_FROZEN_SCOPE_PER_OBJECT) {
    /* The duplicate still names the source's tree and images. Release only the duplicate struct
     * and its object records: the IDs belong to the source material and must not be freed with
     * this copy. #BKE_paint_layers_frozen_free_data nulls the duplicated ID pointers without
     * touching the IDs themselves. The copy goes live, so the response values the source folded
     * have to become its deltas first, or the copied stack loses its Bump and Normal strength. The
     * flag goes before the restore: the response sync is a no-op while Frozen. */
    dst.paint_layers_frozen = frozen;
    dst.paint_layers_flag &= ~(MA_PAINT_LAYERS_FROZEN | MA_PAINT_LAYERS_FREEZING);
    BKE_paint_layers_frozen_response_restore(dst);
    BKE_paint_layers_frozen_free_data(dst);
    return;
  }

  /* The channel images are pixels: a copy must own its own, not paint into the source's. The
   * module's duplicate helper wraps #BKE_id_copy and carries the buffers, which #BKE_id_copy alone
   * does not. The map lets the copied tree's Image Texture nodes follow the duplicates below. */
  Map<Image *, Image *> image_copies;
  bool incomplete = false;
  int channel_index = 0;
  for (const MaterialPaintLayerFrozenChannel &channel_src : frozen_src->channels) {
    MaterialPaintLayerFrozenChannel &channel = frozen->channels[channel_index++];
    channel.image = nullptr;
    if (channel_src.image == nullptr) {
      continue;
    }
    Image *image = paint_layer_image_duplicate(*bmain, *channel_src.image);
    if (image != nullptr) {
      id_us_min(&image->id);
      image_copies.add_overwrite(channel_src.image, image);
    }
    else {
      incomplete = true;
    }
    channel.image = image;
  }

  if (frozen_src->tree != nullptr) {
    bNodeTree *tree = id_cast<bNodeTree *>(BKE_id_copy(bmain, &frozen_src->tree->id));
    if (tree != nullptr) {
      id_us_min(&tree->id);
      /* #BKE_id_copy copied the tree's Image Texture nodes with their pointers to the source
       * material's channel images. Point them at this copy's images instead, moving one user from
       * the source image to the duplicate for each remap. A node whose source image has no
       * duplicate stays on the source image: there is nothing to point it at. */
      for (bNode &node : tree->nodes) {
        if (node.type_legacy != SH_NODE_TEX_IMAGE || node.id == nullptr) {
          continue;
        }
        if (GS(node.id->name) != ID_IM) {
          continue;
        }
        Image *source_image = id_cast<Image *>(node.id);
        Image *copied_image = image_copies.lookup_default(source_image, nullptr);
        if (copied_image == nullptr || node.id == &copied_image->id) {
          continue;
        }
        id_us_min(node.id);
        node.id = &copied_image->id;
        id_us_plus(node.id);
      }
    }
    else {
      incomplete = true;
    }
    frozen->tree = tree;
  }
  else {
    frozen->tree = nullptr;
  }

  dst.paint_layers_frozen = frozen;
  if (incomplete || frozen->tree == nullptr) {
    /* The copy is not a valid frozen material: one of its images or its tree could not be
     * duplicated. Leave it live rather than carrying a Frozen flag that samples incomplete maps.
     * Everything this duplicate owns is a fresh copy, so the normal clear path is correct here.
     * As in the per-object branch, the folded response values become deltas before the snapshot
     * goes, with the flag cleared first so the response sync is allowed to write the nodes. */
    dst.paint_layers_flag &= ~(MA_PAINT_LAYERS_FROZEN | MA_PAINT_LAYERS_FREEZING);
    BKE_paint_layers_frozen_response_restore(dst);
    BKE_paint_layers_frozen_clear(*bmain, dst);
    return;
  }
  /* #BKE_paint_layers_generate_copy_data left the copied instance on the copied live tree. A
   * shared snapshot is what this copy renders from, so point the instance at it and move the
   * instance's ID user across. */
  BKE_paint_layers_frozen_instance_bind(dst, *frozen->tree);
}

static void material_copy_data(Main *bmain,
                               std::optional<Library *> owner_library,
                               ID *id_dst,
                               const ID *id_src,
                               const int flag)
{
  Material *material_dst = id_cast<Material *>(id_dst);
  const Material *material_src = id_cast<const Material *>(id_src);

  const bool is_localized = (flag & LIB_ID_CREATE_LOCAL) != 0;
  /* Never handle user-count here for own sub-data. */
  const int flag_subdata = flag | LIB_ID_CREATE_NO_USER_REFCOUNT;
  /* Always need allocation of the embedded ID data. */
  const int flag_embedded_id_data = flag_subdata & ~LIB_ID_CREATE_NO_ALLOCATE;

  if (material_src->nodetree != nullptr) {
    if (is_localized) {
      material_dst->nodetree = bke::node_tree_localize(material_src->nodetree, &material_dst->id);
    }
    else {
      BKE_id_copy_in_lib(bmain,
                         owner_library,
                         &material_src->nodetree->id,
                         &material_dst->id,
                         reinterpret_cast<ID **>(&material_dst->nodetree),
                         flag_embedded_id_data);
    }
  }

  if ((flag & LIB_ID_COPY_NO_PREVIEW) == 0) {
    BKE_previewimg_id_copy(&material_dst->id, &material_src->id);
  }
  else {
    material_dst->preview = nullptr;
  }

  if (material_src->texpaintslot != nullptr) {
    /* TODO: Think we can also skip copying this data in the more generic `NO_MAIN` case? */
    material_dst->texpaintslot = is_localized ? nullptr :
                                                static_cast<TexPaintSlot *>(
                                                    MEM_dupalloc(material_src->texpaintslot));
  }

  if (material_src->gp_style != nullptr) {
    material_dst->gp_style = static_cast<MaterialGPencilStyle *>(
        MEM_dupalloc(material_src->gp_style));
  }

  /* The description is owned sub-data: never share the source's list or its elements. */
  material_dst->paint_layers = {nullptr, nullptr};
  for (const MaterialPaintLayer &layer : material_src->paint_layers) {
    BLI_addtail(&material_dst->paint_layers, material_paint_layer_copy(bmain, flag, layer));
  }
  /* The mesh map slots are owned sub-data too: never share the source's list. The Image
   * references themselves are remapped/counted by the generic copy machinery through foreach_id. */
  BKE_mesh_maps_material_slots_copy(*material_dst, *material_src);
  BKE_mesh_maps_id_colors_copy(*material_dst, *material_src);
  /* The generator owns the uid and the generated tree of a copy: a real copy gets its own, an
   * evaluated one shares the pointer under COW. */
  BKE_paint_layers_generate_copy_data(bmain, *material_dst, *material_src, flag);
  /* A freeze job's runtime lock must not follow a copy: only the material whose worker owns the
   * snapshot may carry #MA_PAINT_LAYERS_FREEZING. Clear it before the snapshot copy decides whether
   * the copy is frozen. */
  material_dst->paint_layers_flag &= ~MA_PAINT_LAYERS_FREEZING;
  /* The frozen snapshot follows the same rule: a real copy owns its images and tree, an evaluated
   * one shares them under COW. */
  material_paint_layers_frozen_copy(bmain, flag, *material_dst, *material_src);

  /* The composite's stand-in image is a lookup key, not content: a real copy must not keep the
   * source's key, or the same image would resolve to whichever material the Image Editor happens
   * to scan first. It is recreated on demand; an evaluated copy shares it under COW like the tree. */
  if ((flag & LIB_ID_CREATE_NO_USER_REFCOUNT) == 0 && (flag & LIB_ID_CREATE_NO_MAIN) == 0) {
    material_dst->paint_layers_canvas_image = nullptr;
    /* The source-graph cache describes the source material's graph render: a real copy must not
     * read the original's maps. The hash goes with them: it and the array are one claim about the
     * graph, and a copy carrying "hash matches, cache missing" would be judged fresh forever. With
     * a zero hash the first validation marks the copy stale and its cache is baked like any other. */
    for (Image *&image : material_dst->paint_layers_source_images) {
      image = nullptr;
    }
    material_dst->paint_layers_source_hash = 0;
  }

  material_dst->gpumaterial.clear_no_delete();
  BKE_paint_material_channel_cache_invalidate(material_dst);

  /* TODO: Duplicate Engine Settings and set runtime to nullptr. */
}

static void material_free_data(ID *id)
{
  Material *material = id_cast<Material *>(id);

  /* Both caches are keyed on #ID.session_uid, so an entry left behind here would never be looked
   * up again and would hold its buffer until the size budget happened to evict it.
   *
   * Evaluated copies are exempt, and must be: a copy-on-evaluation datablock is allocated with
   * #LIB_ID_CREATE_NO_ALLOCATE and keeps the *original's* session UID, so freeing one -- which the
   * depsgraph does on every relation rebuild -- would drop the live entry of the material still
   * sitting in #Main and turn every rebuild into a full re-composite and a full re-shade. */
  if ((material->id.tag & ID_TAG_COPIED_ON_EVAL) == 0) {
    BKE_paint_material_composite_cache_free_material(*material);
    BKE_paint_layers_slice_cache_free_material(*material);
    BKE_paint_layers_effect_cache_free_material(*material);
    BKE_paint_layers_mask_effect_cache_free_material(*material);
    /* The GPU effect cache is keyed on the session UID the same way and its entries own textures,
     * so a freed material's results would otherwise sit in VRAM until the budget evicted them. */
    BKE_paint_layers_effect_gpu_cache_free_material(*material);
    /* The shader-bake's cache images are keyed on the session UID like the caches above, and they
     * are session-local datablocks a freed material keeps referenced; they die with it. */
    BKE_paint_layers_shader_bake_free_material(material->id.session_uid);
    /* The chain descriptors are keyed on the session UID the same way: the definition material
     * is gone, so its aggregate schema could only be missed lookups for the rest of the session.
     * No LRU on that cache -- the entries are small and bounded by the session's definition
     * edits, and an eviction that could free under a reader is the hazard its append-only model
     * exists to rule out; the whole cache drops on the file-load post. */
    BKE_paint_layers_node_group_forget_chain(material->id.session_uid);
    /* Legitimate from here because the Combined cache lives in this module too. */
    BKE_paint_material_combined_cache_free_material(*material);
    /* The shared canvas-wide selection owner is keyed on the session UID like the caches above,
     * so the same evaluated-copy exemption applies: freeing a CoE copy must not release the live
     * original's owner. */
    BKE_image_paint_selection_owner_release(material->id.session_uid);
    /* The source-graph cache bake's failure memory is keyed on the session UID like the caches
     * above, and its record says nothing a file could want back: it dies with the material. */
    BKE_paint_layers_source_cache_failure_forget(*material);
  }

  /* Invalidate image paint slot info for all images used in this material. */
  if (material->nodetree != nullptr) {
    for (bNode &node : material->nodetree->nodes) {
      if (node.type_legacy == SH_NODE_TEX_IMAGE && node.id != nullptr) {
        BKE_image_paint_slot_info_invalidate(id_cast<Image *>(node.id));
      }
    }
  }

  /* Free gpu material before the ntree */
  GPU_material_free(&material->gpumaterial);

  /* is no lib link block, but material extension */
  if (material->nodetree) {
    bke::node_tree_free_embedded_tree(material->nodetree);
    MEM_delete(material->nodetree);
    material->nodetree = nullptr;
  }

  MEM_SAFE_DELETE(material->texpaintslot);

  MEM_SAFE_DELETE(material->gp_style);

  /* The whole DNA description is owned sub-data; the IDs it references are owned elsewhere and
   * must not be freed here. */
  material_paint_layers_free(*material);
  /* The snapshot's tree and channel images are ID references. The generic free pass above has
   * already released their users and nulled them for a normal free; a free that skips that pass
   * (evaluated copies, `BKE_main_clear`) must not free them here: they live in Main and are
   * released with it, and a per-copy struct shares them with the original. Only the struct and its
   * object records are the material's to free at this point. #BKE_paint_layers_frozen_free_data
   * nulls the reference pointers before releasing the struct, so nothing can free them twice. */
  BKE_paint_layers_frozen_free_data(*material);

  BKE_previewimg_id_free(&material->id);

  BKE_icon_id_delete(id_cast<ID *>(material));
}

static void material_foreach_id(ID *id, LibraryForeachIDData *data)
{
  Material *material = reinterpret_cast<Material *>(id);

  /* Node-trees **are owned by IDs**, treat them as mere sub-data and not real ID! */
  BKE_LIB_FOREACHID_PROCESS_FUNCTION_CALL(
      data, BKE_library_foreach_ID_embedded(data, (ID **)&material->nodetree));
  if (material->texpaintslot != nullptr) {
    BKE_LIB_FOREACHID_PROCESS_IDSUPER(data, material->texpaintslot->ima, IDWALK_CB_NOP);
  }
  if (material->gp_style != nullptr) {
    BKE_LIB_FOREACHID_PROCESS_IDSUPER(data, material->gp_style->sima, IDWALK_CB_USER);
    BKE_LIB_FOREACHID_PROCESS_IDSUPER(data, material->gp_style->ima, IDWALK_CB_USER);
  }

  /* The generated stack tree is owned by the material (one user) and shared by the instance node
   * in #nodetree; walking it keeps it alive across purge and remaps it on file read. */
  BKE_LIB_FOREACHID_PROCESS_IDSUPER(data, material->paint_layers_tree, IDWALK_CB_USER);

  /* The composite's stand-in image is the material's own: one user, remapped on file read and kept
   * across purge exactly like the generated tree above. */
  BKE_LIB_FOREACHID_PROCESS_IDSUPER(
      data, material->paint_layers_canvas_image, IDWALK_CB_USER);

  /* The source-graph cache images are the material's own too: one user each, so they ride remap,
   * purge and append/link with the material that owns them. */
  for (Image *&image : material->paint_layers_source_images) {
    BKE_LIB_FOREACHID_PROCESS_IDSUPER(data, image, IDWALK_CB_USER);
  }

  /* The frozen snapshot's tree, channel images and per-object records are ID references the
   * material owns: walking them keeps them alive across purge, remaps them on file read and
   * relinks the object records after a load. */
  if (material->paint_layers_frozen != nullptr) {
    MaterialPaintLayerFrozen &frozen = *material->paint_layers_frozen;
    BKE_LIB_FOREACHID_PROCESS_IDSUPER(data, frozen.tree, IDWALK_CB_USER);
    for (MaterialPaintLayerFrozenChannel &channel : frozen.channels) {
      BKE_LIB_FOREACHID_PROCESS_IDSUPER(data, channel.image, IDWALK_CB_USER);
    }
    for (MaterialPaintLayerFrozenObject &record : frozen.objects) {
      BKE_LIB_FOREACHID_PROCESS_IDSUPER(data, record.object, IDWALK_CB_USER);
    }
  }

  for (MaterialPaintLayer &layer : material->paint_layers) {
    BKE_LIB_FOREACHID_PROCESS_FUNCTION_CALL(data, material_paint_layer_foreach_id(&layer, data));
  }
  /* The mesh map atlases are ID references owned by the material; walking them keeps them alive
   * across purge and remaps them on file read. A Curvature slot's level ladder is owned the same
   * way, one user per level, so it is walked beside the atlas. */
  for (MaterialMeshMapSlot &slot : material->mesh_map_slots) {
    BKE_LIB_FOREACHID_PROCESS_IDSUPER(data, slot.image, IDWALK_CB_USER);
    for (Image *&level : slot.curvature_levels) {
      BKE_LIB_FOREACHID_PROCESS_IDSUPER(data, level, IDWALK_CB_USER);
    }
  }
  for (MaterialMeshMapIdColor &record : material->mesh_map_id_colors) {
    BKE_LIB_FOREACHID_PROCESS_IDSUPER(data, record.object, IDWALK_CB_USER);
  }
}

static void material_foreach_working_space_color(ID *id,
                                                 const IDTypeForeachColorFunctionCallback &fn)
{
  Material *material = reinterpret_cast<Material *>(id);

  fn.single(&material->r);
  fn.single(&material->specr);
  fn.single(material->line_col);

  if (material->gp_style) {
    fn.single(material->gp_style->stroke_rgba);
    fn.single(material->gp_style->fill_rgba);
    fn.single(material->gp_style->mix_rgba);
  }
}

static void material_blend_write(BlendWriter *writer, ID *id, const void *id_address)
{
  Material *ma = id_cast<Material *>(id);

  /* Clean up, important in undo case to reduce false detection of changed datablocks. */
  ma->texpaintslot = nullptr;
  ma->gpumaterial.clear_no_delete();
  BKE_paint_material_channel_cache_invalidate(ma);

  /* Set deprecated #use_nodes for forward compatibility. */
  ma->use_nodes = true;

  /* write LibData */
  writer->write_id_struct(id_address, ma);
  BKE_id_blend_write(writer, &ma->id);

  /* nodetree is integral part of material, no libdata */
  if (ma->nodetree) {
    BLO_Write_IDBuffer temp_embedded_id_buffer{ma->nodetree->id, writer};
    writer->write_struct_at_address_cast<bNodeTree>(ma->nodetree, temp_embedded_id_buffer.get());
    bke::node_tree_blend_write(writer,
                               reinterpret_cast<bNodeTree *>(temp_embedded_id_buffer.get()));
  }

  BKE_previewimg_blend_write(writer, ma->preview);

  /* grease pencil settings */
  if (ma->gp_style) {
    writer->write_struct(ma->gp_style);
  }

  /* Paint layer description. */
  material_paint_layers_blend_write(writer, *ma);
}

static void material_blend_read_data(BlendDataReader *reader, ID *id)
{
  Material *ma = id_cast<Material *>(id);

  ma->texpaintslot = nullptr;

  BLO_read_struct(reader, PreviewImage, &ma->preview);
  BKE_previewimg_blend_read(reader, ma->preview);

  ma->gpumaterial.clear_no_delete();
  BKE_paint_material_channel_cache_invalidate(ma);

  BLO_read_struct(reader, MaterialGPencilStyle, &ma->gp_style);

  /* Paint layer description. */
  material_paint_layers_blend_read(reader, *ma);
}

/**
 * The alpha checker's Value node lives in the material's tree, which is only linked by the time
 * this runs. A material whose live mode state was dropped above keeps the saved node value, so
 * close the gate here: the chain stays, the display does not.
 *
 * Validate the frozen snapshot once every ID pointer of the material has been remapped. A valid
 * snapshot stays frozen; a damaged one is dropped and the live stack is scheduled for a rebuild, so
 * a file can never open with Frozen pointing at images that did not load. The loading pass also
 * prunes per-object records whose object is gone or no longer uses the material.
 */
static void material_blend_read_after_liblink(BlendLibReader * /*reader*/, ID *id)
{
  Material *ma = id_cast<Material *>(id);
  /* A linked material's tree belongs to its library: never rewrite it for a display aid. An
   * override's tree is a local copy and is safe to close (the gate is the correct render state);
   * a local material is the one that saved the chain. */
  if (ID_IS_EDITABLE(&ma->id) && !BKE_paint_layers_alpha_checker_get(*ma)) {
    BKE_paint_layers_alpha_checker_disarm(*ma);
  }
  BKE_paint_layers_frozen_after_load(*ma);
}

/**
 * Carry the bake runtime across a memfile undo. A changed material is read back as a new ID whose
 * runtime entry is empty, while the global map it replaced survived undo under an unchanged
 * `session_uid`; handing the entry to the new ID keeps the subscriptions of its baked rows, so
 * Ctrl+Z does not cost a re-bake. The old ID's free path then leaves it alone.
 */
static void material_undo_preserve(BlendLibReader * /*reader*/, ID *id_new, ID *id_old)
{
  if (id_new == id_old) {
    return;
  }
  BKE_paint_layers_bake_runtime_owner_transfer(*id_cast<Material *>(id_new),
                                               *id_cast<Material *>(id_old));
  /* The maps rolled back with the undo, but the runtime hash did not: it would claim the old
   * raster still matches the text the re-read payload now names. Forget it and let the next
   * refresh render the map the file came back with. */
  BKE_paint_layers_text_decal_invalidate(*id_cast<Material *>(id_new));
  /* An object-sourced Curve Patch row can come back with a different curve object under the same
   * uid: the cached absence answer has to be re-asked (the per-row hashes observe fresh). */
  BKE_paint_layers_curve_patch_object_invalidate(*id_cast<Material *>(id_new));
}

IDTypeInfo IDType_ID_MA = {
    .id_code = Material::id_type,
    .id_filter = FILTER_ID_MA,
    .dependencies_id_types = FILTER_ID_TE | FILTER_ID_GR,
    .main_listbase_index = INDEX_ID_MA,
    .struct_size = sizeof(Material),
    .name = "Material",
    .name_plural = N_("materials"),
    .translation_context = BLT_I18NCONTEXT_ID_MATERIAL,
    .flags = IDTYPE_FLAGS_APPEND_IS_REUSABLE,
    .asset_type_info = nullptr,

    .init_data = material_init_data,
    .copy_data = material_copy_data,
    .free_data = material_free_data,
    .make_local = nullptr,
    .foreach_id = material_foreach_id,
    .foreach_cache = nullptr,
    .foreach_path = nullptr,
    .foreach_working_space_color = material_foreach_working_space_color,
    .owner_pointer_get = nullptr,

    .blend_write = material_blend_write,
    .blend_read_data = material_blend_read_data,
    .blend_read_after_liblink = material_blend_read_after_liblink,

    .blend_read_undo_preserve = material_undo_preserve,

    .lib_override_apply_post = nullptr,
};

void BKE_gpencil_material_attr_init(Material *ma)
{
  if ((ma) && (ma->gp_style == nullptr)) {
    ma->gp_style = MEM_new<MaterialGPencilStyle>("Grease Pencil Material Settings");

    MaterialGPencilStyle *gp_style = ma->gp_style;
    /* set basic settings */
    gp_style->stroke_rgba[3] = 1.0f;
    gp_style->fill_rgba[3] = 1.0f;
    ARRAY_SET_ITEMS(gp_style->mix_rgba, 1.0f, 1.0f, 1.0f, 1.0f);
    ARRAY_SET_ITEMS(gp_style->texture_scale, 1.0f, 1.0f);
    gp_style->texture_offset[0] = -0.5f;
    gp_style->texture_pixsize = 100.0f;
    gp_style->mix_factor = 0.5f;
    gp_style->placement_mode = GP_MATERIAL_PLACEMENT_RADIUS;
    gp_style->placement_count = 1;
    gp_style->placement_density = 10.0f;
    gp_style->placement_radius_spacing = 100.0f;
    gp_style->random_size_factor = 0.0f;
    gp_style->random_strength_factor = 0.0f;
    gp_style->random_rotation_factor = 0.0f;
    gp_style->random_hue_factor = 0.0f;
    gp_style->random_saturation_factor = 0.0f;
    gp_style->random_value_factor = 0.0f;
    gp_style->random_noise_scale = 1.0f;
  }
}

static void nodetree_mark_previews_dirty_reccursive(bNodeTree *tree)
{
  if (tree == nullptr) {
    return;
  }
  tree->runtime->previews_refresh_state++;
  for (bNode *node : tree->all_nodes()) {
    if (node->is_group()) {
      bNodeTree *nested_tree = reinterpret_cast<bNodeTree *>(node->id);
      nodetree_mark_previews_dirty_reccursive(nested_tree);
    }
  }
}

void BKE_material_make_node_previews_dirty(Material *ma)
{
  if (ma && ma->nodetree) {
    nodetree_mark_previews_dirty_reccursive(ma->nodetree);
  }
}

Material *BKE_material_add(Main *bmain, const char *name)
{
  Material *ma;

  ma = BKE_id_new<Material>(bmain, name);

  return ma;
}

Material *BKE_gpencil_material_add(Main *bmain, const char *name)
{
  Material *ma;

  ma = BKE_material_add(bmain, name);

  /* grease pencil settings */
  if (ma != nullptr) {
    BKE_gpencil_material_attr_init(ma);
  }
  return ma;
}

Material ***BKE_object_material_array_p(Object *ob)
{
  if (ob->type == OB_MESH) {
    Mesh *mesh = id_cast<Mesh *>(ob->data);
    return &(mesh->mat);
  }
  if (ELEM(ob->type, OB_CURVES_LEGACY, OB_FONT, OB_SURF)) {
    Curve *cu = id_cast<Curve *>(ob->data);
    return &(cu->mat);
  }
  if (ob->type == OB_MBALL) {
    MetaBall *mb = id_cast<MetaBall *>(ob->data);
    return &(mb->mat);
  }
  if (ob->type == OB_CURVES) {
    Curves *curves = id_cast<Curves *>(ob->data);
    return &(curves->mat);
  }
  if (ob->type == OB_POINTCLOUD) {
    PointCloud *pointcloud = id_cast<PointCloud *>(ob->data);
    return &(pointcloud->mat);
  }
  if (ob->type == OB_VOLUME) {
    Volume *volume = id_cast<Volume *>(ob->data);
    return &(volume->mat);
  }
  if (ob->type == OB_GREASE_PENCIL) {
    GreasePencil *grease_pencil = id_cast<GreasePencil *>(ob->data);
    return &(grease_pencil->material_array);
  }
  return nullptr;
}

short *BKE_object_material_len_p(Object *ob)
{
  if (ob->type == OB_MESH) {
    Mesh *mesh = id_cast<Mesh *>(ob->data);
    return &(mesh->totcol);
  }
  if (ELEM(ob->type, OB_CURVES_LEGACY, OB_FONT, OB_SURF)) {
    Curve *cu = id_cast<Curve *>(ob->data);
    return &(cu->totcol);
  }
  if (ob->type == OB_MBALL) {
    MetaBall *mb = id_cast<MetaBall *>(ob->data);
    return &(mb->totcol);
  }
  if (ob->type == OB_CURVES) {
    Curves *curves = id_cast<Curves *>(ob->data);
    return &(curves->totcol);
  }
  if (ob->type == OB_POINTCLOUD) {
    PointCloud *pointcloud = id_cast<PointCloud *>(ob->data);
    return &(pointcloud->totcol);
  }
  if (ob->type == OB_VOLUME) {
    Volume *volume = id_cast<Volume *>(ob->data);
    return &(volume->totcol);
  }
  if (ob->type == OB_GREASE_PENCIL) {
    GreasePencil *grease_pencil = id_cast<GreasePencil *>(ob->data);
    return &(grease_pencil->material_array_num);
  }
  return nullptr;
}

Material ***BKE_id_material_array_p(ID *id)
{
  /* ensure we don't try get materials from non-obdata */
  BLI_assert(OB_DATA_SUPPORT_ID(GS(id->name)));

  switch (GS(id->name)) {
    case ID_ME:
      return &((id_cast<Mesh *>(id))->mat);
    case ID_CU_LEGACY:
      return &((id_cast<Curve *>(id))->mat);
    case ID_MB:
      return &((id_cast<MetaBall *>(id))->mat);
    case ID_GD_LEGACY:
      return &((id_cast<bGPdata *>(id))->mat);
    case ID_CV:
      return &((id_cast<Curves *>(id))->mat);
    case ID_PT:
      return &((id_cast<PointCloud *>(id))->mat);
    case ID_VO:
      return &((id_cast<Volume *>(id))->mat);
    case ID_GP:
      return &((id_cast<GreasePencil *>(id))->material_array);
    default:
      break;
  }
  return nullptr;
}

short *BKE_id_material_len_p(ID *id)
{
  /* ensure we don't try get materials from non-obdata */
  BLI_assert(OB_DATA_SUPPORT_ID(GS(id->name)));

  switch (GS(id->name)) {
    case ID_ME:
      return &((id_cast<Mesh *>(id))->totcol);
    case ID_CU_LEGACY:
      return &((id_cast<Curve *>(id))->totcol);
    case ID_MB:
      return &((id_cast<MetaBall *>(id))->totcol);
    case ID_GD_LEGACY:
      return &((id_cast<bGPdata *>(id))->totcol);
    case ID_CV:
      return &((id_cast<Curves *>(id))->totcol);
    case ID_PT:
      return &((id_cast<PointCloud *>(id))->totcol);
    case ID_VO:
      return &((id_cast<Volume *>(id))->totcol);
    case ID_GP:
      return &((id_cast<GreasePencil *>(id))->material_array_num);
    default:
      break;
  }
  return nullptr;
}

static void material_data_index_remove_id(ID *id, short index)
{
  /* ensure we don't try get materials from non-obdata */
  BLI_assert(OB_DATA_SUPPORT_ID(GS(id->name)));

  switch (GS(id->name)) {
    case ID_ME:
      BKE_mesh_material_index_remove(id_cast<Mesh *>(id), index);
      break;
    case ID_CU_LEGACY:
      BKE_curve_material_index_remove(id_cast<Curve *>(id), index);
      break;
    case ID_GP:
      BKE_grease_pencil_material_index_remove(reinterpret_cast<GreasePencil *>(id), index);
      break;
    case ID_MB:
    case ID_CV:
    case ID_PT:
    case ID_VO:
      /* No material indices for these object data types. */
      break;
    default:
      break;
  }
}

bool BKE_object_material_slot_used(Object *object, short actcol)
{
  if (!BKE_object_supports_material_slots(object)) {
    return false;
  }

  for (ParticleSystem &psys : object->particlesystem) {
    if (psys.part->omat == actcol) {
      return true;
    }
  }

  ID *ob_data = object->data;
  if (ob_data == nullptr || !OB_DATA_SUPPORT_ID(GS(ob_data->name))) {
    return false;
  }

  switch (GS(ob_data->name)) {
    case ID_ME:
      return BKE_mesh_material_index_used(id_cast<Mesh *>(ob_data), actcol - 1);
    case ID_CU_LEGACY:
      return BKE_curve_material_index_used(id_cast<Curve *>(ob_data), actcol - 1);
    case ID_MB:
      /* Meta-elements don't support materials at the moment. */
      return false;
    case ID_GP:
      return BKE_grease_pencil_material_index_used(reinterpret_cast<GreasePencil *>(ob_data),
                                                   actcol - 1);
    default:
      return false;
  }
}

static void material_data_index_clear_id(ID *id)
{
  /* ensure we don't try get materials from non-obdata */
  BLI_assert(OB_DATA_SUPPORT_ID(GS(id->name)));

  switch (GS(id->name)) {
    case ID_ME:
      BKE_mesh_material_index_clear(id_cast<Mesh *>(id));
      break;
    case ID_CU_LEGACY:
      BKE_curve_material_index_clear(id_cast<Curve *>(id));
      break;
    case ID_MB:
    case ID_CV:
    case ID_PT:
    case ID_VO:
      /* No material indices for these object data types. */
      break;
    default:
      break;
  }
}

void BKE_id_materials_copy(Main *bmain, ID *id_src, ID *id_dst)
{
  Material ***matar_src = BKE_id_material_array_p(id_src);
  const short *materials_len_p_src = BKE_id_material_len_p(id_src);

  Material ***matar_dst = BKE_id_material_array_p(id_dst);
  short *materials_len_p_dst = BKE_id_material_len_p(id_dst);

  *materials_len_p_dst = *materials_len_p_src;
  if (*materials_len_p_src != 0) {
    (*matar_dst) = MEM_dupalloc(*matar_src);

    for (int a = 0; a < *materials_len_p_src; a++) {
      id_us_plus(id_cast<ID *>((*matar_dst)[a]));
    }

    DEG_id_tag_update(id_dst, ID_RECALC_SYNC_TO_EVAL);
    DEG_relations_tag_update(bmain);
  }
}

void BKE_id_material_resize(Main *bmain, ID *id, short totcol, bool do_id_user)
{
  Material ***matar = BKE_id_material_array_p(id);
  short *totcolp = BKE_id_material_len_p(id);

  if (matar == nullptr) {
    return;
  }
  if (totcol == *totcolp) {
    /* Prevent depsgraph update and relations tag when nothing changed. */
    return;
  }

  if (do_id_user && totcol < (*totcolp)) {
    short i;
    for (i = totcol; i < (*totcolp); i++) {
      id_us_min(id_cast<ID *>((*matar)[i]));
    }
  }

  if (totcol == 0) {
    if (*totcolp) {
      MEM_delete(*matar);
      *matar = nullptr;
    }
  }
  else {
    *matar = static_cast<Material **>(MEM_realloc_zeroed(*matar, sizeof(void *) * totcol));
  }
  *totcolp = totcol;

  DEG_id_tag_update(id, ID_RECALC_SYNC_TO_EVAL);
  DEG_relations_tag_update(bmain);
}

void BKE_id_material_append(Main *bmain, ID *id, Material *ma)
{
  Material ***matar = BKE_id_material_array_p(id);
  if (matar) {
    short *totcol = BKE_id_material_len_p(id);
    Material **mat = MEM_new_array_zeroed<Material *>((*totcol) + 1, "newmatar");
    if (*totcol) {
      memcpy(mat, *matar, sizeof(void *) * (*totcol));
    }
    if (*matar) {
      MEM_delete(*matar);
    }

    *matar = mat;
    (*matar)[(*totcol)++] = ma;

    id_us_plus(id_cast<ID *>(ma));
    BKE_objects_materials_sync_length_all(bmain, id);

    DEG_id_tag_update(id, ID_RECALC_SYNC_TO_EVAL);
    DEG_relations_tag_update(bmain);
  }
}

Material *BKE_id_material_pop(Main *bmain, ID *id, int index_i)
{
  short index = short(index_i);
  Material *ret = nullptr;
  Material ***matar = BKE_id_material_array_p(id);
  if (matar) {
    short *totcol = BKE_id_material_len_p(id);
    if (index >= 0 && index < (*totcol)) {
      ret = (*matar)[index];
      id_us_min(id_cast<ID *>(ret));

      if (*totcol <= 1) {
        *totcol = 0;
        MEM_delete(*matar);
        *matar = nullptr;
      }
      else {
        if (index + 1 != (*totcol)) {
          memmove((*matar) + index,
                  (*matar) + (index + 1),
                  sizeof(void *) * ((*totcol) - (index + 1)));
        }

        (*totcol)--;
        *matar = static_cast<Material **>(
            MEM_realloc_uninitialized(*matar, sizeof(void *) * (*totcol)));
        BKE_objects_materials_sync_length_all(bmain, id);
      }

      material_data_index_remove_id(id, index);

      DEG_id_tag_update(id, ID_RECALC_SYNC_TO_EVAL);
      DEG_relations_tag_update(bmain);
    }
  }

  return ret;
}

void BKE_id_material_clear(Main *bmain, ID *id)
{
  Material ***matar = BKE_id_material_array_p(id);
  if (matar) {
    short *totcol = BKE_id_material_len_p(id);

    while ((*totcol)--) {
      id_us_min(id_cast<ID *>((*matar)[*totcol]));
    }
    *totcol = 0;
    if (*matar) {
      MEM_delete(*matar);
      *matar = nullptr;
    }

    BKE_objects_materials_sync_length_all(bmain, id);
    material_data_index_clear_id(id);

    DEG_id_tag_update(id, ID_RECALC_SYNC_TO_EVAL);
    DEG_relations_tag_update(bmain);
  }
}

Material **BKE_object_material_get_p(Object *ob, short act)
{
  Material ***matarar, **ma_p;
  const short *totcolp;

  if (ob == nullptr) {
    return nullptr;
  }

  /* if object cannot have material, (totcolp == nullptr) */
  totcolp = BKE_object_material_len_p(ob);
  if (totcolp == nullptr || *totcolp == 0) {
    return nullptr;
  }

  /* Clamp to number of slots if index is out of range, same convention as used for rendering. */
  const int slot_index = clamp_i(act - 1, 0, *totcolp - 1);

  /* Fix inconsistency which may happen when library linked data reduces the number of
   * slots but object was not updated. Ideally should be fixed elsewhere. */
  ob->totcol = std::min<int>(*totcolp, ob->totcol);

  if (slot_index < ob->totcol && ob->matbits && ob->matbits[slot_index]) {
    /* Use object material slot. */
    ma_p = &ob->mat[slot_index];
  }
  else {
    /* Use data material slot. */
    matarar = BKE_object_material_array_p(ob);

    if (matarar && *matarar) {
      ma_p = &(*matarar)[slot_index];
    }
    else {
      ma_p = nullptr;
    }
  }

  return ma_p;
}

Material *BKE_object_material_get(Object *ob, short act)
{
  Material **ma_p = BKE_object_material_get_p(ob, act);
  /* Grease Pencil objects currently make the assumption that the returned material has Grease
   * Pencil settings. Ensure that this is the case otherwise return `nullptr`. */
  if (ob->type == OB_GREASE_PENCIL && ma_p != nullptr) {
    Material *ma = *ma_p;
    if (ma != nullptr) {
      return ma->gp_style != nullptr ? ma : nullptr;
    }
  }
  return ma_p ? *ma_p : nullptr;
}

static const ID *get_evaluated_object_data_with_materials(const Object *ob)
{
  const ID *data = ob->data;
  /* Meshes in edit mode need special handling. */
  if (ob->type == OB_MESH && ob->mode == OB_MODE_EDIT) {
    const Mesh *mesh = id_cast<const Mesh *>(ob->data);
    const Mesh *editmesh_eval_final = BKE_object_get_editmesh_eval_final(ob);
    if (mesh->runtime->edit_mesh && editmesh_eval_final) {
      data = &editmesh_eval_final->id;
    }
  }
  return data;
}

Material *BKE_object_material_get_eval(Object *ob, short act)
{
  const ID *data = get_evaluated_object_data_with_materials(ob);
  return const_cast<Material *>(BKE_object_material_get_eval(*ob, *data, act));
}

const Material *BKE_object_material_get_eval(const Object &ob, const ID &data, const short act)
{
  BLI_assert(DEG_is_evaluated(&ob));

  const int slots_num = BKE_object_material_count_eval(ob, data);

  if (slots_num == 0) {
    return nullptr;
  }

  /* Clamp to number of slots if index is out of range, same convention as used for rendering. */
  const int slot_index = clamp_i(act - 1, 0, slots_num - 1);
  const int tot_slots_object = ob.totcol;

  /* Check if slot is overwritten by object. */
  if (slot_index < tot_slots_object) {
    if (ob.matbits) {
      if (ob.matbits[slot_index]) {
        Material *material = ob.mat[slot_index];
        if (material != nullptr) {
          return material;
        }
      }
    }
  }

  /* Otherwise use data from object-data. */
  const short *data_slots_num_ptr = BKE_id_material_len_p(const_cast<ID *>(&data));
  if (!data_slots_num_ptr) {
    return nullptr;
  }
  const int data_slots_num = *data_slots_num_ptr;
  Material **data_materials = *BKE_id_material_array_p(const_cast<ID *>(&data));
  if (slot_index < data_slots_num) {
    Material *material = data_materials[slot_index];
    return material;
  }
  return nullptr;
}

int BKE_object_material_count_eval(const Object *ob)
{
  BLI_assert(DEG_is_evaluated(ob));
  if (ob->type == OB_EMPTY) {
    return 0;
  }
  BLI_assert(ob->data != nullptr);
  const ID *id = get_evaluated_object_data_with_materials(const_cast<Object *>(ob));
  const short *len_p = BKE_id_material_len_p(const_cast<ID *>(id));
  return std::max(ob->totcol, len_p ? *len_p : 0);
}

int BKE_object_material_count_eval(const Object &ob, const ID &data)
{
  BLI_assert(DEG_is_evaluated(&ob));
  if (ob.type == OB_EMPTY) {
    return 0;
  }
  BLI_assert(ob.data != nullptr);
  const short *len_p = BKE_id_material_len_p(const_cast<ID *>(&data));
  return std::max(ob.totcol, len_p ? *len_p : 0);
}

std::optional<int> BKE_id_material_index_max_eval(const ID &id)
{
  switch (GS(id.name)) {
    case ID_ME:
      return reinterpret_cast<const Mesh &>(id).material_index_max();
    case ID_CU_LEGACY:
      return reinterpret_cast<const Curve &>(id).material_index_max();
    case ID_CV:
      return reinterpret_cast<const Curves &>(id).geometry.wrap().material_index_max();
    case ID_PT:
      return reinterpret_cast<const PointCloud &>(id).material_index_max();
    case ID_GP:
      return reinterpret_cast<const GreasePencil &>(id).material_index_max();
    case ID_VO:
    case ID_MB:
      /* Always use the first material. */
      return 0;
    case ID_GD_LEGACY:
      /* Is not rendered anymore. */
      BLI_assert_unreachable();
      return 0;
    default:
      break;
  }
  return 0;
}

int BKE_id_material_used_eval(const ID &id)
{
  if (std::optional<int> max_index = BKE_id_material_index_max_eval(id)) {
    return *max_index + 1;
  }
  return 0;
}

int BKE_id_material_used_with_fallback_eval(const ID &id)
{
  const int max_material_index = std::max(0, BKE_id_material_index_max_eval(id).value_or(0));
  return max_material_index + 1;
}

int BKE_object_material_used_with_fallback_eval(const Object &ob)
{
  const ID *data = get_evaluated_object_data_with_materials(&ob);
  return BKE_id_material_used_with_fallback_eval(*data);
}

void BKE_id_material_eval_assign(ID *id, int slot, Material *material)
{
  BLI_assert(slot >= 1);
  Material ***materials_ptr = BKE_id_material_array_p(id);
  short *len_ptr = BKE_id_material_len_p(id);
  if (ELEM(nullptr, materials_ptr, len_ptr)) {
    BLI_assert_unreachable();
    return;
  }

  const int slot_index = slot - 1;
  const int old_length = *len_ptr;

  if (slot_index >= old_length) {
    /* Need to grow slots array. */
    const int new_length = slot_index + 1;
    *materials_ptr = static_cast<Material **>(
        MEM_realloc_uninitialized(*materials_ptr, sizeof(void *) * new_length));
    *len_ptr = new_length;
    for (int i = old_length; i < new_length; i++) {
      (*materials_ptr)[i] = nullptr;
    }
  }

  (*materials_ptr)[slot_index] = material;
}

void BKE_id_material_eval_ensure_default_slot(ID *id)
{
  short *len_ptr = BKE_id_material_len_p(id);
  if (len_ptr == nullptr) {
    return;
  }
  if (*len_ptr == 0) {
    BKE_id_material_eval_assign(id, 1, nullptr);
  }
}

int BKE_object_material_index_get(Object *ob, const Material *ma)
{
  short *totcol = BKE_object_material_len_p(ob);
  Material *read_ma = nullptr;
  for (short i = 0; i < *totcol; i++) {
    read_ma = BKE_object_material_get(ob, i + 1);
    if (ma == read_ma) {
      return i;
    }
  }
  return -1;
}

int BKE_object_material_index_get_with_hint(Object *ob, const Material *ma, const int hint_index)
{
  short *totcol = BKE_object_material_len_p(ob);
  if ((hint_index >= 0) && (hint_index < *totcol)) {
    if (ma == BKE_object_material_get(ob, hint_index + 1)) {
      return hint_index;
    }
  }
  return BKE_object_material_index_get(ob, ma);
}

int BKE_object_material_ensure(Main *bmain, Object *ob, Material *material)
{
  if (!material) {
    return -1;
  }
  int index = BKE_object_material_index_get(ob, material);
  if (index < 0) {
    BKE_object_material_slot_add(bmain, ob);
    BKE_object_material_assign(bmain, ob, material, ob->totcol, BKE_MAT_ASSIGN_USERPREF);
    return ob->totcol - 1;
  }
  return index;
}

Material *BKE_gpencil_material(Object *ob, short act)
{
  Material *ma = BKE_object_material_get(ob, act);
  if (ma != nullptr) {
    return ma;
  }

  /* XXX FIXME This is critical abuse of the 'default material' feature, these IDs should never be
   * used/returned as 'regular' data. */
  return BKE_material_default_gpencil();
}

MaterialGPencilStyle *BKE_gpencil_material_settings(Object *ob, short act)
{
  Material *ma = BKE_object_material_get(ob, act);
  if (ma != nullptr) {
    if (ma->gp_style == nullptr) {
      BKE_gpencil_material_attr_init(ma);
    }

    return ma->gp_style;
  }

  return BKE_material_default_gpencil()->gp_style;
}

/**
 * Ensure a valid active index.
 * When materials are assigned, the active material must be in the range of `1..totcol`.
 * see #139182 for details.
 */
void BKE_object_material_active_index_sanitize(Object *ob)
{
  const int min_index = (ob->totcol) ? 1 : 0;
  ob->actcol = std::clamp(ob->actcol, min_index, ob->totcol);
}

void BKE_object_material_resize(Main *bmain, Object *ob, const short totcol, bool do_id_user)
{
  if (totcol == ob->totcol) {
    /* Prevent depsgraph update and relations tag when nothing changed. */
    return;
  }

  Material **newmatar;
  char *newmatbits;

  if (do_id_user && totcol < ob->totcol) {
    for (int i = totcol; i < ob->totcol; i++) {
      id_us_min(id_cast<ID *>(ob->mat[i]));
    }
  }

  if (totcol == 0) {
    if (ob->totcol) {
      MEM_delete(ob->mat);
      MEM_delete(ob->matbits);
      ob->mat = nullptr;
      ob->matbits = nullptr;
    }
  }
  else if (ob->totcol < totcol) {
    newmatar = MEM_new_array_zeroed<Material *>(totcol, "newmatar");
    newmatbits = MEM_new_array_zeroed<char>(totcol, "newmatbits");
    if (ob->totcol) {
      memcpy(newmatar, ob->mat, sizeof(void *) * ob->totcol);
      memcpy(newmatbits, ob->matbits, sizeof(char) * ob->totcol);
      MEM_delete(ob->mat);
      MEM_delete(ob->matbits);
    }
    ob->mat = newmatar;
    ob->matbits = newmatbits;
  }
  /* XXX(@ideasman42): why not realloc on shrink? */

  ob->totcol = totcol;

  DEG_id_tag_update(&ob->id, ID_RECALC_SYNC_TO_EVAL | ID_RECALC_GEOMETRY);
  DEG_relations_tag_update(bmain);
}

void BKE_object_materials_sync_length(Main *bmain, Object *ob, ID *id)
{
  const short *totcol;

  if (id == nullptr || (totcol = BKE_id_material_len_p(id)) == nullptr) {
    return;
  }

  if ((ob->id.tag & ID_TAG_MISSING) == 0 && (id->tag & ID_TAG_MISSING) != 0) {
    /* Exception: In case the object is a valid data, but its obdata is an empty place-holder,
     * use object's material slots amount as reference.
     * This avoids losing materials in a local object when its linked obdata goes missing.
     * See #92780. */
    BKE_id_material_resize(bmain, id, short(ob->totcol), false);
  }
  else {
    /* Normal case: the use the obdata amount of materials slots to update the object's one. */
    BKE_object_material_resize(bmain, ob, *totcol, false);
    BKE_object_material_active_index_sanitize(ob);
  }
}

void BKE_objects_materials_sync_length_all(Main *bmain, ID *id)
{
  Object *ob;
  const short *totcol;

  if (id == nullptr || (totcol = BKE_id_material_len_p(id)) == nullptr) {
    return;
  }

  BKE_main_lock(bmain);
  int processed_objects = 0;
  for (ob = static_cast<Object *>(bmain->objects.first); ob;
       ob = static_cast<Object *>(ob->id.next))
  {
    if (ob->data == id) {
      BKE_object_material_resize(bmain, ob, *totcol, false);
      BKE_object_material_active_index_sanitize(ob);
      processed_objects++;
      BLI_assert(processed_objects <= id->us && processed_objects > 0);
      if (processed_objects == id->us) {
        break;
      }
    }
  }
  BKE_main_unlock(bmain);
}

void BKE_id_material_assign(Main *bmain, ID *id, Material *ma, short act)
{
  Material *mao, **matar, ***matarar;
  short *totcolp;

  if (act > MAXMAT) {
    return;
  }
  act = std::max<int>(act, 1);

  /* test arraylens */

  totcolp = BKE_id_material_len_p(id);
  matarar = BKE_id_material_array_p(id);

  if (totcolp == nullptr || matarar == nullptr) {
    return;
  }

  if (act > *totcolp) {
    matar = MEM_new_array_zeroed<Material *>(act, "matarray1");

    if (*totcolp) {
      memcpy(matar, *matarar, sizeof(void *) * (*totcolp));
      MEM_delete(*matarar);
    }

    *matarar = matar;
    *totcolp = act;
  }

  /* in data */
  mao = (*matarar)[act - 1];
  if (mao) {
    id_us_min(&mao->id);
  }
  (*matarar)[act - 1] = ma;

  if (ma) {
    id_us_plus(&ma->id);
  }

  BKE_objects_materials_sync_length_all(bmain, id);
  DEG_id_tag_update(id, ID_RECALC_SYNC_TO_EVAL | ID_RECALC_GEOMETRY);
  DEG_relations_tag_update(bmain);
}

static void object_material_assign(
    Main *bmain, Object *ob, Material *ma, short act, int assign_type, bool do_test_all)
{
  Material *mao, **matar, ***matarar;
  short *totcolp;
  char bit = 0;

  if (act > MAXMAT) {
    return;
  }
  act = std::max<int>(act, 1);

  /* test arraylens */

  totcolp = BKE_object_material_len_p(ob);
  matarar = BKE_object_material_array_p(ob);

  if (totcolp == nullptr || matarar == nullptr) {
    return;
  }

  if (act > *totcolp) {
    matar = MEM_new_array_zeroed<Material *>(act, "matarray1");

    if (*totcolp) {
      memcpy(matar, *matarar, sizeof(void *) * (*totcolp));
      MEM_delete(*matarar);
    }

    *matarar = matar;
    *totcolp = act;
  }

  if (act > ob->totcol) {
    /* Need more space in the material arrays */
    ob->mat = static_cast<Material **>(
        MEM_realloc_zeroed_id(ob->mat, sizeof(void *) * act, "matarray2"));
    ob->matbits = static_cast<char *>(
        MEM_realloc_zeroed_id(ob->matbits, sizeof(char) * act, "matbits1"));
    ob->totcol = act;
  }

  /* Determine the object/mesh linking */
  if (assign_type == BKE_MAT_ASSIGN_EXISTING) {
    /* keep existing option (avoid confusion in scripts),
     * intentionally ignore userpref (default to obdata). */
    bit = ob->matbits[act - 1];
  }
  else if (assign_type == BKE_MAT_ASSIGN_USERPREF && ob->totcol && ob->actcol) {
    /* copy from previous material */
    bit = ob->matbits[ob->actcol - 1];
  }
  else {
    switch (assign_type) {
      case BKE_MAT_ASSIGN_OBDATA:
        bit = 0;
        break;
      case BKE_MAT_ASSIGN_OBJECT:
        bit = 1;
        break;
      case BKE_MAT_ASSIGN_USERPREF:
      default:
        bit = (U.flag & USER_MAT_ON_OB) ? 1 : 0;
        break;
    }
  }

  /* do it */

  ob->matbits[act - 1] = bit;
  if (bit == 1) { /* in object */
    mao = ob->mat[act - 1];
    if (mao) {
      id_us_min(&mao->id);
    }
    ob->mat[act - 1] = ma;
    BKE_object_materials_sync_length(bmain, ob, ob->data);
  }
  else { /* in data */
    mao = (*matarar)[act - 1];
    if (mao) {
      id_us_min(&mao->id);
    }
    (*matarar)[act - 1] = ma;
    /* Data may be used by several objects. */
    if (do_test_all) {
      BKE_objects_materials_sync_length_all(bmain, ob->data);
    }
  }

  if (ma) {
    id_us_plus(&ma->id);
  }

  DEG_id_tag_update(&ob->id, ID_RECALC_SYNC_TO_EVAL | ID_RECALC_GEOMETRY);
  DEG_relations_tag_update(bmain);
}

void BKE_object_material_assign(Main *bmain, Object *ob, Material *ma, short act, int assign_type)
{
  object_material_assign(bmain, ob, ma, act, assign_type, true);
}

void BKE_object_material_assign_single_obdata(Main *bmain, Object *ob, Material *ma, short act)
{
  object_material_assign(bmain, ob, ma, act, BKE_MAT_ASSIGN_OBDATA, false);
}

void BKE_material_attr_indices_remap(bke::MutableAttributeAccessor attributes,
                                     const uint *remap,
                                     const int remap_num)
{
  /* The "material_index" attribute may contain values outside the valid material range
   * (it's only clamped on read), so skip indices that don't map into the material array. */
  bke::SpanAttributeWriter<int> material_indices = attributes.lookup_for_write_span<int>(
      "material_index");
  if (!material_indices) {
    return;
  }
  for (const int i : material_indices.span.index_range()) {
    const int index = material_indices.span[i];
    if (IndexRange(remap_num).contains(index)) {
      material_indices.span[i] = remap[index];
    }
  }
  material_indices.finish();
}

void BKE_object_material_remap(Object *ob, const uint *remap)
{
  Material ***matar = BKE_object_material_array_p(ob);
  const short *totcol_p = BKE_object_material_len_p(ob);

  BLI_array_permute(ob->mat, ob->totcol, remap);

  if (ob->matbits) {
    BLI_array_permute(ob->matbits, ob->totcol, remap);
  }

  if (matar) {
    BLI_array_permute(*matar, *totcol_p, remap);
  }

  if (ob->type == OB_MESH) {
    BKE_mesh_material_remap(id_cast<Mesh *>(ob->data), remap, ob->totcol);
  }
  else if (ELEM(ob->type, OB_CURVES_LEGACY, OB_SURF, OB_FONT)) {
    BKE_curve_material_remap(id_cast<Curve *>(ob->data), remap, ob->totcol);
  }
  else if (ob->type == OB_GREASE_PENCIL) {
    BKE_grease_pencil_material_remap(id_cast<GreasePencil *>(ob->data), remap, ob->totcol);
  }
  else if (ob->type == OB_CURVES) {
    BKE_curves_material_remap(id_cast<Curves *>(ob->data), remap, ob->totcol);
  }
  else if (ob->type == OB_POINTCLOUD) {
    BKE_pointcloud_material_remap(id_cast<PointCloud *>(ob->data), remap, ob->totcol);
  }
  else if (ob->type == OB_VOLUME) {
    /* Material support doesn't store "indices".
     * The way "baked" materials are stored means they store ID's and don't need remapping. */
  }
  else if (ob->type == OB_MBALL) {
    /* While meta-balls have a material array, they only use the first material slot
     * (no support for mixing materials). */
  }
  else {
    /* add support for this object data! */
    BLI_assert(matar == nullptr);
  }
}

void BKE_object_material_remap_calc(Object *ob_dst, Object *ob_src, short *remap_src_to_dst)
{
  if (ob_src->totcol == 0) {
    return;
  }

  Map<Material *, int> mat_map;
  mat_map.reserve(ob_src->totcol);

  for (int i = 0; i < ob_dst->totcol; i++) {
    Material *ma_src = BKE_object_material_get(ob_dst, i + 1);
    mat_map.add(ma_src, i);
  }

  /* setup default mapping (when materials don't match) */
  {
    int i = 0;
    if (ob_dst->totcol >= ob_src->totcol) {
      for (; i < ob_src->totcol; i++) {
        remap_src_to_dst[i] = i;
      }
    }
    else {
      for (; i < ob_dst->totcol; i++) {
        remap_src_to_dst[i] = i;
      }
      for (; i < ob_src->totcol; i++) {
        remap_src_to_dst[i] = 0;
      }
    }
  }

  for (int i = 0; i < ob_src->totcol; i++) {
    Material *ma_src = BKE_object_material_get(ob_src, i + 1);

    if ((i < ob_dst->totcol) && (ma_src == BKE_object_material_get(ob_dst, i + 1))) {
      /* when objects have exact matching materials - keep existing index */
    }
    else {
      if (const int *index_src_p = mat_map.lookup_ptr(ma_src)) {
        remap_src_to_dst[i] = *index_src_p;
      }
    }
  }
}

void BKE_object_material_from_eval_data(Main *bmain, Object *ob_orig, const ID *data_eval)
{
  ID *data_orig = ob_orig->data;

  short *orig_totcol = BKE_id_material_len_p(data_orig);
  Material ***orig_mat = BKE_id_material_array_p(data_orig);

  /* Can cast away const, because the data is not changed. */
  const short *eval_totcol = BKE_id_material_len_p(const_cast<ID *>(data_eval));
  Material ***eval_mat = BKE_id_material_array_p(const_cast<ID *>(data_eval));

  if (ELEM(nullptr, orig_totcol, orig_mat, eval_totcol, eval_mat)) {
    return;
  }

  /* Remove old materials from original geometry. */
  for (int i = 0; i < *orig_totcol; i++) {
    id_us_min(&(*orig_mat)[i]->id);
  }
  MEM_SAFE_DELETE(*orig_mat);

  /* Create new material slots based on materials on evaluated geometry. */
  *orig_totcol = *eval_totcol;
  *orig_mat = *eval_totcol > 0 ? MEM_new_array_zeroed<Material *>(*eval_totcol, __func__) :
                                 nullptr;
  for (int i = 0; i < *eval_totcol; i++) {
    Material *material_eval = (*eval_mat)[i];
    if (material_eval != nullptr) {
      Material *material_orig = DEG_get_original(material_eval);
      (*orig_mat)[i] = material_orig;
      id_us_plus(&material_orig->id);
    }
  }
  BKE_object_materials_sync_length(bmain, ob_orig, data_orig);
}

void BKE_object_material_array_assign(
    Main *bmain, Object *ob, Material ***matar, int totcol, const bool to_object_only)
{
  int actcol_orig = ob->actcol;

  while ((ob->totcol > totcol) && BKE_object_material_slot_remove(bmain, ob)) {
    /* pass */
  }

  /* now we have the right number of slots */
  for (int i = 0; i < totcol; i++) {
    if (to_object_only && ob->matbits && ob->matbits[i] == 0) {
      /* If we only assign to object, and that slot uses obdata material, do nothing. */
      continue;
    }
    BKE_object_material_assign(bmain,
                               ob,
                               (*matar)[i],
                               i + 1,
                               to_object_only ? BKE_MAT_ASSIGN_OBJECT : BKE_MAT_ASSIGN_USERPREF);
  }

  actcol_orig = std::min(actcol_orig, ob->totcol);

  ob->actcol = actcol_orig;
}

short BKE_object_material_slot_find_index(Object *ob, Material *ma)
{
  Material ***matarar;
  short a, *totcolp;

  if (ma == nullptr) {
    return 0;
  }

  totcolp = BKE_object_material_len_p(ob);
  matarar = BKE_object_material_array_p(ob);

  if (totcolp == nullptr || matarar == nullptr) {
    return 0;
  }

  for (a = 0; a < *totcolp; a++) {
    if ((*matarar)[a] == ma) {
      break;
    }
  }
  if (a < *totcolp) {
    return a + 1;
  }
  return 0;
}

bool BKE_object_material_slot_add(Main *bmain, Object *ob, const bool set_active)
{
  if (ob == nullptr) {
    return false;
  }
  if (ob->totcol >= MAXMAT) {
    return false;
  }

  BKE_object_material_assign(bmain, ob, nullptr, ob->totcol + 1, BKE_MAT_ASSIGN_USERPREF);
  if (set_active) {
    ob->actcol = ob->totcol;
  }
  return true;
}

/* ****************** */

/**
 * Whether \a object still has \a ma in any material slot, on the object or on its data. Used
 * after a slot is removed: only an object that no longer reads the material may lose its tile
 * index.
 */
static bool material_object_still_uses(const Object &object, const Material &ma)
{
  Object *object_mut = const_cast<Object *>(&object);
  for (int slot = 1; slot <= object.totcol; slot++) {
    if (BKE_object_material_get(object_mut, short(slot)) == &ma) {
      return true;
    }
  }
  return false;
}

bool BKE_object_material_slot_remove(Main *bmain, Object *ob)
{
  Material *mao, ***matarar;
  short *totcolp;

  if (ob == nullptr || ob->totcol == 0) {
    return false;
  }

  /* this should never happen and used to crash */
  if (ob->actcol <= 0) {
    CLOG_ERROR(&LOG, "invalid material index %d, report a bug!", ob->actcol);
    return false;
  }

  /* Take a mesh/curve/meta-ball as starting point, remove 1 index,
   * AND with all objects that share the `ob->data`.
   * After that check indices in mesh/curve/meta-ball! */

  totcolp = BKE_object_material_len_p(ob);
  matarar = BKE_object_material_array_p(ob);

  if (ELEM(nullptr, matarar, *matarar)) {
    return false;
  }

  /* can happen on face selection in editmode */
  BKE_object_material_active_index_sanitize(ob);

  /* we delete the actcol */
  mao = (*matarar)[ob->actcol - 1];
  if (mao) {
    id_us_min(&mao->id);
  }

  for (int a = ob->actcol; a < ob->totcol; a++) {
    (*matarar)[a - 1] = (*matarar)[a];
  }
  (*totcolp)--;

  if (*totcolp == 0) {
    MEM_delete(*matarar);
    *matarar = nullptr;
  }

  const int actcol = ob->actcol;

  for (Object *obt = static_cast<Object *>(bmain->objects.first); obt;
       obt = static_cast<Object *>(obt->id.next))
  {
    if (obt->data == ob->data) {
      /* Can happen when object material lists are used, see: #52953 */
      if (actcol > obt->totcol) {
        continue;
      }
      /* WATCH IT: do not use actcol from ob or from obt (can become zero) */
      mao = obt->mat[actcol - 1];
      if (mao) {
        id_us_min(&mao->id);
      }

      for (int a = actcol; a < obt->totcol; a++) {
        obt->mat[a - 1] = obt->mat[a];
        obt->matbits[a - 1] = obt->matbits[a];
      }
      obt->totcol--;
      BKE_object_material_active_index_sanitize(ob);

      if (obt->totcol == 0) {
        MEM_delete(obt->mat);
        MEM_delete(obt->matbits);
        obt->mat = nullptr;
        obt->matbits = nullptr;
      }
      if (mao != nullptr && !material_object_still_uses(*obt, *mao)) {
        paint_layers_bake_tile_index_remove_from_object(*obt, *mao);
      }
    }
  }

  /* check indices from mesh and grease pencil. */
  if (ELEM(ob->type, OB_MESH, OB_CURVES_LEGACY, OB_SURF, OB_FONT, OB_GREASE_PENCIL)) {
    material_data_index_remove_id(ob->data, actcol - 1);
    if (ob->runtime->curve_cache) {
      BKE_displist_free(&ob->runtime->curve_cache->disp);
    }
  }

  return true;
}

int BKE_object_material_remove_unused(Main *bmain, Object *ob)
{
  int actcol = ob->actcol;
  int removed = 0;

  for (int slot = 1; slot <= ob->totcol; slot++) {
    while (slot <= ob->totcol && !BKE_object_material_slot_used(ob, slot)) {
      ob->actcol = slot;

      if (!BKE_object_material_slot_remove(bmain, ob)) {
        break;
      }

      if (actcol >= slot) {
        actcol--;
      }

      removed++;
    }
  }

  ob->actcol = actcol;
  BKE_object_material_active_index_sanitize(ob);

  return removed;
}

int BKE_object_material_remove_all(Main *bmain, Object *ob)
{
  int actcol = ob->actcol;
  int removed = 0;

  for (int slot = 1; slot <= ob->totcol; slot++) {
    while (slot <= ob->totcol) {
      ob->actcol = slot;

      if (!BKE_object_material_slot_remove(bmain, ob)) {
        break;
      }

      if (actcol >= slot) {
        actcol--;
      }

      removed++;
    }
  }
  ob->actcol = actcol;
  BKE_object_material_active_index_sanitize(ob);

  return removed;
}

static bNode *nodetree_uv_node_recursive(bNode *node)
{
  for (bNodeSocket &sock : node->inputs) {
    if (sock.link) {
      bNode *inode = sock.link->fromnode;
      if (inode->typeinfo->nclass == NODE_CLASS_INPUT &&
          inode->typeinfo->type_legacy == SH_NODE_UVMAP)
      {
        return inode;
      }

      return nodetree_uv_node_recursive(inode);
    }
  }

  return nullptr;
}

/** Bitwise filter for updating paint slots. */
enum ePaintSlotFilter {
  PAINT_SLOT_IMAGE = 1 << 0,
  PAINT_SLOT_COLOR_ATTRIBUTE = 1 << 1,
};
ENUM_OPERATORS(ePaintSlotFilter)

using ForEachTexNodeCallback = bool (*)(bNodeTree *nodetree, bNode *node, void *userdata);
static bool ntree_foreach_texnode_recursive(bNodeTree *nodetree,
                                            ForEachTexNodeCallback callback,
                                            void *userdata,
                                            ePaintSlotFilter slot_filter)
{
  const bool do_image_nodes = (slot_filter & PAINT_SLOT_IMAGE) != 0;
  const bool do_color_attributes = (slot_filter & PAINT_SLOT_COLOR_ATTRIBUTE) != 0;
  for (bNode *node : nodetree->all_nodes()) {
    if (do_image_nodes && node->typeinfo->nclass == NODE_CLASS_TEXTURE &&
        node->typeinfo->type_legacy == SH_NODE_TEX_IMAGE && node->id)
    {
      if (!callback(nodetree, node, userdata)) {
        return false;
      }
    }
    if (do_color_attributes && node->typeinfo->type_legacy == SH_NODE_ATTRIBUTE) {
      if (!callback(nodetree, node, userdata)) {
        return false;
      }
    }
    else if (node->is_group() && node->id) {
      /* recurse into the node group and see if it contains any textures */
      if (!ntree_foreach_texnode_recursive(
              id_cast<bNodeTree *>(node->id), callback, userdata, slot_filter))
      {
        return false;
      }
    }
  }
  return true;
}

static bool count_texture_nodes_cb(bNodeTree * /*nodetree*/, bNode * /*node*/, void *userdata)
{
  (*(static_cast<int *>(userdata)))++;
  return true;
}

static int count_texture_nodes_recursive(bNodeTree *nodetree, ePaintSlotFilter slot_filter)
{
  int tex_nodes = 0;
  ntree_foreach_texnode_recursive(nodetree, count_texture_nodes_cb, &tex_nodes, slot_filter);

  return tex_nodes;
}

struct FillTexPaintSlotsData {
  bNode *active_node;
  const Object *ob;
  Material *ma;
  int index;
  int slot_len;
};

/**
 * Priority of the paint slot types. Higher values are preferred if a texture
 * is connected to multiple different slots.
 */
static int get_slot_type_priority(char slot_type)
{
  switch (slot_type) {
    case NODE_TEX_IMAGE_SLOT_BASE_COLOR:
      return 100;
    case NODE_TEX_IMAGE_SLOT_NORMAL:
      return 90;
    case NODE_TEX_IMAGE_SLOT_BUMP:
      return 80;
    case NODE_TEX_IMAGE_SLOT_DISPLACEMENT:
      return 70;
    case NODE_TEX_IMAGE_SLOT_METALLIC:
      return 60;
    case NODE_TEX_IMAGE_SLOT_ROUGHNESS:
      return 50;
    case NODE_TEX_IMAGE_SLOT_SPECULAR:
      return 40;
    default:
      return 0;
  }
}

/**
 * Recursively find all target slot types by following the output links.
 * This allows "seeing through" any number of utility nodes like Mix, ColorRamp, etc.
 * Uses a set to prevent infinite loops and follows all paths to find the best slot.
 */
static void detect_slot_types_recursive(const bNode *tex_node,
                                        const bNodeTree *ntree,
                                        const bNode *current_node,
                                        Set<const bNode *> &visited,
                                        Vector<char> &found_slots)
{
  if (!visited.add(current_node)) {
    return;
  }

  /* Safety limit for extremely complex graphs. */
  if (visited.size() > 512) {
    return;
  }

  /* Walk all output sockets of the current node. */
  for (const bNodeSocket *out_sock : current_node->output_sockets()) {
    /* For the starting Image Texture node, we primarily care about Color/Alpha. */
    const bool is_starting_node = (current_node == tex_node);
    if (is_starting_node && !STREQ(out_sock->name, "Color") && !STREQ(out_sock->name, "Alpha")) {
      continue;
    }

    for (const bNodeLink *link : out_sock->directly_linked_links()) {
      if (!link->is_used()) {
        continue;
      }
      const bNode *to_node = link->tonode;
      const bNodeSocket *to_sock = link->tosock;

      /* Target: Principled BSDF. */
      if (to_node->type_legacy == SH_NODE_BSDF_PRINCIPLED) {
        if (STREQ(to_sock->name, "Base Color") || STREQ(to_sock->name, "Alpha")) {
          found_slots.append(NODE_TEX_IMAGE_SLOT_BASE_COLOR);
        }
        else if (STREQ(to_sock->name, "Metallic")) {
          found_slots.append(NODE_TEX_IMAGE_SLOT_METALLIC);
        }
        else if (STREQ(to_sock->name, "Roughness")) {
          found_slots.append(NODE_TEX_IMAGE_SLOT_ROUGHNESS);
        }
        else if (STREQ(to_sock->name, "Specular IOR Level") || STREQ(to_sock->name, "Specular")) {
          found_slots.append(NODE_TEX_IMAGE_SLOT_SPECULAR);
        }
        else if (STREQ(to_sock->name, "Normal")) {
          found_slots.append(NODE_TEX_IMAGE_SLOT_NORMAL);
        }
        else if (STREQ(to_sock->name, "Displacement")) {
          found_slots.append(NODE_TEX_IMAGE_SLOT_DISPLACEMENT);
        }
      }
      /* Target: Material Output Displacement. */
      else if (to_node->type_legacy == SH_NODE_OUTPUT_MATERIAL &&
               STREQ(to_sock->name, "Displacement"))
      {
        found_slots.append(NODE_TEX_IMAGE_SLOT_DISPLACEMENT);
      }
      /* Intermediate: Normal Map node. */
      else if (to_node->type_legacy == SH_NODE_NORMAL_MAP) {
        detect_slot_types_recursive(tex_node, ntree, to_node, visited, found_slots);
      }
      /* Intermediate: Bump node. */
      else if (to_node->type_legacy == SH_NODE_BUMP && STREQ(to_sock->name, "Height")) {
        /* We need a sub-search to see if this Bump node leads to a Normal slot. */
        Vector<char> bump_outputs;
        Set<const bNode *> bump_visited = visited;
        detect_slot_types_recursive(tex_node, ntree, to_node, bump_visited, bump_outputs);
        for (char type : bump_outputs) {
          found_slots.append((type == NODE_TEX_IMAGE_SLOT_NORMAL) ? NODE_TEX_IMAGE_SLOT_BUMP :
                                                                    type);
        }
      }
      /* Intermediate: Utility nodes.
       * We follow any node that isn't a shader or output, which includes all
       * math, color, and converter nodes. */
      else if (to_node->typeinfo->nclass != NODE_CLASS_SHADER &&
               to_node->typeinfo->nclass != NODE_CLASS_OUTPUT)
      {
        detect_slot_types_recursive(tex_node, ntree, to_node, visited, found_slots);
      }
    }
  }
}

/**
 * Detect the paint slot type of a SH_NODE_TEX_IMAGE node by inspecting its output links.
 * Traverses the node tree forward deeply to find if the texture is connected to a known
 * input socket of a Principled BSDF node, using priorities if multiple connections exist.
 *
 * Returns NODE_TEX_IMAGE_SLOT_NONE if no known connection is found.
 */
static char detect_slot_type_from_links(const bNode *tex_node, const bNodeTree *ntree)
{
  /* Ensure topology cache is available for link traversal. */
  ntree->ensure_topology_cache();

  Set<const bNode *> visited;
  Vector<char> found_slots;
  detect_slot_types_recursive(tex_node, ntree, tex_node, visited, found_slots);

  if (found_slots.is_empty()) {
    return NODE_TEX_IMAGE_SLOT_NONE;
  }

  /* Pick the slot with the highest priority. */
  char best_slot = found_slots[0];
  int best_priority = get_slot_type_priority(best_slot);

  for (int i = 1; i < found_slots.size(); i++) {
    int priority = get_slot_type_priority(found_slots[i]);
    if (priority > best_priority) {
      best_priority = priority;
      best_slot = found_slots[i];
    }
  }

  return best_slot;
}

char BKE_material_node_detect_tex_image_slot_type(const bNode *tex_node, const bNodeTree *ntree)
{
  return detect_slot_type_from_links(tex_node, ntree);
}

static bool fill_texpaint_slots_cb(bNodeTree *nodetree, bNode *node, void *userdata)
{
  FillTexPaintSlotsData *fill_data = static_cast<FillTexPaintSlotsData *>(userdata);

  Material *ma = fill_data->ma;
  int index = fill_data->index;
  fill_data->index++;

  if (fill_data->active_node == node) {
    ma->paint_active_slot = index;
  }

  switch (node->type_legacy) {
    case SH_NODE_TEX_IMAGE: {
      TexPaintSlot *slot = &ma->texpaintslot[index];
      slot->ima = id_cast<Image *>(node->id);
      NodeTexImage *storage = static_cast<NodeTexImage *>(node->storage);
      slot->interp = storage->interpolation;

      /* If paint_slot_type is not explicitly set, try to detect it from node connections. */
      char effective_slot_type = storage->paint_slot_type;
      if (effective_slot_type == NODE_TEX_IMAGE_SLOT_NONE && nodetree != nullptr) {
        effective_slot_type = detect_slot_type_from_links(node, nodetree);
        if (effective_slot_type != NODE_TEX_IMAGE_SLOT_NONE) {
          /* Persist the detected type back to the node so it's stable across refreshes. */
          storage->paint_slot_type = effective_slot_type;
          /* The image's runtime usage index is now stale — force a rebuild next access. */
          BKE_image_paint_slot_info_invalidate(slot->ima);
        }
      }

      slot->slot_type = effective_slot_type;
      slot->image_user = &storage->iuser;

      /* For new renderer, we need to traverse the tree back in search of a UV node. */
      bNode *uvnode = nodetree_uv_node_recursive(node);

      if (uvnode) {
        NodeShaderUVMap *uv_storage = static_cast<NodeShaderUVMap *>(uvnode->storage);
        slot->uvname = uv_storage->uv_map;
        /* set a value to index so UI knows that we have a valid pointer for the mesh */
        slot->valid = true;
      }
      else {
        /* just invalidate the index here so UV map does not get displayed on the UI */
        slot->valid = false;
      }
      break;
    }

    case SH_NODE_ATTRIBUTE: {
      TexPaintSlot *slot = &ma->texpaintslot[index];
      NodeShaderAttribute *storage = static_cast<NodeShaderAttribute *>(node->storage);
      slot->attribute_name = storage->name;
      if (storage->type == SHD_ATTRIBUTE_GEOMETRY) {
        const Mesh *mesh = id_cast<const Mesh *>(fill_data->ob->data);
        if (mesh->runtime->edit_mesh) {
          const BMDataLayerLookup attr = BM_data_layer_lookup(*mesh->runtime->edit_mesh->bm,
                                                              storage->name);
          slot->valid = attr && bke::mesh::is_color_attribute({attr.domain, attr.type});
        }
        else {
          const bke::AttributeAccessor attributes = mesh->attributes();
          slot->valid = bke::mesh::is_color_attribute(attributes.lookup_meta_data(storage->name));
        }
      }

      /* Do not show unsupported attributes. */
      if (!slot->valid) {
        slot->attribute_name = nullptr;
        fill_data->index--;
      }

      break;
    }
  }

  return fill_data->index != fill_data->slot_len;
}

static void fill_texpaint_slots_recursive(bNodeTree *nodetree,
                                          bNode *active_node,
                                          const Object *ob,
                                          Material *ma,
                                          int slot_len,
                                          ePaintSlotFilter slot_filter)
{
  FillTexPaintSlotsData fill_data = {active_node, ob, ma, 0, slot_len};
  ntree_foreach_texnode_recursive(nodetree, fill_texpaint_slots_cb, &fill_data, slot_filter);
}

/** Check which type of paint slots should be filled for the given object. */
static ePaintSlotFilter material_paint_slot_filter(const Object *ob)
{
  ePaintSlotFilter slot_filter = PAINT_SLOT_IMAGE;
  if (ob->mode == OB_MODE_SCULPT) {
    slot_filter |= PAINT_SLOT_COLOR_ATTRIBUTE;
  }
  return slot_filter;
}

/* -------------------------------------------------------------------- */
/** \name Layered Material Paint Slots
 *
 * A layered material has no Image Texture nodes to walk: its slots are the channel maps of the
 * active row, one slot per image-paint channel in the channel table order, whether or not the
 * row has a map for it yet. The slot index is then a pure function of the channel, so selecting an
 * empty channel in the Texture Slots list names it and the first stroke creates exactly that map.
 * \{ */

int BKE_paint_layers_texpaint_slot_channel(const int slot_index)
{
  if (slot_index < 0) {
    return -1;
  }
  int index = 0;
  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    if (!info.stores_image()) {
      continue;
    }
    if (index == slot_index) {
      return int(info.channel);
    }
    index++;
  }
  return -1;
}

/**
 * Fill the slots of layered \a ma from its description. Reads the description only and never
 * touches the node tree. The caller has detached the previous slot array.
 */
static void paint_layers_texpaint_slots_fill(Material &ma, const PaintModeSettings &mode_settings)
{
  const PaintLayersTargetMode mode = BKE_paint_layers_target_mode(&mode_settings);
  Vector<const MaterialPaintChannelInfo *> infos;
  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    if (info.stores_image()) {
      infos.append(&info);
    }
  }
  const int count = int(infos.size());
  if (count == 0) {
    ma.paint_active_slot = 0;
    ma.paint_clone_slot = 0;
    return;
  }

  ma.texpaintslot = MEM_new_array<TexPaintSlot>(count, "texpaint_slots");
  for (const int index : IndexRange(count)) {
    const MaterialPaintChannelInfo &info = *infos[index];
    TexPaintSlot &slot = ma.texpaintslot[index];
    PaintLayersTarget target;
    const PaintLayersTargetStatus status = BKE_paint_layers_target_resolve(
        ma, int(info.channel), mode, target);
    /* A hidden row keeps its maps in the slot list: hide unblocks (or blocks) strokes, it does not
     * empty the maps, and the slot cache outlives a visibility toggle. A switched-off channel
     * record still keeps its map in the file but is not a paint target, so it reads as an empty
     * slot. In Mask mode only Base Color's slot holds anything: the row's mask map. */
    if (status == PaintLayersTargetStatus::Ok || status == PaintLayersTargetStatus::Hidden) {
      slot.ima = BKE_paint_layers_target_image(target);
    }
    slot.valid = slot.ima != nullptr;
    slot.slot_type = info.slot_type;
  }
  ma.tot_slots = count;
  /* The active slot is a choice of the user, kept across the refresh. */
  ma.paint_active_slot = clamp_i(ma.paint_active_slot, 0, count - 1);
  ma.paint_clone_slot = clamp_i(ma.paint_clone_slot, 0, count - 1);
  if (mode == PaintLayersTargetMode::Mask) {
    /* The projection canvas paints the active slot, and the mask lives in Base Color's alone. The
     * user's own choice is held (once, so a refresh in Mask mode does not take the override for it)
     * and given back when the mode is left. */
    for (const int index : IndexRange(count)) {
      if (infos[index]->channel == PAINT_MATERIAL_CHANNEL_BASE_COLOR) {
        if (ma.paint_content_slot == 0) {
          ma.paint_content_slot = short(ma.paint_active_slot + 1);
        }
        ma.paint_active_slot = index;
        break;
      }
    }
  }
  else if (ma.paint_content_slot != 0) {
    ma.paint_active_slot = clamp_i(ma.paint_content_slot - 1, 0, count - 1);
    ma.paint_content_slot = 0;
  }
  if (mode == PaintLayersTargetMode::Content &&
      !BKE_paint_layers_channel_in_set(ma, infos[ma.paint_active_slot]->channel))
  {
    /* The first slot is Base Color, which is also what the active slot starts at; a material
     * created without it would otherwise paint into a slot that is not a target at all. */
    for (const int index : IndexRange(count)) {
      if (BKE_paint_layers_channel_in_set(ma, infos[index]->channel)) {
        ma.paint_active_slot = index;
        break;
      }
    }
  }
}

/** \} */

void BKE_texpaint_slot_refresh_cache(Scene *scene, Material *ma, const Object *ob)
{
  if (!ma) {
    return;
  }

  BKE_paint_material_channel_cache_invalidate(ma);

  const ePaintSlotFilter slot_filter = material_paint_slot_filter(ob);

  const TexPaintSlot *prev_texpaintslot = ma->texpaintslot;
  const int prev_paint_active_slot = ma->paint_active_slot;
  const int prev_paint_clone_slot = ma->paint_clone_slot;
  const int prev_tot_slots = ma->tot_slots;

  ma->texpaintslot = nullptr;
  ma->tot_slots = 0;

  if (scene->toolsettings->imapaint.mode == IMAGEPAINT_MODE_IMAGE) {
    ma->paint_active_slot = 0;
    ma->paint_clone_slot = 0;
  }
  else if (BKE_paint_layers_is_layered(*ma)) {
    /* A layered material's slots come from the description, never from the node tree. */
    paint_layers_texpaint_slots_fill(*ma, scene->toolsettings->paint_mode);
  }
  else if (!(ma->nodetree)) {
    ma->paint_active_slot = 0;
    ma->paint_clone_slot = 0;
  }
  else {
    int count = count_texture_nodes_recursive(ma->nodetree, slot_filter);

    if (count == 0) {
      ma->paint_active_slot = 0;
      ma->paint_clone_slot = 0;
    }
    else {
      ma->texpaintslot = MEM_new_array<TexPaintSlot>(count, "texpaint_slots");

      bNode *active_node = bke::node_get_active_paint_canvas(*ma->nodetree);

      fill_texpaint_slots_recursive(ma->nodetree, active_node, ob, ma, count, slot_filter);

      ma->tot_slots = count;

      if (ma->paint_active_slot >= count) {
        ma->paint_active_slot = count - 1;
      }

      if (ma->paint_clone_slot >= count) {
        ma->paint_clone_slot = count - 1;
      }
    }
  }

  /* Copy-on-eval needed when adding texture slot on an object with no materials.
   * But do it only when slots actually change to avoid continuous depsgraph updates. */
  if (ma->tot_slots != prev_tot_slots || ma->paint_active_slot != prev_paint_active_slot ||
      ma->paint_clone_slot != prev_paint_clone_slot ||
      (ma->texpaintslot && prev_texpaintslot &&
       memcmp(ma->texpaintslot, prev_texpaintslot, sizeof(*ma->texpaintslot) * ma->tot_slots) !=
           0))
  {
    DEG_id_tag_update(&ma->id, ID_RECALC_SHADING | ID_RECALC_SYNC_TO_EVAL);
  }

  MEM_SAFE_DELETE(prev_texpaintslot);
}

void BKE_texpaint_slots_refresh_object(Scene *scene, Object *ob)
{
  for (int i = 1; i < ob->totcol + 1; i++) {
    Material *ma = BKE_object_material_get(ob, i);
    BKE_texpaint_slot_refresh_cache(scene, ma, ob);
  }
}

struct FindTexPaintNodeData {
  TexPaintSlot *slot;
  bNodeTree *r_nodetree;
  bNode *r_node;
};

static bool texpaint_slot_node_find_cb(bNodeTree *nodetree, bNode *node, void *userdata)
{
  FindTexPaintNodeData *find_data = static_cast<FindTexPaintNodeData *>(userdata);
  if (find_data->slot->ima && node->type_legacy == SH_NODE_TEX_IMAGE) {
    Image *node_ima = id_cast<Image *>(node->id);
    if (find_data->slot->ima == node_ima) {
      find_data->r_nodetree = nodetree;
      find_data->r_node = node;
      return false;
    }
  }

  if (find_data->slot->attribute_name && node->type_legacy == SH_NODE_ATTRIBUTE) {
    NodeShaderAttribute *storage = static_cast<NodeShaderAttribute *>(node->storage);
    if (STREQLEN(find_data->slot->attribute_name, storage->name, sizeof(storage->name))) {
      find_data->r_nodetree = nodetree;
      find_data->r_node = node;
      return false;
    }
  }

  return true;
}

std::pair<bNodeTree *, bNode *> BKE_texpaint_slot_material_find_node(Material *ma,
                                                                     short texpaint_slot)
{
  if (ma->texpaintslot == nullptr) {
    return {};
  }

  if (texpaint_slot >= ma->tot_slots) {
    return {};
  }

  TexPaintSlot *slot = &ma->texpaintslot[texpaint_slot];
  FindTexPaintNodeData find_data = {slot, nullptr};
  ntree_foreach_texnode_recursive(ma->nodetree,
                                  texpaint_slot_node_find_cb,
                                  &find_data,
                                  PAINT_SLOT_IMAGE | PAINT_SLOT_COLOR_ATTRIBUTE);

  return std::pair<bNodeTree *, bNode *>(find_data.r_nodetree, find_data.r_node);
}

Vector<Image *> BKE_texpaint_slot_canvas_images(const Material *ma)
{
  Vector<Image *> images;
  if (ma == nullptr || ma->texpaintslot == nullptr) {
    return images;
  }
  for (const int i : IndexRange(ma->tot_slots)) {
    Image *image = ma->texpaintslot[i].ima;
    if (image != nullptr && !images.contains(image)) {
      images.append(image);
    }
  }
  return images;
}

/**
 * The per-channel Color Burn and Dodge cores live in #BLI_math_color_blend
 * (#blend_color_burn_channel / #blend_color_dodge_channel): the CPU paint composite reduces Vivid
 * Light to their full-factor steps against a doubled upper colour, so the two engines share one
 * formula instead of two that could drift.
 */

void ramp_blend(int type, float r_col[4], const float fac, const float col[4])
{
  const float facm = 1.0f - fac;

  switch (type) {
    case MA_RAMP_BLEND:
      r_col[0] = facm * (r_col[0]) + fac * col[0];
      r_col[1] = facm * (r_col[1]) + fac * col[1];
      r_col[2] = facm * (r_col[2]) + fac * col[2];
      r_col[3] = facm * (r_col[3]) + fac * col[3];
      break;
    case MA_RAMP_ADD:
      r_col[0] += fac * col[0];
      r_col[1] += fac * col[1];
      r_col[2] += fac * col[2];
      break;
    case MA_RAMP_MULT:
      r_col[0] *= (facm + fac * col[0]);
      r_col[1] *= (facm + fac * col[1]);
      r_col[2] *= (facm + fac * col[2]);
      break;
    case MA_RAMP_SCREEN:
      r_col[0] = 1.0f - (facm + fac * (1.0f - col[0])) * (1.0f - r_col[0]);
      r_col[1] = 1.0f - (facm + fac * (1.0f - col[1])) * (1.0f - r_col[1]);
      r_col[2] = 1.0f - (facm + fac * (1.0f - col[2])) * (1.0f - r_col[2]);
      break;
    case MA_RAMP_OVERLAY:
      if (r_col[0] < 0.5f) {
        r_col[0] *= (facm + 2.0f * fac * col[0]);
      }
      else {
        r_col[0] = 1.0f - (facm + 2.0f * fac * (1.0f - col[0])) * (1.0f - r_col[0]);
      }
      if (r_col[1] < 0.5f) {
        r_col[1] *= (facm + 2.0f * fac * col[1]);
      }
      else {
        r_col[1] = 1.0f - (facm + 2.0f * fac * (1.0f - col[1])) * (1.0f - r_col[1]);
      }
      if (r_col[2] < 0.5f) {
        r_col[2] *= (facm + 2.0f * fac * col[2]);
      }
      else {
        r_col[2] = 1.0f - (facm + 2.0f * fac * (1.0f - col[2])) * (1.0f - r_col[2]);
      }
      break;
    case MA_RAMP_SUB:
      r_col[0] -= fac * col[0];
      r_col[1] -= fac * col[1];
      r_col[2] -= fac * col[2];
      break;
    case MA_RAMP_DIV:
      if (col[0] != 0.0f) {
        r_col[0] = facm * (r_col[0]) + fac * (r_col[0]) / col[0];
      }
      if (col[1] != 0.0f) {
        r_col[1] = facm * (r_col[1]) + fac * (r_col[1]) / col[1];
      }
      if (col[2] != 0.0f) {
        r_col[2] = facm * (r_col[2]) + fac * (r_col[2]) / col[2];
      }
      break;
    case MA_RAMP_DIFF:
      r_col[0] = facm * (r_col[0]) + fac * fabsf(r_col[0] - col[0]);
      r_col[1] = facm * (r_col[1]) + fac * fabsf(r_col[1] - col[1]);
      r_col[2] = facm * (r_col[2]) + fac * fabsf(r_col[2] - col[2]);
      break;
    case MA_RAMP_EXCLUSION:
      r_col[0] = max_ff(facm * (r_col[0]) + fac * (r_col[0] + col[0] - 2.0f * r_col[0] * col[0]),
                        0.0f);
      r_col[1] = max_ff(facm * (r_col[1]) + fac * (r_col[1] + col[1] - 2.0f * r_col[1] * col[1]),
                        0.0f);
      r_col[2] = max_ff(facm * (r_col[2]) + fac * (r_col[2] + col[2] - 2.0f * r_col[2] * col[2]),
                        0.0f);
      break;
    case MA_RAMP_DARK:
      r_col[0] = min_ff(r_col[0], col[0]) * fac + r_col[0] * facm;
      r_col[1] = min_ff(r_col[1], col[1]) * fac + r_col[1] * facm;
      r_col[2] = min_ff(r_col[2], col[2]) * fac + r_col[2] * facm;
      break;
    case MA_RAMP_LIGHT:
      r_col[0] = max_ff(r_col[0], col[0]) * fac + r_col[0] * facm;
      r_col[1] = max_ff(r_col[1], col[1]) * fac + r_col[1] * facm;
      r_col[2] = max_ff(r_col[2], col[2]) * fac + r_col[2] * facm;
      break;
    case MA_RAMP_DODGE:
      for (const int i : IndexRange(3)) {
        r_col[i] = blend_color_dodge_channel(r_col[i], 1.0f - fac * col[i]);
      }
      break;
    case MA_RAMP_BURN:
      for (const int i : IndexRange(3)) {
        r_col[i] = blend_color_burn_channel(r_col[i], facm + fac * col[i]);
      }
      break;
    case MA_RAMP_HUE: {
      float rH, rS, rV;
      float colH, colS, colV;
      float tmpr, tmpg, tmpb;
      rgb_to_hsv(col[0], col[1], col[2], &colH, &colS, &colV);
      if (colS != 0) {
        rgb_to_hsv(r_col[0], r_col[1], r_col[2], &rH, &rS, &rV);
        hsv_to_rgb(colH, rS, rV, &tmpr, &tmpg, &tmpb);
        r_col[0] = facm * (r_col[0]) + fac * tmpr;
        r_col[1] = facm * (r_col[1]) + fac * tmpg;
        r_col[2] = facm * (r_col[2]) + fac * tmpb;
      }
      break;
    }
    case MA_RAMP_SAT: {
      float rH, rS, rV;
      float colH, colS, colV;
      rgb_to_hsv(r_col[0], r_col[1], r_col[2], &rH, &rS, &rV);
      if (rS != 0) {
        rgb_to_hsv(col[0], col[1], col[2], &colH, &colS, &colV);
        hsv_to_rgb(rH, (facm * rS + fac * colS), rV, r_col + 0, r_col + 1, r_col + 2);
      }
      break;
    }
    case MA_RAMP_VAL: {
      float rH, rS, rV;
      float colH, colS, colV;
      rgb_to_hsv(r_col[0], r_col[1], r_col[2], &rH, &rS, &rV);
      rgb_to_hsv(col[0], col[1], col[2], &colH, &colS, &colV);
      hsv_to_rgb(rH, rS, (facm * rV + fac * colV), r_col + 0, r_col + 1, r_col + 2);
      break;
    }
    case MA_RAMP_COLOR: {
      float rH, rS, rV;
      float colH, colS, colV;
      float tmpr, tmpg, tmpb;
      rgb_to_hsv(col[0], col[1], col[2], &colH, &colS, &colV);
      if (colS != 0) {
        rgb_to_hsv(r_col[0], r_col[1], r_col[2], &rH, &rS, &rV);
        hsv_to_rgb(colH, colS, rV, &tmpr, &tmpg, &tmpb);
        r_col[0] = facm * (r_col[0]) + fac * tmpr;
        r_col[1] = facm * (r_col[1]) + fac * tmpg;
        r_col[2] = facm * (r_col[2]) + fac * tmpb;
      }
      break;
    }
    case MA_RAMP_SOFT: {
      float scr, scg, scb;

      /* first calculate non-fac based Screen mix */
      scr = 1.0f - (1.0f - col[0]) * (1.0f - r_col[0]);
      scg = 1.0f - (1.0f - col[1]) * (1.0f - r_col[1]);
      scb = 1.0f - (1.0f - col[2]) * (1.0f - r_col[2]);

      r_col[0] = facm * (r_col[0]) +
                 fac * (((1.0f - r_col[0]) * col[0] * (r_col[0])) + (r_col[0] * scr));
      r_col[1] = facm * (r_col[1]) +
                 fac * (((1.0f - r_col[1]) * col[1] * (r_col[1])) + (r_col[1] * scg));
      r_col[2] = facm * (r_col[2]) +
                 fac * (((1.0f - r_col[2]) * col[2] * (r_col[2])) + (r_col[2] * scb));
      break;
    }
    case MA_RAMP_LINEAR:
      if (col[0] > 0.5f) {
        r_col[0] = r_col[0] + fac * (2.0f * (col[0] - 0.5f));
      }
      else {
        r_col[0] = r_col[0] + fac * (2.0f * (col[0]) - 1.0f);
      }
      if (col[1] > 0.5f) {
        r_col[1] = r_col[1] + fac * (2.0f * (col[1] - 0.5f));
      }
      else {
        r_col[1] = r_col[1] + fac * (2.0f * (col[1]) - 1.0f);
      }
      if (col[2] > 0.5f) {
        r_col[2] = r_col[2] + fac * (2.0f * (col[2] - 0.5f));
      }
      else {
        r_col[2] = r_col[2] + fac * (2.0f * (col[2]) - 1.0f);
      }
      break;
    /* The blend codes past #MA_RAMP_EXCLUSION are the paint stack's own (see
     * #eMaterialPaintBlend): they are applied through #BKE_paint_blend_apply, not here,
     * so this switch stays the Mix node's own arithmetic. */
  }
}

/** Collect the images sampled by \a ntree and by the group trees nested in it. */
static void material_collect_tree_images(const bNodeTree &ntree,
                                         Set<const bNodeTree *> &r_visited,
                                         Set<const Image *> &r_images)
{
  if (!r_visited.add(&ntree)) {
    return;
  }
  for (const bNode *node : ntree.all_nodes()) {
    if (node->id == nullptr) {
      continue;
    }
    if (node->is_group()) {
      material_collect_tree_images(*id_cast<const bNodeTree *>(node->id), r_visited, r_images);
    }
    else if (GS(node->id->name) == ID_IM) {
      r_images.add(id_cast<const Image *>(node->id));
    }
  }
}

void BKE_material_eval(Depsgraph *depsgraph, Material *material)
{
  DEG_debug_print_eval(depsgraph, __func__, material->id.name, material);
  /* Topology and values are separate: copy the description's animatable values (each row's opacity,
   * a Fill row's constant) into the group instances' sockets of this evaluated tree, so an animated
   * value is a uniform update and never a rebuild. This runs on the evaluated copy, whose own copy
   * of the description carries the animated value. */
  if (BKE_paint_layers_is_layered(*material)) {
    BKE_paint_layers_values_sync(*material);
    /* The builds carried over from the replaced evaluated copy keep raw image pointers, and an
     * image the update removed (an undone layer or mask) is freed with its own evaluated copy. Drop
     * every build that still names one, fallbacks included, before anything reads its textures. */
    if (material->gpumaterial.first != nullptr) {
      Set<const bNodeTree *> visited;
      Set<const Image *> live_images;
      for (const bNodeTree *ntree : {material->nodetree, material->paint_layers_tree}) {
        if (ntree != nullptr) {
          material_collect_tree_images(*ntree, visited, live_images);
        }
      }
      GPU_materials_free_stale_images(&material->gpumaterial, live_images);
    }
    /* A value edit changes no socket set, so the builds of the previous update can stay: their
     * uniform buffers re-read the values (#GPU_material_values_update) instead of being rebuilt.
     * Anything else -- an edit that moved the shape, values driven outside the description, a
     * build that cannot re-read its values -- keeps the rebuild, which is also what marks the old
     * build as the fallback the viewport draws while the replacement compiles. */
    const bool values_only = (material->paint_layers_flag & MA_PAINT_LAYERS_VALUES_ONLY) != 0;
    material->paint_layers_flag &= ~MA_PAINT_LAYERS_VALUES_ONLY;
    if (values_only && DEG_is_active(depsgraph)) {
      /* The original keeps the mark otherwise, and a later update that has nothing to do with
       * values (an edit of the material's own nodes) would reuse the old build. */
      DEG_get_original(material)->paint_layers_flag &= ~MA_PAINT_LAYERS_VALUES_ONLY;
    }
    const bool has_anim = BKE_animdata_from_id(&material->id) != nullptr;
    const bool supported = values_only && !has_anim &&
                           GPU_materials_values_supported(&material->gpumaterial);
    if (!supported) {
      GPU_material_rebuild_begin(&material->gpumaterial);
    }
  }
  else {
    GPU_material_free(&material->gpumaterial);
  }
}

/* Default Materials
 *
 * Used for rendering when objects have no materials assigned, and initializing
 * default shader nodes. */

static Material *default_material_empty = nullptr;
static Material *default_material_holdout = nullptr;
static Material *default_material_surface = nullptr;
static Material *default_material_volume = nullptr;
static Material *default_material_gpencil = nullptr;

static Material **default_materials[] = {&default_material_empty,
                                         &default_material_holdout,
                                         &default_material_surface,
                                         &default_material_volume,
                                         &default_material_gpencil,
                                         nullptr};

static Material *material_default_create(Material **ma_p, const char *name)
{
  *ma_p = BKE_id_new_nomain<Material>(name);
  return *ma_p;
}

static void material_default_gpencil_init(Material **ma_p)
{
  Material *ma = material_default_create(ma_p, "Default GPencil");

  BKE_gpencil_material_attr_init(ma);
  add_v3_fl(&ma->gp_style->stroke_rgba[0], 0.6f);
}

static void material_default_surface_init(Material **ma_p)
{
  Material *ma = material_default_create(ma_p, "Default Surface");
  bNodeTree *ntree = ma->nodetree;

  bNode *principled = bke::node_add_static_node(nullptr, *ntree, SH_NODE_BSDF_PRINCIPLED);
  bNodeSocket *base_color = bke::node_find_socket(*principled, SOCK_IN, "Base Color"_ustr);
  copy_v3_v3((static_cast<bNodeSocketValueRGBA *>(base_color->default_value))->value, &ma->r);

  bNode *output = bke::node_add_static_node(nullptr, *ntree, SH_NODE_OUTPUT_MATERIAL);

  bke::node_add_link(*ntree,
                     *principled,
                     *bke::node_find_socket(*principled, SOCK_OUT, "BSDF"_ustr),
                     *output,
                     *bke::node_find_socket(*output, SOCK_IN, "Surface"_ustr));

  principled->location[0] = -200.0f;
  principled->location[1] = 100.0f;
  output->location[0] = 200.0f;
  output->location[1] = 100.0f;

  bke::node_set_active(*ntree, *output);
}

static void material_default_volume_init(Material **ma_p)
{
  Material *ma = material_default_create(ma_p, "Default Volume");
  bNodeTree *ntree = ma->nodetree;

  bNode *principled = bke::node_add_static_node(nullptr, *ntree, SH_NODE_VOLUME_PRINCIPLED);
  bNode *output = bke::node_add_static_node(nullptr, *ntree, SH_NODE_OUTPUT_MATERIAL);

  bke::node_add_link(*ntree,
                     *principled,
                     *bke::node_find_socket(*principled, SOCK_OUT, "Volume"_ustr),
                     *output,
                     *bke::node_find_socket(*output, SOCK_IN, "Volume"_ustr));

  principled->location[0] = -200.0f;
  principled->location[1] = 100.0f;
  output->location[0] = 200.0f;
  output->location[1] = 100.0f;

  bke::node_set_active(*ntree, *output);
}

static void material_default_holdout_init(Material **ma_p)
{
  Material *ma = material_default_create(ma_p, "Default Holdout");
  bNodeTree *ntree = ma->nodetree;

  bNode *holdout = bke::node_add_static_node(nullptr, *ntree, SH_NODE_HOLDOUT);
  bNode *output = bke::node_add_static_node(nullptr, *ntree, SH_NODE_OUTPUT_MATERIAL);

  bke::node_add_link(*ntree,
                     *holdout,
                     *bke::node_find_socket(*holdout, SOCK_OUT, "Holdout"_ustr),
                     *output,
                     *bke::node_find_socket(*output, SOCK_IN, "Surface"_ustr));

  holdout->location[0] = 10.0f;
  holdout->location[1] = 300.0f;
  output->location[0] = 300.0f;
  output->location[1] = 300.0f;

  bke::node_set_active(*ntree, *output);
}

Material *BKE_material_default_empty()
{
  return default_material_empty;
}

Material *BKE_material_default_holdout()
{
  return default_material_holdout;
}

Material *BKE_material_default_surface()
{
  return default_material_surface;
}

Material *BKE_material_default_volume()
{
  return default_material_volume;
}

Material *BKE_material_default_gpencil()
{
  return default_material_gpencil;
}

void BKE_material_defaults_free_gpu()
{
  for (int i = 0; default_materials[i]; i++) {
    Material *ma = *default_materials[i];
    if (ma && ma->gpumaterial.first) {
      GPU_material_free(&ma->gpumaterial);
    }
  }
}

/* Module functions called on startup and exit. */

void BKE_materials_init()
{
  for (int i = 0; default_materials[i]; i++) {
    BLI_assert_msg(*default_materials[i] == nullptr,
                   "Default material pointers should always be null when initializing them, maybe "
                   "missing a call to `BKE_materials_exit` first?");
  }

  material_default_create(&default_material_empty, "Default Empty");
  material_default_surface_init(&default_material_surface);
  material_default_volume_init(&default_material_volume);
  material_default_holdout_init(&default_material_holdout);
  material_default_gpencil_init(&default_material_gpencil);
}

void BKE_materials_exit()
{
  for (int i = 0; default_materials[i]; i++) {
    Material *ma = *default_materials[i];
    *default_materials[i] = nullptr;
    if (ma) {
      BKE_id_free(nullptr, &ma->id);
    }
  }
}

}  // namespace blender
