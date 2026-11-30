/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * Copying a stack branch, duplicating rows and importing rows from another material. The branch
 * copy is shared with the ordinary duplicate; the import adds the material-boundary work on top:
 * channel sets, object masks and mask replacement.
 */

#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_curve_patch_object.hh"
#include "BKE_paint_layers_asset.hh"
#include "BKE_paint_layers_frozen.hh"
#include "BKE_paint_layers_gradient.hh"
#include "BKE_paint_layers_import.hh"

#include "BKE_brush.hh"
#include "BKE_colortools.hh"
#include "BKE_idprop.hh"
#include "BKE_image.hh"
#include "BKE_image_tile_buffer.hh"
#include "BKE_lib_id.hh"
#include "BKE_material.hh"
#include "BKE_node.hh"
#include "BKE_paint_vector.hh"

#include "IMB_imbuf.hh"

#include "BLI_index_range.hh"
#include "BLI_listbase.h"
#include "BLI_uuid.h"
#include "BLI_vector.hh"

#include "DNA_ID.h"
#include "DNA_brush_types.h"
#include "DNA_image_types.h"
#include "DNA_material_types.h"
#include "DNA_object_types.h"
#include "DNA_uuid_types.h"

#include "MEM_guardedalloc.h"

#include "paint_layers_intern.hh"
#include "paint_layers_kind.hh"

