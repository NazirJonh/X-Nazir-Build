/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup edsculpt
 */

#include <algorithm>
#include <array>
#include <cfloat>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>

#include "MEM_guardedalloc.h"

#include "BLI_fileops.hh"
#include "BLI_ghash.h"
#include "BLI_array.hh"
#include "BLI_listbase.h"
#include "BLI_map.hh"
#include "BLI_math_color.h"
#include "BLI_math_vector.h"
#include "BLI_path_utils.hh"
#include "BLI_utildefines.h"
#include "BLI_uuid.h"
#include "BLI_set.hh"
#include "BLI_string.h"
#include "BLI_vector.hh"

#include "BLT_translation.hh"

#include "AS_asset_catalog.hh"
#include "AS_asset_catalog_path.hh"
#include "AS_asset_library.hh"
#include "AS_asset_representation.hh"

#include "IMB_interp.hh"

#include "DNA_brush_types.h"
#include "DNA_workspace_types.h"
#include "DNA_image_types.h"
#include "DNA_layer_types.h"
#include "DNA_material_types.h"
#include "DNA_object_enums.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"
#include "DNA_screen_types.h"
#include "DNA_windowmanager_types.h"
#include "DNA_space_types.h"

#include "BKE_asset.hh"
#include "BKE_asset_edit.hh"
#include "BKE_brush.hh"
#include "BKE_context.hh"
#include "BKE_image.hh"
#include "BKE_image_paint_selection.hh"
#include "BKE_lib_id.hh"
#include "BKE_library.hh"
#include "BKE_layer.hh"
#include "BKE_wm_runtime.hh"
#include "BKE_main.hh"
#include "BKE_material.hh"
#include "BKE_name_matching.hh"
#include "BKE_paint.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_composite.hh"
#include "BKE_paint_layers_edit.hh"
#include "BKE_paint_layers_frozen.hh"
#include "BKE_paint_layers_generate.hh"
#include "BKE_paint_layers_target.hh"
#include "BKE_paint_material_composite.hh"
#include "BKE_paint_material_resolve.hh"
#include "BKE_paint_material_sync.hh"
#include "BKE_paint_types.hh"
#include "BKE_report.hh"
#include "BKE_workspace.hh"

#include "DEG_depsgraph.hh"

#include "ED_asset.hh"
#include "ED_asset_catalog.hh"
#include "ED_asset_image_utils.hh"
#include "ED_asset_library.hh"
#include "ED_asset_list.hh"
#include "ED_asset_mark_clear.hh"
#include "ED_asset_menu_utils.hh"
#include "ED_brush_layer_source.hh"
#include "ED_image.hh"
#include "ED_paint.hh"
#include "ED_paint_layers_bake.hh"
#include "ED_paint_layers_export.hh"
#include "ED_screen.hh"
#include "ED_sculpt.hh"
#include "ED_undo.hh"

#include "WM_api.hh"
#include "WM_keymap.hh"
#include "WM_toolsystem.hh"
#include "WM_types.hh"

#include "RNA_access.hh"
#include "RNA_define.hh"
#include "RNA_enum_types.hh"
#include "RNA_prototypes.hh"

#include "IMB_colormanagement.hh"
#include "IMB_imbuf.hh"
#include "IMB_imbuf_types.hh"

#include "UI_interface_c.hh"
#include "UI_interface_layout.hh"
#include "UI_resources.hh"
#include "UI_view2d.hh"

#include "paint_curve_intern.hh"
#include "paint_curve_patch_apply.hh"
#include "paint_curve_patch_edit_intern.hh"
#include "paint_curve_patch_layer.hh"
#include "paint_clone.hh"
#include "paint_clone_mesh_source.hh"
#include "paint_clone_source.hh"
#include "paint_image_curve_patch.hh"
#include "paint_image_curve_patch_edit.hh"
#include "paint_intern.hh"
#include "paint_layers_gradient.hh"

#include "projection/projection_ops.hh"
#include "decal/decal_target.hh"
#include "shapes/paint_shape_op_props.hh"

#include "curves/sculpt_intern.hh"
#include "mesh/paint_hide.hh"
#include "mesh/paint_image_uv_symmetry.hh"
#include "selection/paint_image_select_view3d.hh"
#include "mesh/paint_mask.hh"
#include "mesh/paint_material_attribute.hh"
#include "mesh/sculpt_expand.hh"
#include "mesh/sculpt_intern.hh"
#include "uv_mapping/paint_layer_mapping_ops.hh"

namespace blender {

static wmOperatorStatus brush_scale_size_exec(bContext *C, wmOperator *op)
{
  Paint *paint = BKE_paint_get_active_from_context(C);
  Brush *brush = BKE_paint_brush(paint);
  float scalar = RNA_float_get(op->ptr, "scalar");

  /* Grease Pencil brushes in Paint mode do not use unified size. */
  const bool use_unified_size = !(brush && brush->gpencil_settings &&
                                  brush->ob_mode == OB_MODE_PAINT_GREASE_PENCIL);

  if (brush) {
    /* Pixel diameter. */
    {
      const int old_size = (use_unified_size) ? BKE_brush_size_get(paint, brush) : brush->size;
      int size = int(scalar * old_size);

      if (abs(old_size - size) < U.pixelsize) {
        if (scalar > 1) {
          size += U.pixelsize;
        }
        else if (scalar < 1) {
          size -= U.pixelsize;
        }
      }

      if (use_unified_size) {
        BKE_brush_size_set(paint, brush, size);
      }
      else {
        brush->size = max_ii(size, 1);
        BKE_brush_tag_unsaved_changes(brush);
      }
    }

    /* Unprojected diameter. */
    {
      float unprojected_size = scalar * (use_unified_size ?
                                             BKE_brush_unprojected_size_get(paint, brush) :
                                             brush->unprojected_size);

      unprojected_size = std::max(unprojected_size, 0.001f);

      if (use_unified_size) {
        BKE_brush_unprojected_size_set(paint, brush, unprojected_size);
      }
      else {
        brush->unprojected_size = unprojected_size;
        BKE_brush_tag_unsaved_changes(brush);
      }
    }

    WM_main_add_notifier(NC_BRUSH | NA_EDITED, brush);
  }

  return OPERATOR_FINISHED;
}

static void BRUSH_OT_scale_size(wmOperatorType *ot)
{
  /* identifiers */
  ot->name = "Scale Sculpt/Paint Brush Size";
  ot->description = "Change brush size by a scalar";
  ot->idname = "BRUSH_OT_scale_size";

  /* API callbacks. */
  ot->exec = brush_scale_size_exec;

  /* flags */
  ot->flag = 0;

  RNA_def_float(ot->srna, "scalar", 1, 0, 2, "Scalar", "Factor to scale brush size by", 0, 2);
}

/***** Stencil Control *****/

enum StencilControlMode {
  STENCIL_TRANSLATE,
  STENCIL_SCALE,
  STENCIL_ROTATE,
};

enum StencilTextureMode {
  STENCIL_PRIMARY = 0,
  STENCIL_SECONDARY = 1,
};

enum StencilConstraint {
  STENCIL_CONSTRAINT_X = 1,
  STENCIL_CONSTRAINT_Y = 2,
};

struct StencilControlData {
  float init_mouse[2];
  float init_spos[2];
  float init_sdim[2];
  float init_rot;
  float init_angle;
  float lenorig;
  float area_size[2];
  StencilControlMode mode;
  StencilConstraint constrain_mode;
  /** We are tweaking mask or color stencil. */
  int mask;
  Brush *br;
  float *dim_target;
  float *rot_target;
  float *pos_target;
  short launch_event;
};

static bool brush_primary_stencil_mapping(const Brush *br)
{
  if (br == nullptr) {
    return false;
  }
  if (br->mtex.brush_map_mode == MTEX_MAP_MODE_STENCIL) {
    return true;
  }
  return br->material_paint != nullptr &&
         br->material_paint->shared_source_mapping.brush_map_mode == MTEX_MAP_MODE_STENCIL;
}

bool ed::sculpt_paint::paint_brush_uses_stencil(const Brush &brush)
{
  return brush_primary_stencil_mapping(&brush) ||
         brush.mask_mtex.brush_map_mode == MTEX_MAP_MODE_STENCIL;
}

bool ed::sculpt_paint::paint_sculpt_tool_display_is_paint(const bContext *C)
{
  return BKE_workspace_sculpt_paint_tool_display_get(CTX_wm_workspace(C)) ==
         bke::eSculptPaintToolDisplay::Paint;
}

static void stencil_set_target(StencilControlData *scd)
{
  Brush *br = scd->br;
  float mdiff[2];
  if (scd->mask) {
    copy_v2_v2(scd->init_sdim, br->mask_stencil_dimension);
    copy_v2_v2(scd->init_spos, br->mask_stencil_pos);
    scd->init_rot = br->mask_mtex.rot;

    scd->dim_target = br->mask_stencil_dimension;
    scd->rot_target = &br->mask_mtex.rot;
    scd->pos_target = br->mask_stencil_pos;

    sub_v2_v2v2(mdiff, scd->init_mouse, br->mask_stencil_pos);
  }
  else if (br->material_paint != nullptr &&
           br->material_paint->shared_source_mapping.brush_map_mode == MTEX_MAP_MODE_STENCIL &&
           br->mtex.brush_map_mode != MTEX_MAP_MODE_STENCIL)
  {
    /* PBR sources share mapping; position/scale live on #Brush.stencil_* (same fields 3D
     * #DirectSampleLayout reads) while rotation is #shared_source_mapping.rot. */
    copy_v2_v2(scd->init_sdim, br->stencil_dimension);
    copy_v2_v2(scd->init_spos, br->stencil_pos);
    scd->init_rot = br->material_paint->shared_source_mapping.rot;

    scd->dim_target = br->stencil_dimension;
    scd->rot_target = &br->material_paint->shared_source_mapping.rot;
    scd->pos_target = br->stencil_pos;

    sub_v2_v2v2(mdiff, scd->init_mouse, br->stencil_pos);
  }
  else {
    copy_v2_v2(scd->init_sdim, br->stencil_dimension);
    copy_v2_v2(scd->init_spos, br->stencil_pos);
    scd->init_rot = br->mtex.rot;

    scd->dim_target = br->stencil_dimension;
    scd->rot_target = &br->mtex.rot;
    scd->pos_target = br->stencil_pos;

    sub_v2_v2v2(mdiff, scd->init_mouse, br->stencil_pos);
  }

  scd->lenorig = len_v2(mdiff);

  scd->init_angle = atan2f(mdiff[1], mdiff[0]);
}

static wmOperatorStatus stencil_control_invoke(bContext *C, wmOperator *op, const wmEvent *event)
{
  Paint *paint = BKE_paint_get_active_from_context(C);
  Brush *br = BKE_paint_brush(paint);
  const float mvalf[2] = {float(event->mval[0]), float(event->mval[1])};
  ARegion *region = CTX_wm_region(C);
  StencilControlData *scd;
  int mask = RNA_enum_get(op->ptr, "texmode");

  if (mask) {
    if (br->mask_mtex.brush_map_mode != MTEX_MAP_MODE_STENCIL) {
      return OPERATOR_CANCELLED;
    }
  }
  else {
    if (!brush_primary_stencil_mapping(br)) {
      return OPERATOR_CANCELLED;
    }
  }

  scd = MEM_new_uninitialized<StencilControlData>(__func__);
  scd->mask = mask;
  scd->br = br;

  copy_v2_v2(scd->init_mouse, mvalf);

  stencil_set_target(scd);

  scd->mode = StencilControlMode(RNA_enum_get(op->ptr, "mode"));
  scd->launch_event = WM_userdef_event_type_from_keymap_type(event->type);
  scd->area_size[0] = region->winx;
  scd->area_size[1] = region->winy;

  op->customdata = scd;
  WM_event_add_modal_handler(C, op);

  return OPERATOR_RUNNING_MODAL;
}

static void stencil_restore(StencilControlData *scd)
{
  copy_v2_v2(scd->dim_target, scd->init_sdim);
  copy_v2_v2(scd->pos_target, scd->init_spos);
  *scd->rot_target = scd->init_rot;
}

static void stencil_control_cancel(bContext * /*C*/, wmOperator *op)
{
  StencilControlData *scd = static_cast<StencilControlData *>(op->customdata);
  stencil_restore(scd);
  MEM_delete(scd);
}

static void stencil_control_calculate(StencilControlData *scd, const int mval[2])
{
#define PIXEL_MARGIN 5

  float mdiff[2];
  const float mvalf[2] = {float(mval[0]), float(mval[1])};
  switch (scd->mode) {
    case STENCIL_TRANSLATE:
      sub_v2_v2v2(mdiff, mvalf, scd->init_mouse);
      add_v2_v2v2(scd->pos_target, scd->init_spos, mdiff);
      CLAMP(scd->pos_target[0],
            -scd->dim_target[0] + PIXEL_MARGIN,
            scd->area_size[0] + scd->dim_target[0] - PIXEL_MARGIN);

      CLAMP(scd->pos_target[1],
            -scd->dim_target[1] + PIXEL_MARGIN,
            scd->area_size[1] + scd->dim_target[1] - PIXEL_MARGIN);
      BKE_brush_tag_unsaved_changes(scd->br);

      break;
    case STENCIL_SCALE: {
      float len, factor;
      sub_v2_v2v2(mdiff, mvalf, scd->pos_target);
      len = len_v2(mdiff);
      factor = len / scd->lenorig;
      copy_v2_v2(mdiff, scd->init_sdim);
      if (scd->constrain_mode != STENCIL_CONSTRAINT_Y) {
        mdiff[0] = factor * scd->init_sdim[0];
      }
      if (scd->constrain_mode != STENCIL_CONSTRAINT_X) {
        mdiff[1] = factor * scd->init_sdim[1];
      }
      clamp_v2(mdiff, 5.0f, 10000.0f);
      copy_v2_v2(scd->dim_target, mdiff);
      BKE_brush_tag_unsaved_changes(scd->br);
      break;
    }
    case STENCIL_ROTATE: {
      float angle;
      sub_v2_v2v2(mdiff, mvalf, scd->pos_target);
      angle = atan2f(mdiff[1], mdiff[0]);
      angle = scd->init_rot + angle - scd->init_angle;
      if (angle < 0.0f) {
        angle += float(2 * M_PI);
      }
      if (angle > float(2 * M_PI)) {
        angle -= float(2 * M_PI);
      }
      *scd->rot_target = angle;
      BKE_brush_tag_unsaved_changes(scd->br);
      break;
    }
  }
#undef PIXEL_MARGIN
}

static wmOperatorStatus stencil_control_modal(bContext *C, wmOperator *op, const wmEvent *event)
{
  StencilControlData *scd = static_cast<StencilControlData *>(op->customdata);

  if (event->type == scd->launch_event && event->val == KM_RELEASE) {
    MEM_delete(scd);
    WM_event_add_notifier(C, NC_WINDOW, nullptr);
    return OPERATOR_FINISHED;
  }

  switch (event->type) {
    case MOUSEMOVE:
      stencil_control_calculate(scd, event->mval);
      break;
    case EVT_ESCKEY:
      if (event->val == KM_PRESS) {
        stencil_control_cancel(C, op);
        WM_event_add_notifier(C, NC_WINDOW, nullptr);
        return OPERATOR_CANCELLED;
      }
      break;
    case EVT_XKEY:
      if (event->val == KM_PRESS) {

        if (scd->constrain_mode == STENCIL_CONSTRAINT_X) {
          scd->constrain_mode = StencilConstraint(0);
        }
        else {
          scd->constrain_mode = STENCIL_CONSTRAINT_X;
        }

        stencil_control_calculate(scd, event->mval);
      }
      break;
    case EVT_YKEY:
      if (event->val == KM_PRESS) {
        if (scd->constrain_mode == STENCIL_CONSTRAINT_Y) {
          scd->constrain_mode = StencilConstraint(0);
        }
        else {
          scd->constrain_mode = STENCIL_CONSTRAINT_Y;
        }

        stencil_control_calculate(scd, event->mval);
      }
      break;
    default:
      break;
  }

  ED_region_tag_redraw(CTX_wm_region(C));

  return OPERATOR_RUNNING_MODAL;
}

static bool stencil_control_poll(bContext *C)
{
  PaintMode mode = BKE_paintmode_get_active_from_context(C);

  Paint *paint;
  Brush *br;

  if (!ed::sculpt_paint::paint_supports_texture(mode)) {
    return false;
  }

  paint = BKE_paint_get_active_from_context(C);
  br = BKE_paint_brush(paint);
  return (br && ed::sculpt_paint::paint_brush_uses_stencil(*br));
}

static void BRUSH_OT_stencil_control(wmOperatorType *ot)
{
  static const EnumPropertyItem stencil_control_items[] = {
      {STENCIL_TRANSLATE, "TRANSLATION", 0, "Translation", ""},
      {STENCIL_SCALE, "SCALE", 0, "Scale", ""},
      {STENCIL_ROTATE, "ROTATION", 0, "Rotation", ""},
      {0, nullptr, 0, nullptr, nullptr},
  };

  static const EnumPropertyItem stencil_texture_items[] = {
      {STENCIL_PRIMARY, "PRIMARY", 0, "Primary", ""},
      {STENCIL_SECONDARY, "SECONDARY", 0, "Secondary", ""},
      {0, nullptr, 0, nullptr, nullptr},
  };
  /* identifiers */
  ot->name = "Stencil Brush Control";
  ot->description = "Control the stencil brush";
  ot->idname = "BRUSH_OT_stencil_control";

  /* API callbacks. */
  ot->invoke = stencil_control_invoke;
  ot->modal = stencil_control_modal;
  ot->cancel = stencil_control_cancel;
  ot->poll = stencil_control_poll;

  /* flags */
  ot->flag = 0;

  PropertyRNA *prop;
  prop = RNA_def_enum(ot->srna, "mode", stencil_control_items, STENCIL_TRANSLATE, "Tool", "");
  RNA_def_property_flag(prop, PROP_HIDDEN | PROP_SKIP_SAVE);
  prop = RNA_def_enum(ot->srna, "texmode", stencil_texture_items, STENCIL_PRIMARY, "Tool", "");
  RNA_def_property_flag(prop, PROP_HIDDEN | PROP_SKIP_SAVE);
}

static wmOperatorStatus stencil_fit_image_aspect_exec(bContext *C, wmOperator *op)
{
  Paint *paint = BKE_paint_get_active_from_context(C);
  Brush *br = BKE_paint_brush(paint);
  bool use_scale = RNA_boolean_get(op->ptr, "use_scale");
  bool use_repeat = RNA_boolean_get(op->ptr, "use_repeat");
  bool do_mask = RNA_boolean_get(op->ptr, "mask");
  Tex *tex = nullptr;
  MTex *mtex = nullptr;
  MTex material_mtex_storage = {};
  if (br) {
    if (do_mask) {
      mtex = &br->mask_mtex;
    }
    else if (br->mtex.tex != nullptr) {
      mtex = &br->mtex;
    }
    else if (br->material_paint != nullptr) {
      const PaintModeSettings &mode_settings = CTX_data_tool_settings(C)->paint_mode;
      if (BKE_paint_material_preview_mtex_get(*br->material_paint,
                                              mode_settings,
                                              paint->visible_material_channels,
                                              material_mtex_storage))
      {
        mtex = &material_mtex_storage;
      }
    }
    tex = mtex != nullptr ? mtex->tex : nullptr;
  }

  if (tex && tex->type == TEX_IMAGE && tex->ima) {
    float aspx, aspy;
    Image *ima = tex->ima;
    float orig_area, stencil_area, factor;
    ED_image_get_uv_aspect(ima, nullptr, &aspx, &aspy);

    if (use_scale) {
      aspx *= mtex->size[0];
      aspy *= mtex->size[1];
    }

    if (use_repeat && tex->extend == TEX_REPEAT) {
      aspx *= tex->xrepeat;
      aspy *= tex->yrepeat;
    }

    orig_area = fabsf(aspx * aspy);

    if (do_mask) {
      stencil_area = fabsf(br->mask_stencil_dimension[0] * br->mask_stencil_dimension[1]);
    }
    else {
      stencil_area = fabsf(br->stencil_dimension[0] * br->stencil_dimension[1]);
    }

    factor = sqrtf(stencil_area / orig_area);

    if (do_mask) {
      br->mask_stencil_dimension[0] = fabsf(factor * aspx);
      br->mask_stencil_dimension[1] = fabsf(factor * aspy);
    }
    else {
      br->stencil_dimension[0] = fabsf(factor * aspx);
      br->stencil_dimension[1] = fabsf(factor * aspy);
    }
    BKE_brush_tag_unsaved_changes(br);
  }

  WM_event_add_notifier(C, NC_WINDOW, nullptr);

  return OPERATOR_FINISHED;
}

static void BRUSH_OT_stencil_fit_image_aspect(wmOperatorType *ot)
{
  /* identifiers */
  ot->name = "Image Aspect";
  ot->description =
      "When using an image texture, adjust the stencil size to fit the image aspect ratio";
  ot->idname = "BRUSH_OT_stencil_fit_image_aspect";

  /* API callbacks. */
  ot->exec = stencil_fit_image_aspect_exec;
  ot->poll = stencil_control_poll;

  /* flags */
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;

  RNA_def_boolean(ot->srna, "use_repeat", true, "Use Repeat", "Use repeat mapping values");
  RNA_def_boolean(ot->srna, "use_scale", true, "Use Scale", "Use texture scale values");
  RNA_def_boolean(
      ot->srna, "mask", false, "Modify Mask Stencil", "Modify either the primary or mask stencil");
}

static wmOperatorStatus stencil_reset_transform_exec(bContext *C, wmOperator *op)
{
  Paint *paint = BKE_paint_get_active_from_context(C);
  Brush *br = BKE_paint_brush(paint);
  bool do_mask = RNA_boolean_get(op->ptr, "mask");

  if (!br) {
    return OPERATOR_CANCELLED;
  }

  if (do_mask) {
    br->mask_stencil_pos[0] = 256;
    br->mask_stencil_pos[1] = 256;

    br->mask_stencil_dimension[0] = 256;
    br->mask_stencil_dimension[1] = 256;

    br->mask_mtex.rot = 0;
  }
  else {
    br->stencil_pos[0] = 256;
    br->stencil_pos[1] = 256;

    br->stencil_dimension[0] = 256;
    br->stencil_dimension[1] = 256;

    br->mtex.rot = 0;
  }

  BKE_brush_tag_unsaved_changes(br);
  WM_event_add_notifier(C, NC_WINDOW, nullptr);

  return OPERATOR_FINISHED;
}

static wmOperatorStatus material_paint_brush_ensure_exec(bContext *C, wmOperator *op)
{
  Paint *paint = BKE_paint_get_active_from_context(C);
  Brush *brush = paint ? BKE_paint_brush(paint) : nullptr;
  if (brush == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "No active paint brush");
    return OPERATOR_CANCELLED;
  }
  BKE_brush_material_paint_ensure(brush);

  /* #BKE_brush_material_paint_ensure seeds Base Color to white because it has no #Paint to resolve
   * the effective (unified or per-brush) color from. Pull the current color in here, otherwise the
   * Base Color swatch contradicts the brush's own color swatch until the user next edits it. */
  BKE_brush_material_paint_base_color_sync_to_channel(paint, brush);

