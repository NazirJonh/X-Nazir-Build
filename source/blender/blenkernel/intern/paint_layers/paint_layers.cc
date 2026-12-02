/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * See #BKE_paint_layers.hh: the description of a layered material -- adding, removing and looking
 * rows up by marker. Nothing here reads or writes a node tree; every mutation only marks the
 * material stale.
 */

#include "BKE_paint_layers.hh"
/* The definition-member predicate that guards the writes a Smart Filter definition refuses. */
#include "BKE_paint_layers_asset.hh"
/* The Frozen predicate and edit guard every description mutation consults. */
#include "BKE_paint_layers_frozen.hh"
#include "BKE_paint_layers_composite.hh"
#include "BKE_paint_layers_curve_patch_object.hh"
#include "BKE_paint_layers_generate.hh"
#include "BKE_paint_layers_generator.hh"
#include "BKE_paint_layers_gradient.hh"
#include "BKE_paint_layers_node_group.hh"
#include "BKE_paint_layers_source_graph.hh"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#include "paint_layers_intern.hh"
#include "paint_layers_kind.hh"

#include "MEM_guardedalloc.h"

#include "BKE_brush.hh"
#include "BKE_global.hh"
#include "BKE_idprop.hh"
#include "BKE_image.hh"
#include "BKE_lib_id.hh"
#include "BKE_library.hh"
#include "BKE_main.hh"
#include "BKE_material.hh"
#include "BKE_node.hh"
#include "BKE_paint.hh"
#include "BKE_paint_blend.hh"
#include "BKE_paint_material_composite.hh"
#include "BKE_paint_vector.hh"
#include "BKE_report.hh"

#include "IMB_colormanagement.hh"
#include "IMB_imbuf.hh"
#include "IMB_imbuf_types.hh"

#include "BLI_function_ref.hh"
#include "BLI_index_range.hh"
#include "BLI_listbase.h"
#include "BLI_math_base.h"
#include "BLI_math_vector.h"
#include "BLI_path_utils.hh"
#include "BLI_set.hh"
#include "BLI_string.h"
#include "BLI_utildefines.h"
#include "BLI_uuid.h"
#include "BLI_vector.hh"

#include "BLT_translation.hh"

#include "DEG_depsgraph.hh"
#include "DEG_depsgraph_build.hh"

#include "DNA_ID.h"
#include "DNA_brush_types.h"
#include "DNA_image_types.h"
#include "DNA_material_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"
#include "DNA_texture_types.h"
#include "DNA_userdef_types.h"
#include "DNA_uuid_types.h"

namespace blender {

void BKE_paint_layers_tag_edited(Material &ma)
{
  /* Frozen is a snapshot: the live tree is not evaluated, so nothing is stale and tagging would
   * repoint the instance away from the frozen tree. A freeze job in flight also owns the stack: its
   * pixels are being read from the current tree, and a tag would rebuild it underneath. Edits are
   * refused earlier by #BKE_paint_layers_edit_guard; graph heal and file load reach this path
   * legitimately, so this is a no-op rather than an assert. */
  if (BKE_paint_layers_is_frozen(ma) || BKE_paint_layers_is_freezing(ma)) {
    return;
  }
  /* The narrowed-row content hash memo reads the stack DNA this edit changes, and no signal covers
   * that: dropping it here makes the invalidation the edit's business, not every caller's. Cheap
   * when the memo is empty (#clear_and_shrink on a cleared map). */
  BKE_paint_layers_source_row_hash_memo_drop();
  /* An edit is a reason to try a cancelled heavy bake again. */
  ma.paint_layers_flag &= ~MA_PAINT_LAYERS_BAKE_CANCELLED;
  /* Whatever the edit was, it is not covered by the value path: the shape may have moved. */
  ma.paint_layers_flag &= ~(MA_PAINT_LAYERS_VALUES_ONLY | MA_PAINT_LAYERS_RAMP_ONLY);
  ma.paint_layers_flag |= MA_PAINT_LAYERS_REGEN;
  DEG_id_tag_update(&ma.id, ID_RECALC_SHADING);
}

void BKE_paint_layers_tag_value_edited(Material &ma)
{
  /* Frozen is a snapshot: values are not re-synced into the live tree, which is not evaluated, and
   * the snapshot must not be invalidated by a tag. A freeze job in flight reads the current values,
   * so a tag would race it. Edits are refused earlier by #BKE_paint_layers_edit_guard; this mirrors
   * #BKE_paint_layers_tag_edited. */
  if (BKE_paint_layers_is_frozen(ma) || BKE_paint_layers_is_freezing(ma)) {
    return;
  }
  /* Values take part in the bake hash the memo folds, so a value edit invalidates it too. */
  BKE_paint_layers_source_row_hash_memo_drop();
  /* A value can be baked into a row's cache (the hash covers opacity and fill), and this path does
   * not rebuild the tree, so the planner has to be asked for a re-bake as well. */
  ma.paint_layers_flag &= ~MA_PAINT_LAYERS_BAKE_CANCELLED;
  ma.paint_layers_flag |= MA_PAINT_LAYERS_BAKE_STALE;
  /* A value edit changes no socket set: every row's inputs already exist, so the generated tree
   * keeps its nodes and only its values are re-synced. Never MA_PAINT_LAYERS_REGEN; SYNC_TO_EVAL so
   * the evaluated copy the shader reads is refreshed. If the tree does not match the description's
   * values (it was hand-edited), fall back to a full regeneration rather than leaving a stale one. */
  DEG_id_tag_update(&ma.id, ID_RECALC_SHADING | ID_RECALC_SYNC_TO_EVAL);
  if (BKE_paint_layers_values_sync(ma) && !BKE_paint_layers_tree_shape_moved(ma)) {
    BKE_paint_layers_values_tag_trees(ma);
    /* No socket set changed: the evaluated material can keep its build and re-read the values.
     * Not when a regeneration or blend sync is already pending: that edit moves the shader and
     * has to win. */
    if ((ma.paint_layers_flag & (MA_PAINT_LAYERS_REGEN | MA_PAINT_LAYERS_BLEND_SYNC)) == 0) {
      ma.paint_layers_flag |= MA_PAINT_LAYERS_VALUES_ONLY;
    }
  }
  else {
    ma.paint_layers_flag &= ~MA_PAINT_LAYERS_VALUES_ONLY;
    ma.paint_layers_flag |= MA_PAINT_LAYERS_REGEN;
  }
}

/**
 * A blend edit that changes no graph shape: the generated Mix nodes take the new `blend_type` in
 * place. Never MA_PAINT_LAYERS_REGEN -- the regeneration point syncs the nodes
 * (#paint_layers_blend_sync) and falls back to a rebuild only when the tree no longer matches the
 * description. A parent folder's bake holds its children's blends, so the bake planner is asked to
 * check as well; a row's own cache normally does not depend on its own blend, but an Inherit Height
 * step does, and a caller that sees its effective mode change takes the regeneration path. */
static void paint_layers_tag_blend_edited(Material &ma)
{
  ma.paint_layers_flag &= ~MA_PAINT_LAYERS_BAKE_CANCELLED;
  /* A blend mode is a node property: the shader source changes, only a rebuild applies it. */
  ma.paint_layers_flag &= ~(MA_PAINT_LAYERS_VALUES_ONLY | MA_PAINT_LAYERS_RAMP_ONLY);
  ma.paint_layers_flag |= MA_PAINT_LAYERS_BLEND_SYNC | MA_PAINT_LAYERS_BAKE_STALE;
  DEG_id_tag_update(&ma.id, ID_RECALC_SHADING | ID_RECALC_SYNC_TO_EVAL);
}

bool BKE_paint_layers_is_layered(const Material &ma)
{
  return (ma.paint_layers_flag & MA_PAINT_LAYERED) != 0;
}

bool BKE_paint_layers_is_folder(const MaterialPaintLayer &layer)
{
  return layer.source == MA_PAINT_LAYER_SOURCE_STACK;
}

bool BKE_paint_layers_has_children(const MaterialPaintLayer &layer)
{
  return BKE_paint_layers_is_folder(layer) && !BLI_listbase_is_empty(&layer.children);
}

bool BKE_paint_layers_folder_is_pass_through(const MaterialPaintLayer &folder)
{
  if (!BKE_paint_layers_is_folder(folder)) {
    return false;
  }
  /* A mask folds a per-pixel factor into the folder's own row; an inlined folder has no row. The
   * list is read directly because emptiness is the question: a disabled mask item still has to flip
   * the mode, so toggling its visibility later stays a value edit. */
  if (!BLI_listbase_is_empty(&folder.mask_stack)) {
    return false;
  }
  /* A content correction edits the folder's isolated result: an inlined folder has no result of
   * its own to lay it over. Read directly, like the mask, so hiding a correction keeps the mode. */
  if (!BLI_listbase_is_empty(&folder.effects)) {
    return false;
  }
  /* An object mask multiplies the folder's own row factor; an inlined folder has no row, so the
   * mask would silently hide nothing. The flag is sticky, so toggling visibility stays a value
   * edit. */
  if ((folder.object_mask_flag & MA_PAINT_LAYER_OBJECT_MASK_ACTIVE) != 0) {
    return false;
  }
  /* The isolated folder computes `over(below, P/a, a)`; laying the children one after another is
   * the same only for the Mix blend at full weight. Opacity below one breaks it for two or more
   * children, because scaling the whole isolated result is not scaling each child's own factor.
   * The raw opacity is read on purpose: the enabled flag must not change the mode. */
  if (folder.opacity != 1.0f) {
    return false;
  }
  /* A channel's own blend or opacity recombines or scales the isolated result of that channel for
   * the same reason. Read directly, not through the enabled flag, so hiding a row keeps the mode. */
  for (int channel = 0; channel < PAINT_MATERIAL_CHANNEL_NUM; channel++) {
    if (BKE_paint_layers_channel_blend_effective(folder, channel) != MA_PAINT_LAYER_BLEND_MIX ||
        folder.channel_settings[channel].opacity != 1.0f)
    {
      return false;
    }
  }
  /* A Height blend of its own works on the distance from the neutral level, so even its Mix is
   * another operation than the colour Mix the inline lays: the folder needs its own row. The
   * effective mode covers Inherit over Add, Subtract and the colour blends that read as Mix. */
  if (BKE_paint_layers_channel_height_blend_effective(
          folder, PAINT_MATERIAL_CHANNEL_HEIGHT) != MA_PAINT_LAYER_HEIGHT_BLEND_INHERIT)
  {
    return false;
  }
  return true;
}

/**
 * The list of \a list's subtree that directly holds \a layer: \a list itself or the children of a
 * folder under it, at any depth. Only a folder's children are read -- a leaf row that somehow
 * carries some is not walked, the way no other reader walks it.
 */
static const PaintLayerList *paint_layer_owner_list_find(const PaintLayerList &list,
                                                         const MaterialPaintLayer *layer)
{
  for (const MaterialPaintLayer &row : list) {
    if (&row == layer) {
      return &list;
    }
    if (BKE_paint_layers_is_folder(row)) {
      if (const PaintLayerList *found = paint_layer_owner_list_find(row.children, layer)) {
        return found;
      }
    }
  }
  return nullptr;
}

ListBaseT<MaterialPaintLayer> *BKE_paint_layers_owner_list(Material &ma,
                                                           const MaterialPaintLayer &layer)
{
  return const_cast<PaintLayerList *>(paint_layer_owner_list_find(ma.paint_layers, &layer));
}

const ListBaseT<MaterialPaintLayer> *BKE_paint_layers_owner_list(
    const Material &ma, const MaterialPaintLayer &layer)
{
  return paint_layer_owner_list_find(ma.paint_layers, &layer);
}

bool paint_layer_in_stack(const Material &ma, const MaterialPaintLayer *layer)
{
  return layer != nullptr && paint_layer_owner_list_find(ma.paint_layers, layer) != nullptr;
}

static bool paint_layers_foreach_list(
    const PaintLayerList &list,
    const MaterialPaintLayer *parent,
    FunctionRef<bool(const MaterialPaintLayer &, const MaterialPaintLayer *)> fn)
{
  for (const MaterialPaintLayer &layer : list) {
    if (!fn(layer, parent)) {
      return false;
    }
    if (BKE_paint_layers_is_folder(layer) &&
        !paint_layers_foreach_list(layer.children, &layer, fn))
    {
      return false;
    }
  }
  return true;
}

void BKE_paint_layers_foreach(
    const Material &ma,
    FunctionRef<bool(const MaterialPaintLayer &layer, const MaterialPaintLayer *parent)> fn)
{
  paint_layers_foreach_list(ma.paint_layers, nullptr, fn);
}

void BKE_paint_layers_foreach(
    Material &ma, FunctionRef<bool(MaterialPaintLayer &layer, MaterialPaintLayer *parent)> fn)
{
  paint_layers_foreach_list(
      ma.paint_layers,
      nullptr,
      [&](const MaterialPaintLayer &layer, const MaterialPaintLayer *parent) -> bool {
        return fn(const_cast<MaterialPaintLayer &>(layer),
                  const_cast<MaterialPaintLayer *>(parent));
      });
}

void BKE_paint_layers_foreach_source_row(const Material &ma,
                                         FunctionRef<bool(const MaterialPaintLayer &row)> fn)
{
  BKE_paint_layers_foreach(
      ma, [&](const MaterialPaintLayer &layer, const MaterialPaintLayer * /*parent*/) -> bool {
        if (paint_layer_kind_has_flag(layer, PAINT_LAYER_KIND_READS_SOURCE) && !fn(layer)) {
          return false;
        }
        for (const MaterialPaintLayer &effect : layer.effects) {
          if (paint_layer_kind_has_flag(effect, PAINT_LAYER_KIND_READS_SOURCE) && !fn(effect)) {
            return false;
          }
        }
        for (const MaterialPaintLayer &item : layer.mask_stack) {
          if (paint_layer_kind_has_flag(item, PAINT_LAYER_KIND_READS_SOURCE) && !fn(item)) {
            return false;
          }
        }
        return true;
      });
}

void BKE_paint_layers_foreach_source_row(Material &ma,
                                         FunctionRef<bool(MaterialPaintLayer &row)> fn)
{
  BKE_paint_layers_foreach_source_row(static_cast<const Material &>(ma),
                                      [&](const MaterialPaintLayer &row) -> bool {
                                        return fn(const_cast<MaterialPaintLayer &>(row));
                                      });
}

/**
 * The const read behind #BKE_paint_layers_parent: only walks the stack, so a lookup can answer from
 * a const material. The mutable overload aliases the answer back.
 */
static const MaterialPaintLayer *paint_layers_parent_read(const Material &ma,
                                                          const MaterialPaintLayer &layer)
{
  const MaterialPaintLayer *parent = nullptr;
  BKE_paint_layers_foreach(
      ma, [&](const MaterialPaintLayer &row, const MaterialPaintLayer *row_parent) -> bool {
        if (&row == &layer) {
          parent = row_parent;
          return false;
        }
        return true;
      });
  return parent;
}

bool BKE_paint_layers_any_row_enabled(const Material &ma)
{
  bool any = false;
  BKE_paint_layers_foreach(
      ma,
      [&](const MaterialPaintLayer &layer, const MaterialPaintLayer *parent) -> bool {
        /* A row only takes part when it is enabled and visible in its own right and every folder
         * above it is too: a disabled folder, or one at opacity zero, hides what it holds. */
        if ((layer.flag & MA_PAINT_LAYER_ENABLED) == 0 || layer.opacity <= 0.0f ||
            BKE_paint_layers_is_folder(layer))
        {
          return true;
        }
        for (const MaterialPaintLayer *up = parent; up != nullptr;
             up = paint_layers_parent_read(ma, *up))
        {
          if ((up->flag & MA_PAINT_LAYER_ENABLED) == 0 || up->opacity <= 0.0f) {
            return true;
          }
        }
        any = true;
        return false;
      });
  return any;
}

/**
 * The const read behind the owner lookups: the stack row whose corrections (\a row with
 * #MA_PAINT_LAYER_ROLE_EFFECT) or mask items (#MA_PAINT_LAYER_ROLE_MASK_ITEM) hold \a row. Any
 * other role is a row of the stack itself and has no owner. The mutable overloads alias the answer
 * back.
 */
static const MaterialPaintLayer *paint_layers_content_owner_read(const Material &ma,
                                                                 const MaterialPaintLayer &row)
{
  if (row.role != MA_PAINT_LAYER_ROLE_EFFECT && row.role != MA_PAINT_LAYER_ROLE_MASK_ITEM) {
    return nullptr;
  }
  const bool is_effect = row.role == MA_PAINT_LAYER_ROLE_EFFECT;
  const MaterialPaintLayer *owner = nullptr;
  BKE_paint_layers_foreach(
      ma, [&](const MaterialPaintLayer &candidate, const MaterialPaintLayer * /*parent*/) -> bool {
        const ListBase *content = is_effect ? &candidate.effects : &candidate.mask_stack;
        if (BLI_findindex(content, &row) != -1) {
          owner = &candidate;
        }
        return owner == nullptr;
      });
  return owner;
}

MaterialPaintLayer *BKE_paint_layers_parent(Material &ma, const MaterialPaintLayer &layer)
{
  /* The read answers a row of this same mutable stack, so aliasing it back is safe. */
  return const_cast<MaterialPaintLayer *>(paint_layers_parent_read(ma, layer));
}

bool BKE_paint_layers_subtree_contains(const MaterialPaintLayer &root, const bUUID &marker)
{
  if (BLI_uuid_equal(root.marker, marker)) {
    return true;
  }
  for (const MaterialPaintLayer &effect : root.effects) {
    if (BLI_uuid_equal(effect.marker, marker)) {
      return true;
    }
  }
  for (const MaterialPaintLayer &item : root.mask_stack) {
    if (BLI_uuid_equal(item.marker, marker)) {
      return true;
    }
  }
  if (BKE_paint_layers_is_folder(root)) {
    for (const MaterialPaintLayer &child : root.children) {
      if (BKE_paint_layers_subtree_contains(child, marker)) {
        return true;
      }
    }
  }
  return false;
}

/**
 * Whether \a layer is a row of \a ma's stack, an item of one row's mask stack or one of its content
 * corrections: the rows the channel, enabled and opacity edits may touch. Structural edits (move,
 * duplicate, source) stay on #paint_layer_in_stack.
 */
bool paint_layer_owned(const Material &ma, const MaterialPaintLayer *layer)
{
  if (layer == nullptr) {
    return false;
  }
  bool owned = false;
  BKE_paint_layers_foreach(
      ma, [&](const MaterialPaintLayer &row, const MaterialPaintLayer * /*parent*/) -> bool {
        owned = &row == layer || BLI_findindex(&row.mask_stack, layer) != -1 ||
                BLI_findindex(&row.effects, layer) != -1;
        return !owned;
      });
  return owned;
}

const MaterialPaintLayer *BKE_paint_layers_correction_owner(const Material &ma,
                                                            const MaterialPaintLayer &effect)
{
  /* Only an effect has a correction owner: a mask item shares the read but not the answer. */
  if (effect.role != MA_PAINT_LAYER_ROLE_EFFECT) {
    return nullptr;
  }
  return paint_layers_content_owner_read(ma, effect);
}

MaterialPaintLayer *BKE_paint_layers_correction_owner(Material &ma, const MaterialPaintLayer &effect)
{
  /* The read answers a row of this same mutable stack, so aliasing it back is safe. */
  return const_cast<MaterialPaintLayer *>(
      BKE_paint_layers_correction_owner(static_cast<const Material &>(ma), effect));
}

/** Whether \a layer is a row of \a ma's stack or one of a row's content corrections. */
static bool paint_layer_in_stack_or_effect(Material &ma, const MaterialPaintLayer *layer)
{
  /* A mask correction is an item of its row's mask like a correction is of its effects: the rename,
   * blend and colour setters treat the three alike. */
  return paint_layer_owned(ma, layer);
}

/**
 * The record of \a channel when \a layer is owned by \a ma (see #paint_layer_owned) and carries
 * one, otherwise null. Every channel edit starts with this, so a foreign row and a missing record
 * are refused alike.
 */
static MaterialPaintLayerChannel *paint_layer_channel_in_stack(const Material &ma,
                                                               MaterialPaintLayer *layer,
                                                               const eMaterialPaintChannel channel)
{
  if (!paint_layer_owned(ma, layer)) {
    return nullptr;
  }
  return paint_layer_channel_find(*layer, channel);
}

/**
 * Whether \a anchor can take a row by \a place: it is a row of \a ma's stack, and Into names a
 * folder. Nothing here promotes a plain row to a folder -- its maps would be ignored and the
 * painted result would silently disappear -- so a UI that drops "into" a plain row groups instead.
 */
bool paint_layer_anchor_valid(const Material &ma,
                              const MaterialPaintLayer *anchor,
                              const PaintLayerPlace place)
{
  if (!paint_layer_in_stack(ma, anchor)) {
    return false;
  }
  return place != PaintLayerPlace::Into || BKE_paint_layers_is_folder(*anchor);
}

/**
 * Link the unlinked or detached \a layer into \a ma's stack: appended on top for a null \a anchor,
 * otherwise next to \a anchor by \a place, or inside it for Into. \a anchor must already be
 * validated (#paint_layer_anchor_valid).
 */
void paint_layer_link(Material &ma,
                      MaterialPaintLayer *layer,
                      MaterialPaintLayer *anchor,
                      const PaintLayerPlace place)
{
  if (anchor == nullptr) {
    BLI_addtail(&ma.paint_layers, layer);
    return;
  }
  if (place == PaintLayerPlace::Into) {
    BLI_addtail(&anchor->children, layer);
    return;
  }
  PaintLayerList *owner = BKE_paint_layers_owner_list(ma, *anchor);
  if (place == PaintLayerPlace::Above) {
    BLI_insertlinkafter(owner, anchor, layer);
  }
  else {
    BLI_insertlinkbefore(owner, anchor, layer);
  }
}

/** A fresh marker no row of \a ma's stack, nor any item of a row's mask, carries yet. */
static bUUID paint_layer_unique_marker(const Material &ma)
{
  bUUID marker;
  bool in_use;
  do {
    marker = BLI_uuid_generate_random();
    in_use = false;
    BKE_paint_layers_foreach(
        ma, [&](const MaterialPaintLayer &layer, const MaterialPaintLayer * /*parent*/) -> bool {
          in_use = BLI_uuid_equal(layer.marker, marker);
          for (const MaterialPaintLayer &item : layer.mask_stack) {
            in_use |= BLI_uuid_equal(item.marker, marker);
          }
          for (const MaterialPaintLayer &effect : layer.effects) {
            in_use |= BLI_uuid_equal(effect.marker, marker);
          }
          return !in_use;
        });
  } while (in_use);
  return marker;
}

/**
 * A detached row with the usual defaults and a marker unique within \a ma. It is not linked yet:
 * #BKE_paint_layers_add links it into the stack.
 */
MaterialPaintLayer *paint_layer_alloc(const Material &ma, const char *name)
{
  MaterialPaintLayer *layer = MEM_new<MaterialPaintLayer>(__func__);
  layer->flag = MA_PAINT_LAYER_ENABLED;
  layer->opacity = 1.0f;
  /* NOTE: The zeroed `mapping.flag` reads as enabled: #MA_PAINT_LAYER_MAPPING_DISABLED is clear, so
   * the Mapping panel and gizmo are there before the first texture is slotted. A row that owns no
   * map keeps the switch inert until it has one (#BKE_paint_layers_mapping_available). */
  STRNCPY(layer->name, name != nullptr ? name : "");
  layer->marker = paint_layer_unique_marker(ma);
  return layer;
}

MaterialPaintLayer *BKE_paint_layers_add(Material &ma,
                                         const char *name,
                                         MaterialPaintLayer *anchor,
                                         const PaintLayerPlace place)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return nullptr;
  }
  /* The material's channel set is derived while the field is zero; freeze it before the new row
   * is linked, so the per-channel filter reads the stored mask instead of recomputing the union.
   * A no-op once anything has materialized it. */
  BKE_paint_layers_channels_materialize(ma);

  /* Every place validates its anchor: a row may never be linked under a foreign material. */
  if (anchor != nullptr && !paint_layer_anchor_valid(ma, anchor, place)) {
    return nullptr;
  }

  MaterialPaintLayer *layer = paint_layer_alloc(ma, name);
  paint_layer_link(ma, layer, anchor, place);

  ma.paint_layers_flag |= MA_PAINT_LAYERED;
  BKE_paint_layers_tag_edited(ma);
  return layer;
}

MaterialPaintLayer *BKE_paint_layers_anchor_point_add(Material &ma,
                                                      MaterialPaintLayer *owner,
                                                      const PaintLayerAnchorPointList list,
                                                      MaterialPaintLayer *insert_after,
                                                      const bool reader,
                                                      const char *name,
                                                      const bUUID &source)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return nullptr;
  }
  if (list != PaintLayerAnchorPointList::Row && !paint_layer_in_stack(ma, owner)) {
    return nullptr;
  }
  if (list == PaintLayerAnchorPointList::Row) {
    /* A marker only exists inside the effects or mask of a row; a stack row is always a reader. */
    if (!reader) {
      return nullptr;
    }
    MaterialPaintLayer *row = BKE_paint_layers_add(
        ma, name, insert_after, PaintLayerPlace::Above);
    if (row == nullptr) {
      return nullptr;
    }
    row->source = MA_PAINT_LAYER_SOURCE_ANCHOR_POINT;
    row->kind_subtype = MA_PAINT_LAYER_ANCHOR_POINT_READER;
    row->anchor_point_source = source;
    BKE_paint_layers_default_channels_apply(ma, *row);
    BKE_paint_layers_tag_edited(ma);
    return row;
  }

  ListBaseT<MaterialPaintLayer> *target = (list == PaintLayerAnchorPointList::Effects) ?
                                              &owner->effects :
                                              &owner->mask_stack;
  if (insert_after != nullptr && BLI_findindex(target, insert_after) == -1) {
    /* The caller named an item that is not in the list this point lands in (a stale UI row, or
     * an item of another row). Appending is the useful meaning: the Add must not fail because a
     * position went stale while the description was edited. */
    insert_after = nullptr;
  }
  MaterialPaintLayer *item = paint_layer_alloc(ma, name);
  item->role = (list == PaintLayerAnchorPointList::Effects) ? MA_PAINT_LAYER_ROLE_EFFECT :
                                                              MA_PAINT_LAYER_ROLE_MASK_ITEM;
  item->source = MA_PAINT_LAYER_SOURCE_ANCHOR_POINT;
  item->kind_subtype = reader ? MA_PAINT_LAYER_ANCHOR_POINT_READER :
                                MA_PAINT_LAYER_ANCHOR_POINT_MARKER;
  if (reader) {
    item->anchor_point_source = source;
  }
  if (insert_after != nullptr) {
    BLI_insertlinkafter(target, insert_after, item);
  }
  else {
    BLI_addtail(target, item);
  }
  if (reader) {
    /* The records are the reader's channel switches: it lays a channel only while it has a live
     * one, and a channel it does not lay costs nothing to evaluate. They are added once the row
     * is part of the material, which the record edit checks. */
    BKE_paint_layers_default_channels_apply(ma, *item);
  }
  BKE_paint_layers_tag_edited(ma);
  return item;
}

MaterialPaintLayer *BKE_paint_layers_normal_to_mask_add(Material &ma,
                                                        MaterialPaintLayer *target_row,
                                                        MaterialPaintLayer *source_row)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return nullptr;
  }
  if (target_row == nullptr || source_row == nullptr || !paint_layer_in_stack(ma, target_row) ||
      !paint_layer_in_stack(ma, source_row))
  {
    return nullptr;
  }
  if (!paint_layer_row_participates(ma, *source_row, PAINT_MATERIAL_CHANNEL_NORMAL)) {
    /* The kernel converts a tangent normal; a source with no Normal lays a slice with nothing to
     * convert, and the item would be born laying nothing. */
    return nullptr;
  }
  /* Whether the base mask below is this add's own: only one made here is rolled back. */
  bool base_added = false;
  if (BKE_paint_layers_mask_base(*target_row) == nullptr) {
    /* A filter item hangs over a base mask; a white one changes no pixel until the item's grey
     * lands over it. */
    if (BKE_paint_layers_mask_add(ma, target_row, 1.0f) == nullptr) {
      return nullptr;
    }
    /* This add made the base: a step after it failing takes the base back with it, so a failed
     * wire leaves the stacks exactly as it found them. A base the row already had is the user's
     * and is never touched by the rollback. */
    base_added = true;
  }
  /* The reader's rank must sit after the point's: a mask item of \a target_row is always built
   * after \a source_row's effects (the build order walks children, then a row, then its effects,
   * then its mask), so the reference never reads forward. */
  MaterialPaintLayer *marker = BKE_paint_layers_anchor_point_add(ma,
                                                                 source_row,
                                                                 PaintLayerAnchorPointList::Effects,
                                                                 nullptr,
                                                                 /*reader=*/false,
                                                                 "Normal to Mask Point",
                                                                 BLI_uuid_nil());
  if (marker == nullptr) {
    if (base_added) {
      BKE_paint_layers_mask_remove(ma, target_row);
    }
    return nullptr;
  }
  MaterialPaintLayer *item = BKE_paint_layers_mask_filter_add(
      ma, target_row, MA_PAINT_LAYER_FILTER_NORMAL_TO_MASK, "Normal to Mask");
  if (item == nullptr) {
    BKE_paint_layers_correction_remove(ma, marker);
    if (base_added) {
      BKE_paint_layers_mask_remove(ma, target_row);
    }
    return nullptr;
  }
  if (!BKE_paint_layers_anchor_point_source_set(ma, item, marker->marker)) {
    /* The rollback runs newest first, each removal releasing what it owns: the item, then the
     * point it cannot name, then the base mask this add made. */
    BKE_paint_layers_mask_item_remove(ma, item);
    BKE_paint_layers_correction_remove(ma, marker);
    if (base_added) {
      BKE_paint_layers_mask_remove(ma, target_row);
    }
    return nullptr;
  }
  return item;
}

void BKE_paint_layers_anchor_point_row_sources(const Material &ma,
                                               const MaterialPaintLayer &reader,
                                               Vector<const MaterialPaintLayer *> &r_rows)
{
  /* Only a kind that reads one channel of the whole row (a Normal to Mask) takes a row, and only
   * as a mask item: a correction reads the row it hangs on. */
  if (!BKE_paint_layers_anchor_point_takes_row(reader)) {
    return;
  }
  const MaterialPaintLayer *owner = BKE_paint_layers_mask_item_owner(ma, reader);
  if (owner == nullptr) {
    return;
  }
  const int reads = paint_layer_effect_reads_channel(reader);
  /* The stack's own order is the build order, so a row listed before the owner is built before
   * the reader and the point at the end of its effects never reads forward. */
  BKE_paint_layers_foreach(
      ma, [&](const MaterialPaintLayer &row, const MaterialPaintLayer * /*parent*/) -> bool {
        /* A Fill takes part in the channel with its flat value whatever it holds, so a row can be
         * listed with no normal map in it. */
        if (row.role == MA_PAINT_LAYER_ROLE_LAYER && !BKE_paint_layers_is_folder(row) &&
            paint_layer_row_participates(ma, row, reads))
        {
          r_rows.append(&row);
        }
        /* The owner is listed and ends the walk: its own effects are built before its mask, so
         * a mask reading the layer it sits on (a Fill with a Normal texture and a mask over it) is
         * the usual use, while a layer after it would be read forward. */
        return &row != owner;
      });
}

bool BKE_paint_layers_anchor_point_takes_row(const MaterialPaintLayer &reader)
{
  return paint_layer_effect_reads_channel(reader) >= 0 && reader.role == MA_PAINT_LAYER_ROLE_MASK_ITEM;
}

bool BKE_paint_layers_anchor_point_row_mode_get(const MaterialPaintLayer &reader)
{
  return BKE_paint_layers_anchor_point_takes_row(reader) &&
         (reader.flag & MA_PAINT_LAYER_ANCHOR_SOURCE_ROW) != 0;
}

void BKE_paint_layers_anchor_point_row_mode_set(Material &ma,
                                                MaterialPaintLayer &reader,
                                                const bool row_mode)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return;
  }
  if (!BKE_paint_layers_anchor_point_takes_row(reader) ||
      BKE_paint_layers_anchor_point_row_mode_get(reader) == row_mode)
  {
    return;
  }
  /* The two modes list different sources, so the one kept would name something the new list does
   * not offer: the pick starts over, as the empty source the reader had when it was added. */
  BKE_paint_layers_anchor_point_source_set(ma, &reader, BLI_uuid_nil());
  SET_FLAG_FROM_TEST(reader.flag, row_mode, MA_PAINT_LAYER_ANCHOR_SOURCE_ROW);
  BKE_paint_layers_tag_edited(ma);
}