namespace blender {

/** The new marker copied for \a old, or \a old when the copy stayed outside the branch. */
bUUID paint_layer_marker_remap(const PaintLayerMarkerMap &map, const bUUID &old)
{
  for (const auto &pair : map) {
    if (BLI_uuid_equal(pair.first, old)) {
      return pair.second;
    }
  }
  return old;
}

/** Point the readers of \a row and everything below it at the copied markers in \a map. */
void paint_layer_anchor_point_refs_remap(MaterialPaintLayer &row,
                                         const PaintLayerMarkerMap &map)
{
  if (paint_layer_kind_reads_anchor_point(row)) {
    row.anchor_point_source = paint_layer_marker_remap(map, row.anchor_point_source);
  }
  for (MaterialPaintLayer &effect : row.effects) {
    paint_layer_anchor_point_refs_remap(effect, map);
  }
  for (MaterialPaintLayer &item : row.mask_stack) {
    paint_layer_anchor_point_refs_remap(item, map);
  }
  for (MaterialPaintLayer &child : row.children) {
    paint_layer_anchor_point_refs_remap(child, map);
  }
}

/**
 * Clear the reference of the copied reader \a row when its point is not part of \a ma: a copy
 * from another material would otherwise show a permanent NotFound issue.
 */
void paint_layer_anchor_point_foreign_ref_clear(Material &ma, MaterialPaintLayer &row)
{
  if (paint_layer_kind_reads_anchor_point(row) && !BLI_uuid_is_nil(row.anchor_point_source) &&
      BKE_paint_layers_find(ma, row.anchor_point_source) == nullptr)
  {
    row.anchor_point_source = {};
  }
}

/** Whether \a source_ibuf's pixels went into \a copy's buffer for \a tile_user: the copy's own
 * buffer is what its settings generate or load, same size and kind as the source's and blank, so
 * the pixels go into it rather than replacing it, which keeps everything the image system derived
 * from the settings (tile, colorspace, gen flags). A null \a tile_user reads the single buffer a
 * non-tiled map carries. */
static bool paint_layer_image_buffer_copy(Image &copy,
                                          ImageUser *tile_user,
                                          const ImBuf &source_ibuf)
{
  ImageTileBufferScope copy_ibuf(copy, tile_user);
  if (copy_ibuf == nullptr) {
    return false;
  }
  bool copied = false;
  if (copy_ibuf->x == source_ibuf.x && copy_ibuf->y == source_ibuf.y) {
    const size_t pixel_num = size_t(source_ibuf.x) * size_t(source_ibuf.y);
    if (source_ibuf.float_data() != nullptr && copy_ibuf->float_data() != nullptr &&
        source_ibuf.channels == copy_ibuf->channels)
    {
      memcpy(copy_ibuf->float_data_for_write(),
             source_ibuf.float_data(),
             sizeof(float) * pixel_num * size_t(copy_ibuf->channels));
      copied = true;
    }
    else if (source_ibuf.byte_data() != nullptr && copy_ibuf->byte_data() != nullptr) {
      memcpy(copy_ibuf->byte_data_for_write(), source_ibuf.byte_data(), pixel_num * 4);
      copied = true;
    }
    if (copied) {
      /* Painted pixels exist only in this buffer, so it has to count as unsaved work. */
      copy_ibuf->userflags |= IB_DISPLAY_BUFFER_INVALID;
      BKE_image_mark_dirty(&copy, copy_ibuf.get());
    }
  }
  return copied;
}

/**
 * A copy of the map \a source with its pixels. #BKE_id_copy copies the image's settings but not the
 * buffers behind it, and a painted map is a buffer that exists nowhere else -- unsaved, generated --
 * so the bare copy would come back blank and the layer made from it would show nothing.
 *
 * A tiled map carries one buffer per tile, so the pixels go over tile by tile: each copy tile is
 * regenerated blank from the gen settings #BKE_id_copy brought over and then filled from the
 * source's buffer for the same tile number.
 */
Image *paint_layer_image_duplicate(Main &bmain, Image &source)
{
  Image *copy = id_cast<Image *>(BKE_id_copy(&bmain, &source.id));
  if (copy == nullptr) {
    return nullptr;
  }
  if (source.source == IMA_SRC_TILED) {
    for (const ImageTile &tile : source.tiles) {
      ImageUser tile_user;
      BKE_imageuser_default(&tile_user);
      tile_user.tile = tile.tile_number;
      ImageTileBufferScope source_ibuf(source, &tile_user);
      if (source_ibuf != nullptr) {
        paint_layer_image_buffer_copy(*copy, &tile_user, *source_ibuf);
      }
    }
    return copy;
  }
  /* A generated map is of type #IMA_TYPE_UV_TEST, not #IMA_TYPE_IMAGE, so the source alone decides
   * whether there is a single buffer to carry over. */
  if (!ELEM(source.source, IMA_SRC_FILE, IMA_SRC_GENERATED)) {
    return copy;
  }

  ImageTileBufferScope source_ibuf(source, nullptr);
  if (source_ibuf != nullptr) {
    paint_layer_image_buffer_copy(*copy, nullptr, *source_ibuf);
  }
  return copy;
}

/**
 * Whether \a image is a painted map -- its pixels exist nowhere but this buffer -- rather than a
 * texture it reads. A generated image and one the user painted on since it was loaded are painted;
 * a file-source image that is not dirty is a reference to pixels the file keeps.
 */
static bool paint_layer_image_is_painted(Image &image)
{
  return image.source == IMA_SRC_GENERATED || BKE_image_is_dirty(&image);
}

/**
 * Whether \a row writes its strokes into its own channel maps, as a Paint row or a Paint correction
 * does. A Fill row's maps are textures the user assigned to it and no stroke goes into them: an
 * asset import copies those with their pixels instead of following the painted-map policy.
 */
static bool paint_layer_row_paints_maps(const MaterialPaintLayer &row)
{
  return row.source == MA_PAINT_LAYER_SOURCE_IMAGE;
}

/** Give \a dst a copy of \a src's channel records, each map following the options' policy. */
static void paint_layer_channels_duplicate(Main &bmain,
                                           MaterialPaintLayer &dst,
                                           const MaterialPaintLayer &src,
                                           const PaintLayerCopyOptions &options)
{
  if (src.channels_num <= 0 || src.channels == nullptr) {
    return;
  }
  dst.channels = MEM_new_array<MaterialPaintLayerChannel>(src.channels_num, __func__);
  dst.channels_num = src.channels_num;
  /* The record is plain data and DNA types delete their copy assignment, so it is copied as one
   * block, the way #BKE_paint_layers_channel_add grows the array. */
  memcpy(dst.channels, src.channels, sizeof(*dst.channels) * src.channels_num);
  /* An asset copies the texture a Fill row reads even when the image behind it is generated;
   * every other import keeps classifying by the image alone, as it did before. A painting row's
   * external file map stays under the policy, so Share still shares it. */
  const bool assigned_texture = options.copy_assigned_maps && !paint_layer_row_paints_maps(src);
  /* The base mask is a Fill item whose map is made by strokes, so it is painted data too. */
  const bool share_assigned = options.share_assigned_maps && !paint_layer_row_paints_maps(src) &&
                              (src.flag & MA_PAINT_LAYER_MASK_BASE) == 0;
  for (const int i : IndexRange(src.channels_num)) {
    Image *image = dst.channels[i].image;
    if (image != nullptr && (share_assigned || options.share_row_maps)) {
      id_us_plus(&image->id);
    }
    else if (image != nullptr) {
      const bool painted_map = !assigned_texture && paint_layer_image_is_painted(*image);
      if (painted_map) {
        if (options.image_policy == PaintLayerImageImportPolicy::Strip) {
          /* No map: the record keeps its flat value, which is what the import shows. */
          dst.channels[i].image = nullptr;
          if (options.r_stripped_maps != nullptr) {
            (*options.r_stripped_maps)++;
          }
        }
        else {
          /* Painted in place, so a copy sharing its source's image would turn every stroke on
           * one into a stroke on the other. The fresh image carries the one user that this
           * record is; no separate id_us_plus is taken (as #BKE_id_copy returns it). */
          dst.channels[i].image = paint_layer_image_duplicate(bmain, *image);
        }
      }
      else if (options.image_policy == PaintLayerImageImportPolicy::Copy ||
               assigned_texture || image->id.asset_data != nullptr)
      {
        /* Legacy: an external map is copied too, with its pixels. An assigned texture an asset
         * carries is copied as well: it is not painted data, so the painted-map policy does not
         * apply to it and the asset keeps the pixels whatever the source does with them. A map
         * that is an asset itself is copied as well, whatever the policy: sharing it would make
         * the importing material depend on another asset, and writing a Smart asset to a library
         * would carry that image along as an asset of its own. The copy is a plain image (no
         * asset metadata) that lives inside the material. */
        dst.channels[i].image = paint_layer_image_duplicate(bmain, *image);
      }
      else {
        /* An external map is read, not painted here: the record shares the source's image and
         * takes a user for it. The copy is plain data, so the source's user is not inherited. */
        id_us_plus(&image->id);
      }
    }
    /* A value ramp is owned sub-data like the map: the copy gets one of its own. */
    dst.channels[i].gradient_ramp = (src.channels[i].gradient_ramp != nullptr) ?
                                        static_cast<ColorBand *>(MEM_dupalloc(
                                            src.channels[i].gradient_ramp)) :
                                        nullptr;
  }
}

/** A copy of \a src's Color ID colours linked on \a dst, each with its own record. */
static void paint_layer_id_colors_duplicate(MaterialPaintLayer &dst, const MaterialPaintLayer &src)
{
  for (const MaterialPaintLayerIdColor &color : src.id_colors) {
    MaterialPaintLayerIdColor *copy = MEM_new<MaterialPaintLayerIdColor>(__func__);
    copy->color[0] = color.color[0];
    copy->color[1] = color.color[1];
    copy->color[2] = color.color[2];
    copy->tolerance = color.tolerance;
    copy->flag = color.flag;
    BLI_addtail(&dst.id_colors, copy);
  }
}

/**
 * A copy of \a src's kind parameters onto \a dst. A stateful kind (a map-coverage operator's
 * tolerance and softness) keeps its values with the copy; the destination's own group, if it has
 * one already, is left alone.
 */
static void paint_layer_properties_duplicate(MaterialPaintLayer &dst, const MaterialPaintLayer &src)
{
  if (src.system_properties != nullptr && dst.system_properties == nullptr) {
    dst.system_properties = IDP_CopyProperty_ex(src.system_properties,
                                                LIB_ID_CREATE_NO_USER_REFCOUNT);
  }
}

/**
 * The copy of a Material row reads a copy of the material \a src reads, so the two rows keep
 * settings of their own. A row that has none, or a material that cannot be copied, is read shared.
 */
static void paint_layer_material_duplicate(Main &bmain,
                                           MaterialPaintLayer &dst,
                                           const MaterialPaintLayer &src)
{
  dst.material = src.material;
  if (dst.material == nullptr) {
    return;
  }
  if (src.source == MA_PAINT_LAYER_SOURCE_MATERIAL) {
    if (Material *copy = id_cast<Material *>(BKE_id_copy(&bmain, &src.material->id))) {
      /* The copy was made with one user, which the row takes in its place. */
      dst.material = copy;
      return;
    }
  }
  id_us_plus(&dst.material->id);
}

/**
 * The copy of a Curve Patch effect owns duplicates of the whole payload: the curve container and the
 * brush snapshot are the effect's private content and tool state, so a shared pointer would make two
 * effects edit one set of curves. `BKE_id_copy` hands back one user each, which the copy is.
 */
static void paint_layer_curve_patch_duplicate(Main &bmain,
                                              MaterialPaintLayer &dst,
                                              const MaterialPaintLayer &src)
{
  if (src.curve_patch == nullptr) {
    return;
  }
  MaterialPaintLayerCurvePatch *payload = MEM_new<MaterialPaintLayerCurvePatch>(__func__);
  dst.curve_patch = payload;
  /* The Space decides how the curves are read; a copy that fell back to the default would turn
   * 2D (UV) curves into object-space ones. */
  payload->space = src.curve_patch->space;
  payload->stored_space = src.curve_patch->stored_space;
  if (src.curve_patch->vectors != nullptr) {
    payload->vectors = id_cast<PaintVector *>(
        BKE_id_copy(&bmain, &src.curve_patch->vectors->id));
  }
  if (src.curve_patch->brush != nullptr) {
    payload->brush = id_cast<Brush *>(BKE_id_copy(&bmain, &src.curve_patch->brush->id));
    /* The copy's fake user would keep an orphan snapshot alive after the copy is gone; the payload
     * owns its snapshot one to one (see #paint_layer_curve_patch_brush_snapshot_create). */
    if (payload->brush != nullptr) {
      id_fake_user_clear(&payload->brush->id);
      /* Two effects must not edit one Tex through their two snapshots. */
      BKE_brush_textures_unshare(bmain, *payload->brush);
    }
  }
}

/**
 * The copy of a Text Decal effect shares the Text object: the raster is baked from the object's own
 * content, so a duplicated effect shows the same text, and a change of the object updates both. The
 * copy takes its own user on the object, like #paint_layer_projection_duplicate does.
 */
static void paint_layer_text_decal_duplicate(MaterialPaintLayer &dst, const MaterialPaintLayer &src)
{
  paint_layer_text_decal_copy(dst, src, true);
}

/**
 * The copy of a row shares the image of its kind's slot (a Channel Split's source map): it is a
 * texture the kind reads, never painted data, so the copy takes a user of its own on it.
 */
static void paint_layer_effect_image_duplicate(MaterialPaintLayer &dst,
                                               const MaterialPaintLayer &src)
{
  dst.effect_image = src.effect_image;
  if (dst.effect_image != nullptr) {
    id_us_plus(&dst.effect_image->id);
  }
}

/**
 * The copy of a row shares its definition tree with the source: the definition is one object the
 * instances read, so the copy takes its own user on it, as it does on a kind's image slot.
 */
static void paint_layer_kind_tree_duplicate(MaterialPaintLayer &dst, const MaterialPaintLayer &src)
{
  dst.kind_tree = src.kind_tree;
  if (dst.kind_tree != nullptr) {
    id_us_plus(&dst.kind_tree->id);
  }
}

/**
 * Deep-copy \a src's projection payload onto \a dst and take the user of its controller. The frame
 * is plain sub-data; the object reference is an ID user like the row's maps.
 */
static void paint_layer_projection_duplicate(MaterialPaintLayer &dst,
                                             const MaterialPaintLayer &src)
{
  /* \a dst is a freshly allocated row, so there is no earlier payload or controller user to
   * release before the copy takes its own. */
  BLI_assert(dst.projection == nullptr && dst.projection_object == nullptr);
  if (src.projection != nullptr) {
    dst.projection = static_cast<MaterialPaintLayerProjection *>(MEM_dupalloc(src.projection));
  }
  dst.projection_object = src.projection_object;
  if (dst.projection_object != nullptr) {
    id_us_plus(&dst.projection_object->id);
  }
}

/**
 * The source-reading settings a row carries beyond its kind: which part of the source it reads
 * (#material_scope), which row of it (#material_row_marker), whether it follows it
 * (#source_refresh), and the canvas shape. Both copy paths need every field, so they share this --
 * added a field to the source reading? Add it here, or a duplicated row silently loses it.
 */
static void paint_layer_source_settings_copy(MaterialPaintLayer &dst, const MaterialPaintLayer &src)
{
  dst.material_scope = src.material_scope;
  dst.source_refresh = src.source_refresh;
  dst.material_row_marker = src.material_row_marker;
  dst.material_canvas_mode = src.material_canvas_mode;
  dst.material_canvas_aspect = src.material_canvas_aspect;
  dst.material_canvas_size = src.material_canvas_size;
  dst.material_canvas_width = src.material_canvas_width;
  dst.material_canvas_height = src.material_canvas_height;
}

/**
 * An unlinked copy of the mask item or correction \a item: a marker of its own and maps of its own,
 * for the same reason as the channel maps.
 */
MaterialPaintLayer *paint_layer_item_duplicate(Main &bmain,
                                               Material &ma,
                                               const MaterialPaintLayer &item,
                                               PaintLayerMarkerMap *r_map,
                                               const PaintLayerCopyOptions &options)
{
  if ((options.flags & PAINT_LAYER_IMPORT_SKIP_CURVE_PATCH) != 0 &&
      item.source == MA_PAINT_LAYER_SOURCE_CURVE_PATCH)
  {
    if (options.r_dropped_curve_patches != nullptr) {
      (*options.r_dropped_curve_patches)++;
    }
    return nullptr;
  }
  if ((options.flags & PAINT_LAYER_IMPORT_SKIP_TEXT_DECAL) != 0 &&
      item.source == MA_PAINT_LAYER_SOURCE_TEXT)
  {
    if (options.r_dropped_text_decals != nullptr) {
      (*options.r_dropped_text_decals)++;
    }
    return nullptr;
  }
  MaterialPaintLayer *item_copy = paint_layer_alloc(ma, item.name);
  item_copy->role = item.role;
  item_copy->source = item.source;
  item_copy->kind_subtype = item.kind_subtype;
  /* The atlas a MESH_MAP item reads is chosen by type, not carried: the copy reads the owner
   * material's slot for the same type. */
  item_copy->mesh_map_type = item.mesh_map_type;
  item_copy->blend = item.blend;
  item_copy->flag = item.flag;
  item_copy->opacity = item.opacity;
  /* Still names the original point; the caller remaps it once the copies' markers are known. */
  item_copy->anchor_point_source = item.anchor_point_source;
  /* Display data, copied like the rest of the row's own state. */
  item_copy->color_tag = item.color_tag;
  /* The mesh/UV-tiles choice is general row state; the per-object records are keyed by the old
   * marker and stay with it, so the copy starts with no exclusions. */
  item_copy->object_mask_type = item.object_mask_type;
  /* The channel of its source a mask correction takes its grey from, kept with the copy. */
  item_copy->mask_source_channels = item.mask_source_channels;
  /* A mask item's contrast is part of its state. */
  item_copy->mask_contrast = item.mask_contrast;
  /* The row's UV mapping is part of its state, not of its kind: a pasted fill or fill
   * correction has to keep the offset, scale, rotation, lock and wrap the gizmo edits. */
  item_copy->mapping = dna::shallow_copy(item.mapping);
  /* The per (row, channel) overrides are state too: a pasted correction keeps the blend and
   * opacity it was given in each channel, the way the branch copy below keeps a row's. */
  memcpy(item_copy->channel_settings, item.channel_settings, sizeof(item_copy->channel_settings));
  /* A duplicated source material keeps the row markers of the original -- a material copy shares no
   * tree but copies its stack verbatim -- so the marker carried over names the same row of the
   * copy, and of the shared original when the source could not be duplicated. */
  paint_layer_source_settings_copy(*item_copy, item);
  paint_layer_material_duplicate(bmain, *item_copy, item);
  /* A Curve Patch effect carries its payload (its own curve container and brush snapshot) like a
   * Curve Patch row does: the copy owns duplicates of both, never shared. */
  paint_layer_curve_patch_duplicate(bmain, *item_copy, item);
  /* A Text Decal effect carries its payload too, but shares the Text object: the content belongs
   * to the object. */
  paint_layer_text_decal_duplicate(*item_copy, item);
  paint_layer_channels_duplicate(bmain, *item_copy, item, options);
  paint_layer_effect_image_duplicate(*item_copy, item);
  paint_layer_kind_tree_duplicate(*item_copy, item);
  paint_layer_id_colors_duplicate(*item_copy, item);
  paint_layer_properties_duplicate(*item_copy, item);
  paint_layer_projection_duplicate(*item_copy, item);
  if (item.ramp != nullptr) {
    item_copy->ramp = static_cast<MaterialPaintLayerRamp *>(MEM_dupalloc(item.ramp));
  }
  if (item.curves != nullptr) {
    item_copy->curves = static_cast<MaterialPaintLayerCurves *>(MEM_dupalloc(item.curves));
    BKE_curvemapping_copy_data(&item_copy->curves->curve_mapping, &item.curves->curve_mapping);
  }
  paint_layer_payload_copy(item, *item_copy);
  if (r_map != nullptr) {
    r_map->append({item.marker, item_copy->marker});
  }
  BKE_paint_layers_gradient_copy(*item_copy, item);
  return item_copy;
}

/**
 * Fill the linked \a dst with a copy of \a src's own state, its mask and, for a folder, its
 * children, each row with a marker of its own. \a dst is linked into \a ma before this runs, so
 * every marker handed out here is unique against it and against the rows copied before.
 */
void paint_layer_branch_duplicate(Main &bmain,
                                  Material &ma,
                                  MaterialPaintLayer &dst,
                                  const MaterialPaintLayer &src,
                                  PaintLayerMarkerMap *r_map,
                                  const PaintLayerCopyOptions &options)
{
  dst.flag = src.flag;
  dst.opacity = src.opacity;
  dst.blend = src.blend;
  dst.source = src.source;
  dst.kind_subtype = src.kind_subtype;
  /* The atlas a MESH_MAP row reads is chosen by type, not carried: the copy reads the owner
   * material's slot for the same type. */
  dst.mesh_map_type = src.mesh_map_type;
  /* A reader of a point inside the branch has to read the copied point, not the original; the
   * caller remaps it once every new marker is known. */
  dst.anchor_point_source = src.anchor_point_source;
  if (r_map != nullptr) {
    r_map->append({src.marker, dst.marker});
  }
  /* A display tag travels with the row: a duplicated group has to read like the one it came from,
   * the way a duplicated collection keeps its color. */
  dst.color_tag = src.color_tag;
  /* The mesh/UV-tiles choice travels too; the per-object records do not -- they are keyed by the
   * old marker, so the copy starts with no exclusions and the flag stays clear. */
  dst.object_mask_type = src.object_mask_type;
  /* Which channel of its source a mask correction reads is part of its state, not of its kind. */
  dst.mask_source_channels = src.mask_source_channels;
  memcpy(dst.channel_settings, src.channel_settings, sizeof(dst.channel_settings));
  /* Keep the row's UV mapping (offset, scale, rotation, lock and wrap) with the copy. */
  dst.mapping = dna::shallow_copy(src.mapping);
  /* A Material row's narrowing travels with the copy, the same fields a duplicated correction
   * keeps: the duplicated source keeps the original's row markers, so the marker carried over
   * names the same row of the copy. */
  paint_layer_source_settings_copy(dst, src);
  paint_layer_material_duplicate(bmain, dst, src);
  paint_layer_curve_patch_duplicate(bmain, dst, src);
  paint_layer_text_decal_duplicate(dst, src);
  paint_layer_channels_duplicate(bmain, dst, src, options);
  paint_layer_effect_image_duplicate(dst, src);
  paint_layer_kind_tree_duplicate(dst, src);
  paint_layer_id_colors_duplicate(dst, src);
  paint_layer_properties_duplicate(dst, src);
  BKE_paint_layers_gradient_copy(dst, src);
  paint_layer_projection_duplicate(dst, src);
  if (src.ramp != nullptr) {
    dst.ramp = static_cast<MaterialPaintLayerRamp *>(MEM_dupalloc(src.ramp));
  }
  if (src.curves != nullptr) {
    dst.curves = static_cast<MaterialPaintLayerCurves *>(MEM_dupalloc(src.curves));
    BKE_curvemapping_copy_data(&dst.curves->curve_mapping, &src.curves->curve_mapping);
  }
  paint_layer_payload_copy(src, dst);

  /* The mask and the corrections go with their row, with maps of their own for the same reason as
   * the channel maps. */
  PaintLayerCopyOptions item_options = options;
  item_options.share_row_maps = false;
  const auto item_duplicate = [&](const MaterialPaintLayer &item,
                                  ListBaseT<MaterialPaintLayer> &r_list) {
    if (MaterialPaintLayer *copy = paint_layer_item_duplicate(
            bmain, ma, item, r_map, item_options))
    {
      BLI_addtail(&r_list, copy);
    }
  };
  for (const MaterialPaintLayer &item : src.mask_stack) {
    item_duplicate(item, dst.mask_stack);
  }
  for (const MaterialPaintLayer &effect : src.effects) {
    item_duplicate(effect, dst.effects);
  }

  if (BKE_paint_layers_is_folder(src)) {
    for (const MaterialPaintLayer &child : src.children) {
      MaterialPaintLayer *child_copy = paint_layer_alloc(ma, child.name);
      BLI_addtail(&dst.children, child_copy);
      /* A child is a row of the copied branch, so its own maps follow the options as they are. */
      paint_layer_branch_duplicate(bmain, ma, *child_copy, child, r_map, options);
    }
  }
}

MaterialPaintLayer *BKE_paint_layers_duplicate(Main &bmain,
                                               Material &ma,
                                               MaterialPaintLayer *layer)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return nullptr;
  }
  /* A correction is copied beside itself in its layer's list, with maps of its own. */
  MaterialPaintLayer *effect_owner = (layer != nullptr) ?
                                         BKE_paint_layers_correction_owner(ma, *layer) :
                                         nullptr;
  /* So is a mask correction, in its row's mask; the base mask is copied with its row only. */
  MaterialPaintLayer *item_owner = (layer != nullptr &&
                                    (layer->flag & MA_PAINT_LAYER_MASK_BASE) == 0) ?
                                       BKE_paint_layers_mask_item_owner(ma, *layer) :
                                       nullptr;
  if (effect_owner == nullptr && item_owner == nullptr && !paint_layer_in_stack(ma, layer)) {
    return nullptr;
  }

  MaterialPaintLayer *copy = paint_layer_alloc(ma, layer->name);
  copy->role = layer->role;
  if (effect_owner != nullptr) {
    BLI_insertlinkafter(&effect_owner->effects, layer, copy);
  }
  else if (item_owner != nullptr) {
    BLI_insertlinkafter(&item_owner->mask_stack, layer, copy);
  }
  else {
    PaintLayerList *owner = BKE_paint_layers_owner_list(ma, *layer);
    BLI_insertlinkafter(owner, layer, copy);
  }
  PaintLayerMarkerMap marker_map;
  /* A duplicate inside the same material shares the textures a row only reads (a Fill's assigned
   * maps); only painted maps get a copy of their own, as strokes would otherwise hit both rows. */
  PaintLayerCopyOptions copy_options;
  copy_options.image_policy = PaintLayerImageImportPolicy::Share;
  copy_options.share_assigned_maps = true;
  paint_layer_branch_duplicate(bmain, ma, *copy, *layer, &marker_map, copy_options);
  paint_layer_anchor_point_refs_remap(*copy, marker_map);

  /* The copy may have brought a Text Decal into a material that had none: the cached absence has
   * to be re-asked before the next refresh. */
  BKE_paint_layers_text_decal_invalidate(ma);
  /* A copied row can bring an object-sourced Curve Patch into a material that had none: the
   * cached absence has to be re-asked before the next refresh. */
  BKE_paint_layers_curve_patch_object_invalidate(ma);
  BKE_paint_layers_tag_edited(ma);
  return copy;
}