  /* Sync after the channel settings exist, so the paired editor adopts a brush that is already set
   * up. No-op when sync is off or the canvas is not Material. */
  BKE_paint_material_brush_sync(CTX_data_scene(C), paint);

  WM_event_add_notifier(C, NC_BRUSH | NA_EDITED, brush);
  return OPERATOR_FINISHED;
}

/**
 * Make the active brush local when it is a linked asset, returning the brush to configure.
 *
 * A linked ID may not reference a local one (#BKE_id_can_use_id, which #RNA_property_pointer_poll
 * enforces for the UI), so a linked brush cannot be given a local source #Material -- local
 * materials are not even offered in the selector. The restriction is not cosmetic: brushes live
 * outside memfile undo, whose pointer remap skips linked IDs, so such a reference would dangle
 * after an undo step and could not be written to the .blend. Same reasoning, and same remedy, as
 * #brush_ensure_local_for_texture in `image_grid_ops.cc`.
 *
 * \return the new local copy, or \a brush unchanged when it is already local.
 */
static Brush *material_paint_brush_ensure_local(bContext *C,
                                                Paint *paint,
                                                Brush &brush,
                                                ReportList *reports)
{
  if (!ID_IS_LINKED(&brush)) {
    return &brush;
  }

  Main &bmain = *CTX_data_main(C);
  Brush *local_brush = id_cast<Brush *>(bke::asset_edit_id_ensure_local(bmain, brush.id));
  if (local_brush == nullptr || local_brush == &brush) {
    return &brush;
  }

  /* Plain #BKE_paint_brush_set rather than the `_synced` variant: this is the same brush made
   * local, not a user-facing brush switch, so running the PBR preset snapshot/apply round trip
   * would only risk clobbering the very state being carried over. Matches the texture path. */
  if (paint != nullptr) {
    BKE_paint_brush_set(paint, local_brush);
    /* The tool brush bindings, not #Paint.brush, are what re-activates a brush on entering the
     * mode again. Without this the linked asset comes back on the next mode change and takes the
     * source mode with it, which #BKE_paint_brush_set alone does not prevent. */
    WM_toolsystem_brush_bindings_update_from_active(C, paint);
  }
  /* Reported rather than done silently: the active brush is being swapped for a copy, which the
   * user would otherwise only notice later by the missing library icon. */
  BKE_reportf(reports,
              RPT_INFO,
              "Brush \"%s\" made local: a linked brush cannot reference a source material",
              local_brush->id.name + 2);
  return local_brush;
}

/**
 * Ensure the material-paint sub-struct exists and store \a source_mode in it.
 *
 * Kept separate from #material_paint_source_changed because the order matters: assigning
 * #BrushMaterialPaint.source_material runs an update callback that only starts the bake once the
 * brush already reads from a material, so the mode has to be in place first.
 */
static void material_paint_source_mode_set(Brush *brush, const int source_mode)
{
  BKE_brush_material_paint_ensure(brush);
  brush->material_paint->source_mode = char(source_mode);
}

/**
 * Shared tail for operators that change the material paint source.
 *
 * Snapshots the scene-side preset (so the change survives re-activation and undo), syncs the
 * paired editor, and tags the brush. Call after every part of the source is in place.
 */
static void material_paint_source_changed(bContext *C, Paint *paint, Brush *brush)
{
  Scene *scene = CTX_data_scene(C);
  /* The scene-side preset is what #paint_brush_update_from_asset_reference applies when the brush
   * is re-activated -- on re-entering the mode, or after an undo step restores the scene. Leaving
   * it stale is what silently put the brush back on Maps. */
  if (scene != nullptr) {
    BKE_paint_material_brush_preset_snapshot(*scene, *brush);
  }

  /* Same reasoning as #material_paint_brush_ensure_exec: the paired editor must not be left on a
   * different source mode. No-op when sync is off or the canvas is not Material. */
  BKE_paint_material_brush_sync(scene, paint);

  BKE_brush_tag_unsaved_changes(brush);
  WM_event_add_notifier(C, NC_BRUSH | NA_EDITED, brush);
}

static wmOperatorStatus material_paint_source_mode_set_exec(bContext *C, wmOperator *op)
{
  Paint *paint = BKE_paint_get_active_from_context(C);
  Brush *brush = paint ? BKE_paint_brush(paint) : nullptr;
  if (brush == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "No active paint brush");
    return OPERATOR_CANCELLED;
  }

  const int mode = RNA_enum_get(op->ptr, "mode");
  if (mode == BRUSH_MATERIAL_PAINT_SOURCE_MATERIAL) {
    /* Before the mode is stored, so the panel that draws next already has a brush whose selector
     * can list local materials. */
    brush = material_paint_brush_ensure_local(C, paint, *brush, op->reports);
  }

  material_paint_source_mode_set(brush, mode);
  material_paint_source_changed(C, paint, brush);
  return OPERATOR_FINISHED;
}

static wmOperatorStatus material_paint_source_material_set_exec(bContext *C, wmOperator *op)
{
  Main &bmain = *CTX_data_main(C);
  Paint *paint = BKE_paint_get_active_from_context(C);
  Brush *brush = paint ? BKE_paint_brush(paint) : nullptr;
  if (brush == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "No active paint brush");
    return OPERATOR_CANCELLED;
  }

  Material *ma = id_cast<Material *>(
      WM_operator_properties_id_lookup_from_name_or_session_uid(&bmain, op->ptr, ID_MA));
  if (ma == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "No material specified");
    return OPERATOR_CANCELLED;
  }

  if (ID_IS_LINKED(&ma->id)) {
    BKE_report(op->reports,
               RPT_ERROR,
               "Linked material cannot be used as a brush source; append it first");
    return OPERATOR_CANCELLED;
  }

  brush = material_paint_brush_ensure_local(C, paint, *brush, op->reports);
  /* #material_paint_brush_ensure_local hands the linked brush back when localization fails; a
   * linked brush must never end up owning a local material reference. */
  if (ID_IS_LINKED(&brush->id)) {
    BKE_report(op->reports,
               RPT_ERROR,
               "Linked brush cannot reference a source material; make it local first");
    return OPERATOR_CANCELLED;
  }

  material_paint_source_mode_set(brush, BRUSH_MATERIAL_PAINT_SOURCE_MATERIAL);

  /* Assigned through RNA rather than by hand: #BrushMaterialPaint.source_material is
   * #PROP_ID_REFCOUNT, and its update callback is what notifies and starts the bake. */
  PointerRNA mp_ptr = RNA_pointer_create_id_subdata(
      brush->id, RNA_BrushMaterialPaint, brush->material_paint);
  PropertyRNA *prop = RNA_struct_find_property(&mp_ptr, "source_material");
  RNA_property_pointer_set(&mp_ptr, prop, RNA_id_pointer_create(&ma->id), nullptr);
  RNA_property_update(C, &mp_ptr, prop);

  /* Only now that the material is in place: the snapshot copies the whole #BrushMaterialPaint
   * into the scene-side preset, so taking it any earlier would store a preset without the
   * material and silently drop it when the brush is re-activated. */
  material_paint_source_changed(C, paint, brush);

  /* Both IDs are guaranteed local by the checks above, so the step is always undoable. */
  ED_undo_push(C, "Assign Material to Brush");

  return OPERATOR_FINISHED;
}

/** "Use as Brush Source" from the Stack Outliner: a layered material and one of its rows. */
static wmOperatorStatus brush_layer_source_assign_from_stack_exec(bContext *C, wmOperator *op)
{
  Main &bmain = *CTX_data_main(C);
  Paint *paint = BKE_paint_get_active_from_context(C);
  Brush *brush = paint != nullptr ? BKE_paint_brush(paint) : nullptr;
  if (brush == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "No active paint brush");
    return OPERATOR_CANCELLED;
  }

  Material *ma = id_cast<Material *>(
      WM_operator_properties_id_lookup_from_name_or_session_uid(&bmain, op->ptr, ID_MA));
  if (ma == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "No material specified");
    return OPERATOR_CANCELLED;
  }
  if (!BKE_paint_layers_is_layered(*ma)) {
    BKE_report(op->reports, RPT_ERROR, "The material is not a layered material");
    return OPERATOR_CANCELLED;
  }
  if (ID_IS_LINKED(&ma->id)) {
    BKE_report(op->reports,
               RPT_ERROR,
               "Linked material cannot be used as a brush source; append it first");
    return OPERATOR_CANCELLED;
  }

  char marker_str[UUID_STRING_SIZE];
  RNA_string_get(op->ptr, "marker", marker_str);
  bUUID marker;
  MaterialPaintLayer *source_row = nullptr;
  if (BLI_uuid_parse_string(&marker, marker_str)) {
    source_row = BKE_paint_layers_find(*ma, marker);
  }
  if (source_row == nullptr || BKE_paint_layers_owner_list(*ma, *source_row) == nullptr) {
    BKE_report(op->reports,
               RPT_ERROR,
               "The stack row no longer exists, or is a correction or mask item");
    return OPERATOR_CANCELLED;
  }

  brush = material_paint_brush_ensure_local(C, paint, *brush, op->reports);
  if (ID_IS_LINKED(&brush->id)) {
    BKE_report(op->reports,
               RPT_ERROR,
               "Linked brush cannot reference a source material; make it local first");
    return OPERATOR_CANCELLED;
  }
  BKE_brush_material_paint_ensure(brush);

  PointerRNA mp_ptr = RNA_pointer_create_id_subdata(
      brush->id, RNA_BrushMaterialPaint, brush->material_paint);
  PropertyRNA *prop = RNA_struct_find_property(&mp_ptr, "source_mode");
  RNA_property_enum_set(&mp_ptr, prop, BRUSH_MATERIAL_PAINT_SOURCE_MATERIAL);
  prop = RNA_struct_find_property(&mp_ptr, "material_source_kind");
  RNA_property_enum_set(&mp_ptr, prop, BRUSH_MATERIAL_PAINT_MATERIAL_SOURCE_LAYER);
  prop = RNA_struct_find_property(&mp_ptr, "layer_source_scope");
  RNA_property_enum_set(&mp_ptr, prop, BRUSH_MATERIAL_PAINT_LAYER_SOURCE_SCOPE_ROW);
  /* The owner through RNA because it is #PROP_ID_REFCOUNT; its update also drops a marker that
   * does not resolve in this stack. The marker goes in afterwards, so it survives. */
  prop = RNA_struct_find_property(&mp_ptr, "source_layer_owner");
  RNA_property_pointer_set(&mp_ptr, prop, RNA_id_pointer_create(&ma->id), nullptr);
  RNA_property_update(C, &mp_ptr, prop);
  prop = RNA_struct_find_property(&mp_ptr, "source_layer_marker");
  RNA_property_string_set(&mp_ptr, prop, marker_str);
  RNA_property_update(C, &mp_ptr, prop);

  material_paint_source_changed(C, paint, brush);
  ED_undo_push(C, "Use as Brush Source");
  return OPERATOR_FINISHED;
}

static bool brush_layer_source_assign_from_stack_poll(bContext *C)
{
  Paint *paint = BKE_paint_get_active_from_context(C);
  return paint != nullptr && BKE_paint_brush(paint) != nullptr;
}

/** Update Now for a Layer source: start the current bake without waiting out the debounce. */
static wmOperatorStatus brush_layer_source_update_exec(bContext *C, wmOperator *op)
{
  Paint *paint = BKE_paint_get_active_from_context(C);
  Brush *brush = paint != nullptr ? BKE_paint_brush(paint) : nullptr;
  if (brush == nullptr || brush->material_paint == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "No active material paint brush");
    return OPERATOR_CANCELLED;
  }
  BrushMaterialPaint &brush_paint = *brush->material_paint;
  if (!BKE_paint_material_source_is_layer(brush_paint) || brush_paint.source_layer_owner == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "No Layer material source is selected");
    return OPERATOR_CANCELLED;
  }
  if (brush_paint.layer_source_scope == BRUSH_MATERIAL_PAINT_LAYER_SOURCE_SCOPE_ROW) {
    MaterialPaintLayer *row = BLI_uuid_is_nil(brush_paint.source_layer_marker) ?
                                   nullptr :
                                   BKE_paint_layers_find(*brush_paint.source_layer_owner,
                                                         brush_paint.source_layer_marker);
    if (row == nullptr ||
        BKE_paint_layers_owner_list(*brush_paint.source_layer_owner, *row) == nullptr)
    {
      BKE_report(op->reports, RPT_ERROR, "No stack row is selected as the source");
      return OPERATOR_CANCELLED;
    }
  }

  ed::brush_layer_source::brush_layer_source_bake_update_now(*CTX_data_main(C), *brush);
  WM_event_add_notifier(C, NC_BRUSH | NA_EDITED, brush);
  return OPERATOR_FINISHED;
}

static bool brush_layer_source_update_poll(bContext *C)
{
  Paint *paint = BKE_paint_get_active_from_context(C);
  Brush *brush = paint != nullptr ? BKE_paint_brush(paint) : nullptr;
  return brush != nullptr && brush->material_paint != nullptr &&
         BKE_paint_material_source_is_layer(*brush->material_paint);
}

/** Invert one stack layer's channel constant, addressed by the layer's UUID marker. */
static wmOperatorStatus material_layer_channel_value_invert(bContext *C, wmOperator *op)
{
  Material *ma = BKE_paint_layers_active_material_get(CTX_data_active_object(C));
  char marker_str[UUID_STRING_SIZE];
  RNA_string_get(op->ptr, "marker", marker_str);
  bUUID marker;
  if (ma == nullptr || !BLI_uuid_parse_string(&marker, marker_str)) {
    BKE_report(op->reports, RPT_ERROR, "No layered material or paint layer");
    return OPERATOR_CANCELLED;
  }
  MaterialPaintLayer *layer = BKE_paint_layers_find(*ma, marker);
  const eMaterialPaintChannel channel_id = eMaterialPaintChannel(RNA_enum_get(op->ptr, "channel"));
  if (layer == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "Paint layer not found");
    return OPERATOR_CANCELLED;
  }
  for (const MaterialPaintLayerChannel &record : Span(layer->channels, layer->channels_num)) {
    if (record.channel != channel_id) {
      continue;
    }
    const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(channel_id);
    float value[4];
    copy_v4_v4(value, record.value);
    value[0] = BKE_paint_material_value_invert(info.value_min, info.value_max, value[0]);
    BKE_paint_layers_channel_set_value(*ma, layer, channel_id, value);
    return OPERATOR_FINISHED;
  }
  BKE_report(op->reports, RPT_ERROR, "Layer has no such channel");
  return OPERATOR_CANCELLED;
}

static wmOperatorStatus material_channel_value_invert_exec(bContext *C, wmOperator *op)
{
  if (RNA_struct_property_is_set(op->ptr, "marker")) {
    return material_layer_channel_value_invert(C, op);
  }
  Paint *paint = BKE_paint_get_active_from_context(C);
  Brush *brush = paint ? BKE_paint_brush(paint) : nullptr;
  if (brush == nullptr || brush->material_paint == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "No active material paint brush");
    return OPERATOR_CANCELLED;
  }

  const eMaterialPaintChannel channel_id = eMaterialPaintChannel(RNA_enum_get(op->ptr, "channel"));
  BrushMaterialPaintChannel &channel = brush->material_paint->channels[channel_id];

  const Scene *scene = CTX_data_scene(C);
  const PaintModeSettings &mode_settings = scene->toolsettings->paint_mode;
  const float2 range = BKE_paint_material_channel_range(mode_settings, channel_id);
  channel.value[0] = BKE_paint_material_value_invert(range[0], range[1], channel.value[0]);

  BKE_brush_tag_unsaved_changes(brush);
  WM_event_add_notifier(C, NC_BRUSH | NA_EDITED, brush);
  return OPERATOR_FINISHED;
}

/** Operator-only choice next to #ePaintLayerTargetMode: not a stored mode, resolved on exec. */
static constexpr int LAYER_TARGET_MODE_TOGGLE = 2;

static const EnumPropertyItem layer_target_mode_set_items[] = {
    {PAINT_LAYER_TARGET_CONTENT, "CONTENT", 0, "Content", "Paint the active layer's content"},
    {PAINT_LAYER_TARGET_MASK, "MASK", 0, "Mask", "Paint the active layer's mask"},
    {LAYER_TARGET_MODE_TOGGLE, "TOGGLE", 0, "Toggle", "Switch between content and mask"},
    {0, nullptr, 0, nullptr, nullptr},
};

static bool layer_target_mode_set_poll(bContext *C)
{
  Material *ma = BKE_paint_layers_active_material_get(CTX_data_active_object(C));
  return ma != nullptr && BKE_paint_layers_active_layer_get(*ma) != nullptr &&
         CTX_data_scene(C) != nullptr;
}

static wmOperatorStatus layer_target_mode_set_exec(bContext *C, wmOperator *op)
{
  Scene *scene = CTX_data_scene(C);
  Object *ob = CTX_data_active_object(C);
  Material *ma = BKE_paint_layers_active_material_get(ob);
  MaterialPaintLayer *layer = (ma != nullptr) ? BKE_paint_layers_active_layer_get(*ma) : nullptr;
  if (scene == nullptr || layer == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "No active paint layer");
    return OPERATOR_CANCELLED;
  }
  PaintModeSettings &mode_settings = scene->toolsettings->paint_mode;
  const int requested = RNA_enum_get(op->ptr, "mode");
  ePaintLayerTargetMode mode = ePaintLayerTargetMode(requested);
  if (requested == LAYER_TARGET_MODE_TOGGLE) {
    mode = (mode_settings.layer_target_mode == PAINT_LAYER_TARGET_MASK) ?
               PAINT_LAYER_TARGET_CONTENT :
               PAINT_LAYER_TARGET_MASK;
  }

  /* A row entered into Mask mode without a mask gets one that hides nothing, so the mode is never
   * a state in which strokes silently go nowhere. */
  if (mode == PAINT_LAYER_TARGET_MASK && BKE_paint_layers_mask_base(*layer) == nullptr) {
    if (BKE_paint_layers_mask_add(*ma, layer, 1.0f) == nullptr) {
      BKE_report(op->reports, RPT_ERROR, "Cannot add a mask to the active paint layer");
      return OPERATOR_CANCELLED;
    }
    /* The mask's map is made together with the mask: a first stroke into a mapless mask would
     * create it and regenerate the graph before it can write. Filled with the constant, so the
     * coverage reads the same before and after. The slots pick it up in the refresh below. The
     * paint-side `paint_layers_mask_base_map_prepare` is not used here: its own refresh would
     * resolve the slots against the target this operator is about to leave. */
    BKE_paint_layers_mask_base_map_ensure(
        *CTX_data_main(C), *ma, *layer, mode_settings.new_channel_image_size);
  }
  const bool leaving_mask = mode_settings.layer_target_mode == PAINT_LAYER_TARGET_MASK &&
                            mode != PAINT_LAYER_TARGET_MASK;
  Paint *paint = BKE_paint_get_active_from_context(C);
  if (paint != nullptr) {
    /* Puts the Mask brush in hand on the way in and the remembered content brush on the way out. */
    BKE_paint_material_layer_target_mode_set(
        *CTX_data_main(C), *scene, *paint, mode_settings, mode);
  }
  else {
    mode_settings.layer_target_mode = int8_t(mode);
  }
  if (leaving_mask && paint != nullptr && paint->brush != nullptr) {
    /* The restored content brush may belong to another tool, so that tool becomes active too. */
    WM_toolsystem_activate_brush_and_tool(C, paint, paint->brush);
  }
  /* Choosing a paint target (Mask or content) ends object-mask editing. */
  if (mode_settings.layer_object_mask_edit != 0) {
    mode_settings.layer_object_mask_edit = 0;
    WM_event_add_notifier(C, NC_SPACE | ND_SPACE_PROPERTIES, nullptr);
  }

  /* The slots are what a projection stroke reads: they are the mask's map now, or the row's. */
  BKE_texpaint_slots_refresh_object(scene, ob);
  WM_event_add_notifier(C, NC_SCENE | ND_TOOLSETTINGS, scene);
  WM_event_add_notifier(C, NC_MATERIAL | ND_SHADING, ma);
  return OPERATOR_FINISHED;
}

void PAINT_OT_layer_target_mode_set(wmOperatorType *ot)
{
  ot->name = "Set Layer Target";
  ot->idname = "PAINT_OT_layer_target_mode_set";
  ot->description =
      "Choose whether a layered material's stroke paints the active layer's content or its mask";
  ot->exec = layer_target_mode_set_exec;
  ot->poll = layer_target_mode_set_poll;
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;
  ot->prop = RNA_def_enum(ot->srna,
                          "mode",
                          layer_target_mode_set_items,
                          PAINT_LAYER_TARGET_CONTENT,
                          "Mode",
                          "Target to switch to");
}

/** The Material row whose source the properties editor wants to make editable. */
static MaterialPaintLayer *paint_layer_source_make_local_layer(bContext *C, Material **r_ma)
{
  Object *ob = CTX_data_active_object(C);
  Material *ma = BKE_paint_layers_active_material_get(ob);
  /* An active mask correction is asked for itself: the active layer answers its row. */
  MaterialPaintLayer *layer = nullptr;
  if (ma != nullptr) {
    layer = BKE_paint_layers_active_mask_item_get(*ma);
    if (layer == nullptr || !BKE_paint_layers_material_source_can_make_local(*ma, layer)) {
      layer = BKE_paint_layers_active_layer_get(*ma);
    }
  }
  if (ma == nullptr || layer == nullptr ||
      !BKE_paint_layers_material_source_can_make_local(*ma, layer))
  {
    return nullptr;
  }
  if (r_ma != nullptr) {
    *r_ma = ma;
  }
  return layer;
}

static bool paint_layer_source_make_local_poll(bContext *C)
{
  return paint_layer_source_make_local_layer(C, nullptr) != nullptr;
}

static wmOperatorStatus paint_layer_source_make_local_exec(bContext *C, wmOperator *op)
{
  Material *ma = nullptr;
  MaterialPaintLayer *layer = paint_layer_source_make_local_layer(C, &ma);
  if (layer == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "The active Material layer or correction has no linked source to make local");
    return OPERATOR_CANCELLED;
  }
  Material *local = BKE_paint_layers_material_source_make_local(*CTX_data_main(C), *ma, layer);
  if (local == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "The source material could not be made local");
    return OPERATOR_CANCELLED;
  }
  /* The row, the properties tab that shows the source's nodes and the source itself all changed. */
  WM_event_add_notifier(C, NC_MATERIAL | ND_SHADING, ma);
  WM_event_add_notifier(C, NC_MATERIAL | ND_SHADING, local);
  WM_event_add_notifier(C, NC_SPACE | ND_SPACE_PROPERTIES, nullptr);
  return OPERATOR_FINISHED;
}

void PAINT_OT_layer_source_make_local(wmOperatorType *ot)
{
  ot->name = "Make Source Material Local";
  ot->idname = "PAINT_OT_layer_source_make_local";
  ot->description =
      "Make the material the active Material layer or correction reads local to this file, so it can be edited";

  ot->exec = paint_layer_source_make_local_exec;
  ot->poll = paint_layer_source_make_local_poll;

  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;
}