bool BKE_paint_layers_anchor_point_source_set_row(Material &ma,
                                                  MaterialPaintLayer *reader,
                                                  MaterialPaintLayer *source_row)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (reader == nullptr || source_row == nullptr) {
    return false;
  }
  /* The reader is a mask item, which is no row of the stack: it is owned by the material when its
   * marker finds it, as #BKE_paint_layers_anchor_point_source_set asks. */
  if (BKE_paint_layers_find(ma, reader->marker) != reader || !paint_layer_in_stack(ma, source_row) ||
      source_row->role != MA_PAINT_LAYER_ROLE_LAYER)
  {
    return false;
  }
  /* The whole result of a row is what an Anchor Point at the end of its effects publishes, so the
   * mode needs no reference kind of its own: the point the row already ends with is reused (it
   * may be the user's own), and one is added only when the row ends with something else. */
  MaterialPaintLayer *marker = nullptr;
  bool marker_added = false;
  if (source_row->effects.last != nullptr) {
    MaterialPaintLayer *last = static_cast<MaterialPaintLayer *>(source_row->effects.last);
    if (paint_layer_kind_is_anchor_point_marker(*last)) {
      marker = last;
    }
  }
  if (marker == nullptr) {
    marker = BKE_paint_layers_anchor_point_add(ma,
                                               source_row,
                                               PaintLayerAnchorPointList::Effects,
                                               nullptr,
                                               /*reader=*/false,
                                               "Row Result",
                                               BLI_uuid_nil());
    if (marker == nullptr) {
      return false;
    }
    marker_added = true;
  }
  /* A point this call made and no reader can use is taken back, so a refused pick leaves the
   * source row's stack as it was. */
  if (!paint_layer_anchor_point_source_valid(ma, *reader, marker->marker) ||
      !BKE_paint_layers_anchor_point_source_set(ma, reader, marker->marker))
  {
    if (marker_added) {
      BKE_paint_layers_correction_remove(ma, marker);
    }
    return false;
  }
  return true;
}

void BKE_paint_layers_default_channels_apply(Material &ma,
                                             MaterialPaintLayer &layer,
                                             const PaintChannelMask limit_mask)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return;
  }
  /* A MESH_MAP row reads the material's shared atlas; a layer has a single explicit participation
   * in it, so it defaults to Base Color alone. Its records name which channels the row paints, and
   * channels are added and removed like a Paint row's, so the user opts into more. */
  if (layer.source == MA_PAINT_LAYER_SOURCE_MESH_MAP) {
    if (paint_layer_channel_find(layer, PAINT_MATERIAL_CHANNEL_BASE_COLOR) == nullptr) {
      BKE_paint_layers_channel_add(ma, &layer, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
    }
    return;
  }
  /* Every channel the material's set names gets a record, unless the caller narrows it. A set that
   * was never authored derives from the layer records and the build default, so this is also how
   * the default reaches a fresh stack: one source of truth instead of a second hard-coded list
   * here. */
  const uint32_t set = BKE_paint_layers_channel_set_mask_get(ma) & limit_mask;
  for (const int channel : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
    if ((set & (uint32_t(1) << channel)) == 0) {
      continue;
    }
    const eMaterialPaintChannel paint_channel = eMaterialPaintChannel(channel);
    if (paint_layer_channel_find(layer, paint_channel) != nullptr) {
      continue;
    }
    BKE_paint_layers_channel_add(ma, &layer, paint_channel);
  }
}

/** The channels a layered material offers before any channel set is authored. Base Color included. */
static constexpr uint32_t PAINT_LAYERS_DEFAULT_CHANNEL_SET =
    (uint32_t(1) << PAINT_MATERIAL_CHANNEL_BASE_COLOR) |
    (uint32_t(1) << PAINT_MATERIAL_CHANNEL_METALLIC) |
    (uint32_t(1) << PAINT_MATERIAL_CHANNEL_ROUGHNESS) |
    (uint32_t(1) << PAINT_MATERIAL_CHANNEL_NORMAL) |
    (uint32_t(1) << PAINT_MATERIAL_CHANNEL_AO);

/** The build default plus Height, the set a stack created through the New Layered Material dialog
 * starts from. Kept apart from #PAINT_LAYERS_DEFAULT_CHANNEL_SET so a file with no authored set
 * (and therefore reading the build default) never gains Height by opening. */
static constexpr uint32_t PAINT_LAYERS_NEW_MATERIAL_CHANNEL_SET =
    PAINT_LAYERS_DEFAULT_CHANNEL_SET | (uint32_t(1) << PAINT_MATERIAL_CHANNEL_HEIGHT);

uint32_t BKE_paint_layers_default_channel_set()
{
  return PAINT_LAYERS_DEFAULT_CHANNEL_SET;
}

uint32_t BKE_paint_layers_starter_channel_set()
{
  return (uint32_t(1) << PAINT_MATERIAL_CHANNEL_BASE_COLOR) |
         (uint32_t(1) << PAINT_MATERIAL_CHANNEL_METALLIC) |
         (uint32_t(1) << PAINT_MATERIAL_CHANNEL_ROUGHNESS) |
         (uint32_t(1) << PAINT_MATERIAL_CHANNEL_NORMAL);
}

/* The factory default of both #UserDef Default Channels options (Paint and Fill) repeats the
 * starter set as a literal (#DNA_userdef_types.h cannot reach the channel enum); keep the two from
 * drifting. */
static_assert(USERDEF_PAINT_LAYERS_DEFAULT_CHANNELS ==
                  ((uint32_t(1) << PAINT_MATERIAL_CHANNEL_BASE_COLOR) |
                   (uint32_t(1) << PAINT_MATERIAL_CHANNEL_METALLIC) |
                   (uint32_t(1) << PAINT_MATERIAL_CHANNEL_ROUGHNESS) |
                   (uint32_t(1) << PAINT_MATERIAL_CHANNEL_NORMAL)),
              "USERDEF_PAINT_LAYERS_DEFAULT_CHANNELS must match the starter channel set");

uint32_t BKE_paint_layers_new_material_channel_set()
{
  return PAINT_LAYERS_NEW_MATERIAL_CHANNEL_SET;
}

void BKE_paint_layers_new_material_response_apply(Material &ma)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return;
  }
  /* The fields are deltas from one: Bump Strength five, Distance and Normal Strength one. */
  ma.paint_layers_bump_strength_delta = 4.0f;
  ma.paint_layers_bump_distance_delta = 0.0f;
  ma.paint_layers_normal_strength_delta = 0.0f;
}

uint32_t BKE_paint_layers_channel_set_mask_get(const Material &ma)
{
  uint32_t mask = ma.paint_layers_channels;
  if (mask == 0) {
    /* Not authored: the union of the build default and every record any row already carries, so a
     * stack's own channels are never dropped from the set. */
    mask = PAINT_LAYERS_DEFAULT_CHANNEL_SET;
    BKE_paint_layers_foreach(
        ma, [&](const MaterialPaintLayer &layer, const MaterialPaintLayer * /*parent*/) -> bool {
          for (const int i : IndexRange(layer.channels_num)) {
            mask |= uint32_t(1) << int(layer.channels[i].channel);
          }
          for (const MaterialPaintLayer &effect : layer.effects) {
            for (const int i : IndexRange(effect.channels_num)) {
              mask |= uint32_t(1) << int(effect.channels[i].channel);
            }
          }
          return true;
        });
    /* The build default is never empty, so neither is the derived union above. */
  }
  return mask;
}

void BKE_paint_layers_channels_materialize(Material &ma)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return;
  }
  if (ma.paint_layers_channels != 0) {
    return;
  }
  /* Read the derived view while the field is still zero, so it carries the union of the rows and
   * the build default; the write then freezes it. The build default is never empty, so the stored
   * mask is never zero and every later read takes the cheap branch. */
  ma.paint_layers_channels = BKE_paint_layers_channel_set_mask_get(ma);
}

bool BKE_paint_layers_channel_in_set(const Material &ma, const eMaterialPaintChannel channel)
{
  if (channel < 0 || channel >= PAINT_MATERIAL_CHANNEL_NUM) {
    return false;
  }
  return (BKE_paint_layers_channel_set_mask_get(ma) & (uint32_t(1) << int(channel))) != 0;
}

int BKE_paint_layers_channel_clamp_to_set(const Material &ma, const int channel)
{
  const uint32_t set = BKE_paint_layers_channel_set_mask_get(ma);
  if (channel >= 0 && channel < PAINT_MATERIAL_CHANNEL_NUM && (set & (uint32_t(1) << channel)) != 0)
  {
    return channel;
  }
  for (const int candidate : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
    if ((set & (uint32_t(1) << candidate)) != 0) {
      return candidate;
    }
  }
  return channel;
}

int BKE_paint_layers_layer_channel_weight(const Material &ma, const MaterialPaintLayer &layer)
{
  /* The generated node count of a row follows the channels it takes part in, not the records it
   * carries: an unpainted record (no map, no alpha) contributes nothing to #wired_channels and so
   * costs no node. Counting through #paint_layer_row_participates keeps this measure and the
   * generator's own test in step, so the two cannot drift. */
  int weight = 0;
  for (const int channel : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
    if (paint_layer_row_participates(ma, layer, channel)) {
      weight++;
    }
  }
  return weight;
}

bool BKE_paint_layers_channel_set_enable(Material &ma,
                                         const eMaterialPaintChannel channel,
                                         const bool enabled)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (channel < 0 || channel >= PAINT_MATERIAL_CHANNEL_NUM) {
    return false;
  }

  uint32_t mask = BKE_paint_layers_channel_set_mask_get(ma);
  if (enabled) {
    mask |= uint32_t(1) << int(channel);
  }
  else {
    /* Cannot remove the last channel in the set. */
    const uint32_t new_mask = mask & ~(uint32_t(1) << int(channel));
    if (new_mask == 0) {
      return false;
    }
    mask = new_mask;
  }
  return BKE_paint_layers_channel_set_mask_set(ma, mask);
}

bool BKE_paint_layers_channel_set_mask_set(Material &ma, uint32_t mask)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  /* A set cannot be empty: there must be at least one channel. */
  if (mask == 0) {
    return false;
  }
  if (ma.paint_layers_channels == mask) {
    return true;
  }
  ma.paint_layers_channels = mask;
  /* A material setting, not a row: the layers keep every record and map they had. */
  BKE_paint_layers_tag_edited(ma);
  return true;
}

bool BKE_paint_layers_source_graph_get(const Material &ma)
{
  return (ma.paint_layers_flag & MA_PAINT_LAYERS_SOURCE_GRAPH) != 0;
}

void BKE_paint_layers_source_graph_set(Material &ma, const bool enabled)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return;
  }
  const bool was = (ma.paint_layers_flag & MA_PAINT_LAYERS_SOURCE_GRAPH) != 0;
  if (was == enabled) {
    return;
  }
  /* The mode decides the shape of the generated tree (a `Source <channel>` chain bottom instead of
   * a constant) and what the wiring step adopts, so a flip is a structural edit: the root's stored
   * hash covers the mode, and the tag makes the rebuild happen at the regeneration point. */
  SET_FLAG_FROM_TEST(ma.paint_layers_flag, enabled, MA_PAINT_LAYERS_SOURCE_GRAPH);
  BKE_paint_layers_tag_edited(ma);
}

/**
 * Let go of the row's own channel maps, leaving the masks and corrections it holds untouched: they
 * read maps of their own and stay painted when the row's source changes. The data-blocks stay in
 * `Main` as orphans, like the maps #paint_layer_release_users lets go.
 */
static void paint_layer_channel_maps_release(MaterialPaintLayer &layer)
{
  for (const int i : IndexRange(layer.channels_num)) {
    if (layer.channels[i].image != nullptr) {
      id_us_min(&layer.channels[i].image->id);
      layer.channels[i].image = nullptr;
    }
  }
}

/**
 * Let go of every data-block \a layer holds a user on. The row's free routine never does, so
 * without this a removed row's map keeps a user and is written into the file as if it were still in
 * use. The data-blocks themselves stay in `Main`: an undo step restores the row, and a map's
 * unsaved pixels live only in memory, so freeing it here would bring the row back with the painting
 * gone. A map left with no user is an orphan, dropped on save or purge like any other.
 */
static void paint_layer_release_users(MaterialPaintLayer &layer)
{
  if (layer.material != nullptr) {
    id_us_min(&layer.material->id);
  }
  /* The Curve Patch payload loses the row's user too. Dropping the last one leaves the container
   * and the brush snapshot as no-user data-blocks, which the save / purge pass drops like any
   * other unused data: an unused ID is not written (a fake user keeps one alive, a linked one is
   * never touched), so a removed row's private payload never reaches the file. */
  if (layer.curve_patch != nullptr) {
    if (layer.curve_patch->vectors != nullptr) {
      id_us_min(&layer.curve_patch->vectors->id);
    }
    if (layer.curve_patch->brush != nullptr) {
      id_us_min(&layer.curve_patch->brush->id);
    }
  }
  /* The Text Decal's object loses the row's user the same way; it is another ID's data-block, so
   * it stays in `Main` when the row is the last user. */
  if (layer.text_decal != nullptr && layer.text_decal->text_object != nullptr) {
    id_us_min(&layer.text_decal->text_object->id);
  }
  if (layer.text_decal != nullptr && layer.text_decal->bend_painted_object != nullptr) {
    id_us_min(&layer.text_decal->bend_painted_object->id);
  }
  if (layer.text_decal != nullptr && layer.text_decal->coverage != nullptr) {
    id_us_min(&layer.text_decal->coverage->id);
  }
  if (layer.projection_object != nullptr) {
    id_us_min(&layer.projection_object->id);
  }
  if (layer.effect_image != nullptr) {
    id_us_min(&layer.effect_image->id);
  }
  /* The node-group definition is a shared ID the row keeps alive; removing the row drops its
   * user, leaving the tree in `Main` for the other instances. */
  if (layer.kind_tree != nullptr) {
    id_us_min(&layer.kind_tree->id);
  }
  for (const int i : IndexRange(layer.channels_num)) {
    if (layer.channels[i].image != nullptr) {
      id_us_min(&layer.channels[i].image->id);
    }
  }
  /* The bake cache is the row's too: its maps lose the row's user and stay as orphans. */
  if (layer.bake != nullptr) {
    for (Image *image : layer.bake->images) {
      if (image != nullptr) {
        id_us_min(&image->id);
      }
    }
    if (layer.bake->coverage != nullptr) {
      id_us_min(&layer.bake->coverage->id);
    }
    paint_layers_bake_tiles_clear(*layer.bake);
  }
  for (MaterialPaintLayer &item : layer.mask_stack) {
    paint_layer_release_users(item);
  }
  for (MaterialPaintLayer &effect : layer.effects) {
    paint_layer_release_users(effect);
  }
  for (MaterialPaintLayer &child : layer.children) {
    paint_layer_release_users(child);
  }
}

MaterialPaintLayer *BKE_paint_layers_correction_add(Material &ma,
                                                    MaterialPaintLayer *owner,
                                                    const char *name,
                                                    const eMaterialPaintLayerSource source)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return nullptr;
  }
  /* A folder takes one too: it corrects the isolated result of what the folder holds. A correction
   * is never a row of the stack and never carries corrections of its own. */
  if (!paint_layer_in_stack(ma, owner)) {
    return nullptr;
  }
  /* A Smart Filter definition member takes no corrections: the chain's unfolding reads the
   * member's own kind and payloads alone, so a correction hung on it sits there unread -- laid
   * nowhere, visible nowhere, a silent corruption of the definition the asset owns. The owner is a
   * stack row here (checked above), which is the one shape the member predicate may be asked on.
   * The editor paths are refused earlier; this closes the raw BKE one, and the RNA layer reports
   * the definition contract to a script. */
  if (BKE_paint_layers_asset_row_is_definition_member(*owner)) {
    return nullptr;
  }
  if (!ELEM(source,
            MA_PAINT_LAYER_SOURCE_IMAGE,
            MA_PAINT_LAYER_SOURCE_CONSTANT,
            MA_PAINT_LAYER_SOURCE_GENERATOR,
            MA_PAINT_LAYER_SOURCE_NODE_GROUP))
  {
    return nullptr;
  }
  const bool fill = source == MA_PAINT_LAYER_SOURCE_CONSTANT;
  const bool generates = source == MA_PAINT_LAYER_SOURCE_GENERATOR;
  const bool reads_node_group = source == MA_PAINT_LAYER_SOURCE_NODE_GROUP;
  const char *default_name = "Correction Paint";
  if (fill) {
    default_name = "Correction Fill";
  }
  else if (generates) {
    default_name = "Gradient Correction";
  }
  else if (reads_node_group) {
    default_name = "Node Group Correction";
  }
  MaterialPaintLayer *effect = paint_layer_alloc(ma, name != nullptr ? name : default_name);
  effect->role = MA_PAINT_LAYER_ROLE_EFFECT;
  effect->source = source;
  BLI_addtail(&owner->effects, effect);
  /* Linked first: the channel records are added through the ownership check. */
  if (fill) {
    /* A flat colour is one value: Base Color alone, so a channel the user never switched on is not
     * filled with it. Opaque black stands until the caller gives it a colour, as a Fill layer's
     * default does when its source changes. */
    if (MaterialPaintLayerChannel *base = BKE_paint_layers_channel_add(
            ma, effect, PAINT_MATERIAL_CHANNEL_BASE_COLOR))
    {
      const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
      copy_v4_v4(base->value, black);
    }
  }
  else if (generates) {
    /* The ramp supplies the colour; the record is the channel switch, as on a Gradient row. The
     * subtype is named rather than dispatched through the generator table because a new row has no
     * intent to read yet -- the one generator this build registers takes the category. */
    effect->kind_subtype = MA_PAINT_LAYER_GENERATOR_GRADIENT;
    BKE_paint_layers_gradient_ensure(*effect);
    const uint32_t set = BKE_paint_layers_channel_set_mask_get(ma);
    for (const int channel : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
      if (channel != PAINT_MATERIAL_CHANNEL_NORMAL && (set & (uint32_t(1) << channel)) != 0) {
        MaterialPaintLayerChannel *record = BKE_paint_layers_channel_add(
            ma, effect, eMaterialPaintChannel(channel));
        const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
            eMaterialPaintChannel(channel));
        if (record != nullptr && !info.is_color) {
          /* A scalar channel's value ramp spans the channel's whole range; a fresh record is all
           * zero, which would make the correction a flat zero. */
          BKE_paint_layers_gradient_set_channel_scalars(
              ma, *effect, eMaterialPaintChannel(channel), info.value_min, info.value_max);
        }
        break;
      }
    }
  }
  else {
    /* The records start transparent, so the correction lays nothing down until a stroke gives it
     * a map. */
    BKE_paint_layers_default_channels_apply(ma, *effect);
  }
  BKE_paint_layers_tag_edited(ma);
  return effect;
}

MaterialPaintLayer *BKE_paint_layers_correction_add(Material &ma,
                                                    MaterialPaintLayer *owner,
                                                    const char *name)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return nullptr;
  }
  return BKE_paint_layers_correction_add(ma, owner, name, MA_PAINT_LAYER_SOURCE_IMAGE);
}

MaterialPaintLayer *BKE_paint_layers_correction_add_material(Material &ma,
                                                             MaterialPaintLayer *owner,
                                                             const char *name,
                                                             Material *source)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return nullptr;
  }
  /* The same pair check a Material row has, so the descriptions stay acyclic. */
  if (!paint_layer_in_stack(ma, owner) || source == nullptr ||
      BKE_paint_layers_material_depends_on(*source, ma))
  {
    return nullptr;
  }
  /* A Smart Filter definition member takes no corrections, a Material-sourced one included: the
   * unfolding reads the member's own kind and payloads alone, so anything hung on the member sits
   * unread. The owner is a stack row here, which is the shape the member predicate may be asked
   * on; the RNA layer reports the contract to a script this refuses. */
  if (BKE_paint_layers_asset_row_is_definition_member(*owner)) {
    return nullptr;
  }
  MaterialPaintLayer *effect = paint_layer_alloc(ma,
                                                 name != nullptr ? name : "Material Correction");
  effect->role = MA_PAINT_LAYER_ROLE_EFFECT;
  effect->source = MA_PAINT_LAYER_SOURCE_MATERIAL;
  /* It owns no channel records: what it lays in a channel is what its source supplies there. */
  effect->material = source;
  id_us_plus(&source->id);
  BLI_addtail(&owner->effects, effect);
  BKE_paint_layers_tag_edited(ma);
  return effect;
}

bool BKE_paint_layers_is_curve_patch_snapshot(const Brush &brush)
{
  return BKE_paint_layers_is_curve_patch_snapshot_name(brush.id.name + 2);
}

bool BKE_paint_layers_curve_patch_brush_can_stamp(const Brush &brush)
{
  return bke::brush::supports_curve_patch(brush) && !BKE_paint_layers_is_curve_patch_snapshot(brush);
}

const char *BKE_paint_layers_curve_patch_brush_refusal_message()
{
  return TIP_("A Curve Patch needs a Paint Brush");
}

bool BKE_paint_layers_curve_patch_brush_is_assignable(const Brush &brush)
{
  return BKE_paint_layers_curve_patch_brush_can_stamp(brush) &&
         brush.sculpt_brush_type == SCULPT_BRUSH_TYPE_PAINT;
}

/**
 * The name of the brush \a brush was duplicated from (see
 * #BKE_PAINT_LAYERS_CP_BRUSH_SOURCE_NAME_PROP); empty when none is recorded.
 */
static const char *paint_layer_cp_brush_source_name_of(const Brush &brush)
{
  if (brush.id.properties == nullptr) {
    return "";
  }
  const IDProperty *prop = IDP_GetPropertyFromGroup_null(
      brush.id.properties, BKE_PAINT_LAYERS_CP_BRUSH_SOURCE_NAME_PROP);
  if (prop == nullptr || prop->type != IDP_STRING) {
    return "";
  }
  return IDP_string_get(prop);
}

/**
 * A Curve Patch row's private brush snapshot: a full duplicate of \a source, named after the
 * source and forced into the Curve Patch tool. The copy is local, so it can be edited during a
 * session even when \a source came from a linked asset library. The material paint record is what
 * the image effect reads its channel values from, so it is ensured here too. A row is added
 * brush-less (a Curve Patch is a Paint Brush effect, and no brush is handed out at the Add); the
 * snapshot only comes from the explicit assign, so there is no default-brush fallback here.
 */
static Brush *paint_layer_curve_patch_brush_snapshot_create(Main &bmain, const Brush &source)
{
  /* Only a brush whose type can actually stamp a patch is worth duplicating: an unsupported source
   * (a Mask brush, a Voxel Remesh brush, ...) would produce a row whose tool refuses to start.
   * #BKE_paint_layers_curve_patch_brush_set refuses such a source for every caller; the assert keeps
   * this internal contract checked too. */
  BLI_assert(bke::brush::supports_curve_patch(source) &&
             !BKE_paint_layers_is_curve_patch_snapshot(source));
  /* The preview is copied too: the snapshot's own name is a private one, so the source's preview
   * and name (below) are what identify the brush to the user. */
  Brush *snapshot = id_cast<Brush *>(
      BKE_id_copy_ex(&bmain, &source.id, nullptr, LIB_ID_COPY_NO_ANIMDATA));
  if (snapshot == nullptr) {
    return nullptr;
  }
  /* The copy shares every Tex with the source; the snapshot is private, so it gets its own. */
  BKE_brush_textures_unshare(bmain, *snapshot);
  /* Record the source's own name: the snapshot's ID name is private, so this property is what
   * identifies the brush to the user. The source is never a snapshot itself (see the assert
   * above), so its name carries no ".CP " prefix to strip. */
  IDP_ReplaceInGroup(IDP_EnsureProperties(&snapshot->id),
                     bke::idprop::create(BKE_PAINT_LAYERS_CP_BRUSH_SOURCE_NAME_PROP,
                                         StringRefNull(source.id.name + 2))
                         .release());
  /* The ID name keeps the hidden ".CP " prefix (the marker of a private snapshot) and carries the
   * name of the brush it was made from, so even a data-block name tooltip reads as that brush. */
  const char *source_label = paint_layer_cp_brush_source_name_of(*snapshot);
  const std::string brush_name = std::string(BKE_PAINT_LAYERS_CP_BRUSH_PREFIX) +
                                 (source_label[0] != '\0' ? source_label : (source.id.name + 2));
  /* The rename adjusts for uniqueness against the database, so two rows made from the same brush
   * keep two distinct snapshots. */
  BKE_libblock_rename(bmain, snapshot->id, brush_name.c_str());
  /* The snapshot is the row's private payload: the copy comes with the stock fake user, which
   * would keep an orphan snapshot in the file after the row is gone. The effect's reference is its
   * only user, so a removal frees it (see #BKE_paint_layers_curve_patch_brush_set). */
  id_fake_user_clear(&snapshot->id);
  /* The row's tool IS a Curve Patch brush. Without this the Stroke panel would hide the Curve
   * Patch settings, the tool gates would not treat the brush as a patch, and the session would
   * show the wrong cursor. */
  snapshot->stroke_method = BRUSH_STROKE_CURVE_PATCH;
  /* A copy of a brush from another paint mode would be refused by the Sculpt-mode brush set. */
  snapshot->ob_mode |= OB_MODE_SCULPT;
  BKE_brush_material_paint_ensure(snapshot);
  return snapshot;
}

const char *BKE_paint_layers_curve_patch_snapshot_source_name(const Brush &brush)
{
  return paint_layer_cp_brush_source_name_of(brush);
}

const char *BKE_paint_layers_curve_patch_brush_source_name(
    const MaterialPaintLayerCurvePatch &payload)
{
  return payload.brush != nullptr ? paint_layer_cp_brush_source_name_of(*payload.brush) : "";
}

MaterialPaintLayer *BKE_paint_layers_curve_patch_row_find(
    Material &ma, const MaterialPaintLayerCurvePatch &payload)
{
  MaterialPaintLayer *found = nullptr;
  BKE_paint_layers_foreach(ma, [&](MaterialPaintLayer &layer, MaterialPaintLayer *) {
    for (MaterialPaintLayer &effect : layer.effects) {
      if (effect.curve_patch == &payload) {
        found = &effect;
        return false;
      }
    }
    for (MaterialPaintLayer &item : layer.mask_stack) {
      if (item.curve_patch == &payload) {
        found = &item;
        return false;
      }
    }
    return true;
  });
  return found;
}

MaterialPaintLayerCurvePatch *BKE_paint_layers_curve_patch_payload_create(Main &bmain)
{
  MaterialPaintLayerCurvePatch *payload = MEM_new<MaterialPaintLayerCurvePatch>(__func__);
  payload->vectors = BKE_paint_vector_add(&bmain, "PV CurvePatch");
  /* The brush snapshot is NOT created here: a Curve Patch is a Paint Brush effect, and the Add
   * hands none out (the active brush in a Sculpt toolset is a Sculpt brush). The row starts
   * brush-less, and a Paint Brush is assigned explicitly through
   * #BKE_paint_layers_curve_patch_brush_set. */
  if (payload->vectors == nullptr) {
    MEM_delete(payload);
    return nullptr;
  }
  return payload;
}

bool BKE_paint_layers_curve_patch_brush_set(Material &ma,
                                            Main &bmain,
                                            MaterialPaintLayer &row,
                                            const Brush &source)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (row.curve_patch == nullptr || row.source != MA_PAINT_LAYER_SOURCE_CURVE_PATCH ||
      (BKE_paint_layers_owner_list(ma, row) == nullptr &&
       BKE_paint_layers_correction_owner(ma, row) == nullptr &&
       BKE_paint_layers_mask_item_owner(ma, row) == nullptr))
  {
    return false;
  }
  /* The one enforcement point of the assign rule ("a Curve Patch is a Paint Brush effect"),
   * covering the UI callers that pre-check it as well: #paint_layer_curve_patch_brush_snapshot_
   * create has only an assert, so a release build would silently duplicate a source the rule
   * refuses. The user-facing message stays with the ED/RNA callers, which know what the user
   * picked. */
  if (!BKE_paint_layers_curve_patch_brush_is_assignable(source)) {
    return false;
  }
  Brush *snapshot = paint_layer_curve_patch_brush_snapshot_create(bmain, source);
  if (snapshot == nullptr) {
    return false;
  }
  if (row.role == MA_PAINT_LAYER_ROLE_MASK_ITEM && snapshot->material_paint != nullptr) {
    /* A mask Curve Patch reads a grey: its default source is the brush's Base Color slot, not the
     * stock Alpha source (which a Paint Brush usually leaves off and would fall back to Coverage). */
    snapshot->material_paint->mask_source = BRUSH_MATERIAL_PAINT_MASK_SOURCE_BASE_COLOR;
  }
  Brush *previous = row.curve_patch->brush;
  row.curve_patch->brush = snapshot;
  /* The payload owns its snapshot one to one: drop the old row user, and free the old brush when
   * the row was its last user (a brush someone else kept stays). */
  if (previous != nullptr) {
    id_us_min(&previous->id);
    if (previous->id.us == 0 && !ID_IS_LINKED(&previous->id) &&
        ID_FAKE_USERS(&previous->id) == 0)
    {
      /* Deleted, not just freed: #Paint::brush is not user-counted, so a Paint (the sculpt one, or
       * the image-paint one the material sync mirrors it to) may still point at the old snapshot
       * and would hand a freed brush to the next brush switch. The delete remaps those to null. */
      BKE_id_delete(&bmain, &previous->id);
    }
  }
  if (row.curve_patch->vectors != nullptr) {
    BKE_paint_vector_tag_changed(*row.curve_patch->vectors);
  }
  BKE_paint_layers_bake_request(row);
  BKE_paint_layers_tag_edited(ma);
  return true;
}

bool BKE_paint_layers_curve_patch_reads_object(const MaterialPaintLayerCurvePatch *payload)
{
  if (payload == nullptr || payload->vectors == nullptr ||
      payload->space != MA_CURVE_PATCH_SPACE_3D)
  {
    return false;
  }
  const PaintVector &pv = *payload->vectors;
  for (const int item_i : IndexRange(pv.items_num)) {
    const PaintVectorItem &item = pv.items[item_i];
    if (item.type == PAINT_VECTOR_ITEM_CURVE_PATCH && item.curve_object != nullptr) {
      return true;
    }
  }
  return false;
}

bool BKE_paint_layers_curve_patch_reads_object(const MaterialPaintLayer &row)
{
  return row.source == MA_PAINT_LAYER_SOURCE_CURVE_PATCH &&
         BKE_paint_layers_curve_patch_reads_object(row.curve_patch);
}

bool BKE_paint_layers_curve_patch_object_usable(const Object *object)
{
  if (object == nullptr) {
    return true;
  }
  if (object->type != OB_CURVES || object->data == nullptr) {
    return false;
  }
  ID *data = static_cast<ID *>(object->data);
  return GS(data->name) == ID_CV && ID_IS_EDITABLE(&object->id) && ID_IS_EDITABLE(data);
}

bool BKE_paint_layers_curve_patch_item_object_in_use(const PaintVector &pv,
                                                     const int skip_item,
                                                     const Object *object,
                                                     const int spline)
{
  if (object == nullptr) {
    return false;
  }
  for (const int item_i : IndexRange(pv.items_num)) {
    const PaintVectorItem &other = pv.items[item_i];
    if (item_i != skip_item && other.type == PAINT_VECTOR_ITEM_CURVE_PATCH &&
        other.curve_object == object && other.curve_object_spline == std::max(spline, 0))
    {
      return true;
    }
  }
  return false;
}

CurvePatchVectorOwner BKE_paint_layers_curve_patch_row_find_by_vector(Main &bmain,
                                                                      const PaintVector &pv)
{
  for (Material &ma : bmain.materials) {
    if (!BKE_paint_layers_is_layered(ma)) {
      continue;
    }
    CurvePatchVectorOwner owner;
    const auto visit = [&](MaterialPaintLayer &row) {
      if (owner.row == nullptr && row.source == MA_PAINT_LAYER_SOURCE_CURVE_PATCH &&
          row.curve_patch != nullptr && row.curve_patch->vectors == &pv)
      {
        owner.material = &ma;
        owner.row = &row;
      }
    };
    BKE_paint_layers_foreach(ma, [&](MaterialPaintLayer &layer, MaterialPaintLayer * /*parent*/) {
      for (MaterialPaintLayer &effect : layer.effects) {
        visit(effect);
      }
      for (MaterialPaintLayer &mask_item : layer.mask_stack) {
        visit(mask_item);
      }
      return owner.row == nullptr;
    });
    if (owner.row != nullptr) {
      return owner;
    }
  }
  return {};
}

/** Shared body of the public validate and set calls: the owner lookup is the setter's cost, so it
 * is returned to the caller instead of walking the materials a second time. */
static CurvePatchObjectSetResult curve_patch_item_object_validate(
    Main &bmain,
    PaintVector &pv,
    const int item_index,
    Object *new_object,
    const int spline,
    CurvePatchVectorOwner *r_owner)
{
  if (item_index < 0 || item_index >= pv.items_num ||
      pv.items[item_index].type != PAINT_VECTOR_ITEM_CURVE_PATCH)
  {
    return CurvePatchObjectSetResult::NotCurvePatch;
  }
  if (!ID_IS_EDITABLE(&pv.id)) {
    return CurvePatchObjectSetResult::NotEditable;
  }
  if (!BKE_paint_layers_curve_patch_object_usable(new_object)) {
    return CurvePatchObjectSetResult::NotUsable;
  }
  const int new_spline = std::max(spline, 0);
  const CurvePatchVectorOwner owner = BKE_paint_layers_curve_patch_row_find_by_vector(bmain, pv);
  if (r_owner != nullptr) {
    *r_owner = owner;
  }
  if (new_object != nullptr) {
    /* The object mode reads object-space 3D positions only: a row in 2D Space (UV) has no
     * coordinates a curves object could carry. An orphaned container has no row to ask, so it
     * cannot accept an object either. */
    if (owner.row == nullptr) {
      return CurvePatchObjectSetResult::NoOwner;
    }
    if (owner.row->curve_patch->space != MA_CURVE_PATCH_SPACE_3D) {
      return CurvePatchObjectSetResult::WrongSpace;
    }
  }
  if (BKE_paint_layers_curve_patch_item_object_in_use(pv, item_index, new_object, new_spline)) {
    return CurvePatchObjectSetResult::InUse;
  }
  const PaintVectorItem &item = pv.items[item_index];
  if (item.curve_object == new_object && item.curve_object_spline == new_spline) {
    return CurvePatchObjectSetResult::NoChange;
  }
  return CurvePatchObjectSetResult::Ok;
}