MaterialPaintLayer *BKE_paint_layers_copy_to_material(Main &bmain,
                                                      Material &ma,
                                                      const MaterialPaintLayer &src,
                                                      MaterialPaintLayer *anchor,
                                                      const PaintLayerPlace place,
                                                      const bool share_images)
{
  if (src.role != MA_PAINT_LAYER_ROLE_LAYER) {
    /* A mask item or a correction is copied beside its own row's list; there is no home for one
     * in another material until the row it belongs to has been copied first. */
    return nullptr;
  }
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return nullptr;
  }
  /* The same placement rules as #BKE_paint_layers_add: the anchor, when one is named, has to be a
   * row of the destination's stack. */
  BKE_paint_layers_channels_materialize(ma);
  if (anchor != nullptr && !paint_layer_anchor_valid(ma, anchor, place)) {
    return nullptr;
  }

  MaterialPaintLayer *copy = paint_layer_alloc(ma, src.name);
  copy->role = src.role;
  paint_layer_link(ma, copy, anchor, place);
  PaintLayerMarkerMap marker_map;
  PaintLayerCopyOptions copy_options;
  copy_options.share_row_maps = share_images;
  paint_layer_branch_duplicate(bmain, ma, *copy, src, &marker_map, copy_options);
  paint_layer_anchor_point_refs_remap(*copy, marker_map);
  /* A reader whose point stayed in the source material would show a permanent NotFound issue: the
   * reference is cleared, the way a copy pasted into a material that holds none of the points is. */
  paint_layer_anchor_point_foreign_ref_clear(ma, *copy);
  ma.paint_layers_flag |= MA_PAINT_LAYERED;
  BKE_paint_layers_tag_edited(ma);
  return copy;
}