/* -------------------------------------------------------------------- */
/** \name Stack layer copy and paste
 *
 * The 3D viewport's Ctrl+C / Ctrl+V while a material paint brush is active act on the stack layer
 * being worked on, not on the objects: they are the viewport's side of the Outliner's Stack Layers
 * copy and paste. The clipboard names a row by its marker, so a paste duplicates it through the same
 * description edits the Outliner uses, and a folder carries what it holds.
 * \{ */

namespace {

struct StackLayerClipboard {
  /** #ID.session_uid of the material the row belongs to; 0 when nothing was copied. */
  uint32_t material_uid = 0;
  bUUID marker = {};
  /** The row's mask was copied rather than the row itself. */
  bool is_mask = false;
};

StackLayerClipboard stack_layer_clipboard;

}  // namespace

/** A material paint brush is the active one, and its material has a layer being worked on. */
static bool stack_layer_clipboard_poll(bContext *C)
{
  Paint *paint = BKE_paint_get_active_from_context(C);
  Brush *brush = (paint != nullptr) ? BKE_paint_brush(paint) : nullptr;
  if (brush == nullptr || brush->material_paint == nullptr) {
    return false;
  }
  return layer_target_mode_set_poll(C);
}

static bool stack_layer_paste_poll(bContext *C)
{
  if (stack_layer_clipboard.material_uid == 0 || !stack_layer_clipboard_poll(C)) {
    return false;
  }
  /* A paste adds a row: like the Outliner's paste, it is a stack edit and Frozen refuses it. */
  Material *ma = BKE_paint_layers_active_material_get(CTX_data_active_object(C));
  return ma != nullptr && BKE_paint_layers_edit_allowed(*ma);
}

static wmOperatorStatus stack_layer_copy_exec(bContext *C, wmOperator *op)
{
  Scene *scene = CTX_data_scene(C);
  Material *ma = BKE_paint_layers_active_material_get(CTX_data_active_object(C));
  MaterialPaintLayer *layer = (ma != nullptr) ? BKE_paint_layers_active_layer_get(*ma) : nullptr;
  if (layer == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "No active paint layer");
    return OPERATOR_CANCELLED;
  }
  /* While the mask is what is being painted, the mask is what is copied. A correction has none of
   * its own, so it is always copied as itself. */
  const bool mask_target = scene->toolsettings->paint_mode.layer_target_mode ==
                               PAINT_LAYER_TARGET_MASK &&
                           layer->role != MA_PAINT_LAYER_ROLE_EFFECT &&
                           BKE_paint_layers_mask_base(*layer) != nullptr;
  /* A mask correction answers its layer as the active row, so it is asked for by its own marker:
   * it is what the user selected, and what a paste onto another layer's mask has to carry. */
  const MaterialPaintLayer *item = BKE_paint_layers_active_mask_item_get(*ma);
  stack_layer_clipboard.material_uid = ma->id.session_uid;
  stack_layer_clipboard.marker = (item != nullptr) ? item->marker : layer->marker;
  stack_layer_clipboard.is_mask = mask_target && item == nullptr;
  BKE_reportf(op->reports,
              RPT_INFO,
              "Copied %s",
              (item != nullptr) ? item->name :
              mask_target       ? "the mask" :
                                  layer->name);
  return OPERATOR_FINISHED;
}

static wmOperatorStatus stack_layer_paste_exec(bContext *C, wmOperator *op)
{
  Main *bmain = CTX_data_main(C);
  Scene *scene = CTX_data_scene(C);
  Object *ob = CTX_data_active_object(C);
  Material *ma = BKE_paint_layers_active_material_get(ob);
  MaterialPaintLayer *anchor = (ma != nullptr) ? BKE_paint_layers_active_layer_get(*ma) : nullptr;
  if (anchor == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "No active paint layer");
    return OPERATOR_CANCELLED;
  }
  /* A paste makes a new row the active one: a live Curve Patch session refuses that switch before
   * anything is created, so the tool and the target mode below never describe a row the paste did
   * not activate. */
  if (!ed::sculpt_paint::curve_patch_layer_row_switch_prepare(*C)) {
    return OPERATOR_CANCELLED;
  }
  MaterialPaintLayer *source = (ma->id.session_uid == stack_layer_clipboard.material_uid) ?
                                   BKE_paint_layers_find(*ma, stack_layer_clipboard.marker) :
                                   nullptr;
  if (source == nullptr) {
    BKE_report(op->reports, RPT_INFO, "The copied layer is not in this material any more");
    return OPERATOR_CANCELLED;
  }

  if (ELEM(source->role, MA_PAINT_LAYER_ROLE_EFFECT, MA_PAINT_LAYER_ROLE_MASK_ITEM)) {
    /* A correction or a mask item goes onto the layer that is active, whichever layer it was copied
     * from: a mask item lays over that layer's base mask, a content correction over its colour. */
    MaterialPaintLayer *target = anchor;
    if (MaterialPaintLayer *owner = BKE_paint_layers_correction_owner(*ma, *anchor)) {
      target = owner;
    }
    MaterialPaintLayer *copy = BKE_paint_layers_correction_paste(*bmain, *ma, *source, target);
    if (copy == nullptr) {
      BKE_report(op->reports, RPT_INFO, "Could not paste the correction onto this layer");
      return OPERATOR_CANCELLED;
    }
    ed::sculpt_paint::paint_stack_active_row_set(*C, *ma, copy->marker);
    /* The pasted correction is the row the stack shows: follow it with the Projection Frame tool,
     * like a stack row click does. */
    ed::sculpt_paint::projection::ED_paint_projection_frame_tool_activate_if_needed(C, *ma, copy);
    const ePaintLayerTargetMode pasted_mode = (copy->role == MA_PAINT_LAYER_ROLE_MASK_ITEM) ?
                                                  PAINT_LAYER_TARGET_MASK :
                                                  PAINT_LAYER_TARGET_CONTENT;
    if (Paint *paint = BKE_paint_get_active_from_context(C)) {
      BKE_paint_material_layer_target_mode_set(
          *bmain, *scene, *paint, scene->toolsettings->paint_mode, pasted_mode);
    }
    else {
      scene->toolsettings->paint_mode.layer_target_mode = int8_t(pasted_mode);
    }
  }
  else if (stack_layer_clipboard.is_mask) {
    /* A correction is not a row of the stack and has no mask to replace: paste onto its layer. */
    MaterialPaintLayer *target = anchor;
    if (MaterialPaintLayer *owner = BKE_paint_layers_correction_owner(*ma, *anchor)) {
      target = owner;
    }
    if (!BKE_paint_layers_mask_copy(*bmain, *ma, *source, *target)) {
      BKE_report(op->reports, RPT_INFO, "Could not paste the mask onto this layer");
      return OPERATOR_CANCELLED;
    }
  }
  else {
    MaterialPaintLayer *copy = BKE_paint_layers_duplicate(*bmain, *ma, source);
    if (copy == nullptr) {
      BKE_report(op->reports, RPT_INFO, "Could not paste the copied layer");
      return OPERATOR_CANCELLED;
    }
    /* The copy lands above the active layer, as the Outliner's paste puts it; where that cannot be
     * (a correction onto a folder), it stays beside the one it was copied from. */
    if (anchor != copy) {
      BKE_paint_layers_edit_move(*ma, *copy, anchor, PaintLayerPlace::Above);
    }
    ed::sculpt_paint::paint_stack_active_row_set(*C, *ma, copy->marker);
    /* The pasted copy is the row the stack shows, and it keeps the copied row's projection: a
     * duplicate of a volume row brings the Projection Frame tool with it, like a stack row click
     * does. */
    ed::sculpt_paint::projection::ED_paint_projection_frame_tool_activate_if_needed(C, *ma, copy);
  }

  BKE_texpaint_slots_refresh_object(scene, ob);
  WM_event_add_notifier(C, NC_MATERIAL | ND_SHADING, ma);
  return OPERATOR_FINISHED;
}

void PAINT_OT_stack_layer_copy(wmOperatorType *ot)
{
  ot->name = "Copy Stack Layer";
  ot->idname = "PAINT_OT_stack_layer_copy";
  ot->description =
      "Copy the active stack layer (its mask while the mask is being painted) to the Stack Layers "
      "clipboard";
  ot->exec = stack_layer_copy_exec;
  ot->poll = stack_layer_clipboard_poll;
}

void PAINT_OT_stack_layer_paste(wmOperatorType *ot)
{
  ot->name = "Paste Stack Layer";
  ot->idname = "PAINT_OT_stack_layer_paste";
  ot->description = "Paste the copied stack layer above the active layer";
  ot->exec = stack_layer_paste_exec;
  ot->poll = stack_layer_paste_poll;
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;
}

/** \} */

void PAINT_OT_material_channel_value_invert(wmOperatorType *ot)
{
  ot->name = "Invert Value";
  ot->idname = "PAINT_OT_material_channel_value_invert";
  ot->description = "Invert this channel's value within its range (min + max - value)";
  ot->exec = material_channel_value_invert_exec;
  ot->poll = ED_operator_object_active_editable;
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;

  ot->prop = RNA_def_enum(ot->srna,
                          "channel",
                          rna_enum_material_paint_channel_items,
                          PAINT_MATERIAL_CHANNEL_METALLIC,
                          "Channel",
                          "Material paint channel to invert");

  /* Set by the layer panel: inverts that stack layer's channel instead of the brush's. */
  PropertyRNA *prop = RNA_def_string(
      ot->srna, "marker", nullptr, UUID_STRING_SIZE, "Layer", "UUID marker of a paint layer");
  RNA_def_property_flag(prop, PROP_HIDDEN | PROP_SKIP_SAVE);
}

static wmOperatorStatus material_channel_source_clear_exec(bContext *C, wmOperator *op)
{
  Paint *paint = BKE_paint_get_active_from_context(C);
  Brush *brush = paint ? BKE_paint_brush(paint) : nullptr;
  if (brush == nullptr || brush->material_paint == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "No active material paint brush");
    return OPERATOR_CANCELLED;
  }

  const eMaterialPaintChannel channel_id = eMaterialPaintChannel(RNA_enum_get(op->ptr, "channel"));
  BrushMaterialPaintChannel &channel = brush->material_paint->channels[channel_id];

  /* Drop the whole Tex, not just its image: this also recovers a source left in a broken state
   * (e.g. its image was deleted from Main), which the source_image pointer alone cannot express
   * since it already reads as unset. */
  if (channel.source_mtex.tex != nullptr) {
    id_us_min(&channel.source_mtex.tex->id);
    channel.source_mtex.tex = nullptr;
  }

  BKE_brush_tag_unsaved_changes(brush);
  WM_event_add_notifier(C, NC_BRUSH | NA_EDITED, brush);
  return OPERATOR_FINISHED;
}

/** The Mask texture belongs to the active paint brush, not to the active object. */
static bool mask_texture_clear_poll(bContext *C)
{
  Paint *paint = BKE_paint_get_active_from_context(C);
  return paint != nullptr && BKE_paint_brush(paint) != nullptr;
}

static wmOperatorStatus mask_texture_clear_exec(bContext *C, wmOperator *op)
{
  Paint *paint = BKE_paint_get_active_from_context(C);
  Brush *brush = paint ? BKE_paint_brush(paint) : nullptr;
  if (brush == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "No active paint brush");
    return OPERATOR_CANCELLED;
  }

  /* Drop the whole Tex, not just its image: this also recovers a broken image texture (its image
   * was deleted from Main) and clears a procedural texture, neither of which the image-wrapping
   * browser row can express unsetting on its own. */
  if (brush->mask_mtex.tex != nullptr) {
    id_us_min(&brush->mask_mtex.tex->id);
    brush->mask_mtex.tex = nullptr;
  }

  BKE_brush_tag_unsaved_changes(brush);
  /* The cursor overlay caches the mask texture it previews. */
  BKE_paint_invalidate_overlay_all();
  WM_event_add_notifier(C, NC_BRUSH | NA_EDITED, brush);
  return OPERATOR_FINISHED;
}

void PAINT_OT_mask_texture_clear(wmOperatorType *ot)
{
  ot->name = "Clear Mask Texture";
  ot->idname = "PAINT_OT_mask_texture_clear";
  ot->description = "Remove the brush's Mask texture";
  ot->exec = mask_texture_clear_exec;
  ot->poll = mask_texture_clear_poll;
  /* Not registered: this is a picker button, so the redo panel it would raise is noise. */
  ot->flag = OPTYPE_UNDO | OPTYPE_INTERNAL;
}

void PAINT_OT_material_channel_source_clear(wmOperatorType *ot)
{
  ot->name = "Clear Source";
  ot->idname = "PAINT_OT_material_channel_source_clear";
  ot->description = "Remove this channel's source texture, including one left in a broken state";
  ot->exec = material_channel_source_clear_exec;
  ot->poll = ED_operator_object_active_editable;
  /* Not registered: this is a picker button, so the redo panel it would raise ("Adjust Last
   * Operation") is noise. Undo still works, which gates on #OPTYPE_UNDO alone. */
  ot->flag = OPTYPE_UNDO | OPTYPE_INTERNAL;

  ot->prop = RNA_def_enum(ot->srna,
                          "channel",
                          rna_enum_material_paint_channel_items,
                          PAINT_MATERIAL_CHANNEL_METALLIC,
                          "Channel",
                          "Material paint channel whose source texture should be cleared");
}

/**
 * Image the activated grid tile stands for. The local grid (#UIGrid) can only hand over a single
 * string, so it passes the image name in `identifier`; the asset grid instead sets the standard
 * asset reference properties, exactly as the image texture shelf does
 * (see #image_shelf_activate_asset_exec).
 */
static Image *material_channel_source_image_from_op(bContext *C,
                                                    wmOperator *op,
                                                    const StringRef image_name_in)
{
  Main *bmain = CTX_data_main(C);

  const std::string image_name = image_name_in;
  if (!image_name.empty()) {
    Image *image = reinterpret_cast<Image *>(
        BKE_libblock_find_name(bmain, ID_IM, image_name.c_str()));
    if (image == nullptr) {
      BKE_report(op->reports, RPT_ERROR, "Image not found");
    }
    return image;
  }

  if (!ed::asset::operator_asset_reference_props_is_set(*op->ptr)) {
    BKE_report(op->reports, RPT_ERROR, "No image given");
    return nullptr;
  }

  /* Reported only if every lookup below fails: the "All Libraries" search is expected to come up
   * empty whenever that combined list has not been fetched, which is the normal state when the
   * grid only ever fetched the one library it browses. */
  const asset_system::AssetRepresentation *asset =
      ed::asset::operator_asset_reference_props_get_asset_from_all_library(*C, *op->ptr, nullptr);

  if (asset == nullptr) {
    /* Search each library on its own, the way the image texture shelf falls back to the library
     * it actually fetched (see #image_shelf_activate_asset_exec). */
    AssetWeakReference weak_ref{};
    weak_ref.asset_library_type = eAssetLibraryType(RNA_enum_get(op->ptr, "asset_library_type"));
    weak_ref.asset_library_identifier = RNA_string_get_alloc(
        op->ptr, "asset_library_identifier", nullptr, 0, nullptr);
    weak_ref.relative_asset_identifier = RNA_string_get_alloc(
        op->ptr, "relative_asset_identifier", nullptr, 0, nullptr);

    for (const AssetLibraryReference &library_ref : asset_system::all_valid_asset_library_refs()) {
      ed::asset::list::storage_fetch(&library_ref, C);
      ed::asset::list::iterate(library_ref, [&](asset_system::AssetRepresentation &candidate) {
        if (candidate.make_weak_reference() == weak_ref) {
          asset = &candidate;
          return false;
        }
        return true;
      });
      if (asset != nullptr) {
        break;
      }
    }
  }

  if (asset == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "Asset not found");
    return nullptr;
  }
  if (asset->get_id_type() != ID_IM) {
    BKE_report(op->reports, RPT_ERROR, "Selected asset is not an image");
    return nullptr;
  }

  /* Links or appends the asset when it is not already in this file. */
  Image *image = ed::asset::resolve_image_from_asset(*bmain, *asset);
  if (image == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "Could not load image asset");
  }
  return image;
}

static wmOperatorStatus material_channel_source_image_set_exec(bContext *C, wmOperator *op)
{
  Paint *paint = BKE_paint_get_active_from_context(C);
  Brush *brush = paint ? BKE_paint_brush(paint) : nullptr;
  if (brush == nullptr || brush->material_paint == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "No active material paint brush");
    return OPERATOR_CANCELLED;
  }

  /* Neither grid can pass the channel along with the item through the button system, so it travels
   * with the item instead: the local grid puts it in front of the image name ("<CHANNEL>/<image>"),
   * the asset grid sets `context_id`. The layout context is only a fallback for menus, which keep
   * their context store alive. */
  const std::string identifier = RNA_string_get(op->ptr, "identifier");
  const size_t separator = identifier.find('/');

  std::string channel_id;
  std::string image_name = identifier;
  if (separator != std::string::npos) {
    channel_id = identifier.substr(0, separator);
    image_name = identifier.substr(separator + 1);
  }
  else {
    channel_id = RNA_string_get(op->ptr, "context_id");
  }

  std::optional<StringRefNull> channel_name;
  if (!channel_id.empty()) {
    channel_name = StringRefNull(channel_id);
  }
  else {
    channel_name = CTX_data_string_get(C, "material_paint_channel_id");
  }

  PointerRNA channel_ptr = PointerRNA_NULL;
  int channel_value = 0;
  if (channel_name && RNA_enum_value_from_id(rna_enum_material_paint_channel_items,
                                             channel_name->c_str(),
                                             &channel_value))
  {
    channel_ptr = RNA_pointer_create_discrete(
        &brush->id,
        RNA_BrushMaterialPaintChannel,
        &brush->material_paint->channels[eMaterialPaintChannel(channel_value)]);
  }
  else {
    /* Menus keep the layout context store alive, so the pointer still works there. */
    channel_ptr = CTX_data_pointer_get_type(
        C, "material_paint_channel", RNA_BrushMaterialPaintChannel);
  }
  if (channel_ptr.data == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "No material paint channel given");
    return OPERATOR_CANCELLED;
  }

  Image *image = material_channel_source_image_from_op(C, op, image_name);
  if (image == nullptr) {
    return OPERATOR_CANCELLED;
  }

  /* Assign through RNA so the source_image setter's Tex wrapper creation, user counts and
   * non-color default all stay in one place. */
  PointerRNA target_ptr = channel_ptr;
  PointerRNA image_ptr = RNA_id_pointer_create(&image->id);
  RNA_pointer_set(&target_ptr, "source_image", image_ptr);

  /* The setter can decline (e.g. the Tex wrapper could not be created), which would otherwise
   * leave the click looking like it did nothing at all. */
  if (RNA_pointer_get(&target_ptr, "source_image").data != &image->id) {
    BKE_reportf(op->reports,
                RPT_ERROR,
                "Could not assign \"%s\" to this material paint channel",
                image->id.name + 2);
    return OPERATOR_CANCELLED;
  }

  BKE_brush_tag_unsaved_changes(brush);
  WM_event_add_notifier(C, NC_BRUSH | NA_EDITED, brush);
  return OPERATOR_FINISHED;
}

void PAINT_OT_material_channel_source_image_set(wmOperatorType *ot)
{
  ot->name = "Set Source Image";
  ot->idname = "PAINT_OT_material_channel_source_image_set";
  ot->description = "Use the picked image as this channel's source texture";
  ot->exec = material_channel_source_image_set_exec;
  ot->poll = ED_operator_object_active_editable;
  /* Not registered: activating a grid tile is a picker click, not an operation worth re-running
   * from the redo panel, whose properties (a grid identifier or an asset reference) mean nothing
   * out of that context. Undo still works, which gates on #OPTYPE_UNDO alone. */
  ot->flag = OPTYPE_UNDO | OPTYPE_INTERNAL;

  ed::asset::operator_asset_reference_props_register(*ot->srna);

  /* Both properties below describe one click and must never be inherited from the previous run:
   * every invocation sets only the pair its own picker uses, and #WM_operator_last_properties_init
   * fills in whatever the caller left unset. A stale `identifier` left by a local-grid click would
   * send an asset-grid click down the image-name branch, which never reads the asset reference at
   * all. #PROP_SKIP_SAVE keeps them out of that store, as it does for the asset reference
   * properties registered above (see #operator_asset_reference_props_register). */

  /* Filled in by the asset grid from its `activate_context_id`; see #AssetGridItem::on_activate. */
  PropertyRNA *prop = RNA_def_string(ot->srna,
                                     "context_id",
                                     nullptr,
                                     0,
                                     "Context ID",
                                     "Material paint channel this assignment applies to");
  RNA_def_property_flag(prop, PROP_HIDDEN | PROP_SKIP_SAVE);

  ot->prop = RNA_def_string(ot->srna,
                            "identifier",
                            nullptr,
                            0,
                            "Identifier",
                            "Local grid item, as \"<channel>/<image name>\". When empty, the "
                            "asset reference properties are used instead");
  RNA_def_property_flag(ot->prop, PROP_HIDDEN | PROP_SKIP_SAVE);
}

/* -------------------------------------------------------------------- */
/** \name Assign Images to Material Paint Channels
 *
 * Multi-file counterpart of #PAINT_OT_material_channel_source_image_set: routes a batch of image
 * files, image assets or existing images onto a brush's PBR paint channels. Entries left without
 * a channel are routed through the Preferences name-matching map types ("..._basecolor.png" ends
 * up on Base Color, "..._normal.png" on Normal, and so on); the interactive drop path shows the
 * resulting routing in a confirm dialog first. Images brought in from outside the current file
 * are kept there as assets, in a catalog under the target's standard catalog.
 * \{ */

/** Map types that route onto a material paint channel. Keyed by
 * #bUserNameMatchMapType::identifier, which built-in map types never change, so the table stays
 * valid. Map types missing here (Mask, Patterns, Grunge) have no paint channel equivalent. The
 * table only needs the channels a *built-in* map type names: identifiers for the newer channels
 * (or any custom map type named after a channel) fall through to the RNA lookup below. */
struct PaintChannelFromMapType {
  const char *identifier;
  eMaterialPaintChannel channel;
};
static constexpr PaintChannelFromMapType paint_channels_from_map_types[] = {
    {"BASE_COLOR", PAINT_MATERIAL_CHANNEL_BASE_COLOR},
    {"METALLIC", PAINT_MATERIAL_CHANNEL_METALLIC},
    {"ROUGHNESS", PAINT_MATERIAL_CHANNEL_ROUGHNESS},
    {"SPECULAR", PAINT_MATERIAL_CHANNEL_SPECULAR},
    {"NORMAL", PAINT_MATERIAL_CHANNEL_NORMAL},
    {"HEIGHT", PAINT_MATERIAL_CHANNEL_HEIGHT},
    {"ALPHA", PAINT_MATERIAL_CHANNEL_ALPHA},
    {"AO", PAINT_MATERIAL_CHANNEL_AO},
    {"EMISSION", PAINT_MATERIAL_CHANNEL_EMISSION},
};