const char *BKE_paint_layers_curve_patch_object_set_result_message(
    const CurvePatchObjectSetResult result)
{
  switch (result) {
    case CurvePatchObjectSetResult::Ok:
    case CurvePatchObjectSetResult::NoChange:
    case CurvePatchObjectSetResult::NotCurvePatch:
      return nullptr;
    case CurvePatchObjectSetResult::InUse:
      return "The same curve cannot be used more than once in one Curve Patch effect";
    case CurvePatchObjectSetResult::WrongSpace:
      return "Curve objects can only be used by Curve Patch effects in 3D Space";
    case CurvePatchObjectSetResult::NotUsable:
      return "The object must be an editable Curves object";
    case CurvePatchObjectSetResult::NoOwner:
      return "The curve is not attached to a Curve Patch effect";
    case CurvePatchObjectSetResult::NotEditable:
      return "The Paint Vector is not editable";
  }
  return nullptr;
}

CurvePatchObjectSetResult BKE_paint_layers_curve_patch_item_object_validate(
    Main &bmain, PaintVector &pv, const int item_index, Object *new_object, const int spline)
{
  return curve_patch_item_object_validate(bmain, pv, item_index, new_object, spline, nullptr);
}

CurvePatchObjectSetResult BKE_paint_layers_curve_patch_item_object_set(
    Main &bmain, PaintVector &pv, const int item_index, Object *new_object, const int spline)
{
  /* Frozen refuses this edit in Task 10: the function names a #PaintVector, not a #Material, so the
   * owner material is resolved by the validation below; the guard runs once that owner is known. */
  CurvePatchVectorOwner owner;
  const CurvePatchObjectSetResult result = curve_patch_item_object_validate(
      bmain, pv, item_index, new_object, spline, &owner);
  if (result != CurvePatchObjectSetResult::Ok) {
    return result;
  }
  if (owner.material != nullptr && !BKE_paint_layers_edit_guard(*owner.material, nullptr)) {
    /* A frozen or freezing stack must not move its curve source either. */
    return CurvePatchObjectSetResult::NotEditable;
  }

  PaintVectorItem &item = pv.items[item_index];
  item.curve_object = new_object;
  item.curve_object_spline = std::max(spline, 0);
  BKE_paint_vector_tag_changed(pv);
  /* The object is a new ID reference of the material: the depsgraph has to rebuild its relations
   * before the object's curves can reach the material's update (see the relation builder). */
  DEG_relations_tag_update(&bmain);
  if (owner.material != nullptr) {
    /* Re-pointing a curve invalidates the write-back echo the old object left behind. */
    BKE_paint_layers_curve_patch_object_expected_hash_clear(*owner.material, *owner.row);
    /* The curve's content changed: the row is rebuilt, and the next refresh re-reads the curves. */
    BKE_paint_layers_bake_request(*owner.row);
    BKE_paint_layers_tag_edited(*owner.material);
    /* A material that cached "no object-sourced row" has to re-ask before the next refresh. */
    BKE_paint_layers_curve_patch_object_invalidate(*owner.material);
  }
  return CurvePatchObjectSetResult::Ok;
}

MaterialPaintLayer *BKE_paint_layers_curve_patch_effect_add(Material &ma,
                                                            MaterialPaintLayer *owner,
                                                            const char *name,
                                                            Main &bmain)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return nullptr;
  }
  /* A folder takes one too: like any correction, it corrects the isolated result of what the
   * folder holds. The payload needs a database for its container; without one the Add is refused
   * before anything is linked, so a refusal leaves nothing behind. */
  if (!paint_layer_in_stack(ma, owner)) {
    return nullptr;
  }
  MaterialPaintLayer *effect = paint_layer_alloc(ma, name != nullptr ? name : "Curve Patch");
  effect->role = MA_PAINT_LAYER_ROLE_EFFECT;
  effect->source = MA_PAINT_LAYER_SOURCE_CURVE_PATCH;
  effect->kind_subtype = MA_PAINT_LAYER_CURVE_PATCH_EFFECT;
  BLI_addtail(&owner->effects, effect);
  /* Linked first: the channel records are added through the ownership check, and a fresh effect
   * starts transparent, so it lays nothing until the curves are baked into its maps. */
  BKE_paint_layers_default_channels_apply(ma, *effect);

  MaterialPaintLayerCurvePatch *payload = BKE_paint_layers_curve_patch_payload_create(bmain);
  if (payload == nullptr) {
    BLI_remlink(&owner->effects, effect);
    BKE_material_paint_layer_free(effect);
    BKE_paint_layers_tag_edited(ma);
    return nullptr;
  }
  effect->curve_patch = payload;

  BKE_paint_layers_tag_edited(ma);
  return effect;
}

MaterialPaintLayer *BKE_paint_layers_curve_patch_mask_add(Material &ma,
                                                          MaterialPaintLayer &layer,
                                                          const char *name,
                                                          Main &bmain)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return nullptr;
  }
  if (!paint_layer_in_stack(ma, &layer) || BKE_paint_layers_mask_base(layer) == nullptr ||
      BKE_paint_layers_asset_row_is_definition_member(layer))
  {
    return nullptr;
  }
  MaterialPaintLayer *item = paint_layer_alloc(ma, name != nullptr ? name : "Mask Curve Patch");
  item->role = MA_PAINT_LAYER_ROLE_MASK_ITEM;
  item->source = MA_PAINT_LAYER_SOURCE_CURVE_PATCH;
  item->kind_subtype = MA_PAINT_LAYER_CURVE_PATCH_MASK;
  /* Mix: the item says what the coverage is where it covers, rather than scaling it as the base
   * does. The blend is the item's own setting, like a row's. */
  item->blend = MA_PAINT_LAYER_BLEND_MIX;
  item->flag = MA_PAINT_LAYER_ENABLED;
  BLI_addtail(&layer.mask_stack, item);
  /* One channel, as every map-based mask item: its grey is the mask. The record is added once the
   * item is part of the material, which the record edit checks. */
  MaterialPaintLayerChannel *record = BKE_paint_layers_channel_add(
      ma, item, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  if (record == nullptr) {
    BLI_remlink(&layer.mask_stack, item);
    BKE_material_paint_layer_free(item);
    BKE_paint_layers_tag_edited(ma);
    return nullptr;
  }

  MaterialPaintLayerCurvePatch *payload = BKE_paint_layers_curve_patch_payload_create(bmain);
  if (payload == nullptr) {
    BLI_remlink(&layer.mask_stack, item);
    BKE_material_paint_layer_free(item);
    BKE_paint_layers_tag_edited(ma);
    return nullptr;
  }
  item->curve_patch = payload;

  BKE_paint_layers_tag_edited(ma);
  return item;
}

/**
 * Give the freshly linked Text Decal row \a row (an effect or a mask item, with its channel
 * records in place) its payload, its first raster and its projection frame.
 */
static void paint_layer_text_decal_setup(Material &ma,
                                         Main &bmain,
                                         MaterialPaintLayer &row,
                                         Object &text_object,
                                         const int text_decal_size)
{
  /* The payload holds no copy of the text or its formatting: the object is the single source of
   * truth, so it is referenced, never duplicated. */
  MaterialPaintLayerText *payload = MEM_new<MaterialPaintLayerText>(__func__);
  payload->text_object = &text_object;
  id_us_plus(&text_object.id);
  /* A Text Decal's bake size is its own: new decals start at 2048 unless the caller asked for
   * another side, which keeps glyph edges clean at the zooms the decal is usually seen, and step
   * from there. The material's canvas size does not cap it. */
  payload->size = (text_decal_size > 0) ?
                      std::clamp(text_decal_size,
                                 int(MA_PAINT_LAYER_TEXT_SIZE_MIN),
                                 int(MA_PAINT_LAYER_TEXT_SIZE_MAX)) :
                      MA_PAINT_LAYER_TEXT_SIZE_DEFAULT;
  payload->padding = 0.05f;
  payload->fit = MA_PAINT_LAYER_TEXT_FIT_CONTAIN;
  payload->font_size = 1.0f;
  row.text_decal = payload;

  /* A Text Decal is read through its frame and clipped at it: the raster's text must not wrap
   * around the frame when a bend curve leaves the unit square, or the glyph order folds over
   * itself. Clip is the only wrap a decal wants by default. */
  row.mapping.wrap = MA_PAINT_LAYER_MAPPING_WRAP_CLIP;

  /* The text is baked right away, into the maps the refresh creates at the payload's size: the row
   * is created with its content in place, the way the Image Editor and the 3D view show it
   * immediately. It runs before the space is set, because a projection is only accepted on a row
   * that already holds a live map. */
  BKE_paint_layers_text_decal_invalidate(ma);
  BKE_paint_layers_text_decal_refresh(bmain, ma);

  /* The raster is projected, not UV-mapped: the frame comes up in PLANAR space, so the map read
   * goes through the frame. The space set allocates the projection payload itself. */
  BKE_paint_layers_projection_set_space(ma, &row, MA_PAINT_LAYER_MAPPING_SPACE_PLANAR);
  BKE_paint_layers_projection_ensure(row);
  /* A Text Decal's depth slab is the Decal preset's default, so moving the curve or the frame a
   * little off the surface does not clip the text at the frame's plane. */
  BKE_paint_layers_projection_set_depth_size(
      ma, &row, PAINT_LAYER_PROJECTION_DEPTH_DECAL_DEFAULT);

  /* The Text object is a new ID reference of the material: the depsgraph has to rebuild its
   * relations before the object can be evaluated for the raster. */
  DEG_relations_tag_update(&bmain);
  BKE_paint_layers_tag_edited(ma);
}

MaterialPaintLayer *BKE_paint_layers_text_decal_effect_add(Material &ma,
                                                           MaterialPaintLayer *owner,
                                                           const char *name,
                                                           Main &bmain,
                                                           Object &text_object,
                                                           const int text_decal_size)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return nullptr;
  }
  if (text_object.type != OB_FONT) {
    return nullptr;
  }
  /* A folder takes one too: like any correction, it corrects the isolated result of what the
   * folder holds. */
  if (!paint_layer_in_stack(ma, owner)) {
    return nullptr;
  }
  MaterialPaintLayer *effect = paint_layer_alloc(ma, name != nullptr ? name : "Text Decal");
  effect->role = MA_PAINT_LAYER_ROLE_EFFECT;
  effect->source = MA_PAINT_LAYER_SOURCE_TEXT;
  BLI_addtail(&owner->effects, effect);
  /* Linked first: the channel records are added through the ownership check. Like a Fill, the
   * effect starts with a Base Color alone, a constant the text's coverage lays; the other channels
   * are opted into with the row's channel switches, so a fresh decal does not overwrite them. */
  if (MaterialPaintLayerChannel *base = BKE_paint_layers_channel_add(
          ma, effect, PAINT_MATERIAL_CHANNEL_BASE_COLOR))
  {
    const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    copy_v4_v4(base->value, white);
  }

  paint_layer_text_decal_setup(ma, bmain, *effect, text_object, text_decal_size);
  return effect;
}

MaterialPaintLayer *BKE_paint_layers_text_decal_mask_add(Material &ma,
                                                         MaterialPaintLayer *layer,
                                                         const char *name,
                                                         Main &bmain,
                                                         Object &text_object,
                                                         const int text_decal_size)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return nullptr;
  }
  /* Lays over the base mask like any mask correction, so there has to be one; making it is the
   * caller's call (the Add policy does, white). */
  if (text_object.type != OB_FONT || !paint_layer_in_stack(ma, layer) ||
      BKE_paint_layers_mask_base(*layer) == nullptr)
  {
    return nullptr;
  }
  MaterialPaintLayer *item = paint_layer_alloc(ma, name != nullptr ? name : "Mask Text Decal");
  item->role = MA_PAINT_LAYER_ROLE_MASK_ITEM;
  item->source = MA_PAINT_LAYER_SOURCE_TEXT;
  item->kind_subtype = MA_PAINT_LAYER_TEXT_MASK;
  /* Mix: the item says what the coverage is where it covers, rather than scaling it as the base
   * does. The blend is the item's own setting, like a row's. */
  item->blend = MA_PAINT_LAYER_BLEND_MIX;
  item->flag = MA_PAINT_LAYER_ENABLED;
  BLI_addtail(&layer->mask_stack, item);
  /* One channel, as every map-based mask item: its grey is the mask. The record is added once the
   * item is part of the material, which the record edit checks. */
  MaterialPaintLayerChannel *record = BKE_paint_layers_channel_add(
      ma, item, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  if (record == nullptr) {
    BLI_remlink(&layer->mask_stack, item);
    BKE_material_paint_layer_free(item);
    BKE_paint_layers_tag_edited(ma);
    return nullptr;
  }
  record->value[0] = record->value[1] = record->value[2] = record->value[3] = 1.0f;
  paint_layer_text_decal_setup(ma, bmain, *item, text_object, text_decal_size);
  return item;
}

bool BKE_paint_layers_text_decal_object_set(Material &ma,
                                            MaterialPaintLayer &row,
                                            Object *new_object)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (row.text_decal == nullptr || row.source != MA_PAINT_LAYER_SOURCE_TEXT) {
    return false;
  }
  if (!ID_IS_EDITABLE(&ma.id)) {
    return false;
  }
  if (new_object != nullptr && (new_object->type != OB_FONT || !ID_IS_EDITABLE(&new_object->id))) {
    return false;
  }
  if (row.text_decal->text_object == new_object) {
    return true;
  }
  Object *previous = row.text_decal->text_object;
  row.text_decal->text_object = new_object;
  if (new_object != nullptr) {
    id_us_plus(&new_object->id);
  }
  if (previous != nullptr) {
    id_us_min(&previous->id);
  }
  /* The content changed wholesale: the row is rebuilt, and the next refresh re-bakes the raster
   * from the new object (the runtime hash no longer matches). */
  BKE_paint_layers_tag_edited(ma);
  return true;
}

/** The row whose effects or mask hold \a text_row: its bend curve must come from that same owner. */
static MaterialPaintLayer *text_decal_owner_row(Material &ma, const MaterialPaintLayer &text_row)
{
  if (text_row.role == MA_PAINT_LAYER_ROLE_MASK_ITEM) {
    return BKE_paint_layers_mask_item_owner(ma, text_row);
  }
  return BKE_paint_layers_correction_owner(ma, text_row);
}

const MaterialPaintLayer *BKE_paint_layers_text_decal_bend_row_get(
    const Material &ma, const MaterialPaintLayer &text_row)
{
  if (text_row.text_decal == nullptr || text_row.source != MA_PAINT_LAYER_SOURCE_TEXT) {
    return nullptr;
  }
  const bUUID &marker = text_row.text_decal->bend_curve_row;
  if (BLI_uuid_is_nil(marker)) {
    return nullptr;
  }
  /* The bind is by marker, so the row is looked up on every read: a re-order, a delete or an undo
   * simply stops resolving, never leaving a dangling pointer behind. */
  const MaterialPaintLayer *owner = (text_row.role == MA_PAINT_LAYER_ROLE_MASK_ITEM) ?
                                        BKE_paint_layers_mask_item_owner(ma, text_row) :
                                        BKE_paint_layers_correction_owner(ma, text_row);
  if (owner == nullptr) {
    return nullptr;
  }
  for (const MaterialPaintLayer &effect : owner->effects) {
    if (effect.curve_patch != nullptr && BLI_uuid_equal(effect.marker, marker)) {
      return &effect;
    }
  }
  return nullptr;
}

MaterialPaintLayer *BKE_paint_layers_text_decal_bend_row_get(Material &ma,
                                                             const MaterialPaintLayer &text_row)
{
  /* The read answers a row of this same mutable stack, so aliasing it back is safe. */
  return const_cast<MaterialPaintLayer *>(
      BKE_paint_layers_text_decal_bend_row_get(static_cast<const Material &>(ma), text_row));
}

const MaterialPaintLayer *BKE_paint_layers_text_decal_bend_owner_get(
    const Material &ma, const MaterialPaintLayer &curve_row)
{
  const MaterialPaintLayer *found = nullptr;
  const auto row_matches = [&](const MaterialPaintLayer &row) {
    return row.source == MA_PAINT_LAYER_SOURCE_TEXT && row.text_decal != nullptr &&
           !BLI_uuid_is_nil(row.text_decal->bend_curve_row) &&
           BLI_uuid_equal(row.text_decal->bend_curve_row, curve_row.marker);
  };
  BKE_paint_layers_foreach(
      ma, [&](const MaterialPaintLayer &layer, const MaterialPaintLayer * /*parent*/) -> bool {
        for (const MaterialPaintLayer &effect : layer.effects) {
          if (row_matches(effect)) {
            found = &effect;
            return false;
          }
        }
        for (const MaterialPaintLayer &item : layer.mask_stack) {
          if (row_matches(item)) {
            found = &item;
            return false;
          }
        }
        return true;
      });
  return found;
}

bool BKE_paint_layers_text_decal_bend_row_set(Material &ma,
                                              MaterialPaintLayer &text_row,
                                              const bUUID &new_row)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  MaterialPaintLayer *owner = text_decal_owner_row(ma, text_row);
  if (text_row.text_decal == nullptr || text_row.source != MA_PAINT_LAYER_SOURCE_TEXT ||
      owner == nullptr)
  {
    return false;
  }
  if (!ID_IS_EDITABLE(&ma.id)) {
    return false;
  }
  const MaterialPaintLayer *bound_curve = nullptr;
  if (!BLI_uuid_is_nil(new_row)) {
    for (const MaterialPaintLayer &effect : owner->effects) {
      if (effect.curve_patch != nullptr && BLI_uuid_equal(effect.marker, new_row)) {
        bound_curve = &effect;
        break;
      }
    }
    if (bound_curve == nullptr) {
      return false;
    }
  }
  if (BLI_uuid_equal(text_row.text_decal->bend_curve_row, new_row)) {
    return true;
  }
  if (bound_curve != nullptr) {
    /* The curve's own Space is the source of truth, so binding it also puts the decal in the Space
     * that reads it: a 2D curve is canvas (mesh) UV and the text becomes Canvas, a 3D curve is
     * object space and the text becomes Projected. The user sees the bend as soon as an effect is
     * picked, instead of a still-straight text under a curve authored in another space. */
    BKE_paint_layers_text_decal_bend_space_sync(
        ma,
        text_row,
        bound_curve->curve_patch->stored_space == MA_CURVE_PATCH_SPACE_2D);
  }
  /* No user is taken: the marker only names the row, and a deleted row stops resolving. */
  text_row.text_decal->bend_curve_row = new_row;
  /* Unbinding leaves the pinned painted object with nothing to place; release it. A later bind
   * pins the object the operator works on again. */
  if (bound_curve == nullptr) {
    BKE_paint_layers_text_decal_bend_painted_object_set(ma, text_row, nullptr);
  }
  /* The layout changed wholesale: the row is rebuilt, and the next refresh re-bakes the raster
   * from the same text, bent along the new curve or straight again. */
  BKE_paint_layers_tag_edited(ma);
  return true;
}

bool BKE_paint_layers_text_decal_bend_painted_object_set(Material &ma,
                                                         MaterialPaintLayer &text_row,
                                                         Object *object)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (text_row.text_decal == nullptr || text_row.source != MA_PAINT_LAYER_SOURCE_TEXT ||
      text_decal_owner_row(ma, text_row) == nullptr)
  {
    return false;
  }
  if (!ID_IS_EDITABLE(&ma.id)) {
    return false;
  }
  if (object != nullptr && object->type != OB_MESH) {
    return false;
  }
  if (text_row.text_decal->bend_painted_object == object) {
    return false;
  }
  if (text_row.text_decal->bend_painted_object != nullptr) {
    id_us_min(&text_row.text_decal->bend_painted_object->id);
  }
  text_row.text_decal->bend_painted_object = object;
  if (object != nullptr) {
    id_us_plus(&object->id);
  }
  BKE_paint_layers_tag_edited(ma);
  return true;
}

bool BKE_paint_layers_text_decal_bend_enabled_set(Material &ma,
                                                  MaterialPaintLayer &text_row,
                                                  const bool enabled)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (text_row.text_decal == nullptr || text_row.source != MA_PAINT_LAYER_SOURCE_TEXT ||
      text_decal_owner_row(ma, text_row) == nullptr)
  {
    return false;
  }
  if (!ID_IS_EDITABLE(&ma.id)) {
    return false;
  }
  if ((text_row.text_decal->bend_enabled != 0) == enabled) {
    return false;
  }
  text_row.text_decal->bend_enabled = enabled ? 1 : 0;
  if (enabled) {
    /* Turning the bend on is also the moment the decal has to read the curve in its own Space: a
     * file or a binding made while the toggle was off may still hold the other one. */
    const MaterialPaintLayer *curve_row = BKE_paint_layers_text_decal_bend_row_get(ma, text_row);
    if (curve_row != nullptr && curve_row->curve_patch != nullptr) {
      BKE_paint_layers_text_decal_bend_space_sync(
          ma,
          text_row,
          curve_row->curve_patch->stored_space == MA_CURVE_PATCH_SPACE_2D);
    }
  }
  /* The flag is part of the raster's identity: the next refresh lays the text along the curve or
   * straight again, keeping the curve and its row untouched. */
  BKE_paint_layers_tag_edited(ma);
  return true;
}

bool BKE_paint_layers_text_decal_position_locked(const Material &ma,
                                                 const MaterialPaintLayer &row)
{
  if (row.source != MA_PAINT_LAYER_SOURCE_TEXT || row.text_decal == nullptr ||
      row.text_decal->bend_enabled == 0)
  {
    return false;
  }
  const MaterialPaintLayer *bend_row = BKE_paint_layers_text_decal_bend_row_get(ma, row);
  if (bend_row == nullptr || bend_row->curve_patch == nullptr) {
    return false;
  }
  /* A curve stored in the raster's own UV only bends the text inside the raster: the projection
   * frame still places that raster on the surface, so the frame controls stay live. Only a legacy
   * object-space curve decides where on the surface the text sits. */
  return bend_row->curve_patch->stored_space != MA_CURVE_PATCH_SPACE_2D;
}

int BKE_paint_layers_text_decal_size_get(const MaterialPaintLayerText &payload)
{
  if (payload.size <= 0) {
    return MA_PAINT_LAYER_TEXT_SIZE_DEFAULT;
  }
  return std::clamp(
      payload.size, int(MA_PAINT_LAYER_TEXT_SIZE_MIN), int(MA_PAINT_LAYER_TEXT_SIZE_MAX));
}

int BKE_paint_layers_text_decal_size_step(const MaterialPaintLayerText &payload, const int direction)
{
  const int current = BKE_paint_layers_text_decal_size_get(payload);
  if (direction > 0) {
    int next = MA_PAINT_LAYER_TEXT_SIZE_MIN;
    while (next <= current && next < MA_PAINT_LAYER_TEXT_SIZE_MAX) {
      next *= 2;
    }
    return next;
  }
  int next = MA_PAINT_LAYER_TEXT_SIZE_MAX;
  while (next >= current && next > MA_PAINT_LAYER_TEXT_SIZE_MIN) {
    next /= 2;
  }
  return next;
}

/**
 * The channel a content filter should start in. An owner with exactly one live channel in the
 * material's set has no choice to make: a Fill created for a dropped Roughness map, or a Paint row
 * the user narrowed to one channel, must not get a filter that silently works in Base Color too.
 * Returns -1 for no owner channel or several, where the caller keeps its first-of-the-set rule.
 */
static int paint_layer_filter_owner_channel(const Material &ma, const MaterialPaintLayer &owner)
{
  int found = -1;
  int count = 0;
  for (int i = 0; i < owner.channels_num; i++) {
    const MaterialPaintLayerChannel &record = owner.channels[i];
    if (!paint_layer_channel_live(&record) ||
        !BKE_paint_layers_channel_in_set(ma, eMaterialPaintChannel(record.channel)))
    {
      continue;
    }
    found = record.channel;
    count++;
  }
  return (count == 1) ? found : -1;
}

/**
 * The starting values of a transform effect, whether it hangs on a row's content or sits in its
 * mask: both read the same mapping struct, so a new one starts the same way in either place.
 */
static void paint_layer_transform_defaults_init(MaterialPaintLayer &effect)
{
  if (effect.kind_subtype == MA_PAINT_LAYER_FILTER_TRANSFORM) {
    /* The pivot of a Transform Mapping lives in the mirror center the DNA starts at the canvas
     * middle; it starts at the UV origin instead, where the unpivoted `S * R * uv + offset` of
     * the row's own mapping turns, until the user moves it. */
    zero_v2(effect.mapping.mirror_center);
  }
  if (effect.kind_subtype == MA_PAINT_LAYER_FILTER_MIRROR) {
    /* A Mirror is all fold: with the fold off and no axis it would lay nothing and expose no
     * center to drag, so it starts folding U about the middle of the canvas. */
    effect.mapping.flag |= MA_PAINT_LAYER_MAPPING_MIRROR_U | MA_PAINT_LAYER_MAPPING_MIRROR_ENABLED;
  }
}

MaterialPaintLayer *BKE_paint_layers_filter_add(Material &ma,
                                                MaterialPaintLayer *owner,
                                                const eMaterialPaintLayerFilter filter,
                                                const char *name)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return nullptr;
  }
  const PaintLayerKindInfo *kind = paint_layer_kind_find(MA_PAINT_LAYER_SOURCE_FILTER, filter);
  /* A map-coverage kind is only allowed as a mask item, so it can never be added as a content
   * correction; the role table is the one place the rule lives. */
  if (kind == nullptr || !paint_layer_in_stack(ma, owner) ||
      (kind->allowed_roles & paint_layer_role_bit(MA_PAINT_LAYER_ROLE_EFFECT)) == 0)
  {
    return nullptr;
  }
  /* A Smart Filter definition member takes no effects of its own: the member IS the effect the
   * chain unfolds, and the unfolding reads its kind and payloads alone, so another effect hung on
   * it sits unread. The owner is a stack row here (checked above), which is the shape the member
   * predicate may be asked on; the RNA layer reports the contract to a script this refuses. */
  if (BKE_paint_layers_asset_row_is_definition_member(*owner)) {
    return nullptr;
  }
  /* A transform effect moves the maps its owner reads: only a row that lays or reads content of
   * its own takes one, and the owner's own kind is the one place that rule lives. */
  if ((kind->flags & PAINT_LAYER_KIND_TRANSFORMS_INPUT) != 0 &&
      !BKE_paint_layers_transform_input_supported(*owner))
  {
    return nullptr;
  }
  MaterialPaintLayer *effect = paint_layer_alloc(ma, name != nullptr ? name : kind->name);
  effect->role = MA_PAINT_LAYER_ROLE_EFFECT;
  effect->source = MA_PAINT_LAYER_SOURCE_FILTER;
  effect->kind_subtype = filter;
  paint_layer_kind_params_init(*effect);
  BLI_addtail(&owner->effects, effect);
  /* A transform effect carries no channel records: it moves the UV every map its owner reads
   * (#PAINT_LAYER_KIND_TRANSFORMS_INPUT), so a record would promise a per-channel choice the kind
   * cannot make. */
  if (paint_layer_kind_transforms_input(*effect)) {
    paint_layer_transform_defaults_init(*effect);
    BKE_paint_layers_tag_edited(ma);
    return effect;
  }
  /* Linked first, as the record is added through the ownership check. An owner narrowed to one
   * channel gives the filter that channel; otherwise it starts working in the first channel of the
   * material's set (Base Color unless the user removed it), and the others are switched on like a
   * layer's. */
  const int owner_channel = paint_layer_filter_owner_channel(ma, *owner);
  if (paint_layer_effect_reads_height(*effect)) {
    /* It lays a normal from the row's Height whatever channel the owner is narrowed to: Normal is
     * the only channel it works in, so it is the one record it starts with. */
    BKE_paint_layers_channel_add(ma, effect, PAINT_MATERIAL_CHANNEL_NORMAL);
  }
  else if (owner_channel >= 0) {
    BKE_paint_layers_channel_add(ma, effect, eMaterialPaintChannel(owner_channel));
  }
  else {
    const uint32_t set = BKE_paint_layers_channel_set_mask_get(ma);
    for (const int channel : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
      if ((set & (uint32_t(1) << channel)) != 0) {
        BKE_paint_layers_channel_add(ma, effect, eMaterialPaintChannel(channel));
        break;
      }
    }
  }
  /* A kind whose output stays colour-only consumes the channel it reads: its own record is the
   * input's switch, added beside the output ones, so the effect is born working rather than
   * laying nothing until the user finds the hidden switch. A kind that lays the channel it reads
   * (a Height To Normal) keeps its input in the row's content, which needs no record of the
   * effect's own. */
  if (const int reads = paint_layer_effect_reads_channel(*effect);
      reads >= 0 && paint_layer_kind_writes_only_colour_channels(*effect))
  {
    BKE_paint_layers_channel_add(ma, effect, eMaterialPaintChannel(reads));
  }
  BKE_paint_layers_tag_edited(ma);
  return effect;
}

/**
 * Release the bake of every reader whose point no longer resolves (the point or a source row was
 * deleted, or the reference became invalid): a cache for a slice that cannot be shown is stale by
 * definition, and its maps would otherwise keep the row alive in a later plan pass.
 */
void paint_layer_anchor_point_release_broken_bakes(Material &ma)
{
  Vector<MaterialPaintLayer *> broken;
  BKE_paint_layers_foreach(
      ma, [&](MaterialPaintLayer &row, MaterialPaintLayer * /*parent*/) -> bool {
        const auto consider = [&](MaterialPaintLayer &candidate) {
          if (!paint_layer_kind_reads_anchor_point(candidate) || candidate.bake == nullptr) {
            return;
          }
          const PaintLayerAnchorPointRef ref = paint_layer_anchor_point_resolve(ma, candidate);
          if (ref.issue != PaintLayerAnchorPointIssue::None) {
            broken.append(&candidate);
          }
        };
        consider(row);
        for (MaterialPaintLayer &effect : row.effects) {
          consider(effect);
        }
        for (MaterialPaintLayer &item : row.mask_stack) {
          consider(item);
        }
        return true;
      });
  for (MaterialPaintLayer *reader : broken) {
    BKE_paint_layers_bake_clear(ma, *reader);
  }
}

bool BKE_paint_layers_correction_remove(Material &ma, MaterialPaintLayer *effect)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (effect == nullptr) {
    return false;
  }
  MaterialPaintLayer *owner = BKE_paint_layers_correction_owner(ma, *effect);
  if (owner == nullptr) {
    return false;
  }
  if (!BLI_uuid_is_nil(ma.active_layer_marker) &&
      BLI_uuid_equal(ma.active_layer_marker, effect->marker))
  {
    ma.active_layer_marker = {};
  }
  paint_layer_release_users(*effect);
  BLI_remlink(&owner->effects, effect);
  BKE_material_paint_layer_free(effect);
  paint_layers_bake_tile_indices_clear_all(ma);
  paint_layer_anchor_point_release_broken_bakes(ma);
  BKE_paint_layers_tag_edited(ma);
  return true;
}

bool BKE_paint_layers_remove(Material &ma, MaterialPaintLayer *layer)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_in_stack(ma, layer)) {
    return false;
  }
  /* A Smart Filter definition member is the chain's saved correction, held at the definition's
   * stack root for the material's whole life: removing it would take a member out of the chain
   * every instance unfolds, behind the asset's back. The definition is edited by saving a new one
   * from a working material, not by unstacking this one; the RNA layer reports the contract to a
   * script this refuses. */
  if (BKE_paint_layers_asset_row_is_definition_member(*layer)) {
    return false;
  }

  /* The cursor is cleared when it names the row or anything freed with it. */
  if (!BLI_uuid_is_nil(ma.active_layer_marker) &&
      BKE_paint_layers_subtree_contains(*layer, ma.active_layer_marker))
  {
    ma.active_layer_marker = {};
  }

  paint_layer_release_users(*layer);
  BLI_remlink(BKE_paint_layers_owner_list(ma, *layer), layer);
  BKE_material_paint_layer_free(layer);
  paint_layers_bake_tile_indices_clear_all(ma);
  paint_layer_anchor_point_release_broken_bakes(ma);

  BKE_paint_layers_tag_edited(ma);
  /* An emptied stack of a converted material keeps its mode: the regeneration builds the
   * pass-through tree (every `Source <channel>` straight to its `Result`), so the graph's channels
   * reach the Principled unchanged, and the next row layers over them again. Handing the links
   * back here would be a silent half-revert; #BKE_paint_layers_revert_to_plain is the way out. */
  return true;
}