/* -------------------------------------------------------------------- */
/** \name Importing rows from another material
 *
 * The copy helpers above are scoped to a material because every ordinary duplicate stays in the
 * material it was made in. A smart asset crosses that boundary: the rows come from the asset's
 * Material, while allocation, markers and anchor points belong to the target. The helpers are
 * reused as they are -- they already read the source and write the destination independently --
 * and the material-specific work (channel set, object masks, mask replacement) is done here.
 * \{ */

/** Every channel the branch of \a row takes part in, as a bitmask over #eMaterialPaintChannel. */
static uint32_t paint_layer_source_channel_mask(const MaterialPaintLayer &row)
{
  uint32_t mask = 0;
  for (const int i : IndexRange(row.channels_num)) {
    const int channel = row.channels[i].channel;
    if (channel >= 0 && channel < PAINT_MATERIAL_CHANNEL_NUM) {
      mask |= uint32_t(1) << channel;
    }
  }
  /* Corrections and children carry content records; mask items deliberately are not walked: their
   * Base Color record is the mask's own grey, kept whether or not Base Color is a content channel. */
  for (const MaterialPaintLayer &effect : row.effects) {
    mask |= paint_layer_source_channel_mask(effect);
  }
  for (const MaterialPaintLayer &child : row.children) {
    mask |= paint_layer_source_channel_mask(child);
  }
  return mask;
}