static std::optional<eMaterialPaintChannel> material_paint_channel_from_identifier(
    const StringRef identifier)
{
  for (const PaintChannelFromMapType &entry : paint_channels_from_map_types) {
    if (identifier == entry.identifier) {
      return entry.channel;
    }
  }
  /* A custom map type whose identifier names a channel routes onto it as well. */
  int channel_value = 0;
  if (RNA_enum_value_from_id(rna_enum_material_paint_channel_items,
                             std::string(identifier).c_str(),
                             &channel_value))
  {
    return eMaterialPaintChannel(channel_value);
  }
  return std::nullopt;
}

/** Fill the "images" list from the "directory" property, one entry per image file. */
static void material_paint_channels_assign_images_from_directory(wmOperator *op)
{
  if (RNA_collection_length(op->ptr, "images") > 0) {
    return;
  }
  char directory[FILE_MAX];
  RNA_string_get(op->ptr, "directory", directory);
  if (directory[0] == '\0') {
    return;
  }

  direntry *dir_entries = nullptr;
  const uint entry_count = BLI_filelist_dir_contents(directory, &dir_entries);
  for (const direntry &entry : Span<direntry>(dir_entries, entry_count)) {
    if (!BLI_path_extension_check_array(entry.relname, imb_ext_image)) {
      continue;
    }
    PointerRNA itemptr{};
    RNA_collection_add(op->ptr, "images", &itemptr);
    char filepath[FILE_MAX];
    BLI_path_join(filepath, sizeof(filepath), directory, entry.relname);
    RNA_string_set(&itemptr, "filepath", filepath);
    /* channel defaults to NONE; #material_paint_channels_assign_images_match() fills it. */
  }
  BLI_filelist_free(dir_entries, entry_count);
}

/** Guess a channel for every unassigned entry from its file name (Preferences name matching). */
static void material_paint_channels_assign_images_match(wmOperator *op)
{
  if (!RNA_boolean_get(op->ptr, "use_name_matching")) {
    return;
  }
  RNA_BEGIN (op->ptr, itemptr, "images")
  {
    if (RNA_enum_get(&itemptr, "channel") != 0) {
      continue;
    }
    /* Prefer the file name; an existing-image entry falls back to the image's own name, which
     * usually keeps the same map-type postfix. */
    char filepath[FILE_MAX];
    RNA_string_get(&itemptr, "filepath", filepath);
    char name[MAX_NAME];
    RNA_string_get(&itemptr, "name", name);
    const char *match_name = (filepath[0] != '\0') ? BLI_path_basename(filepath) : name;
    if (match_name[0] == '\0') {
      continue;
    }

    const std::string guessed = BKE_name_matching_guess_map_type_identifier(U, match_name);
    if (guessed.empty()) {
      continue;
    }
    if (const std::optional<eMaterialPaintChannel> channel =
            material_paint_channel_from_identifier(guessed))
    {
      /* The element's channel enum is 1-based (0 is "None"), see
       * #rna_operator_paint_channel_itemf. Only the enum is written: it stays what the confirm
       * dialog shows and what the user may override there. */
      RNA_enum_set(&itemptr, "channel", int(*channel) + 1);
    }
  }
  RNA_END;
}

/** Map-type identifier a channel is tagged with once its image becomes an asset, see
 * #paint_channels_from_map_types. */
static const char *material_paint_channel_map_type_identifier(const eMaterialPaintChannel channel)
{
  for (const PaintChannelFromMapType &entry : paint_channels_from_map_types) {
    if (entry.channel == channel) {
      return entry.identifier;
    }
  }
  return nullptr;
}

/** True when the drop targeted a Fill layer slot (names its material and layer). */
static bool material_paint_channels_assign_images_targets_layer(wmOperator *op)
{
  return RNA_struct_property_is_set(op->ptr, "material_name") &&
         RNA_struct_property_is_set(op->ptr, "layer_marker");
}

/**
 * Standard root catalog (Preferences → Name Matching → Standard Catalog) of the drop target, so
 * images imported through the paint channels stay easy to find in the Asset Browser. A drop on a
 * Fill layer slot names its layer; anything else targets a brush.
 */
static std::string material_paint_channels_assign_images_standard_catalog(wmOperator *op)
{
  return BKE_name_matching_standard_catalog_get(
      U,
      material_paint_channels_assign_images_targets_layer(op) ?
          USER_STANDARD_CATALOG_FILL_LAYER :
          USER_STANDARD_CATALOG_BRUSH_TEXTURE);
}

static void material_paint_channels_assign_images_catalog_search(
    const bContext *C,
    PointerRNA * /*ptr*/,
    PropertyRNA * /*prop*/,
    const char *edit_text,
    FunctionRef<void(StringPropertySearchVisitParams)> visit_fn)
{
  ed::asset::visit_library_catalogs_catalog_for_search(
      *CTX_data_main(C), asset_system::current_file_library_reference(), edit_text, visit_fn);
}

/**
 * Resolve (creating it when needed) the current-file catalog newly imported images are placed
 * in: a new catalog (inside the standard catalog unless "use_standard_catalog" is off), or the
 * chosen existing catalog path.
 */
static const asset_system::AssetCatalog *material_paint_channels_assign_images_catalog_ensure(
    Main *bmain, wmOperator *op)
{
  asset_system::AssetLibrary *library = AS_asset_library_load(
      bmain, asset_system::current_file_library_reference());
  if (library == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "Could not resolve Current File asset library");
    return nullptr;
  }

  const std::string standard_catalog = material_paint_channels_assign_images_standard_catalog(op);
  const asset_system::AssetCatalogPath root_path(standard_catalog);
  if (!RNA_boolean_get(op->ptr, "create_catalog")) {
    char catalog_path[MAX_NAME];
    RNA_string_get(op->ptr, "catalog_path", catalog_path);
    const asset_system::AssetCatalogPath path =
        catalog_path[0] != '\0' ? asset_system::AssetCatalogPath::from_user_input(catalog_path) :
                                  root_path;
    return &ed::asset::library_ensure_catalogs_in_path(*library, path);
  }

  char raw_name[MAX_NAME];
  RNA_string_get(op->ptr, "new_catalog_name", raw_name);
  std::string sanitized;
  const ed::asset::CatalogNameValidateResult validate = ed::asset::
      ED_asset_catalog_root_name_sanitize(raw_name, sanitized);
  if (validate != ed::asset::CatalogNameValidateResult::Ok) {
    const char *reason = (validate == ed::asset::CatalogNameValidateResult::Empty)   ? "empty" :
                         (validate == ed::asset::CatalogNameValidateResult::TooLong) ? "too long" :
                                                                                       "invalid "
                                                                                       "characters";
    BKE_reportf(op->reports, RPT_ERROR, "Catalog name is %s", reason);
    return nullptr;
  }

  /* Without the standard catalog the new catalog becomes a root catalog. */
  const bool use_standard = RNA_boolean_get(op->ptr, "use_standard_catalog");
  const asset_system::AssetCatalogPath parent_path = use_standard ?
                                                         root_path :
                                                         asset_system::AssetCatalogPath("");
  if (use_standard) {
    ed::asset::library_ensure_catalogs_in_path(*library, parent_path);
  }
  const asset_system::AssetCatalogPath new_path = use_standard ? parent_path / sanitized :
                                                                  asset_system::AssetCatalogPath(
                                                                      sanitized);
  if (library->catalog_service().find_catalog_by_path(new_path)) {
    BKE_reportf(op->reports, RPT_ERROR, "A catalog named \"%s\" already exists", new_path.c_str());
    return nullptr;
  }
  const asset_system::AssetCatalog *catalog = ed::asset::catalog_add(
      library, sanitized, parent_path.str());
  if (catalog == nullptr) {
    BKE_reportf(op->reports, RPT_ERROR, "Failed to create catalog \"%s\"", sanitized.c_str());
  }
  return catalog;
}

/** The brush the drop targeted, or the active paint brush when the caller named none. */
static Brush *material_paint_channels_assign_images_brush_get(bContext *C, wmOperator *op)
{
  if (RNA_struct_property_is_set(op->ptr, "brush_session_uid")) {
    const int session_uid = RNA_int_get(op->ptr, "brush_session_uid");
    return id_cast<Brush *>(
        BKE_libblock_find_session_uid(CTX_data_main(C), ID_BR, uint32_t(session_uid)));
  }
  Paint *paint = BKE_paint_get_active_from_context(C);
  return paint ? BKE_paint_brush(paint) : nullptr;
}

/** The layer the drop targeted by name and marker, or nullptr. Sets \a r_material when found. */
static MaterialPaintLayer *material_paint_channels_assign_images_layer_get(bContext *C,
                                                                           wmOperator *op,
                                                                           Material *&r_material)
{
  r_material = nullptr;
  if (!material_paint_channels_assign_images_targets_layer(op)) {
    return nullptr;
  }
  char material_name[MAX_ID_NAME];
  RNA_string_get(op->ptr, "material_name", material_name);
  Material *material = id_cast<Material *>(
      BKE_libblock_find_name(CTX_data_main(C), ID_MA, material_name));
  if (material == nullptr) {
    return nullptr;
  }
  char layer_marker[UUID_STRING_SIZE];
  RNA_string_get(op->ptr, "layer_marker", layer_marker);
  bUUID target_uuid;
  BLI_uuid_parse_string(&target_uuid, layer_marker);
  /* The marker names a row at any depth: the drop resolves the record through the walk the stack
   * numbering uses, so a layer inside a folder is found the same way a top-level one is (the
   * top-level list alone would report a folder's layers as gone). */
  MaterialPaintLayer *layer = BKE_paint_layers_find(*material, target_uuid);
  if (layer == nullptr) {
    return nullptr;
  }
  r_material = material;
  return layer;
}

static std::optional<eMaterialPaintChannel> material_paint_channels_assign_images_entry_channel(
    PointerRNA &itemptr)
{
  /* The dialog enum (or an explicit enum set by a script) is authoritative; the hidden
   * channel_identifier is a script-only alternative, read when the enum stays "None". */
  const int channel_value = RNA_enum_get(&itemptr, "channel");
  std::optional<eMaterialPaintChannel> channel = std::nullopt;
  if (channel_value != 0) {
    channel = eMaterialPaintChannel(channel_value - 1);
  }
  else {
    char channel_identifier[64];
    RNA_string_get(&itemptr, "channel_identifier", channel_identifier);
    if (channel_identifier[0] != '\0') {
      channel = material_paint_channel_from_identifier(channel_identifier);
    }
  }
  if (channel && (*channel < 0 || *channel >= PAINT_MATERIAL_CHANNEL_NUM)) {
    return std::nullopt;
  }
  return channel;
}

/**
 * Image of one "images" entry: an asset (imported now, only after the user confirmed), an
 * existing image data-block, or an image file. \a r_is_new_import is set when the image comes
 * from outside the current file, so it is kept there as an asset.
 */
static Image *material_paint_channels_assign_images_entry_image(bContext *C,
                                                                wmOperator *op,
                                                                PointerRNA &itemptr,
                                                                bool &r_is_new_import)
{
  Main *bmain = CTX_data_main(C);
  r_is_new_import = false;

  if (ed::asset::operator_asset_reference_props_is_set(itemptr)) {
    const asset_system::AssetRepresentation *asset =
        ed::asset::operator_asset_reference_props_get_asset_from_all_library(
            *C, itemptr, op->reports);
    if (asset == nullptr) {
      return nullptr;
    }
    r_is_new_import = asset->local_id() == nullptr;
    return ed::asset::resolve_image_from_asset(*bmain, *asset);
  }

  char name[MAX_NAME];
  RNA_string_get(&itemptr, "name", name);
  if (name[0] != '\0') {
    Image *image = id_cast<Image *>(BKE_libblock_find_name(bmain, ID_IM, name));
    if (image == nullptr) {
      BKE_reportf(op->reports, RPT_WARNING, "Image not found: %s", name);
    }
    return image;
  }

  char filepath[FILE_MAX];
  RNA_string_get(&itemptr, "filepath", filepath);
  if (filepath[0] == '\0') {
    return nullptr;
  }
  bool exists = false;
  Image *image = ed::asset::image_load_for_import(*bmain, filepath, &exists, true);
  if (image == nullptr) {
    BKE_reportf(op->reports, RPT_WARNING, "Could not load image \"%s\"", filepath);
    return nullptr;
  }
  /* #BKE_image_load_exists hands out a temporary user; the channel setter adds its own. */
  id_us_min(&image->id);
  /* An image the file already holds is not an import: marking it as one would silently re-catalog
   * an image the user may have organized themselves. */
  r_is_new_import = !exists;
  return image;
}

/** Assign \a image to the channel of a layer, creating the channel when the layer lacks it. */
static bool material_paint_channels_assign_images_layer_assign(Material &material,
                                                               MaterialPaintLayer &layer,
                                                               const eMaterialPaintChannel channel,
                                                               Image &image)
{
  /* A record outside the material's channel set would be invisible work: the row takes no part in
   * that channel. The set is the user's choice, so refuse instead of adding the channel back. */
  if (!BKE_paint_layers_channel_in_set(material, channel)) {
    return false;
  }
  if (BKE_paint_layers_channel_add(material, &layer, channel) == nullptr) {
    return false;
  }
  return BKE_paint_layers_channel_set_image(material, &layer, channel, &image);
}

/** Keep a newly imported image in the current file as an asset of \a catalog. */
static bool material_paint_channels_assign_images_mark_asset(
    const bContext *C,
    Image *image,
    const asset_system::AssetCatalog &catalog,
    const std::optional<eMaterialPaintChannel> channel)
{
  /* An image that already is an asset keeps the catalog the user organized it into. */
  if (!ed::asset::image_can_be_asset(image) || !ed::asset::mark_id(&image->id)) {
    return false;
  }
  ed::asset::generate_preview(C, &image->id);
  BKE_asset_metadata_catalog_id_set(
      image->id.asset_data, catalog.catalog_id, catalog.simple_name.c_str());
  if (channel) {
    /* Tag the map type so name-matching filters find the image like any imported texture. */
    const char *identifier = material_paint_channel_map_type_identifier(*channel);
    if (identifier && BKE_name_matching_map_type_find(&U, identifier)) {
      BKE_asset_metadata_map_tags_clear(image->id.asset_data);
      BKE_asset_metadata_map_tag_ensure(image->id.asset_data, identifier);
    }
  }
  return true;
}

/** Whether confirming would bring any image in from outside the current file. */
static bool material_paint_channels_assign_images_has_new_imports(wmOperator *op)
{
  bool has_new_imports = false;
  RNA_BEGIN (op->ptr, itemptr, "images") {
    if (!RNA_boolean_get(&itemptr, "use_import")) {
      continue;
    }
    char name[MAX_NAME];
    RNA_string_get(&itemptr, "name", name);
    if (ed::asset::operator_asset_reference_props_is_set(itemptr) || name[0] == '\0') {
      has_new_imports = true;
      break;
    }
  }
  RNA_END;
  return has_new_imports;
}

/* -------------------------------------------------------------------- */
/** \name Assign Images Targets
 *
 * What the Assign Images operator writes to. The operator itself only routes files to channels
 * (name matching, importing, asset marking); where a channel's image ends up is the target's
 * business, so a new kind of destination is one more subclass picked in
 * #material_paint_channels_assign_images_target_get, with neither the matching nor the dialog
 * touched. Targets are created per execution and hold no ownership of what they edit.
 * \{ */

class ChannelImageAssignTarget {
 public:
  virtual ~ChannelImageAssignTarget() = default;

  /** Put \a image on \a channel. False when the destination refuses it (the caller reports and
   * counts the image as skipped). */
  virtual bool assign(eMaterialPaintChannel channel, Image &image) = 0;

  /** What a refused assignment names ("this layer channel"). */
  virtual const char *channel_label() const = 0;

  /** Tag and notify after at least one assignment succeeded. */
  virtual void changed(bContext &C) = 0;
};

/** A fill layer's channel map of a layered material. */
class LayerChannelAssignTarget final : public ChannelImageAssignTarget {
  Material &material_;
  MaterialPaintLayer &layer_;

 public:
  LayerChannelAssignTarget(Material &material, MaterialPaintLayer &layer)
      : material_(material), layer_(layer)
  {
  }

  bool assign(const eMaterialPaintChannel channel, Image &image) override
  {
    return material_paint_channels_assign_images_layer_assign(material_, layer_, channel, image);
  }

  const char *channel_label() const override
  {
    return "this layer channel";
  }

  void changed(bContext & /*C*/) override
  {
    DEG_id_tag_update(&material_.id, ID_RECALC_SHADING);
    WM_main_add_notifier(NC_MATERIAL | ND_SHADING, &material_);
  }
};

/** The PBR Paint channels of a brush. */
class BrushChannelAssignTarget final : public ChannelImageAssignTarget {
  Brush &brush_;

 public:
  explicit BrushChannelAssignTarget(Brush &brush) : brush_(brush)
  {
  }

  bool assign(const eMaterialPaintChannel channel, Image &image) override
  {
    BrushMaterialPaintChannel *channel_data = &brush_.material_paint->channels[channel];
    PointerRNA channel_ptr = RNA_pointer_create_discrete(
        &brush_.id, RNA_BrushMaterialPaintChannel, channel_data);
    RNA_pointer_set(&channel_ptr, "source_image", RNA_id_pointer_create(&image.id));
    if (RNA_pointer_get(&channel_ptr, "source_image").data != &image.id) {
      return false;
    }
    /* A texture dropped on a channel means that channel is used. Leaving it disabled would make
     * the assignment invisible: the stroke writes no channel and the brush cursor has nothing to
     * preview. */
    RNA_boolean_set(&channel_ptr, "use", true);
    return true;
  }

  const char *channel_label() const override
  {
    return "this material paint channel";
  }

  void changed(bContext &C) override
  {
    BKE_brush_tag_unsaved_changes(&brush_);
    WM_event_add_notifier(&C, NC_BRUSH | NA_EDITED, &brush_);
  }
};

namespace ed::sculpt_paint {

bool curve_patch_slot_channel_assign(Brush &brush,
                                     BrushCurvePatchTextureSlot &slot,
                                     const int channel_index,
                                     Image &image,
                                     const bool enable)
{
  if (channel_index < 0 || channel_index >= PAINT_MATERIAL_CHANNEL_NUM) {
    return false;
  }
  /* Through the channel's RNA `image`: the setter keeps the list's user bookkeeping and applies
   * the Non-Color default a scalar channel needs. */
  PointerRNA channel_ptr = RNA_pointer_create_id_subdata(
      brush.id, RNA_BrushCurvePatchSlotChannel, &slot.channels[channel_index]);
  RNA_pointer_set(&channel_ptr, "image", RNA_id_pointer_create(&image.id));
  if (BKE_brush_curve_patch_slot_image_get(slot, channel_index) != &image) {
    return false;
  }
  if (enable) {
    BKE_brush_curve_patch_slot_channel_enable(slot, channel_index, true);
  }
  return true;
}

}  // namespace ed::sculpt_paint

/** The channels of one Curve Patch PBR slot of a brush. */
class CurvePatchSlotAssignTarget final : public ChannelImageAssignTarget {
  Brush &brush_;
  BrushCurvePatchTextureSlot &slot_;

 public:
  CurvePatchSlotAssignTarget(Brush &brush, BrushCurvePatchTextureSlot &slot)
      : brush_(brush), slot_(slot)
  {
  }

  bool assign(const eMaterialPaintChannel channel, Image &image) override
  {
    /* The channel is switched on, as for the brush channels, so the assignment is not invisible. */
    return ed::sculpt_paint::curve_patch_slot_channel_assign(brush_, slot_, channel, image, true);
  }

  const char *channel_label() const override
  {
    return "this Curve Patch slot channel";
  }

  void changed(bContext &C) override
  {
    BKE_brush_tag_unsaved_changes(&brush_);
    WM_event_add_notifier(&C, NC_BRUSH | NA_EDITED, &brush_);
  }
};

/**
 * The target the operator's properties address, or null after reporting why there is none:
 * a layer (`material_name` + `layer_marker`), a Curve Patch PBR slot (`curve_patch_slot_index`) or
 * the brush's own channels.
 */
static std::unique_ptr<ChannelImageAssignTarget> material_paint_channels_assign_images_target_get(
    bContext *C, wmOperator *op)
{
  if (material_paint_channels_assign_images_targets_layer(op)) {
    Material *material = nullptr;
    MaterialPaintLayer *layer = material_paint_channels_assign_images_layer_get(C, op, material);
    if (layer == nullptr) {
      BKE_report(op->reports, RPT_ERROR, "The target paint layer no longer exists");
      return nullptr;
    }
    return std::make_unique<LayerChannelAssignTarget>(*material, *layer);
  }

  Brush *brush = material_paint_channels_assign_images_brush_get(C, op);
  if (brush != nullptr && RNA_boolean_get(op->ptr, "curve_patch_new_slot")) {
    /* Created here, on confirm, so cancelling the dialog leaves the list untouched. A new slot is
     * set up directly: nothing references it yet, so no setter bookkeeping is skipped. */
    if (!ID_IS_EDITABLE(&brush->id) || ID_IS_OVERRIDE_LIBRARY(&brush->id)) {
      BKE_report(op->reports, RPT_ERROR, "Cannot edit linked brush data");
      return nullptr;
    }
    BrushCurvePatchTextureSlot *slot = BKE_brush_curve_patch_texture_slot_add(*brush);
    slot->kind = BRUSH_CURVE_PATCH_SLOT_PBR;
    return std::make_unique<CurvePatchSlotAssignTarget>(*brush, *slot);
  }
  const int slot_index = RNA_int_get(op->ptr, "curve_patch_slot_index");
  if (brush != nullptr && slot_index >= 0) {
    BrushCurvePatchTextureSlot *slot = static_cast<BrushCurvePatchTextureSlot *>(
        BLI_findlink(&brush->curve_patch.texture_slots, slot_index));
    if (slot == nullptr || slot->kind != BRUSH_CURVE_PATCH_SLOT_PBR) {
      BKE_report(op->reports, RPT_ERROR, "The target Curve Patch slot is no longer a PBR set");
      return nullptr;
    }
    return std::make_unique<CurvePatchSlotAssignTarget>(*brush, *slot);
  }
  if (brush == nullptr || brush->material_paint == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "No material paint brush to assign the images to");
    return nullptr;
  }
  return std::make_unique<BrushChannelAssignTarget>(*brush);
}

/** \} */