MaterialPaintLayer *BKE_paint_layers_mask_base(MaterialPaintLayer &layer)
{
  for (MaterialPaintLayer &item : layer.mask_stack) {
    if ((item.flag & MA_PAINT_LAYER_MASK_BASE) != 0) {
      return &item;
    }
  }
  return nullptr;
}

const MaterialPaintLayer *BKE_paint_layers_mask_base(const MaterialPaintLayer &layer)
{
  for (const MaterialPaintLayer &item : layer.mask_stack) {
    if ((item.flag & MA_PAINT_LAYER_MASK_BASE) != 0) {
      return &item;
    }
  }
  return nullptr;
}

float BKE_paint_layers_mask_constant(const MaterialPaintLayer &item)
{
  const MaterialPaintLayerChannel *record = paint_layer_channel_find(
      item, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  return (record != nullptr) ? paint_layer_mask_constant(*record) : 1.0f;
}

MaterialPaintLayer *BKE_paint_layers_mask_add(Material &ma,
                                              MaterialPaintLayer *layer,
                                              const float value)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return nullptr;
  }
  if (!paint_layer_in_stack(ma, layer) || BKE_paint_layers_mask_base(*layer) != nullptr) {
    return nullptr;
  }
  /* A Smart Filter definition member takes no mask: the unfolding reads the member's kind and
   * payloads alone, so a mask built under it would fold nowhere and sit unread. The layer is a
   * stack row here (checked above), which is the shape the member predicate may be asked on; the
   * RNA layer reports the contract to a script this refuses. */
  if (BKE_paint_layers_asset_row_is_definition_member(*layer)) {
    return nullptr;
  }
  /* The base mask is a constant item with the Multiply blend, so the row's coverage starts at
   * `F = value`. Its Base Color record holds the constant (opaque grey) until a stroke gives the
   * item a map; the item itself is never a row of the stack. */
  MaterialPaintLayer *item = paint_layer_alloc(ma, "Mask");
  item->role = MA_PAINT_LAYER_ROLE_MASK_ITEM;
  item->source = MA_PAINT_LAYER_SOURCE_CONSTANT;
  item->blend = MA_PAINT_LAYER_BLEND_MULTIPLY;
  item->flag = MA_PAINT_LAYER_ENABLED | MA_PAINT_LAYER_MASK_BASE;
  item->channels = MEM_new_array<MaterialPaintLayerChannel>(1, __func__);
  item->channels_num = 1;
  MaterialPaintLayerChannel &record = item->channels[0];
  record.channel = PAINT_MATERIAL_CHANNEL_BASE_COLOR;
  record.state = MA_PAINT_LAYER_CHANNEL_ENABLED;
  record.image = nullptr;
  record.gradient_ramp = nullptr;
  const float gray = clamp_f(value, 0.0f, 1.0f);
  record.value[0] = record.value[1] = record.value[2] = gray;
  record.value[3] = 1.0f;
  BLI_addhead(&layer->mask_stack, item);

  BKE_paint_layers_tag_edited(ma);
  return item;
}

MaterialPaintLayer *BKE_paint_layers_mask_add_image(Material &ma,
                                                   MaterialPaintLayer &layer,
                                                   Image &image)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return nullptr;
  }
  if (!paint_layer_in_stack(ma, &layer) || BKE_paint_layers_mask_base(layer) != nullptr) {
    return nullptr;
  }
  /* Add White Mask first: the base shows the row everywhere, and the correction over it is what
   * lays the texture's coverage -- the same pair the Outliner's drop of an image makes. */
  if (BKE_paint_layers_mask_add(ma, &layer, 1.0f) == nullptr) {
    return nullptr;
  }
  /* Named after the image, without its file extension, so the row says which texture it reads. */
  char name[MAX_NAME];
  STRNCPY(name, image.id.name + 2);
  BLI_path_extension_strip(name);
  MaterialPaintLayer *item = BKE_paint_layers_mask_item_add(
      ma, &layer, MA_PAINT_LAYER_SOURCE_CONSTANT, name);
  if (item == nullptr ||
      !BKE_paint_layers_channel_set_image(ma, item, PAINT_MATERIAL_CHANNEL_BASE_COLOR, &image))
  {
    /* A mask left behind by a refused assignment would read as a silent add. */
    if (item != nullptr) {
      BKE_paint_layers_mask_item_remove(ma, item);
    }
    BKE_paint_layers_mask_remove(ma, &layer);
    return nullptr;
  }
  return item;
}

MaterialPaintLayer *BKE_paint_layers_mask_item_owner(Material &ma, const MaterialPaintLayer &item)
{
  /* The shared read answers for both roles; an effect must not look like a mask item, or a move
   * would unlink it from a mask stack it was never in. */
  if (item.role != MA_PAINT_LAYER_ROLE_MASK_ITEM) {
    return nullptr;
  }
  /* The read answers a row of this same mutable stack, so aliasing it back is safe. */
  return const_cast<MaterialPaintLayer *>(paint_layers_content_owner_read(ma, item));
}

const MaterialPaintLayer *BKE_paint_layers_mask_item_owner(const Material &ma,
                                                           const MaterialPaintLayer &item)
{
  /* Only a mask item has a mask owner: an effect shares the read but not the answer. */
  if (item.role != MA_PAINT_LAYER_ROLE_MASK_ITEM) {
    return nullptr;
  }
  return paint_layers_content_owner_read(ma, item);
}

MaterialPaintLayer *BKE_paint_layers_mask_item_add(Material &ma,
                                                   MaterialPaintLayer *layer,
                                                   const eMaterialPaintLayerSource source,
                                                   const char *name,
                                                   const float value)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return nullptr;
  }
  /* A correction lays over the base mask, so there has to be one; making it is the caller's call
   * (the Add policy does, white). */
  if (!paint_layer_in_stack(ma, layer) || BKE_paint_layers_mask_base(*layer) == nullptr) {
    return nullptr;
  }
  /* A Smart Filter definition member takes no mask corrections: the unfolding reads the member's
   * kind and payloads alone, so an item hung on its mask would fold nowhere and sit unread. The
   * layer is a stack row here (checked above), which is the shape the member predicate may be
   * asked on; the RNA layer reports the contract to a script this refuses. */
  if (BKE_paint_layers_asset_row_is_definition_member(*layer)) {
    return nullptr;
  }
  if (!ELEM(source,
            MA_PAINT_LAYER_SOURCE_IMAGE,
            MA_PAINT_LAYER_SOURCE_CONSTANT,
            MA_PAINT_LAYER_SOURCE_GENERATOR))
  {
    return nullptr;
  }
  const bool fill = source == MA_PAINT_LAYER_SOURCE_CONSTANT;
  const bool generates = source == MA_PAINT_LAYER_SOURCE_GENERATOR;
  MaterialPaintLayer *item = paint_layer_alloc(ma,
                                               name != nullptr ? name :
                                                                 (fill      ? "Mask Fill" :
                                                                  generates ? "Mask Gradient" :
                                                                              "Mask Paint"));
  item->role = MA_PAINT_LAYER_ROLE_MASK_ITEM;
  item->source = source;
  /* Mix: the correction says what the coverage is where it covers, rather than scaling it as the
   * base does. The blend is the item's own setting, like a row's. */
  item->blend = MA_PAINT_LAYER_BLEND_MIX;
  item->flag = MA_PAINT_LAYER_ENABLED;
  item->channels = MEM_new_array<MaterialPaintLayerChannel>(1, __func__);
  item->channels_num = 1;
  MaterialPaintLayerChannel &record = item->channels[0];
  record.channel = PAINT_MATERIAL_CHANNEL_BASE_COLOR;
  record.state = MA_PAINT_LAYER_CHANNEL_ENABLED;
  record.image = nullptr;
  record.gradient_ramp = nullptr;
  record.flag = 0;
  if (fill) {
    const float gray = clamp_f(value, 0.0f, 1.0f);
    record.value[0] = record.value[1] = record.value[2] = gray;
    record.value[3] = 1.0f;
  }
  else if (generates) {
    /* The ramp supplies the grey; the record is only the structural Base Color switch, kept
     * opaque white so an old reader sees an un-hidden item. The subtype is named because the
     * generator category has one member; a second generator takes the choice here. */
    record.value[0] = record.value[1] = record.value[2] = record.value[3] = 1.0f;
    item->kind_subtype = MA_PAINT_LAYER_GENERATOR_GRADIENT;
  }
  /* A Paint item starts transparent: with no map it lays nothing, and its first map starts empty,
   * so a fresh item changes no pixel. */
  BLI_addtail(&layer->mask_stack, item);
  if (generates) {
    BKE_paint_layers_gradient_ensure(*item);
  }

  BKE_paint_layers_tag_edited(ma);
  return item;
}

MaterialPaintLayer *BKE_paint_layers_mask_filter_add(Material &ma,
                                                     MaterialPaintLayer *layer,
                                                     const eMaterialPaintLayerFilter filter,
                                                     const char *name)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return nullptr;
  }
  const PaintLayerKindInfo *kind = paint_layer_kind_find(MA_PAINT_LAYER_SOURCE_FILTER, filter);
  if (kind == nullptr || !paint_layer_in_stack(ma, layer) ||
      BKE_paint_layers_mask_base(*layer) == nullptr ||
      (kind->allowed_roles & paint_layer_role_bit(MA_PAINT_LAYER_ROLE_MASK_ITEM)) == 0)
  {
    return nullptr;
  }
  /* A Smart Filter definition member takes no mask filter: the unfolding reads the member's kind
   * and payloads alone, so a filter hung on its mask would fold nowhere and sit unread -- a silent
   * corruption of the definition the asset owns. The layer is a stack row here (checked above),
   * which is the shape the member predicate may be asked on; the RNA layer reports the contract to
   * a script this refuses. */
  if (BKE_paint_layers_asset_row_is_definition_member(*layer)) {
    return nullptr;
  }
  MaterialPaintLayer *item = paint_layer_alloc(ma, name != nullptr ? name : kind->name);
  item->role = MA_PAINT_LAYER_ROLE_MASK_ITEM;
  item->source = MA_PAINT_LAYER_SOURCE_FILTER;
  item->kind_subtype = filter;
  item->flag = MA_PAINT_LAYER_ENABLED;
  paint_layer_kind_params_init(*item);
  /* A transform item moves the grey the mask has built up to it, so the base mask above is the
   * whole of what it needs (checked above); it owns no channel record, like the CPU effects. */
  if (paint_layer_kind_transforms_input(*item)) {
    paint_layer_transform_defaults_init(*item);
  }
  BLI_addtail(&layer->mask_stack, item);
  if (paint_layer_kind_is_map_coverage(*item)) {
    /* The Base Color record is structural: it holds the map the operator samples, with no user
     * channel switch. It starts with no map, so the item matches nothing until one is assigned. */
    if (MaterialPaintLayerChannel *record = BKE_paint_layers_channel_add(
            ma, item, PAINT_MATERIAL_CHANNEL_BASE_COLOR))
    {
      /* Its value is the Gradient output scale; start at one, the White result, so switching the
       * output to Gradient does not black the mask out before the user moves the slider. */
      const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
      copy_v4_v4(record->value, white);
    }
  }

  BKE_paint_layers_tag_edited(ma);
  return item;
}

MaterialPaintLayer *BKE_paint_layers_mask_material_add(Material &ma,
                                                       MaterialPaintLayer *layer,
                                                       const char *name,
                                                       Material *source)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return nullptr;
  }
  /* The same pair check a Material row has, so the descriptions stay acyclic. */
  if (!paint_layer_in_stack(ma, layer) || BKE_paint_layers_mask_base(*layer) == nullptr ||
      source == nullptr || BKE_paint_layers_material_depends_on(*source, ma))
  {
    return nullptr;
  }
  const PaintLayerKindInfo *kind = paint_layer_kind_find(MA_PAINT_LAYER_SOURCE_MATERIAL, 0);
  if (kind == nullptr ||
      (kind->allowed_roles & paint_layer_role_bit(MA_PAINT_LAYER_ROLE_MASK_ITEM)) == 0)
  {
    return nullptr;
  }
  MaterialPaintLayer *item = paint_layer_alloc(ma, name != nullptr ? name : "Material Mask");
  item->role = MA_PAINT_LAYER_ROLE_MASK_ITEM;
  item->source = MA_PAINT_LAYER_SOURCE_MATERIAL;
  item->flag = MA_PAINT_LAYER_ENABLED;
  /* It owns no channel records: its grey is the mean of its source's Base Color. */
  item->material = source;
  id_us_plus(&source->id);
  BLI_addtail(&layer->mask_stack, item);
  BKE_paint_layers_tag_edited(ma);
  return item;
}

bool BKE_paint_layers_mask_item_remove(Material &ma, MaterialPaintLayer *item)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (item == nullptr || (item->flag & MA_PAINT_LAYER_MASK_BASE) != 0) {
    return false;
  }
  MaterialPaintLayer *owner = BKE_paint_layers_mask_item_owner(ma, *item);
  if (owner == nullptr) {
    return false;
  }
  /* The row stays the one being worked on, so a stroke in Mask mode lands on its base mask. */
  if (BLI_uuid_equal(ma.active_layer_marker, item->marker)) {
    ma.active_layer_marker = owner->marker;
  }
  paint_layer_release_users(*item);
  BLI_remlink(&owner->mask_stack, item);
  BKE_material_paint_layer_free(item);
  paint_layers_bake_tile_indices_clear_all(ma);
  paint_layer_anchor_point_release_broken_bakes(ma);
  BKE_paint_layers_tag_edited(ma);
  return true;
}

/** Whether \a item is a Color ID mask item owned by \a ma (the only kind that has id_colors). */
static bool paint_layer_map_coverage_item_owned(const Material &ma,
                                                const MaterialPaintLayer *item)
{
  return item != nullptr && item->role == MA_PAINT_LAYER_ROLE_MASK_ITEM &&
         paint_layer_kind_is_map_coverage(*item) &&
         item->kind_subtype == MA_PAINT_LAYER_FILTER_COLOR_ID && paint_layer_owned(ma, item);
}

MaterialPaintLayerIdColor *BKE_paint_layers_id_color_add(Material &ma,
                                                         MaterialPaintLayer *item,
                                                         const float color[3])
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return nullptr;
  }
  if (!paint_layer_map_coverage_item_owned(ma, item)) {
    return nullptr;
  }
  MaterialPaintLayerIdColor *record = MEM_new<MaterialPaintLayerIdColor>(__func__);
  copy_v3_v3(record->color, color);
  record->flag = MA_PAINT_LAYER_ID_COLOR_ENABLED;
  /* New colours go on top of the list: the UI shows the newest first. */
  BLI_addhead(&item->id_colors, record);
  BKE_paint_layers_tag_edited(ma);
  return record;
}

bool BKE_paint_layers_id_color_remove(Material &ma,
                                      MaterialPaintLayer *item,
                                      MaterialPaintLayerIdColor *color)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_map_coverage_item_owned(ma, item) || color == nullptr ||
      BLI_findindex(&item->id_colors, color) == -1)
  {
    return false;
  }
  BLI_remlink(&item->id_colors, color);
  MEM_delete(color);
  BKE_paint_layers_tag_edited(ma);
  return true;
}

bool BKE_paint_layers_id_color_set_enabled(Material &ma,
                                           MaterialPaintLayer *item,
                                           MaterialPaintLayerIdColor *color,
                                           const bool enabled)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_map_coverage_item_owned(ma, item) || color == nullptr ||
      BLI_findindex(&item->id_colors, color) == -1)
  {
    return false;
  }
  /* Which colours take part is an input the graph reads, not a node: a value edit, no rebuild. */
  SET_FLAG_FROM_TEST(color->flag, enabled, MA_PAINT_LAYER_ID_COLOR_ENABLED);
  BKE_paint_layers_tag_value_edited(ma);
  return true;
}

bool BKE_paint_layers_id_color_set_color(Material &ma,
                                         MaterialPaintLayer *item,
                                         MaterialPaintLayerIdColor *color,
                                         const float value[3])
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_map_coverage_item_owned(ma, item) || color == nullptr ||
      BLI_findindex(&item->id_colors, color) == -1)
  {
    return false;
  }
  copy_v3_v3(color->color, value);
  BKE_paint_layers_tag_value_edited(ma);
  return true;
}

bool BKE_paint_layers_id_color_set_tolerance(Material &ma,
                                             MaterialPaintLayer *item,
                                             MaterialPaintLayerIdColor *color,
                                             const float tolerance)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_map_coverage_item_owned(ma, item) || color == nullptr ||
      BLI_findindex(&item->id_colors, color) == -1)
  {
    return false;
  }
  color->tolerance = clamp_f(tolerance, 0.0f, 1.0f);
  BKE_paint_layers_tag_value_edited(ma);
  return true;
}

void BKE_paint_layers_map_coverage_image_use_data(Main &bmain, Image &image)
{
  const char *data_name = IMB_colormanagement_role_colorspace_name_get(COLOR_ROLE_DATA);
  if (data_name == nullptr || STREQ(image.colorspace_settings.name, data_name)) {
    return;
  }
  /* The ID Map is compared texel by texel against stored colours: an sRGB or filmic decode would
   * change the values the shader, the CPU mask and the picker read, so it is read as data. */
  STRNCPY(image.colorspace_settings.name, data_name);
  BKE_image_signal(&bmain, &image, nullptr, IMA_SIGNAL_COLORMANAGE);
}

/**
 * Make \a image read as data when a map of it lands on a scalar \a channel of a row.
 *
 * This is the guardrail, not the driver: the caller (the RNA image set) runs it only when the
 * record's image really changed, and never on an image another record of the same material reads
 * with a colour encoding -- the no-bake spec-gloss set has the same image under the Specular
 * record as the F0 colour and under the Roughness record as the glossiness, so flipping it to data
 * for one would bend the F0 the other reads. A same-material second user the caller can see; a
 * foreign one is the user's own colorspace choice.
 */
void BKE_paint_layers_channel_map_use_data(Main &bmain,
                                           Image &image,
                                           const eMaterialPaintChannel channel)
{
  if (BKE_paint_material_channel_info(channel).is_color) {
    return;
  }
  /* A Specular map may be the specular colour (the F0 map encoding), which is a colour and has to
   * keep its colour space -- forcing it to data would read the F0 through a raw sRGB triple and
   * saturate the level. A level map the user wants as data sets it in the channel's own menu. */
  if (channel == PAINT_MATERIAL_CHANNEL_SPECULAR) {
    return;
  }
  const char *data_name = IMB_colormanagement_role_colorspace_name_get(COLOR_ROLE_DATA);
  if (data_name == nullptr || STREQ(image.colorspace_settings.name, data_name)) {
    return;
  }
  /* A scalar channel reads data: an sRGB decode would bend every value before the stack -- and
   * before an encoding's inversion -- sees it, the quiet error a glossiness map dropped on
   * Roughness makes. The map becomes Non-Color, the way the specular converter writes its maps. */
  STRNCPY(image.colorspace_settings.name, data_name);
  BKE_image_signal(&bmain, &image, nullptr, IMA_SIGNAL_COLORMANAGE);
}

float BKE_paint_layers_coverage_tolerance_get(const MaterialPaintLayer &item)
{
  return paint_layer_kind_param_get(item, PAINT_LAYER_COVERAGE_TOLERANCE);
}

float BKE_paint_layers_coverage_softness_get(const MaterialPaintLayer &item)
{
  return paint_layer_kind_param_get(item, PAINT_LAYER_COVERAGE_SOFTNESS);
}

bool BKE_paint_layers_mask_item_is_inverted(const MaterialPaintLayer &item)
{
  return paint_layer_mask_item_inverted(item);
}

bool BKE_paint_layers_mask_item_is_gradient(const MaterialPaintLayer &item)
{
  return (item.flag & MA_PAINT_LAYER_MASK_ITEM_GRADIENT) != 0;
}

bool BKE_paint_layers_mask_item_set_gradient(Material &ma,
                                             MaterialPaintLayer *item,
                                             const bool gradient)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_map_coverage_item_owned(ma, item)) {
    return false;
  }
  /* The output scale is a value the graph reads, not a node: a value edit, no rebuild. */
  SET_FLAG_FROM_TEST(item->flag, gradient, MA_PAINT_LAYER_MASK_ITEM_GRADIENT);
  BKE_paint_layers_tag_value_edited(ma);
  return true;
}

bool BKE_paint_layers_mask_item_is_color_id_advanced(const MaterialPaintLayer &item)
{
  return (item.flag & MA_PAINT_LAYER_MASK_ITEM_COLOR_ID_ADVANCED) != 0;
}

bool BKE_paint_layers_mask_item_set_color_id_advanced(Material &ma,
                                                      MaterialPaintLayer *item,
                                                      const bool advanced)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_map_coverage_item_owned(ma, item) ||
      item->kind_subtype != MA_PAINT_LAYER_FILTER_COLOR_ID)
  {
    return false;
  }
  if (BKE_paint_layers_mask_item_is_color_id_advanced(*item) == advanced) {
    return true;
  }
  /* Each colour grows its own tolerance input, so the graph's shape changes. */
  SET_FLAG_FROM_TEST(item->flag, advanced, MA_PAINT_LAYER_MASK_ITEM_COLOR_ID_ADVANCED);
  BKE_paint_layers_tag_edited(ma);
  return true;
}

bool BKE_paint_layers_mask_item_is_alpha_background(const MaterialPaintLayer &item)
{
  return (item.flag & MA_PAINT_LAYER_MASK_ITEM_ALPHA_BACKGROUND) != 0;
}

bool BKE_paint_layers_mask_item_set_alpha_background(Material &ma,
                                                     MaterialPaintLayer *item,
                                                     const bool alpha_background)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_map_coverage_item_owned(ma, item)) {
    return false;
  }
  SET_FLAG_FROM_TEST(item->flag, alpha_background, MA_PAINT_LAYER_MASK_ITEM_ALPHA_BACKGROUND);
  BKE_paint_layers_tag_value_edited(ma);
  return true;
}

float BKE_paint_layers_mask_item_output_value(const MaterialPaintLayer &item)
{
  if (item.role != MA_PAINT_LAYER_ROLE_MASK_ITEM || !paint_layer_kind_is_map_coverage(item) ||
      !paint_layer_mask_item_gradient(item))
  {
    return 1.0f;
  }
  const MaterialPaintLayerChannel *record = paint_layer_map_coverage_record(item);
  return (record != nullptr) ? paint_layer_mask_constant(*record) : 1.0f;
}

float BKE_paint_layers_mask_contrast_get(const MaterialPaintLayer &item)
{
  /* A stored offset of zero (every file written before the option) is the identity; a value a
   * hand-edited file pushed out of range is clamped to the setter's range. */
  return clamp_f(item.mask_contrast + 1.0f, 0.0f, 5.0f);
}

bool BKE_paint_layers_mask_contrast_set(Material &ma, MaterialPaintLayer *item, const float contrast)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_owned(ma, item) || item->role != MA_PAINT_LAYER_ROLE_MASK_ITEM) {
    return false;
  }
  const float offset = clamp_f(contrast, 0.0f, 5.0f) - 1.0f;
  if (item->mask_contrast == offset) {
    return true;
  }
  item->mask_contrast = offset;
  BKE_paint_layers_tag_value_edited(ma);
  return true;
}

float BKE_paint_layers_mask_contrast_apply(const float coverage, const float contrast)
{
  if (contrast == 1.0f) {
    /* The identity is kept bit-exact: the formula's subtract/add round-trip can move a float by
     * one ulp, and a file written before the option must composite exactly as it did. */
    return coverage;
  }
  return clamp_f((coverage - 0.5f) * contrast + 0.5f, 0.0f, 1.0f);
}

static const char *paint_layer_system_prop_string_get_from_group(const IDProperty *group,
                                                                 const char *key)
{
  if (group == nullptr || group->type != IDP_GROUP) {
    return nullptr;
  }
  const IDProperty *prop = IDP_GetPropertyFromGroup(group, key);
  if (prop == nullptr || prop->type != IDP_STRING) {
    return nullptr;
  }
  return IDP_string_get(prop);
}

const char *BKE_paint_layers_system_prop_string_get(const MaterialPaintLayer &row, const char *key)
{
  const IDProperty *root = row.system_properties;
  if (root == nullptr || root->type != IDP_GROUP) {
    return nullptr;
  }
  /* The container is the current format. A file written before it existed still has the key flat
   * in the root until Python migrates the row, and this reader runs before Python does. */
  const IDProperty *container = IDP_GetPropertyFromGroup(root, BKE_PAINT_LAYER_TYPE_GROUP);
  const char *value = paint_layer_system_prop_string_get_from_group(container, key);
  return value != nullptr ? value : paint_layer_system_prop_string_get_from_group(root, key);
}

float BKE_paint_layers_kind_param_get(const MaterialPaintLayer &item, const char *name)
{
  const int index = paint_layer_kind_param_index(item, name);
  /* A name the schema does not carry is a caller's typo, not a value: it would answer a silent
   * zero the parameter's real default could disagree with. */
  BLI_assert_msg(index >= 0, "unknown kind parameter name");
  return index >= 0 ? paint_layer_kind_param_get(item, index) : 0.0f;
}

bool BKE_paint_layers_normal_to_mask_params_get(const MaterialPaintLayer &item,
                                                PaintLayerNormalToMaskParams &r_params)
{
  const PaintLayerKindInfo *kind = paint_layer_kind_of(item);
  if (kind == nullptr ||
      eMaterialPaintLayerFilter(item.kind_subtype) != MA_PAINT_LAYER_FILTER_NORMAL_TO_MASK)
  {
    return false;
  }
  /* The schema bounds the mode, but a file may carry anything: an out-of-range one stands in as
   * the Height, the one answer the kernel has past its three fields. */
  const int mode_value = paint_layer_kind_param_int_get(item, PAINT_LAYER_NORMAL_TO_MASK_MODE);
  r_params.mode = (mode_value >= PAINT_LAYER_NORMAL_TO_MASK_HEIGHT &&
                   mode_value <= PAINT_LAYER_NORMAL_TO_MASK_SLOPE) ?
                      mode_value :
                      int(PAINT_LAYER_NORMAL_TO_MASK_HEIGHT);
  r_params.threshold = paint_layer_kind_param_get(item, PAINT_LAYER_NORMAL_TO_MASK_THRESHOLD);
  r_params.softness = paint_layer_kind_param_get(item, PAINT_LAYER_NORMAL_TO_MASK_SOFTNESS);
  return true;
}

bool BKE_paint_layers_kind_param_set(Material &ma,
                                     MaterialPaintLayer &item,
                                     const char *name,
                                     const float value)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  const int index = paint_layer_kind_param_index(item, name);
  if (index < 0 || !paint_layer_kind_param_set(item, index, value)) {
    return false;
  }
  /* Values only: the parameter rides the effect hash, so the effect cache and the bake re-key
   * from it, and the generated graph of a CPU-computed kind reads its bake, not the value. */
  BKE_paint_layers_tag_value_edited(ma);
  return true;
}

bool BKE_paint_layers_is_map_coverage(const MaterialPaintLayer &item)
{
  return paint_layer_kind_is_map_coverage(item);
}

bool BKE_paint_layers_is_transform_effect(const MaterialPaintLayer &row)
{
  return paint_layer_kind_transforms_input(row);
}

bool BKE_paint_layers_transform_input_supported(const MaterialPaintLayer &owner)
{
  /* A transform effect moves the maps the owner itself reads: an owner that lays a map of its own
   * (a Paint row, a Fill with a map or one that will carry one) or reads a source at its UV (a
   * Material row, a node-group source's baked map) has something to move. A folder composites
   * children rather than reading a map, a Mesh Map row reads the shared atlas without a mapping,
   * and a generator's UV line is its own parameter, so none of them takes one. */
  switch (owner.source) {
    case MA_PAINT_LAYER_SOURCE_IMAGE:
    case MA_PAINT_LAYER_SOURCE_CONSTANT:
    case MA_PAINT_LAYER_SOURCE_MATERIAL:
    case MA_PAINT_LAYER_SOURCE_NODE_GROUP:
      return true;
    default:
      return false;
  }
}

bool BKE_paint_layers_map_coverage_paintable(const MaterialPaintLayer &item)
{
  return paint_layer_kind_is_map_coverage(item) && paint_layer_kind_map_paintable(item);
}

Image *BKE_paint_layers_map_coverage_image_get(const MaterialPaintLayer &item)
{
  if (!paint_layer_map_coverage_has_map(item)) {
    return nullptr;
  }
  return paint_layer_map_coverage_record(item)->image;
}

MaterialPaintLayer *BKE_paint_layers_id_color_owner(Material &ma,
                                                    const MaterialPaintLayerIdColor &color)
{
  MaterialPaintLayer *owner = nullptr;
  BKE_paint_layers_foreach(
      ma, [&](MaterialPaintLayer &row, MaterialPaintLayer * /*parent*/) -> bool {
        for (MaterialPaintLayer &item : row.mask_stack) {
          if (BLI_findindex(&item.id_colors, &color) != -1) {
            owner = &item;
            return false;
          }
        }
        return true;
      });
  return owner;
}

bool BKE_paint_layers_mask_remove(Material &ma, MaterialPaintLayer *layer)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_in_stack(ma, layer) || layer->mask_stack.first == nullptr) {
    return false;
  }
  if (BKE_paint_layers_active_mask_item_get(ma) != nullptr &&
      BKE_paint_layers_mask_item_owner(ma, *BKE_paint_layers_active_mask_item_get(ma)) == layer)
  {
    ma.active_layer_marker = layer->marker;
  }
  /* The whole mask goes, the base item with every correction over it: the base is never removed on
   * its own (#MA_PAINT_LAYER_MASK_BASE), a correction through #BKE_paint_layers_mask_item_remove. */
  for (MaterialPaintLayer &item : layer->mask_stack.items_mutable()) {
    paint_layer_release_users(item);
    BLI_remlink(&layer->mask_stack, &item);
    BKE_material_paint_layer_free(&item);
  }
  /* Readers that read a point in the removed mask lost their slice: drop their bakes so a later
   * plan pass cannot keep showing it. */
  paint_layers_bake_tile_indices_clear_all(ma);
  paint_layer_anchor_point_release_broken_bakes(ma);
  BKE_paint_layers_tag_edited(ma);
  return true;
}

bool BKE_paint_layers_mask_copy(Main &bmain,
                                Material &ma,
                                const MaterialPaintLayer &source,
                                MaterialPaintLayer &target)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (&source == &target || source.mask_stack.first == nullptr ||
      !paint_layer_in_stack(ma, &target))
  {
    return false;
  }
  /* A row has one mask, so the copy replaces whatever the target had. The source's items are read
   * after that, which is safe because the two rows are different. */
  BKE_paint_layers_mask_remove(ma, &target);
  PaintLayerMarkerMap marker_map;
  for (const MaterialPaintLayer &item : source.mask_stack) {
    BLI_addtail(&target.mask_stack, paint_layer_item_duplicate(bmain, ma, item, &marker_map));
  }
  for (MaterialPaintLayer &item : target.mask_stack) {
    paint_layer_anchor_point_refs_remap(item, marker_map);
    paint_layer_anchor_point_foreign_ref_clear(ma, item);
  }
  BKE_paint_layers_tag_edited(ma);
  return true;
}

bool BKE_paint_layers_correction_can_paste(const MaterialPaintLayer &source,
                                           const MaterialPaintLayer &target)
{
  if (target.role != MA_PAINT_LAYER_ROLE_LAYER) {
    return false;
  }
  switch (source.role) {
    case MA_PAINT_LAYER_ROLE_EFFECT:
      return true;
    case MA_PAINT_LAYER_ROLE_MASK_ITEM:
      /* A mask is a stack over its base, so an item that is not the base needs one to sit over; the
       * base itself is always welcome, becoming the target's base or a plain item over it. */
      return (source.flag & MA_PAINT_LAYER_MASK_BASE) != 0 ||
             BKE_paint_layers_mask_base(target) != nullptr;
    default:
      return false;
  }
}

MaterialPaintLayer *BKE_paint_layers_correction_paste(Main &bmain,
                                                      Material &ma,
                                                      const MaterialPaintLayer &source,
                                                      MaterialPaintLayer *target)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return nullptr;
  }
  if (!paint_layer_in_stack(ma, target) || !BKE_paint_layers_correction_can_paste(source, *target)) {
    return nullptr;
  }
  /* A Smart Filter definition member takes no pasted correction: the unfolding reads the member's
   * kind and payloads alone, so a copy hung on it sits unread. #BKE_paint_layers_correction_can_paste
   * already refuses any non-layer target, which a member always is; this names the contract at the
   * paste entry point itself, so it does not lean on that rule's incidental shape. The target is a
   * stack row here (checked above), which is the shape the member predicate may be asked on; the
   * RNA layer reports the contract to a script this refuses. */
  if (BKE_paint_layers_asset_row_is_definition_member(*target)) {
    return nullptr;
  }
  /* Why copy the images: a map is painted in place, so a pasted correction sharing its source's
   * image would turn every stroke on one into a stroke on the other. */
  MaterialPaintLayer *copy = paint_layer_item_duplicate(bmain, ma, source);
  if (source.role == MA_PAINT_LAYER_ROLE_MASK_ITEM) {
    if (BKE_paint_layers_mask_base(*target) == nullptr) {
      /* The first item of an empty mask is its base, whatever it was in its old home. */
      copy->flag |= MA_PAINT_LAYER_MASK_BASE;
      BLI_addhead(&target->mask_stack, copy);
    }
    else {
      /* One base per layer: the target's own stays, the copy is a plain item over it. */
      copy->flag = eMaterialPaintLayerFlag(int(copy->flag) & ~int(MA_PAINT_LAYER_MASK_BASE));
      BLI_addtail(&target->mask_stack, copy);
    }
  }
  else {
    BLI_addtail(&target->effects, copy);
  }
  paint_layer_anchor_point_foreign_ref_clear(ma, *copy);
  BKE_paint_layers_tag_edited(ma);
  return copy;
}