/** Whether any row of \a row's branch hides anything per object or per UV tile. */
static bool paint_layer_source_has_object_mask(const MaterialPaintLayer &row)
{
  if ((row.object_mask_flag & MA_PAINT_LAYER_OBJECT_MASK_ACTIVE) != 0) {
    return true;
  }
  for (const MaterialPaintLayer &item : row.mask_stack) {
    if (paint_layer_source_has_object_mask(item)) {
      return true;
    }
  }
  for (const MaterialPaintLayer &effect : row.effects) {
    if (paint_layer_source_has_object_mask(effect)) {
      return true;
    }
  }
  for (const MaterialPaintLayer &child : row.children) {
    if (paint_layer_source_has_object_mask(child)) {
      return true;
    }
  }
  return false;
}

/**
 * Drop the channel records of \a row's branch that \a dst's channel set does not take part in.
 * The maps lose this row's user, exactly as removing a record by hand does. Returns the number of
 * dropped records.
 */
static int paint_layer_prune_foreign_channels(Material &dst, MaterialPaintLayer &row)
{
  const uint32_t set = BKE_paint_layers_channel_set_mask_get(dst);
  int removed = 0;
  for (int i = row.channels_num - 1; i >= 0; i--) {
    const int channel = row.channels[i].channel;
    if (channel < 0 || channel >= PAINT_MATERIAL_CHANNEL_NUM) {
      BLI_assert_msg(false, "A channel record names a valid paint channel");
      continue;
    }
    if ((set & (uint32_t(1) << channel)) == 0 &&
        BKE_paint_layers_channel_remove(dst, &row, eMaterialPaintChannel(channel)))
    {
      removed++;
    }
  }
  /* Corrections and children carry their own records; mask items do not, their Base Color record
   * is the mask's coverage and is not a content channel the set can exclude. */
  for (MaterialPaintLayer &effect : row.effects) {
    removed += paint_layer_prune_foreign_channels(dst, effect);
  }
  for (MaterialPaintLayer &child : row.children) {
    removed += paint_layer_prune_foreign_channels(dst, child);
  }
  return removed;
}