static wmOperatorStatus material_paint_channels_assign_images_exec(bContext *C, wmOperator *op)
{
  material_paint_channels_assign_images_from_directory(op);
  if (RNA_collection_length(op->ptr, "images") == 0) {
    BKE_report(op->reports, RPT_WARNING, "No image files to assign");
    return OPERATOR_CANCELLED;
  }

  const std::unique_ptr<ChannelImageAssignTarget> target =
      material_paint_channels_assign_images_target_get(C, op);
  if (!target) {
    return OPERATOR_CANCELLED;
  }

  /* The dialog already applied the matching, and the user may have cleared channels to "None"
   * deliberately; only guess when running straight from a script or a non-interactive caller. */
  if (!RNA_boolean_get(op->ptr, "use_name_matching_applied")) {
    material_paint_channels_assign_images_match(op);
  }

  /* Resolved up front: a catalog error cancels before anything is loaded. */
  const asset_system::AssetCatalog *catalog = nullptr;
  if (material_paint_channels_assign_images_has_new_imports(op)) {
    catalog = material_paint_channels_assign_images_catalog_ensure(CTX_data_main(C), op);
    if (catalog == nullptr) {
      return OPERATOR_CANCELLED;
    }
  }

  int assigned = 0;
  int imported_only = 0;
  int skipped = 0;
  bool marked_any = false;

  RNA_BEGIN (op->ptr, itemptr, "images") {
    if (!RNA_boolean_get(&itemptr, "use_import")) {
      continue;
    }
    const std::optional<eMaterialPaintChannel> channel =
        material_paint_channels_assign_images_entry_channel(itemptr);

    bool is_new_import = false;
    Image *image = material_paint_channels_assign_images_entry_image(
        C, op, itemptr, is_new_import);
    if (image == nullptr) {
      skipped++;
      continue;
    }
    if (is_new_import && catalog) {
      marked_any |= material_paint_channels_assign_images_mark_asset(C, image, *catalog, channel);
    }

    if (!channel) {
      /* "None" with import enabled only brings the image in as an asset. */
      if (is_new_import) {
        imported_only++;
      }
      else {
        skipped++;
      }
      continue;
    }

    if (!target->assign(*channel, *image)) {
      BKE_reportf(op->reports,
                  RPT_WARNING,
                  "Could not assign \"%s\" to %s",
                  image->id.name + 2,
                  target->channel_label());
      skipped++;
      continue;
    }
    assigned++;
  }
  RNA_END;

  if (marked_any) {
    ed::asset::refresh_asset_library(C, asset_system::current_file_library_reference());
    WM_main_add_notifier(NC_ASSET | ND_ASSET_LIST | NA_ADDED, nullptr);
  }

  if (assigned == 0 && imported_only == 0) {
    BKE_report(op->reports, RPT_WARNING, "No images were assigned to material paint channels");
    return OPERATOR_CANCELLED;
  }

  if (assigned > 0) {
    target->changed(*C);
  }

  if (skipped > 0) {
    BKE_reportf(op->reports, RPT_WARNING, "%d image(s) left unassigned", skipped);
  }
  if (imported_only > 0) {
    BKE_reportf(op->reports,
                RPT_INFO,
                "%d image(s) imported as assets without a channel",
                imported_only);
  }
  if (assigned > 0) {
    BKE_reportf(op->reports,
                RPT_INFO,
                assigned == 1 ? "Assigned %d image to material paint channels" :
                                "Assigned %d images to material paint channels",
                assigned);
  }
  return OPERATOR_FINISHED;
}

static std::string material_paint_channels_assign_images_item_label(
    const StringRef filepath, const Span<std::string> all_filepaths)
{
  const std::string filepath_storage = filepath;
  const char *basename = BLI_path_basename(filepath_storage.c_str());
  int basename_count = 0;
  for (const std::string &other : all_filepaths) {
    if (STREQ(BLI_path_basename(other.c_str()), basename)) {
      basename_count++;
    }
  }
  if (basename_count <= 1) {
    return basename;
  }

  char dir[FILE_MAXDIR], file[FILE_MAX];
  BLI_path_split_dir_file(filepath_storage.c_str(), dir, sizeof(dir), file, sizeof(file));
  const char *parent = BLI_path_basename(dir);
  if (parent[0] != '\0' && parent[0] != '.' && !STREQ(parent, file)) {
    return std::string(parent) + "/" + file;
  }
  return filepath_storage;
}

/* Column widths of the per-image rows: name, then channel and import (of the remainder). */
static constexpr float ASSIGN_IMAGES_NAME_FACTOR = 0.5f;
static constexpr float ASSIGN_IMAGES_CHANNEL_FACTOR = 0.72f;

static void material_paint_channels_assign_images_draw(bContext * /*C*/, wmOperator *op)
{
  ui::Layout *layout = op->layout;
  PointerRNA *ptr = op->ptr;

  Vector<std::string> filepaths;
  filepaths.reserve(RNA_collection_length(ptr, "images"));
  RNA_BEGIN (ptr, itemptr, "images") {
    char filepath[FILE_MAX];
    RNA_string_get(&itemptr, "filepath", filepath);
    if (filepath[0] == '\0') {
      /* An existing-image or asset entry: label it by its name. */
      RNA_string_get(&itemptr, "name", filepath);
    }
    filepaths.append(filepath);
  }
  RNA_END;

  {
    ui::Layout &header_split = layout->split(ASSIGN_IMAGES_NAME_FACTOR, true);
    header_split.use_property_split_set(false);
    header_split.column(true).label(IFACE_("Name"), ICON_NONE);
    ui::Layout &rest_split = header_split.split(ASSIGN_IMAGES_CHANNEL_FACTOR, true);
    rest_split.column(true).label(IFACE_("Channel"), ICON_NONE);
    rest_split.column(true).label(IFACE_("Import Asset"), ICON_NONE);
  }

  int filepath_index = 0;
  RNA_BEGIN (ptr, itemptr, "images") {
    const std::string display_name = material_paint_channels_assign_images_item_label(
        filepaths[filepath_index], filepaths);
    filepath_index++;
    const bool use_import = RNA_boolean_get(&itemptr, "use_import");

    ui::Layout &row_split = layout->split(ASSIGN_IMAGES_NAME_FACTOR, true);
    row_split.use_property_split_set(false);
    ui::Layout &name_col = row_split.column(true);
    name_col.active_set(use_import);
    name_col.label(display_name, ICON_IMAGE);
    ui::Layout &rest_split = row_split.split(ASSIGN_IMAGES_CHANNEL_FACTOR, true);
    ui::Layout &channel_col = rest_split.column(true);
    channel_col.active_set(use_import);
    channel_col.prop(&itemptr, "channel", UI_ITEM_NONE, "", ICON_NONE);
    rest_split.column(true).prop(&itemptr, "use_import", UI_ITEM_NONE, "", ICON_NONE);
  }
  RNA_END;

  if (!material_paint_channels_assign_images_has_new_imports(op)) {
    /* Every image is already in the file, so there is nothing to catalog. */
    return;
  }

  layout->separator();
  layout->use_property_split_set(true);
  layout->prop(ptr, "create_catalog", UI_ITEM_NONE, IFACE_("Create New Catalog"), ICON_NONE);
  if (RNA_boolean_get(ptr, "create_catalog")) {
    layout->prop(ptr,
                 "use_standard_catalog",
                 UI_ITEM_NONE,
                 IFACE_("Inside Standard Catalog"),
                 ICON_NONE);
    layout->prop(ptr, "new_catalog_name", UI_ITEM_NONE, IFACE_("Name"), ICON_NONE);
  }
  else {
    layout->prop(ptr, "catalog_path", UI_ITEM_NONE, IFACE_("Catalog"), ICON_NONE);
  }
}

/**
 * Texture-set name shared by most entries (`brick_basecolor.png`, `brick_normal.png` give
 * `brick`), used as the default name of a new catalog. Empty when no entry has one.
 */
static std::string material_paint_channels_assign_images_base_name(wmOperator *op)
{
  Map<std::string, int> base_name_counts;
  std::string best_name;
  int best_count = 0;
  RNA_BEGIN (op->ptr, itemptr, "images") {
    char filepath[FILE_MAX];
    RNA_string_get(&itemptr, "filepath", filepath);
    char name[MAX_NAME];
    RNA_string_get(&itemptr, "name", name);
    const char *match_name = (filepath[0] != '\0') ? BLI_path_basename(filepath) : name;
    std::string base_name = BKE_name_matching_base_name(U, match_name);
    if (base_name.empty()) {
      continue;
    }
    int &count = base_name_counts.lookup_or_add(base_name, 0);
    count++;
    /* Ties keep the first entry's name, which follows the drop order. */
    if (count > best_count) {
      best_count = count;
      best_name = std::move(base_name);
    }
  }
  RNA_END;
  return best_name;
}

static wmOperatorStatus material_paint_channels_assign_images_invoke(bContext *C,
                                                                     wmOperator *op,
                                                                     const wmEvent * /*event*/)
{
  material_paint_channels_assign_images_from_directory(op);
  material_paint_channels_assign_images_match(op);
  /* Tell exec the dialog prefill is done, so "None" rows the user cleared stay skipped. */
  RNA_boolean_set(op->ptr, "use_name_matching_applied", true);
  if (RNA_collection_length(op->ptr, "images") == 0) {
    BKE_report(op->reports, RPT_WARNING, "No image files to assign");
    return OPERATOR_CANCELLED;
  }
  if (!RNA_struct_property_is_set(op->ptr, "catalog_path")) {
    RNA_string_set(op->ptr,
                   "catalog_path",
                   material_paint_channels_assign_images_standard_catalog(op).c_str());
  }
  if (!RNA_struct_property_is_set(op->ptr, "new_catalog_name")) {
    const std::string base_name = material_paint_channels_assign_images_base_name(op);
    if (!base_name.empty()) {
      RNA_string_set(op->ptr, "new_catalog_name", base_name.c_str());
    }
  }

  return WM_operator_props_dialog_popup(C,
                                        op,
                                        720,
                                        IFACE_("Assign Images to Paint Channels"),
                                        IFACE_("Assign"));
}

