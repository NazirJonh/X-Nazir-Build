/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 */

#include "BKE_paint_layers_edit.hh"
/* The Frozen edit guard every stack-writing entry point consults. */
#include "BKE_paint_layers_frozen.hh"

#include <algorithm>
#include <string>

#include "BLI_index_range.hh"
#include "BLI_listbase.h"
#include "BLI_utildefines.h"
#include "BLI_vector.hh"

#include "DNA_material_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"

#include "BKE_paint_layers_generator.hh"
#include "BKE_paint_layers_gradient.hh"

#include "paint_layers_kind.hh"

namespace blender {

/* -------------------------------------------------------------------- */
/** \name Default names
 * \{ */

/** Highest N among the rows named `"<base> N"` in \a list and every folder under it. */
static int paint_layer_name_number_max(const ListBaseT<MaterialPaintLayer> &list,
                                       const StringRef base)
{
  int highest = 0;
  for (const MaterialPaintLayer &layer : list) {
    const StringRef name = layer.name;
    if (name.startswith(base) && name.size() > base.size() + 1 && name[base.size()] == ' ') {
      const StringRef digits = name.drop_prefix(base.size() + 1);
      int number = 0;
      bool all_digits = true;
      for (const char c : digits) {
        all_digits &= (c >= '0' && c <= '9');
        number = (number < 100000) ? number * 10 + (c - '0') : number;
      }
      if (all_digits) {
        highest = std::max(highest, number);
      }
    }
    highest = std::max(highest, paint_layer_name_number_max(layer.children, base));
    /* A correction is numbered among the names too, so its default name stays unique. */
    highest = std::max(highest, paint_layer_name_number_max(layer.effects, base));
    highest = std::max(highest, paint_layer_name_number_max(layer.mask_stack, base));
  }
  return highest;
}

std::string BKE_paint_layers_unique_default_name(const Material &ma, const StringRef base)
{
  const int next = paint_layer_name_number_max(ma.paint_layers, base) + 1;
  return std::string(base) + " " + std::to_string(next);
}

/** The name a new filter goes by: the caller's own, or the kind's numbered among \a list. */
static std::string numbered_filter_name(const ListBaseT<MaterialPaintLayer> &list,
                                        const PaintLayerKindInfo &kind,
                                        const char *name)
{
  return name != nullptr ? std::string(name) :
                           std::string(kind.name) + " " +
                               std::to_string(paint_layer_name_number_max(list, kind.name) + 1);
}

/** A content effect's own name: \a name when given, otherwise numbered among the effects of this
 * one row. */
static std::string numbered_effect_name(const ListBaseT<MaterialPaintLayer> &effects,
                                        const char *base,
                                        const char *name)
{
  return name != nullptr ? std::string(name) :
                           std::string(base) + " " +
                               std::to_string(paint_layer_name_number_max(effects, base) + 1);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Add
 * \{ */

/**
 * Give \a layer exactly the channels \a mask names, skipping any outside the material's set: an
 * empty Fill starts with the channels the Add asked for and nothing else, and a channel the set
 * does not contain would be an inert record.
 */
static void paint_layer_channels_from_mask(Material &ma,
                                           MaterialPaintLayer &layer,
                                           const uint32_t mask)
{
  for (const int channel : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
    if ((mask & (uint32_t(1) << channel)) == 0) {
      continue;
    }
    const eMaterialPaintChannel paint_channel = eMaterialPaintChannel(channel);
    if (BKE_paint_layers_channel_in_set(ma, paint_channel)) {
      BKE_paint_layers_channel_add(ma, &layer, paint_channel);
    }
  }
}

static MaterialPaintLayer *paint_layers_add_with_policy_impl(Material &ma,
                                                             const PaintLayerAddParams &params)
{
  if (params.kind == PaintLayerAddKind::AnchorPoint ||
      params.kind == PaintLayerAddKind::AnchorPointLayer ||
      params.kind == PaintLayerAddKind::AnchorPointCorrection ||
      params.kind == PaintLayerAddKind::AnchorPointMaskCorrection)
  {
    const bool reader = params.kind != PaintLayerAddKind::AnchorPoint;
    /* A reader's Add item decides where it lands: a stack row, a content correction or a mask
     * item. Only a marker picks its list from the row the Add was aimed at. */
    PaintLayerAnchorPointList list = params.anchor_point_list;
    if (params.kind == PaintLayerAddKind::AnchorPointLayer) {
      list = PaintLayerAnchorPointList::Row;
    }
    else if (params.kind == PaintLayerAddKind::AnchorPointCorrection) {
      list = PaintLayerAnchorPointList::Effects;
    }
    else if (params.kind == PaintLayerAddKind::AnchorPointMaskCorrection) {
      list = PaintLayerAnchorPointList::MaskStack;
    }
    /* Aimed at a correction or mask item, the Add means the row it hangs on. A point added as a
     * row of the stack has no owner row of its own. */
    MaterialPaintLayer *owner = params.anchor;
    if (owner != nullptr) {
      if (MaterialPaintLayer *parent = BKE_paint_layers_correction_owner(ma, *owner)) {
        owner = parent;
      }
      else if (MaterialPaintLayer *item_parent = BKE_paint_layers_mask_item_owner(ma, *owner)) {
        owner = item_parent;
      }
    }
    MaterialPaintLayer *insert_after = params.insert_after;
    if (list != PaintLayerAnchorPointList::Row) {
      if (owner == nullptr) {
        return nullptr;
      }
      /* Membership is the policy: a stale insert_after from another row or list must not refuse
       * the Add, it only means "append to this list". */
      ListBaseT<MaterialPaintLayer> &target = (list == PaintLayerAnchorPointList::Effects) ?
                                                   owner->effects :
                                                   owner->mask_stack;
      if (insert_after != nullptr && BLI_findindex(&target, insert_after) == -1) {
        insert_after = nullptr;
      }
      if (list == PaintLayerAnchorPointList::MaskStack &&
          BKE_paint_layers_mask_base(*owner) == nullptr &&
          BKE_paint_layers_mask_add(ma, owner, 1.0f) == nullptr)
      {
        return nullptr;
      }
    }
    const char *name_base = "Anchor Point";
    if (params.kind == PaintLayerAddKind::AnchorPointLayer) {
      name_base = "Anchor Point Layer";
    }
    else if (params.kind == PaintLayerAddKind::AnchorPointCorrection) {
      name_base = "Anchor Point Correction";
    }
    else if (params.kind == PaintLayerAddKind::AnchorPointMaskCorrection) {
      name_base = "Anchor Point Mask Correction";
    }
    const std::string name = (params.name != nullptr) ?
                                 std::string(params.name) :
                                 BKE_paint_layers_unique_default_name(ma, name_base);
    return BKE_paint_layers_anchor_point_add(ma,
                                             owner,
                                             list,
                                             insert_after,
                                             reader,
                                             name.c_str(),
                                             params.anchor_point_source);
  }
  if (params.kind == PaintLayerAddKind::Correction ||
      params.kind == PaintLayerAddKind::CorrectionFill)
  {
    const bool fill = params.kind == PaintLayerAddKind::CorrectionFill;
    /* An Add aimed at a correction means another one on the row it hangs on. */
    MaterialPaintLayer *owner = params.anchor;
    if (owner != nullptr) {
      if (MaterialPaintLayer *parent = BKE_paint_layers_correction_owner(ma, *owner)) {
        owner = parent;
      }
    }
    if (owner == nullptr) {
      return nullptr;
    }
    /* Numbered among the corrections of this one layer only: two layers each have their own
     * "Correction Paint 1", the way the rows of two folders do not share a count. */
    const char *name_base = fill ? "Correction Fill" : "Correction Paint";
    const std::string name = (params.name != nullptr) ?
                                 std::string(params.name) :
                                 std::string(name_base) + " " +
                                     std::to_string(
                                         paint_layer_name_number_max(owner->effects, name_base) +
                                         1);
    MaterialPaintLayer *effect = BKE_paint_layers_correction_add(
        ma,
        owner,
        name.c_str(),
        fill ? MA_PAINT_LAYER_SOURCE_CONSTANT : MA_PAINT_LAYER_SOURCE_IMAGE);
    if (effect != nullptr && fill && params.fill_color != nullptr) {
      BKE_paint_layers_set_fill_color(ma, effect, params.fill_color);
    }
    return effect;
  }
  if (params.kind == PaintLayerAddKind::Gradient) {
    return BKE_paint_layers_generator_add(ma,
                                          eMaterialPaintLayerGenerator(params.generator),
                                          params.name,
                                          params.anchor,
                                          params.fill_folder && params.anchor != nullptr &&
                                                  BKE_paint_layers_is_folder(*params.anchor) &&
                                                  params.place == PaintLayerPlace::Above ?
                                              PaintLayerPlace::Into :
                                              params.place);
  }
  if (params.kind == PaintLayerAddKind::GradientCorrection) {
    /* As any correction: aimed at one, it means another on the row it hangs on. */
    MaterialPaintLayer *owner = params.anchor;
    if (owner != nullptr) {
      if (MaterialPaintLayer *parent = BKE_paint_layers_correction_owner(ma, *owner)) {
        owner = parent;
      }
    }
    if (owner == nullptr) {
      return nullptr;
    }
    const PaintLayerKindInfo *kind = paint_layer_kind_find(MA_PAINT_LAYER_SOURCE_GENERATOR,
                                                            params.generator);
    if (kind == nullptr) {
      return nullptr;
    }
    /* The kind's own name is the base: a Noise correction is numbered among the Noise ones, the
     * way a Blur effect is numbered among the Blurs. */
    const std::string name_base = std::string(kind->name) + " Correction";
    const std::string name = (params.name != nullptr) ?
                                 std::string(params.name) :
                                 name_base + " " +
                                     std::to_string(
                                         paint_layer_name_number_max(owner->effects,
                                                                     name_base.c_str()) +
                                         1);
    MaterialPaintLayer *effect = BKE_paint_layers_correction_add(
        ma, owner, name.c_str(), MA_PAINT_LAYER_SOURCE_GENERATOR);
    if (effect != nullptr && params.generator != MA_PAINT_LAYER_GENERATOR_GRADIENT) {
      /* The main the Add was given seeds a Node Group generator's definition; without one the row
       * stays inert, like every generic path that cannot reach a main. */
      BKE_paint_layers_generator_kind_set(
          ma, *effect, eMaterialPaintLayerGenerator(params.generator), params.bmain);
    }
    return effect;
  }
  if (params.kind == PaintLayerAddKind::CorrectionMaterial) {
    /* An Add aimed at a correction means another one on the row it hangs on. */
    MaterialPaintLayer *owner = params.anchor;
    if (owner != nullptr) {
      if (MaterialPaintLayer *parent = BKE_paint_layers_correction_owner(ma, *owner)) {
        owner = parent;
      }
    }
    if (owner == nullptr || params.source == nullptr) {
      return nullptr;
    }
    /* A correction reading a material goes by the name of what it reads. */
    const std::string name = (params.name != nullptr) ? std::string(params.name) :
                                                        std::string(params.source->id.name + 2);
    return BKE_paint_layers_correction_add_material(ma, owner, name.c_str(), params.source);
  }
  if (params.kind == PaintLayerAddKind::CurvePatchEffect) {
    /* An Add aimed at an effect means another one on the row it hangs on. */
    MaterialPaintLayer *owner = params.anchor;
    if (owner != nullptr) {
      if (MaterialPaintLayer *parent = BKE_paint_layers_correction_owner(ma, *owner)) {
        owner = parent;
      }
    }
    if (owner == nullptr || params.bmain == nullptr) {
      return nullptr;
    }
    /* Numbered among the effects of this one row only, like the corrections are. */
    const std::string name = numbered_effect_name(owner->effects, "Curve Patch", params.name);
    MaterialPaintLayer *effect = BKE_paint_layers_curve_patch_effect_add(
        ma, owner, name.c_str(), *params.bmain);
    /* The Add takes the brush it was handed when it is an assignable one; an unassignable one (a
     * Sculpt brush that is not a Paint Brush, another row's snapshot) leaves the effect
     * brush-less, exactly as an Add that names none. */
    if (effect != nullptr && params.curve_patch_brush != nullptr &&
        BKE_paint_layers_curve_patch_brush_is_assignable(*params.curve_patch_brush))
    {
      BKE_paint_layers_curve_patch_brush_set(
          ma, *params.bmain, *effect, *params.curve_patch_brush);
    }
    return effect;
  }
  if (params.kind == PaintLayerAddKind::MaskCurvePatch) {
    /* Aimed at a correction or a mask item, an Add means one more on the row it hangs on. */
    MaterialPaintLayer *owner = params.anchor;
    if (owner != nullptr) {
      if (MaterialPaintLayer *parent = BKE_paint_layers_correction_owner(ma, *owner)) {
        owner = parent;
      }
      else if (MaterialPaintLayer *item_parent = BKE_paint_layers_mask_item_owner(ma, *owner)) {
        owner = item_parent;
      }
    }
    if (owner == nullptr || params.bmain == nullptr) {
      return nullptr;
    }
    /* Like any mask correction, it lays over the base mask: made first, white. */
    const bool base_added = BKE_paint_layers_mask_base(*owner) == nullptr;
    if (base_added && BKE_paint_layers_mask_add(ma, owner, 1.0f) == nullptr) {
      return nullptr;
    }
    const std::string name = numbered_effect_name(owner->mask_stack, "Mask Curve Patch", params.name);
    MaterialPaintLayer *item = BKE_paint_layers_curve_patch_mask_add(
        ma, *owner, name.c_str(), *params.bmain);
    if (item == nullptr && base_added) {
      /* A refused Add leaves nothing behind, the base mask it made included. */
      BKE_paint_layers_mask_remove(ma, owner);
    }
    if (item != nullptr && params.curve_patch_brush != nullptr &&
        BKE_paint_layers_curve_patch_brush_is_assignable(*params.curve_patch_brush))
    {
      BKE_paint_layers_curve_patch_brush_set(
          ma, *params.bmain, *item, *params.curve_patch_brush);
    }
    return item;
  }
  if (params.kind == PaintLayerAddKind::TextDecalEffect) {
    /* An Add aimed at an effect means another one on the row it hangs on. */
    MaterialPaintLayer *owner = params.anchor;
    if (owner != nullptr) {
      if (MaterialPaintLayer *parent = BKE_paint_layers_correction_owner(ma, *owner)) {
        owner = parent;
      }
    }
    if (owner == nullptr || params.bmain == nullptr || params.text_object == nullptr ||
        params.text_object->type != OB_FONT)
    {
      return nullptr;
    }
    /* Numbered among the effects of this one row only, like the corrections are. */
    const std::string name = numbered_effect_name(owner->effects, "Text Decal", params.name);
    return BKE_paint_layers_text_decal_effect_add(ma,
                                                  owner,
                                                  name.c_str(),
                                                  *params.bmain,
                                                  *params.text_object,
                                                  params.text_decal_size);
  }
  if (params.kind == PaintLayerAddKind::MaskTextDecal) {
    /* Aimed at a correction or a mask item, an Add means one more on the row it hangs on. */
    MaterialPaintLayer *owner = params.anchor;
    if (owner != nullptr) {
      if (MaterialPaintLayer *parent = BKE_paint_layers_correction_owner(ma, *owner)) {
        owner = parent;
      }
      else if (MaterialPaintLayer *item_parent = BKE_paint_layers_mask_item_owner(ma, *owner)) {
        owner = item_parent;
      }
    }
    if (owner == nullptr || params.bmain == nullptr || params.text_object == nullptr ||
        params.text_object->type != OB_FONT)
    {
      return nullptr;
    }
    /* Like any mask correction, it lays over the base mask: made first, white. */
    const bool base_added = BKE_paint_layers_mask_base(*owner) == nullptr;
    if (base_added && BKE_paint_layers_mask_add(ma, owner, 1.0f) == nullptr) {
      return nullptr;
    }
    const std::string name = numbered_effect_name(owner->mask_stack, "Mask Text Decal", params.name);
    MaterialPaintLayer *item = BKE_paint_layers_text_decal_mask_add(
        ma, owner, name.c_str(), *params.bmain, *params.text_object, params.text_decal_size);
    if (item == nullptr && base_added) {
      /* A refused Add leaves nothing behind, the base mask it made included. */
      BKE_paint_layers_mask_remove(ma, owner);
    }
    return item;
  }
  if (params.kind == PaintLayerAddKind::Filter) {
    /* An effect aimed at the mask -- the base mask or one of its items -- is a mask item: it works
     * on the grey the mask has built up to it, not the row's colour. The kind table allows the same
     * kinds in both places, so this is a routing decision, not a kind's. The kind names the default
     * in both places, so it is resolved once here. */
    const PaintLayerKindInfo *kind = paint_layer_kind_find(MA_PAINT_LAYER_SOURCE_FILTER,
                                                           params.filter);
    if (kind == nullptr) {
      return nullptr;
    }
    if (params.anchor != nullptr) {
      if (MaterialPaintLayer *mask_owner = BKE_paint_layers_mask_item_owner(ma, *params.anchor)) {
        /* Numbered among the mask items of this one row, the way a content correction is numbered
         * among the corrections of its own. */
        const std::string name = numbered_filter_name(mask_owner->mask_stack, *kind, params.name);
        return BKE_paint_layers_mask_filter_add(
            ma, mask_owner, eMaterialPaintLayerFilter(params.filter), name.c_str());
      }
    }
    /* Like a correction, an Add aimed at one means another on the row it hangs on. */
    MaterialPaintLayer *owner = params.anchor;
    if (owner != nullptr) {
      if (MaterialPaintLayer *parent = BKE_paint_layers_correction_owner(ma, *owner)) {
        owner = parent;
      }
    }
    if (owner == nullptr) {
      return nullptr;
    }
    const std::string name = numbered_filter_name(owner->effects, *kind, params.name);
    return BKE_paint_layers_filter_add(
        ma, owner, eMaterialPaintLayerFilter(params.filter), name.c_str());
  }
  if (params.kind == PaintLayerAddKind::Adjustment) {
    const PaintLayerKindInfo *kind = paint_layer_kind_find(MA_PAINT_LAYER_SOURCE_FILTER,
                                                           params.filter);
    if (kind == nullptr || (kind->allowed_roles & paint_layer_role_bit(MA_PAINT_LAYER_ROLE_LAYER)) == 0)
    {
      return nullptr;
    }
    PaintLayerPlace place = params.place;
    if (params.anchor != nullptr && BKE_paint_layers_is_folder(*params.anchor) &&
        place == PaintLayerPlace::Above)
    {
      place = PaintLayerPlace::Into;
    }
    /* A filter of the colour cannot read an isolating folder's pre-multiplied, partly covered
     * accumulation, so only Pass Through folders (and the top of the stack) take one. */
    const MaterialPaintLayer *parent = nullptr;
    if (params.anchor != nullptr) {
      parent = (place == PaintLayerPlace::Into) ? params.anchor :
                                                  BKE_paint_layers_parent(ma, *params.anchor);
    }
    for (; parent != nullptr; parent = BKE_paint_layers_parent(ma, *parent)) {
      if (!BKE_paint_layers_folder_is_pass_through(*parent)) {
        return nullptr;
      }
    }
    const std::string name = (params.name != nullptr) ?
                                 std::string(params.name) :
                                 BKE_paint_layers_unique_default_name(ma, kind->name);
    MaterialPaintLayer *created = BKE_paint_layers_add(ma, name.c_str(), params.anchor, place);
    if (created == nullptr) {
      return nullptr;
    }
    created->source = MA_PAINT_LAYER_SOURCE_FILTER;
    created->kind_subtype = params.filter;
    paint_layer_kind_params_init(*created);
    /* The channels a filter works in are records like a layer's, without a map. It starts in the
     * first channel of the material's set, which is Base Color unless the user removed it: adding
     * Base Color unconditionally would make the adjustment inert in a material without it. */
    const uint32_t set = BKE_paint_layers_channel_set_mask_get(ma);
    for (const int channel : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
      if ((set & (uint32_t(1) << channel)) != 0) {
        BKE_paint_layers_channel_add(ma, created, eMaterialPaintChannel(channel));
        break;
      }
    }
    /* The kind decides which nodes the row builds, so the add's own tag was too early. */
    BKE_paint_layers_tag_edited(ma);
    return created;
  }
  if (params.kind == PaintLayerAddKind::MaskFilter) {
    /* Aimed at a correction or a mask item, an Add means one more on the row it hangs on. */
    MaterialPaintLayer *owner = params.anchor;
    if (owner != nullptr) {
      if (MaterialPaintLayer *parent = BKE_paint_layers_correction_owner(ma, *owner)) {
        owner = parent;
      }
      else if (MaterialPaintLayer *item_parent = BKE_paint_layers_mask_item_owner(ma, *owner)) {
        owner = item_parent;
      }
    }
    const PaintLayerKindInfo *kind = paint_layer_kind_find(MA_PAINT_LAYER_SOURCE_FILTER,
                                                           params.filter);
    if (owner == nullptr || kind == nullptr) {
      return nullptr;
    }
    /* Like any mask correction, it lays over the base mask: made first, white, so it changes
     * nothing until the filter does. */
    if (BKE_paint_layers_mask_base(*owner) == nullptr &&
        BKE_paint_layers_mask_add(ma, owner, 1.0f) == nullptr)
    {
      return nullptr;
    }
    const std::string name = numbered_filter_name(owner->mask_stack, *kind, params.name);
    return BKE_paint_layers_mask_filter_add(
        ma, owner, eMaterialPaintLayerFilter(params.filter), name.c_str());
  }
  if (params.kind == PaintLayerAddKind::MaskCorrectionMaterial) {
    MaterialPaintLayer *owner = params.anchor;
    if (owner != nullptr) {
      if (MaterialPaintLayer *parent = BKE_paint_layers_correction_owner(ma, *owner)) {
        owner = parent;
      }
      else if (MaterialPaintLayer *item_parent = BKE_paint_layers_mask_item_owner(ma, *owner)) {
        owner = item_parent;
      }
    }
    if (owner == nullptr || params.source == nullptr) {
      return nullptr;
    }
    /* Like any mask correction, it lays over the base mask: made first, white. */
    if (BKE_paint_layers_mask_base(*owner) == nullptr &&
        BKE_paint_layers_mask_add(ma, owner, 1.0f) == nullptr)
    {
      return nullptr;
    }
    const std::string name = (params.name != nullptr) ? std::string(params.name) :
                                                        std::string(params.source->id.name + 2);
    return BKE_paint_layers_mask_material_add(ma, owner, name.c_str(), params.source);
  }
  if (params.kind == PaintLayerAddKind::MaskCorrection ||
      params.kind == PaintLayerAddKind::MaskCorrectionFill)
  {
    const bool fill = params.kind == PaintLayerAddKind::MaskCorrectionFill;
    /* Aimed at a correction of either kind, an Add means one more on the row it hangs on. */
    MaterialPaintLayer *owner = params.anchor;
    if (owner != nullptr) {
      if (MaterialPaintLayer *parent = BKE_paint_layers_correction_owner(ma, *owner)) {
        owner = parent;
      }
      else if (MaterialPaintLayer *item_parent = BKE_paint_layers_mask_item_owner(ma, *owner)) {
        owner = item_parent;
      }
    }
    if (owner == nullptr) {
      return nullptr;
    }
    /* A correction lays over the base mask: made first, white, so it hides nothing until the
     * correction does and the user need not add one by hand. */
    if (BKE_paint_layers_mask_base(*owner) == nullptr &&
        BKE_paint_layers_mask_add(ma, owner, 1.0f) == nullptr)
    {
      return nullptr;
    }
    const char *mask_name_base = fill ? "Mask Fill" : "Mask Paint";
    const std::string mask_name = (params.name != nullptr) ?
                                      std::string(params.name) :
                                      std::string(mask_name_base) + " " +
                                          std::to_string(paint_layer_name_number_max(
                                                             owner->mask_stack, mask_name_base) +
                                                         1);
    MaterialPaintLayer *item = BKE_paint_layers_mask_item_add(
        ma,
        owner,
        fill ? MA_PAINT_LAYER_SOURCE_CONSTANT : MA_PAINT_LAYER_SOURCE_IMAGE,
        mask_name.c_str());
    if (item != nullptr && fill && params.fill_color != nullptr) {
      BKE_paint_layers_set_fill_color(ma, item, params.fill_color);
    }
    return item;
  }
  if (params.kind == PaintLayerAddKind::MaskGradient) {
    /* Aimed at a correction or a mask item, an Add means one more on the row it hangs on. */
    MaterialPaintLayer *owner = params.anchor;
    if (owner != nullptr) {
      if (MaterialPaintLayer *parent = BKE_paint_layers_correction_owner(ma, *owner)) {
        owner = parent;
      }
      else if (MaterialPaintLayer *item_parent = BKE_paint_layers_mask_item_owner(ma, *owner)) {
        owner = item_parent;
      }
    }
    if (owner == nullptr) {
      return nullptr;
    }
    /* Like any mask correction, it lays over the base mask: made first, white. */
    if (BKE_paint_layers_mask_base(*owner) == nullptr &&
        BKE_paint_layers_mask_add(ma, owner, 1.0f) == nullptr)
    {
      return nullptr;
    }
    const PaintLayerKindInfo *kind = paint_layer_kind_find(MA_PAINT_LAYER_SOURCE_GENERATOR,
                                                           params.generator);
    if (kind == nullptr) {
      return nullptr;
    }
    const std::string name_base = "Mask " + std::string(kind->name);
    const std::string name =
        (params.name != nullptr) ?
            std::string(params.name) :
            name_base + " " +
                std::to_string(paint_layer_name_number_max(owner->mask_stack, name_base.c_str()) +
                               1);
    MaterialPaintLayer *item = BKE_paint_layers_mask_item_add(
        ma, owner, MA_PAINT_LAYER_SOURCE_GENERATOR, name.c_str());
    if (item != nullptr && params.generator != MA_PAINT_LAYER_GENERATOR_GRADIENT) {
      /* The main the Add was given seeds a Node Group generator's definition; without one the row
       * stays inert, like every generic path that cannot reach a main. */
      BKE_paint_layers_generator_kind_set(
          ma, *item, eMaterialPaintLayerGenerator(params.generator), params.bmain);
    }
    return item;
  }
  if (params.kind == PaintLayerAddKind::Material &&
      (params.source == nullptr ||
       BKE_paint_layers_material_source_issue(ma, *params.source) !=
           PaintLayerMaterialSourceIssue::None))
  {
    return nullptr;
  }
  const char *name_base = (params.kind == PaintLayerAddKind::Fill)     ? "Fill" :
                          (params.kind == PaintLayerAddKind::Gradient) ? "Gradient" :
                          (params.kind == PaintLayerAddKind::Folder)   ? "Folder" :
                          (params.kind == PaintLayerAddKind::MeshMap)  ? "Mesh Map" :
                                                                         "Layer";
  std::string name;
  if (params.name != nullptr) {
    name = params.name;
  }
  else if (params.kind == PaintLayerAddKind::Material) {
    /* A material row goes by the name of what it reads, the way a dropped map names its layer. */
    name = params.source->id.name + 2;
  }
  else {
    name = BKE_paint_layers_unique_default_name(ma, name_base);
  }
  PaintLayerPlace place = params.place;
  if (params.fill_folder && params.anchor != nullptr &&
      BKE_paint_layers_is_folder(*params.anchor) && place == PaintLayerPlace::Above)
  {
    place = PaintLayerPlace::Into;
  }
  MaterialPaintLayer *created = BKE_paint_layers_add(ma, name.c_str(), params.anchor, place);
  if (created == nullptr) {
    return nullptr;
  }
  if (params.kind == PaintLayerAddKind::Material) {
    /* A material row owns no channel records: it lays what its source shows. The source was checked
     * above, so the row never exists without one. The row reads the material itself, not a copy:
     * rows added to that material afterwards are the source's live stack, which a copy would not
     * see. #PaintLayerAddParams::bmain is the payload database of the kinds that need one. */
    created->source = MA_PAINT_LAYER_SOURCE_MATERIAL;
    if (!BKE_paint_layers_set_material(ma, created, params.source)) {
      /* The source passed the issue check above, so a refusal here is the row not being a place a
       * material can be set -- a half-valid Material row without a material is a state the rest of
       * the code treats as impossible, so drop the row rather than leave it. */
      BKE_paint_layers_remove(ma, created);
      return nullptr;
    }
    return created;
  }
  if (params.kind == PaintLayerAddKind::Folder) {
    /* A folder owns no channel records: it takes part through its children. */
    created->source = MA_PAINT_LAYER_SOURCE_STACK;
    return created;
  }
  if (params.kind == PaintLayerAddKind::MeshMap) {
    /* The row reads the material's shared atlas; the default channel policy below gives it Base
     * Color alone, the one record every mesh map row needs to take part. */
    created->source = MA_PAINT_LAYER_SOURCE_MESH_MAP;
  }
  /* A Fill is a Constant row. Set before the channels, so a fresh Fill's default Base Color starts
   * transparent, the way a Fill expects until #BKE_paint_layers_set_fill_color gives it a colour. */
  if (params.kind == PaintLayerAddKind::Fill) {
    created->source = MA_PAINT_LAYER_SOURCE_CONSTANT;
  }
  if (params.kind == PaintLayerAddKind::Fill && params.empty) {
    /* An empty Fill is a row to assign channels to: it starts with exactly the channels the Add
     * asked for, and there is no colour record to set. */
    paint_layer_channels_from_mask(ma, *created, params.channels);
  }
  else {
    /* The default channel set is a policy of its own (see the BKE helper); the Add only places
     * the row. A lean row starts with the channels its Add named (the User Settings' Default
     * Channels); the build's starter set stands in for a zero, which is the one fallback for an
     * unnamed set, so the reader of the option answers zero without resolving it. */
    const bool starter_only = params.starter_channels_only &&
                              ELEM(params.kind, PaintLayerAddKind::Paint, PaintLayerAddKind::Fill);
    const PaintChannelMask starter_mask = (params.starter_channels != PaintChannelMask(0)) ?
                                              params.starter_channels :
                                              BKE_paint_layers_starter_channel_set();
    BKE_paint_layers_default_channels_apply(
        ma,
        *created,
        starter_only ? starter_mask : ~PaintChannelMask(0));
    if (params.kind == PaintLayerAddKind::Fill && params.fill_color != nullptr) {
      BKE_paint_layers_set_fill_color(ma, created, params.fill_color);
    }
  }
  return created;
}

/** Whether \a kind adds a row of the stack, as opposed to an item hanging on a row. */
static bool paint_layer_add_kind_is_row(const PaintLayerAddKind kind)
{
  return ELEM(kind,
              PaintLayerAddKind::Paint,
              PaintLayerAddKind::Fill,
              PaintLayerAddKind::Gradient,
              PaintLayerAddKind::Folder,
              PaintLayerAddKind::Adjustment,
              PaintLayerAddKind::Material,
              PaintLayerAddKind::MeshMap);
}

/**
 * The row an Add aimed at \a anchor means: a correction or a mask item stands for the row that
 * holds it, since only a row of the stack can be a neighbor of a new row.
 */
static MaterialPaintLayer *paint_layer_add_row_anchor(Material &ma, MaterialPaintLayer &anchor)
{
  if (MaterialPaintLayer *parent = BKE_paint_layers_correction_owner(ma, anchor)) {
    return parent;
  }
  if (MaterialPaintLayer *item_parent = BKE_paint_layers_mask_item_owner(ma, anchor)) {
    return item_parent;
  }
  return &anchor;
}

MaterialPaintLayer *BKE_paint_layers_add_with_policy(Material &ma,
                                                     const PaintLayerAddParams &params)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return nullptr;
  }
  PaintLayerAddParams row_params = params;
  if (params.anchor != nullptr && paint_layer_add_kind_is_row(params.kind)) {
    /* The anchor itself is not in the stack, so passing it on would refuse the Add with nothing to
     * tell the user why. */
    row_params.anchor = paint_layer_add_row_anchor(ma, *params.anchor);
  }
  MaterialPaintLayer *created = paint_layers_add_with_policy_impl(ma, row_params);
  if (created == nullptr || params.anchor == nullptr ||
      !paint_layer_kind_is_anchor_point_marker(*params.anchor) ||
      paint_layer_kind_is_anchor_point_marker(*created) || created->role == MA_PAINT_LAYER_ROLE_LAYER)
  {
    return created;
  }
  /* An Add aimed at an Anchor Point means a correction before it: a point reads what is above it
   * in its list, so a correction added after it would be left out of the slice the user is
   * looking at. The new item goes to the end of its list; move it in front of the point when they
   * share one. */
  ListBaseT<MaterialPaintLayer> *list = nullptr;
  if (MaterialPaintLayer *owner = BKE_paint_layers_correction_owner(ma, *params.anchor)) {
    list = &owner->effects;
  }
  else if (MaterialPaintLayer *mask_owner = BKE_paint_layers_mask_item_owner(ma, *params.anchor)) {
    list = &mask_owner->mask_stack;
  }
  if (list != nullptr && BLI_findindex(list, created) != -1) {
    BLI_remlink(list, created);
    BLI_insertlinkbefore(list, params.anchor, created);
    BKE_paint_layers_tag_edited(ma);
  }
  return created;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Edits
 * \{ */

bool BKE_paint_layers_edit_move(Material &ma,
                                MaterialPaintLayer &from,
                                MaterialPaintLayer *anchor,
                                PaintLayerPlace place)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  /* A mask correction lives in its row's mask: it reorders there and never leaves it, and the base
   * stays the first item. */
  MaterialPaintLayer *from_item_owner = ((from.flag & MA_PAINT_LAYER_MASK_BASE) == 0) ?
                                            BKE_paint_layers_mask_item_owner(ma, from) :
                                            nullptr;
  MaterialPaintLayer *anchor_item_owner = (anchor != nullptr) ?
                                              BKE_paint_layers_mask_item_owner(ma, *anchor) :
                                              nullptr;
  if (from_item_owner != nullptr) {
    if (anchor == nullptr || anchor == &from || anchor_item_owner != from_item_owner) {
      return false;
    }
    BLI_remlink(&from_item_owner->mask_stack, &from);
    if (place == PaintLayerPlace::Below && (anchor->flag & MA_PAINT_LAYER_MASK_BASE) == 0) {
      BLI_insertlinkbefore(&from_item_owner->mask_stack, anchor, &from);
    }
    else {
      BLI_insertlinkafter(&from_item_owner->mask_stack, anchor, &from);
    }
    BKE_paint_layers_tag_edited(ma);
    return true;
  }
  MaterialPaintLayer *from_owner = BKE_paint_layers_correction_owner(ma, from);
  MaterialPaintLayer *anchor_owner = (anchor != nullptr) ?
                                         BKE_paint_layers_correction_owner(ma, *anchor) :
                                         nullptr;
  if (from_owner != nullptr) {
    /* A correction is never a row of the stack: it lands beside another correction, in that one's
     * layer, or joins a layer it is dropped on (a paste aimed at the active layer). */
    if (anchor == nullptr || anchor == &from) {
      return false;
    }
    if (anchor_owner != nullptr) {
      BLI_remlink(&from_owner->effects, &from);
      if (place == PaintLayerPlace::Below) {
        BLI_insertlinkbefore(&anchor_owner->effects, anchor, &from);
      }
      else {
        BLI_insertlinkafter(&anchor_owner->effects, anchor, &from);
      }
    }
    else {
      if (BKE_paint_layers_owner_list(ma, *anchor) == nullptr ||
          BKE_paint_layers_is_folder(*anchor))
      {
        return false;
      }
      BLI_remlink(&from_owner->effects, &from);
      BLI_addtail(&anchor->effects, &from);
    }
    BKE_paint_layers_tag_edited(ma);
    return true;
  }
  if (anchor_owner != nullptr || anchor_item_owner != nullptr) {
    /* A row aimed at a correction, of either kind, goes beside the layer that holds it, never
     * inside it. */
    anchor = (anchor_owner != nullptr) ? anchor_owner : anchor_item_owner;
    if (place == PaintLayerPlace::Into) {
      place = PaintLayerPlace::Above;
    }
  }
  if (place == PaintLayerPlace::Into && anchor != nullptr &&
      !BKE_paint_layers_is_folder(*anchor))
  {
    /* Dropping onto a plain row means "put these together": nothing here turns a row into a folder
     * in place, since its maps would then be ignored. */
    if (anchor == &from) {
      return false;
    }
    Vector<MaterialPaintLayer *> to_group{anchor, &from};
    return BKE_paint_layers_group(ma, to_group) != nullptr;
  }
  return BKE_paint_layers_move(ma, &from, anchor, place);
}

bool BKE_paint_layers_edit_reorder(Material &ma,
                                   MaterialPaintLayer &from,
                                   MaterialPaintLayer &to)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  if (&from == &to) {
    return false;
  }
  ListBaseT<MaterialPaintLayer> *owner = BKE_paint_layers_owner_list(ma, from);
  if (owner == nullptr || BKE_paint_layers_owner_list(ma, to) != owner) {
    return false;
  }
  return BKE_paint_layers_reorder(ma, &from, BLI_findindex(owner, &to));
}

MaterialPaintLayer *BKE_paint_layers_edit_merge_down(Material &ma,
                                                     MaterialPaintLayer &upper,
                                                     MaterialPaintLayer &lower)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return nullptr;
  }
  ListBaseT<MaterialPaintLayer> *owner = BKE_paint_layers_owner_list(ma, upper);
  if (owner == nullptr || BKE_paint_layers_owner_list(ma, lower) != owner || &upper == &lower) {
    return nullptr;
  }
  Vector<MaterialPaintLayer *> to_group{&lower, &upper};
  return BKE_paint_layers_group(ma, to_group);
}

MaterialPaintLayer *BKE_paint_layers_edit_group_range(Material &ma,
                                                      const Span<MaterialPaintLayer *> rows)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return nullptr;
  }
  return BKE_paint_layers_group(ma, rows);
}

MaterialPaintLayer *BKE_paint_layers_edit_group_add(Material &ma, MaterialPaintLayer *anchor)
{
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return nullptr;
  }
  /* Beside the anchor even when it is a folder: this is the "new group" verb, and the redirect an
   * Add applies to a folder anchor would nest the new one inside it instead. */
  const std::string name = BKE_paint_layers_unique_default_name(ma, "Folder");
  MaterialPaintLayer *folder = BKE_paint_layers_add(
      ma, name.c_str(), anchor, PaintLayerPlace::Above);
  if (folder != nullptr) {
    folder->source = MA_PAINT_LAYER_SOURCE_STACK;
  }
  return folder;
}

/** \} */

}  // namespace blender