bool BKE_paint_layers_import_rows(Main &bmain,
                                  Material &dst,
                                  Material &src,
                                  const Span<const MaterialPaintLayer *> rows,
                                  const PaintLayerImportParams &params,
                                  PaintLayerImportResult *r_result)
{
  if (!BKE_paint_layers_edit_guard(dst, nullptr)) {
    return false;
  }
  if (rows.is_empty()) {
    return false;
  }

  if (params.mode == PaintLayerImportMode::Mask) {
    if (rows.size() != 1) {
      return false;
    }
    const MaterialPaintLayer &source_row = *rows[0];
    if (source_row.mask_stack.first == nullptr || !paint_layer_in_stack(src, &source_row) ||
        params.anchor == nullptr || !paint_layer_in_stack(dst, params.anchor))
    {
      return false;
    }

    BKE_paint_layers_channels_materialize(dst);

    /* Duplicate first, replace second: a failure while copying must leave the target's mask
     * untouched. The staged items are unlinked, so they carry the destination's markers but
     * neither the target's mask nor its active item sees them until the list is spliced. */
    ListBaseT<MaterialPaintLayer> staged = {nullptr, nullptr};
    PaintLayerMarkerMap marker_map;
    Vector<MaterialPaintLayer *> staged_items;
    int stripped_maps = 0;
    int dropped_curve_patches = 0;
    int dropped_text_decals = 0;
    PaintLayerCopyOptions copy_options;
    copy_options.flags = params.flags;
    copy_options.r_dropped_curve_patches = &dropped_curve_patches;
    copy_options.r_dropped_text_decals = &dropped_text_decals;
    copy_options.image_policy = params.image_policy;
    copy_options.r_stripped_maps = &stripped_maps;
    copy_options.copy_assigned_maps = params.copy_assigned_maps;
    for (const MaterialPaintLayer &item : source_row.mask_stack) {
      MaterialPaintLayer *copy = paint_layer_item_duplicate(
          bmain, dst, item, &marker_map, copy_options);
      if (copy == nullptr) {
        continue;
      }
      BLI_addtail(&staged, copy);
      staged_items.append(copy);
    }
    if (staged_items.is_empty()) {
      return false;
    }

    if ((params.flags & PAINT_LAYER_IMPORT_APPEND_MASK) == 0) {
      BKE_paint_layers_mask_remove(dst, params.anchor);
    }
    /* A target that already has a mask keeps its own base; the imported items go over it. Without
     * one, the first imported item becomes the base, exactly as the first mask item added by hand
     * does. */
    const bool target_has_base = params.anchor->mask_stack.first != nullptr;
    bool first = true;
    for (MaterialPaintLayer *item : staged_items) {
      if (target_has_base) {
        item->flag &= ~MA_PAINT_LAYER_MASK_BASE;
      }
      else if (first) {
        item->flag |= MA_PAINT_LAYER_MASK_BASE;
      }
      else {
        item->flag &= ~MA_PAINT_LAYER_MASK_BASE;
      }
      first = false;
    }
    BLI_movelisttolist(&params.anchor->mask_stack, &staged);
    for (MaterialPaintLayer *item : staged_items) {
      paint_layer_anchor_point_refs_remap(*item, marker_map);
      paint_layer_anchor_point_foreign_ref_clear(dst, *item);
    }
    /* A smart asset's mask items carry the parameters it exposes: a label of their own next to the
     * values, which the import copied as locals. */
    BKE_paint_layers_asset_params_mark_imported(src, staged_items.as_span());

    dst.paint_layers_flag |= MA_PAINT_LAYERED;
    BKE_paint_layers_text_decal_invalidate(dst);
    BKE_paint_layers_curve_patch_object_invalidate(dst);
    BKE_paint_layers_tag_edited(dst);
    if (r_result != nullptr) {
      *r_result = {};
      r_result->first = params.anchor;
      r_result->rows = int(staged_items.size());
      r_result->dropped_curve_patches = dropped_curve_patches;
      r_result->dropped_text_decals = dropped_text_decals;
      r_result->stripped_maps = stripped_maps;
      r_result->imported_mask_items = staged_items;
    }
    return true;
  }

  /* Rows mode. Validate everything before touching the destination: the branch copy itself cannot
   * fail, so a refused row must not leave half an import behind. */
  if (params.anchor != nullptr) {
    if (!paint_layer_anchor_valid(dst, params.anchor, params.place)) {
      return false;
    }
  }
  else if (params.place != PaintLayerPlace::Above) {
    return false;
  }

  uint32_t source_channels = 0;
  bool dropped_object_masks = false;
  for (const MaterialPaintLayer *row : rows) {
    if (row == nullptr || !paint_layer_in_stack(src, row)) {
      return false;
    }
    source_channels |= paint_layer_source_channel_mask(*row);
    dropped_object_masks |= paint_layer_source_has_object_mask(*row);
  }

  /* Freeze the destination's set before the copied records can widen a derived one. A smart asset
   * brings its channels with it; an ordinary copy into a filtered stack keeps the filter and drops
   * the records it excludes. */
  if ((params.flags & PAINT_LAYER_IMPORT_ENABLE_SOURCE_CHANNELS) != 0 && source_channels != 0) {
    BKE_paint_layers_channel_set_mask_set(
        dst, BKE_paint_layers_channel_set_mask_get(dst) | source_channels);
  }
  BKE_paint_layers_channels_materialize(dst);

  PaintLayerPlace place = params.place;
  if (params.anchor != nullptr && params.fill_folder && place != PaintLayerPlace::Into &&
      BKE_paint_layers_is_folder(*params.anchor))
  {
    place = PaintLayerPlace::Into;
  }

  PaintLayerMarkerMap marker_map;
  Vector<MaterialPaintLayer *> inserted;
  int stripped_maps = 0;
  int dropped_curve_patches = 0;
  int dropped_text_decals = 0;
  PaintLayerCopyOptions copy_options;
  copy_options.flags = params.flags;
  copy_options.r_dropped_curve_patches = &dropped_curve_patches;
  copy_options.r_dropped_text_decals = &dropped_text_decals;
  copy_options.image_policy = params.image_policy;
  copy_options.r_stripped_maps = &stripped_maps;
  copy_options.copy_assigned_maps = params.copy_assigned_maps;
  MaterialPaintLayer *anchor = params.anchor;
  for (const MaterialPaintLayer *source_row : rows) {
    MaterialPaintLayer *copy = paint_layer_alloc(dst, source_row->name);
    copy->role = source_row->role;
    paint_layer_link(dst, copy, anchor, place);
    paint_layer_branch_duplicate(bmain, dst, *copy, *source_row, &marker_map, copy_options);
    inserted.append(copy);
    /* Above inserts each next row over the previous one; Below and Into keep the original anchor,
     * so the source order is preserved in all three cases. */
    if (anchor != nullptr && place == PaintLayerPlace::Above) {
      anchor = copy;
    }
  }

  int skipped_channels = 0;
  for (MaterialPaintLayer *copy : inserted) {
    paint_layer_anchor_point_refs_remap(*copy, marker_map);
    paint_layer_anchor_point_foreign_ref_clear(dst, *copy);
    if ((params.flags & PAINT_LAYER_IMPORT_ENABLE_SOURCE_CHANNELS) == 0) {
      skipped_channels += paint_layer_prune_foreign_channels(dst, *copy);
    }
  }
  /* A smart asset's rows carry the parameters it exposes: a label of their own next to the values,
   * which the import copied as locals. */
  BKE_paint_layers_asset_params_mark_imported(src, inserted.as_span());

  dst.paint_layers_flag |= MA_PAINT_LAYERED;
  BKE_paint_layers_text_decal_invalidate(dst);
  BKE_paint_layers_curve_patch_object_invalidate(dst);
  BKE_paint_layers_tag_edited(dst);
  if (r_result != nullptr) {
    *r_result = {};
    r_result->first = inserted.is_empty() ? nullptr : inserted[0];
    r_result->rows = int(inserted.size());
    r_result->skipped_channels = skipped_channels;
    r_result->dropped_object_masks = dropped_object_masks;
    r_result->dropped_curve_patches = dropped_curve_patches;
    r_result->dropped_text_decals = dropped_text_decals;
    r_result->stripped_maps = stripped_maps;
    r_result->imported = inserted;
  }
  return true;
}

/** \} */

}  // namespace blender