void PAINT_OT_material_paint_channels_assign_images(wmOperatorType *ot)
{
  ot->name = "Assign Images to Paint Channels";
  ot->description =
      "Assign images to a brush's material paint channels, routing unassigned files by name "
      "matching (the map types configured in Preferences). Images from outside the current file "
      "are kept in it as assets";
  ot->idname = "PAINT_OT_material_paint_channels_assign_images";

  ot->invoke = material_paint_channels_assign_images_invoke;
  ot->exec = material_paint_channels_assign_images_exec;
  ot->ui = material_paint_channels_assign_images_draw;

  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;

  PropertyRNA *prop = RNA_def_collection_runtime(ot->srna,
                                                 "images",
                                                 RNA_OperatorPaintChannelImageElement,
                                                 "Images",
                                                 "Image files and the channels to assign them "
                                                 "to");
  RNA_def_property_flag(prop, PROP_HIDDEN | PROP_SKIP_SAVE);

  prop = RNA_def_string_file_path(ot->srna,
                                  "directory",
                                  nullptr,
                                  FILE_MAX,
                                  "Directory",
                                  "Folder with image files to assign when the images list is "
                                  "empty");
  RNA_def_property_flag(prop, PROP_SKIP_SAVE);

  prop = RNA_def_boolean(ot->srna,
                         "use_name_matching",
                         true,
                         "Use Name Matching",
                         "Fill unassigned channels from the file names using the name matching "
                         "map types configured in Preferences");
  RNA_def_property_flag(prop, PROP_SKIP_SAVE);

  prop = RNA_def_boolean(ot->srna,
                         "use_name_matching_applied",
                         false,
                         "Name Matching Applied",
                         "Internal: the dialog already applied the name matching prefill");
  RNA_def_property_flag(prop, PROP_HIDDEN | PROP_SKIP_SAVE);

  prop = RNA_def_int(ot->srna,
                     "brush_session_uid",
                     0,
                     INT32_MIN,
                     INT32_MAX,
                     "Brush Session UID",
                     "Session UID of the brush to assign to (the active brush when unset)",
                     INT32_MIN,
                     INT32_MAX);
  RNA_def_property_flag(prop, PROP_HIDDEN | PROP_SKIP_SAVE);

  prop = RNA_def_int(ot->srna,
                     "curve_patch_slot_index",
                     -1,
                     -1,
                     INT32_MAX,
                     "Curve Patch Slot",
                     "Index of the brush's Curve Patch PBR slot to assign to (-1 for the brush's "
                     "material paint channels)",
                     -1,
                     INT32_MAX);
  RNA_def_property_flag(prop, PROP_HIDDEN | PROP_SKIP_SAVE);

  prop = RNA_def_boolean(ot->srna,
                         "curve_patch_new_slot",
                         false,
                         "New Curve Patch Slot",
                         "Add a new PBR slot to the brush's Curve Patch texture list and assign to "
                         "it");
  RNA_def_property_flag(prop, PROP_HIDDEN | PROP_SKIP_SAVE);

  prop = RNA_def_boolean(ot->srna,
                         "create_catalog",
                         false,
                         "Create New Catalog",
                         "Put newly imported images in a new catalog");
  RNA_def_property_flag(prop, PROP_SKIP_SAVE);

  prop = RNA_def_boolean(ot->srna,
                         "use_standard_catalog",
                         true,
                         "Inside Standard Catalog",
                         "Create the new catalog inside the standard catalog of the drop target "
                         "(Preferences > Assets > Name Matching > Standard Catalog)");
  RNA_def_property_flag(prop, PROP_SKIP_SAVE);

  prop = RNA_def_string(ot->srna,
                        "new_catalog_name",
                        nullptr,
                        MAX_NAME,
                        "Catalog Name",
                        "Name of the new catalog");
  RNA_def_property_flag(prop, PROP_SKIP_SAVE);

  prop = RNA_def_string(ot->srna,
                        "catalog_path",
                        nullptr,
                        MAX_NAME,
                        "Catalog",
                        "Current-file catalog for newly imported images (the standard catalog "
                        "when empty)");
  RNA_def_property_flag(prop, PROP_SKIP_SAVE);
  RNA_def_property_string_search_func_runtime(prop,
                                              material_paint_channels_assign_images_catalog_search,
                                              PROP_STRING_SEARCH_SUGGESTION);

  prop = RNA_def_string(ot->srna,
                        "material_name",
                        nullptr,
                        MAX_ID_NAME,
                        "Material Name",
                        "Name of the material that owns the target layer");
  RNA_def_property_flag(prop, PROP_HIDDEN | PROP_SKIP_SAVE);

  prop = RNA_def_string(ot->srna,
                        "layer_marker",
                        nullptr,
                        UUID_STRING_SIZE,
                        "Layer Marker",
                        "UUID string identifying the target layer");
  RNA_def_property_flag(prop, PROP_HIDDEN | PROP_SKIP_SAVE);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Cycle Material Paint Canvas
 *
 * Steps the Image Editor's shown image (#SpaceImage.image) through the active material's texture
 * paint slots, in node order. Only available while the Image Editor is in Material (PBR) paint
 * mode. Bound to `C` / `Shift-C` in the Image Paint keymap.
 * \{ */

static bool material_canvas_cycle_poll(bContext *C)
{
  const SpaceImage *sima = CTX_wm_space_image(C);
  if (sima == nullptr || sima->mode != SI_MODE_PAINT) {
    return false;
  }
  const Scene *scene = CTX_data_scene(C);
  if (scene == nullptr) {
    return false;
  }
  const Object *ob = CTX_data_active_object(C);
  if (ob == nullptr || ob->actcol <= 0) {
    return false;
  }
  /* The Texture Paint setting is not the only way into material painting: Sculpt mode paints the
   * material through its own canvas source, and an Image Editor already showing a map of a
   * material (a layered one included) is a material canvas whatever either says. */
  const ToolSettings &tool_settings = *scene->toolsettings;
  return tool_settings.imapaint.mode == IMAGEPAINT_MODE_MATERIAL ||
         tool_settings.paint_mode.canvas_source == PAINT_CANVAS_SOURCE_MATERIAL ||
         (sima->image != nullptr &&
          ED_space_image_composite_material_get(CTX_data_main(C), sima->image) != nullptr);
}

/** Keymap poll: any tool of the Image Editor's paint mode (the operator polls the rest). */
static bool image_paint_canvas_keymap_poll(bContext *C)
{
  const SpaceImage *sima = CTX_wm_space_image(C);
  return sima != nullptr && sima->mode == SI_MODE_PAINT;
}

static wmOperatorStatus material_canvas_cycle_exec(bContext *C, wmOperator *op)
{
  SpaceImage *sima = CTX_wm_space_image(C);
  Scene *scene = CTX_data_scene(C);
  Object *ob = CTX_data_active_object(C);
  Material *ma = ob ? BKE_object_material_get(ob, ob->actcol) : nullptr;
  if (sima == nullptr || scene == nullptr || ma == nullptr) {
    BKE_report(op->reports, RPT_WARNING, "No active material paint canvas");
    return OPERATOR_CANCELLED;
  }

  const bool reverse = RNA_boolean_get(op->ptr, "reverse");
  const bool keep_view = RNA_boolean_get(op->ptr, "keep_view");
  Main *bmain = CTX_data_main(C);

  /* The hotkey steps within whatever the editor is showing, rather than across the two sections
   * of the canvas selector: a composite steps to the next composited pass, a layer map to the
   * next map of the same layer. Crossing from one to the other is a deliberate choice, so it
   * stays a choice made in the selector. */
  if ((sima->flag & SI_PAINT_COMPOSITE_MODE) != 0) {
    /* The display list, so the cycle reaches Combined. The second loop below deliberately stays on
     * the role list: it indexes `layer_maps[role]`, which has no Combined slot. */
    const Span<int> passes = BKE_paint_material_display_passes();
    const int current = int(passes.first_index_try(sima->material_paint_pass));
    const int count = int(passes.size());
    /* A channel with no layer stack would only show the plain canvas image under its name, so the
     * step passes over it. Combined always resolves. */
    Vector<PaintMaterialCompositeImageLayer> probe;
    const auto pass_shows_composite = [&](const int pass) {
      if (pass == PAINT_LAYER_PASS_COMBINED) {
        return true;
      }
      /* Only whether a stack exists is asked: no Anchor Point slice has to be rendered for it. */
      return BKE_paint_layers_is_layered(*ma) ?
                 BKE_paint_layers_composite_image_layers(*ma, pass, probe, /*describe_only=*/true) :
                 BKE_paint_material_composite_stack_from_material(*bmain, *ma, pass, probe);
    };
    int next = current;
    for (int step = 0; step < count; step++) {
      next = (next < 0) ? (reverse ? count - 1 : 0) :
                          (next + (reverse ? -1 : 1) + count) % count;
      if (pass_shows_composite(passes[next])) {
        sima->material_paint_pass = passes[next];
        break;
      }
    }
    ED_paint_material_view_pass_from_image(*bmain, *sima);
    WM_event_add_notifier(C, NC_SPACE | ND_SPACE_IMAGE, nullptr);
    return OPERATOR_FINISHED;
  }

  /* A map of a paint layer: a layered material finds it through its description, any other
   * through the layer id the map is tagged with. */
  std::array<Image *, PAINT_MATERIAL_CHANNEL_NUM + 1> layer_maps;
  bool is_layer_map = false;
  if (sima->image != nullptr) {
    if (BKE_paint_layers_is_layered(*ma)) {
      PaintLayersImageUse use;
      if (BKE_paint_layers_find_image_use(*ma, *sima->image, use)) {
        layer_maps.fill(nullptr);
        for (int i = 0; i < use.layer->channels_num; i++) {
          const int channel = use.layer->channels[i].channel;
          if (channel >= 0 && channel < PAINT_MATERIAL_CHANNEL_NUM) {
            layer_maps[channel] = use.layer->channels[i].image;
          }
        }
        is_layer_map = true;
      }
    }
    else if (!BLI_uuid_is_nil(sima->image->paint_layer_id)) {
      BKE_paint_material_layer_maps_get(*bmain, *ma, sima->image->paint_layer_id, layer_maps);
      is_layer_map = true;
    }
  }

  if (is_layer_map) {
    /* Step through that layer's other maps, in the order the selector lists them, skipping the
     * channels the layer does not author. */

    Vector<Image *> present;
    for (const int role : BKE_paint_material_composite_passes()) {
      if (layer_maps[role] != nullptr) {
        present.append(layer_maps[role]);
      }
    }
    if (present.is_empty()) {
      BKE_report(op->reports, RPT_WARNING, "The active paint layer has no maps");
      return OPERATOR_CANCELLED;
    }
    const int current = int(present.first_index_of_try(sima->image));
    const int count = int(present.size());
    const int next = (current < 0) ? (reverse ? count - 1 : 0) :
                                     (current + (reverse ? -1 : 1) + count) % count;
    if (present[next] != sima->image) {
      ED_space_image_set_ex(bmain, sima, present[next], keep_view);
      WM_event_add_notifier(C, NC_SPACE | ND_SPACE_IMAGE, nullptr);
    }
    return OPERATOR_FINISHED;
  }

  /* Rebuild the paint-slot cache so it reflects the current node tree (the Image Editor never
   * calls this itself, unlike entering texture paint mode). */
  BKE_texpaint_slot_refresh_cache(scene, ma, ob);

  const blender::Vector<Image *> images = BKE_texpaint_slot_canvas_images(ma);
  if (images.is_empty()) {
    BKE_report(op->reports, RPT_WARNING, "Active material has no paintable image slots");
    return OPERATOR_CANCELLED;
  }
  if (images.size() == 1) {
    /* Nothing to cycle to; still assign so an out-of-material canvas snaps back. */
    if (sima->image != images[0]) {
      ED_space_image_set_ex(bmain, sima, images[0], keep_view);
      WM_event_add_notifier(C, NC_SPACE | ND_SPACE_IMAGE, nullptr);
    }
    return OPERATOR_FINISHED;
  }

  const int count = int(images.size());
  const int current = int(images.first_index_of_try(sima->image));
  int next;
  if (current < 0) {
    next = reverse ? count - 1 : 0;
  }
  else {
    next = (current + (reverse ? -1 : 1) + count) % count;
  }

  ED_space_image_set_ex(bmain, sima, images[next], keep_view);
  WM_event_add_notifier(C, NC_SPACE | ND_SPACE_IMAGE, nullptr);
  return OPERATOR_FINISHED;
}

void PAINT_OT_material_canvas_cycle(wmOperatorType *ot)
{
  ot->name = "Cycle Material Paint Canvas";
  ot->idname = "PAINT_OT_material_canvas_cycle";
  ot->description =
      "Show the next texture paint slot of the active material in the Image Editor (PBR paint)";
  ot->exec = material_canvas_cycle_exec;
  ot->poll = material_canvas_cycle_poll;
  ot->flag = OPTYPE_REGISTER;

  RNA_def_boolean(
      ot->srna, "reverse", false, "Reverse", "Step to the previous slot instead of the next");
  RNA_def_boolean(ot->srna,
                  "keep_view",
                  true,
                  "Keep View",
                  "Preserve the current zoom and pan instead of adopting the next image's "
                  "remembered view");
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Cycle Material View Pass
 *
 * Steps the 3D Viewport's display of the active layered material through the paint passes, in the
 * same order the viewport's pass menu lists them. Combined is part of the cycle: stepping past the
 * last channel returns to the shaded material. Bound to `C` / `Shift-C` while a Paint toolbar brush
 * is active; the operator polls false for every other brush, so their brush shortcuts keep the
 * keys.
 * \{ */

bool paint_pbr_brush_type_active(bContext *C)
{
  const Brush *brush = BKE_paint_brush_for_read(BKE_paint_get_active_from_context(C));
  return brush != nullptr && ELEM(brush->sculpt_brush_type,
                                  SCULPT_BRUSH_TYPE_PAINT,
                                  SCULPT_BRUSH_TYPE_ERASE,
                                  SCULPT_BRUSH_TYPE_SMEAR,
                                  SCULPT_BRUSH_TYPE_TEXTURE_FILL,
                                  SCULPT_BRUSH_TYPE_CLONE);
}

static bool material_view_pass_cycle_poll(bContext *C)
{
  const SpaceLink *space = CTX_wm_space_data(C);
  if (space == nullptr || space->spacetype != SPACE_VIEW3D) {
    return false;
  }
  Object *ob = CTX_data_active_object(C);
  if (ob == nullptr || ob->type != OB_MESH || ob->mode != OB_MODE_SCULPT) {
    return false;
  }
  const Scene *scene = CTX_data_scene(C);
  if (scene == nullptr || scene->toolsettings == nullptr ||
      scene->toolsettings->paint_mode.canvas_source != PAINT_CANVAS_SOURCE_MATERIAL)
  {
    return false;
  }
  Material *ma = BKE_object_material_get(ob, ob->actcol);
  if (ma == nullptr || !BKE_paint_layers_is_layered(*ma) || !ID_IS_EDITABLE(&ma->id)) {
    return false;
  }
  /* A brush tool must keep C/Shift-C for its own brush shortcuts (Clay Strips, Crease Polish),
   * except in the Paint group where the pass cycle owns them. An operator tool (the Gradient layer
   * tool, masks, transforms) has no brush shortcut on C at all, so it always gets the pass cycle:
   * otherwise pressing C while the Gradient tool is active would switch to a Clay brush. The active
   * brush is not enough to tell the two apart, as it stays the last one used while an operator tool
   * is active; the tool reference is. */
  const bToolRef *tref = WM_toolsystem_ref_from_context(C);
  if (tref == nullptr || tref->runtime == nullptr) {
    return false;
  }
  if ((tref->runtime->flag & TOOLREF_FLAG_USE_BRUSHES) == 0) {
    return true;
  }
  return paint_pbr_brush_type_active(C);
}

static wmOperatorStatus material_view_pass_cycle_exec(bContext *C, wmOperator *op)
{
  Object *ob = CTX_data_active_object(C);
  Material *ma = (ob != nullptr) ? BKE_object_material_get(ob, ob->actcol) : nullptr;
  if (ma == nullptr) {
    return OPERATOR_CANCELLED;
  }

  Vector<int> passes;
  for (const int pass : BKE_paint_layers_view_passes()) {
    if (pass == PAINT_LAYER_PASS_COMBINED || BKE_paint_layers_view_pass_available(*ma, pass)) {
      passes.append(pass);
    }
  }
  if (passes.is_empty()) {
    return OPERATOR_CANCELLED;
  }

  const bool reverse = RNA_boolean_get(op->ptr, "reverse");
  const int count = int(passes.size());
  const int current = int(passes.first_index_of_try(BKE_paint_layers_view_pass_get(*ma)));
  const int next = (current < 0) ? (reverse ? count - 1 : 0) :
                                   (current + (reverse ? -1 : 1) + count) % count;
  if (!BKE_paint_layers_view_pass_set(*ma, passes[next])) {
    return OPERATOR_CANCELLED;
  }

  ED_paint_material_view_pass_apply(*CTX_data_main(C), *ma);
  return OPERATOR_FINISHED;
}

void PAINT_OT_material_view_pass_cycle(wmOperatorType *ot)
{
  ot->name = "Cycle Material View Pass";
  ot->idname = "PAINT_OT_material_view_pass_cycle";
  ot->description =
      "Show the next paint pass of the active layered material in the 3D Viewport (PBR paint)";
  ot->exec = material_view_pass_cycle_exec;
  ot->poll = material_view_pass_cycle_poll;
  ot->flag = OPTYPE_REGISTER;

  RNA_def_boolean(
      ot->srna, "reverse", false, "Reverse", "Step to the previous pass instead of the next");
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Freeze / Unfreeze a Layered Stack
 * \{ */

/** The material the Layer Material tab shows: the context's, or the active object's active one. */
static Material *paint_layers_freeze_material_get(bContext *C)
{
  if (Material *ma = static_cast<Material *>(
          CTX_data_pointer_get_type(C, "material", RNA_Material).data))
  {
    return ma;
  }
  Object *ob = CTX_data_active_object(C);
  return (ob != nullptr) ? BKE_object_material_get(ob, ob->actcol) : nullptr;
}

/**
 * Poll of the toggle: a layered, editable material. Freezing also needs a Principled BSDF the
 * frozen stack can wire into. Unfrozen OR frozen, the material must stay reachable: the poll never
 * validates the snapshot, and a material already frozen answers true even without a Principled
 * (node-tree edits are allowed while frozen, so the user can remove it; Unfreeze must still be
 * available to get back to a live stack).
 */
static bool paint_layers_freeze_toggle_poll(bContext *C)
{
  Material *ma = paint_layers_freeze_material_get(C);
  if (ma == nullptr || !BKE_paint_layers_is_layered(*ma)) {
    return false;
  }
  if (!ID_IS_EDITABLE(&ma->id) || ID_IS_OVERRIDE_LIBRARY(&ma->id)) {
    return false;
  }
  if (BKE_paint_layers_is_frozen(*ma)) {
    return true;
  }
  ChannelUnavailableReason reason = ChannelUnavailableReason::None;
  return BKE_paint_material_principled_find(*ma, reason) != nullptr;
}

/**
 * Start the source-graph cache bake a freeze is waiting on, through the existing manual operator.
 * Its own context lookup and poll resolve the same material this panel shows, so it is invoked
 * with this operator's context unchanged. \return true when a bake was started.
 */
static bool paint_layers_freeze_source_cache_update_start(bContext *C, wmOperator *op)
{
  wmOperatorType *cache_ot = WM_operatortype_find("MATERIAL_OT_source_cache_update", false);
  if (cache_ot == nullptr || !WM_operator_poll(C, cache_ot)) {
    return false;
  }
  const wmOperatorStatus status = WM_operator_name_call(
      C, "MATERIAL_OT_source_cache_update", wm::OpCallContext::ExecDefault, nullptr, nullptr);
  if ((status & OPERATOR_FINISHED) == 0) {
    return false;
  }
  BKE_report(op->reports,
             RPT_WARNING,
             "The material's source-graph cache bake has started; press Freeze again when it "
             "lands. The material is still live");
  return true;
}

static wmOperatorStatus paint_layers_freeze_toggle_exec(bContext *C, wmOperator *op)
{
  Material *ma = paint_layers_freeze_material_get(C);
  if (ma == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "No active layered material to freeze");
    return OPERATOR_CANCELLED;
  }
  Main &bmain = *CTX_data_main(C);
  /* The edit guard lives in BKE as well; this is the same refusal stated before any work starts,
   * so a linked material never reaches the freeze pipeline. */
  if (!ID_IS_EDITABLE(&ma->id) || ID_IS_OVERRIDE_LIBRARY(&ma->id)) {
    BKE_report(op->reports, RPT_ERROR, "A linked material cannot be frozen or unfrozen");
    return OPERATOR_CANCELLED;
  }
  /* A fresh press supersedes any deferred Freeze of this material: the branches below either start
   * one now, defer it again because the source is still rendering, or unfreeze. */
  ed::material_bake::paint_layers_freeze_defer_cancel(*ma);

  const bool frozen = BKE_paint_layers_is_frozen(*ma);
  if (frozen) {
    /* Unfreeze always succeeds on a material this file owns, including on a damaged snapshot: a
     * half-built snapshot must never trap the user in Frozen mode. */
    if (!BKE_paint_layers_unfreeze(bmain, *ma, op->reports)) {
      return OPERATOR_CANCELLED;
    }
    BKE_report(op->reports, RPT_INFO, "The material stack is live again");
  }
  else {
    /* A live Curve Patch session holds edits the user has not applied yet. Freeze captures the
     * material's current result, so apply the session first and land on the row that owns it;
     * otherwise the snapshot would silently describe the previous curve state. */
    if (ed::sculpt_paint::curve_patch_layer_commit_live_for_material(*C, *ma)) {
      BKE_report(op->reports, RPT_INFO, "Applied the live Curve Patch edit before freezing");
    }
    /* A source-graph stack composites over its cache; a stale or missing cache would freeze a
     * permanently wrong bottom. Do not refuse silently: name the requirement and, when this
     * context can run it, start the cache bake the user would otherwise have to find. */
    if (!BKE_paint_layers_frozen_source_ready(*ma)) {
      BKE_report(op->reports,
                 RPT_WARNING,
                 "The material's source-graph cache is not up to date; it has to be baked before "
                 "freezing");
      if (!paint_layers_freeze_source_cache_update_start(C, op)) {
        BKE_report(op->reports,
                   RPT_ERROR,
                   "The source-graph cache cannot be updated from here; update it with "
                   "MATERIAL_OT_source_cache_update and freeze again. The material is left live");
        return OPERATOR_CANCELLED;
      }
      return OPERATOR_CANCELLED;
    }
    /* A Canvas or narrowed Material row lays the maps its render produced, so the shader bake has to
     * wait for them. A Live row's source graph is evaluated by the bake itself, so its missing map
     * does not block a window freeze (the CPU composite, the fallback, still needs it and defers
     * from there). Start the due Canvas/narrowed renders and defer the freeze until they land:
     * rendering synchronously here would hold the UI for as long as the source takes, which on a 4K
     * material is minutes. */
    if (BKE_paint_layers_frozen_material_rows_need_maps(*ma)) {
      /* One press: the source renders start now and the freeze follows when they land, both with
       * the status bar's progress. */
      ed::material_bake::paint_layers_freeze_defer(bmain, *ma);
      BKE_report(op->reports,
                 RPT_INFO,
                 "Baking the Material layer's source; the stack will freeze when it lands");
      return OPERATOR_FINISHED;
    }
    /* A window runs the freeze as a progress job: channel composites and the commit are heavy
     * enough to block the UI on a large stack, and the job's end callback pushes the one undo step
     * the whole snapshot needs. Background and script calls keep the synchronous wrapper below. */
    wmWindowManager *wm = CTX_wm_manager(C);
    wmWindow *win = CTX_wm_window(C);
    if (wm != nullptr && win != nullptr) {
      if (ed::material_bake::paint_layers_freeze_job_in_flight(*wm, *ma)) {
        BKE_report(op->reports, RPT_WARNING, "The material stack is already being frozen");
        return OPERATOR_CANCELLED;
      }
      bool deferred = false;
      if (!ed::material_bake::paint_layers_freeze_job_start(
              *wm, win, bmain, *ma, op->reports, &deferred))
      {
        if (deferred) {
          /* The CPU fallback would read a Live row's rendered map that is still landing. The
           * deferral is already queued; this is a Freeze that will happen, not a refusal. */
          BKE_report(op->reports,
                     RPT_INFO,
                     "Baking the Material layer's source; the stack will freeze when it lands");
          WM_event_add_notifier(C, NC_MATERIAL | ND_SHADING, &ma->id);
          return OPERATOR_FINISHED;
        }
        /* The refusal (a running freeze, a bake of this material, or no window) is reported. */
        return OPERATOR_CANCELLED;
      }
      WM_event_add_notifier(C, NC_MATERIAL | ND_SHADING, &ma->id);
      BKE_report(op->reports, RPT_INFO, "Freezing the material stack...");
      return OPERATOR_FINISHED;
    }
    if (!BKE_paint_layers_freeze(bmain, *ma, op->reports)) {
      /* The pipeline reports its own reason and has already restored the live stack. */
      return OPERATOR_CANCELLED;
    }
    /* Report the size the user just committed to; the panel shows the same number. */
    const double frozen_mib = double(BKE_paint_layers_frozen_size_bytes(*ma)) / (1024.0 * 1024.0);
    BKE_reportf(op->reports,
                RPT_INFO,
                "The material stack is frozen (%.1f MiB)",
                frozen_mib);
  }

  WM_event_add_notifier(C, NC_MATERIAL | ND_SHADING, &ma->id);
  /* Same undo pattern as #material_paint_source_material_set and
   * #brush_layer_source_assign_from_stack_exec in this file: the step is pushed by hand and the
   * operator carries #OPTYPE_REGISTER only, so one undo step puts the flag, the snapshot, the
   * instance and the packed images back together. */
  ED_undo_push(C, frozen ? "Unfreeze Material Stack" : "Freeze Material Stack");
  return OPERATOR_FINISHED;
}

void PAINT_OT_paint_layers_freeze_toggle(wmOperatorType *ot)
{
  ot->name = "Freeze Material Stack";
  ot->idname = "PAINT_OT_paint_layers_freeze_toggle";
  ot->description =
      "Freeze the layered material into packed channel images, or unfreeze it and restore live "
      "stack editing";

  ot->exec = paint_layers_freeze_toggle_exec;
  ot->poll = paint_layers_freeze_toggle_poll;

  ot->flag = OPTYPE_REGISTER;
}

/** \} */

void PAINT_OT_material_paint_source_mode_set(wmOperatorType *ot)
{
  /* Mirrors #prop_source_mode_items in `rna_brush.cc`; the panel draws its own labels, so these
   * exist only to carry the value. */
  static const EnumPropertyItem mode_items[] = {
      {BRUSH_MATERIAL_PAINT_SOURCE_MAPS, "MAPS", 0, "Maps", ""},
      {BRUSH_MATERIAL_PAINT_SOURCE_MATERIAL, "MATERIAL", 0, "Material", ""},
      {0, nullptr, 0, nullptr, nullptr},
  };

  ot->name = "Set Material Paint Source Mode";
  ot->idname = "PAINT_OT_material_paint_source_mode_set";
  ot->description =
      "Choose where the brush takes its channel textures from, making the brush local first when "
      "a source material requires it";
  ot->exec = material_paint_source_mode_set_exec;
  ot->poll = ED_operator_object_active_editable;
  /* No #OPTYPE_UNDO, matching #IMAGE_GRID_OT_assign_texture, the other operator that makes a brush
   * local. Brushes are outside memfile undo (their persistence goes through
   * #BKE_brush_tag_unsaved_changes), so pushing an undo step that both creates a brush ID and
   * swaps the active one is what leaves the reference dangling on the next undo. */
  ot->flag = OPTYPE_REGISTER;

  ot->prop = RNA_def_enum(ot->srna,
                          "mode",
                          mode_items,
                          BRUSH_MATERIAL_PAINT_SOURCE_MAPS,
                          "Mode",
                          "Where the brush takes its channel textures from");
}

void PAINT_OT_material_paint_source_material_set(wmOperatorType *ot)
{
  ot->name = "Assign Material to Brush";
  ot->idname = "PAINT_OT_material_paint_source_material_set";
  ot->description = "Assign a source material to the active paint brush for PBR baking";
  ot->exec = material_paint_source_material_set_exec;
  ot->poll = ED_operator_object_active_editable;
  /* Push undo manually inside exec for unlinked IDs. */
  ot->flag = OPTYPE_REGISTER | OPTYPE_INTERNAL;

  WM_operator_properties_id_lookup(ot, true);
}

void PAINT_OT_brush_layer_source_assign_from_stack(wmOperatorType *ot)
{
  ot->name = "Use as Brush Source";
  ot->idname = "PAINT_OT_brush_layer_source_assign_from_stack";
  ot->description =
      "Use a layered material's stack row as the active PBR Paint brush's Layer source";
  ot->exec = brush_layer_source_assign_from_stack_exec;
  ot->poll = brush_layer_source_assign_from_stack_poll;
  ot->flag = OPTYPE_REGISTER | OPTYPE_INTERNAL;

  WM_operator_properties_id_lookup(ot, true);
  RNA_def_string(ot->srna,
                 "marker",
                 nullptr,
                 0,
                 "Marker",
                 "Marker of the stack row to use as the source");
}

void PAINT_OT_brush_layer_source_update(wmOperatorType *ot)
{
  ot->name = "Update Brush Layer Source";
  ot->idname = "PAINT_OT_brush_layer_source_update";
  ot->description =
      "Bake the Layer source now instead of waiting for the automatic refresh, or when the "
      "source is set to Manual";
  ot->exec = brush_layer_source_update_exec;
  ot->poll = brush_layer_source_update_poll;
  ot->flag = OPTYPE_REGISTER;
}

void PAINT_OT_material_paint_brush_ensure(wmOperatorType *ot)
{
  ot->name = "Enable Material Paint Channels for Brush";
  ot->idname = "PAINT_OT_material_paint_brush_ensure";
  ot->description = "Initialize per-channel material paint values for the active brush";
  ot->exec = material_paint_brush_ensure_exec;
  ot->poll = ED_operator_object_active_editable;
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;
}

static wmOperatorStatus material_erase_brush_add_exec(bContext *C, wmOperator *op)
{
  Main &bmain = *CTX_data_main(C);
  Scene &scene = *CTX_data_scene(C);
  /* The poll guarantees Sculpt Mode, so the Sculpt paint settings exist. */
  Paint *paint = &CTX_data_tool_settings(C)->sculpt->paint;

  /* Reuse the local Erase brush when one exists: re-running the operator after another tool took
   * over must return to the same brush instead of piling up duplicates. A linked Erase brush is
   * not reused - it would keep its library defaults and cannot be freely configured. */
  bool created = false;
  Brush *brush = BKE_brush_material_erase_ensure(bmain, scene, *paint, &created);
  if (!created) {
    BKE_reportf(op->reports, RPT_INFO, "Reusing Erase brush \"%s\"", brush->id.name + 2);
  }

  /* In Mask mode the Erase brush becomes the Mask brush, so the remembered Mask brush follows the
   * user's choice. */
  const bool in_mask_mode = scene.toolsettings->paint_mode.layer_target_mode ==
                            PAINT_LAYER_TARGET_MASK;
  const bool activated = in_mask_mode ?
                             BKE_paint_material_mask_brush_set(scene, *paint, brush) :
                             BKE_paint_brush_set_synced(scene, *paint, brush);
  if (!activated) {
    BKE_report(op->reports, RPT_ERROR, "Could not activate the Erase brush");
    return OPERATOR_CANCELLED;
  }

  WM_event_add_notifier(C, NC_BRUSH | NA_EDITED, brush);
  return OPERATOR_FINISHED;
}

void PAINT_OT_material_erase_brush_add(wmOperatorType *ot)
{
  ot->name = "Add Erase Brush";
  ot->idname = "PAINT_OT_material_erase_brush_add";
  ot->description =
      "Create or activate an Erase brush for Sculpt Mode PBR Paint: true erase removes "
      "coverage from the active channels";
  ot->exec = material_erase_brush_add_exec;
  ot->poll = ed::sculpt_paint::sculpt_mode_poll;
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;
}

static wmOperatorStatus material_mask_brush_reset_exec(bContext *C, wmOperator *op)
{
  Main &bmain = *CTX_data_main(C);
  Scene &scene = *CTX_data_scene(C);
  Paint *paint = BKE_paint_get_active_from_context(C);
  if (paint == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "No active paint");
    return OPERATOR_CANCELLED;
  }
  /* The remembered Mask brush only exists while the paint target is the mask, so resetting it
   * outside Mask mode would have nothing to reset. */
  if (scene.toolsettings->paint_mode.layer_target_mode != PAINT_LAYER_TARGET_MASK) {
    BKE_report(op->reports, RPT_ERROR, "Reset is only available while painting a mask");
    return OPERATOR_CANCELLED;
  }

  Brush *brush = BKE_brush_material_mask_ensure(bmain, scene, *paint);
  if (!BKE_paint_material_mask_brush_set(scene, *paint, brush)) {
    BKE_report(op->reports, RPT_ERROR, "Could not activate the default Mask brush");
    return OPERATOR_CANCELLED;
  }

  WM_event_add_notifier(C, NC_BRUSH | NA_EDITED, brush);
  return OPERATOR_FINISHED;
}

static bool material_mask_brush_reset_poll(bContext *C)
{
  return ed::sculpt_paint::sculpt_mode_poll(C) || image_texture_paint_poll(C);
}

void PAINT_OT_material_mask_brush_reset(wmOperatorType *ot)
{
  ot->name = "Reset Mask Brush";
  ot->idname = "PAINT_OT_material_mask_brush_reset";
  ot->description = "Switch the Mask to the default Mask brush";
  ot->exec = material_mask_brush_reset_exec;
  ot->poll = material_mask_brush_reset_poll;
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;
}

static wmOperatorStatus material_paint_images_ensure_exec(bContext *C, wmOperator *op)
{
  Object *ob = CTX_data_active_object(C);
  if (ob == nullptr || ob->type != OB_MESH) {
    BKE_report(op->reports, RPT_ERROR, "Active object must be a mesh");
    return OPERATOR_CANCELLED;
  }

  Paint *paint = BKE_paint_get_active_from_context(C);
  Brush *brush = paint ? BKE_paint_brush(paint) : nullptr;
  if (brush == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "No active paint brush");
    return OPERATOR_CANCELLED;
  }
  BKE_brush_material_paint_ensure(brush);
  if (brush->material_paint == nullptr) {
    return OPERATOR_CANCELLED;
  }

  Scene *scene = CTX_data_scene(C);
  PaintModeSettings &mode_settings = scene->toolsettings->paint_mode;
  Main *bmain = CTX_data_main(C);
  const BrushMaterialPaint &brush_paint = *brush->material_paint;
  const PaintMaterialImagesEnsureResult ensure_result = BKE_paint_material_images_ensure_writable(
      *bmain, *ob, brush_paint, mode_settings, paint->visible_material_channels);
  const int created = ensure_result.created;
  if (ensure_result.conflicting_layer_ids) {
    BKE_report(op->reports,
               RPT_WARNING,
               "Enabled channels already belong to different paint layers; "
               "the new maps were put in a new layer");
  }
  int missing = 0;

  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    if (!info.supports_image_paint) {
      continue;
    }
    if (!BKE_paint_material_channel_writes_to_target(
            brush_paint, mode_settings, paint->visible_material_channels, info.channel))
    {
      continue;
    }
    /* A channel the material's set leaves out is not a missing map: the user switched it off. */
    if (!BKE_paint_material_channel_in_active_set(*ob, info.channel)) {
      continue;
    }
    Image *image = nullptr;
    ImageUser *iuser = nullptr;
    if (!BKE_paint_principled_channel_image_get(*ob, info.channel, &image, &iuser, &mode_settings))
    {
      missing++;
      BKE_reportf(op->reports,
                  RPT_WARNING,
                  "%s channel has no paintable image texture on the active material",
                  info.ui_name);
    }
  }

  if (created == 0 && missing == 0) {
    BKE_report(op->reports, RPT_INFO, "All enabled channels already have image maps");
  }
  else if (created > 0) {
    BKE_reportf(op->reports, RPT_INFO, "Created %d material paint image map(s)", created);
  }

  ED_space_image_paint_auto_select_material_canvas(bmain, ob);

  WM_event_add_notifier(C, NC_MATERIAL | ND_SHADING, nullptr);
  WM_event_add_notifier(C, NC_NODE | NA_EDITED, nullptr);
  return (created > 0 || missing == 0) ? OPERATOR_FINISHED : OPERATOR_CANCELLED;
}

void PAINT_OT_material_paint_images_ensure(wmOperatorType *ot)
{
  ot->name = "Create PBR Paint Maps";
  ot->idname = "PAINT_OT_material_paint_images_ensure";
  ot->description =
      "Create missing Image Texture nodes on the active material's Principled BSDF for enabled "
      "PBR Paint channels";
  ot->exec = material_paint_images_ensure_exec;
  ot->poll = ED_operator_object_active_editable;
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;
}

static bool material_paint_brush_sync_poll(bContext *C)
{
  if (!ED_operator_object_active_editable(C)) {
    return false;
  }
  /* Texture Paint shares Image Paint's brush with the Image Editor. Sync from that mode would
   * overwrite an already configured Image Editor: Paint / Sculpt pair. */
  const Object *ob = CTX_data_active_object(C);
  if (ob != nullptr && (ob->mode & OB_MODE_TEXTURE_PAINT)) {
    return false;
  }
  return true;
}

enum eMaterialPaintBrushSyncDirection {
  MATERIAL_PAINT_BRUSH_SYNC_IMAGE_TO_SCULPT = 0,
  MATERIAL_PAINT_BRUSH_SYNC_SCULPT_TO_IMAGE = 1,
};

static const EnumPropertyItem material_paint_brush_sync_direction_items[] = {
    {MATERIAL_PAINT_BRUSH_SYNC_IMAGE_TO_SCULPT,
     "IMAGE_TO_SCULPT",
     0,
     "Image Editor to Sculpt Mode",
     "Use the Image Editor Paint brush and settings in Sculpt Mode"},
    {MATERIAL_PAINT_BRUSH_SYNC_SCULPT_TO_IMAGE,
     "SCULPT_TO_IMAGE",
     0,
     "Sculpt Mode to Image Editor",
     "Use the Sculpt Mode brush and settings in the Image Editor"},
    {0, nullptr, 0, nullptr, nullptr},
};

static wmOperatorStatus material_paint_brush_sync_exec(bContext *C, wmOperator *op)
{
  Scene *scene = CTX_data_scene(C);
  ToolSettings *ts = scene->toolsettings;
  if (ts->sculpt == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "Sculpt Mode paint is not available");
    return OPERATOR_CANCELLED;
  }
  Paint *sculpt_paint = &ts->sculpt->paint;
  Paint *image_paint = &ts->imapaint.paint;

  const int direction = RNA_enum_get(op->ptr, "direction");
  const bool image_to_sculpt = direction == MATERIAL_PAINT_BRUSH_SYNC_IMAGE_TO_SCULPT;
  Paint *source = image_to_sculpt ? image_paint : sculpt_paint;
  Paint *destination = image_to_sculpt ? sculpt_paint : image_paint;

  Brush *source_brush = BKE_paint_brush(source);
  if (source_brush == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "The source editor has no active brush to sync from");
    return OPERATOR_CANCELLED;
  }

  /* This is a one-shot copy: it deliberately bypasses the automatic sync flag and, just as
   * deliberately, leaves that flag alone so the two editors stay independent afterwards. Make the
   * source brush valid for the receiving mode before assigning it. */
  BLI_assert(destination->runtime != nullptr);
  if (!BKE_paint_can_use_brush(destination, source_brush)) {
    if (destination->runtime->ob_mode == OB_MODE_SCULPT) {
      BKE_brush_enable_sculpt_mode_from_image_paint(source_brush);
    }
    else {
      source_brush->ob_mode |= destination->runtime->ob_mode;
    }
    BKE_brush_tag_unsaved_changes(source_brush);
    BKE_reportf(op->reports,
                RPT_INFO,
                "Enabled this paint mode on brush \"%s\" so it could be synced here",
                source_brush->id.name + 2);
  }

  if (!BKE_paint_material_brush_sync_directional(scene, source, destination)) {
    BKE_report(op->reports, RPT_ERROR, "Sync Brush requires the Material canvas in both editors");
    return OPERATOR_CANCELLED;
  }

  /* Keep the receiving editor's tool and its brush bindings pointing at the brush that was just
   * assigned; only possible for the editor the operator was called from. */
  if (destination == BKE_paint_get_active_from_context(C)) {
    WM_toolsystem_activate_brush_and_tool(C, destination, source_brush);
  }

  WM_event_add_notifier(C, NC_BRUSH | NA_SELECTED, source_brush);
  WM_event_add_notifier(C, NC_SCENE | ND_TOOLSETTINGS, nullptr);
  return OPERATOR_FINISHED;
}