const MaterialPaintLayer *BKE_paint_layers_find(const Material &ma, const bUUID &marker)
{
  const MaterialPaintLayer *found = nullptr;
  BKE_paint_layers_foreach(
      ma, [&](const MaterialPaintLayer &layer, const MaterialPaintLayer * /*parent*/) -> bool {
        if (BLI_uuid_equal(layer.marker, marker)) {
          found = &layer;
        }
        /* A content correction is addressed by its own marker, like a row. */
        for (const MaterialPaintLayer &effect : layer.effects) {
          if (found == nullptr && BLI_uuid_equal(effect.marker, marker)) {
            found = &effect;
          }
        }
        /* A mask item is too: the generator's mask inputs name the item that owns them. */
        for (const MaterialPaintLayer &item : layer.mask_stack) {
          if (found == nullptr && BLI_uuid_equal(item.marker, marker)) {
            found = &item;
          }
        }
        return found == nullptr;
      });
  return found;
}

MaterialPaintLayer *BKE_paint_layers_find(Material &ma, const bUUID &marker)
{
  /* The read answers a row of this same mutable stack, so aliasing it back is safe. */
  return const_cast<MaterialPaintLayer *>(
      BKE_paint_layers_find(static_cast<const Material &>(ma), marker));
}

bool BKE_paint_layers_material_row_narrowed(const MaterialPaintLayer &row)
{
  /* A row that does not read a material -- or names none -- reads no row of one, whatever stale
   * scope its DNA carries: the check keeps the predicate self-contained, so no reader has to pair
   * it with a source or pointer test (and a scripted scope change on a Fill row cannot make it
   * true). Every reader may then use a narrowed row's material without a null check. */
  return row.source == MA_PAINT_LAYER_SOURCE_MATERIAL && row.material != nullptr &&
         row.material_scope == MA_PAINT_LAYER_MATERIAL_SCOPE_ROW;
}

bool BKE_paint_layers_material_row_is_canvas(const MaterialPaintLayer &row)
{
  /* A Material row shows its source as a canvas when the user switched it to Canvas, whatever its
   * scope: a narrowed row has no live source graph of its own, so its two modes both read the
   * rendered result of the referenced row -- Live UV reads it at the row's UV, Canvas renders it
   * into a canvas with the Mapping and the projections. The one test of "this row reads a canvas",
   * so a mode that only some readers recognize cannot come apart. Which content the render follows
   * -- the referenced row's result or the whole material -- and where it runs stay
   * #BKE_paint_layers_material_row_narrowed's questions. */
  return row.source == MA_PAINT_LAYER_SOURCE_MATERIAL &&
         row.material_canvas_mode == MA_PAINT_LAYER_CANVAS_MODE_CANVAS;
}

bool BKE_paint_layers_material_row_reads_render(const MaterialPaintLayer &row)
{
  /* The one test of "this row shows the maps of its own render, not the source's live graph": the
   * canvas reads it on a canvas, and a narrowed row reads it at its UV whatever its mode. Keeping
   * the disjunction here -- and nowhere else -- is what keeps the two answers from coming apart:
   * #BKE_paint_layers_material_row_is_canvas says only "read with an aspect and Mapping projections",
   * #BKE_paint_layers_material_row_narrowed only "the source is one row", and every reader asks
   * this one about what the row lays. */
  return BKE_paint_layers_material_row_is_canvas(row) ||
         BKE_paint_layers_material_row_narrowed(row);
}

const MaterialPaintLayer *BKE_paint_layers_source_row_find(const Material &source,
                                                           const bUUID &marker)
{
  if (BLI_uuid_is_nil(marker)) {
    /* A nil marker names nothing, whatever the stack holds: a narrowed row that has not been
     * pointed at a source row yet reads no content, not whatever row has no marker of its own. */
    return nullptr;
  }
  if (!BKE_paint_layers_is_layered(source)) {
    return nullptr;
  }
  const MaterialPaintLayer *row = BKE_paint_layers_find(source, marker);
  /* Corrections and mask items are addressed by marker too, but they are not rows of the stack and
   * cannot be a source of their own: the owner list only ever answers for a leaf or a folder of the
   * stack, the way the brush's source does (see #BKE_paint_layers_owner_list). */
  if (row != nullptr && BKE_paint_layers_owner_list(source, *row) == nullptr) {
    return nullptr;
  }
  return row;
}

void BKE_paint_layers_active_set(Material &ma, const bUUID &marker)
{
  /* Not guarded: the active marker is view-only state, and Frozen allows selection and the active
   * row to move (design section 7). */
  const bUUID old_marker = ma.active_layer_marker;
  const bool active_changed = !BLI_uuid_equal(old_marker, marker);
  ma.active_layer_marker = marker;
  /* Leaving a row is when its deferred bake becomes due: the row and its ancestor folders left
   * behind may carry a cache that has to catch up (see #BKE_paint_layers_bake_row_is_deferred). */
  if (active_changed) {
    ma.paint_layers_flag |= MA_PAINT_LAYERS_BAKE_STALE;
    /* Most switches leave no bake to make and would only rebuild the shading for nothing: only a
     * switch that stops deferring a row whose bake is now due is tagged, and tagged at all because
     * the planner reads the flag from the original material. The pair is the one every other tag
     * in this file uses. */
    if (paint_layers_bake_pending_after_switch(ma, old_marker, marker)) {
      DEG_id_tag_update(&ma.id, ID_RECALC_SHADING | ID_RECALC_SYNC_TO_EVAL);
    }
  }
  /* The viewport's Mask pass shows the active row's mask, so moving the active row has to move the
   * root's mask output with it. */
  if (active_changed && BKE_paint_layers_view_pass_get(ma) == PAINT_LAYER_MAP_MASK) {
    Main *bmain = (G_MAIN != nullptr && BKE_id_is_in_global_main(&ma.id)) ? G_MAIN : nullptr;
    BKE_paint_layers_view_pass_sync(bmain, ma);
  }
}

bUUID BKE_paint_layers_active_get(const Material &ma)
{
  return ma.active_layer_marker;
}

MaterialPaintLayer *BKE_paint_layers_active_layer_get(Material &ma)
{
  const bUUID marker = BKE_paint_layers_active_get(ma);
  if (BLI_uuid_is_nil(marker)) {
    return nullptr;
  }
  MaterialPaintLayer *layer = BKE_paint_layers_find(ma, marker);
  /* A mask item is no row: its row is what the content is painted on, what a copy takes and what an
   * Add anchors to, so every caller that wants "the layer" gets it. The item itself is
   * #BKE_paint_layers_active_mask_item_get. */
  if (layer != nullptr && layer->role == MA_PAINT_LAYER_ROLE_MASK_ITEM) {
    return BKE_paint_layers_mask_item_owner(ma, *layer);
  }
  return layer;
}

MaterialPaintLayer *BKE_paint_layers_active_mask_item_get(Material &ma)
{
  const bUUID marker = BKE_paint_layers_active_get(ma);
  if (BLI_uuid_is_nil(marker)) {
    return nullptr;
  }
  MaterialPaintLayer *layer = BKE_paint_layers_find(ma, marker);
  if (layer != nullptr && layer->role == MA_PAINT_LAYER_ROLE_MASK_ITEM &&
      (layer->flag & MA_PAINT_LAYER_MASK_BASE) == 0)
  {
    return layer;
  }
  return nullptr;
}

MaterialPaintLayer *BKE_paint_layers_active_effect_get(Material &ma)
{
  const bUUID marker = BKE_paint_layers_active_get(ma);
  if (BLI_uuid_is_nil(marker)) {
    return nullptr;
  }
  MaterialPaintLayer *layer = BKE_paint_layers_find(ma, marker);
  if (layer != nullptr && layer->role == MA_PAINT_LAYER_ROLE_EFFECT) {
    return layer;
  }
  return nullptr;
}

MaterialPaintLayer *BKE_paint_layers_active_curve_patch_row_get(Material &ma)
{
  if (MaterialPaintLayer *item = BKE_paint_layers_active_mask_item_get(ma)) {
    if (item->source == MA_PAINT_LAYER_SOURCE_CURVE_PATCH) {
      return item;
    }
  }
  MaterialPaintLayer *row = BKE_paint_layers_active_layer_get(ma);
  if (row != nullptr && row->source == MA_PAINT_LAYER_SOURCE_CURVE_PATCH) {
    return row;
  }
  return nullptr;
}

bool BKE_paint_layers_move(Material &ma,
                           MaterialPaintLayer *layer,
                           MaterialPaintLayer *anchor,
                           const PaintLayerPlace place)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_in_stack(ma, layer) || anchor == layer) {
    return false;
  }
  /* A Smart Filter definition member is not the script's to move: the member's place is the
   * chain's order, which every instance unfolds in, and the definition is managed by the asset.
   * The layer is a stack row here (checked above), the shape the member predicate may be asked
   * on; the RNA layer reports the contract to a script this refuses. */
  if (BKE_paint_layers_asset_row_is_definition_member(*layer)) {
    return false;
  }
  if (anchor != nullptr) {
    /* A row moved into its own subtree would walk itself to reach itself. */
    if (!paint_layer_anchor_valid(ma, anchor, place) ||
        BKE_paint_layers_subtree_contains(*layer, anchor->marker))
    {
      return false;
    }
    /* A member as the anchor is refused with it -- placing a working row beside a member would
     * land it in the definition's root list, between the members the descriptor reads. The
     * anchor is a stack row here (validated above), so the predicate is asked the shape it
     * reads. */
    if (BKE_paint_layers_asset_row_is_definition_member(*anchor)) {
      return false;
    }
  }

  BLI_remlink(BKE_paint_layers_owner_list(ma, *layer), layer);
  paint_layer_link(ma, layer, anchor, place);
  BKE_paint_layers_tag_edited(ma);
  return true;
}

bool BKE_paint_layers_reorder(Material &ma, MaterialPaintLayer *layer, int index)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_in_stack(ma, layer)) {
    return false;
  }
  /* A Smart Filter definition member is not the script's to reorder: the member's place is the
   * chain's order, which every instance unfolds in, and the definition is managed by the asset.
   * The layer is a stack row here (checked above), which is the shape the member predicate may be
   * asked on; the RNA layer reports the contract to a script this refuses. */
  if (BKE_paint_layers_asset_row_is_definition_member(*layer)) {
    return false;
  }
  PaintLayerList *owner = BKE_paint_layers_owner_list(ma, *layer);
  const int count = BLI_listbase_count(owner);
  index = clamp_i(index, 0, count - 1);

  BLI_remlink(owner, layer);
  /* The list is bottom-to-top, so index 0 is the first link of it. */
  if (index == count - 1) {
    BLI_addtail(owner, layer);
  }
  else if (index == 0) {
    BLI_addhead(owner, layer);
  }
  else {
    BLI_insertlinkbefore(owner, BLI_findlink(owner, index), layer);
  }
  BKE_paint_layers_tag_edited(ma);
  return true;
}

MaterialPaintLayer *BKE_paint_layers_group(Material &ma, const Span<MaterialPaintLayer *> layers)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return nullptr;
  }
  if (layers.is_empty()) {
    return nullptr;
  }
  PaintLayerList *owner = nullptr;
  for (MaterialPaintLayer *layer : layers) {
    if (layer == nullptr) {
      return nullptr;
    }
    PaintLayerList *layer_owner = BKE_paint_layers_owner_list(ma, *layer);
    if (layer_owner == nullptr || (owner != nullptr && owner != layer_owner)) {
      return nullptr;
    }
    owner = layer_owner;
    /* A Smart Filter definition member is not the script's to fold: a folder between the members
     * would leave the root list the chain descriptor and the unfolding read, taking every member
     * inside it out of the chain with it. The row is a stack row here (checked above), the shape
     * the member predicate may be asked on; the RNA layer reports the contract to a script this
     * refuses. The merge-down edit groups through here, so it refuses with the same rule. */
    if (BKE_paint_layers_asset_row_is_definition_member(*layer)) {
      return nullptr;
    }
  }

  /* The members are taken in the order of the list, not of \a layers, so their relative order
   * survives the fold whatever order the caller named them in, and a row named twice moves once. */
  Vector<MaterialPaintLayer *> members;
  for (MaterialPaintLayer &row : *owner) {
    if (layers.contains(&row)) {
      members.append(&row);
    }
  }

  /* The folder takes the position of its lowest member: the fold replaces the run the members came
   * from, so the rows that were below it stay below and the ones above stay above. The index counts
   * the surviving rows below that slot, because the members are removed first. */
  const int insert_index = BLI_findindex(owner, members.first());

  MaterialPaintLayer *folder = paint_layer_alloc(ma, "Folder");
  folder->source = MA_PAINT_LAYER_SOURCE_STACK;
  for (MaterialPaintLayer *layer : members) {
    BLI_remlink(owner, layer);
    BLI_addtail(&folder->children, layer);
  }
  if (insert_index >= BLI_listbase_count(owner)) {
    BLI_addtail(owner, folder);
  }
  else {
    BLI_insertlinkbefore(owner, BLI_findlink(owner, insert_index), folder);
  }
  BKE_paint_layers_tag_edited(ma);
  return folder;
}

bool BKE_paint_layers_ungroup(Material &ma, MaterialPaintLayer *folder)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (folder == nullptr) {
    return false;
  }
  PaintLayerList *owner = BKE_paint_layers_owner_list(ma, *folder);
  if (owner == nullptr || !BKE_paint_layers_is_folder(*folder)) {
    return false;
  }
  /* A Smart Filter definition member is not the script's to unstack: an ungroup lifts rows into
   * the list the chain descriptor and the unfolding read, so a member arriving there would change
   * the chain behind the asset's back. A proper definition holds no folders (its members are
   * corrections the member predicate names), so this is the contract stated at the entry point;
   * the RNA layer reports it to a script this refuses. */
  if (BKE_paint_layers_asset_row_is_definition_member(*folder)) {
    return false;
  }

  /* Only the folder itself disappears: a row that lifts out keeps its marker, so an active cursor
   * naming one stays valid. */
  if (!BLI_uuid_is_nil(ma.active_layer_marker) &&
      BLI_uuid_equal(ma.active_layer_marker, folder->marker))
  {
    ma.active_layer_marker = {};
  }

  /* The folder's own mask and corrections go with it, and their maps lose that user. */
  for (MaterialPaintLayer &item : folder->mask_stack) {
    paint_layer_release_users(item);
  }
  for (MaterialPaintLayer &effect : folder->effects) {
    paint_layer_release_users(effect);
  }

  /* The children lift into the folder's slot in their own order. */
  PaintLayerList lifted = folder->children;
  folder->children = {nullptr, nullptr};
  for (MaterialPaintLayer &child : lifted.items_mutable()) {
    BLI_remlink(&lifted, &child);
    BLI_insertlinkbefore(owner, folder, &child);
  }
  BLI_remlink(owner, folder);
  BKE_material_paint_layer_free(folder);
  paint_layers_bake_tile_indices_clear_all(ma);

  BKE_paint_layers_tag_edited(ma);
  return true;
}

bool BKE_paint_layers_channel_set_value(Material &ma,
                                        MaterialPaintLayer *layer,
                                        const eMaterialPaintChannel channel,
                                        const float value[4])
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  MaterialPaintLayerChannel *record = paint_layer_channel_in_stack(ma, layer, channel);
  if (record == nullptr) {
    return false;
  }
  copy_v4_v4(record->value, value);
  /* A Gradient generator's scalar channel reads its value ramp, so an API write through the two
   * ends has to move the ramp's outer stops as well. */
  if (record->gradient_ramp != nullptr) {
    BKE_paint_layers_gradient_channel_ramp_ends_set(
        *record->gradient_ramp, channel, value[0], value[1]);
  }
  /* A Fill row (and a Text Decal effect, which is Fill-like) lays its Base-Color and every other
   * map-less channel's constant through a group input, so changing a value there is value-only: no
   * map is rewritten and the tree keeps its nodes. A Paint row's value alpha decides whether the
   * channel takes part at all, which is topology: it stays a regeneration. */
  if (layer != nullptr && paint_layer_kind_has_flag(*layer, PAINT_LAYER_KIND_FLAT_VALUE)) {
    BKE_paint_layers_tag_value_edited(ma);
  }
  else {
    BKE_paint_layers_tag_edited(ma);
  }
  return true;
}

/**
 * Retag \a image as Non-Color data and drop its decoded buffers, so a map that carries values
 * (not colour) is not gamma-decoded on its way into the stack. A no-op when it already is data.
 */
static void paint_layer_image_read_as_data(Image &image)
{
  const char *data_name = IMB_colormanagement_role_colorspace_name_get(COLOR_ROLE_DATA);
  if (data_name == nullptr || data_name[0] == '\0' ||
      STREQ(image.colorspace_settings.name, data_name))
  {
    return;
  }
  STRNCPY(image.colorspace_settings.name, data_name);
  BKE_image_free_buffers(&image);
  DEG_id_tag_update(&image.id, ID_RECALC_SOURCE);
}

bool BKE_paint_layers_channel_set_image(Material &ma,
                                        MaterialPaintLayer *layer,
                                        const eMaterialPaintChannel channel,
                                        Image *image)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  MaterialPaintLayerChannel *record = paint_layer_channel_in_stack(ma, layer, channel);
  if (record == nullptr) {
    return false;
  }
  if (record->image != nullptr) {
    id_us_min(&record->image->id);
  }
  record->image = image;
  if (record->image != nullptr) {
    id_us_plus(&record->image->id);
    /* A channel that is not a colour reads its map as raw data: an sRGB-tagged file would be
     * gamma-decoded into wrong normal / roughness / metallic values, and a Normal's flips (a
     * mirror, a negative scale) would act about the wrong centre. The brush channels already do
     * this on assignment (see rna_BrushMaterialPaintChannel_source_image_set). */
    /* A map read as the F0 colour (this record's own, or the Specular record of the same row that
     * shares the image in the no-bake spec-gloss set) is a colour: Non-Color would bend its level. */
    bool read_as_color = paint_layer_map_specular_is_f0(record);
    if (layer != nullptr) {
      for (const MaterialPaintLayerChannel &other : Span(layer->channels, layer->channels_num)) {
        read_as_color |= other.image == image && paint_layer_map_specular_is_f0(&other);
      }
    }
    if (!BKE_paint_material_channel_info(channel).is_color && !read_as_color) {
      paint_layer_image_read_as_data(*image);
    }
  }
  BKE_paint_layers_tag_edited(ma);
  return true;
}

bool BKE_paint_layers_effect_image_set(Material &ma,
                                       MaterialPaintLayer *layer,
                                       Image *image)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  /* The same ownership check a channel record's assignment starts with: a foreign row and a row
   * outside the stack are refused alike, so a stale RNA pointer cannot write past the material. */
  if (!paint_layer_owned(ma, layer)) {
    return false;
  }
  const PaintLayerKindInfo *kind = paint_layer_kind_of(*layer);
  if (kind == nullptr || !kind->reads_image_slot) {
    /* A kind that reads no slot holds no image: the assignment would be one nothing reads. */
    return false;
  }
  if (layer->effect_image != nullptr) {
    id_us_min(&layer->effect_image->id);
  }
  layer->effect_image = image;
  if (image != nullptr) {
    /* The image is not retagged as data: it may be shared with users that read it as colour, so the
     * kernel decodes the slot as data on the fly (#BKE_paint_material_mask_map_acquire_data). */
    id_us_plus(&image->id);
  }
  BKE_paint_layers_tag_edited(ma);
  return true;
}

/** Whether \a tree exposes the sockets the row's node-group kind reads: the assignment's contract,
 * checked before a definition is adopted. A tree that answers nothing for its kind is refused
 * here, so a row can never point at a definition its kernel would read empty. */
static bool paint_layer_node_group_tree_serves(const MaterialPaintLayer &row, const bNodeTree &tree)
{
  if (row.source == MA_PAINT_LAYER_SOURCE_NODE_GROUP) {
    return BKE_paint_layers_node_group_supports_source(&tree);
  }
  if (row.kind_subtype == MA_PAINT_LAYER_FILTER_NODE_GROUP) {
    return BKE_paint_layers_node_group_supports_filter(&tree);
  }
  if (row.kind_subtype == MA_PAINT_LAYER_GENERATOR_NODE_GROUP) {
    return BKE_paint_layers_node_group_supports_generator(&tree);
  }
  return false;
}

/**
 * Let go of \a layer's definition tree: the row stops reading it, so its user and the descriptors
 * built from it go. Null-safe. The forget runs before the user can be the last one, so a memo
 * never outlives the identity it keys on.
 */
static void paint_layer_kind_tree_clear(MaterialPaintLayer &layer)
{
  bNodeTree *tree = layer.kind_tree;
  if (tree == nullptr) {
    return;
  }
  layer.kind_tree = nullptr;
  BKE_paint_layers_node_group_forget(tree);
  id_us_min(&tree->id);
}

bool BKE_paint_layers_kind_tree_set(Material &ma,
                                    MaterialPaintLayer *layer,
                                    bNodeTree *tree)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_owned(ma, layer)) {
    return false;
  }
  /* A chain reads its definition material (#MaterialPaintLayer::material), not a tree; a tree on a
   * chain row would be one nothing reads. */
  /* The subtype names a kind only inside its source: a Threshold filter is subtype 10, the number
   * a node-group generator uses, so both halves of the key are read here. */
  const bool is_kind = layer->source == MA_PAINT_LAYER_SOURCE_NODE_GROUP ||
                       (layer->source == MA_PAINT_LAYER_SOURCE_FILTER &&
                        layer->kind_subtype == MA_PAINT_LAYER_FILTER_NODE_GROUP) ||
                       (layer->source == MA_PAINT_LAYER_SOURCE_GENERATOR &&
                        layer->kind_subtype == MA_PAINT_LAYER_GENERATOR_NODE_GROUP);
  if (!is_kind) {
    /* A kind that reads no definition holds no tree: the assignment would be one nothing reads. */
    return false;
  }
  if (tree != nullptr && tree->typeinfo != nullptr && tree->typeinfo->type != NTREE_SHADER) {
    /* The kinds read shader trees: a geometry or a compositor tree answers nothing the stack
     * could lay. */
    return false;
  }
  if (tree != nullptr && !paint_layer_node_group_tree_serves(*layer, *tree)) {
    /* The convention's required sockets are the assignment's contract: a filter tree without an
     * `Input` would leave the kernel sampling nothing, a generator without a `Coordinate` would
     * index nothing. The RNA setter reports the refusal, so the user sees why. */
    return false;
  }
  if (layer->kind_tree != nullptr) {
    /* Forget the old definition before the user count can free it: the row may be its only user
     * (the operator drops the creation user), and the memo key reads the tree's identity. */
    paint_layer_kind_tree_clear(*layer);
  }
  layer->kind_tree = tree;
  if (tree != nullptr) {
    /* Shared by every instance of the definition: the tree is the one object the rows read. */
    id_us_plus(&tree->id);
    /* The schema is the new tree's interface: seed the row's parameters at once, so the panel
     * lists them and a value can be written before the next draw. */
    paint_layer_kind_params_init(*layer);
  }
  BKE_paint_layers_tag_edited(ma);
  return true;
}

MaterialPaintLayerChannel *BKE_paint_layers_channel_add(Material &ma,
                                                        MaterialPaintLayer *layer,
                                                        const eMaterialPaintChannel channel)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return nullptr;
  }
  if (!paint_layer_owned(ma, layer)) {
    return nullptr;
  }
  /* A folder carries no maps of its own: it takes part in a channel through its children. A row
   * that reads a material has none either: a record would be one the kind never reads. An Anchor
   * Point marker has none; a reader keeps records as switches, like a filter does. */
  if (BKE_paint_layers_is_folder(*layer) ||
      paint_layer_kind_has_flag(*layer, PAINT_LAYER_KIND_READS_SOURCE) ||
      paint_layer_kind_is_anchor_point_marker(*layer))
  {
    return nullptr;
  }
  /* A generator has no map and cannot produce a tangent normal; a Normal record would only be one
   * the generator's predicates ignore. */
  if (paint_layer_kind_has_flag(*layer, PAINT_LAYER_KIND_GENERATES) &&
      channel == PAINT_MATERIAL_CHANNEL_NORMAL)
  {
    return nullptr;
  }
  if (MaterialPaintLayerChannel *existing = paint_layer_channel_find(*layer, channel)) {
    return existing;
  }
  MaterialPaintLayerChannel *channels = MEM_new_array<MaterialPaintLayerChannel>(
      layer->channels_num + 1, __func__);
  if (layer->channels_num > 0) {
    memcpy(channels, layer->channels, sizeof(*channels) * layer->channels_num);
  }
  /* A fresh record is transparent: it takes part but lays nothing down until painted. */
  MaterialPaintLayerChannel &record = channels[layer->channels_num];
  record.channel = channel;
  record.state = MA_PAINT_LAYER_CHANNEL_ENABLED;
  record.image = nullptr;
  record.gradient_ramp = nullptr;
  zero_v4(record.value);
  if (channel == PAINT_MATERIAL_CHANNEL_NORMAL) {
    /* Still transparent, but the colour is the flat tangent (#8080FF), the brush channel's default,
     * so a Fill's constant and the UI swatch do not read as a black, tilted normal. */
    record.value[0] = 0.5f;
    record.value[1] = 0.5f;
    record.value[2] = 1.0f;
  }
  if (channel == PAINT_MATERIAL_CHANNEL_HEIGHT) {
    /* The stored neutral height the stack blends around, so a Fill that turns Height on lays flat
     * instead of carving a dent to zero (#BKE_paint_layers_channel_bottom_color). A Paint row stays
     * transparent either way (alpha stays zero). */
    record.value[0] = PAINT_HEIGHT_NEUTRAL;
    record.value[1] = PAINT_HEIGHT_NEUTRAL;
    record.value[2] = PAINT_HEIGHT_NEUTRAL;
  }
  if (paint_layer_kind_has_flag(*layer, PAINT_LAYER_KIND_GENERATES)) {
    /* A generator's scalar channel ramps between these two ends; a fresh one spans the channel's
     * whole range. Base Color and the other colour channels read the gradient's ramp instead. */
    const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(channel);
    if (!info.is_color) {
      record.value[0] = info.value_min;
      record.value[1] = info.value_max;
      /* The scalar channel's own value ramp starts black to white, the range it spans. */
      BKE_paint_layers_gradient_channel_ramp_ensure(record);
    }
  }
  /* A Fill correction's other channel starts at the colour it already lays, so switching one on
   * changes nothing until its own value is edited. Normal keeps the flat tangent and Height the
   * neutral mid height above: a Fill lays nothing there, and the copied Base Color would read as a
   * bent normal or a dent in the relief. */
  if (layer->role == MA_PAINT_LAYER_ROLE_EFFECT &&
      paint_layer_kind_has_flag(*layer, PAINT_LAYER_KIND_FLAT_VALUE) &&
      !ELEM(channel,
            PAINT_MATERIAL_CHANNEL_BASE_COLOR,
            PAINT_MATERIAL_CHANNEL_NORMAL,
            PAINT_MATERIAL_CHANNEL_HEIGHT))
  {
    if (const MaterialPaintLayerChannel *base = paint_layer_channel_find(
            *layer, PAINT_MATERIAL_CHANNEL_BASE_COLOR))
    {
      copy_v4_v4(record.value, base->value);
    }
  }

  MEM_delete(layer->channels);
  layer->channels = channels;
  layer->channels_num++;
  /* A record does not widen the material's global set: the set is a filter over the records, not a
   * list of the ones authored. Adding a record for a channel outside the set is legal and stays
   * invisible until the user puts the channel back into the set. */
  BKE_paint_layers_tag_edited(ma);
  return &layer->channels[layer->channels_num - 1];
}

bool BKE_paint_layers_channel_remove(Material &ma,
                                     MaterialPaintLayer *layer,
                                     const eMaterialPaintChannel channel)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  MaterialPaintLayerChannel *record = paint_layer_channel_in_stack(ma, layer, channel);
  if (record == nullptr) {
    return false;
  }
  /* Same as removing a row: the record was one of the users keeping its map alive. */
  if (record->image != nullptr) {
    id_us_min(&record->image->id);
  }
  MEM_SAFE_DELETE(record->gradient_ramp);
  const int index = int(record - layer->channels);
  if (layer->channels_num > 1) {
    memmove(layer->channels + index,
            layer->channels + index + 1,
            sizeof(*layer->channels) * (layer->channels_num - index - 1));
    layer->channels_num--;
  }
  else {
    MEM_delete(layer->channels);
    layer->channels = nullptr;
    layer->channels_num = 0;
  }
  BKE_paint_layers_tag_edited(ma);
  return true;
}

bool BKE_paint_layers_channel_set_enabled(Material &ma,
                                          MaterialPaintLayer *layer,
                                          const eMaterialPaintChannel channel,
                                          const bool enabled)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  MaterialPaintLayerChannel *record = paint_layer_channel_in_stack(ma, layer, channel);
  if (record == nullptr) {
    return false;
  }
  /* A disabled record keeps its value and map, so re-enabling restores the channel untouched. */
  record->state = enabled ? MA_PAINT_LAYER_CHANNEL_ENABLED : MA_PAINT_LAYER_CHANNEL_DISABLED;
  BKE_paint_layers_tag_edited(ma);
  return true;
}

bool BKE_paint_layers_channel_set_invert(Material &ma,
                                         MaterialPaintLayer *layer,
                                         const eMaterialPaintChannel channel,
                                         const bool invert)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  MaterialPaintLayerChannel *record = paint_layer_channel_in_stack(ma, layer, channel);
  if (record == nullptr) {
    return false;
  }
  if (invert) {
    record->flag |= MA_PAINT_LAYER_CHANNEL_INVERT;
  }
  else {
    record->flag &= ~MA_PAINT_LAYER_CHANNEL_INVERT;
  }
  /* Only a mask item reads the flag in the generated graph (1 - C). On a stack row's channel it is
   * a painting/display setting, so a rebuild would be wasted. */
  if (layer->role == MA_PAINT_LAYER_ROLE_MASK_ITEM) {
    BKE_paint_layers_tag_edited(ma);
  }
  else {
    BKE_paint_layers_tag_value_edited(ma);
  }
  return true;
}

bool BKE_paint_layers_normal_set_directx(Material &ma, MaterialPaintLayer *layer, const bool directx)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  MaterialPaintLayerChannel *record = paint_layer_channel_in_stack(
      ma, layer, PAINT_MATERIAL_CHANNEL_NORMAL);
  if (record == nullptr) {
    return false;
  }
  if (directx) {
    record->flag |= MA_PAINT_LAYER_CHANNEL_NORMAL_DIRECTX;
  }
  else {
    record->flag &= ~MA_PAINT_LAYER_CHANNEL_NORMAL_DIRECTX;
  }
  BKE_paint_layers_tag_edited(ma);
  return true;
}

bool BKE_paint_layers_channel_map_encoding_allowed(const eMaterialPaintChannel channel,
                                                   const eMaterialPaintLayerMapEncoding encoding)
{
  switch (channel) {
    case PAINT_MATERIAL_CHANNEL_ROUGHNESS:
      switch (encoding) {
        case MA_PAINT_LAYER_MAP_ENCODING_CHANNEL:
        case MA_PAINT_LAYER_MAP_ENCODING_GLOSSINESS:
        case MA_PAINT_LAYER_MAP_ENCODING_GLOSSINESS_ALPHA:
          return true;
        default:
          return false;
      }
    case PAINT_MATERIAL_CHANNEL_SPECULAR:
      switch (encoding) {
        case MA_PAINT_LAYER_MAP_ENCODING_CHANNEL:
        case MA_PAINT_LAYER_MAP_ENCODING_F0:
        case MA_PAINT_LAYER_MAP_ENCODING_F0_GLOSSINESS_ALPHA:
          return true;
        default:
          return false;
      }
    default:
      /* A record of any other channel reads its map as it lies; the encodings name conversions
       * only the two scalar channels above take. */
      return encoding == MA_PAINT_LAYER_MAP_ENCODING_CHANNEL;
  }
}

const MaterialPaintLayerChannel *BKE_paint_layers_row_channel_find(
    const MaterialPaintLayer &row, const eMaterialPaintChannel channel)
{
  return paint_layer_channel_find(row, int(channel));
}