void PAINT_OT_material_paint_brush_sync(wmOperatorType *ot)
{
  ot->name = "Sync Brush";
  ot->idname = "PAINT_OT_material_paint_brush_sync";
  ot->description =
      "Copy the brush and PBR paint settings once between Sculpt Mode and the Image Editor, "
      "without turning on automatic sync";
  ot->exec = material_paint_brush_sync_exec;
  ot->poll = material_paint_brush_sync_poll;
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;
  ot->prop = RNA_def_enum(ot->srna,
                          "direction",
                          material_paint_brush_sync_direction_items,
                          0,
                          "Direction",
                          "Choose which editor provides the brush and PBR paint settings");
}

static void BRUSH_OT_stencil_reset_transform(wmOperatorType *ot)
{
  /* identifiers */
  ot->name = "Reset Transform";
  ot->description = "Reset the stencil transformation to the default";
  ot->idname = "BRUSH_OT_stencil_reset_transform";

  /* API callbacks. */
  ot->exec = stencil_reset_transform_exec;
  ot->poll = stencil_control_poll;

  /* flags */
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;

  RNA_def_boolean(
      ot->srna, "mask", false, "Modify Mask Stencil", "Modify either the primary or mask stencil");
}

static const EnumPropertyItem brush_override_group_items[] = {
    {int(BrushOverrideGroup::FaceSets), "FACE_SETS", 0, "Face Sets", ""},
    {int(BrushOverrideGroup::Stroke), "STROKE", 0, "Stroke", ""},
    {int(BrushOverrideGroup::Falloff), "FALLOFF", 0, "Falloff", ""},
    {0, nullptr, 0, nullptr, nullptr},
};

static bool *brush_override_group_flag(Paint *paint, const BrushOverrideGroup group)
{
  switch (group) {
    case BrushOverrideGroup::FaceSets:
      return &paint->runtime->override_face_sets;
    case BrushOverrideGroup::Stroke:
      return &paint->runtime->override_stroke;
    case BrushOverrideGroup::Falloff:
      return &paint->runtime->override_falloff;
  }
  BLI_assert_unreachable();
  return nullptr;
}

static bool brush_group_override_toggle_poll(bContext *C)
{
  const Paint *paint = BKE_paint_get_active_from_context(C);
  return paint != nullptr && paint->runtime != nullptr &&
         BKE_paint_brush_for_read(paint) != nullptr;
}

static wmOperatorStatus brush_group_override_toggle_invoke(bContext *C,
                                                           wmOperator *op,
                                                           const wmEvent *event)
{
  Main *bmain = CTX_data_main(C);
  Paint *paint = BKE_paint_get_active_from_context(C);
  const BrushOverrideGroup group = BrushOverrideGroup(RNA_enum_get(op->ptr, "group"));

  if (event->modifier & KM_ALT) {
    if (!BKE_paint_brush_group_reset_from_asset(
            bmain, CTX_data_scene(C), paint, group, op->reports))
    {
      return OPERATOR_CANCELLED;
    }
    WM_main_add_notifier(NC_BRUSH | NA_EDITED, nullptr);
    WM_main_add_notifier(NC_TEXTURE | ND_NODES, nullptr);
    return OPERATOR_FINISHED;
  }

  bool *flag = brush_override_group_flag(paint, group);
  *flag = !*flag;
  WM_main_add_notifier(NC_BRUSH | NA_EDITED, nullptr);
  return OPERATOR_FINISHED;
}

void PAINT_OT_brush_group_override_toggle(wmOperatorType *ot)
{
  ot->name = "Toggle Brush Group Override";
  ot->description =
      "Keep this group of brush settings when switching brushes during this session. "
      "Alt click reverts the group to the values stored in the brush asset";
  ot->idname = "PAINT_OT_brush_group_override_toggle";

  ot->invoke = brush_group_override_toggle_invoke;
  ot->poll = brush_group_override_toggle_poll;

  ot->flag = OPTYPE_INTERNAL;

  RNA_def_enum(ot->srna,
               "group",
               brush_override_group_items,
               int(BrushOverrideGroup::Stroke),
               "Group",
               "Which group of brush settings to toggle");
}

/* -------------------------------------------------------------------- */
/** \name Curve Patch Texture Slots
 * \{ */

static bool curve_patch_texture_slot_poll(bContext *C)
{
  const Paint *paint = BKE_paint_get_active_from_context(C);
  if (paint == nullptr) {
    return false;
  }
  const Brush *brush = BKE_paint_brush_for_read(paint);
  /* Curve Patch is sculpt-only, so the slots it draws from are meaningless anywhere else. Without
   * this the operators run in vertex, weight and texture paint, editing a list nothing reads. */
  return brush != nullptr && (brush->ob_mode & OB_MODE_SCULPT) != 0 &&
         bke::brush::supports_curve_patch(*brush);
}

static wmOperatorStatus curve_patch_texture_slot_add_exec(bContext *C, wmOperator * /*op*/)
{
  Paint *paint = BKE_paint_get_active_from_context(C);
  Brush *brush = BKE_paint_brush(paint);

  BKE_brush_curve_patch_texture_slot_add(*brush);

  /* Brushes are assets: without this the edit looks saved and is lost on reload. Every RNA setter
   * on this same sub-struct tags it, so the operators have to as well. */
  BKE_brush_tag_unsaved_changes(brush);
  WM_event_add_notifier(C, NC_BRUSH | NA_EDITED, brush);
  return OPERATOR_FINISHED;
}

static void BRUSH_OT_curve_patch_texture_slot_add(wmOperatorType *ot)
{
  ot->name = "Add Curve Patch Texture";
  ot->description = "Add a texture slot to the brush's Curve Patch texture list";
  ot->idname = "BRUSH_OT_curve_patch_texture_slot_add";

  ot->exec = curve_patch_texture_slot_add_exec;
  ot->poll = curve_patch_texture_slot_poll;

  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;
}

static wmOperatorStatus curve_patch_texture_slot_remove_exec(bContext *C, wmOperator * /*op*/)
{
  Paint *paint = BKE_paint_get_active_from_context(C);
  Brush *brush = BKE_paint_brush(paint);

  BrushCurvePatchTextureSlot *slot = static_cast<BrushCurvePatchTextureSlot *>(
      BLI_findlink(&brush->curve_patch.texture_slots, brush->curve_patch.texture_active_index));
  const int removed_index = slot ? BLI_findindex(&brush->curve_patch.texture_slots, slot) : -1;
  if (slot == nullptr || removed_index == -1 ||
      !BKE_brush_curve_patch_texture_slot_remove(*brush, *slot))
  {
    return OPERATOR_CANCELLED;
  }

  /* POINTS stamps keep per-point slot indices: the removed slot's points fall back to Auto and
   * the points naming later slots shift down with them. */
  {
    const int old_count = int(brush->curve_patch.texture_slots.count()) + 1;
    Array<int> old_to_new(old_count);
    for (const int i : old_to_new.index_range()) {
      old_to_new[i] = (i < removed_index) ? i : (i == removed_index ? -1 : i - 1);
    }
    ed::sculpt_paint::curve_patch_point_texture_remap_live(*brush, old_to_new.as_span());
  }

  BKE_brush_tag_unsaved_changes(brush);
  WM_event_add_notifier(C, NC_BRUSH | NA_EDITED, brush);
  return OPERATOR_FINISHED;
}

static void BRUSH_OT_curve_patch_texture_slot_remove(wmOperatorType *ot)
{
  ot->name = "Remove Curve Patch Texture";
  ot->description = "Remove the active texture slot from the brush's Curve Patch texture list";
  ot->idname = "BRUSH_OT_curve_patch_texture_slot_remove";

  ot->exec = curve_patch_texture_slot_remove_exec;
  ot->poll = curve_patch_texture_slot_poll;

  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;
}

static wmOperatorStatus curve_patch_texture_slot_move_exec(bContext *C, wmOperator *op)
{
  Paint *paint = BKE_paint_get_active_from_context(C);
  Brush *brush = BKE_paint_brush(paint);

  BrushCurvePatchTextureSlot *slot = static_cast<BrushCurvePatchTextureSlot *>(
      BLI_findlink(&brush->curve_patch.texture_slots, brush->curve_patch.texture_active_index));
  if (slot == nullptr) {
    return OPERATOR_CANCELLED;
  }

  const int direction = RNA_enum_get(op->ptr, "type");
  /* `0` is admitted because the `type` enum's DEFAULT is 0 and no item carries that value: running
   * the operator without setting `type` (F3 search, a bare `bpy.ops` call) would otherwise abort a
   * debug build. `BLI_listbase_link_move()` early-returns on a zero step. Same reasoning, and the
   * same admitted value, as `palette_color_move_exec()`. */
  BLI_assert(ELEM(direction, -1, 0, 1));
  if (BLI_listbase_link_move(&brush->curve_patch.texture_slots, slot, direction)) {
    brush->curve_patch.texture_active_index += direction;
    /* POINTS stamps keep per-point slot indices: a moved slot's points follow it. A one-step
     * move swaps the slot with its neighbor, so the remap is that swap. */
    if (ELEM(direction, -1, 1)) {
      const int count = int(brush->curve_patch.texture_slots.count());
      const int moved = BLI_findindex(&brush->curve_patch.texture_slots, slot);
      const int old_index = moved - direction;
      if (moved >= 0 && old_index >= 0 && old_index < count && old_index != moved) {
        Array<int> old_to_new(count);
        for (const int i : old_to_new.index_range()) {
          old_to_new[i] = i;
        }
        old_to_new[moved] = old_index;
        old_to_new[old_index] = moved;
        ed::sculpt_paint::curve_patch_point_texture_remap_live(*brush, old_to_new.as_span());
      }
    }

    BKE_brush_tag_unsaved_changes(brush);
    WM_event_add_notifier(C, NC_BRUSH | NA_EDITED, brush);
  }

  return OPERATOR_FINISHED;
}

static void BRUSH_OT_curve_patch_texture_slot_move(wmOperatorType *ot)
{
  static const EnumPropertyItem slot_move[] = {
      {-1, "UP", 0, "Up", ""},
      {1, "DOWN", 0, "Down", ""},
      {0, nullptr, 0, nullptr, nullptr},
  };

  ot->name = "Move Curve Patch Texture";
  ot->description = "Move the active texture slot up or down in the list";
  ot->idname = "BRUSH_OT_curve_patch_texture_slot_move";

  ot->exec = curve_patch_texture_slot_move_exec;
  ot->poll = curve_patch_texture_slot_poll;

  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;

  ot->prop = RNA_def_enum(ot->srna, "type", slot_move, 0, "Type", "");
}

static wmOperatorStatus curve_patch_pbr_slot_from_brush_exec(bContext *C, wmOperator *op)
{
  Paint *paint = BKE_paint_get_active_from_context(C);
  Brush *brush = paint != nullptr ? BKE_paint_brush(paint) : nullptr;
  /* Same editable rule the drop targets apply: linked data can only be edited where its library
   * allows it, and an override's assigned pointers are not the override's to rewrite. */
  if (brush == nullptr || !ID_IS_EDITABLE(&brush->id) || ID_IS_OVERRIDE_LIBRARY(&brush->id)) {
    BKE_report(op->reports, RPT_ERROR, "Cannot edit linked brush data");
    return OPERATOR_CANCELLED;
  }
  BrushCurvePatchTextureSlot *slot = static_cast<BrushCurvePatchTextureSlot *>(
      BLI_findlink(&brush->curve_patch.texture_slots, brush->curve_patch.texture_active_index));
  if (slot == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "No active Curve Patch texture slot");
    return OPERATOR_CANCELLED;
  }
  if (slot->kind != BRUSH_CURVE_PATCH_SLOT_PBR) {
    BKE_report(op->reports, RPT_ERROR, "The active Curve Patch slot is not a PBR set");
    return OPERATOR_CANCELLED;
  }

  /* Seed the PBR set from the brush's own PBR Paint channels: each channel's source image moves
   * over (the TEXTURE wrapper it rides in stays the brush's), the channel is enabled only when
   * the brush paints it. Channels without a source are left as-is: images already dropped into
   * the set are data the user entered, not brush state to overwrite. */
  if (brush->material_paint == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "The brush has no PBR Paint channels");
    return OPERATOR_CANCELLED;
  }
  const BrushMaterialPaint &brush_paint = *brush->material_paint;
  bool any = false;
  for (int i = 0; i < PAINT_MATERIAL_CHANNEL_NUM; i++) {
    const BrushMaterialPaintChannel &channel = brush_paint.channels[i];
    if (channel.source_mtex.tex == nullptr || channel.source_mtex.tex->type != TEX_IMAGE ||
        channel.source_mtex.tex->ima == nullptr)
    {
      continue;
    }
    any = true;
    if (BKE_brush_curve_patch_slot_image_get(*slot, i) != nullptr) {
      /* Already filled by the user: neither the image nor its enabled state is the brush's to
       * overwrite. */
      continue;
    }
    ed::sculpt_paint::curve_patch_slot_channel_assign(
        *brush, *slot, i, *channel.source_mtex.tex->ima, channel.use != 0);
  }
  if (!any) {
    BKE_report(
        op->reports, RPT_WARNING, "The brush's PBR Paint channels have no image sources to copy");
    return OPERATOR_CANCELLED;
  }

  BKE_brush_tag_unsaved_changes(brush);
  WM_event_add_notifier(C, NC_BRUSH | NA_EDITED, brush);
  return OPERATOR_FINISHED;
}

static void BRUSH_OT_curve_patch_pbr_slot_from_brush(wmOperatorType *ot)
{
  ot->name = "PBR Set from Brush";
  ot->description =
      "Fill the active slot's channels from the brush's own PBR Paint channel source images";
  ot->idname = "BRUSH_OT_curve_patch_pbr_slot_from_brush";

  ot->exec = curve_patch_pbr_slot_from_brush_exec;
  ot->poll = curve_patch_texture_slot_poll;

  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;
}

/** \} */

/**************************** registration **********************************/

void ED_operatormacros_paint()
{
  wmOperatorType *ot;
  wmOperatorTypeMacro *otmacro;

  ot = WM_operatortype_append_macro("PAINTCURVE_OT_add_point_slide",
                                    "Add Curve Point and Slide",
                                    "Add new curve point and slide it",
                                    OPTYPE_REGISTER);
  ot->description = "Add new curve point and slide it";
  WM_operatortype_macro_define(ot, "PAINTCURVE_OT_add_point");
  otmacro = WM_operatortype_macro_define(ot, "PAINTCURVE_OT_slide");
  RNA_boolean_set(otmacro->ptr, "align", true);
  RNA_boolean_set(otmacro->ptr, "select", false);

  ot = WM_operatortype_append_macro("PAINTCURVE_OT_duplicate_move",
                                    "Duplicate Curve Spline and Move",
                                    "Duplicate selected paint curve splines and move them",
                                    OPTYPE_UNDO | OPTYPE_REGISTER);
  WM_operatortype_macro_define(ot, "PAINTCURVE_OT_duplicate");
  otmacro = WM_operatortype_macro_define(ot, "TRANSFORM_OT_translate");
  RNA_boolean_set(otmacro->ptr, "use_proportional_edit", false);
  RNA_boolean_set(otmacro->ptr, "mirror", false);

  /* "Deselect All Masks" clears two selections whose undo lives in two stacks: the paint mask in
   * the image undo step (#PAINT_OT_image_select_none pushes it manually and carries no
   * #OPTYPE_UNDO), and the face selection paint mask in the global memfile stack
   * (#PAINT_OT_paint_mask_none). The macro keeps them as two separate operator calls instead of
   * one exec writing into both undo systems, so each stack still rolls back its own data. */
  ot = WM_operatortype_append_macro("PAINT_OT_image_select_masks_none",
                                    "Deselect All Masks",
                                    "Deselect the paint mask and the face selection mask of the "
                                    "canvas objects",
                                    OPTYPE_UNDO | OPTYPE_REGISTER);
  WM_operatortype_macro_define(ot, "PAINT_OT_image_select_none");
  WM_operatortype_macro_define(ot, "PAINT_OT_paint_mask_none");
}

void ED_operatortypes_paint()
{
  /* The generated paint-layer trees are rewritten after an operator's undo push, so the undo tags
   * do not describe them; the module takes part in the decode itself. */
  UndoMemfileDecodeHooks undo_hooks;
  undo_hooks.pre_decode = BKE_paint_layers_undo_prepare;
  undo_hooks.post_decode = BKE_paint_layers_undo_validate;
  ED_undosys_memfile_decode_hooks_add(undo_hooks);

  /* The paint selection masks are runtime-only: a memfile decode that passes over their image
   * (e.g. the first Ctrl+Z over a stroke) must not take the selection with it. */
  UndoMemfileDecodeHooks selection_hooks;
  selection_hooks.pre_decode = BKE_image_paint_selection_undo_prepare;
  selection_hooks.post_decode = BKE_image_paint_selection_undo_restore;
  ED_undosys_memfile_decode_hooks_add(selection_hooks);

  /* palette */
  using namespace blender::ed::sculpt_paint;
  using namespace blender::ed::sculpt_paint::projection;
  using namespace blender::ed::sculpt_paint::uv_mapping;
  WM_operatortype_append(PALETTE_OT_new);
  WM_operatortype_append(PALETTE_OT_color_add);
  WM_operatortype_append(PALETTE_OT_color_delete);

  WM_operatortype_append(PALETTE_OT_extract_from_image);
  WM_operatortype_append(PALETTE_OT_sort);
  WM_operatortype_append(PALETTE_OT_color_move);
  WM_operatortype_append(PALETTE_OT_join);

  /* paint curve */
  WM_operatortype_append(PAINTCURVE_OT_new);
  WM_operatortype_append(PAINTCURVE_OT_add_point);
  WM_operatortype_append(PAINTCURVE_OT_insert_or_add_point);
  WM_operatortype_append(PAINTCURVE_OT_new_spline);
  WM_operatortype_append(PAINTCURVE_OT_delete_point);
  WM_operatortype_append(PAINTCURVE_OT_clear);
  WM_operatortype_append(PAINTCURVE_OT_duplicate);
  WM_operatortype_append(PAINTCURVE_OT_select);
  WM_operatortype_append(PAINTCURVE_OT_slide);
  WM_operatortype_append(PAINTCURVE_OT_slide_radius);
  WM_operatortype_append(PAINTCURVE_OT_draw);
  WM_operatortype_append(PAINTCURVE_OT_from_curve_object);
  WM_operatortype_append(PAINTCURVE_OT_to_curve_object);
  WM_operatortype_append(PAINTCURVE_OT_separate_to_curve_object);
  WM_operatortype_append(PAINTCURVE_OT_cursor);
  WM_operatortype_append(PAINTCURVE_OT_sculpt_pick);
  WM_operatortype_append(PAINTCURVE_OT_sculpt_source_draw_enter);
  WM_operatortype_append(PAINTCURVE_OT_sculpt_source_draw_finish);
  WM_operatortype_append(PAINTCURVE_OT_handle_type_set);
  WM_operatortype_append(PAINTCURVE_OT_split);
  WM_operatortype_append(PAINTCURVE_OT_make_segment);
  WM_operatortype_append(PAINTCURVE_OT_select_linked);
  WM_operatortype_append(PAINTCURVE_OT_toggle_cyclic);
  WM_operatortype_append(PAINTCURVE_OT_context_menu);

  /* brush */
  WM_operatortype_append(BRUSH_OT_scale_size);
  WM_operatortype_append(BRUSH_OT_stencil_control);
  WM_operatortype_append(BRUSH_OT_stencil_fit_image_aspect);
  WM_operatortype_append(BRUSH_OT_stencil_reset_transform);
  WM_operatortype_append(BRUSH_OT_curve_patch_texture_slot_add);
  WM_operatortype_append(BRUSH_OT_curve_patch_texture_slot_remove);
  WM_operatortype_append(BRUSH_OT_curve_patch_texture_slot_move);
  WM_operatortype_append(BRUSH_OT_curve_patch_pbr_slot_from_brush);
  /* Publishes the RNA `point_image` hooks the per-point texture browse flow assigns through. Lives
   * with the paint operators here, not with sculpt's operator registration: the hooks are about the
   * brush's Curve Patch texture list, which this file already owns. */
  curve_patch_point_texture_hooks_register();
  WM_operatortype_append(BRUSH_OT_asset_activate);
  WM_operatortype_append(BRUSH_OT_asset_save_as);
  WM_operatortype_append(BRUSH_OT_asset_edit_metadata);
  WM_operatortype_append(BRUSH_OT_asset_load_preview);
  WM_operatortype_append(BRUSH_OT_asset_delete);
  WM_operatortype_append(BRUSH_OT_asset_save);
  WM_operatortype_append(BRUSH_OT_asset_revert);

  /* image */
  WM_operatortype_append(PAINT_OT_texture_paint_toggle);
  WM_operatortype_append(PAINT_OT_image_paint);
  WM_operatortype_append(PAINT_OT_texture_fill);
  WM_operatortype_append(image::curve_patch::edit::PAINT_OT_image_curve_patch_edit);
  WM_operatortype_append(image::curve_patch::apply::PAINT_OT_curve_patch_apply);
  WM_operatortype_append(image::curve_patch::edit::PAINT_OT_image_curve_patch_handle_type_set);
  WM_operatortype_append(image::curve_patch::edit::PAINT_OT_image_curve_patch_delete_point);
  WM_operatortype_append(image::curve_patch::edit::PAINT_OT_image_curve_patch_toggle_cyclic);
  WM_operatortype_append(image::curve_patch::edit::PAINT_OT_image_curve_patch_switch_direction);
  WM_operatortype_append(PAINT_OT_sample_color);
  blender::ed::sculpt_paint::clone::clone_source_points_callbacks_register();
  WM_operatortype_append(blender::ed::sculpt_paint::clone::PAINT_OT_clone_source_set);
  WM_operatortype_append(blender::ed::sculpt_paint::clone::PAINT_OT_clone_source_reset);
  blender::ed::sculpt_paint::clone_mesh::clone_mesh_source_points_callbacks_register();
  WM_operatortype_append(
      blender::ed::sculpt_paint::clone_mesh::PAINT_OT_clone_mesh_source_set);
  WM_operatortype_append(
      blender::ed::sculpt_paint::clone_mesh::PAINT_OT_clone_mesh_source_reset);
  WM_operatortype_append(PAINT_OT_grab_clone);
  WM_operatortype_append(PAINT_OT_project_image);
  WM_operatortype_append(PAINT_OT_image_from_view);
  WM_operatortype_append(PAINT_OT_brush_colors_flip);
  WM_operatortype_append(PAINT_OT_brush_group_override_toggle);
  WM_operatortype_append(PAINT_OT_material_paint_brush_ensure);
  WM_operatortype_append(PAINT_OT_material_erase_brush_add);
  WM_operatortype_append(PAINT_OT_material_mask_brush_reset);
  WM_operatortype_append(PAINT_OT_material_paint_source_mode_set);
  WM_operatortype_append(PAINT_OT_material_paint_source_material_set);
  WM_operatortype_append(PAINT_OT_brush_layer_source_assign_from_stack);
  WM_operatortype_append(PAINT_OT_brush_layer_source_update);
  WM_operatortype_append(PAINT_OT_material_paint_images_ensure);
  WM_operatortype_append(PAINT_OT_material_paint_brush_sync);
  WM_operatortype_append(PAINT_OT_material_channel_value_invert);
  WM_operatortype_append(PAINT_OT_layer_target_mode_set);
  WM_operatortype_append(PAINT_OT_layer_source_make_local);
  WM_operatortype_append(PAINT_OT_layer_mapping_scale_lock_toggle);
  WM_operatortype_append(PAINT_OT_layer_mapping_reset);
  WM_operatortype_append(PAINT_OT_layer_mapping_mirror_toggle);
  WM_operatortype_append(PAINT_OT_layer_mapping_mirror_set_point);
  WM_operatortype_append(PAINT_OT_layer_mapping_mirror_from_cursor);
  WM_operatortype_append(PAINT_OT_layer_mapping_mirror_pick_3d);
  blender::ed::sculpt_paint::projection::operatortypes_register();
  blender::ed::sculpt_paint::decal::operatortypes_register();
  WM_operatortype_append(PAINT_OT_stack_layer_copy);
  WM_operatortype_append(PAINT_OT_stack_layer_paste);
  WM_operatortype_append(PAINT_OT_material_channel_source_clear);
  WM_operatortype_append(PAINT_OT_mask_texture_clear);
  WM_operatortype_append(PAINT_OT_material_channel_source_image_set);
  WM_operatortype_append(PAINT_OT_material_paint_channels_assign_images);
  WM_operatortype_append(PAINT_OT_material_canvas_cycle);
  WM_operatortype_append(PAINT_OT_material_view_pass_cycle);
  WM_operatortype_append(PAINT_OT_paint_layers_freeze_toggle);
  WM_operatortype_append(PAINT_OT_scene_light_rotate);
  WM_operatortype_append(PAINT_OT_paint_layer_gradient);
  WM_operatortype_append(PAINT_OT_paint_layer_gradient_space_set);
  WM_operatortype_append(PAINT_OT_paint_layer_gradient_sync_channel);
  WM_operatortype_append(PAINT_OT_paint_layer_gradient_set_gizmo_channel);
  WM_operatortype_append(PAINT_OT_gradient_tool_gizmo_channel_set);
  WM_operatortype_append(PAINT_OT_gradient_tool_value_ramp_add);
  WM_operatortype_append(PAINT_OT_add_texture_paint_slot);
  WM_operatortype_append(PAINT_OT_add_simple_uvs);

  /* Paint layers bake: start the pending renders now, and clean up after memfile undo. */
  WM_operatortype_append(ed::material_bake::MATERIAL_OT_paint_layers_bake_now);
  WM_operatortype_append(ed::material_bake::MATERIAL_OT_paint_layer_use_row_result);
  /* Paint layers export: write the engine files the material's export template describes. */
  WM_operatortype_append(ed::material_bake::MATERIAL_OT_paint_layers_export);
  WM_operatortype_append(ed::material_bake::MATERIAL_OT_paint_layer_source_update_now);
  /* The compact source controls the Outliner's Material correction rows carry. */
  WM_operatortype_append(ed::material_bake::MATERIAL_OT_paint_layer_source_scope_toggle);
  WM_operatortype_append(ed::material_bake::MATERIAL_OT_paint_layer_source_canvas_toggle);
  WM_operatortype_append(ed::material_bake::MATERIAL_OT_paint_layer_source_size_cycle);
  WM_operatortype_append(ed::material_bake::MATERIAL_OT_paint_layer_source_refresh_toggle);
  /* Once at startup, so the paint-layer bake undo cleanup is live before the first update. */
  ed::material_bake::paint_layers_bake_undo_callback_init();
  /* The Combined preview's GPU providers answer every main-thread effect compute (a mask item's
   * grey can be baked or composited before any job exists), so they are registered here once,
   * beside the other startup callbacks. */
  ed::material_bake::paint_layers_owned_gpu_provider_ensure();

  /* texture assignment */
  WM_operatortype_append(BRUSH_OT_texture_slot_assign_image);
  WM_operatortype_append(BRUSH_OT_texture_image_open);

  /* weight */
  WM_operatortype_append(PAINT_OT_weight_paint_toggle);
  WM_operatortype_append(PAINT_OT_weight_paint);
  WM_operatortype_append(PAINT_OT_weight_set);
  WM_operatortype_append(PAINT_OT_weight_from_bones);
  WM_operatortype_append(PAINT_OT_weight_gradient);
  WM_operatortype_append(PAINT_OT_weight_sample);
  WM_operatortype_append(PAINT_OT_weight_sample_group);

  /* uv */
  WM_operatortype_append(SCULPT_OT_uv_sculpt_grab);
  WM_operatortype_append(SCULPT_OT_uv_sculpt_relax);
  WM_operatortype_append(SCULPT_OT_uv_sculpt_pinch);

  /* vertex selection */
  WM_operatortype_append(PAINT_OT_vert_select_all);
  WM_operatortype_append(PAINT_OT_vert_select_ungrouped);
  WM_operatortype_append(PAINT_OT_vert_select_hide);
  WM_operatortype_append(PAINT_OT_vert_select_linked);
  WM_operatortype_append(PAINT_OT_vert_select_linked_pick);
  WM_operatortype_append(PAINT_OT_vert_select_more);
  WM_operatortype_append(PAINT_OT_vert_select_less);
  WM_operatortype_append(PAINT_OT_vert_select_loop);

  /* vertex */
  WM_operatortype_append(PAINT_OT_vertex_paint_toggle);
  WM_operatortype_append(PAINT_OT_vertex_paint);
  WM_operatortype_append(PAINT_OT_vertex_color_set);
  WM_operatortype_append(PAINT_OT_vertex_color_smooth);

  WM_operatortype_append(PAINT_OT_vertex_color_brightness_contrast);
  WM_operatortype_append(PAINT_OT_vertex_color_hsv);
  WM_operatortype_append(PAINT_OT_vertex_color_invert);
  WM_operatortype_append(PAINT_OT_vertex_color_levels);
  WM_operatortype_append(PAINT_OT_vertex_color_from_weight);
  WM_operatortype_append(PAINT_OT_vertex_color_gradient);

  /* face-select */
  WM_operatortype_append(PAINT_OT_face_select_linked);
  WM_operatortype_append(PAINT_OT_face_select_linked_pick);
  WM_operatortype_append(PAINT_OT_face_select_all);
  WM_operatortype_append(PAINT_OT_face_select_more);
  WM_operatortype_append(PAINT_OT_face_select_less);
  WM_operatortype_append(PAINT_OT_face_select_hide);
  WM_operatortype_append(PAINT_OT_face_select_loop);

  WM_operatortype_append(PAINT_OT_face_vert_reveal);

  /* material attributes (Poly Paint) */
  WM_operatortype_append(PAINT_OT_material_attribute_add);
  WM_operatortype_append(PAINT_OT_material_attribute_remove);

  /* partial visibility */
  WM_operatortype_append(hide::PAINT_OT_hide_show_all);
  WM_operatortype_append(hide::PAINT_OT_hide_show_masked);
  WM_operatortype_append(hide::PAINT_OT_hide_show);
  WM_operatortype_append(hide::PAINT_OT_hide_show_lasso_gesture);
  WM_operatortype_append(hide::PAINT_OT_hide_show_line_gesture);
  WM_operatortype_append(hide::PAINT_OT_hide_show_polyline_gesture);
  WM_operatortype_append(hide::PAINT_OT_visibility_invert);
  WM_operatortype_append(hide::PAINT_OT_visibility_filter);
  WM_operatortype_append(hide::PAINT_OT_layered_material_isolate);

  /* paint masking */
  WM_operatortype_append(mask::PAINT_OT_mask_flood_fill);
  WM_operatortype_append(mask::PAINT_OT_mask_lasso_gesture);
  WM_operatortype_append(mask::PAINT_OT_mask_box_gesture);
  WM_operatortype_append(mask::PAINT_OT_mask_line_gesture);
  WM_operatortype_append(mask::PAINT_OT_mask_polyline_gesture);

  /* image selection */
  WM_operatortype_append(PAINT_OT_image_select_all);
  WM_operatortype_append(PAINT_OT_image_select_none);
  WM_operatortype_append(PAINT_OT_image_select_box);
  WM_operatortype_append(PAINT_OT_image_select_lasso);
  WM_operatortype_append(PAINT_OT_image_select_polyline);
  WM_operatortype_append(PAINT_OT_image_select_circle);
  WM_operatortype_append(PAINT_OT_image_select_circle_radius);
  WM_operatortype_append(PAINT_OT_image_select_curve);
  WM_operatortype_append(PAINT_OT_image_select_wand);
  WM_operatortype_append(PAINT_OT_image_select_quick);
  WM_operatortype_append(PAINT_OT_image_select_refine);
  WM_operatortype_append(PAINT_OT_image_shape_draw);
  WM_operatortype_append(PAINT_OT_shape_colors_swap);
  WM_operatortype_append(PAINT_OT_image_shape_vector_apply);
  WM_operatortype_append(PAINT_OT_image_shape_vector_cancel);
  WM_operatortype_append(PAINT_OT_image_shape_vector_undo);
  WM_operatortype_append(PAINT_OT_image_shape_transform_toggle);
  WM_operatortype_append(PAINT_OT_image_shape_point_type);
  WM_operatortype_append(PAINT_OT_image_shape_point_delete);
  WM_operatortype_append(PAINT_OT_vector_save);
  WM_operatortype_append(PAINT_OT_vector_edit);
  /* The active Curve Patch layer row's curve list and tool. */
  WM_operatortype_append(PAINT_OT_curve_patch_layer_curve_add);
  WM_operatortype_append(PAINT_OT_curve_patch_layer_curve_remove);
  WM_operatortype_append(PAINT_OT_curve_patch_layer_curve_duplicate);
  WM_operatortype_append(PAINT_OT_curve_patch_layer_curve_move);
  WM_operatortype_append(PAINT_OT_curve_patch_layer_resume);
  WM_operatortype_append(PAINT_OT_curve_patch_layer_edit);
  WM_operatortype_append(PAINT_OT_curve_patch_layer_brush_assign);
  WM_operatortype_append(PAINT_OT_image_select_invert);
  /* Canvas-space symmetry line widget for the Image Editor. */
  WM_operatortype_append(PAINT_OT_image_symmetry_edit);
  /* Face selection paint mask from a UV island picked in the Image Editor. */
  WM_operatortype_append(PAINT_OT_paint_mask_island);
  WM_operatortype_append(PAINT_OT_paint_mask_none);
  WM_operatortype_append(PAINT_OT_id_color_pick);
  WM_operatortype_append(PAINT_OT_uv_island_pick);
  WM_operatortype_append(PAINT_OT_normal_to_mask_preview);
  WM_operatortype_append(PAINT_OT_normal_to_mask_wire);
  WM_operatortype_append(PAINT_OT_mask_item_bake);
  WM_operatortype_append(PAINT_OT_mask_merge);
  WM_operatortype_append(PAINT_OT_image_select_move);
  WM_operatortype_append(PAINT_OT_image_select_move_confirm);
  WM_operatortype_append(PAINT_OT_image_select_move_cancel);
  WM_operatortype_append(PAINT_OT_image_select_move_undo_step);
  WM_operatortype_append(PAINT_OT_image_select_copy);
  WM_operatortype_append(PAINT_OT_image_select_paste);
  WM_operatortype_append(PAINT_OT_image_select_delete);
  WM_operatortype_append(PAINT_OT_image_select_transform);
  WM_operatortype_append(PAINT_OT_image_select_transform_confirm);
  WM_operatortype_append(PAINT_OT_image_select_transform_cancel);
  WM_operatortype_append(PAINT_OT_image_select_transform_drag);

  WM_operatortype_append(PAINT_OT_image_select_gradient);
  WM_operatortype_append(PAINT_OT_image_select_gradient_apply);
  WM_operatortype_append(PAINT_OT_image_select_gradient_cancel);

  WM_operatortype_append(PAINT_OT_image_select_warp);
  WM_operatortype_append(PAINT_OT_image_select_warp_confirm);
  WM_operatortype_append(PAINT_OT_image_select_warp_cancel);
  WM_operatortype_append(PAINT_OT_image_select_warp_undo_step);

  /* Image selection in the 3D Viewport (Sculpt texture painting). */
  WM_operatortype_append(PAINT_OT_image_select_view3d_all);
  WM_operatortype_append(PAINT_OT_image_select_view3d_none);
  WM_operatortype_append(PAINT_OT_image_select_view3d_invert);
  WM_operatortype_append(PAINT_OT_image_select_view3d_box);
  WM_operatortype_append(PAINT_OT_image_select_view3d_lasso);
  WM_operatortype_append(PAINT_OT_image_select_view3d_polyline);
  WM_operatortype_append(PAINT_OT_image_select_view3d_circle);
  WM_operatortype_append(PAINT_OT_image_select_view3d_box_key);
  WM_operatortype_append(PAINT_OT_image_select_view3d_lasso_key);
  WM_operatortype_append(PAINT_OT_image_select_view3d_move);
  WM_operatortype_append(PAINT_OT_image_select_view3d_transform);
  WM_operatortype_append(PAINT_OT_image_select_view3d_warp);
  WM_operatortype_append(PAINT_OT_image_select_view3d_floating_confirm);
  WM_operatortype_append(PAINT_OT_image_select_view3d_floating_cancel);
  WM_operatortype_append(PAINT_OT_image_select_view3d_floating_undo_step);
  WM_operatortype_append(PAINT_OT_image_select_view3d_preview_channel);
  WM_operatortype_append(PAINT_OT_image_select_view3d_copy);
  WM_operatortype_append(PAINT_OT_image_select_view3d_paste);

  image_paint_clipboard_ensure_atexit_handler();
}

/** Keymap poll for the 3D Viewport floating-selection bindings: active only while a session is
 * live in a Viewport window, so Enter / Escape / Ctrl+Z keep their normal meaning otherwise. */
static bool image_select_view3d_floating_keymap_poll(bContext *C)
{
  return ed::sculpt_paint::image_select_view3d_session_active() != nullptr &&
         CTX_wm_region_view3d(C) != nullptr;
}

void ED_keymap_paint(wmKeyConfig *keyconf)
{
  using namespace blender::ed::sculpt_paint;
  wmKeyMap *keymap;

  /* Floating selection tools in the 3D Viewport: confirm / cancel / step-back while a fragment
   * floats. The keymap itself is polled down to a live session; its items live in
   * `blender_default.py` (items added only here are cleared when the Python keyconfig loads,
   * which left the keymap empty). */
  {
    wmKeyMap *float_keymap = WM_keymap_ensure(keyconf,
                                              "Image Paint Selection Floating (3D Viewport)",
                                              SPACE_EMPTY,
                                              RGN_TYPE_WINDOW);
    float_keymap->poll = image_select_view3d_floating_keymap_poll;
  }

  keymap = WM_keymap_ensure(keyconf, "Paint Curve", SPACE_EMPTY, RGN_TYPE_WINDOW);
  keymap->poll = paint_curve_poll;
  {
    KeyMapItem_Params params{};
    params.type = EVT_DKEY;
    params.value = KM_PRESS;
    params.modifier = KM_SHIFT;
    params.direction = KM_ANY;
    WM_keymap_add_item(keymap, "PAINTCURVE_OT_duplicate_move", &params);
  }
  paintcurve_slide_modal_keymap(keyconf);
  curve_patch_edit_modal_keymap(keyconf);

  /* Sculpt mode */
  keymap = WM_keymap_ensure(keyconf, "Sculpt", SPACE_EMPTY, RGN_TYPE_WINDOW);
  keymap->poll = sculpt_mode_poll;

  /* Vertex Paint mode */
  keymap = WM_keymap_ensure(keyconf, "Vertex Paint", SPACE_EMPTY, RGN_TYPE_WINDOW);
  keymap->poll = vertex_paint_mode_poll;

  /* Weight Paint mode */
  keymap = WM_keymap_ensure(keyconf, "Weight Paint", SPACE_EMPTY, RGN_TYPE_WINDOW);
  keymap->poll = weight_paint_mode_poll;

  /* Weight paint's Vertex Selection Mode. */
  keymap = WM_keymap_ensure(
      keyconf, "Paint Vertex Selection (Weight, Vertex)", SPACE_EMPTY, RGN_TYPE_WINDOW);
  keymap->poll = vert_paint_poll;

  /* Image/Texture Paint mode */
  keymap = WM_keymap_ensure(keyconf, "Image Paint", SPACE_EMPTY, RGN_TYPE_WINDOW);
  keymap->poll = image_texture_paint_poll;

  /* Not tied to the active tool, see "Image Paint Canvas" in `blender_default.py`. */
  keymap = WM_keymap_ensure(keyconf, "Image Paint Canvas", SPACE_EMPTY, RGN_TYPE_WINDOW);
  keymap->poll = image_paint_canvas_keymap_poll;

  /* face-mask mode */
  keymap = WM_keymap_ensure(
      keyconf, "Paint Face Mask (Weight, Vertex, Texture)", SPACE_EMPTY, RGN_TYPE_WINDOW);
  keymap->poll = facemask_paint_poll;

  /* paint stroke */
  keymap = paint_stroke_modal_keymap(keyconf);
  WM_modalkeymap_assign(keymap, "SCULPT_OT_brush_stroke");
  WM_modalkeymap_assign(keymap, "PAINT_OT_vertex_paint");
  WM_modalkeymap_assign(keymap, "PAINT_OT_weight_paint");
  WM_modalkeymap_assign(keymap, "PAINT_OT_image_paint");
  WM_modalkeymap_assign(keymap, "GREASE_PENCIL_OT_brush_stroke");
  WM_modalkeymap_assign(keymap, "GREASE_PENCIL_OT_sculpt_paint");
  WM_modalkeymap_assign(keymap, "GREASE_PENCIL_OT_weight_brush_stroke");
  WM_modalkeymap_assign(keymap, "GREASE_PENCIL_OT_vertex_brush_stroke");
  WM_modalkeymap_assign(keymap, "SCULPT_CURVES_OT_brush_stroke");

  /* Curves Sculpt mode. */
  keymap = WM_keymap_ensure(keyconf, "Sculpt Curves", SPACE_EMPTY, RGN_TYPE_WINDOW);
  keymap->poll = curves_sculpt_poll;
  {
    KeyMapItem_Params params{};
    params.type = EVT_DKEY;
    params.value = KM_PRESS;
    params.modifier = KM_SHIFT;
    params.direction = KM_ANY;
    WM_keymap_add_item(keymap, "PAINTCURVE_OT_duplicate_move", &params);
  }

  /* sculpt expand. */
  expand::modal_keymap(keyconf);

  /* Image paint floating selection (move / transform / warp). */
  image_select_floating_modal_keymap(keyconf);

  /* Image paint shape drawing. */
  paint_shape_modal_keymap(keyconf);
}

}  // namespace blender