bool BKE_paint_layers_channel_set_map_encoding(Material &ma,
                                               MaterialPaintLayer *layer,
                                               const eMaterialPaintChannel channel,
                                               const eMaterialPaintLayerMapEncoding encoding)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  MaterialPaintLayerChannel *record = paint_layer_channel_in_stack(ma, layer, channel);
  if (record == nullptr) {
    return false;
  }
  /* The encoding is read where a row's own map enters the stack. A correction's map is read by the
   * correction chain, which works in the channel's scale, so an encoding there would be a setting
   * nothing reads; a painted row's map is painted in the channel's scale for the same reason. */
  if (!paint_layer_in_stack(ma, layer) ||
      BKE_paint_layers_row_image_map_issue(*layer) != PaintLayerImageMapIssue::None)
  {
    return false;
  }
  if (!BKE_paint_layers_channel_map_encoding_allowed(channel, encoding)) {
    return false;
  }
  record->map_encoding = int8_t(encoding);
  /* The map's read changes what the stack shows: the description, the graph's source nodes and
   * the GPU preview all follow it, so this is a regeneration, not a value edit. */
  BKE_paint_layers_tag_edited(ma);
  return true;
}

eMaterialPaintLayerMapEncoding BKE_paint_layers_channel_map_encoding_get(
    const MaterialPaintLayerChannel &record)
{
  return paint_layer_map_encoding_get(record);
}

/* The mapping sits between pointer members of #MaterialPaintLayer: a size that is not a multiple of
 * 8 would leave the row's DNA with a hole. The Mirror center appended two floats to the old 32-byte
 * record, so the record is now 40 -- still a multiple of 8. */
static_assert(sizeof(MaterialPaintLayerMapping) == 40, "MaterialPaintLayerMapping must be 40 bytes");

static_assert(sizeof(MaterialPaintLayer::channel_settings) /
                      sizeof(MaterialPaintLayerChannelSettings) ==
                  PAINT_MATERIAL_CHANNEL_NUM,
              "MaterialPaintLayer::channel_settings is indexed by channel; the literal size must "
              "match");

static_assert(sizeof(Material::paint_layers_source_images) / sizeof(Image *) ==
                  PAINT_MATERIAL_CHANNEL_NUM,
              "Material::paint_layers_source_images is indexed by channel; the literal size must "
              "match");

bool BKE_paint_layers_channel_opacity_set(Material &ma,
                                          MaterialPaintLayer &layer,
                                          const int channel,
                                          const float opacity)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (channel < 0 || channel >= PAINT_MATERIAL_CHANNEL_NUM || !paint_layer_owned(ma, &layer)) {
    return false;
  }
  const bool was_pass_through = BKE_paint_layers_folder_is_pass_through(layer);
  layer.channel_settings[channel].opacity = clamp_f(opacity, 0.0f, 1.0f);
  /* An input of the row's group like the row's own opacity, so no new graph shape -- unless it
   * moves a folder across the Pass Through boundary, which changes which nodes exist. */
  if (BKE_paint_layers_folder_is_pass_through(layer) != was_pass_through) {
    BKE_paint_layers_tag_edited(ma);
  }
  else {
    BKE_paint_layers_tag_value_edited(ma);
  }
  /* A folder that just inlined has no row of its own, so any tier record under its marker would
   * describe a node that is about to disappear. */
  if (BKE_paint_layers_folder_is_pass_through(layer)) {
    bke::paint_layers::paint_layers_blend_tier_forget_row(ma, layer.marker);
  }
  return true;
}

bool BKE_paint_layers_channel_blend_set(Material &ma,
                                        MaterialPaintLayer &layer,
                                        const int channel,
                                        const int blend)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (channel < 0 || channel >= PAINT_MATERIAL_CHANNEL_NUM || !paint_layer_owned(ma, &layer)) {
    return false;
  }
  /* The Normal channel forces its combine in the generator and the CPU, and ignores the row's
   * blend, so Replace (or inherit, back to the combine) is the only override that takes effect
   * there. */
  if (channel == PAINT_MATERIAL_CHANNEL_NORMAL) {
    if (!ELEM(blend, -1, MA_PAINT_LAYER_BLEND_NORMAL_REPLACE)) {
      return false;
    }
  }
  else if (blend < -1 || blend > MA_PAINT_LAYER_BLEND_DARKER_COLOR ||
           ELEM(blend, MA_PAINT_LAYER_BLEND_NORMAL_COMBINE, MA_PAINT_LAYER_BLEND_NORMAL_REPLACE))
  {
    /* Inherit, or one of the user-facing blends, the six extended modes included; the Normal
     * combine and replace are the Normal channel's own doing. */
    return false;
  }
  if (layer.channel_settings[channel].blend == blend) {
    return true;
  }
  const uint64_t shape_before = bke::paint_layers::paint_layer_blend_shape(layer);
  const uint64_t mask_before = bke::paint_layers::paint_layer_blend_dynamic_mask(ma, layer);
  const int effective_before = BKE_paint_layers_channel_blend_effective(layer, channel);
  const bool height_builds =
      channel == PAINT_MATERIAL_CHANNEL_HEIGHT &&
      (paint_layer_row_participates(ma, layer, PAINT_MATERIAL_CHANNEL_HEIGHT) ||
       paint_layer_row_baked_channel(ma, layer, PAINT_MATERIAL_CHANNEL_HEIGHT, nullptr));
  const int height_blend_before = BKE_paint_layers_channel_height_blend_effective(
      layer, PAINT_MATERIAL_CHANNEL_HEIGHT);
  layer.channel_settings[channel].blend = int8_t(blend);
  /* A scrubbed channel is built with the dynamic group; an override does not change the effective
   * blend, so re-noting it would only keep a stale record alive. An ineligible channel has no
   * blend node of its own and must not keep one. */
  if (bke::paint_layers::paint_layer_blend_dynamic_eligible(ma, layer, channel)) {
    if (BKE_paint_layers_channel_blend_effective(layer, channel) != effective_before) {
      bke::paint_layers::paint_layers_blend_tier_note(ma, layer.marker, channel);
    }
  }
  else {
    bke::paint_layers::paint_layers_blend_tier_forget(ma, layer.marker, channel);
  }
  /* A folder this edit made Pass Through has no row of its own any more: the other channels' records
   * would come back stale as soon as it stops inlining again, so drop the whole row. */
  if (BKE_paint_layers_folder_is_pass_through(layer)) {
    bke::paint_layers::paint_layers_blend_tier_forget_row(ma, layer.marker);
  }
  /* Replace swaps the Normal node and a folder's blend can move it across Pass Through; a moved
   * runtime tier rebuilds the participating channels too, and an Inherit Height record can change
   * its effective mode. Every other mode is the same Mix node with another type, or the same group
   * with another Mode value. */
  const bool shape_changed = bke::paint_layers::paint_layer_blend_shape(layer) != shape_before;
  const bool dynamic_changed =
      bke::paint_layers::paint_layer_blend_dynamic_mask(ma, layer) != mask_before;
  /* An Inherit Height record follows this channel's blend, so the edit can move its effective mode
   * between the ordinary Mix path and the delta-space chain: structure, not a value. */
  const bool height_changed =
      height_builds && BKE_paint_layers_channel_height_blend_effective(
                           layer, PAINT_MATERIAL_CHANNEL_HEIGHT) != height_blend_before;
  if (shape_changed || dynamic_changed || height_changed) {
    BKE_paint_layers_tag_edited(ma);
  }
  else {
    paint_layers_tag_blend_edited(ma);
  }
  return true;
}

float BKE_paint_layers_channel_height_scale(const MaterialPaintLayer &layer, const int channel)
{
  if (channel < 0 || channel >= PAINT_MATERIAL_CHANNEL_NUM) {
    return 1.0f;
  }
  return 1.0f + layer.channel_settings[channel].height_scale_delta;
}

bool BKE_paint_layers_channel_height_scale_set(Material &ma,
                                               MaterialPaintLayer &layer,
                                               const int channel,
                                               const float scale)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  /* The scale is the Height channel's own: everywhere else the request names a channel the field
   * was never meant for. */
  if (channel != PAINT_MATERIAL_CHANNEL_HEIGHT || !paint_layer_owned(ma, &layer)) {
    return false;
  }
  const float delta = clamp_f(scale, PAINT_HEIGHT_SCALE_MIN, PAINT_HEIGHT_SCALE_MAX) - 1.0f;
  if (layer.channel_settings[channel].height_scale_delta == delta) {
    return true;
  }
  layer.channel_settings[channel].height_scale_delta = delta;
  /* The scale is an input of the generated height chain, like the row's opacity: a value edit. */
  BKE_paint_layers_tag_value_edited(ma);
  return true;
}

int BKE_paint_layers_channel_height_blend(const MaterialPaintLayer &layer, const int channel)
{
  if (channel < 0 || channel >= PAINT_MATERIAL_CHANNEL_NUM) {
    return MA_PAINT_LAYER_HEIGHT_BLEND_INHERIT;
  }
  return layer.channel_settings[channel].height_blend;
}

int BKE_paint_layers_channel_height_blend_effective(const MaterialPaintLayer &layer,
                                                    const int channel)
{
  if (channel != PAINT_MATERIAL_CHANNEL_HEIGHT) {
    return MA_PAINT_LAYER_HEIGHT_BLEND_INHERIT;
  }
  const int height_blend = BKE_paint_layers_channel_height_blend(layer, channel);
  if (height_blend != MA_PAINT_LAYER_HEIGHT_BLEND_INHERIT) {
    return height_blend;
  }
  /* An Inherit row follows its ordinary blend, but only Mix, Add and Subtract keep their meaning in
   * the delta space. The ordinary Mix is the same step and keeps the GPU preview, so it stays
   * Inherit; anything else is a colour operation with no height analogue and reads as Mix. */
  switch (eMaterialPaintLayerBlend(BKE_paint_layers_channel_blend_effective(layer, channel))) {
    case MA_PAINT_LAYER_BLEND_MIX:
      return MA_PAINT_LAYER_HEIGHT_BLEND_INHERIT;
    case MA_PAINT_LAYER_BLEND_ADD:
      return MA_PAINT_LAYER_HEIGHT_BLEND_ADD;
    case MA_PAINT_LAYER_BLEND_SUBTRACT:
      return MA_PAINT_LAYER_HEIGHT_BLEND_SUBTRACT;
    default:
      return MA_PAINT_LAYER_HEIGHT_BLEND_MIX;
  }
}

bool BKE_paint_layers_channel_height_blend_set(Material &ma,
                                               MaterialPaintLayer &layer,
                                               const int channel,
                                               const int height_blend)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (channel != PAINT_MATERIAL_CHANNEL_HEIGHT || !paint_layer_owned(ma, &layer)) {
    return false;
  }
  if (height_blend < MA_PAINT_LAYER_HEIGHT_BLEND_INHERIT ||
      height_blend > MA_PAINT_LAYER_HEIGHT_BLEND_COMPARE)
  {
    return false;
  }
  if (layer.channel_settings[channel].height_blend == height_blend) {
    return true;
  }
  layer.channel_settings[channel].height_blend = int8_t(height_blend);
  /* The height modes are different nodes of the generated chain, the way the colour blends are
   * types of the Mix node: a structural edit. */
  BKE_paint_layers_tag_edited(ma);
  return true;
}

bool BKE_paint_layers_channel_height_write(const MaterialPaintLayer &layer)
{
  return (layer.channel_settings[PAINT_MATERIAL_CHANNEL_HEIGHT].height_flag &
          MA_PAINT_LAYER_CHANNEL_HEIGHT_WRITE_SKIP) == 0;
}

bool BKE_paint_layers_channel_height_write_set(Material &ma,
                                               MaterialPaintLayer &layer,
                                               const bool write)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_owned(ma, &layer)) {
    return false;
  }
  const bool writes = BKE_paint_layers_channel_height_write(layer);
  if (writes == write) {
    return true;
  }
  SET_FLAG_FROM_TEST(layer.channel_settings[PAINT_MATERIAL_CHANNEL_HEIGHT].height_flag,
                     !write,
                     MA_PAINT_LAYER_CHANNEL_HEIGHT_WRITE_SKIP);
  /* The row leaves the Height chain of the graph and of the CPU stack, the way a row that stops
   * participating does: a structural edit. The bake hash reads the flag, so the caches follow. */
  BKE_paint_layers_tag_edited(ma);
  return true;
}

bool BKE_paint_layers_set_opacity(Material &ma, MaterialPaintLayer *layer, const float opacity)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_owned(ma, layer)) {
    return false;
  }
  const bool was_pass_through = BKE_paint_layers_folder_is_pass_through(*layer);
  layer->opacity = clamp_f(opacity, 0.0f, 1.0f);
  /* Opacity is an input of the row's group, so this is value-only -- unless it moves a folder
   * across the Pass Through boundary, which changes which nodes exist. */
  if (BKE_paint_layers_folder_is_pass_through(*layer) != was_pass_through) {
    BKE_paint_layers_tag_edited(ma);
  }
  else {
    BKE_paint_layers_tag_value_edited(ma);
  }
  /* Same as the per-channel opacity: an inlined folder has no blend node for a record to name. */
  if (BKE_paint_layers_folder_is_pass_through(*layer)) {
    bke::paint_layers::paint_layers_blend_tier_forget_row(ma, layer->marker);
  }
  return true;
}

bool BKE_paint_layers_set_enabled(Material &ma, MaterialPaintLayer *layer, const bool enabled)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_owned(ma, layer)) {
    return false;
  }
  SET_FLAG_FROM_TEST(layer->flag, enabled, MA_PAINT_LAYER_ENABLED);
  if (paint_layer_kind_transforms_input(*layer)) {
    /* A transform effect has no opacity input to fold the flag into: switching it off removes its
     * chain from the owner's reads, and the clip and Normal remap with it. That is a different
     * shape of graph, and of the CPU and GPU descriptions, so it takes the full rebuild. */
    BKE_paint_layers_tag_edited(ma);
    return true;
  }
  /* The enabled flag is folded into the row's opacity input (see BKE_paint_layers_effective_opacity),
   * so switching a row off is a value, not a different shape of graph. */
  BKE_paint_layers_tag_value_edited(ma);
  return true;
}

bool BKE_paint_layers_set_color_tag(Material &ma, MaterialPaintLayer *layer, const int color_tag)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  /* A display tag, but stored on the row and copied with it: a pointer outside the description is
   * refused like every other setter. */
  if (!paint_layer_owned(ma, layer)) {
    return false;
  }
  /* Only a group is offered a tag, and only the values the UI can draw are accepted. Clearing is
   * always allowed: a row that stopped being a folder must not keep carrying an invisible tag. */
  if (color_tag < MA_PAINT_LAYER_COLOR_NONE || color_tag >= MA_PAINT_LAYER_COLOR_TOT) {
    return false;
  }
  if (color_tag != MA_PAINT_LAYER_COLOR_NONE && !BKE_paint_layers_is_folder(*layer)) {
    return false;
  }
  if (layer->color_tag == color_tag) {
    return true;
  }
  layer->color_tag = int8_t(color_tag);
  /* Nothing evaluated reads the tag: it is a list-drawing concern like a collection's color, so no
   * graph regeneration and no depsgraph tag. The callers (RNA's update callback, the Outliner's
   * row edit) notify the views that draw it. */
  return true;
}

float BKE_paint_layers_mapping_scale_normalize(const float scale)
{
  /* Old files read back as zeroes; a zero axis would collapse UVs, so it means one. A NaN or an
   * infinity cannot place the tile either, and dividing by it would poison the tile centre. */
  if (scale == 0.0f || !std::isfinite(scale)) {
    return 1.0f;
  }
  if (fabsf(scale) < PAINT_LAYER_MAPPING_SCALE_MIN) {
    return copysignf(PAINT_LAYER_MAPPING_SCALE_MIN, scale);
  }
  return scale;
}

bool BKE_paint_layers_row_is_fill(const MaterialPaintLayer &row)
{
  /* A Layer's content or a content correction's: a mask fill correction is refused by the Mask-mode
   * target resolve, not here (see the declaration). */
  return ELEM(row.role, MA_PAINT_LAYER_ROLE_LAYER, MA_PAINT_LAYER_ROLE_EFFECT) &&
         paint_layer_kind_has_flag(row, PAINT_LAYER_KIND_FLAT_VALUE);
}

bool BKE_paint_layers_fill_reads_map(const Material &ma,
                                     const MaterialPaintLayer &row,
                                     const int channel)
{
  /* A Fill is never painted, but its channels may hold their own image, which is then a texture
   * source for that channel only; the other channels keep the constant. */
  if (!BKE_paint_layers_row_is_fill(row) || paint_layer_channel_filtered(ma, channel)) {
    return false;
  }
  const MaterialPaintLayerChannel *record = paint_layer_channel_find(row, channel);
  return paint_layer_channel_live(record) && record->image != nullptr;
}

bool BKE_paint_layers_mapping_supported(const Material &ma, const MaterialPaintLayer &layer)
{
  /* A transform effect's mapping is its own parameter set, not a mapping of a map it owns: the
   * fold and the transform it keeps are what the owner's content reads go through, wherever the
   * owner reads a map (see #BKE_paint_layers_input_transforms_get). Its mapping is supported
   * whatever the owner lays, so the panel, the gizmo and the value sync are the ones every
   * mapped row shares. */
  if (paint_layer_kind_transforms_input(layer)) {
    return true;
  }
  /* A Material row reads its source at the row's UV: a live Image Texture and a rendered channel
   * map are read through the row's Mapping, and the source graph is wrapped with the same
   * transform inside its wrapper. The source must exist; a material with no node tree has nothing
   * for the mapping to move. */
  if (paint_layer_kind_has_flag(layer, PAINT_LAYER_KIND_READS_SOURCE)) {
    if (BKE_paint_layers_material_row_reads_render(layer))
    {
      /* A canvas row reads its baked maps like an image at the row's UV: the Mapping moves that
       * read whatever the source's graph does, so the reads-UV check of a live row has no say
       * here (the render does not follow the row's UV). A narrowed Live row reads the same
       * rendered result, so its Mapping has the same say. The source must exist. */
      return layer.material != nullptr;
    }
    return layer.material != nullptr && layer.material->nodetree != nullptr &&
           BKE_paint_layers_source_reads_uv(*layer.material);
  }
  /* A generator's own UV line is its parameter, not a mapping of a map it owns. */
  if (paint_layer_kind_has_flag(layer, PAINT_LAYER_KIND_GENERATES)) {
    return false;
  }
  if (layer.role == MA_PAINT_LAYER_ROLE_MASK_ITEM) {
    /* The base mask is the layer's own mask: the Mask brush paints it and it takes no map of its
     * own, so there is nothing for a remap to move. A Fill correction above it reads the map it was
     * given and keeps its Mapping; every other mask item owns no mappable map. */
    if (!paint_layer_mask_item_is_fill_correction(layer)) {
      return false;
    }
    /* A mask is scalar over its owner; its map lives in the Base Color record of the item itself,
     * which the global channel set never filters. */
    const MaterialPaintLayerChannel *record = paint_layer_channel_find(
        layer, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
    return paint_layer_channel_live(record) && record->image != nullptr;
  }
  /* Only a Fill's own map repeats under the remap: a painted map is written by strokes at the raw
   * UV, and a filter owns no map to move. */
  if (!paint_layer_kind_has_flag(layer, PAINT_LAYER_KIND_FLAT_VALUE)) {
    return false;
  }
  for (const int channel : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
    if (BKE_paint_layers_fill_reads_map(ma, layer, channel)) {
      return true;
    }
  }
  return false;
}

bool BKE_paint_layers_row_is_paintable(const MaterialPaintLayer &row)
{
  return !paint_layer_kind_has_flag(row, PAINT_LAYER_KIND_FLAT_VALUE) &&
         !paint_layer_kind_has_flag(row, PAINT_LAYER_KIND_READS_SOURCE) &&
         !paint_layer_kind_reads_anchor_point(row) && !paint_layer_kind_is_anchor_point_marker(row) &&
         !paint_layer_kind_has_flag(row, PAINT_LAYER_KIND_GENERATES);
}

bool BKE_paint_layers_mapping_enabled_get(const MaterialPaintLayer &layer)
{
  return (layer.mapping.flag & MA_PAINT_LAYER_MAPPING_DISABLED) == 0;
}

bool BKE_paint_layers_mapping_applies(const Material &ma, const MaterialPaintLayer &layer)
{
  return BKE_paint_layers_mapping_enabled_get(layer) &&
         BKE_paint_layers_mapping_supported(ma, layer);
}

bool BKE_paint_layers_mapping_available(const Material &ma, const MaterialPaintLayer &layer)
{
  if (BKE_paint_layers_mapping_supported(ma, layer)) {
    return true;
  }
  /* A Fill keeps its mapping before it has a map to move: the values are part of the row, and the
   * panel and the gizmo edit them from the start. Only a Fill can wait that way -- a painted map
   * is addressed at the raw UV, and a filter, a folder or a generator owns nothing to remap. The
   * base mask is no Fill of its own: the Mask brush paints its map at the raw UV, so it takes no
   * mapping to edit, with a map or without. */
  return paint_layer_mask_item_is_fill_correction(layer);
}

bool BKE_paint_layers_mapping_is_identity(const MaterialPaintLayer &layer)
{
  /* The values the Mapping panel shows as "no change"; a zeroed scale reads as one. Leave a small
   * tolerance so an edit that returns to the default does not keep a remap alive. */
  constexpr float epsilon = 1e-6f;
  return fabsf(layer.mapping.offset[0]) <= epsilon &&
         fabsf(layer.mapping.offset[1]) <= epsilon &&
         fabsf(BKE_paint_layers_mapping_scale_normalize(layer.mapping.scale[0]) - 1.0f) <=
             epsilon &&
         fabsf(BKE_paint_layers_mapping_scale_normalize(layer.mapping.scale[1]) - 1.0f) <=
             epsilon &&
         fabsf(layer.mapping.rotation) <= epsilon;
}

blender::Vector<const MaterialPaintLayer *, 4> BKE_paint_layers_active_transform_effects(
    const Material &ma, const MaterialPaintLayer &row)
{
  blender::Vector<const MaterialPaintLayer *, 4> effects;
  for (const MaterialPaintLayer &effect : row.effects) {
    if ((effect.flag & MA_PAINT_LAYER_ENABLED) != 0 && paint_layer_kind_transforms_input(effect) &&
        BKE_paint_layers_mapping_remaps(ma, effect))
    {
      effects.append(&effect);
    }
  }
  return effects;
}

bool BKE_paint_layers_mapping_remaps(const Material &ma, const MaterialPaintLayer &layer)
{
  if (!BKE_paint_layers_mapping_applies(ma, layer)) {
    return false;
  }
  /* A transform effect in the mask resamples the grey the mask has built up (the mask effect
   * cache), so the grey it bakes is already moved. Remapping that map once more through the item's
   * own mapping on read would transform it twice. */
  if (layer.role == MA_PAINT_LAYER_ROLE_MASK_ITEM && paint_layer_kind_transforms_input(layer)) {
    return false;
  }
  /* An identity transform with Repeat reads the map exactly as the unmapped path does. Clip still
   * needs the mapping to test the unit square, and a Mirror fold moves the UVs on its own. */
  return !BKE_paint_layers_mapping_is_identity(layer) ||
         BKE_paint_layers_mapping_wrap_get(layer) != MA_PAINT_LAYER_MAPPING_WRAP_REPEAT ||
         BKE_paint_layers_mapping_mirror_get(layer) != 0;
}

/**
 * Tag a value edit, rebuilding the row's shape when it crosses the identity boundary: the graph
 * has no Mapping chain at identity with Repeat, so moving off it adds nodes that a value-only sync
 * cannot create.
 */
static void mapping_tag_value_edit(Material &ma,
                                   const MaterialPaintLayer &layer,
                                   const bool remapped_before)
{
  if (remapped_before != BKE_paint_layers_mapping_remaps(ma, layer)) {
    BKE_paint_layers_tag_edited(ma);
  }
  else {
    BKE_paint_layers_tag_value_edited(ma);
  }
}

bool BKE_paint_layers_mapping_set_enabled(Material &ma,
                                          MaterialPaintLayer *layer,
                                          const bool enabled)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_owned(ma, layer) ||
      (enabled && !BKE_paint_layers_mapping_available(ma, *layer)))
  {
    return false;
  }
  const bool changed = BKE_paint_layers_mapping_enabled_get(*layer) != enabled;
  SET_FLAG_FROM_TEST(layer->mapping.flag, !enabled, MA_PAINT_LAYER_MAPPING_DISABLED);
  if (changed) {
    /* The row gains or loses its remap, which is a different shape of stack. */
    BKE_paint_layers_tag_edited(ma);
  }
  return true;
}

bool BKE_paint_layers_mapping_set_offset(Material &ma,
                                         MaterialPaintLayer *layer,
                                         const float offset[2])
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_owned(ma, layer)) {
    return false;
  }
  const bool remapped_before = BKE_paint_layers_mapping_remaps(ma, *layer);
  copy_v2_v2(layer->mapping.offset, offset);
  mapping_tag_value_edit(ma, *layer, remapped_before);
  return true;
}

bool BKE_paint_layers_mapping_set_scale(Material &ma,
                                        MaterialPaintLayer *layer,
                                        const float scale[2])
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_owned(ma, layer)) {
    return false;
  }
  const bool remapped_before = BKE_paint_layers_mapping_remaps(ma, *layer);
  /* Normalize through the one helper every consumer shares, so zeroes from old files and tiny
   * values behave the same everywhere. */
  float next[2] = {BKE_paint_layers_mapping_scale_normalize(scale[0]),
                   BKE_paint_layers_mapping_scale_normalize(scale[1])};
  if (BKE_paint_layers_mapping_scale_lock_get(*layer)) {
    /* The caller hands over both axes, so the edited one is the one that moved from the stored
     * value; when both moved (a multi-drag) the first axis leads. */
    const float stored_x = BKE_paint_layers_mapping_scale_normalize(layer->mapping.scale[0]);
    const float lead = (next[0] != stored_x) ? next[0] : next[1];
    next[0] = lead;
    next[1] = lead;
  }
  copy_v2_v2(layer->mapping.scale, next);
  mapping_tag_value_edit(ma, *layer, remapped_before);
  return true;
}

static void transform_pivot_term(const MaterialPaintLayerMapping &mapping,
                                 const float scale[2],
                                 float rotation,
                                 float r_term[2]);

/** Whether \a layer is a Transform Mapping effect, the one kind that keeps a pivot. */
static bool transform_has_pivot(const MaterialPaintLayer &layer)
{
  return paint_layer_kind_transforms_input(layer) &&
         layer.kind_subtype == MA_PAINT_LAYER_FILTER_TRANSFORM;
}

bool BKE_paint_layers_mapping_set_values(Material &ma,
                                         MaterialPaintLayer *layer,
                                         const float offset[2],
                                         const float scale[2],
                                         const float rotation)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_owned(ma, layer)) {
    return false;
  }
  const bool remapped_before = BKE_paint_layers_mapping_remaps(ma, *layer);
  float next[2] = {BKE_paint_layers_mapping_scale_normalize(scale[0]),
                   BKE_paint_layers_mapping_scale_normalize(scale[1])};
  if (BKE_paint_layers_mapping_scale_lock_get(*layer)) {
    /* The caller owns the lead axis here, so a locked row takes the X value. */
    next[1] = next[0];
  }
  copy_v2_v2(layer->mapping.offset, offset);
  if (transform_has_pivot(*layer)) {
    /* The caller (the gizmo) speaks in the offset the canvas shows, the effective one: store what
     * leaves that offset once the pivot's share is added back. */
    float term[2];
    transform_pivot_term(layer->mapping, next, rotation, term);
    layer->mapping.offset[0] -= term[0];
    layer->mapping.offset[1] -= term[1];
  }
  copy_v2_v2(layer->mapping.scale, next);
  layer->mapping.rotation = rotation;
  mapping_tag_value_edit(ma, *layer, remapped_before);
  return true;
}

bool BKE_paint_layers_mapping_scale_lock_get(const MaterialPaintLayer &layer)
{
  return (layer.mapping.flag & MA_PAINT_LAYER_MAPPING_SCALE_UNLOCKED) == 0;
}

bool BKE_paint_layers_mapping_set_scale_lock(Material &ma,
                                             MaterialPaintLayer *layer,
                                             const bool locked)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_owned(ma, layer)) {
    return false;
  }
  const bool remapped_before = BKE_paint_layers_mapping_remaps(ma, *layer);
  SET_FLAG_FROM_TEST(layer->mapping.flag, !locked, MA_PAINT_LAYER_MAPPING_SCALE_UNLOCKED);
  if (locked) {
    /* Locking joins the axes at the first one, so what the row shows stays where the user left
     * the X value. A value-only change like any other scale edit. */
    const float joined = BKE_paint_layers_mapping_scale_normalize(layer->mapping.scale[0]);
    layer->mapping.scale[0] = joined;
    layer->mapping.scale[1] = joined;
    mapping_tag_value_edit(ma, *layer, remapped_before);
  }
  return true;
}

bool BKE_paint_layers_mapping_set_rotation(Material &ma,
                                           MaterialPaintLayer *layer,
                                           const float rotation)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_owned(ma, layer)) {
    return false;
  }
  const bool remapped_before = BKE_paint_layers_mapping_remaps(ma, *layer);
  layer->mapping.rotation = rotation;
  mapping_tag_value_edit(ma, *layer, remapped_before);
  return true;
}

bool BKE_paint_layers_mapping_reset_raw_uv(Material &ma, MaterialPaintLayer *layer)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_owned(ma, layer)) {
    return false;
  }
  const bool remapped_before = BKE_paint_layers_mapping_remaps(ma, *layer);
  /* Keep the projection payload: a Canvas Text Decal restores the frame it authored when it goes
   * back to Projected. Only the read the mapping applies is reset. */
  layer->mapping.space = MA_PAINT_LAYER_MAPPING_SPACE_UV;
  zero_v2(layer->mapping.offset);
  layer->mapping.scale[0] = 1.0f;
  layer->mapping.scale[1] = 1.0f;
  layer->mapping.rotation = 0.0f;
  layer->mapping.wrap = MA_PAINT_LAYER_MAPPING_WRAP_CLIP;
  mapping_tag_value_edit(ma, *layer, remapped_before);
  return true;
}

/**
 * Where the middle of the map lands on the canvas: the inverse of `sample = S * R * uv + offset`
 * read at the middle of the map. It is the tile's position as the user sees it -- the gizmo's
 * anchor ring -- and what a scale or rotation edit has to hold still. The public read for the UI
 * is #BKE_paint_layers_mapping_tile_center.
 */
static void mapping_tile_center(const MaterialPaintLayerMapping &mapping, float r_center[2])
{
  const float scale_x = BKE_paint_layers_mapping_scale_normalize(mapping.scale[0]);
  const float scale_y = BKE_paint_layers_mapping_scale_normalize(mapping.scale[1]);
  BLI_assert(scale_x != 0.0f && scale_y != 0.0f && std::isfinite(scale_x) &&
             std::isfinite(scale_y));
  const float cos_rot = cosf(mapping.rotation);
  const float sin_rot = sinf(mapping.rotation);
  const float u = (0.5f - mapping.offset[0]) / scale_x;
  const float v = (0.5f - mapping.offset[1]) / scale_y;
  /* S^-1, then R^-1: the transform inverted back to the canvas. */
  r_center[0] = cos_rot * u + sin_rot * v;
  r_center[1] = -sin_rot * u + cos_rot * v;
}

/** The offset that centres the tile on \a center for \a mapping's scale and rotation. */
static void mapping_offset_for_tile_center(const MaterialPaintLayerMapping &mapping,
                                           const float center[2],
                                           float r_offset[2])
{
  const float scale_x = BKE_paint_layers_mapping_scale_normalize(mapping.scale[0]);
  const float scale_y = BKE_paint_layers_mapping_scale_normalize(mapping.scale[1]);
  const float cos_rot = cosf(mapping.rotation);
  const float sin_rot = sinf(mapping.rotation);
  /* The map coordinate read at \a center is 0.5: offset = 0.5 - S * R * center. */
  r_offset[0] = 0.5f - scale_x * (cos_rot * center[0] - sin_rot * center[1]);
  r_offset[1] = 0.5f - scale_y * (sin_rot * center[0] + cos_rot * center[1]);
}

/**
 * Offset the row's tile back onto \a center after its scale or rotation moved. The edit has
 * already tagged the row, so write the offset without a second tag: two would sync the same values
 * twice for one operator step.
 */
static void mapping_hold_tile_center(MaterialPaintLayer *layer, const float center[2])
{
  mapping_offset_for_tile_center(layer->mapping, center, layer->mapping.offset);
}

/**
 * Apply \a edit to the row's mapping and offset the tile back onto the centre it held before the
 * edit: the one shape every tile-holding edit shares, so a new one is a one-line wrapper below.
 * \a edit returning false refuses the whole thing, and nothing is moved.
 */
template<typename Edit>
static bool mapping_edit_holding_tile(Material &ma, MaterialPaintLayer *layer, Edit &&edit)
{
  if (!paint_layer_owned(ma, layer)) {
    return false;
  }
  float center[2];
  mapping_tile_center(layer->mapping, center);
  const bool remapped_before = BKE_paint_layers_mapping_remaps(ma, *layer);
  if (!edit()) {
    return false;
  }
  /* A pivoted effect already holds its pivot still whatever the scale and rotation do, which is
   * the point it turns about; only a row without one holds its tile. */
  if (!transform_has_pivot(*layer)) {
    mapping_hold_tile_center(layer, center);
  }
  /* The edit tagged against the offset it found; the held offset may land the row on the other side
   * of the identity boundary, which only a rebuild can follow. */
  if (remapped_before != BKE_paint_layers_mapping_remaps(ma, *layer)) {
    BKE_paint_layers_tag_edited(ma);
  }
  return true;
}

void BKE_paint_layers_mapping_tile_center(const MaterialPaintLayer &layer, float r_center[2])
{
  mapping_tile_center(layer.mapping, r_center);
}

bool BKE_paint_layers_mapping_set_scale_holding_tile(Material &ma,
                                                     MaterialPaintLayer *layer,
                                                     const float scale[2])
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  return mapping_edit_holding_tile(ma, layer, [&] {
    return BKE_paint_layers_mapping_set_scale(ma, layer, scale);
  });
}

bool BKE_paint_layers_mapping_set_rotation_holding_tile(Material &ma,
                                                        MaterialPaintLayer *layer,
                                                        const float rotation)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  return mapping_edit_holding_tile(ma, layer, [&] {
    return BKE_paint_layers_mapping_set_rotation(ma, layer, rotation);
  });
}

/** What the pivot adds to the stored offset: `p - S * R * p`, for the given scale and rotation. */
static void transform_pivot_term(const MaterialPaintLayerMapping &mapping,
                                 const float scale[2],
                                 const float rotation,
                                 float r_term[2])
{
  const float *pivot = mapping.mirror_center;
  const float cos_rot = cosf(rotation);
  const float sin_rot = sinf(rotation);
  const float scale_x = BKE_paint_layers_mapping_scale_normalize(scale[0]);
  const float scale_y = BKE_paint_layers_mapping_scale_normalize(scale[1]);
  r_term[0] = pivot[0] - scale_x * (cos_rot * pivot[0] - sin_rot * pivot[1]);
  r_term[1] = pivot[1] - scale_y * (sin_rot * pivot[0] + cos_rot * pivot[1]);
}

void BKE_paint_layers_transform_effective_offset(const MaterialPaintLayer &layer, float r_offset[2])
{
  copy_v2_v2(r_offset, layer.mapping.offset);
  if (!paint_layer_kind_transforms_input(layer) || layer.kind_subtype != MA_PAINT_LAYER_FILTER_TRANSFORM)
  {
    return;
  }
  /* `S * R * (uv - p) + p + offset` folded into the plain `S * R * uv + offset'` every backend
   * already evaluates, so the pivot needs no change of the CPU, the graph or the GPU math. */
  float term[2];
  transform_pivot_term(layer.mapping, layer.mapping.scale, layer.mapping.rotation, term);
  r_offset[0] += term[0];
  r_offset[1] += term[1];
}

bool BKE_paint_layers_set_transform_pivot(Material &ma,
                                          MaterialPaintLayer *layer,
                                          const float pivot[2])
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_owned(ma, layer) || pivot == nullptr || !isfinite(pivot[0]) ||
      !isfinite(pivot[1]) || !paint_layer_kind_transforms_input(*layer) ||
      layer->kind_subtype != MA_PAINT_LAYER_FILTER_TRANSFORM)
  {
    return false;
  }
  /* Moving the pivot must not move the content: keep the effective offset, so the stored one
   * absorbs the difference (the way Transform Selection moves its pivot). */
  float effective[2];
  BKE_paint_layers_transform_effective_offset(*layer, effective);
  copy_v2_v2(layer->mapping.mirror_center, pivot);
  float with_new_pivot[2];
  BKE_paint_layers_transform_effective_offset(*layer, with_new_pivot);
  layer->mapping.offset[0] += effective[0] - with_new_pivot[0];
  layer->mapping.offset[1] += effective[1] - with_new_pivot[1];
  BKE_paint_layers_tag_value_edited(ma);
  return true;
}

bool BKE_paint_layers_mapping_set_scale_lock_holding_tile(Material &ma,
                                                          MaterialPaintLayer *layer,
                                                          const bool locked)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  return mapping_edit_holding_tile(ma, layer, [&] {
    return BKE_paint_layers_mapping_set_scale_lock(ma, layer, locked);
  });
}

void BKE_paint_layers_mapping_wrap_axes(const int16_t wrap, bool &r_repeat_u, bool &r_repeat_v)
{
  r_repeat_u = ELEM(wrap, MA_PAINT_LAYER_MAPPING_WRAP_REPEAT, MA_PAINT_LAYER_MAPPING_WRAP_REPEAT_X);
  r_repeat_v = ELEM(wrap, MA_PAINT_LAYER_MAPPING_WRAP_REPEAT, MA_PAINT_LAYER_MAPPING_WRAP_REPEAT_Y);
}

int16_t BKE_paint_layers_mapping_wrap_get(const MaterialPaintLayer &layer)
{
  /* An out-of-range stored value reads as Repeat, the behavior before the option existed. */
  return (layer.mapping.wrap >= MA_PAINT_LAYER_MAPPING_WRAP_REPEAT &&
          layer.mapping.wrap <= MA_PAINT_LAYER_MAPPING_WRAP_CLIP) ?
             layer.mapping.wrap :
             int16_t(MA_PAINT_LAYER_MAPPING_WRAP_REPEAT);
}

bool BKE_paint_layers_mapping_set_wrap(Material &ma, MaterialPaintLayer *layer, const int16_t wrap)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_owned(ma, layer)) {
    return false;
  }
  if (wrap < MA_PAINT_LAYER_MAPPING_WRAP_REPEAT || wrap > MA_PAINT_LAYER_MAPPING_WRAP_CLIP) {
    return false;
  }
  if (layer->mapping.wrap == wrap) {
    return true;
  }
  layer->mapping.wrap = wrap;
  /* The wrap adds or removes the clip factor's nodes, which is topology. */
  BKE_paint_layers_tag_edited(ma);
  return true;
}

/* The mapping flags share one word, so a bit given to two meanings turns one switch into the
 * other: Mirror U once sat on the bit of the Disabled flag, and turning it on switched the whole
 * mapping off. Every flag is listed here so that a new one cannot overlap. */
namespace {
constexpr int mapping_flag_bits[] = {MA_PAINT_LAYER_MAPPING_ENABLED_DEPRECATED,
                                     MA_PAINT_LAYER_MAPPING_SCALE_UNLOCKED,
                                     MA_PAINT_LAYER_MAPPING_DISABLED,
                                     MA_PAINT_LAYER_MAPPING_MIRROR_U,
                                     MA_PAINT_LAYER_MAPPING_MIRROR_V,
                                     MA_PAINT_LAYER_MAPPING_MIRROR_ENABLED,
                                     MA_PAINT_LAYER_MAPPING_MIRROR_U_NEGATIVE,
                                     MA_PAINT_LAYER_MAPPING_MIRROR_V_NEGATIVE};

/* The axes and their direction bits, which travel together as one "axes" word. */
constexpr int16_t MIRROR_AXES_ALL =
    MA_PAINT_LAYER_MAPPING_MIRROR_U | MA_PAINT_LAYER_MAPPING_MIRROR_V |
    MA_PAINT_LAYER_MAPPING_MIRROR_U_NEGATIVE | MA_PAINT_LAYER_MAPPING_MIRROR_V_NEGATIVE;

/* A direction bit means nothing without its axis; dropping it keeps equal folds equal in the
 * hashes and the graph shape. */
int16_t mirror_axes_drop_orphans(int16_t axes)
{
  if ((axes & MA_PAINT_LAYER_MAPPING_MIRROR_U) == 0) {
    axes &= ~MA_PAINT_LAYER_MAPPING_MIRROR_U_NEGATIVE;
  }
  if ((axes & MA_PAINT_LAYER_MAPPING_MIRROR_V) == 0) {
    axes &= ~MA_PAINT_LAYER_MAPPING_MIRROR_V_NEGATIVE;
  }
  return axes;
}
constexpr bool mapping_flag_bits_are_disjoint()
{
  int seen = 0;
  for (const int bit : mapping_flag_bits) {
    if ((seen & bit) != 0 || bit == 0 || (bit & (bit - 1)) != 0) {
      return false;
    }
    seen |= bit;
  }
  return true;
}
static_assert(mapping_flag_bits_are_disjoint(),
              "Layer mapping flags must each own a single, distinct bit");
}  // namespace

int16_t BKE_paint_layers_mapping_mirror_axes_get(const MaterialPaintLayer &layer)
{
  return layer.mapping.flag & MIRROR_AXES_ALL;
}

bool BKE_paint_layers_mapping_mirror_enabled_get(const MaterialPaintLayer &layer)
{
  /* Only a Mirror effect folds: a row's own mapping (a Fill) leaves the fold to the effect, which
   * works with every projection. Stale bits of an older file on such a row therefore read as off,
   * which keeps every consumer (CPU, graph, shader, bake hash) in step without a versioning pass. */
  if (!paint_layer_owns_mirror_fold(layer)) {
    return false;
  }
  return (layer.mapping.flag & MA_PAINT_LAYER_MAPPING_MIRROR_ENABLED) != 0;
}

int16_t BKE_paint_layers_mapping_mirror_get(const MaterialPaintLayer &layer)
{
  return BKE_paint_layers_mapping_mirror_enabled_get(layer) ?
             mirror_axes_drop_orphans(BKE_paint_layers_mapping_mirror_axes_get(layer)) :
             int16_t(0);
}

bool BKE_paint_layers_mapping_mirror_applies(const Material &ma, const MaterialPaintLayer &layer)
{
  return BKE_paint_layers_mapping_applies(ma, layer) && BKE_paint_layers_mapping_mirror_get(layer);
}

bool BKE_paint_layers_mapping_mirror_available(const Material &ma, const MaterialPaintLayer &layer)
{
  /* A Mirror effect row is all fold: its mapping's axes and center are its whole parameter set,
   * so the Mirror UI is what edits it. No other row folds: the Mirror effect does it for them. */
  return paint_layer_owns_mirror_fold(layer) && BKE_paint_layers_mapping_supported(ma, layer);
}

bool BKE_paint_layers_mapping_set_mirror(Material &ma, MaterialPaintLayer *layer, int16_t axes)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_owned(ma, layer)) {
    return false;
  }
  /* A foreign bit is dropped rather than refused, so a caller may pass a raw flag word. */
  axes = mirror_axes_drop_orphans(axes & MIRROR_AXES_ALL);
  if (axes != 0 && !BKE_paint_layers_mapping_mirror_available(ma, *layer)) {
    return false;
  }
  const int16_t current = BKE_paint_layers_mapping_mirror_get(*layer);
  if (current == axes) {
    return true;
  }
  if (axes == 0) {
    /* Off keeps the configured axes, so switching Mirror back on restores them. */
    layer->mapping.flag &= ~MA_PAINT_LAYER_MAPPING_MIRROR_ENABLED;
  }
  else {
    layer->mapping.flag &= ~MIRROR_AXES_ALL;
    layer->mapping.flag |= axes | MA_PAINT_LAYER_MAPPING_MIRROR_ENABLED;
  }
  /* The row's chain gains or loses the fold and its Normal flip, which is a different shape. */
  BKE_paint_layers_tag_edited(ma);
  return true;
}

bool BKE_paint_layers_mapping_set_mirror_axes(Material &ma, MaterialPaintLayer *layer, int16_t axes)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_owned(ma, layer)) {
    return false;
  }
  axes &= MIRROR_AXES_ALL;
  /* Clearing is always allowed, as in #BKE_paint_layers_mapping_set_mirror; storing axes is not.
   * RNA writes this word bit by bit (mapping_mirror_u/v/_negative), so a script, a driver or an
   * animation could otherwise park Mirror bits on a row that reads them as off, which the hashes of
   * the raw flag would then see. */
  if (axes != 0 && !BKE_paint_layers_mapping_mirror_available(ma, *layer)) {
    return false;
  }
  /* Orphan direction bits stay stored: a direction picked before its axis is switched on must
   * survive until the axis is. Only a row that owns the fold gets here, so no other row keeps
   * bits nothing reads. */
  if (axes == BKE_paint_layers_mapping_mirror_axes_get(*layer)) {
    return true;
  }
  layer->mapping.flag &= ~MIRROR_AXES_ALL;
  layer->mapping.flag |= axes;
  if (BKE_paint_layers_mapping_mirror_enabled_get(*layer)) {
    BKE_paint_layers_tag_edited(ma);
  }
  return true;
}

bool BKE_paint_layers_mapping_set_mirror_enabled(Material &ma,
                                                 MaterialPaintLayer *layer,
                                                 const bool enabled)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_owned(ma, layer)) {
    return false;
  }
  if (enabled == BKE_paint_layers_mapping_mirror_enabled_get(*layer)) {
    return true;
  }
  if (enabled && !BKE_paint_layers_mapping_mirror_available(ma, *layer)) {
    return false;
  }
  if (enabled) {
    layer->mapping.flag |= MA_PAINT_LAYER_MAPPING_MIRROR_ENABLED;
  }
  else {
    layer->mapping.flag &= ~MA_PAINT_LAYER_MAPPING_MIRROR_ENABLED;
  }
  BKE_paint_layers_tag_edited(ma);
  return true;
}

void BKE_paint_layers_mapping_mirror_center_get(const MaterialPaintLayer &layer, float r_center[2])
{
  copy_v2_v2(r_center, layer.mapping.mirror_center);
}

bool BKE_paint_layers_mapping_set_mirror_center(Material &ma,
                                                MaterialPaintLayer *layer,
                                                const float center[2])
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_owned(ma, layer) || center == nullptr) {
    return false;
  }
  if (!isfinite(center[0]) || !isfinite(center[1])) {
    return false;
  }
  /* Only a transform effect reads the field: a Mirror folds around it, a Transform Mapping turns
   * around it as its pivot (#BKE_paint_layers_set_transform_pivot). Every other row's mapping has
   * no fold and no pivot, so a center written there would be read by nothing but the raw hashes;
   * refused rather than stored, the way the axes are (#BKE_paint_layers_mapping_set_mirror_axes). */
  if (!paint_layer_kind_transforms_input(*layer)) {
    return false;
  }
  if (layer->mapping.mirror_center[0] == center[0] &&
      layer->mapping.mirror_center[1] == center[1])
  {
    return true;
  }
  copy_v2_v2(layer->mapping.mirror_center, center);
  /* The center is a value the fold nodes read, like the offset. The field is shared: a Transform
   * Mapping keeps its pivot in it (#BKE_paint_layers_set_transform_pivot), so a later cleanup must
   * not drop it as unused on the kinds that do not fold. */
  BKE_paint_layers_tag_value_edited(ma);
  return true;
}

bool BKE_paint_layers_rename(Material &ma, MaterialPaintLayer *layer, const char *name)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_in_stack_or_effect(ma, layer)) {
    return false;
  }
  STRNCPY(layer->name, name != nullptr ? name : "");
  BKE_paint_layers_tag_edited(ma);
  return true;
}

int BKE_paint_layers_blend_to_ramp(const eMaterialPaintLayerBlend blend)
{
  /* The Normal channel builds a plain Mix for the combine, so it answers the Mix code here. */
  return BKE_paint_blend_to_ramp(int(blend), MA_RAMP_BLEND);
}

/** Whether \a blend names one of the modes a Mix node cannot express (see #eMaterialPaintBlend). */
bool BKE_paint_layers_blend_is_extended(const eMaterialPaintLayerBlend blend)
{
  return ELEM(blend,
              MA_PAINT_LAYER_BLEND_HARD_LIGHT,
              MA_PAINT_LAYER_BLEND_VIVID_LIGHT,
              MA_PAINT_LAYER_BLEND_PIN_LIGHT,
              MA_PAINT_LAYER_BLEND_LINEAR_BURN,
              MA_PAINT_LAYER_BLEND_LIGHTER_COLOR,
              MA_PAINT_LAYER_BLEND_DARKER_COLOR);
}

bool paint_blend_code_is_extended(const int ramp_blend)
{
  /* The extended codes are exactly the #eMaterialPaintBlend range: past the Mix node's own and
   * short of anything after them. #BKE_paint_layers_blend_to_ramp never returns anything outside
   * #MA_RAMP_BLEND..#MA_PAINT_BLEND_DARKER_COLOR, so the upper bound is only ever a guard against
   * a caller passing an unrelated code. */
  return ramp_blend > MA_RAMP_EXCLUSION && ramp_blend <= MA_PAINT_BLEND_DARKER_COLOR;
}

bool BKE_paint_layers_set_blend(Material &ma,
                                MaterialPaintLayer *layer,
                                const eMaterialPaintLayerBlend blend)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_in_stack_or_effect(ma, layer)) {
    return false;
  }
  /* The Normal channel forces the combine operation by itself, and no other channel can express
   * it; a stored value would only ever be a switch the user cannot make effective. Replace belongs
   * to the Normal channel's per-channel setting alone. */
  if (ELEM(blend, MA_PAINT_LAYER_BLEND_NORMAL_COMBINE, MA_PAINT_LAYER_BLEND_NORMAL_REPLACE)) {
    return false;
  }
  /* A mask item is blended by a plain Mix node rather than by the shared Blend group, so the modes
   * past that node's range have no shape for it; the graph would show Mix while the CPU composite
   * computed the mode the description names. */
  if (layer->role == MA_PAINT_LAYER_ROLE_MASK_ITEM && BKE_paint_layers_blend_is_extended(blend)) {
    return false;
  }
  if (layer->blend == blend) {
    return true;
  }
  const uint64_t shape_before = bke::paint_layers::paint_layer_blend_shape(*layer);
  const uint64_t mask_before = bke::paint_layers::paint_layer_blend_dynamic_mask(ma, *layer);
  const bool height_builds =
      paint_layer_row_participates(ma, *layer, PAINT_MATERIAL_CHANNEL_HEIGHT) ||
      paint_layer_row_baked_channel(ma, *layer, PAINT_MATERIAL_CHANNEL_HEIGHT, nullptr);
  const int height_blend_before = BKE_paint_layers_channel_height_blend_effective(
      *layer, PAINT_MATERIAL_CHANNEL_HEIGHT);
  layer->blend = blend;
  /* Every channel that inherits the row's blend is being scrubbed by this edit, so it enters the
   * runtime tier; an override keeps its own blend and is left as it was. A channel the row no
   * longer builds -- including all of a folder that just became Pass Through -- drops its record,
   * or it would come back stale the next time the channel is built again. */
  for (int channel = 0; channel < PAINT_MATERIAL_CHANNEL_NUM; channel++) {
    if (!bke::paint_layers::paint_layer_blend_dynamic_eligible(ma, *layer, channel)) {
      bke::paint_layers::paint_layers_blend_tier_forget(ma, layer->marker, channel);
      continue;
    }
    if (layer->channel_settings[channel].blend < 0) {
      bke::paint_layers::paint_layers_blend_tier_note(ma, layer->marker, channel);
    }
  }
  /* A folder that this edit made Pass Through inlines again, so none of its channels has a blend
   * node; an empty mask alone would not say that, hence the row-wide forget. */
  if (BKE_paint_layers_folder_is_pass_through(*layer)) {
    bke::paint_layers::paint_layers_blend_tier_forget_row(ma, layer->marker);
  }
  /* A tier move rebuilds the participating channels' nodes, exactly like Replace, a folder
   * crossing the Pass Through boundary or an Inherit Height record changing its effective mode.
   * Inside one tier the mode is a value, synced in place. */
  const bool shape_changed = bke::paint_layers::paint_layer_blend_shape(*layer) != shape_before;
  const bool dynamic_changed =
      bke::paint_layers::paint_layer_blend_dynamic_mask(ma, *layer) != mask_before;
  /* An Inherit Height record follows this row's blend, so the edit can move its effective mode
   * between the ordinary Mix path and the delta-space chain: structure, not a value. */
  const bool height_changed =
      height_builds && BKE_paint_layers_channel_height_blend_effective(
                           *layer, PAINT_MATERIAL_CHANNEL_HEIGHT) != height_blend_before;
  if (shape_changed || dynamic_changed || height_changed) {
    BKE_paint_layers_tag_edited(ma);
  }
  else {
    paint_layers_tag_blend_edited(ma);
  }
  return true;
}

/**
 * Let go of the material \a layer reads: the reference and its user count. What named something
 * inside it (the scope, the row marker, the canvas, the bake) is the caller's to clear -- it
 * differs between a Fill flip and a switch to another material, and only the reference itself is
 * common.
 */
static void paint_layer_material_unlink(MaterialPaintLayer &layer)
{
  if (layer.material != nullptr) {
    id_us_min(&layer.material->id);
    layer.material = nullptr;
  }
}

bool BKE_paint_layers_set_source(Material &ma,
                                 MaterialPaintLayer *layer,
                                 const eMaterialPaintLayerSource source)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_in_stack(ma, layer)) {
    return false;
  }
  if (!ELEM(source,
            MA_PAINT_LAYER_SOURCE_IMAGE,
            MA_PAINT_LAYER_SOURCE_CONSTANT,
            MA_PAINT_LAYER_SOURCE_GENERATOR))
  {
    return false;
  }
  /* Turning a folder into a layer would orphan what it holds, and ungrouping is the one way out. A
   * Material or Mesh Map row has no map to turn into a colour or back: it is added as one, and
   * removed. */
  if (BKE_paint_layers_is_folder(*layer) ||
      ELEM(layer->source,
           MA_PAINT_LAYER_SOURCE_MATERIAL,
           MA_PAINT_LAYER_SOURCE_ANCHOR_POINT,
           MA_PAINT_LAYER_SOURCE_MESH_MAP))
  {
    return false;
  }
  /* The base mask never becomes a generator: it is the Multiply item of the row's own mask, built
   * from its record without a generator's branch, so a kind there would lay in the CPU composite
   * alone. Leaving a generator the file carries is not refused: that switch is the fix-back. */
  if (source == MA_PAINT_LAYER_SOURCE_GENERATOR &&
      (layer->flag & MA_PAINT_LAYER_MASK_BASE) != 0)
  {
    return false;
  }
  if (layer->source == source) {
    return true;
  }
  /* A row that reads a definition tree cannot carry it into a source the node-group kinds do not
   * name: the assignment setter refuses a row that is no longer a kind, so the tree's user would
   * be one nothing ever releases and the definition would stay in the file as if still read. */
  paint_layer_kind_tree_clear(*layer);
  /* The cache describes the old source: a row switched to a generator (or away from one) must not
   * keep showing it. */
  if (layer->bake != nullptr) {
    BKE_paint_layers_bake_clear(ma, *layer);
  }
  if (source == MA_PAINT_LAYER_SOURCE_GENERATOR) {
    /* A generator owns no maps: let them go and keep the records, which decide the channels it
     * takes part in. The payload is made once and kept if the row is switched back. Its masks and
     * corrections keep their own maps. */
    paint_layer_channel_maps_release(*layer);
    layer->source = MA_PAINT_LAYER_SOURCE_GENERATOR;
    /* The one generator this build registers takes every row switched to the category; a second
     * generator adds its own conversion, which is why the subtype is not inferred. */
    layer->kind_subtype = MA_PAINT_LAYER_GENERATOR_GRADIENT;
    BKE_paint_layers_gradient_ensure(*layer);
    if (paint_layer_channel_find(*layer, PAINT_MATERIAL_CHANNEL_BASE_COLOR) == nullptr) {
      BKE_paint_layers_channel_add(ma, layer, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
    }
    BKE_paint_layers_tag_edited(ma);
    return true;
  }
  /* Leaving the generator: the records stay, but the kind subtype is a generator's member and
   * would name no kind under the new source. */
  if (BKE_paint_layers_generator_supported(*layer)) {
    layer->kind_subtype = 0;
  }
  MaterialPaintLayerChannel *base = paint_layer_channel_find(*layer,
                                                             PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  if (source == MA_PAINT_LAYER_SOURCE_CONSTANT) {
    /* A painted map is not a constant, so the maps go; the records stay, because a per-channel
     * setting is not a pixel. Base Color already lives in its record, so it survives the flip; a
     * transparent one becomes an opaque black Fill so the row lays a clean constant. The users are
     * let go first, as a removed row does, so the orphaned maps are not saved as if still used. The
     * row's mask and corrections keep their own maps. */
    paint_layer_channel_maps_release(*layer);
    if (base != nullptr && paint_layer_channel_live(base) && base->value[3] == 0.0f) {
      base->value[0] = base->value[1] = base->value[2] = 0.0f;
      base->value[3] = 1.0f;
    }
  }
  else {
    /* A Paint row lays nothing until it is painted, so the Fill's colour must not stay in the
     * record: an opaque value there would cover everything below. The record goes back to the
     * transparent state a fresh one has, and the first stroke's map starts blank. */
    if (base != nullptr && paint_layer_channel_live(base)) {
      zero_v4(base->value);
    }
  }
  layer->source = source;
  BKE_paint_layers_tag_edited(ma);
  return true;
}

bool BKE_paint_layers_fill_source_set(Material &ma,
                                      MaterialPaintLayer *layer,
                                      const bool use_material)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_in_stack(ma, layer) || BKE_paint_layers_is_folder(*layer)) {
    return false;
  }
  const eMaterialPaintLayerSource target = use_material ? MA_PAINT_LAYER_SOURCE_MATERIAL :
                                                          MA_PAINT_LAYER_SOURCE_CONSTANT;
  const eMaterialPaintLayerSource origin = use_material ? MA_PAINT_LAYER_SOURCE_CONSTANT :
                                                          MA_PAINT_LAYER_SOURCE_MATERIAL;
  if (layer->source == target) {
    return true;
  }
  if (layer->source != origin) {
    return false;
  }
  /* The cache describes the old source. */
  if (layer->bake != nullptr) {
    BKE_paint_layers_bake_clear(ma, *layer);
  }
  /* The records, their values and their maps stay as they are: a Material row only stops reading
   * them while the material is the source, so switching back restores what was there. They are
   * reported by the ID walk for any source, so their maps stay owned. */
  layer->source = target;
  /* The reference is kept too, along with the scope, the marker, the canvas settings and the
   * update policy it goes with: the Maps | Material flip is a view over one row, and switching
   * back brings the material back as it was named. The ID walk reports the pointer of any row, so
   * a Fill holding one stays remap-safe, and the cycle test follows any row that holds a material
   * (see #paint_layers_list_reads_material), so a dependency the held pointer creates is one the
   * test sees. */
  if (!use_material && paint_layer_channel_find(*layer, PAINT_MATERIAL_CHANNEL_BASE_COLOR) ==
                           nullptr)
  {
    /* A row that was added as a Material row has no records: a Fill needs the Base Color one to
     * have something to lay, as a Paint row switched to a Fill gets an opaque black one. */
    BKE_paint_layers_channel_add(ma, layer, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
    if (MaterialPaintLayerChannel *base = paint_layer_channel_find(
            *layer, PAINT_MATERIAL_CHANNEL_BASE_COLOR))
    {
      base->value[0] = base->value[1] = base->value[2] = 0.0f;
      base->value[3] = 1.0f;
    }
  }
  BKE_paint_layers_tag_edited(ma);
  return true;
}

bool BKE_paint_layers_source_set(Material &ma,
                                 MaterialPaintLayer *layer,
                                 const eMaterialPaintLayerSource source)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (layer == nullptr) {
    return false;
  }
  /* The Fill <-> Material flip is the one pair #BKE_paint_layers_set_source refuses: it carries the
   * material reference, the scope, the marker, the canvas and the Base Color record, and only
   * #BKE_paint_layers_fill_source_set knows how to move them. Both RNA properties come through
   * here, so the conversion and its refusals live in one place; a new source adds its transitions
   * to one of the two functions, not to a third copy. */
  if (ELEM(source, MA_PAINT_LAYER_SOURCE_MATERIAL, MA_PAINT_LAYER_SOURCE_CONSTANT) &&
      ELEM(layer->source, MA_PAINT_LAYER_SOURCE_MATERIAL, MA_PAINT_LAYER_SOURCE_CONSTANT))
  {
    return BKE_paint_layers_fill_source_set(ma, layer, source == MA_PAINT_LAYER_SOURCE_MATERIAL);
  }
  return BKE_paint_layers_set_source(ma, layer, source);
}

int BKE_paint_layers_mesh_map_type_get(const MaterialPaintLayer &layer)
{
  return (layer.source == MA_PAINT_LAYER_SOURCE_MESH_MAP) ? layer.mesh_map_type : -1;
}

bool BKE_paint_layers_mesh_map_type_set(Material &ma,
                                        MaterialPaintLayer *layer,
                                        const int8_t type)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (layer == nullptr || !paint_layer_owned(ma, layer) ||
      layer->source != MA_PAINT_LAYER_SOURCE_MESH_MAP || type < 0 || type >= MA_MESH_MAP_TYPE_NUM)
  {
    return false;
  }
  if (layer->mesh_map_type == type) {
    return true;
  }
  layer->mesh_map_type = type;
  BKE_paint_layers_tag_edited(ma);
  return true;
}

/**
 * Whether a Material row of \a list or of what it holds reads \a target, through any depth.
 * \a visited keeps the walk finite and linear when the descriptions are not the acyclic graph the
 * edit paths keep them in (an ID remap, such as merging materials, can bypass those checks).
 *
 * Any row that holds a material counts, not only a Material row: a Fill keeping its reference
 * across the Maps | Material flip holds one it does not read, and the ID walk reports that
 * pointer, so the dependency -- and with it a cycle it could close -- is real while it is held.
 */
static bool paint_layers_list_reads_material(const ListBaseT<MaterialPaintLayer> &list,
                                             const Material &target,
                                             Set<const Material *> &visited)
{
  for (const MaterialPaintLayer &layer : list) {
    if (layer.material != nullptr) {
      if (layer.material == &target) {
        return true;
      }
      if (visited.add(layer.material) &&
          paint_layers_list_reads_material(layer.material->paint_layers, target, visited))
      {
        return true;
      }
    }
    if (paint_layers_list_reads_material(layer.children, target, visited) ||
        paint_layers_list_reads_material(layer.effects, target, visited) ||
        paint_layers_list_reads_material(layer.mask_stack, target, visited))
    {
      return true;
    }
  }
  return false;
}

bool BKE_paint_layers_material_depends_on(const Material &from, const Material &target)
{
  /* The descriptions only; the pair check in #BKE_paint_layers_set_material keeps them acyclic. */
  Set<const Material *> visited;
  visited.add(&from);
  return &from == &target || paint_layers_list_reads_material(from.paint_layers, target, visited);
}

PaintLayerMaterialSourceIssue BKE_paint_layers_material_source_issue(const Material &target,
                                                                     const Material &source)
{
  /* Tested apart from the walk: the walk folds "itself" into "reads", and a UI that explains the
   * refusal is worth the two words being different. */
  if (&source == &target) {
    return PaintLayerMaterialSourceIssue::Self;
  }
  if (BKE_paint_layers_material_depends_on(source, target)) {
    return PaintLayerMaterialSourceIssue::Cycle;
  }
  return PaintLayerMaterialSourceIssue::None;
}

PaintLayerImageMapIssue BKE_paint_layers_row_image_map_issue(const MaterialPaintLayer &row)
{
  const bool is_fill = ELEM(row.role, MA_PAINT_LAYER_ROLE_LAYER, MA_PAINT_LAYER_ROLE_EFFECT) &&
                       paint_layer_kind_has_flag(row, PAINT_LAYER_KIND_FLAT_VALUE);
  if (is_fill) {
    return PaintLayerImageMapIssue::None;
  }
  if (row.role == MA_PAINT_LAYER_ROLE_LAYER && row.source == MA_PAINT_LAYER_SOURCE_IMAGE) {
    return PaintLayerImageMapIssue::PaintRowOwnsMaps;
  }
  return PaintLayerImageMapIssue::TakesNoImage;
}

bool BKE_paint_layers_mask_source_channel_allowed(const int channel)
{
  return ELEM(channel,
              PAINT_MATERIAL_CHANNEL_BASE_COLOR,
              PAINT_MATERIAL_CHANNEL_METALLIC,
              PAINT_MATERIAL_CHANNEL_ROUGHNESS,
              PAINT_MATERIAL_CHANNEL_SPECULAR,
              PAINT_MATERIAL_CHANNEL_HEIGHT,
              PAINT_MATERIAL_CHANNEL_AO,
              PAINT_MATERIAL_CHANNEL_EMISSION,
              PAINT_MATERIAL_CHANNEL_EMISSION_STRENGTH,
              PAINT_MATERIAL_CHANNEL_TRANSMISSION,
              PAINT_MATERIAL_CHANNEL_SUBSURFACE,
              PAINT_MATERIAL_CHANNEL_COAT,
              PAINT_MATERIAL_CHANNEL_COAT_ROUGHNESS,
              PAINT_MATERIAL_CHANNEL_SHEEN,
              PAINT_MATERIAL_CHANNEL_SPECULAR_TINT,
              PAINT_MATERIAL_CHANNEL_ANISOTROPIC);
}

int BKE_paint_layers_mask_source_channel_get(const MaterialPaintLayer &item)
{
  if (item.role != MA_PAINT_LAYER_ROLE_MASK_ITEM || item.source != MA_PAINT_LAYER_SOURCE_MATERIAL) {
    return -1;
  }
  return paint_layer_mask_source_channel(item);
}

bool BKE_paint_layers_mask_source_channel_set(Material &ma, MaterialPaintLayer *item, const int channel)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (item == nullptr || !paint_layer_owned(ma, item) ||
      item->role != MA_PAINT_LAYER_ROLE_MASK_ITEM ||
      item->source != MA_PAINT_LAYER_SOURCE_MATERIAL ||
      !BKE_paint_layers_mask_source_channel_allowed(channel))
  {
    return false;
  }
  if (paint_layer_mask_source_channel(*item) == channel && item->mask_source_channels != 0) {
    return true;
  }
  item->mask_source_channels = uint32_t(1u << channel);
  /* The maps rendered so far are of the old channel; with none the row is due again. */
  BKE_paint_layers_bake_clear(ma, *item);
  BKE_paint_layers_tag_edited(ma);
  return true;
}

bool BKE_paint_layers_set_material(Material &ma, MaterialPaintLayer *layer, Material *source)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  /* A row of the stack, a content correction or a mask correction. */
  if (layer == nullptr || !paint_layer_in_stack_or_effect(ma, layer) ||
      layer->source != MA_PAINT_LAYER_SOURCE_MATERIAL)
  {
    return false;
  }
  if (source == nullptr ||
      BKE_paint_layers_material_source_issue(ma, *source) != PaintLayerMaterialSourceIssue::None)
  {
    return false;
  }
  if (layer->material == source) {
    return true;
  }
  paint_layer_material_unlink(*layer);
  layer->material = source;
  id_us_plus(&source->id);
  /* Another material is another stack: a marker that named a row of the old one is let go, so a
   * narrowed source starts empty rather than naming whatever the new stack happens to keep at that
   * marker (the brush's owner update does the same). */
  if (BKE_paint_layers_source_row_find(*source, layer->material_row_marker) == nullptr) {
    layer->material_row_marker = {};
  }
  BKE_paint_layers_tag_edited(ma);
  return true;
}

bool BKE_paint_layers_material_clear(Material &ma, MaterialPaintLayer *layer)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  /* A row of the stack, a content correction or a mask correction: the slot the ID browser
   * assigns exists on each of them. */
  if (layer == nullptr || !paint_layer_in_stack_or_effect(ma, layer) ||
      layer->source != MA_PAINT_LAYER_SOURCE_MATERIAL)
  {
    return false;
  }
  if (layer->material == nullptr && BLI_uuid_is_nil(layer->material_row_marker)) {
    return true;
  }
  paint_layer_material_unlink(*layer);
  /* The maps are the old source's render and nothing reads them any more: the slot being empty is
   * the legal "no source chosen" state, and holding another material's pixels until the next bake
   * clear is neither useful nor expected. The status is computed, not stored, and reports OK for an
   * empty slot (#BKE_paint_layers_material_source_status). */
  BKE_paint_layers_bake_clear(ma, *layer);
  /* A marker names a row of the material it was picked from: kept past the material, it would name
   * whatever another stack happens to keep at it -- the same let-go a new material does in
   * #BKE_paint_layers_set_material. */
  layer->material_row_marker = {};
  BKE_paint_layers_tag_edited(ma);
  return true;
}

bool BKE_paint_layers_material_source_can_make_local(const Material &ma,
                                                     const MaterialPaintLayer *layer)
{
  /* A Material row, or a correction that reads a material: the user may want to tune the source
   * of either, and a correction hangs on a row rather than being one of the stack. */
  if (!paint_layer_owned(ma, layer) || layer->source != MA_PAINT_LAYER_SOURCE_MATERIAL) {
    return false;
  }
  /* A linked or overridden stack is not the user's to edit; localizing a source under it would
   * also leave a linked ID reading a local one. */
  if (!ID_IS_EDITABLE(&ma.id) || ID_IS_OVERRIDE_LIBRARY(&ma.id)) {
    return false;
  }
  const Material *source = layer->material;
  /* Only a directly linked source, the same rule the Outliner's Localize uses. */
  return source != nullptr && ID_IS_LINKED(&source->id) && (source->id.tag & ID_TAG_EXTERN) != 0;
}

Material *BKE_paint_layers_material_source_make_local(Main &bmain,
                                                      Material &ma,
                                                      MaterialPaintLayer *layer)
{
  if (!BKE_paint_layers_material_source_can_make_local(ma, layer)) {
    return nullptr;
  }
  ID &linked_id = layer->material->id;
  if (!BKE_lib_id_make_local(&bmain, &linked_id, LIB_ID_MAKELOCAL_ASSET_DATA_CLEAR)) {
    return nullptr;
  }
  /* A copy leaves its `newid` on the linked original; the remap is done, so drop it like the
   * Outliner's Localize does. */
  BKE_id_newptr_and_tag_clear(&linked_id);
  /* Localizing either strips the library from the ID in place or copies it and remaps every user,
   * including this row. Reading the row back is what tells which of the two happened. */
  Material *local = layer->material;
  if (local == nullptr || ID_IS_LINKED(&local->id)) {
    return nullptr;
  }
  /* The generated tree may still name the linked ID, and the bake hash covers the source. */
  BKE_paint_layers_tag_edited(ma);
  return local;
}

bool BKE_paint_layers_material_source_ensure_local(Main &bmain,
                                                   Material &ma,
                                                   MaterialPaintLayer *layer,
                                                   ReportList *reports)
{
  if (!BKE_paint_layers_material_source_can_make_local(ma, layer)) {
    return true;
  }
  if (BKE_paint_layers_material_source_make_local(bmain, ma, layer) != nullptr) {
    return true;
  }
  BKE_report(reports,
             RPT_WARNING,
             "The linked source material could not be made local; its preview stays unavailable");
  return false;
}

void BKE_paint_layers_base_color_get(const MaterialPaintLayer &layer, float r_color[4])
{
  const MaterialPaintLayerChannel *record = paint_layer_channel_find(
      layer, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  if (record != nullptr) {
    copy_v4_v4(r_color, record->value);
    return;
  }
  zero_v4(r_color);
}

bool BKE_paint_layers_base_color_active(const MaterialPaintLayer &layer)
{
  return paint_layer_channel_live(
      paint_layer_channel_find(layer, PAINT_MATERIAL_CHANNEL_BASE_COLOR));
}

bool BKE_paint_layers_set_fill_color(Material &ma, MaterialPaintLayer *layer, const float color[4])
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  /* A Fill correction hangs on a row rather than being one, and its colour lives in the same
   * record. */
  if (!paint_layer_in_stack_or_effect(ma, layer)) {
    return false;
  }
  /* A Fill's colour lives in its Base-Color record like every other channel; the record is created
   * on demand so a script cannot write into a field nothing reads. */
  if (paint_layer_channel_find(*layer, PAINT_MATERIAL_CHANNEL_BASE_COLOR) == nullptr) {
    if (BKE_paint_layers_channel_add(ma, layer, PAINT_MATERIAL_CHANNEL_BASE_COLOR) == nullptr) {
      return false;
    }
  }
  return BKE_paint_layers_channel_set_value(
      ma, layer, PAINT_MATERIAL_CHANNEL_BASE_COLOR, color);
}

/**
 * Report the adjustments of \a list that sit in an isolating folder: its accumulation is
 * pre-multiplied and partly covered, which a filter of the colour cannot read, so the generator and
 * the CPU composite both leave the row out.
 */
static void paint_layers_isolated_adjustments_report(const ListBaseT<MaterialPaintLayer> &list,
                                                     const bool isolating,
                                                     Vector<PaintLayersIssue> &r_issues)
{
  for (const MaterialPaintLayer &row : list) {
    if (isolating && paint_layer_row_is_adjustment(row)) {
      PaintLayersIssue issue;
      issue.layer = row.marker;
      issue.code = PaintLayersIssueCode::KindNotAllowed;
      issue.text = TIP_("An adjustment needs a Pass Through folder or the top of the stack");
      r_issues.append(issue);
    }
    if (BKE_paint_layers_is_folder(row)) {
      paint_layers_isolated_adjustments_report(
          row.children, isolating || !BKE_paint_layers_folder_is_pass_through(row), r_issues);
    }
  }
}

void BKE_paint_layers_issues_get(const Material &ma, Vector<PaintLayersIssue> &r_issues)
{
  paint_layers_isolated_adjustments_report(ma.paint_layers, false, r_issues);
  const bool normal_in_set = !paint_layer_channel_filtered(ma, PAINT_MATERIAL_CHANNEL_NORMAL);
  BKE_paint_layers_foreach(
      ma, [&](const MaterialPaintLayer &layer, const MaterialPaintLayer * /*parent*/) -> bool {
        const auto check_kind = [&](const MaterialPaintLayer &row, const bool is_owned) {
          if (paint_layer_kind_role_allowed(row)) {
            return;
          }
          PaintLayersIssue issue;
          issue.layer = layer.marker;
          if (is_owned) {
            issue.correction = row.marker;
          }
          issue.code = PaintLayersIssueCode::KindNotAllowed;
          issue.text = TIP_("This row's kind is unknown or not allowed in its role; it is ignored");
          r_issues.append(issue);
        };
        check_kind(layer, false);
        for (const MaterialPaintLayer &effect : layer.effects) {
          check_kind(effect, true);
        }
        for (const MaterialPaintLayer &item : layer.mask_stack) {
          check_kind(item, true);
        }
        /* A reader whose point is gone or built later takes part nowhere; say why instead of
         * letting the row disappear silently. */
        const auto check_anchor_point = [&](const MaterialPaintLayer &row, const bool is_owned) {
          if (!paint_layer_kind_reads_anchor_point(row)) {
            return;
          }
          const PaintLayerAnchorPointRef ref = paint_layer_anchor_point_resolve(ma, row);
          const auto add_issue = [&](const PaintLayerAnchorPointIssue reason) {
            PaintLayersIssue issue;
            issue.layer = layer.marker;
            if (is_owned) {
              issue.correction = row.marker;
            }
            issue.code = PaintLayersIssueCode::AnchorPointInvalid;
            issue.text = paint_layer_anchor_point_issue_text(reason);
            r_issues.append(issue);
          };
          if (ref.issue != PaintLayerAnchorPointIssue::None) {
            add_issue(ref.issue);
            return;
          }
          /* A slice that depends on a tiled mask map is supported: it is rendered per UDIM tile
           * and baked per tile, like the row bakes are. */
          const int mode = BKE_paint_layers_bake_mode_get(row);
          if (mode == MA_PAINT_LAYER_BAKE_ALWAYS &&
              paint_layer_anchor_point_slice_has_object_mask(ma, row))
          {
            /* Always has no live path to fall back to; say why the reader lays nothing. */
            add_issue(PaintLayerAnchorPointIssue::ObjectMaskInSlice);
            return;
          }
          if (mode == MA_PAINT_LAYER_BAKE_NEVER) {
            int points = 0;
            int readers = 0;
            paint_layer_anchor_point_counts(ma, points, readers);
            if (points > PAINT_LAYER_ANCHOR_POINT_LIMIT ||
                readers > PAINT_LAYER_ANCHOR_POINT_LIMIT ||
                paint_layer_anchor_point_chain_depth(ma, row) >
                    PAINT_LAYER_ANCHOR_POINT_DEPTH_MAX)
            {
              add_issue(PaintLayerAnchorPointIssue::LimitExceeded);
            }
          }
        };
        check_anchor_point(layer, false);
        for (const MaterialPaintLayer &effect : layer.effects) {
          check_anchor_point(effect, true);
        }
        for (const MaterialPaintLayer &item : layer.mask_stack) {
          check_anchor_point(item, true);
        }
        /* An enabled map-coverage item with no map takes part and matches nothing; say so, or the
         * whole mask seems to vanish for no reason. */
        for (const MaterialPaintLayer &item : layer.mask_stack) {
          if (!paint_layer_kind_is_map_coverage(item) ||
              (item.flag & MA_PAINT_LAYER_ENABLED) == 0 || paint_layer_map_coverage_has_map(item))
          {
            continue;
          }
          PaintLayersIssue issue;
          issue.layer = layer.marker;
          issue.correction = item.marker;
          issue.channel = PAINT_MATERIAL_CHANNEL_BASE_COLOR;
          issue.code = PaintLayersIssueCode::MapCoverageMissingMap;
          issue.text = TIP_("This mask item has no map; it matches nothing");
          r_issues.append(issue);
        }

        const bool folder = BKE_paint_layers_is_folder(layer);
        if (folder) {
          for (const int i : IndexRange(layer.channels_num)) {
            if (layer.channels[i].image == nullptr) {
              continue;
            }
            PaintLayersIssue issue;
            issue.layer = layer.marker;
            issue.channel = layer.channels[i].channel;
            issue.code = PaintLayersIssueCode::FolderHasMaps;
            issue.text = TIP_("A folder takes part through its layers; its own map is ignored");
            r_issues.append(issue);
          }
        }
        else if (!BLI_listbase_is_empty(&layer.children)) {
          PaintLayersIssue issue;
          issue.layer = layer.marker;
          issue.code = PaintLayersIssueCode::NonFolderHasChildren;
          issue.text = TIP_("Only a folder holds other layers; this row's nested rows are ignored");
          r_issues.append(issue);
        }
        /* A Fill's colour lives in its Base Color record. With Base Color outside the set that
         * record takes part nowhere, so an enabled Fill would silently lay nothing. */
        if (paint_layer_channel_filtered(ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR)) {
          if (layer.source == MA_PAINT_LAYER_SOURCE_CONSTANT &&
              layer.role == MA_PAINT_LAYER_ROLE_LAYER &&
              (layer.flag & MA_PAINT_LAYER_ENABLED) != 0)
          {
            PaintLayersIssue issue;
            issue.layer = layer.marker;
            issue.channel = PAINT_MATERIAL_CHANNEL_BASE_COLOR;
            issue.code = PaintLayersIssueCode::FillWithoutBaseColor;
            issue.text = TIP_("This Fill's colour has no channel: Base Color is not in the set");
            r_issues.append(issue);
          }
          for (const MaterialPaintLayer &effect : layer.effects) {
            if (effect.source != MA_PAINT_LAYER_SOURCE_CONSTANT ||
                (effect.flag & MA_PAINT_LAYER_ENABLED) == 0)
            {
              continue;
            }
            PaintLayersIssue issue;
            issue.layer = layer.marker;
            issue.correction = effect.marker;
            issue.channel = PAINT_MATERIAL_CHANNEL_BASE_COLOR;
            issue.code = PaintLayersIssueCode::FillWithoutBaseColor;
            issue.text = TIP_(
                "This Fill correction's colour has no channel: Base Color is not in the set");
            r_issues.append(issue);
          }
        }
        /* A Fill correction that was given the Normal channel and holds no map in it: a flat value
         * is not a tangent normal, so it lays nothing there. One that was never given Normal says
         * nothing, as it does not claim to lay in it. */
        if (!normal_in_set) {
          return true;
        }
        for (const MaterialPaintLayer &effect : layer.effects) {
          if (effect.source != MA_PAINT_LAYER_SOURCE_CONSTANT ||
              (effect.flag & MA_PAINT_LAYER_ENABLED) == 0)
          {
            continue;
          }
          const MaterialPaintLayerChannel *normal = paint_layer_channel_find(
              effect, PAINT_MATERIAL_CHANNEL_NORMAL);
          if (!paint_layer_channel_live(normal) || normal->image != nullptr) {
            continue;
          }
          PaintLayersIssue issue;
          issue.layer = layer.marker;
          issue.correction = effect.marker;
          issue.channel = PAINT_MATERIAL_CHANNEL_NORMAL;
          issue.code = PaintLayersIssueCode::FillCorrectionOnNormal;
          issue.text = TIP_("A Fill correction has no effect on the Normal channel");
          r_issues.append(issue);
        }
        return true;
      });
}

float BKE_paint_layers_effective_opacity(const MaterialPaintLayer &layer)
{
  if ((layer.flag & MA_PAINT_LAYER_ENABLED) == 0) {
    return 0.0f;
  }
  return layer.opacity;
}

float BKE_paint_layers_channel_opacity_effective(const MaterialPaintLayer &layer, const int channel)
{
  const float row_opacity = BKE_paint_layers_effective_opacity(layer);
  if (channel < 0 || channel >= PAINT_MATERIAL_CHANNEL_NUM) {
    return row_opacity;
  }
  return row_opacity * layer.channel_settings[channel].opacity;
}

bool BKE_paint_layers_is_locked(const MaterialPaintLayer &layer)
{
  return (layer.flag & MA_PAINT_LAYER_LOCKED) != 0;
}

bool BKE_paint_layers_set_locked(Material &ma, MaterialPaintLayer *layer, const bool locked)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (!paint_layer_owned(ma, layer)) {
    return false;
  }
  if (BKE_paint_layers_is_locked(*layer) == locked) {
    return true;
  }
  SET_FLAG_FROM_TEST(layer->flag, locked, MA_PAINT_LAYER_LOCKED);
  /* The lock changes no pixel and no topology, and the bake hash leaves it out: no rebuild, no
   * re-bake and no value sync, only the answer the paint target gives on the next resolve. The
   * target reads the original material, so the shading is not tagged either: that would make the
   * viewport rebuild a shader that did not change. */
  DEG_id_tag_update(&ma.id, ID_RECALC_PARAMETERS);
  return true;
}

/**
 * The first row along \a row's chain -- the row itself, the stack row a mask item or correction
 * hangs on, one of its parent folders -- whose state \a holds, together with where it sits. The
 * one walk #BKE_paint_layers_lock_blocker and #BKE_paint_layers_hidden_blocker answer from, so the
 * "who blocks" decision exists once and its reports only name it.
 *
 * The parent walk repeats the linear stack walk once per level, so asking for both the lock and the
 * hidden blocker costs two walks. They stay separate: returning both from one walk would need a
 * second BKE entry for the resolve, which lives in another translation unit, and the resolve
 * already skips the hidden walk whenever a row is locked. The chain is shallow enough that this
 * keeps the decision in one readable place.
 */
static const MaterialPaintLayer *paint_layers_chain_blocker(
    const Material &ma,
    const MaterialPaintLayer &row,
    FunctionRef<bool(const MaterialPaintLayer &)> holds,
    PaintLayersBlockerPlace *r_reason)
{
  const auto answer = [&](const MaterialPaintLayer *blocker,
                          const PaintLayersBlockerPlace reason) -> const MaterialPaintLayer * {
    if (blocker != nullptr && r_reason != nullptr) {
      *r_reason = reason;
    }
    return blocker;
  };

  if (holds(row)) {
    return answer(&row, PaintLayersBlockerPlace::Self);
  }
  /* A row of the stack is its own owner; a mask item or correction is held by the row it hangs
   * on. */
  const MaterialPaintLayer *owner = paint_layers_content_owner_read(ma, row);
  if (owner == nullptr) {
    owner = &row;
  }
  if (owner != &row && holds(*owner)) {
    return answer(owner, PaintLayersBlockerPlace::Owner);
  }
  /* A blocker over the owner takes everything it holds down with it, the same way the composite
   * and the generator read the chain. */
  for (const MaterialPaintLayer *parent = paint_layers_parent_read(ma, *owner); parent != nullptr;
       parent = paint_layers_parent_read(ma, *parent))
  {
    if (holds(*parent)) {
      return answer(parent, PaintLayersBlockerPlace::Folder);
    }
  }
  return nullptr;
}

const MaterialPaintLayer *BKE_paint_layers_lock_blocker(const Material &ma,
                                                        const MaterialPaintLayer &row,
                                                        PaintLayersBlockerPlace *r_reason)
{
  return paint_layers_chain_blocker(
      ma, row, [](const MaterialPaintLayer &layer) { return BKE_paint_layers_is_locked(layer); },
      r_reason);
}

const MaterialPaintLayer *BKE_paint_layers_hidden_blocker(const Material &ma,
                                                          const MaterialPaintLayer &row,
                                                          PaintLayersBlockerPlace *r_reason)
{
  return paint_layers_chain_blocker(
      ma,
      row,
      [](const MaterialPaintLayer &layer) { return (layer.flag & MA_PAINT_LAYER_ENABLED) == 0; },
      r_reason);
}

int BKE_paint_layers_channel_blend_effective(const MaterialPaintLayer &layer, const int channel)
{
  if (channel < 0 || channel >= PAINT_MATERIAL_CHANNEL_NUM) {
    return layer.blend;
  }
  const int blend = layer.channel_settings[channel].blend;
  return (blend < 0) ? layer.blend : blend;
}

bool BKE_paint_layers_normal_replace(const MaterialPaintLayer &layer)
{
  return layer.channel_settings[PAINT_MATERIAL_CHANNEL_NORMAL].blend ==
         MA_PAINT_LAYER_BLEND_NORMAL_REPLACE;
}

void BKE_paint_layers_channel_bottom_color(const eMaterialPaintChannel channel, float r_color[4])
{
  zero_v4(r_color);
  r_color[3] = 1.0f;
  switch (channel) {
    case PAINT_MATERIAL_CHANNEL_ROUGHNESS:
    case PAINT_MATERIAL_CHANNEL_SPECULAR:
      /* A neutral mid value, so a partially covered scalar row fades towards the Principled
       * default rather than towards zero. */
      r_color[0] = r_color[1] = r_color[2] = 0.5f;
      break;
    case PAINT_MATERIAL_CHANNEL_COAT_ROUGHNESS:
      /* The same rule as Roughness — fade to the socket's own default, which the coat starts at
       * 0.03 rather than at a half. */
      r_color[0] = r_color[1] = r_color[2] = 0.03f;
      break;
    case PAINT_MATERIAL_CHANNEL_HEIGHT:
      /* The stored neutral that encodes relief 0, never a literal: an empty texel and a flat
       * relief must agree. */
      r_color[0] = r_color[1] = r_color[2] = PAINT_HEIGHT_NEUTRAL;
      break;
    case PAINT_MATERIAL_CHANNEL_NORMAL:
      /* Flat tangent-space: straight out of the surface. */
      r_color[0] = 0.5f;
      r_color[1] = 0.5f;
      r_color[2] = 1.0f;
      break;
    case PAINT_MATERIAL_CHANNEL_ALPHA:
    case PAINT_MATERIAL_CHANNEL_AO:
      r_color[0] = r_color[1] = r_color[2] = 1.0f;
      break;
    case PAINT_MATERIAL_CHANNEL_SPECULAR_TINT:
      /* A white tint is the socket's own default, and the neutral of a multiply-like read. */
      r_color[0] = r_color[1] = r_color[2] = 1.0f;
      break;
    case PAINT_MATERIAL_CHANNEL_BASE_COLOR:
      /* The bottom is a map value: an export or a bake keeps it opaque, so an uncovered texel is
       * the neutral black a row fades towards. The display paths start the fourth component at
       * nothing covered instead (see #BKE_paint_layers_channel_display_bottom_color). */
      break;
    case PAINT_MATERIAL_CHANNEL_METALLIC:
    case PAINT_MATERIAL_CHANNEL_CUSTOM:
    case PAINT_MATERIAL_CHANNEL_EMISSION:
    case PAINT_MATERIAL_CHANNEL_EMISSION_STRENGTH:
    case PAINT_MATERIAL_CHANNEL_TRANSMISSION:
    case PAINT_MATERIAL_CHANNEL_SUBSURFACE:
    case PAINT_MATERIAL_CHANNEL_COAT:
    case PAINT_MATERIAL_CHANNEL_SHEEN:
    case PAINT_MATERIAL_CHANNEL_ANISOTROPIC:
      break;
  }
}

void BKE_paint_layers_channel_display_bottom_color(const eMaterialPaintChannel channel,
                                                   float r_color[4])
{
  BKE_paint_layers_channel_bottom_color(channel, r_color);
  /* The display's fourth component is the channel's coverage, not the bottom colour's alpha: the
   * stack has laid nothing until a row covers a texel. Normal tracks no content alpha but publishes
   * a blend-independent coverage, which the display composites accumulate in that component too. */
  if (BKE_paint_material_channel_tracks_content_alpha(channel) ||
      BKE_paint_material_channel_tracks_coverage(channel))
  {
    r_color[3] = 0.0f;
  }
}

/**
 * Append every image that a layered material holds in a slot of dependency \a kind to \a r_images,
 * once each. Shared by the map collection and the bake-cache collection, which differ only in the
 * dependency they select.
 */
static void paint_layers_slot_images_collect(const Main &bmain,
                                             const PaintLayerDependencyKind kind,
                                             Vector<Image *> &r_images)
{
  Set<Image *> seen;
  const auto add_channels = [&](const MaterialPaintLayer &row) {
    paint_layer_dependencies(row, [&](const PaintLayerDependency &dep) {
      if (dep.kind != kind || *dep.slot == nullptr) {
        return;
      }
      Image *image = id_cast<Image *>(*dep.slot);
      if (seen.add(image)) {
        r_images.append(image);
      }
    });
  };
  for (const Material &ma : bmain.materials) {
    /* The source-graph cache is deliberately left out: its pixels are re-made from the graph in
     * seconds, and packing a 2K float map set would cost save time and file size for a snapshot.
     * A load therefore finds the images unpacked and
     * #BKE_paint_layers_source_cache_validate_all hands them back for a re-bake. */
    if (!BKE_paint_layers_is_layered(ma)) {
      continue;
    }
    BKE_paint_layers_foreach(
        ma, [&](const MaterialPaintLayer &layer, const MaterialPaintLayer * /*parent*/) -> bool {
          add_channels(layer);
          for (const MaterialPaintLayer &effect : layer.effects) {
            add_channels(effect);
          }
          for (const MaterialPaintLayer &item : layer.mask_stack) {
            add_channels(item);
          }
          return true;
        });
  }
}

void BKE_paint_layers_maps_collect(const Main &bmain, Vector<Image *> &r_images)
{
  paint_layers_slot_images_collect(bmain, PaintLayerDependencyKind::ImageMap, r_images);
}

void BKE_paint_layers_stack_tiles_collect(const Material &ma, Vector<int> &r_tiles)
{
  Set<Image *> seen;
  const auto add_channels = [&](const MaterialPaintLayer &row) {
    paint_layer_dependencies(row, [&](const PaintLayerDependency &dep) {
      if (dep.kind != PaintLayerDependencyKind::ImageMap || *dep.slot == nullptr) {
        return;
      }
      Image *image = id_cast<Image *>(*dep.slot);
      if (!seen.add(image)) {
        return;
      }
      /* The stack covers the union of its maps' tiles, with the base tile standing in for a map
       * that is not tiled at all -- the same walk the mask merge and the corrections bake make. */
      if (image->source == IMA_SRC_TILED) {
        for (const ImageTile &tile : image->tiles) {
          if (!r_tiles.contains(tile.tile_number)) {
            r_tiles.append(tile.tile_number);
          }
        }
      }
      else if (!r_tiles.contains(PAINT_TILE_NUMBER_BASE)) {
        r_tiles.append(PAINT_TILE_NUMBER_BASE);
      }
    });
  };
  BKE_paint_layers_foreach(
      ma, [&](const MaterialPaintLayer &layer, const MaterialPaintLayer * /*parent*/) -> bool {
        add_channels(layer);
        for (const MaterialPaintLayer &effect : layer.effects) {
          add_channels(effect);
        }
        for (const MaterialPaintLayer &item : layer.mask_stack) {
          add_channels(item);
        }
        return true;
      });
  if (r_tiles.is_empty()) {
    r_tiles.append(PAINT_TILE_NUMBER_BASE);
  }
  std::sort(r_tiles.begin(), r_tiles.end());
}

void BKE_paint_layers_bake_cache_maps_collect(const Main &bmain, Vector<Image *> &r_images)
{
  paint_layers_slot_images_collect(bmain, PaintLayerDependencyKind::BakeCache, r_images);
  /* A Text Decal's coverage is a cache too: the text is rasterized again after a load. */
  paint_layers_slot_images_collect(bmain, PaintLayerDependencyKind::TextDecalCoverage, r_images);
}

void BKE_paint_layers_internal_images_collect(const Main &bmain, Set<const Image *> &r_images)
{
  /* What the file write owns the pixels of: a map it embeds (#BKE_paint_layers_pack_maps packs
   * every editable one, generated or an assigned file), and a cache the planner rebuilds on load.
   * A linked library's map is not editable, so it stays out and keeps the usual save prompt. */
  Vector<Image *> maps;
  BKE_paint_layers_maps_collect(bmain, maps);
  for (const Image *image : maps) {
    if (ID_IS_EDITABLE(&image->id)) {
      r_images.add(image);
    }
  }
  Vector<Image *> bake_caches;
  BKE_paint_layers_bake_cache_maps_collect(bmain, bake_caches);
  for (const Image *image : bake_caches) {
    r_images.add(image);
  }
  /* A frozen snapshot's channel images are not held in a row slot, so the two walks above cannot
   * see them. They are the only copy of the frozen output -- unlike a bake cache, nothing rebuilds
   * them on load -- so the file has to own their pixels. */
  for (const Material &ma : bmain.materials) {
    if (!BKE_paint_layers_is_layered(ma)) {
      continue;
    }
    Vector<Image *> frozen_images;
    BKE_paint_layers_frozen_images_collect(ma, frozen_images);
    for (const Image *image : frozen_images) {
      if (ID_IS_EDITABLE(&image->id)) {
        r_images.add(image);
      }
    }
  }
}

int BKE_paint_layers_pack_maps(const Main &bmain, const bool for_autosave, ReportList *reports)
{
  Vector<Image *> images;
  BKE_paint_layers_maps_collect(bmain, images);

  /* Frozen channel images are owned by the snapshot rather than by a row slot, so the map walk
   * cannot reach them. They have no rebuild-on-load path: if they are not packed, the file opens
   * frozen and samples empty maps. Remember which of the collected images are frozen so the pack
   * below can embed one even when it is generated and has never been painted. */
  Set<Image *> frozen_images;
  for (const Material &ma : bmain.materials) {
    if (!BKE_paint_layers_is_layered(ma)) {
      continue;
    }
    Vector<Image *> snapshot_images;
    BKE_paint_layers_frozen_images_collect(ma, snapshot_images);
    for (Image *image : snapshot_images) {
      frozen_images.add(image);
      if (!images.contains(image)) {
        images.append(image);
      }
    }
  }

  int packed_num = 0;
  /* One save can walk through both collectors: a frozen image must not be packed twice. */
  Set<Image *> seen;
  for (Image *image : images) {
    if (!seen.add(image)) {
      continue;
    }
    if (!ID_IS_EDITABLE(&image->id)) {
      continue;
    }
    const bool generated = image->source == IMA_SRC_GENERATED;
    const bool frozen = frozen_images.contains(image);
    if (for_autosave) {
      if (frozen) {
        /* The autosave flush already wrote a frozen image that is embedded and unchanged; what is
         * left is one that has never been written into an autosave, or one changed since. */
        if (image->autosave_packedfiles.first != nullptr && !BKE_image_is_dirty(image)) {
          continue;
        }
      }
      else if (!generated || image->autosave_packedfiles.first != nullptr) {
        /* The image editor's own flush already wrote the modified ones; what is left is a generated
         * map nothing has touched since it was made, which the file would still reopen empty. */
        continue;
      }
    }
    else if (frozen) {
      /* The snapshot is authoritative and has no other copy, so embed it even when it is not dirty.
       * Skip it once its pixels are already in the file unchanged, so repeated saves do not encode
       * the same megabytes again. */
      if (BKE_image_has_packedfile(image) && !BKE_image_is_dirty(image)) {
        continue;
      }
    }
    else if (!generated && !BKE_image_is_dirty(image)) {
      /* A map already on disk or packed and not painted on since is in the file as it stands;
       * encoding it again would cost seconds on a 4K map for the same bytes. A modified one, packed
       * or an assigned file, is embedded here, so its pixels live in the project and the
       * modified-images prompt never has to offer them. */
      continue;
    }

    /* The pack encodes the buffer the image holds, so it has to be there; a packed file the pack
     * dropped for want of one would leave the map with nothing at all. The cache is peeked at
     * rather than acquired: an acquire of a FILE-source map reloads it from disk, which first
     * drops the cached buffer — for a painted assigned map that would throw away the very dirty
     * pixels this pack exists to embed. */
    ImBuf *ibuf = BKE_image_get_first_ibuf(image);
    if (ibuf == nullptr && generated) {
      /* Only a GENERATED map falls back to the acquire: with no file on disk there is nothing to
       * reload, so the acquire just synthesizes the flat buffer the image editor would make on
       * showing the map, and a map made but never shown or painted still leaves in the file with
       * its pixels. */
      void *lock = nullptr;
      ImBuf *made = BKE_image_acquire_ibuf(image, nullptr, &lock);
      if (made != nullptr) {
        made->color_mode = ImColorMode::RGBA;
      }
      BKE_image_release_ibuf(image, made, lock);
      /* The release dropped the acquire's own reference; peek again so the one free below matches
       * the one take. */
      ibuf = BKE_image_get_first_ibuf(image);
    }
    const bool has_buffer = ibuf != nullptr;
    if (has_buffer) {
      /* A map's alpha is its coverage; the pack writes as many channels as the color mode names,
       * and maps made with 24 planes would lose it. */
      ibuf->color_mode = ImColorMode::RGBA;
    }
    IMB_freeImBuf(ibuf);

    const bool ok = has_buffer && (for_autosave ? BKE_image_autosave_memorypack(image) :
                                                  BKE_image_memorypack(image));
    if (ok) {
      packed_num++;
    }
    else {
      if (reports != nullptr) {
        /* The map loses its pixels with this file write: louder than a warning, and the save
         * surfaces the report banner to the user. */
        BKE_reportf(reports,
                    RPT_ERROR,
                    "Paint layer map \"%s\" could not be packed and will be empty in the file",
                    image->id.name + 2);
      }
    }
  }
  return packed_num;
}

}  // namespace blender
