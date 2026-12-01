/* SPDX-FileCopyrightText: 2009 by Nicholas Bishop. All rights reserved.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 */

/* ALlow using deprecated color for sync legacy. */
#define DNA_DEPRECATED_ALLOW

#include <cstdlib>
#include <cstring>
#include <optional>

#include "MEM_guardedalloc.h"

#include "DNA_asset_types.h"
#include "DNA_brush_types.h"
#include "DNA_image_types.h"
#include "DNA_key_types.h"
#include "DNA_material_types.h"
#include "DNA_mesh_types.h"
#include "DNA_meshdata_types.h"
#include "DNA_modifier_types.h"
#include "DNA_node_types.h"
#include "DNA_object_enums.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"
#include "DNA_space_types.h"
#include "DNA_view3d_types.h"
#include "DNA_workspace_types.h"

#include "BLI_hash.h"
#include "BLI_index_range.hh"
#include "BLI_listbase.h"
#include "BLI_math_color.h"
#include "BLI_math_matrix.h"
#include "BLI_math_matrix.hh"
#include "BLI_math_rotation.h"
#include "BLI_math_vector.h"
#include "BLI_math_vector_types.hh"
#include "BLI_noise.hh"
#include "BLI_resource_scope.hh"
#include "BLI_set.hh"
#include "BLI_string.h"
/* For #BLI_time_now_seconds, the clock the correction preview window is measured against. */
#include "BLI_time.h"
#include "BLI_utildefines.h"
#include "BLI_uuid.h"
#include "BLI_vector.hh"

#include "BLT_translation.hh"

#include "BKE_asset.hh"
#include "BKE_asset_edit.hh"
#include "BKE_attribute.h"
#include "BKE_attribute.hh"
#include "BKE_brush.hh"
#include "BKE_ccg.hh"
#include "BKE_colorband.hh"
#include "BKE_colortools.hh"
#include "BKE_context.hh"
#include "BKE_crazyspace.hh"
#include "BKE_curves.hh"
#include "BKE_deform.hh"
#include "BKE_idtype.hh"
#include "BKE_image.hh"
#include "BKE_key.hh"
#include "BKE_layer.hh"
#include "BKE_lib_id.hh"
#include "BKE_main.hh"
#include "BKE_main_invariants.hh"
#include "BKE_material.hh"
#include "BKE_mesh.hh"
#include "BKE_mesh_runtime.hh"
#include "BKE_modifier.hh"
#include "BKE_multires.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_object.hh"
#include "BKE_paint.hh"
#include "BKE_sculpt_layers.hh"
#include "BKE_paint_bvh.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_target.hh"
#include "BKE_paint_material_composite.hh"
#include "BKE_paint_material_sync.hh"
#include "BKE_paint_types.hh"
#include "BKE_scene.hh"
#include "BKE_subdiv_ccg.hh"

#include "WM_api.hh"

#include "DEG_depsgraph.hh"
#include "DEG_depsgraph_build.hh"
#include "DEG_depsgraph_query.hh"

#include "PRF_profile.hh"

#include "RNA_enum_types.hh"

#include "BLO_read_write.hh"

#include "IMB_colormanagement.hh"
/* For #IMB_BlendMode, which #BKE_paint_material_channel_blend_mode returns as a `short`. */
#include "IMB_imbuf.hh"

#include "bmesh.hh"

namespace blender {

using bke::AttrDomain;

static void palette_init_data(ID *id)
{
  Palette *palette = id_cast<Palette *>(id);

  INIT_DEFAULT_STRUCT_AFTER(palette, id);

  /* Enable fake user by default. */
  id_fake_user_set(&palette->id);
}

static void palette_copy_data(Main * /*bmain*/,
                              std::optional<Library *> /*owner_library*/,
                              ID *id_dst,
                              const ID *id_src,
                              const int /*flag*/)
{
  Palette *palette_dst = id_cast<Palette *>(id_dst);
  const Palette *palette_src = id_cast<const Palette *>(id_src);

  BLI_duplicatelist(&palette_dst->colors, &palette_src->colors);
}

static void palette_free_data(ID *id)
{
  Palette *palette = id_cast<Palette *>(id);

  palette->colors.free_no_destruct();
}

static void palette_foreach_working_space_color(ID *id,
                                                const IDTypeForeachColorFunctionCallback &fn)
{
  Palette *palette = id_cast<Palette *>(id);

  for (PaletteColor &color : palette->colors) {
    fn.single(color.color);
    BKE_palette_color_sync_legacy(&color);
  }
}

static void palette_blend_write(BlendWriter *writer, ID *id, const void *id_address)
{
  Palette *palette = id_cast<Palette *>(id);

  writer->write_id_struct(id_address, palette);
  BKE_id_blend_write(writer, &palette->id);

  writer->write_struct_list(&palette->colors);
}

static void palette_blend_read_data(BlendDataReader *reader, ID *id)
{
  Palette *palette = id_cast<Palette *>(id);
  BLO_read_struct_list(reader, PaletteColor, &palette->colors);
}

static void palette_undo_preserve(BlendLibReader * /*reader*/, ID *id_new, ID *id_old)
{
  /* Whole Palette is preserved across undo-steps, and it has no extra pointer, simple. */
  /* NOTE: We do not care about potential internal references to self here, Palette has none. */
  /* NOTE: We do not swap IDProperties, as dealing with potential ID pointers in those would be
   *       fairly delicate. */
  BKE_lib_id_swap(nullptr, id_new, id_old, false, 0);
  std::swap(id_new->properties, id_old->properties);
  std::swap(id_new->system_properties, id_old->system_properties);
}

IDTypeInfo IDType_ID_PAL = {
    .id_code = Palette::id_type,
    .id_filter = FILTER_ID_PAL,
    .dependencies_id_types = 0,
    .main_listbase_index = INDEX_ID_PAL,
    .struct_size = sizeof(Palette),
    .name = "Palette",
    .name_plural = N_("palettes"),
    .translation_context = BLT_I18NCONTEXT_ID_PALETTE,
    .flags = IDTYPE_FLAGS_NO_ANIMDATA,
    .asset_type_info = nullptr,

    .init_data = palette_init_data,
    .copy_data = palette_copy_data,
    .free_data = palette_free_data,
    .make_local = nullptr,
    .foreach_id = nullptr,
    .foreach_cache = nullptr,
    .foreach_path = nullptr,
    .foreach_working_space_color = palette_foreach_working_space_color,
    .owner_pointer_get = nullptr,

    .blend_write = palette_blend_write,
    .blend_read_data = palette_blend_read_data,
    .blend_read_after_liblink = nullptr,

    .blend_read_undo_preserve = palette_undo_preserve,

    .lib_override_apply_post = nullptr,
};

static void paint_curve_init_data(ID *id)
{
  PaintCurve *paint_curve = id_cast<PaintCurve *>(id);
  new (&paint_curve->geometry) bke::CurvesGeometry();
}

static void paint_curve_copy_data(Main * /*bmain*/,
                                  std::optional<Library *> /*owner_library*/,
                                  ID *id_dst,
                                  const ID *id_src,
                                  const int /*flag*/)
{
  PaintCurve *paint_curve_dst = id_cast<PaintCurve *>(id_dst);
  const PaintCurve *paint_curve_src = id_cast<const PaintCurve *>(id_src);

  new (&paint_curve_dst->geometry) bke::CurvesGeometry(paint_curve_src->geometry.wrap());
  paint_curve_dst->active_curve = paint_curve_src->active_curve;
}

static void paint_curve_free_data(ID *id)
{
  PaintCurve *paint_curve = id_cast<PaintCurve *>(id);

  paint_curve->geometry.wrap().~CurvesGeometry();
  /* Only ever set between the blend read and the versioning pass that converts it. */
  MEM_SAFE_DELETE(paint_curve->points);
  paint_curve->tot_points = 0;
}

static void paint_curve_blend_write(BlendWriter *writer, ID *id, const void *id_address)
{
  PaintCurve *pc = id_cast<PaintCurve *>(id);

  ResourceScope scope;
  bke::CurvesGeometry::BlendWriteData write_data(writer, scope);
  pc->geometry.wrap().blend_write_prepare(write_data, !BLO_write_is_undo(writer));

  writer->write_id_struct(id_address, pc);
  BKE_id_blend_write(writer, &pc->id);

  pc->geometry.wrap().blend_write(*writer, pc->id, write_data);
}

static void paint_curve_blend_read_data(BlendDataReader *reader, ID *id)
{
  PaintCurve *pc = id_cast<PaintCurve *>(id);
  pc->geometry.wrap().blend_read(*reader);
  /* Files written before the 3D representation stored their points here instead. Reading the array
   * is what lets versioning convert it; a file that has no legacy points leaves this a no-op. */
  BLO_read_array_and_validate_size(reader, &pc->points, &pc->tot_points);
}

static HandleType paint_curve_handle_type_from_legacy(const uint8_t handle_type_legacy)
{
  switch (handle_type_legacy) {
    case HD_FREE:
      return BEZIER_HANDLE_FREE;
    case HD_ALIGN:
    case HD_ALIGN_DOUBLESIDE:
      return BEZIER_HANDLE_ALIGN;
    case HD_VECT:
      return BEZIER_HANDLE_VECTOR;
  }
  return BEZIER_HANDLE_AUTO;
}

void BKE_paint_curve_legacy_points_convert(PaintCurve &pc)
{
  const int point_num = pc.tot_points;
  if (pc.points == nullptr || point_num <= 0) {
    return;
  }

  /* Matches what the editor's own bezier initializer leaves behind: one cyclic-free spline at the
   * paint-curve resolution, with the handle position attributes present so the auto-handle pass
   * below has something to write to. */
  bke::CurvesGeometry &geom = pc.geometry.wrap();
  geom = bke::CurvesGeometry(point_num, 1);
  geom.offsets_for_write()[0] = 0;
  geom.offsets_for_write()[1] = point_num;
  geom.fill_curve_types(CURVE_TYPE_BEZIER);
  geom.resolution_for_write().fill(PAINT_CURVE_NUM_SEGMENTS);

  MutableSpan<float3> positions = geom.positions_for_write();
  MutableSpan<float3> handles_left = geom.handle_positions_left_for_write();
  MutableSpan<float3> handles_right = geom.handle_positions_right_for_write();
  MutableSpan<int8_t> types_left = geom.handle_types_left_for_write();
  MutableSpan<int8_t> types_right = geom.handle_types_right_for_write();
  MutableSpan<float> radii = geom.radius_for_write();

  for (const int i : IndexRange(point_num)) {
    const PaintCurvePoint &point = pc.points[i];
    handles_left[i] = float3(point.bez.vec[0]);
    positions[i] = float3(point.bez.vec[1]);
    handles_right[i] = float3(point.bez.vec[2]);
    types_left[i] = paint_curve_handle_type_from_legacy(point.bez.h1);
    types_right[i] = paint_curve_handle_type_from_legacy(point.bez.h2);
    /* The legacy per-point pressure is the same 0..1 factor of the brush size that the radius
     * attribute now carries. Points the user never touched stored 0, which would read as a
     * zero-width curve. */
    radii[i] = point.pressure > 0.0f ? point.pressure : 1.0f;
  }

  geom.tag_topology_changed();
  geom.calculate_bezier_auto_handles();
  geom.tag_positions_changed();

  /* A converted curve starts with nothing selected, and in the curves selection model that has to
   * be written out rather than left implicit: an ABSENT `.selection*` attribute means everything
   * IS selected, so the first `X` in the paint-curve editor would delete the whole curve. Every
   * editor-side path that builds paint-curve geometry does the same (see
   * #paintcurve_geom_set_all_selection); this one is in blenkernel and cannot call it. */
  bke::MutableAttributeAccessor attributes = geom.attributes_for_write();
  for (const StringRef name : {".selection", ".selection_handle_left", ".selection_handle_right"})
  {
    bke::SpanAttributeWriter<bool> selection = attributes.lookup_or_add_for_write_only_span<bool>(
        name, bke::AttrDomain::Point);
    selection.span.fill(false);
    selection.finish();
  }

  MEM_SAFE_DELETE(pc.points);
  pc.tot_points = 0;
  pc.add_index = point_num;
}

IDTypeInfo IDType_ID_PC = {
    .id_code = PaintCurve::id_type,
    .id_filter = FILTER_ID_PC,
    .dependencies_id_types = 0,
    .main_listbase_index = INDEX_ID_PC,
    .struct_size = sizeof(PaintCurve),
    .name = "PaintCurve",
    .name_plural = N_("paint_curves"),
    .translation_context = BLT_I18NCONTEXT_ID_PAINTCURVE,
    .flags = IDTYPE_FLAGS_NO_ANIMDATA,
    .asset_type_info = nullptr,

    .init_data = paint_curve_init_data,
    .copy_data = paint_curve_copy_data,
    .free_data = paint_curve_free_data,
    .make_local = nullptr,
    .foreach_id = nullptr,
    .foreach_cache = nullptr,
    .foreach_path = nullptr,
    .foreach_working_space_color = nullptr,
    .owner_pointer_get = nullptr,

    .blend_write = paint_curve_blend_write,
    .blend_read_data = paint_curve_blend_read_data,
    .blend_read_after_liblink = nullptr,

    .blend_read_undo_preserve = nullptr,

    .lib_override_apply_post = nullptr,
};

static ePaintOverlayControlFlags overlay_flags = ePaintOverlayControlFlags{};

/* Monotonic companion to `overlay_flags` for any texture the active brush actually samples --
 * primary `mtex`, plus the Curve Patch's list and three cap textures. The overlay flags are a
 * shared, reset-on-draw signal (the paint cursor clears them), which makes them unusable for a
 * poller. This counter only ever increases -- one bump per sampled-texture invalidation -- so a
 * consumer can detect a change race-free by comparing against a stored value. */
static uint64_t overlay_texture_edit_count = 0;

void BKE_paint_invalidate_overlay_tex(const Main &bmain,
                                      Scene *scene,
                                      ViewLayer *view_layer,
                                      const Tex *tex)
{
  Paint *paint = BKE_paint_get_active(bmain, scene, view_layer);
  if (!paint) {
    return;
  }

  Brush *br = BKE_paint_brush(paint);
  if (!br) {
    return;
  }

  if (br->mtex.tex == tex) {
    overlay_flags |= PAINT_OVERLAY_INVALID_TEXTURE_PRIMARY;
    overlay_texture_edit_count++;
  }
  if (br->mask_mtex.tex == tex) {
    overlay_flags |= PAINT_OVERLAY_INVALID_TEXTURE_SECONDARY;
  }

  /* The Curve Patch stroke samples the brush's multi-texture data -- a list of stamp textures plus
   * three ribbon cap textures -- through the same `ImagePool` as `mtex`, but none of those
   * pointers live in `mtex`, so the two checks above never see them. Without this, editing the
   * image on a list texture leaves the relief sampling a stale `ImBuf` until some unrelated
   * watched setting happens to change.
   *
   * A null `tex` is rejected up front: the cap pointers are null whenever the user has not
   * assigned them, and a null-vs-null match would bump the counter on every unrelated texture
   * edit.
   *
   * Only the edit counter is bumped, NOT `PAINT_OVERLAY_INVALID_TEXTURE_PRIMARY`: that flag drives
   * the paint cursor's texture preview, which shows `mtex` alone and never these. */
  if (tex != nullptr) {
    bool curve_patch_uses_tex = ELEM(
        tex, br->curve_patch.tex_start, br->curve_patch.tex_middle, br->curve_patch.tex_end);
    if (!curve_patch_uses_tex) {
      for (const BrushCurvePatchTextureSlot &slot : br->curve_patch.texture_slots) {
        if (slot.tex == tex) {
          curve_patch_uses_tex = true;
          break;
        }
      }
    }
    if (curve_patch_uses_tex) {
      overlay_texture_edit_count++;
    }
  }
}

void BKE_paint_invalidate_cursor_overlay(const Main &bmain,
                                         Scene *scene,
                                         ViewLayer *view_layer,
                                         CurveMapping *curve)
{
  Paint *paint = BKE_paint_get_active(bmain, scene, view_layer);
  if (paint == nullptr) {
    return;
  }

  Brush *br = BKE_paint_brush(paint);
  if (br && br->curve_distance_falloff == curve) {
    overlay_flags |= PAINT_OVERLAY_INVALID_CURVE;
  }
}

void BKE_paint_invalidate_overlay_all()
{
  overlay_flags |= (PAINT_OVERLAY_INVALID_TEXTURE_SECONDARY |
                    PAINT_OVERLAY_INVALID_TEXTURE_PRIMARY | PAINT_OVERLAY_INVALID_CURVE);
  overlay_texture_edit_count++;
}

ePaintOverlayControlFlags BKE_paint_get_overlay_flags()
{
  return overlay_flags;
}

uint64_t BKE_paint_get_overlay_texture_edit_count()
{
  return overlay_texture_edit_count;
}

void BKE_paint_set_overlay_override(eOverlayFlags flags)
{
  if (flags & BRUSH_OVERLAY_OVERRIDE_MASK) {
    if (flags & BRUSH_OVERLAY_CURSOR_OVERRIDE_ON_STROKE) {
      overlay_flags |= PAINT_OVERLAY_OVERRIDE_CURSOR;
    }
    if (flags & BRUSH_OVERLAY_PRIMARY_OVERRIDE_ON_STROKE) {
      overlay_flags |= PAINT_OVERLAY_OVERRIDE_PRIMARY;
    }
    if (flags & BRUSH_OVERLAY_SECONDARY_OVERRIDE_ON_STROKE) {
      overlay_flags |= PAINT_OVERLAY_OVERRIDE_SECONDARY;
    }
  }
  else {
    overlay_flags &= ~PAINT_OVERRIDE_MASK;
  }
}

void BKE_paint_reset_overlay_invalid(ePaintOverlayControlFlags flag)
{
  overlay_flags &= ~(flag);
}

bool BKE_paint_ensure_from_paintmode(Scene *sce, PaintMode mode)
{
  ToolSettings *ts = sce->toolsettings;
  Paint **paint_ptr = nullptr;
  /* Some paint modes don't store paint settings as pointer, for these this can be set and
   * referenced by paint_ptr. */
  Paint *paint_tmp = nullptr;

  switch (mode) {
    case PaintMode::Sculpt:
      paint_ptr = reinterpret_cast<Paint **>(&ts->sculpt);
      break;
    case PaintMode::Vertex:
      paint_ptr = reinterpret_cast<Paint **>(&ts->vpaint);
      break;
    case PaintMode::Weight:
      paint_ptr = reinterpret_cast<Paint **>(&ts->wpaint);
      break;
    case PaintMode::Texture2D:
    case PaintMode::Texture3D:
      paint_tmp = reinterpret_cast<Paint *>(&ts->imapaint);
      paint_ptr = &paint_tmp;
      break;
    case PaintMode::GPencil:
      paint_ptr = reinterpret_cast<Paint **>(&ts->gp_paint);
      break;
    case PaintMode::VertexGPencil:
      paint_ptr = reinterpret_cast<Paint **>(&ts->gp_vertexpaint);
      break;
    case PaintMode::SculptGPencil:
      paint_ptr = reinterpret_cast<Paint **>(&ts->gp_sculptpaint);
      break;
    case PaintMode::WeightGPencil:
      paint_ptr = reinterpret_cast<Paint **>(&ts->gp_weightpaint);
      break;
    case PaintMode::SculptCurves:
      paint_ptr = reinterpret_cast<Paint **>(&ts->curves_sculpt);
      break;
    case PaintMode::Invalid:
      break;
  }
  if (paint_ptr) {
    BKE_paint_ensure(ts, paint_ptr);
    return true;
  }
  return false;
}

Paint *BKE_paint_get_active_from_paintmode(Scene *sce, PaintMode mode)
{
  if (sce) {
    ToolSettings *ts = sce->toolsettings;

    switch (mode) {
      case PaintMode::Sculpt:
        return &ts->sculpt->paint;
      case PaintMode::Vertex:
        return &ts->vpaint->paint;
      case PaintMode::Weight:
        return &ts->wpaint->paint;
      case PaintMode::Texture2D:
      case PaintMode::Texture3D:
        return &ts->imapaint.paint;
      case PaintMode::GPencil:
        return &ts->gp_paint->paint;
      case PaintMode::VertexGPencil:
        return &ts->gp_vertexpaint->paint;
      case PaintMode::SculptGPencil:
        return &ts->gp_sculptpaint->paint;
      case PaintMode::WeightGPencil:
        return &ts->gp_weightpaint->paint;
      case PaintMode::SculptCurves:
        return &ts->curves_sculpt->paint;
      case PaintMode::Invalid:
        return nullptr;
      default:
        return &ts->imapaint.paint;
    }
  }

  return nullptr;
}

const EnumPropertyItem *BKE_paint_get_tool_enum_from_paintmode(const PaintMode mode)
{
  switch (mode) {
    case PaintMode::Sculpt:
      return rna_enum_brush_sculpt_brush_type_items;
    case PaintMode::Vertex:
      return rna_enum_brush_vertex_brush_type_items;
    case PaintMode::Weight:
      return rna_enum_brush_weight_brush_type_items;
    case PaintMode::Texture2D:
    case PaintMode::Texture3D:
      return rna_enum_brush_image_brush_type_items;
    case PaintMode::GPencil:
      return rna_enum_brush_gpencil_types_items;
    case PaintMode::VertexGPencil:
      return rna_enum_brush_gpencil_vertex_types_items;
    case PaintMode::SculptGPencil:
      return rna_enum_brush_gpencil_sculpt_types_items;
    case PaintMode::WeightGPencil:
      return rna_enum_brush_gpencil_weight_types_items;
    case PaintMode::SculptCurves:
      return rna_enum_brush_curves_sculpt_brush_type_items;
    case PaintMode::Invalid:
      break;
  }
  return nullptr;
}

Paint *BKE_paint_get_active(const Main &bmain, Scene *sce, ViewLayer *view_layer)
{
  if (sce && view_layer) {
    ToolSettings *ts = sce->toolsettings;
    BKE_view_layer_synced_ensure(bmain, sce, view_layer);
    Object *actob = BKE_view_layer_active_object_get(view_layer);

    if (actob) {
      switch (actob->mode) {
        case OB_MODE_SCULPT:
          return &ts->sculpt->paint;
        case OB_MODE_VERTEX_PAINT:
          return &ts->vpaint->paint;
        case OB_MODE_WEIGHT_PAINT:
          return &ts->wpaint->paint;
        case OB_MODE_TEXTURE_PAINT:
          return &ts->imapaint.paint;
        case OB_MODE_PAINT_GREASE_PENCIL:
          return &ts->gp_paint->paint;
        case OB_MODE_VERTEX_GREASE_PENCIL:
          return &ts->gp_vertexpaint->paint;
        case OB_MODE_SCULPT_GREASE_PENCIL:
          return &ts->gp_sculptpaint->paint;
        case OB_MODE_WEIGHT_GREASE_PENCIL:
          return &ts->gp_weightpaint->paint;
        case OB_MODE_SCULPT_CURVES:
          return &ts->curves_sculpt->paint;
        default:
          break;
      }
    }

    /* default to image paint */
    return &ts->imapaint.paint;
  }

  return nullptr;
}

Paint *BKE_paint_get_active_from_context(const bContext *C)
{
  const Main *bmain = CTX_data_main(C);
  Scene *sce = CTX_data_scene(C);
  ViewLayer *view_layer = CTX_data_view_layer(C);

  if (sce && view_layer) {
    ToolSettings *ts = sce->toolsettings;
    BKE_view_layer_synced_ensure(*bmain, sce, view_layer);
    Object *obact = BKE_view_layer_active_object_get(view_layer);

    SpaceImage *sima = CTX_wm_space_image(C);
    if (sima != nullptr) {
      if (obact && obact->mode == OB_MODE_EDIT) {
        if (sima->mode == SI_MODE_PAINT) {
          return &ts->imapaint.paint;
        }
      }
      else {
        return &ts->imapaint.paint;
      }
    }
    else {
      return BKE_paint_get_active(*bmain, sce, view_layer);
    }
  }

  return nullptr;
}

PaintMode BKE_paintmode_get_active_from_context(const bContext *C)
{
  const Main *bmain = CTX_data_main(C);
  Scene *sce = CTX_data_scene(C);
  ViewLayer *view_layer = CTX_data_view_layer(C);

  if (sce && view_layer) {
    BKE_view_layer_synced_ensure(*bmain, sce, view_layer);
    Object *obact = BKE_view_layer_active_object_get(view_layer);

    SpaceImage *sima = CTX_wm_space_image(C);
    if (sima != nullptr) {
      if (obact && obact->mode == OB_MODE_EDIT) {
        if (sima->mode == SI_MODE_PAINT) {
          return PaintMode::Texture2D;
        }
      }
      else {
        return PaintMode::Texture2D;
      }
    }
    else if (obact) {
      switch (obact->mode) {
        case OB_MODE_SCULPT:
          return PaintMode::Sculpt;
        case OB_MODE_SCULPT_GREASE_PENCIL:
          if (obact->type == OB_GREASE_PENCIL) {
            return PaintMode::SculptGPencil;
          }
          return PaintMode::Invalid;
        case OB_MODE_PAINT_GREASE_PENCIL:
          return PaintMode::GPencil;
        case OB_MODE_WEIGHT_GREASE_PENCIL:
          return PaintMode::WeightGPencil;
        case OB_MODE_VERTEX_GREASE_PENCIL:
          return PaintMode::VertexGPencil;
        case OB_MODE_VERTEX_PAINT:
          return PaintMode::Vertex;
        case OB_MODE_WEIGHT_PAINT:
          return PaintMode::Weight;
        case OB_MODE_TEXTURE_PAINT:
          return PaintMode::Texture3D;
        case OB_MODE_SCULPT_CURVES:
          return PaintMode::SculptCurves;
        default:
          return PaintMode::Texture2D;
      }
    }
    else {
      /* default to image paint */
      return PaintMode::Texture2D;
    }
  }

  return PaintMode::Invalid;
}

PaintMode BKE_paintmode_get_from_tool(const bToolRef *tref)
{
  if (tref->space_type == SPACE_VIEW3D) {
    switch (tref->mode) {
      case CTX_MODE_SCULPT:
        return PaintMode::Sculpt;
      case CTX_MODE_PAINT_VERTEX:
        return PaintMode::Vertex;
      case CTX_MODE_PAINT_WEIGHT:
        return PaintMode::Weight;
      case CTX_MODE_PAINT_GPENCIL_LEGACY:
        return PaintMode::GPencil;
      case CTX_MODE_PAINT_TEXTURE:
        return PaintMode::Texture3D;
      case CTX_MODE_VERTEX_GREASE_PENCIL:
      case CTX_MODE_VERTEX_GPENCIL_LEGACY:
        return PaintMode::VertexGPencil;
      case CTX_MODE_SCULPT_GPENCIL_LEGACY:
        return PaintMode::SculptGPencil;
      case CTX_MODE_WEIGHT_GREASE_PENCIL:
      case CTX_MODE_WEIGHT_GPENCIL_LEGACY:
        return PaintMode::WeightGPencil;
      case CTX_MODE_SCULPT_CURVES:
        return PaintMode::SculptCurves;
      case CTX_MODE_PAINT_GREASE_PENCIL:
        return PaintMode::GPencil;
      case CTX_MODE_SCULPT_GREASE_PENCIL:
        return PaintMode::SculptGPencil;
    }
  }
  else if (tref->space_type == SPACE_IMAGE) {
    switch (tref->mode) {
      case SI_MODE_PAINT:
        return PaintMode::Texture2D;
    }
  }

  return PaintMode::Invalid;
}

bool BKE_paint_use_unified_size(const Paint *paint)
{
  /* For now, Grease Pencil Draw mode doesn't use the unified paint settings. */
  if (paint->runtime->ob_mode == OB_MODE_PAINT_GREASE_PENCIL) {
    return false;
  }

  return paint->unified_paint_settings.flag & UNIFIED_PAINT_SIZE;
}

bool BKE_paint_use_unified_strength(const Paint *paint)
{
  /* For now, Grease Pencil Draw mode doesn't use the unified paint settings. */
  if (paint->runtime->ob_mode == OB_MODE_PAINT_GREASE_PENCIL) {
    return false;
  }

  return paint->unified_paint_settings.flag & UNIFIED_PAINT_ALPHA;
}

bool BKE_paint_use_unified_color(const Paint *paint)
{
  /* For now, Grease Pencil Draw mode doesn't use the unified paint settings. */
  if (paint->runtime->ob_mode == OB_MODE_PAINT_GREASE_PENCIL) {
    return false;
  }

  return paint->unified_paint_settings.flag & UNIFIED_PAINT_COLOR;
}

float BKE_paint_mirror_snap_distance_get(const Paint &paint)
{
  return paint.mirror_snap_distance > 0.0f ? paint.mirror_snap_distance : 2.0f;
}

/**
 * After changing #Paint.brush_asset_reference, call this to activate the matching brush, importing
 * it if necessary. Has no effect if #Paint.brush is set already.
 */
static bool paint_brush_update_from_asset_reference(Main *bmain, Scene *scene, Paint *paint)
{
  /* Don't resolve this during file read, it will be done after. */
  if (bmain->is_locked_for_linking) {
    return false;
  }
  /* Attempt to restore a valid active brush from brush asset information. */
  if (paint->brush != nullptr) {
    return false;
  }
  if (paint->brush_asset_reference == nullptr) {
    return false;
  }

  Brush *brush = reinterpret_cast<Brush *>(
      bke::asset_edit_id_from_weak_reference(*bmain, ID_BR, *paint->brush_asset_reference));
  BLI_assert(brush == nullptr || bke::asset_edit_id_is_editable(brush->id));

  /* Ensure we have a brush with appropriate mode to assign.
   * Could happen if contents of asset blend was manually changed. */
  if (brush == nullptr || (paint->runtime->ob_mode & brush->ob_mode) == 0) {
    MEM_delete(paint->brush_asset_reference);
    paint->brush_asset_reference = nullptr;
    return false;
  }

  paint->brush = brush;
  if (scene != nullptr) {
    BKE_paint_material_brush_preset_apply(*scene, *brush);
  }
  return true;
}

Brush *BKE_paint_brush(Paint *paint)
{
  return paint ? paint->brush : nullptr;
}

const Brush *BKE_paint_brush_for_read(const Paint *paint)
{
  return paint ? paint->brush : nullptr;
}

bool BKE_paint_can_use_brush(const Paint *paint, const Brush *brush)
{
  if (paint == nullptr) {
    return false;
  }
  return !brush || (paint->runtime->ob_mode & brush->ob_mode) != 0;
}

static AssetWeakReference *asset_reference_create_from_brush(Brush *brush)
{
  if (std::optional<AssetWeakReference> weak_ref = bke::asset_edit_weak_reference_from_id(
          brush->id))
  {
    return MEM_new<AssetWeakReference>(__func__, *weak_ref);
  }

  return nullptr;
}

/**
 * Whether \a brush must stay out of the material brush preset system: it is a Curve Patch effect's
 * private snapshot. Its channels are the effect's private state, kept in the snapshot itself, and
 * a preset keyed by its name would outlive it while the snapshot name uniqueness hands that name
 * to a later snapshot -- which would then come back with a deleted effect's textures. The one
 * place the exclusion rule lives; the name-only variant below serves the purge, which has no
 * #Brush.
 */
static bool paint_material_brush_preset_is_excluded(const Brush &brush)
{
  return BKE_paint_layers_is_curve_patch_snapshot(brush);
}

/** The same exclusion for the local-only \a local_name a preset is keyed by. */
static bool paint_material_brush_preset_name_is_excluded(const char *local_name)
{
  return BKE_paint_layers_is_curve_patch_snapshot_name(local_name);
}

/**
 * Reapplies this session's sticky "Use Texture Overlay" state (set by toggling the option on
 * whichever brush was active before, see #rna_Brush_texture_overlay_session_update) to the brush
 * that just became active, so the user doesn't have to re-enable it by hand on every brush.
 */
static void paint_apply_session_texture_overlay(Paint *paint, Brush *brush)
{
  if (brush == nullptr || paint->runtime == nullptr ||
      !paint->runtime->session_use_texture_overlay)
  {
    return;
  }

  brush->overlay_flags |= BRUSH_OVERLAY_PRIMARY;
  brush->texture_overlay_alpha = paint->runtime->session_texture_overlay_alpha;
  BKE_brush_tag_unsaved_changes(brush);
}

/* -------------------------------------------------------------------- */
/** \name Correction Preview Window
 * \{ */

/**
 * Session-only state of the screen-space Correction preview: the window that opens when a
 * #BrushMaterialPaintCorrection / #BrushMaskCorrection parameter is edited.
 *
 * Like #PaintRuntime::session_use_texture_overlay this describes the live paint session, not brush
 * data, so a save/load or a restart must not resurrect a preview for an edit the file cannot
 * represent. Every field lives in one object so #reset cannot leave one behind. The animation
 * timer itself belongs to the editors (see paint_cursor.cc): this module only owns the time-based
 * state, so #blenkernel does not depend on the window manager to notify.
 */
struct CorrectionPreviewWindow {
  /** When the last edit happened; 0 keeps the window closed. */
  double stamp = 0.0;
  /** When the overlay appeared (first edit of this burst), for the fade-in. */
  double opened_at = 0.0;
  /** The brush whose correction was edited last; the window belongs to that brush only. */
  const Brush *brush = nullptr;
  /** True after a Material Paint channel correction edit, false after a Mask one. */
  bool prefer_material = false;
  /** The edited #eMaterialPaintChannel, or -1 when the last edit was not a channel. */
  int channel = -1;
  /** Monotonic cache key: bumped on every edit, never reused after a reset. */
  uint64_t generation = 0;

  /** Keep the preview visible this long after the last edit. */
  static constexpr double hold_seconds = 3.0;
  /** The overlay fades in this fast when it appears. */
  static constexpr double fade_in_seconds = 0.15;
  /** And fades out this fast once the hold elapsed. */
  static constexpr double fade_out_seconds = 0.3;
  /** Hold plus fade-out: how long the window can still be on screen. */
  static constexpr double visible_seconds = hold_seconds + fade_out_seconds;

  bool is_open() const;
  float alpha() const;
  double redraw_interval() const;
  void reset();
};

static CorrectionPreviewWindow preview_window;

bool CorrectionPreviewWindow::is_open() const
{
  /* The stamp is only compared, never dereferenced, so a window opened for a brush that was freed
   * in the meantime cannot crash this check. */
  return stamp != 0.0 && (BLI_time_now_seconds() - stamp) < visible_seconds;
}

float CorrectionPreviewWindow::alpha() const
{
  if (stamp == 0.0) {
    return 0.0f;
  }
  const double now = BLI_time_now_seconds();
  const double age = now - stamp;
  const double since_open = now - opened_at;
  if (since_open < fade_in_seconds) {
    return float(since_open / fade_in_seconds);
  }
  if (age < hold_seconds) {
    return 1.0f;
  }
  const double fade = (age - hold_seconds) / fade_out_seconds;
  if (fade >= 1.0) {
    return 0.0f;
  }
  return float(1.0 - fade);
}

double CorrectionPreviewWindow::redraw_interval() const
{
  if (stamp == 0.0) {
    return 0.0;
  }
  const double now = BLI_time_now_seconds();
  const double since_open = now - opened_at;
  if (since_open < fade_in_seconds) {
    return 1.0 / 60.0;
  }
  const double age = now - stamp;
  if (age < hold_seconds) {
    /* A single redraw when the hold expires starts the fade-out. */
    return hold_seconds - age;
  }
  if (age < visible_seconds) {
    return 1.0 / 60.0;
  }
  return 0.0;
}

void CorrectionPreviewWindow::reset()
{
  /* #generation stays monotonic: a preview cache keyed on it must never match a reopened window
   * by coincidence. */
  const uint64_t kept_generation = generation;
  *this = CorrectionPreviewWindow{};
  generation = kept_generation;
}

void BKE_paint_correction_preview_touch(const Brush &brush,
                                        const bool prefer_material,
                                        const int material_channel)
{
  const double now = BLI_time_now_seconds();
  if (!preview_window.is_open()) {
    preview_window.opened_at = now;
  }
  /* Stamp last: the hold is measured from the last edit, so a held slider keeps extending it. */
  preview_window.brush = &brush;
  preview_window.prefer_material = prefer_material;
  preview_window.channel = material_channel;
  preview_window.stamp = now;
  /* The cache keys on this, so every edit that opens or extends the window shows its result. */
  preview_window.generation++;
}

bool BKE_paint_correction_preview_active(const Brush &brush)
{
  /* Pointer comparison only: a window opened for another brush must not preview this one. */
  return preview_window.brush == &brush && preview_window.is_open();
}

bool BKE_paint_correction_preview_material_preferred()
{
  return preview_window.prefer_material;
}

int BKE_paint_correction_preview_material_channel()
{
  return preview_window.channel;
}

float BKE_paint_correction_preview_alpha()
{
  return preview_window.alpha();
}

double BKE_paint_correction_preview_redraw_interval()
{
  return preview_window.redraw_interval();
}

uint64_t BKE_paint_correction_preview_generation()
{
  return preview_window.generation;
}

void BKE_paint_correction_preview_clear()
{
  preview_window.reset();
}

/** \} */

static bool material_brush_preset_matches(const PaintMaterialBrushPreset &preset,
                                          const Brush &brush)
{
  if (ID_IS_LINKED(&brush.id)) {
    if (preset.asset_ref == nullptr) {
      return false;
    }
    const std::optional<AssetWeakReference> brush_ref = bke::asset_edit_weak_reference_from_id(
        brush.id);
    return brush_ref.has_value() && *preset.asset_ref == *brush_ref;
  }
  return preset.local_name != nullptr && STREQ(preset.local_name, brush.id.name + 2);
}

PaintMaterialBrushPreset *BKE_paint_material_brush_preset_find(Scene &scene, const Brush &brush)
{
  for (PaintMaterialBrushPreset &preset :
       scene.toolsettings->paint_mode.material_paint_brush_presets)
  {
    if (preset.asset_ref == nullptr && preset.local_name == nullptr) {
      /* Malformed node (hand-edited or corrupted file); never matches. */
      continue;
    }
    if (material_brush_preset_matches(preset, brush)) {
      return &preset;
    }
  }
  return nullptr;
}

PaintMaterialBrushPreset *BKE_paint_material_brush_preset_ensure(Scene &scene, const Brush &brush)
{
  if (PaintMaterialBrushPreset *existing = BKE_paint_material_brush_preset_find(scene, brush)) {
    return existing;
  }

  PaintMaterialBrushPreset *preset = MEM_new<PaintMaterialBrushPreset>(__func__);
  if (ID_IS_LINKED(&brush.id)) {
    if (const std::optional<AssetWeakReference> brush_ref = bke::asset_edit_weak_reference_from_id(
            brush.id))
    {
      preset->asset_ref = MEM_new<AssetWeakReference>(__func__, *brush_ref);
    }
  }
  else {
    preset->local_name = BLI_strdup(brush.id.name + 2);
  }

  if (brush.material_paint != nullptr) {
    preset->material_paint = BKE_brush_material_paint_copy(*brush.material_paint, 0);
  }
  else {
    preset->material_paint = BKE_brush_material_paint_create_default();
  }

  BLI_addtail(&scene.toolsettings->paint_mode.material_paint_brush_presets, preset);
  return preset;
}

void BKE_paint_material_brush_preset_apply(Scene &scene, Brush &brush)
{
  /* Do not create a default preset or allocate #Brush.material_paint here. That is the PBR Paint
   * opt-in (#PAINT_OT_material_paint_brush_ensure). Switching brushes must not expand the PBR UI
   * for a brush the user has never set up. */
  /* A Curve Patch snapshot is the effect's own brush: its channels are its private state, kept in
   * the snapshot itself, which outlives every switch. The preset system skips snapshots entirely,
   * in both directions (see #paint_material_brush_preset_is_excluded). */
  if (paint_material_brush_preset_is_excluded(brush)) {
    return;
  }
  PaintMaterialBrushPreset *preset = BKE_paint_material_brush_preset_find(scene, brush);
  if (preset == nullptr) {
    return;
  }
  BKE_brush_material_paint_ensure(&brush);
  BKE_brush_material_paint_copy_into(*brush.material_paint, *preset->material_paint);
}

void BKE_paint_material_brush_preset_snapshot(Scene &scene, const Brush &brush)
{
  if (brush.material_paint == nullptr) {
    return;
  }
  /* The other half of the snapshot skip (see #paint_material_brush_preset_is_excluded). */
  if (paint_material_brush_preset_is_excluded(brush)) {
    return;
  }
  PaintMaterialBrushPreset *preset = BKE_paint_material_brush_preset_ensure(scene, brush);
  BKE_brush_material_paint_copy_into(*preset->material_paint, *brush.material_paint);
}

void BKE_paint_material_brush_preset_free(PaintMaterialBrushPreset *preset,
                                          const bool do_user_refcount)
{
  if (preset == nullptr) {
    return;
  }
  BKE_brush_material_paint_free(preset->material_paint, do_user_refcount);
  MEM_delete(preset->asset_ref);
  MEM_delete(preset->local_name);
  MEM_delete(preset);
}

void BKE_paint_material_brush_preset_remove(Scene &scene, const Brush &brush)
{
  PaintMaterialBrushPreset *preset = BKE_paint_material_brush_preset_find(scene, brush);
  if (preset == nullptr) {
    return;
  }
  BLI_remlink(&scene.toolsettings->paint_mode.material_paint_brush_presets, preset);
  BKE_paint_material_brush_preset_free(preset, true);
}

/**
 * Drops presets that can no longer belong to any brush: malformed nodes, and local-brush presets
 * whose brush is gone from \a bmain. Asset presets are kept even when the asset brush is not
 * currently loaded into \a bmain, since not being loaded says nothing about the asset still
 * existing on disk.
 */
static void paint_material_brush_presets_purge_unused(Main *bmain, Scene &scene)
{
  ListBaseT<PaintMaterialBrushPreset> &presets =
      scene.toolsettings->paint_mode.material_paint_brush_presets;
  for (PaintMaterialBrushPreset &preset : presets.items_mutable()) {
    const bool is_malformed = preset.asset_ref == nullptr && preset.local_name == nullptr;
    /* Passing null for the library restricts the lookup to local IDs, which is what a
     * #PaintMaterialBrushPreset.local_name key refers to. */
    const bool is_orphaned_local = preset.local_name != nullptr &&
                                   BKE_libblock_find_name(
                                       bmain, ID_BR, preset.local_name, nullptr) == nullptr;
    /* A preset keyed by a Curve Patch snapshot's name is stale by construction: the preset system
     * skips snapshots (see #paint_material_brush_preset_is_excluded), so whatever this carries was
     * written by an older build, for a snapshot whose textures it must not resurrect. */
    const bool is_snapshot_keyed = paint_material_brush_preset_name_is_excluded(preset.local_name);
    if (is_malformed || is_orphaned_local || is_snapshot_keyed) {
      BLI_remlink(&presets, &preset);
      BKE_paint_material_brush_preset_free(&preset, true);
    }
  }
}

void BKE_paint_material_brush_presets_prepare_for_save(Main *bmain)
{
  for (Scene &scene : bmain->scenes) {
    if (scene.toolsettings == nullptr) {
      continue;
    }
    if (scene.toolsettings->sculpt != nullptr) {
      if (Brush *brush = scene.toolsettings->sculpt->paint.brush) {
        BKE_paint_material_brush_preset_snapshot(scene, *brush);
      }
    }
    if (Brush *brush = scene.toolsettings->imapaint.paint.brush) {
      BKE_paint_material_brush_preset_snapshot(scene, *brush);
    }
    paint_material_brush_presets_purge_unused(bmain, scene);
  }
}

bool BKE_paint_brush_set(Main *bmain,
                         Paint *paint,
                         const AssetWeakReference &brush_asset_reference)
{
  /* Don't resolve this during file read, it will be done after. */
  if (bmain->is_locked_for_linking) {
    return false;
  }

  Brush *brush = reinterpret_cast<Brush *>(
      bke::asset_edit_id_from_weak_reference(*bmain, ID_BR, brush_asset_reference));
  BLI_assert(brush == nullptr || !ID_IS_LINKED(brush) ||
             bke::asset_edit_id_is_editable(brush->id));

  /* Ensure we have a brush with appropriate mode to assign.
   * Could happen if contents of asset blend were manually changed. */
  if (brush == nullptr || !BKE_paint_can_use_brush(paint, brush)) {
    return false;
  }

  /* Read before the assignment below: the group override mechanism uses the brush that was
   * active before the switch as its source. */
  Brush *previous_brush = paint->brush;

  /* Check if brush is actually changing to avoid unnecessary overlay invalidation. */
  const bool brush_changed = (previous_brush != brush);

  /* Update the brush itself. */
  paint->brush = brush;
  /* Update the brush asset reference. */
  {
    MEM_delete(paint->brush_asset_reference);
    paint->brush_asset_reference = nullptr;
    if (brush != nullptr) {
      BLI_assert(bke::asset_edit_weak_reference_from_id(brush->id) == brush_asset_reference);
      paint->brush_asset_reference = MEM_new<AssetWeakReference>(__func__, brush_asset_reference);
    }
  }

  /* Invalidate overlay when brush changes to force texture reload. */
  if (brush_changed) {
    /* The preview belongs to the correction parameters of the brush being left, so its window goes
     * down with it; the new brush shows nothing until its own correction is edited. */
    BKE_paint_correction_preview_clear();
    BKE_paint_invalidate_overlay_all();
    paint_apply_session_texture_overlay(paint, brush);
    BKE_paint_brush_group_overrides_apply(paint, previous_brush, brush);
  }

  return true;
}

bool BKE_paint_brush_set(Paint *paint, Brush *brush)
{
  if (!BKE_paint_can_use_brush(paint, brush)) {
    return false;
  }

  /* Read before the assignment below, see the other #BKE_paint_brush_set overload. */
  Brush *previous_brush = paint->brush;

  /* Check if brush is actually changing to avoid unnecessary overlay invalidation. */
  const bool brush_changed = (previous_brush != brush);

  paint->brush = brush;

  MEM_delete(paint->brush_asset_reference);
  paint->brush_asset_reference = nullptr;
  if (brush != nullptr) {
    paint->brush_asset_reference = asset_reference_create_from_brush(brush);
  }

  /* Invalidate overlay when brush changes to force texture reload. */
  if (brush_changed) {
    /* Same as the asset-reference overload: the preview belongs to the brush being left. */
    BKE_paint_correction_preview_clear();
    BKE_paint_invalidate_overlay_all();
    paint_apply_session_texture_overlay(paint, brush);
    BKE_paint_brush_group_overrides_apply(paint, previous_brush, brush);
  }

  return true;
}

bool BKE_paint_brush_set_synced(Scene &scene, Paint &paint, Brush *brush)
{
  Brush *previous = paint.brush;
  if (!BKE_paint_brush_set(&paint, brush)) {
    return false;
  }
  if (previous != brush) {
    if (previous != nullptr) {
      BKE_paint_material_brush_preset_snapshot(scene, *previous);
    }
    if (brush != nullptr) {
      BKE_paint_material_brush_preset_apply(scene, *brush);
    }
  }
  return true;
}

bool BKE_paint_brush_set_synced(Main &bmain,
                                Scene &scene,
                                Paint &paint,
                                const AssetWeakReference &brush_asset_reference)
{
  Brush *previous = paint.brush;
  if (!BKE_paint_brush_set(&bmain, &paint, brush_asset_reference)) {
    return false;
  }
  Brush *current = paint.brush;
  if (previous != current) {
    if (previous != nullptr) {
      BKE_paint_material_brush_preset_snapshot(scene, *previous);
    }
    if (current != nullptr) {
      BKE_paint_material_brush_preset_apply(scene, *current);
    }
  }
  return true;
}

static const char *paint_brush_essentials_asset_file_name_from_paint_mode(
    const PaintMode paint_mode)
{
  switch (paint_mode) {
    case PaintMode::Sculpt:
      return "essentials_brushes-mesh_sculpt.blend";
    case PaintMode::Vertex:
      return "essentials_brushes-mesh_vertex.blend";
    case PaintMode::Weight:
      return "essentials_brushes-mesh_weight.blend";
    case PaintMode::Texture2D:
    case PaintMode::Texture3D:
      return "essentials_brushes-mesh_texture.blend";
    case PaintMode::GPencil:
      return "essentials_brushes-gp_draw.blend";
    case PaintMode::SculptGPencil:
      return "essentials_brushes-gp_sculpt.blend";
    case PaintMode::WeightGPencil:
      return "essentials_brushes-gp_weight.blend";
    case PaintMode::VertexGPencil:
      return "essentials_brushes-gp_vertex.blend";
    case PaintMode::SculptCurves:
      return "essentials_brushes-curve_sculpt.blend";
    default:
      return nullptr;
  }
}

static AssetWeakReference *paint_brush_asset_reference_ptr_from_essentials(
    const char *name, const PaintMode paint_mode)
{
  const char *essentials_file_name = paint_brush_essentials_asset_file_name_from_paint_mode(
      paint_mode);
  if (!essentials_file_name) {
    return nullptr;
  }

  AssetWeakReference *weak_ref = MEM_new<AssetWeakReference>(__func__);
  weak_ref->asset_library_type = eAssetLibraryType::ASSET_LIBRARY_ESSENTIALS;
  weak_ref->asset_library_identifier = nullptr;
  weak_ref->relative_asset_identifier = BLI_sprintfN(
      "brushes/%s/Brush/%s", essentials_file_name, name);
  return weak_ref;
}

static std::optional<AssetWeakReference> paint_brush_asset_reference_from_essentials(
    const char *name, const PaintMode paint_mode)
{
  const char *essentials_file_name = paint_brush_essentials_asset_file_name_from_paint_mode(
      paint_mode);
  if (!essentials_file_name) {
    return {};
  }

  AssetWeakReference weak_ref;
  weak_ref.asset_library_type = eAssetLibraryType::ASSET_LIBRARY_ESSENTIALS;
  weak_ref.asset_library_identifier = nullptr;
  weak_ref.relative_asset_identifier = BLI_sprintfN(
      "brushes/%s/Brush/%s", essentials_file_name, name);
  return weak_ref;
}

Brush *BKE_paint_brush_from_essentials(Main *bmain, const PaintMode paint_mode, const char *name)
{
  std::optional<AssetWeakReference> weak_ref = paint_brush_asset_reference_from_essentials(
      name, paint_mode);
  if (!weak_ref) {
    return nullptr;
  }

  return reinterpret_cast<Brush *>(
      bke::asset_edit_id_from_weak_reference(*bmain, ID_BR, *weak_ref));
}

static void paint_brush_set_essentials_reference(Paint *paint, const char *name)
{
  /* Set brush asset reference to a named brush in the essentials asset library. */
  MEM_delete(paint->brush_asset_reference);

  BLI_assert(paint->runtime->initialized);
  paint->brush_asset_reference = paint_brush_asset_reference_ptr_from_essentials(
      name, paint->runtime->paint_mode);
  paint->brush = nullptr;
}

static void paint_brush_default_essentials_name_get(const PaintMode paint_mode,
                                                    std::optional<int> brush_type,
                                                    StringRefNull *r_name)
{
  const char *name = "";

  switch (paint_mode) {
    case PaintMode::Sculpt:
      name = "Draw";
      if (brush_type) {
        switch (eBrushSculptType(*brush_type)) {
          case SCULPT_BRUSH_TYPE_MASK:
            name = "Mask";
            break;
          case SCULPT_BRUSH_TYPE_DRAW_FACE_SETS:
            name = "Face Set Paint";
            break;
          case SCULPT_BRUSH_TYPE_PAINT:
            name = "Paint Hard";
            break;
          case SCULPT_BRUSH_TYPE_TEXTURE_FILL:
            name = "Fill";
            break;
          case SCULPT_BRUSH_TYPE_CLONE:
            /* Requires a dedicated "Clone" essentials brush asset (with its own
             * `sculpt_brush_type == SCULPT_BRUSH_TYPE_CLONE` baked in) in
             * essentials_brushes-mesh_sculpt.blend; until it ships, the tool
             * activates the remembered binding or any brush with Brush Type = Clone. */
            name = "Clone";
            break;
          case SCULPT_BRUSH_TYPE_CLONE_MESH:
            /* Same situation as #SCULPT_BRUSH_TYPE_CLONE above: no essentials asset yet, so
             * the tool activates the remembered binding or any brush with
             * Brush Type = Clone Stamp Mesh. */
            name = "Clone Stamp Mesh";
            break;
          case SCULPT_BRUSH_TYPE_SIMPLIFY:
            name = "Density";
            break;
          case SCULPT_BRUSH_TYPE_DISPLACEMENT_ERASER:
            name = "Erase Multires Displacement";
            break;
          case SCULPT_BRUSH_TYPE_LAYER_ERASER:
            /* Requires a dedicated "Erase Layer" essentials brush asset (with its own
             * `sculpt_brush_type == SCULPT_BRUSH_TYPE_LAYER_ERASER` baked in) in
             * essentials_brushes-mesh_sculpt.blend. Loading an essentials asset returns that
             * asset's Brush ID as-is: nothing in the tool-activation path rewrites
             * `sculpt_brush_type` to match the tool's declared type, so pointing this at any
             * other brush's name (e.g. "Erase Multires Displacement") would activate a brush
             * that is still that other type. */
            name = "Erase Sculpt Layer";
            break;
          case SCULPT_BRUSH_TYPE_DISPLACEMENT_SMEAR:
            name = "Smear Multires Displacement";
            break;
          default:
            break;
        }
      }
      break;
    case PaintMode::Vertex:
      name = "Paint Hard";
      if (brush_type) {
        switch (eBrushVertexPaintType(*brush_type)) {
          case VPAINT_BRUSH_TYPE_BLUR:
            name = "Blur";
            break;
          case VPAINT_BRUSH_TYPE_AVERAGE:
            name = "Average";
            break;
          case VPAINT_BRUSH_TYPE_SMEAR:
            name = "Smear";
            break;
          case VPAINT_BRUSH_TYPE_DRAW:
            /* Use default, don't override. */
            break;
        }
      }
      break;
    case PaintMode::Weight:
      name = "Paint";
      if (brush_type) {
        switch (eBrushWeightPaintType(*brush_type)) {
          case WPAINT_BRUSH_TYPE_BLUR:
            name = "Blur";
            break;
          case WPAINT_BRUSH_TYPE_AVERAGE:
            name = "Average";
            break;
          case WPAINT_BRUSH_TYPE_SMEAR:
            name = "Smear";
            break;
          case WPAINT_BRUSH_TYPE_DRAW:
            /* Use default, don't override. */
            break;
        }
      }
      break;
    case PaintMode::Texture2D:
    case PaintMode::Texture3D:
      name = "Paint Hard";
      if (brush_type) {
        switch (eBrushImagePaintType(*brush_type)) {
          case IMAGE_PAINT_BRUSH_TYPE_SOFTEN:
            name = "Blur";
            break;
          case IMAGE_PAINT_BRUSH_TYPE_SMEAR:
            name = "Smear";
            break;
          case IMAGE_PAINT_BRUSH_TYPE_FILL:
            name = "Fill";
            break;
          case IMAGE_PAINT_BRUSH_TYPE_MASK:
            name = "Mask";
            break;
          case IMAGE_PAINT_BRUSH_TYPE_CLONE:
            name = "Clone";
            break;
          case IMAGE_PAINT_BRUSH_TYPE_DRAW:
            break;
        }
      }
      break;
    case PaintMode::SculptCurves:
      name = "Comb";
      if (brush_type) {
        switch (eBrushCurvesSculptType(*brush_type)) {
          case CURVES_SCULPT_BRUSH_TYPE_ADD:
            name = "Add";
            break;
          case CURVES_SCULPT_BRUSH_TYPE_DELETE:
            name = "Delete";
            break;
          case CURVES_SCULPT_BRUSH_TYPE_DENSITY:
            name = "Density";
            break;
          case CURVES_SCULPT_BRUSH_TYPE_SELECTION_PAINT:
            name = "Select";
            break;
          default:
            break;
        }
      }
      break;
    case PaintMode::GPencil:
      name = "Pencil";
      /* Different default brush for some brush types. */
      if (brush_type) {
        switch (eBrushGPaintType(*brush_type)) {
          case GPAINT_BRUSH_TYPE_ERASE:
            name = "Eraser Hard";
            break;
          case GPAINT_BRUSH_TYPE_FILL:
            name = "Fill";
            break;
          case GPAINT_BRUSH_TYPE_DRAW:
          case GPAINT_BRUSH_TYPE_TINT:
            /* Use default, don't override. */
            break;
        }
      }
      break;
    case PaintMode::VertexGPencil:
      name = "Paint";
      if (brush_type) {
        switch (eBrushGPVertexType(*brush_type)) {
          case GPVERTEX_BRUSH_TYPE_BLUR:
            name = "Blur";
            break;
          case GPVERTEX_BRUSH_TYPE_AVERAGE:
            name = "Average";
            break;
          case GPVERTEX_BRUSH_TYPE_SMEAR:
            name = "Smear";
            break;
          case GPVERTEX_BRUSH_TYPE_REPLACE:
            name = "Replace";
            break;
          case GPVERTEX_BRUSH_TYPE_DRAW:
            /* Use default, don't override. */
            break;
          case GPVERTEX_BRUSH_TYPE_TINT:
            /* Unused brush type. */
            BLI_assert_unreachable();
            break;
        }
      }
      break;
    case PaintMode::SculptGPencil:
      name = "Smooth";
      if (brush_type) {
        switch (eBrushGPSculptType(*brush_type)) {
          case GPSCULPT_BRUSH_TYPE_CLONE:
            name = "Clone";
            break;
          default:
            break;
        }
      }
      break;
    case PaintMode::WeightGPencil:
      name = "Paint";
      if (brush_type) {
        switch (eBrushGPWeightType(*brush_type)) {
          case GPWEIGHT_BRUSH_TYPE_BLUR:
            name = "Blur";
            break;
          case GPWEIGHT_BRUSH_TYPE_AVERAGE:
            name = "Average";
            break;
          case GPWEIGHT_BRUSH_TYPE_SMEAR:
            name = "Smear";
            break;
          case GPWEIGHT_BRUSH_TYPE_DRAW:
            /* Use default, don't override. */
            break;
        }
      }
      break;
    default:
      BLI_assert_unreachable();
      break;
  }

  *r_name = name;
}

std::optional<AssetWeakReference> BKE_paint_brush_type_default_reference(
    const PaintMode paint_mode, std::optional<int> brush_type)
{
  StringRefNull name;

  paint_brush_default_essentials_name_get(paint_mode, brush_type, &name);
  if (name.is_empty()) {
    return {};
  }

  return paint_brush_asset_reference_from_essentials(name.c_str(), paint_mode);
}

static void paint_brush_set_default_reference(Paint *paint, const bool do_regular = true)
{
  if (!paint->runtime || !paint->runtime->initialized) {
    /* Can happen when loading old file where toolsettings are created in versioning, without
     * calling #paint_runtime_init(). Will be done later when necessary. */
    return;
  }

  StringRefNull name;

  paint_brush_default_essentials_name_get(paint->runtime->paint_mode, std::nullopt, &name);

  if (do_regular && !name.is_empty()) {
    paint_brush_set_essentials_reference(paint, name.c_str());
  }
}

void BKE_paint_brushes_set_default_references(ToolSettings *ts)
{
  if (ts->sculpt) {
    paint_brush_set_default_reference(&ts->sculpt->paint);
  }
  if (ts->curves_sculpt) {
    paint_brush_set_default_reference(&ts->curves_sculpt->paint);
  }
  if (ts->wpaint) {
    paint_brush_set_default_reference(&ts->wpaint->paint);
  }
  if (ts->vpaint) {
    paint_brush_set_default_reference(&ts->vpaint->paint);
  }
  if (ts->gp_paint) {
    paint_brush_set_default_reference(&ts->gp_paint->paint);
  }
  if (ts->gp_vertexpaint) {
    paint_brush_set_default_reference(&ts->gp_vertexpaint->paint);
  }
  if (ts->gp_sculptpaint) {
    paint_brush_set_default_reference(&ts->gp_sculptpaint->paint);
  }
  if (ts->gp_weightpaint) {
    paint_brush_set_default_reference(&ts->gp_weightpaint->paint);
  }
  paint_brush_set_default_reference(&ts->imapaint.paint);
}

bool BKE_paint_brush_set_default(Main *bmain, Scene *scene, Paint *paint)
{
  paint_brush_set_default_reference(paint, true);
  return paint_brush_update_from_asset_reference(bmain, scene, paint);
}

bool BKE_paint_brush_set_essentials(Main *bmain, Paint *paint, const char *name)
{
  paint_brush_set_essentials_reference(paint, name);
  return paint_brush_update_from_asset_reference(bmain, nullptr, paint);
}

void BKE_paint_previous_asset_reference_set(Paint *paint,
                                            AssetWeakReference &&asset_weak_reference)
{
  if (!paint->runtime->previous_active_brush_reference) {
    paint->runtime->previous_active_brush_reference = MEM_new<AssetWeakReference>(__func__);
  }
  *paint->runtime->previous_active_brush_reference = asset_weak_reference;
}

void BKE_paint_previous_asset_reference_clear(Paint *paint)
{
  MEM_SAFE_DELETE(paint->runtime->previous_active_brush_reference);
}

void BKE_paint_brushes_validate(Main *bmain, Scene *scene, Paint *paint)
{
  /* Clear brush with invalid mode. Unclear if this can still happen,
   * but kept from old paint tool-slots code. */
  Brush *brush = BKE_paint_brush(paint);
  if (brush && (paint->runtime->ob_mode & brush->ob_mode) == 0) {
    BKE_paint_brush_set(paint, nullptr);
    BKE_paint_brush_set_default(bmain, scene, paint);
  }
}

static void paint_runtime_init(const ToolSettings *ts, Paint *paint)
{
  if (!paint->runtime) {
    paint->runtime = MEM_new<bke::PaintRuntime>(__func__);
  }

  if (paint == &ts->imapaint.paint) {
    paint->runtime->ob_mode = OB_MODE_TEXTURE_PAINT;
    /* Note: This is an odd case where 3D Texture paint and Image Paint share the same struct.
     * It would be equally valid to assign PaintMode::Texture2D to this. */
    paint->runtime->paint_mode = PaintMode::Texture3D;
  }
  else if (ts->sculpt && paint == &ts->sculpt->paint) {
    paint->runtime->ob_mode = OB_MODE_SCULPT;
    paint->runtime->paint_mode = PaintMode::Sculpt;
  }
  else if (ts->vpaint && paint == &ts->vpaint->paint) {
    paint->runtime->ob_mode = OB_MODE_VERTEX_PAINT;
    paint->runtime->paint_mode = PaintMode::Vertex;
  }
  else if (ts->wpaint && paint == &ts->wpaint->paint) {
    paint->runtime->ob_mode = OB_MODE_WEIGHT_PAINT;
    paint->runtime->paint_mode = PaintMode::Weight;
  }
  else if (ts->gp_paint && paint == &ts->gp_paint->paint) {
    paint->runtime->ob_mode = OB_MODE_PAINT_GREASE_PENCIL;
    paint->runtime->paint_mode = PaintMode::GPencil;
  }
  else if (ts->gp_vertexpaint && paint == &ts->gp_vertexpaint->paint) {
    paint->runtime->ob_mode = OB_MODE_VERTEX_GREASE_PENCIL;
    paint->runtime->paint_mode = PaintMode::VertexGPencil;
  }
  else if (ts->gp_sculptpaint && paint == &ts->gp_sculptpaint->paint) {
    paint->runtime->ob_mode = OB_MODE_SCULPT_GREASE_PENCIL;
    paint->runtime->paint_mode = PaintMode::SculptGPencil;
  }
  else if (ts->gp_weightpaint && paint == &ts->gp_weightpaint->paint) {
    paint->runtime->ob_mode = OB_MODE_WEIGHT_GREASE_PENCIL;
    paint->runtime->paint_mode = PaintMode::WeightGPencil;
  }
  else if (ts->curves_sculpt && paint == &ts->curves_sculpt->paint) {
    paint->runtime->ob_mode = OB_MODE_SCULPT_CURVES;
    paint->runtime->paint_mode = PaintMode::SculptCurves;
  }
  else {
    BLI_assert_unreachable();
  }

  paint->runtime->initialized = true;
}

uint BKE_paint_get_brush_type_offset_from_paintmode(const PaintMode mode)
{
  switch (mode) {
    case PaintMode::Texture2D:
    case PaintMode::Texture3D:
      return offsetof(Brush, image_brush_type);
    case PaintMode::Sculpt:
      return offsetof(Brush, sculpt_brush_type);
    case PaintMode::Vertex:
      return offsetof(Brush, vertex_brush_type);
    case PaintMode::Weight:
      return offsetof(Brush, weight_brush_type);
    case PaintMode::GPencil:
      return offsetof(Brush, gpencil_brush_type);
    case PaintMode::VertexGPencil:
      return offsetof(Brush, gpencil_vertex_brush_type);
    case PaintMode::SculptGPencil:
      return offsetof(Brush, gpencil_sculpt_brush_type);
    case PaintMode::WeightGPencil:
      return offsetof(Brush, gpencil_weight_brush_type);
    case PaintMode::SculptCurves:
      return offsetof(Brush, curves_sculpt_brush_type);
    case PaintMode::Invalid:
      break; /* We don't use these yet. */
  }
  return 0;
}

std::optional<int> BKE_paint_get_brush_type_from_obmode(const Brush *brush,
                                                        const eObjectMode ob_mode)
{
  switch (ob_mode) {
    case OB_MODE_TEXTURE_PAINT:
    case OB_MODE_EDIT:
      return brush->image_brush_type;
    case OB_MODE_SCULPT:
      return brush->sculpt_brush_type;
    case OB_MODE_VERTEX_PAINT:
      return brush->vertex_brush_type;
    case OB_MODE_WEIGHT_PAINT:
      return brush->weight_brush_type;
    case OB_MODE_PAINT_GREASE_PENCIL:
      return brush->gpencil_brush_type;
    case OB_MODE_VERTEX_GREASE_PENCIL:
      return brush->gpencil_vertex_brush_type;
    case OB_MODE_SCULPT_GREASE_PENCIL:
      return brush->gpencil_sculpt_brush_type;
    case OB_MODE_WEIGHT_GREASE_PENCIL:
      return brush->gpencil_weight_brush_type;
    case OB_MODE_SCULPT_CURVES:
      return brush->curves_sculpt_brush_type;
    default:
      return {};
  }
}

std::optional<int> BKE_paint_get_brush_type_from_paintmode(const Brush *brush,
                                                           const PaintMode mode)
{
  switch (mode) {
    case PaintMode::Texture2D:
    case PaintMode::Texture3D:
      return brush->image_brush_type;
    case PaintMode::Sculpt:
      return brush->sculpt_brush_type;
    case PaintMode::Vertex:
      return brush->vertex_brush_type;
    case PaintMode::Weight:
      return brush->weight_brush_type;
    case PaintMode::GPencil:
      return brush->gpencil_brush_type;
    case PaintMode::VertexGPencil:
      return brush->gpencil_vertex_brush_type;
    case PaintMode::SculptGPencil:
      return brush->gpencil_sculpt_brush_type;
    case PaintMode::WeightGPencil:
      return brush->gpencil_weight_brush_type;
    case PaintMode::SculptCurves:
      return brush->curves_sculpt_brush_type;
    case PaintMode::Invalid:
    default:
      return {};
  }
}

PaintCurve *BKE_paint_curve_add(Main *bmain, const char *name)
{
  PaintCurve *pc = BKE_id_new<PaintCurve>(bmain, name);
  /* MEM_new_zeroed zeros all fields; the C++ default initializer `= 1` is never called.
   * Set explicitly so new curves start in 3D mode as intended. */
  pc->use_3d_space = 1;
  /* Same gotcha: the DNA member initializer is not applied here, so enable the radius handles
   * explicitly. Otherwise the field stays zeroed and the handles are never drawn or hit-tested. */
  pc->show_radius_handles = 1;
  /* Embedded `CurvesGeometry` requires placement-new via `init_data`. Guard against a missing
   * call (would crash on the first undo snapshot copying uninitialized geometry). */
  if (UNLIKELY(pc->geometry.wrap().runtime == nullptr)) {
    new (&pc->geometry) bke::CurvesGeometry();
  }
  return pc;
}

Palette *BKE_paint_palette(Paint *paint)
{
  return paint ? paint->palette : nullptr;
}

void BKE_paint_palette_set(Paint *paint, Palette *palette)
{
  if (paint) {
    id_us_min(id_cast<ID *>(paint->palette));
    paint->palette = palette;
    id_us_plus(id_cast<ID *>(paint->palette));
  }
}

void BKE_palette_color_remove(Palette *palette, PaletteColor *color)
{
  if (BLI_listbase_count_at_most(&palette->colors, palette->active_color) == palette->active_color)
  {
    palette->active_color--;
  }

  BLI_remlink(&palette->colors, color);

  if (palette->active_color < 0 && !palette->colors.is_empty()) {
    palette->active_color = 0;
  }

  MEM_delete(color);
}

void BKE_palette_clear(Palette *palette)
{
  palette->colors.free_no_destruct();
  palette->active_color = 0;
}

void BKE_palette_color_set(PaletteColor *color, const float rgb[3])
{
  copy_v3_v3(color->color, rgb);
  BKE_palette_color_sync_legacy(color);
}

void BKE_palette_color_sync_legacy(PaletteColor *color)
{
  linearrgb_to_srgb_v3_v3(color->rgb, color->color);
}

Palette *BKE_palette_add(Main *bmain, const char *name)
{
  Palette *palette = BKE_id_new<Palette>(bmain, name);
  return palette;
}

PaletteColor *BKE_palette_color_add(Palette *palette)
{
  PaletteColor *color = MEM_new<PaletteColor>(__func__);
  BLI_addtail(&palette->colors, color);
  return color;
}

bool BKE_palette_is_empty(const Palette *palette)
{
  return palette->colors.is_empty();
}

bool BKE_paint_select_face_test(const Object *ob)
{
  /* NOTE: Sculpt Mode is deliberately not part of this predicate. Extending it would also flip
   * `need_mapping` in sculpt mesh evaluation (skipping non-mapping modifiers like Geometry Nodes
   * in the viewport) and change Frame Selected, just because the sculpt face-mask toggle is on.
   * Sculpt gets its own explicit checks instead: the face select operator poll
   * (#facemask_paint_poll) and the paint overlay (#Paints overlay), both gated on
   * #Mesh.editflag & #ME_EDIT_PAINT_FACE_SEL plus the active sculpt tool. */
  return ((ob != nullptr) && (ob->type == OB_MESH) && (ob->data != nullptr) &&
          ((id_cast<Mesh *>(ob->data))->editflag & ME_EDIT_PAINT_FACE_SEL) &&
          (ob->mode &
           (OB_MODE_VERTEX_PAINT | OB_MODE_WEIGHT_PAINT | OB_MODE_TEXTURE_PAINT)));
}

bool BKE_paint_sculpt_brush_type_consumes_face_selection(const eBrushSculptType type)
{
  return ELEM(type,
              SCULPT_BRUSH_TYPE_PAINT,
              SCULPT_BRUSH_TYPE_ERASE,
              SCULPT_BRUSH_TYPE_SMEAR,
              SCULPT_BRUSH_TYPE_BLUR,
              SCULPT_BRUSH_TYPE_TEXTURE_FILL);
}

bool BKE_paint_texture_fill_wire_requested(const ToolSettings *ts)
{
  if (ts == nullptr) {
    return false;
  }
  const Brush *brush = BKE_paint_brush_for_read(&ts->imapaint.paint);
  return brush != nullptr && brush->image_brush_type == IMAGE_PAINT_BRUSH_TYPE_FILL &&
         brush->fill_show_wire != 0;
}

bool BKE_paint_fill_wire_overlay_enabled(const Scene *scene, const Object *ob)
{
  if (scene == nullptr || scene->toolsettings == nullptr || ob == nullptr) {
    return false;
  }
  if (ob->mode & OB_MODE_TEXTURE_PAINT) {
    return BKE_paint_texture_fill_wire_requested(scene->toolsettings);
  }
  const Brush *brush = nullptr;
  bool is_fill = false;
  if ((ob->mode & OB_MODE_SCULPT) && scene->toolsettings->sculpt != nullptr) {
    brush = BKE_paint_brush_for_read(&scene->toolsettings->sculpt->paint);
    is_fill = brush != nullptr && brush->sculpt_brush_type == SCULPT_BRUSH_TYPE_TEXTURE_FILL;
  }
  return is_fill && brush->fill_show_wire != 0;
}

bool BKE_paint_selection_face_wire_requested(const ToolSettings *ts)
{
  if (ts == nullptr) {
    return false;
  }
  return ts->imapaint.selection_expand == IMAGE_PAINT_SELECT_EXPAND_FACE &&
         ts->imapaint.selection_show_wire != 0;
}

bool BKE_paint_sculpt_face_selection_mask_supported(const Scene *scene,
                                                    const Object *ob,
                                                    const char *active_tool_idname)
{
  /* Mask by Color is an operator tool: it masks from the painted colors and owns no brush of its
   * own, so the active brush below says nothing about it. Its mask writing respects the face
   * selection (see the Mask by Color implementation). */
  if (active_tool_idname != nullptr && StringRef(active_tool_idname) == "builtin.mask_by_color") {
    return true;
  }
  if (scene == nullptr || scene->toolsettings == nullptr || scene->toolsettings->sculpt == nullptr) {
    return false;
  }
  /* Face selection masking only applies to the mesh PBVH; multires grids and dynamic topology
   * don't paint color attributes. */
  if (ob != nullptr) {
    const SculptSession *ss = ob->runtime->sculpt_session;
    if (ss != nullptr && ss->pbvh != nullptr && ss->pbvh->type() != bke::pbvh::Type::Mesh) {
      return false;
    }
  }
  /* Color Gradient is an operator tool as well; both its color attribute and image canvas paths
   * paint only the selected faces. */
  if (active_tool_idname != nullptr && StringRef(active_tool_idname) == "builtin.color_gradient")
  {
    return true;
  }
  const Brush *brush = BKE_paint_brush_for_read(&scene->toolsettings->sculpt->paint);
  return brush != nullptr &&
         BKE_paint_sculpt_brush_type_consumes_face_selection(brush->sculpt_brush_type);
}

bool BKE_paint_select_vert_test(const Object *ob)
{
  return ((ob != nullptr) && (ob->type == OB_MESH) && (ob->data != nullptr) &&
          ((id_cast<Mesh *>(ob->data))->editflag & ME_EDIT_PAINT_VERT_SEL) &&
          (ob->mode & OB_MODE_WEIGHT_PAINT || ob->mode & OB_MODE_VERTEX_PAINT));
}

bool BKE_paint_select_grease_pencil_test(const Object *ob)
{
  if (ob == nullptr || ob->data == nullptr) {
    return false;
  }
  if (ob->type == OB_GREASE_PENCIL) {
    return (ob->mode & (OB_MODE_SCULPT_GREASE_PENCIL | OB_MODE_VERTEX_GREASE_PENCIL));
  }
  return false;
}

bool BKE_paint_select_elem_test(const Object *ob)
{
  return (BKE_paint_select_vert_test(ob) || BKE_paint_select_face_test(ob) ||
          BKE_paint_select_grease_pencil_test(ob));
}

bool BKE_paint_always_hide_test(const Object *ob)
{
  return ((ob != nullptr) && (ob->type == OB_MESH) && (ob->data != nullptr) &&
          (ob->mode & OB_MODE_WEIGHT_PAINT || ob->mode & OB_MODE_VERTEX_PAINT));
}

void BKE_paint_cavity_curve_preset(Paint *paint, int preset)
{
  CurveMapping *cumap = nullptr;
  CurveMap *cuma = nullptr;

  if (!paint->cavity_curve) {
    paint->cavity_curve = BKE_curvemapping_add(1, 0, 0, 1, 1);
  }
  cumap = paint->cavity_curve;
  cumap->flag &= ~CUMA_EXTEND_EXTRAPOLATE;
  cumap->preset = eCurveMappingPreset(preset);

  cuma = cumap->cm;
  BKE_curvemap_reset(cuma, &cumap->clipr, cumap->preset, CurveMapSlopeType::Positive);
  BKE_curvemapping_changed(cumap, false);
}

eObjectMode BKE_paint_object_mode_from_paintmode(const PaintMode mode)
{
  switch (mode) {
    case PaintMode::Sculpt:
      return OB_MODE_SCULPT;
    case PaintMode::Vertex:
      return OB_MODE_VERTEX_PAINT;
    case PaintMode::Weight:
      return OB_MODE_WEIGHT_PAINT;
    case PaintMode::Texture2D:
    case PaintMode::Texture3D:
      return OB_MODE_TEXTURE_PAINT;
    case PaintMode::SculptCurves:
      return OB_MODE_SCULPT_CURVES;
    case PaintMode::GPencil:
      return OB_MODE_PAINT_GREASE_PENCIL;
    case PaintMode::Invalid:
    default:
      return OB_MODE_OBJECT;
  }
}

static void paint_init_data(Paint &paint)
{
  const UnifiedPaintSettings &default_ups = UnifiedPaintSettings();
  paint.unified_paint_settings.size = default_ups.size;
  paint.unified_paint_settings.input_samples = default_ups.input_samples;
  paint.unified_paint_settings.unprojected_size = default_ups.unprojected_size;
  paint.unified_paint_settings.alpha = default_ups.alpha;
  paint.unified_paint_settings.weight = default_ups.weight;
  paint.unified_paint_settings.flag = default_ups.flag;
  if (!paint.unified_paint_settings.curve_rand_hue) {
    paint.unified_paint_settings.curve_rand_hue = BKE_paint_default_curve();
  }
  if (!paint.unified_paint_settings.curve_rand_saturation) {
    paint.unified_paint_settings.curve_rand_saturation = BKE_paint_default_curve();
  }
  if (!paint.unified_paint_settings.curve_rand_value) {
    paint.unified_paint_settings.curve_rand_value = BKE_paint_default_curve();
  }
  copy_v3_v3(paint.unified_paint_settings.color, default_ups.color);
  copy_v3_v3(paint.unified_paint_settings.secondary_color, default_ups.secondary_color);
}

bool BKE_paint_ensure(ToolSettings *ts, Paint **r_paint)
{
  Paint *paint = nullptr;
  if (*r_paint) {
    if (!(*r_paint)->runtime) {
      (*r_paint)->runtime = MEM_new<bke::PaintRuntime>(__func__);
    }
    if (!(*r_paint)->runtime->initialized && *r_paint == reinterpret_cast<Paint *>(&ts->imapaint))
    {
      paint_runtime_init(ts, *r_paint);
    }
    else {
      BLI_assert(ELEM(*r_paint,
                      /* Cast is annoying, but prevent nullptr-pointer access. */
                      (Paint *)ts->gp_paint,
                      (Paint *)ts->gp_vertexpaint,
                      (Paint *)ts->gp_sculptpaint,
                      (Paint *)ts->gp_weightpaint,
                      (Paint *)ts->sculpt,
                      (Paint *)ts->vpaint,
                      (Paint *)ts->wpaint,
                      (Paint *)ts->curves_sculpt,
                      (Paint *)&ts->imapaint));
#ifndef NDEBUG
      Paint paint_test = dna::shallow_copy(**r_paint);
      paint_runtime_init(ts, *r_paint);
      /* Swap so debug doesn't hide errors when release fails. */
      dna::shallow_swap(**r_paint, paint_test);
      BLI_assert(paint_test.runtime->ob_mode == (*r_paint)->runtime->ob_mode);
#endif
    }
    return true;
  }

  if ((reinterpret_cast<VPaint **>(r_paint) == &ts->vpaint) ||
      (reinterpret_cast<VPaint **>(r_paint) == &ts->wpaint))
  {
    VPaint *data = MEM_new<VPaint>(__func__);
    paint = &data->paint;
    paint_init_data(*paint);
  }
  else if (reinterpret_cast<Sculpt **>(r_paint) == &ts->sculpt) {
    Sculpt *data = MEM_new<Sculpt>(__func__);
    /* Embedded by value, so the DNA default leaves it without stops. */
    BKE_colorband_init_gradient_default(&data->gradient_colorband);

    paint = &data->paint;
    paint_init_data(*paint);
    BKE_paint_mesh_automasking_settings_ensure(*paint);
  }
  else if (reinterpret_cast<GpPaint **>(r_paint) == &ts->gp_paint) {
    GpPaint *data = MEM_new<GpPaint>(__func__);
    paint = &data->paint;
    paint_init_data(*paint);
  }
  else if (reinterpret_cast<GpVertexPaint **>(r_paint) == &ts->gp_vertexpaint) {
    GpVertexPaint *data = MEM_new<GpVertexPaint>(__func__);
    paint = &data->paint;
    paint_init_data(*paint);
  }
  else if (reinterpret_cast<GpSculptPaint **>(r_paint) == &ts->gp_sculptpaint) {
    GpSculptPaint *data = MEM_new<GpSculptPaint>(__func__);
    paint = &data->paint;
    paint_init_data(*paint);
  }
  else if (reinterpret_cast<GpWeightPaint **>(r_paint) == &ts->gp_weightpaint) {
    GpWeightPaint *data = MEM_new<GpWeightPaint>(__func__);
    paint = &data->paint;
    paint_init_data(*paint);
  }
  else if (reinterpret_cast<CurvesSculpt **>(r_paint) == &ts->curves_sculpt) {
    CurvesSculpt *data = MEM_new<CurvesSculpt>(__func__);
    paint = &data->paint;
    paint_init_data(*paint);
  }
  else if (*r_paint == &ts->imapaint.paint) {
    paint = &ts->imapaint.paint;
    paint_init_data(*paint);
  }

  paint->flags |= PAINT_SHOW_BRUSH;

  *r_paint = paint;

  paint_runtime_init(ts, paint);

  return false;
}

void BKE_paint_brushes_ensure(Main *bmain, Scene *scene, Paint *paint)
{
  if (paint->brush_asset_reference) {
    paint_brush_update_from_asset_reference(bmain, scene, paint);
  }

  if (!paint->brush) {
    BKE_paint_brush_set_default(bmain, scene, paint);
  }

  /* Apply a scene preset only when the brush has no live PBR state yet. #BKE_paint_brushes_ensure
   * is an init path (mode enter, paint_init); re-applying here would overwrite channel edits that
   * have not been snapshotted. Brush switches go through #BKE_paint_brush_set_synced, which
   * snapshots then applies. Asset restore already applies in
   * #paint_brush_update_from_asset_reference. */
  if (scene != nullptr && paint->brush != nullptr && paint->brush->material_paint == nullptr) {
    BKE_paint_material_brush_preset_apply(*scene, *paint->brush);
  }
}

void BKE_paint_mesh_automasking_settings_ensure(Paint &paint)
{
  if (!paint.mesh_automasking_settings) {
    paint.mesh_automasking_settings = MEM_new<MeshAutomaskingSettings>(__func__);
    paint.mesh_automasking_settings->cavity_curve = BKE_sculpt_default_cavity_curve();
    paint.mesh_automasking_settings->cavity_curve_op = BKE_sculpt_default_cavity_curve();
  }
}

void BKE_paint_init(Main *bmain, Scene *sce, PaintMode mode, const bool ensure_brushes)
{
  BKE_paint_ensure_from_paintmode(sce, mode);
  Paint *paint = BKE_paint_get_active_from_paintmode(sce, mode);

  if (ensure_brushes) {
    BKE_paint_brushes_ensure(bmain, sce, paint);
  }

  if (!paint->cavity_curve) {
    BKE_paint_cavity_curve_preset(paint, CURVE_PRESET_LINE);
  }

  if (mode == PaintMode::Sculpt) {
    BKE_paint_mesh_automasking_settings_ensure(*paint);
  }
}

void BKE_paint_tool_brush_bindings_clear(Paint &paint)
{
  MEM_delete(paint.tool_brush_bindings.main_brush_asset_reference);
  paint.tool_brush_bindings.main_brush_asset_reference = nullptr;

  /* Pop the head each time: it keeps the list head/last pointers valid while the payload is freed,
   * so the list can be reused right after the clear (a restore rebuilds it). */
  while (void *link = BLI_pophead(&paint.tool_brush_bindings.active_brush_per_brush_type)) {
    NamedBrushAssetReference *brush_ref = static_cast<NamedBrushAssetReference *>(link);
    MEM_delete(brush_ref->name);
    MEM_delete(brush_ref->brush_asset_reference);
    MEM_delete(brush_ref);
  }
}

void BKE_paint_free(Paint *paint)
{
  BKE_curvemapping_free(paint->cavity_curve);
  MEM_delete(paint->brush_asset_reference);
  BKE_paint_tool_brush_bindings_clear(*paint);

  BKE_curvemapping_free(paint->unified_paint_settings.curve_rand_hue);
  BKE_curvemapping_free(paint->unified_paint_settings.curve_rand_saturation);
  BKE_curvemapping_free(paint->unified_paint_settings.curve_rand_value);

  if (paint->mesh_automasking_settings) {
    BKE_curvemapping_free(paint->mesh_automasking_settings->cavity_curve);
    BKE_curvemapping_free(paint->mesh_automasking_settings->cavity_curve_op);
    MEM_delete(paint->mesh_automasking_settings);
  }

  MEM_SAFE_DELETE(paint->runtime);
}

void BKE_paint_copy(const Paint *src, Paint *dst, const int flag)
{
  dst->brush = src->brush;
  dst->cavity_curve = BKE_curvemapping_copy(src->cavity_curve);

  if (src->brush_asset_reference) {
    dst->brush_asset_reference = MEM_new<AssetWeakReference>(__func__,
                                                             *src->brush_asset_reference);
  }
  if (src->tool_brush_bindings.main_brush_asset_reference) {
    dst->tool_brush_bindings.main_brush_asset_reference = MEM_new<AssetWeakReference>(
        __func__, *src->tool_brush_bindings.main_brush_asset_reference);
  }
  BLI_duplicatelist(&dst->tool_brush_bindings.active_brush_per_brush_type,
                    &src->tool_brush_bindings.active_brush_per_brush_type);
  for (NamedBrushAssetReference &brush_ref : dst->tool_brush_bindings.active_brush_per_brush_type)
  {
    brush_ref.name = BLI_strdup(brush_ref.name);
    brush_ref.brush_asset_reference = MEM_new<AssetWeakReference>(
        __func__, *brush_ref.brush_asset_reference);
  }

  dst->unified_paint_settings.curve_rand_hue = BKE_curvemapping_copy(
      src->unified_paint_settings.curve_rand_hue);
  dst->unified_paint_settings.curve_rand_saturation = BKE_curvemapping_copy(
      src->unified_paint_settings.curve_rand_saturation);
  dst->unified_paint_settings.curve_rand_value = BKE_curvemapping_copy(
      src->unified_paint_settings.curve_rand_value);

  if ((flag & LIB_ID_CREATE_NO_USER_REFCOUNT) == 0) {
    id_us_plus(id_cast<ID *>(dst->palette));
  }

  if (src->mesh_automasking_settings) {
    dst->mesh_automasking_settings = MEM_new<MeshAutomaskingSettings>(
        __func__, dna::shallow_copy(*src->mesh_automasking_settings));
    dst->mesh_automasking_settings->cavity_curve = BKE_curvemapping_copy(
        src->mesh_automasking_settings->cavity_curve);
    dst->mesh_automasking_settings->cavity_curve_op = BKE_curvemapping_copy(
        src->mesh_automasking_settings->cavity_curve_op);
  }

  dst->runtime = MEM_new<bke::PaintRuntime>(__func__);
  if (src->runtime) {
    dst->runtime->paint_mode = src->runtime->paint_mode;
    dst->runtime->ob_mode = src->runtime->ob_mode;
    dst->runtime->initialized = true;
  }
}

void BKE_paint_settings_foreach_mode(ToolSettings *ts, FunctionRef<void(Paint *paint)> fn)
{
  if (ts->vpaint) {
    fn(reinterpret_cast<Paint *>(ts->vpaint));
  }
  if (ts->wpaint) {
    fn(reinterpret_cast<Paint *>(ts->wpaint));
  }
  if (ts->sculpt) {
    fn(reinterpret_cast<Paint *>(ts->sculpt));
  }
  if (ts->gp_paint) {
    fn(reinterpret_cast<Paint *>(ts->gp_paint));
  }
  if (ts->gp_vertexpaint) {
    fn(reinterpret_cast<Paint *>(ts->gp_vertexpaint));
  }
  if (ts->gp_sculptpaint) {
    fn(reinterpret_cast<Paint *>(ts->gp_sculptpaint));
  }
  if (ts->gp_weightpaint) {
    fn(reinterpret_cast<Paint *>(ts->gp_weightpaint));
  }
  if (ts->curves_sculpt) {
    fn(reinterpret_cast<Paint *>(ts->curves_sculpt));
  }
  fn(reinterpret_cast<Paint *>(&ts->imapaint));
}

void BKE_paint_stroke_get_average(const Paint *paint, const Object *ob, float stroke[3])
{
  const bke::PaintRuntime &paint_runtime = *paint->runtime;
  if (paint_runtime.last_stroke_valid && paint_runtime.average_stroke_counter > 0) {
    float fac = 1.0f / paint_runtime.average_stroke_counter;
    mul_v3_v3fl(stroke, paint_runtime.average_stroke_accum, fac);
  }
  else {
    copy_v3_v3(stroke, ob->object_to_world().location());
  }
}

/** The shared core of #BKE_paint_randomize_color and #BKE_paint_stroke_color_jitter_factors_get:
 * the per-dab Randomize Color transform as (additive hue offset, saturation scale, value scale).
 * The transform is independent of the color it applies to, so one evaluation describes every
 * color a dab paints. */
static float3 paint_color_jitter_factors_get(const BrushColorJitterSettings &color_jitter,
                                             const float3 &initial_hsv_jitter,
                                             const float distance,
                                             const float pressure)
{
  constexpr float noise_scale = 1 / 20.0f;

  const float random_hue = (color_jitter.flag & BRUSH_COLOR_JITTER_USE_HUE_AT_STROKE) ?
                               initial_hsv_jitter[0] :
                               noise::perlin(
                                   float2(distance * noise_scale, initial_hsv_jitter[0] * 100));

  const float random_sat = (color_jitter.flag & BRUSH_COLOR_JITTER_USE_SAT_AT_STROKE) ?
                               initial_hsv_jitter[1] :
                               noise::perlin(
                                   float2(distance * noise_scale, initial_hsv_jitter[1] * 100));

  const float random_val = (color_jitter.flag & BRUSH_COLOR_JITTER_USE_VAL_AT_STROKE) ?
                               initial_hsv_jitter[2] :
                               noise::perlin(
                                   float2(distance * noise_scale, initial_hsv_jitter[2] * 100));

  float hue_jitter_scale = color_jitter.hue;
  if (color_jitter.flag & BRUSH_COLOR_JITTER_USE_HUE_RAND_PRESS) {
    hue_jitter_scale *= BKE_curvemapping_evaluateF(color_jitter.curve_hue_jitter, 0, pressure);
  }
  float sat_jitter_scale = color_jitter.saturation;
  if (color_jitter.flag & BRUSH_COLOR_JITTER_USE_SAT_RAND_PRESS) {
    sat_jitter_scale *= BKE_curvemapping_evaluateF(color_jitter.curve_sat_jitter, 0, pressure);
  }
  float val_jitter_scale = color_jitter.value;
  if (color_jitter.flag & BRUSH_COLOR_JITTER_USE_VAL_RAND_PRESS) {
    val_jitter_scale *= BKE_curvemapping_evaluateF(color_jitter.curve_val_jitter, 0, pressure);
  }

  return float3(math::interpolate(0.5f, random_hue, hue_jitter_scale) - 0.5f,
                math::interpolate(1.0f, random_sat * 2.0f, sat_jitter_scale),
                math::interpolate(1.0f, random_val * 2.0f, val_jitter_scale));
}

float3 BKE_paint_randomize_color(const BrushColorJitterSettings &color_jitter,
                                 const float3 &initial_hsv_jitter,
                                 const float distance,
                                 const float pressure,
                                 const float3 &color)
{
  const float3 jitter = paint_color_jitter_factors_get(
      color_jitter, initial_hsv_jitter, distance, pressure);

  float3 hsv;
  rgb_to_hsv_v(color, hsv);

  hsv[0] += jitter[0];
  /* Wrap hue. */
  if (hsv[0] > 1.0f) {
    hsv[0] -= 1.0f;
  }
  else if (hsv[0] < 0.0f) {
    hsv[0] += 1.0f;
  }

  hsv[1] *= jitter[1];
  hsv[2] *= jitter[2];

  float3 random_color;
  hsv_to_rgb_v(hsv, random_color);
  return random_color;
}

float3 BKE_paint_stroke_color_jitter_factors_get(const Paint &paint,
                                                 const Brush &brush,
                                                 const bool invert,
                                                 const std::optional<float3> &initial_hsv_jitter,
                                                 const float stroke_distance,
                                                 const float pressure)
{
  /* The identity transform: no hue offset, neutral saturation and value scales. */
  constexpr float3 identity_jitter(0.0f, 1.0f, 1.0f);
  if (invert || !initial_hsv_jitter.has_value()) {
    return identity_jitter;
  }
  const std::optional<BrushColorJitterSettings> color_jitter = BKE_brush_color_jitter_get_settings(
      &paint, &brush);
  if (!color_jitter) {
    return identity_jitter;
  }
  return paint_color_jitter_factors_get(
      *color_jitter, *initial_hsv_jitter, stroke_distance, pressure);
}

float3 BKE_paint_stroke_color_jitter_apply_color(const float3 &jitter_factors, const float3 &color)
{
  if (jitter_factors[0] == 0.0f && jitter_factors[1] == 1.0f && jitter_factors[2] == 1.0f) {
    return color;
  }

  float3 hsv;
  rgb_to_hsv_v(color, hsv);

  hsv[0] += jitter_factors[0];
  /* Wrap hue. */
  if (hsv[0] > 1.0f) {
    hsv[0] -= 1.0f;
  }
  else if (hsv[0] < 0.0f) {
    hsv[0] += 1.0f;
  }

  hsv[1] *= jitter_factors[1];
  hsv[2] *= jitter_factors[2];

  float3 jittered_color;
  hsv_to_rgb_v(hsv, jittered_color);
  return jittered_color;
}

void BKE_paint_stroke_color_jitter_apply(const float3 &jitter_factors, MutableSpan<float3> colors)
{
  for (const int i : colors.index_range()) {
    colors[i] = BKE_paint_stroke_color_jitter_apply_color(jitter_factors, colors[i]);
  }
}

float3 BKE_paint_stroke_color_jitter(const Paint &paint,
                                     const Brush &brush,
                                     const bool invert,
                                     const std::optional<float3> &initial_hsv_jitter,
                                     const float stroke_distance,
                                     const float pressure,
                                     const float3 &color)
{
  const float3 jitter_factors = BKE_paint_stroke_color_jitter_factors_get(
      paint, brush, invert, initial_hsv_jitter, stroke_distance, pressure);
  return BKE_paint_stroke_color_jitter_apply_color(jitter_factors, color);
}

void BKE_paint_blend_write(BlendWriter *writer, Paint *paint)
{
  if (paint->cavity_curve) {
    BKE_curvemapping_blend_write(writer, paint->cavity_curve);
  }
  if (paint->brush_asset_reference) {
    BKE_asset_weak_reference_write(writer, paint->brush_asset_reference);
  }

  {
    /* Write tool system bindings. */
    ToolSystemBrushBindings &tool_brush_bindings = paint->tool_brush_bindings;

    if (tool_brush_bindings.main_brush_asset_reference) {
      BKE_asset_weak_reference_write(writer, tool_brush_bindings.main_brush_asset_reference);
    }
    writer->write_struct_list(&tool_brush_bindings.active_brush_per_brush_type);
    for (NamedBrushAssetReference &brush_ref : tool_brush_bindings.active_brush_per_brush_type) {
      writer->write_string(brush_ref.name);
      if (brush_ref.brush_asset_reference) {
        BKE_asset_weak_reference_write(writer, brush_ref.brush_asset_reference);
      }
    }
  }

  if (paint->unified_paint_settings.curve_rand_hue) {
    BKE_curvemapping_blend_write(writer, paint->unified_paint_settings.curve_rand_hue);
  }

  if (paint->unified_paint_settings.curve_rand_saturation) {
    BKE_curvemapping_blend_write(writer, paint->unified_paint_settings.curve_rand_saturation);
  }

  if (paint->unified_paint_settings.curve_rand_value) {
    BKE_curvemapping_blend_write(writer, paint->unified_paint_settings.curve_rand_value);
  }

  if (paint->mesh_automasking_settings) {
    writer->write_struct(paint->mesh_automasking_settings);
    MeshAutomaskingSettings &automasking_settings = *paint->mesh_automasking_settings;
    if (automasking_settings.cavity_curve) {
      BKE_curvemapping_blend_write(writer, automasking_settings.cavity_curve);
    }

    if (automasking_settings.cavity_curve_op) {
      BKE_curvemapping_blend_write(writer, automasking_settings.cavity_curve_op);
    }
  }
}

void BKE_paint_blend_read_data(BlendDataReader *reader, const Scene *scene, Paint *paint)
{
  BLO_read_struct(reader, CurveMapping, &paint->cavity_curve);
  if (paint->cavity_curve) {
    BKE_curvemapping_blend_read(reader, paint->cavity_curve);
  }
  else {
    BKE_paint_cavity_curve_preset(paint, CURVE_PRESET_LINE);
  }

  BLO_read_struct(reader, AssetWeakReference, &paint->brush_asset_reference);
  if (paint->brush_asset_reference) {
    BKE_asset_weak_reference_read(reader, paint->brush_asset_reference);
  }

  {
    /* Read tool system bindings. */
    ToolSystemBrushBindings &tool_brush_bindings = paint->tool_brush_bindings;

    BLO_read_struct(reader, AssetWeakReference, &tool_brush_bindings.main_brush_asset_reference);
    if (tool_brush_bindings.main_brush_asset_reference) {
      BKE_asset_weak_reference_read(reader, tool_brush_bindings.main_brush_asset_reference);
    }

    BLO_read_struct_list(
        reader, NamedBrushAssetReference, &tool_brush_bindings.active_brush_per_brush_type);
    for (NamedBrushAssetReference &brush_ref : tool_brush_bindings.active_brush_per_brush_type) {
      BLO_read_string(reader, &brush_ref.name);

      BLO_read_struct(reader, AssetWeakReference, &brush_ref.brush_asset_reference);
      if (brush_ref.brush_asset_reference) {
        BKE_asset_weak_reference_read(reader, brush_ref.brush_asset_reference);
      }
    }
  }
  UnifiedPaintSettings *ups = &paint->unified_paint_settings;
  BLO_read_struct(reader, CurveMapping, &ups->curve_rand_hue);
  if (ups->curve_rand_hue) {
    BKE_curvemapping_blend_read(reader, ups->curve_rand_hue);
    BKE_curvemapping_init(ups->curve_rand_hue);
  }

  BLO_read_struct(reader, CurveMapping, &ups->curve_rand_saturation);
  if (ups->curve_rand_saturation) {
    BKE_curvemapping_blend_read(reader, ups->curve_rand_saturation);
    BKE_curvemapping_init(ups->curve_rand_saturation);
  }

  BLO_read_struct(reader, CurveMapping, &ups->curve_rand_value);
  if (ups->curve_rand_value) {
    BKE_curvemapping_blend_read(reader, ups->curve_rand_value);
    BKE_curvemapping_init(ups->curve_rand_value);
  }

  BLO_read_struct(reader, MeshAutomaskingSettings, &paint->mesh_automasking_settings);
  if (paint->mesh_automasking_settings) {
    MeshAutomaskingSettings &automasking_settings = *paint->mesh_automasking_settings;

    BLO_read_struct(reader, CurveMapping, &automasking_settings.cavity_curve);
    if (automasking_settings.cavity_curve) {
      BKE_curvemapping_blend_read(reader, automasking_settings.cavity_curve);
      BKE_curvemapping_init(automasking_settings.cavity_curve);
    }

    BLO_read_struct(reader, CurveMapping, &automasking_settings.cavity_curve_op);
    if (automasking_settings.cavity_curve_op) {
      BKE_curvemapping_blend_read(reader, automasking_settings.cavity_curve_op);
      BKE_curvemapping_init(automasking_settings.cavity_curve_op);
    }
  }

  paint->runtime = MEM_new<bke::PaintRuntime>(__func__);

  paint_runtime_init(scene->toolsettings, paint);
}

bool paint_is_grid_face_hidden(const BoundedBitSpan grid_hidden,
                               const int gridsize,
                               const int x,
                               const int y)
{
  return grid_hidden[CCG_grid_xy_to_index(gridsize, x, y)] ||
         grid_hidden[CCG_grid_xy_to_index(gridsize, x + 1, y)] ||
         grid_hidden[CCG_grid_xy_to_index(gridsize, x + 1, y + 1)] ||
         grid_hidden[CCG_grid_xy_to_index(gridsize, x, y + 1)];
}

bool paint_is_bmesh_face_hidden(const BMFace *f)
{
  BMLoop *l_iter;
  BMLoop *l_first;

  l_iter = l_first = BM_FACE_FIRST_LOOP(f);
  do {
    if (BM_elem_flag_test(l_iter->v, BM_ELEM_HIDDEN)) {
      return true;
    }
  } while ((l_iter = l_iter->next) != l_first);

  return false;
}

namespace bke::paint {
bool supports_scene_size(const PaintMode paint_mode)
{
  switch (paint_mode) {
    case PaintMode::Sculpt:
      return true;
    case PaintMode::Vertex:
    case PaintMode::Weight:
    case PaintMode::Texture3D:
      return false;
    case PaintMode::GPencil:
    case PaintMode::VertexGPencil:
    case PaintMode::SculptGPencil:
    case PaintMode::WeightGPencil:
      return true;
    case PaintMode::SculptCurves:
      return false;
    case PaintMode::Texture2D:
      return false;
    case PaintMode::Invalid:
      BLI_assert_unreachable();
      return false;
  }
  BLI_assert_unreachable();
  return false;
}
bool supports_symmetry_tiling(const PaintMode paint_mode)
{
  switch (paint_mode) {
    case PaintMode::Sculpt:
      return true;
    case PaintMode::Vertex:
    case PaintMode::Weight:
    case PaintMode::Texture3D:
      return false;
    case PaintMode::GPencil:
    case PaintMode::VertexGPencil:
    case PaintMode::SculptGPencil:
    case PaintMode::WeightGPencil:
      return false;
    case PaintMode::SculptCurves:
      return false;
    case PaintMode::Texture2D:
      return false;
    case PaintMode::Invalid:
      BLI_assert_unreachable();
      return false;
  }
  BLI_assert_unreachable();
  return false;
}
}  // namespace bke::paint

float paint_grid_paint_mask(const GridPaintMask *gpm, uint level, uint x, uint y)
{
  int factor = CCG_grid_factor(level, gpm->level);
  int gridsize = CCG_grid_size(gpm->level);

  return gpm->data[(y * factor) * gridsize + (x * factor)];
}

/* Threshold to move before updating the brush rotation, reduces jitter. */
static float paint_rake_rotation_spacing(const Paint & /*ups*/, const Brush &brush)
{
  return brush.sculpt_brush_type == SCULPT_BRUSH_TYPE_CLAY_STRIPS ? 1.0f : 20.0f;
}

void paint_update_brush_rake_rotation(Paint &paint, const Brush &brush, float rotation)
{
  bke::PaintRuntime &paint_runtime = *paint.runtime;
  paint_runtime.brush_rotation = rotation;

  if (brush.mask_mtex.brush_angle_mode & MTEX_ANGLE_RAKE) {
    paint_runtime.brush_rotation_sec = rotation;
  }
  else {
    paint_runtime.brush_rotation_sec = 0.0f;
  }
}

static bool paint_rake_rotation_active(const MTex &mtex)
{
  return mtex.tex && mtex.brush_angle_mode & MTEX_ANGLE_RAKE;
}

static bool paint_rake_rotation_active(const Brush &brush, PaintMode paint_mode)
{
  return paint_rake_rotation_active(brush.mtex) || paint_rake_rotation_active(brush.mask_mtex) ||
         BKE_brush_has_cube_tip(&brush, paint_mode);
}

bool paint_calculate_rake_rotation(Paint &paint,
                                   const Brush &brush,
                                   const float mouse_pos[2],
                                   const PaintMode paint_mode,
                                   bool stroke_has_started)
{
  bke::PaintRuntime &paint_runtime = *paint.runtime;

  bool ok = false;
  if (paint_rake_rotation_active(brush, paint_mode)) {
    float r = paint_rake_rotation_spacing(paint, brush);
    float rotation;

    /* Use a smaller limit if the stroke hasn't started to prevent excessive pre-roll. */
    if (!stroke_has_started) {
      r = min_ff(r, 4.0f);
    }

    float dpos[2];
    sub_v2_v2v2(dpos, mouse_pos, paint_runtime.last_rake);

    /* Limit how often we update the angle to prevent jitter. */
    if (len_squared_v2(dpos) >= r * r) {
      rotation = atan2f(dpos[1], dpos[0]) + float(0.5f * M_PI);

      copy_v2_v2(paint_runtime.last_rake, mouse_pos);

      paint_runtime.last_rake_angle = rotation;

      paint_update_brush_rake_rotation(paint, brush, rotation);
      ok = true;
    }
    /* Make sure we reset here to the last rotation to avoid accumulating
     * values in case a random rotation is also added. */
    else {
      paint_update_brush_rake_rotation(paint, brush, paint_runtime.last_rake_angle);
      ok = false;
    }
  }
  else {
    paint_runtime.brush_rotation = paint_runtime.brush_rotation_sec = 0.0f;
    ok = true;
  }
  return ok;
}

void BKE_sculptsession_free_deformMats(SculptSession *ss)
{
  ss->deform_cos = {};
  ss->deform_imats = {};
  ss->vert_normals_deform = {};
  ss->face_normals_deform = {};
}

/**
 * Write out the sculpt dynamic-topology #BMesh to the #Mesh.
 */
static void sculptsession_bm_to_me_update_data_only(Object *ob)
{
  SculptSession &ss = *ob->runtime->sculpt_session;

  if (ss.bm) {
    if (ob->data) {
      BMeshToMeshParams params{};
      params.calc_object_remap = false;
      BM_mesh_bm_to_me(nullptr, ss.bm, id_cast<Mesh *>(ob->data), &params);
    }
  }
}

void BKE_sculptsession_bm_to_me(Object *ob)
{
  if (ob && ob->runtime->sculpt_session) {
    sculptsession_bm_to_me_update_data_only(ob);

    /* Ensure the objects evaluated mesh doesn't hold onto arrays
     * now realloc'd in the mesh #34473. */
    DEG_id_tag_update(&ob->id, ID_RECALC_GEOMETRY);
  }
}

void BKE_sculptsession_free_pbvh(Object &object)
{
  SculptSession *ss = object.runtime->sculpt_session;
  if (!ss) {
    return;
  }

  ss->pbvh.reset();
  ss->edge_to_face_offsets = {};
  ss->edge_to_face_indices = {};
  ss->edge_to_face_map = {};
  ss->vert_to_edge_offsets = {};
  ss->vert_to_edge_indices = {};
  ss->vert_to_edge_map = {};

  ss->preview_verts = {};

  ss->boundary_info_cache.reset();
  ss->fake_neighbors.fake_neighbor_index = {};
  ss->topology_island_cache.reset();

  ss->clear_active_elements(false);
}

void BKE_sculptsession_bm_to_me_for_render(Object *object)
{
  if (object && object->runtime->sculpt_session) {
    if (object->runtime->sculpt_session->bm) {
      /* Ensure no points to old arrays are stored in DM
       *
       * Apparently, we could not use DEG_id_tag_update
       * here because this will lead to the while object
       * surface to disappear, so we'll release DM in place.
       */
      BKE_object_free_derived_caches(object);

      sculptsession_bm_to_me_update_data_only(object);

      /* In contrast with sculptsession_bm_to_me no need in
       * DAG tag update here - derived mesh was freed and
       * old pointers are nowhere stored.
       */
    }
  }
}

void BKE_sculptsession_free(Object *ob)
{
  if (ob && ob->runtime->sculpt_session) {
    SculptSession *ss = ob->runtime->sculpt_session;

    /* Curve Patch is an editor type this file only forward-declares, so the destructor cannot
     * free it. The editor registers #SculptSession::free_curve_patch_session on publish. Run it
     * before the PBVH goes away: discard restores uncommitted writes through the live mesh/PBVH.
     * No-op when mode-exit already discarded (pointer null). */
    if (ss->curve_patch_session && ss->free_curve_patch_session) {
      ss->free_curve_patch_session(*ob);
    }

    /* Same editor-owned teardown for a live Vector shape session: restore the preview (the tile
     * backups) and free it before the PBVH goes away. No-op when already committed/cancelled. */
    if (ss->paint_shape_session && ss->free_paint_shape_session) {
      ss->free_paint_shape_session(*ob);
    }

    if (ss->bm) {
      BKE_sculptsession_bm_to_me(ob);
      BM_mesh_free(ss->bm);
    }

    BKE_sculptsession_free_pbvh(*ob);

    MEM_delete(ss);

    ob->runtime->sculpt_session = nullptr;
  }
}

SculptSession::SculptSession() = default;

SculptSession::~SculptSession()
{
  if (this->bm_log) {
    BM_log_free(this->bm_log);
  }

  if (this->tex_pool_) {
    BKE_image_pool_free(this->tex_pool_);
  }
}

ImagePool &SculptSession::tex_pool_ensure()
{
  if (this->tex_pool_ == nullptr) {
    this->tex_pool_ = BKE_image_pool_new();
  }
  return *this->tex_pool_;
}

ImagePool *SculptSession::tex_pool() const
{
  return this->tex_pool_;
}

void SculptSession::tex_pool_invalidate()
{
  if (this->tex_pool_ != nullptr) {
    BKE_image_pool_free(this->tex_pool_);
    this->tex_pool_ = nullptr;
  }
}

ActiveVert SculptSession::active_vert() const
{
  return active_vert_;
}

ActiveVert SculptSession::last_active_vert() const
{
  return last_active_vert_;
}

int SculptSession::active_vert_index() const
{
  if (std::holds_alternative<int>(active_vert_)) {
    return std::get<int>(active_vert_);
  }
  if (std::holds_alternative<BMVert *>(active_vert_)) {
    BMVert *bm_vert = std::get<BMVert *>(active_vert_);
    return BM_elem_index_get(bm_vert);
  }

  return -1;
}

int SculptSession::last_active_vert_index() const
{
  if (std::holds_alternative<int>(last_active_vert_)) {
    return std::get<int>(last_active_vert_);
  }
  if (std::holds_alternative<BMVert *>(last_active_vert_)) {
    BMVert *bm_vert = std::get<BMVert *>(last_active_vert_);
    return BM_elem_index_get(bm_vert);
  }

  return -1;
}

float3 SculptSession::active_vert_position(const Depsgraph &depsgraph, const Object &object) const
{
  if (std::holds_alternative<int>(active_vert_)) {
    if (this->subdiv_ccg) {
      return this->subdiv_ccg->positions[std::get<int>(active_vert_)];
    }
    const Span<float3> positions = bke::pbvh::vert_positions_eval(depsgraph, object);
    return positions[std::get<int>(active_vert_)];
  }
  if (std::holds_alternative<BMVert *>(active_vert_)) {
    BMVert *bm_vert = std::get<BMVert *>(active_vert_);
    return bm_vert->co;
  }

  BLI_assert_unreachable();
  return float3(std::numeric_limits<float>::infinity());
}

void SculptSession::clear_active_elements(bool persist_last_active)
{
  if (persist_last_active) {
    if (!std::holds_alternative<std::monostate>(active_vert_)) {
      last_active_vert_ = active_vert_;
    }
  }
  else {
    last_active_vert_ = {};
  }
  active_vert_ = {};
  active_grid_index.reset();
  active_face_index.reset();
}

void SculptSession::set_active_vert(const ActiveVert vert)
{
  active_vert_ = vert;
}

std::optional<PersistentMultiresData> SculptSession::persistent_multires_data()
{
  BLI_assert(subdiv_ccg);
  if (persistent.grids_num == -1 || persistent.grid_size == -1) {
    return std::nullopt;
  }

  if (this->subdiv_ccg->grids_num != persistent.grids_num ||
      this->subdiv_ccg->grid_size != persistent.grid_size)
  {
    return std::nullopt;
  }

  return PersistentMultiresData{persistent.sculpt_persistent_co,
                                persistent.sculpt_persistent_no,
                                persistent.sculpt_persistent_disp};
}

std::optional<LayerUniformBaseData> SculptSession::layer_uniform_base_data(const int elements_num)
{
  if (layer_uniform_base.elements_num != elements_num) {
    return std::nullopt;
  }

  return LayerUniformBaseData{
      layer_uniform_base.positions, layer_uniform_base.normals, layer_uniform_base.displacement};
}

static MultiresModifierData *sculpt_multires_modifier_get(const Scene *scene,
                                                          Object *ob,
                                                          const bool auto_create_mdisps)
{
  Mesh &mesh = *id_cast<Mesh *>(ob->data);

  if (ob->runtime->sculpt_session && ob->runtime->sculpt_session->bm) {
    /* Can't combine multires and dynamic topology. */
    return nullptr;
  }

  bool need_mdisps = false;

  if (!CustomData_get_layer(&mesh.corner_data, CD_MDISPS)) {
    if (!auto_create_mdisps) {
      /* Multires can't work without displacement layer. */
      return nullptr;
    }
    need_mdisps = true;
  }

  /* Weight paint operates on original vertices, and needs to treat multires as regular modifier
   * to make it so that pbvh::Tree vertices are at the multires surface. */
  if ((ob->mode & OB_MODE_SCULPT) == 0) {
    return nullptr;
  }

  VirtualModifierData virtual_modifier_data;
  for (ModifierData *md = BKE_modifiers_get_virtual_modifierlist(ob, &virtual_modifier_data); md;
       md = md->next)
  {
    if (md->type == eModifierType_Multires) {
      MultiresModifierData *mmd = reinterpret_cast<MultiresModifierData *>(md);

      if (!BKE_modifier_is_enabled(scene, md, eModifierMode_Realtime)) {
        continue;
      }

      if (mmd->sculptlvl > 0 && !(mmd->flags & eMultiresModifierFlag_UseSculptBaseMesh)) {
        if (need_mdisps) {
          CustomData_add_layer(&mesh.corner_data, CD_MDISPS, CD_SET_DEFAULT, mesh.corners_num);
        }

        return mmd;
      }

      return nullptr;
    }
  }

  return nullptr;
}

MultiresModifierData *BKE_sculpt_multires_active(const Scene *scene, Object *ob)
{
  return sculpt_multires_modifier_get(scene, ob, false);
}

int BKE_sculpt_get_grid_num_verts(const Object &object)
{
  const SculptSession &ss = *object.runtime->sculpt_session;
  BLI_assert(bke::object::pbvh_get(object)->type() == bke::pbvh::Type::Grids);
  const CCGKey key = BKE_subdiv_ccg_key_top_level(*ss.subdiv_ccg);
  return ss.subdiv_ccg->grids_num * key.grid_area;
}

int BKE_sculpt_get_grid_num_faces(const Object &object)
{
  const SculptSession &ss = *object.runtime->sculpt_session;
  BLI_assert(bke::object::pbvh_get(object)->type() == bke::pbvh::Type::Grids);
  const CCGKey key = BKE_subdiv_ccg_key_top_level(*ss.subdiv_ccg);
  return ss.subdiv_ccg->grids_num * square_i(key.grid_size - 1);
}

/* Checks if there are any supported deformation modifiers active */
/* Whether any enabled modifier other than the (editable) shape key would make the drawn surface
 * differ from the sculpt PBVH — a real deforming modifier, or any modifier when not restricted to
 * only-deform. Shape keys are excluded because sculpt edits them directly. */
static bool sculpt_non_shapekey_modifiers_active(const Scene *scene, const Sculpt *sd, Object *ob)
{
  VirtualModifierData virtual_modifier_data;
  for (ModifierData *md = BKE_modifiers_get_virtual_modifierlist(ob, &virtual_modifier_data); md;
       md = md->next)
  {
    const ModifierTypeInfo *mti = BKE_modifier_get_info(md->type);
    if (!BKE_modifier_is_enabled(scene, md, eModifierMode_Realtime)) {
      continue;
    }
    if (md->type == eModifierType_Multires && (ob->mode & OB_MODE_SCULPT)) {
      MultiresModifierData *mmd = reinterpret_cast<MultiresModifierData *>(md);
      if (!(mmd->flags & eMultiresModifierFlag_UseSculptBaseMesh)) {
        continue;
      }
    }
    /* Exception for shape keys because we can edit those. */
    if (md->type == eModifierType_ShapeKey) {
      continue;
    }

    if (mti->type == ModifierTypeType::OnlyDeform) {
      return true;
    }
    if (sd == nullptr || (sd->flags & SCULPT_ONLY_DEFORM) == 0) {
      return true;
    }
  }

  return false;
}

static bool sculpt_modifiers_active(const Scene *scene, const Sculpt *sd, Object *ob)
{
  const Mesh &mesh = *id_cast<Mesh *>(ob->data);

  if (ob->runtime->sculpt_session->bm || BKE_sculpt_multires_active(scene, ob)) {
    return false;
  }

  /* Non-locked shape keys could be handled in the same way as deformed mesh. */
  if ((ob->shapeflag & OB_SHAPE_LOCK) == 0 && mesh.key && ob->shapenr) {
    return true;
  }

  return sculpt_non_shapekey_modifiers_active(scene, sd, ob);
}

static void sculpt_update_object(Depsgraph *depsgraph,
                                 Object *ob,
                                 Object *ob_eval,
                                 bool is_paint_tool)
{
  using namespace blender::bke;
  Scene *scene = DEG_get_input_scene(depsgraph);
  Sculpt *sd = scene->toolsettings->sculpt;
  SculptSession &ss = *ob->runtime->sculpt_session;
  Mesh *mesh_orig = BKE_object_get_original_mesh(ob);
  /* Use the "unchecked" function, because this code also runs as part of the depsgraph node that
   * evaluates the object's geometry. So from perspective of the depsgraph, the mesh is not fully
   * evaluated yet. */
  Mesh *mesh_eval = BKE_object_get_evaluated_mesh_unchecked(ob_eval);
  MultiresModifierData *mmd = sculpt_multires_modifier_get(scene, ob, true);

  BLI_assert(mesh_eval != nullptr);

  /* This is for handling a newly opened file with no object visible,
   * causing `mesh_eval == nullptr`. */
  if (mesh_eval == nullptr) {
    return;
  }

  ss.deform_modifiers_active = sculpt_modifiers_active(scene, sd, ob);

  ss.shapekey_active = (mmd == nullptr && ss.bm == nullptr) ? BKE_keyblock_from_object(ob) :
                                                              nullptr;

  /* A shape-key session normally forces #deform_modifiers_active (see #sculpt_modifiers_active),
   * which routes drawing through the evaluated mesh. When the shape key is the *only* deformer the
   * PBVH's #deform_cos already hold the final surface, so it can be drawn directly and avoid a full
   * mesh re-evaluation on every redraw during a stroke. */
  ss.shapekey_pbvh_draw = ss.shapekey_active != nullptr &&
                          !sculpt_non_shapekey_modifiers_active(scene, sd, ob);

  ss.multires_modifier = mmd;

  ss.subdiv_ccg = mesh_eval->runtime->subdiv_ccg.get();

  pbvh::Tree &pbvh = object::pbvh_ensure(*depsgraph, *ob);

  if (ss.deform_modifiers_active) {
    /* Painting doesn't need crazyspace, use already evaluated mesh coordinates if possible. */
    bool used_me_eval = false;

    if (ob->mode & (OB_MODE_VERTEX_PAINT | OB_MODE_WEIGHT_PAINT)) {
      const Mesh *me_eval_deform = BKE_object_get_mesh_deform_eval(ob_eval);

      /* If the fully evaluated mesh has the same topology as the deform-only version, use it.
       * This matters because crazyspace evaluation is very restrictive and excludes even modifiers
       * that simply recompute vertex weights (which can even include Geometry Nodes). */
      if (me_eval_deform->faces_num == mesh_eval->faces_num &&
          me_eval_deform->corners_num == mesh_eval->corners_num &&
          me_eval_deform->verts_num == mesh_eval->verts_num)
      {
        BKE_sculptsession_free_deformMats(&ss);

        BLI_assert(me_eval_deform->verts_num == mesh_orig->verts_num);

        ss.deform_cos = mesh_eval->vert_positions();
        BKE_pbvh_vert_coords_apply(pbvh, ss.deform_cos);

        used_me_eval = true;
      }
    }

    /* We depend on the deform coordinates not being updated in the middle of a stroke. This array
     * eventually gets cleared inside BKE_sculpt_update_object_before_eval.
     * See #126713 for more information. */
    if (ss.deform_cos.is_empty() && !used_me_eval) {
      BKE_sculptsession_free_deformMats(&ss);

      BKE_crazyspace_build_sculpt(depsgraph, scene, ob, ss.deform_imats, ss.deform_cos);
      /* The crazy-space build reproduces only the shape-keyed/deformed base surface; it evaluates
       * the modifier stack and does not include the vertex sculpt layers. Compose them back on top
       * as an object-space overlay so the sculpt display matches the evaluated mesh (and object
       * mode). This applies to ANY deformer that fills #deform_cos here — a real deforming modifier
       * (Armature/Lattice/Curve) as well as a shape key. Gating it on a shape key dropped the layers
       * for objects deformed by a modifier without a shape key (most visibly the layer disappears
       * after toggling its visibility). #apply_vert_layers is a no-op when the mesh carries no
       * vertex-domain layers. The mutually exclusive shape-key branch below only runs when crazy
       * space leaves #deform_cos empty, so the layers are still composed exactly once. */
      bke::sculpt_layers::apply_vert_layers(bke::sculpt_layers::layers(*mesh_orig), ss.deform_cos);
      BKE_pbvh_vert_coords_apply(pbvh, ss.deform_cos);

      for (float3x3 &matrix : ss.deform_imats) {
        matrix = math::invert(matrix);
      }
    }
  }
  else {
    BKE_sculptsession_free_deformMats(&ss);
  }

  if (ss.shapekey_active != nullptr && ss.deform_cos.is_empty()) {
    ss.deform_cos = Span(static_cast<const float3 *>(ss.shapekey_active->data),
                         mesh_orig->verts_num);
    if (!ss.deform_cos.is_empty()) {
      /* Compose vertex-domain sculpt layers on top of the active shape key's positions so the
       * sculpt display shows the layer riding on the morphed form, matching the mesh-eval
       * composition object mode uses. No-op when the mesh carries no vertex-domain layers. */
      bke::sculpt_layers::apply_vert_layers(bke::sculpt_layers::layers(*mesh_orig), ss.deform_cos);
      BKE_pbvh_vert_coords_apply(pbvh, ss.deform_cos);
    }
  }

  if (is_paint_tool) {
    /* We should rebuild the PBVH_pixels when painting canvas changes.
     *
     * The relevant changes are stored/encoded in the paint canvas key.
     * These include the active uv map, and resolutions. */
    PaintModeSettings &paint_mode = scene->toolsettings->paint_mode;
    /* A Material canvas's key lists every channel map, and that list comes back empty from some
     * callers, so the key flipped and each flip re-encoded every pixel (~270 ms at 4096). Its
     * encodings are cached by #BKE_paint_pixels_layout_key_get, which already covers the maps'
     * sizes and seam margin, so only the UV map has to be keyed here. */
    std::string paint_canvas_key =
        (paint_mode.canvas_source == PAINT_CANVAS_SOURCE_MATERIAL) ?
            "UV_MAP:" + std::string(BKE_paint_canvas_uvmap_name_get(&paint_mode, ob).value_or("")) :
            BKE_paint_canvas_key_get(&paint_mode,
                                     ob,
                                     BKE_paint_brush(&sd->paint),
                                     sd->paint.visible_material_channels);
    if (!ss.last_paint_canvas_key || paint_canvas_key != ss.last_paint_canvas_key) {
      ss.last_paint_canvas_key = paint_canvas_key;
      BKE_pbvh_mark_rebuild_pixels(pbvh);
    }

    /* We could be more precise when we have access to the active tool. */
    const bool use_paint_slots = (ob->mode & OB_MODE_SCULPT) != 0;
    if (use_paint_slots) {
      BKE_texpaint_slots_refresh_object(scene, ob);
    }
  }

  /* This solves a crash when running a sculpt brush in background mode, because there is no redraw
   * after entering sculpt mode to make sure normals are allocated. Recalculating normals with
   * every brush step is too expensive currently. */
  bke::pbvh::update_normals(*depsgraph, *ob, pbvh);
}

void BKE_sculpt_update_object_before_eval(Object *ob_eval)
{
  /* Update before mesh evaluation in the dependency graph. */
  Object *ob_orig = DEG_get_original(ob_eval);
  SculptSession *ss = ob_orig->runtime->sculpt_session;
  if (!ss) {
    return;
  }

  bke::pbvh::Tree *pbvh = bke::object::pbvh_get(*ob_orig);

  if (!ss->cache && !ss->filter_cache && !ss->expand_cache) {
    /* Avoid performing the following normal update for Multires, as it causes race conditions
     * and other intermittent crashes with shared meshes.
     * See !125268 and #125157 for more information. */
    if (pbvh && pbvh->type() != bke::pbvh::Type::Grids) {
      /* pbvh::Tree nodes may contain dirty normal tags. To avoid losing that information when
       * the pbvh::Tree is deleted, make sure all tagged geometry normals are up to date.
       * See #122947 for more information. */
      bke::pbvh::update_normals_from_eval(*ob_eval, *pbvh);
    }
    /* We free pbvh on changes, except in the middle of drawing a stroke
     * since it can't deal with changing PVBH node organization, we hope
     * topology does not change in the meantime .. weak. */
    BKE_sculptsession_free_pbvh(*ob_orig);

    BKE_sculptsession_free_deformMats(ss);
  }
  else if (pbvh) {
    IndexMaskMemory memory;
    const IndexMask node_mask = bke::pbvh::all_leaf_nodes(*pbvh, memory);
    pbvh->tag_positions_changed(node_mask);
    BKE_pbvh_mark_rebuild_pixels(*pbvh);
  }
}

void BKE_sculpt_update_object_after_eval(Depsgraph *depsgraph, Object *ob_eval)
{
  /* Update after mesh evaluation in the dependency graph, to rebuild pbvh::Tree or
   * other data when modifiers change the mesh. */
  Object *ob_orig = DEG_get_original(ob_eval);

  sculpt_update_object(depsgraph, ob_orig, ob_eval, false);
}

void BKE_sculpt_color_layer_create_if_needed(Object *object)
{
  using namespace blender::bke;
  Mesh *orig_me = BKE_object_get_original_mesh(object);

  if (BKE_id_attributes_color_find(&orig_me->id, orig_me->active_color_attribute)) {
    return;
  }

  AttributeOwner owner = AttributeOwner::from_id(&orig_me->id);
  const std::string unique_name = BKE_attribute_calc_unique_name(owner, "Color");
  if (!orig_me->attributes_for_write().add(
          unique_name, AttrDomain::Point, AttrType::ColorFloat, AttributeInitDefaultValue()))
  {
    return;
  }

  BKE_id_attributes_active_color_set(&orig_me->id, unique_name);
  BKE_id_attributes_default_color_set(&orig_me->id, unique_name);
  DEG_id_tag_update(&orig_me->id, ID_RECALC_GEOMETRY_ALL_MODES);
  BKE_mesh_tessface_clear(orig_me);
}

void BKE_sculpt_update_object_for_edit(Depsgraph *depsgraph, Object *ob_orig, bool is_paint_tool)
{
  PRF_scope(ProfileCategory::Editor);
  BLI_assert(ob_orig == DEG_get_original(ob_orig));

  Object *ob_eval = DEG_get_evaluated(depsgraph, ob_orig);

  sculpt_update_object(depsgraph, ob_orig, ob_eval, is_paint_tool);
}

void BKE_sculpt_mask_layers_ensure(Depsgraph *depsgraph,
                                   Main *bmain,
                                   Object *ob,
                                   MultiresModifierData *mmd)
{
  using namespace blender::bke;
  Mesh *mesh = id_cast<Mesh *>(ob->data);
  const OffsetIndices faces = mesh->faces();
  const Span<int> corner_verts = mesh->corner_verts();
  MutableAttributeAccessor attributes = mesh->attributes_for_write();

  /* if multires is active, create a grid paint mask layer if there
   * isn't one already */
  if (mmd && !CustomData_has_layer(&mesh->corner_data, CD_GRID_PAINT_MASK)) {
    int level = max_ii(1, mmd->sculptlvl);
    int gridsize = CCG_grid_size(level);
    int gridarea = gridsize * gridsize;

    GridPaintMask *gmask = static_cast<GridPaintMask *>(CustomData_add_layer(
        &mesh->corner_data, CD_GRID_PAINT_MASK, CD_SET_DEFAULT, mesh->corners_num));

    for (int i = 0; i < mesh->corners_num; i++) {
      GridPaintMask *gpm = &gmask[i];

      gpm->level = level;
      gpm->data = MEM_new_array_zeroed<float>(gridarea, "GridPaintMask.data");
    }

    /* If vertices already have mask, copy into multires data. */
    if (const VArray<float> mask = *attributes.lookup<float>(".sculpt_mask", AttrDomain::Point)) {
      const VArraySpan<float> mask_span(mask);
      for (const int i : faces.index_range()) {
        const IndexRange face = faces[i];

        /* Mask center. */
        float avg = 0.0f;
        for (const int vert : corner_verts.slice(face)) {
          avg += mask_span[vert];
        }
        avg /= float(face.size());

        /* Fill in multires mask corner. */
        for (const int corner : face) {
          GridPaintMask *gpm = &gmask[corner];
          const int vert = corner_verts[corner];
          const int prev = corner_verts[mesh::face_corner_prev(face, corner)];
          const int next = corner_verts[mesh::face_corner_next(face, corner)];

          gpm->data[0] = avg;
          gpm->data[1] = (mask_span[vert] + mask_span[next]) * 0.5f;
          gpm->data[2] = (mask_span[vert] + mask_span[prev]) * 0.5f;
          gpm->data[3] = mask_span[vert];
        }
      }
    }
    /* The evaluated multires CCG must be updated to contain the new data. */
    DEG_id_tag_update(&ob->id, ID_RECALC_GEOMETRY);
    if (depsgraph) {
      BKE_scene_graph_evaluated_ensure(depsgraph, bmain);
    }
  }
  else {
    attributes.add<float>(".sculpt_mask", AttrDomain::Point, AttributeInitDefaultValue());
  }
}

void BKE_sculpt_toolsettings_data_ensure(Main *bmain, Scene *scene)
{
  BKE_paint_init(bmain, scene, PaintMode::Sculpt, true);

  Sculpt *sd = scene->toolsettings->sculpt;

  const Sculpt defaults = {};

  /* We have file versioning code here for historical
   * reasons.  Don't add more checks here, do it properly
   * in blenloader.
   */

  if (sd->detail_percent == 0.0f) {
    sd->detail_percent = defaults.detail_percent;
  }
  if (sd->constant_detail == 0.0f) {
    sd->constant_detail = defaults.constant_detail;
  }
  if (sd->detail_size == 0.0f) {
    sd->detail_size = defaults.detail_size;
  }

  /* Set sane default tiling offsets. */
  if (!sd->paint.tile_offset[0]) {
    sd->paint.tile_offset[0] = 1.0f;
  }
  if (!sd->paint.tile_offset[1]) {
    sd->paint.tile_offset[1] = 1.0f;
  }
  if (!sd->paint.tile_offset[2]) {
    sd->paint.tile_offset[2] = 1.0f;
  }
}

/* -------------------------------------------------------------------- */
/** \name Sculpt 3D Cursor Custom Buttons Extension State
 * \{ */

/* See #BKE_sculpt_cursor_addon_active for why this is process memory rather than DNA. Off by
 * default: the cursor itself works without the extension, only custom buttons need it. */
static bool g_sculpt_cursor_addon_active = false;

bool BKE_sculpt_cursor_addon_active()
{
  return g_sculpt_cursor_addon_active;
}

void BKE_sculpt_cursor_addon_active_set(bool active)
{
  g_sculpt_cursor_addon_active = active;
}

/** \} */

static bool check_sculpt_object_deformed(Object *object, const bool for_construction)
{
  bool deformed = false;

  /* Active modifiers means extra deformation, which can't be handled correct
   * on birth of pbvh::Tree and sculpt "layer" levels, so use pbvh::Tree only for internal brush
   * stuff and show final evaluated mesh so user would see actual object shape. */
  deformed |= object->runtime->sculpt_session->deform_modifiers_active;

  if (for_construction) {
    deformed |= object->runtime->sculpt_session->shapekey_active != nullptr;
  }
  else {
    /* As in case with modifiers, we can't synchronize deformation made against
     * pbvh::Tree and non-locked keyblock, so also use pbvh::Tree only for brushes and
     * final DM to give final result to user. */
    deformed |= object->runtime->sculpt_session->shapekey_active &&
                (object->shapeflag & OB_SHAPE_LOCK) == 0;
  }

  return deformed;
}

void BKE_sculpt_sync_face_visibility_to_grids(const Mesh &mesh, SubdivCCG &subdiv_ccg)
{
  using namespace blender::bke;

  const AttributeAccessor attributes = mesh.attributes();
  const VArray<bool> hide_poly = *attributes.lookup_or_default<bool>(
      ".hide_poly", AttrDomain::Face, false);
  if (hide_poly.is_single() && !hide_poly.get_internal_single()) {
    BKE_subdiv_ccg_grid_hidden_free(subdiv_ccg);
    return;
  }

  const OffsetIndices<int> faces = mesh.faces();

  const VArraySpan<bool> hide_poly_span(hide_poly);
  BitGroupVector<> &grid_hidden = BKE_subdiv_ccg_grid_hidden_ensure(subdiv_ccg);
  threading::parallel_for(faces.index_range(), 1024, [&](const IndexRange range) {
    for (const int i : range) {
      const bool face_hidden = hide_poly_span[i];
      for (const int corner : faces[i]) {
        grid_hidden[corner].set_all(face_hidden);
      }
    }
  });
}

namespace bke {

static std::unique_ptr<pbvh::Tree> build_pbvh_for_dynamic_topology(Object *ob)
{
  BMesh &bm = *ob->runtime->sculpt_session->bm;
  BM_data_layer_ensure_named(&bm, &bm.vdata, CD_PROP_INT32, ".sculpt_dyntopo_node_id_vertex");
  BM_data_layer_ensure_named(&bm, &bm.pdata, CD_PROP_INT32, ".sculpt_dyntopo_node_id_face");

  return std::make_unique<pbvh::Tree>(pbvh::Tree::from_bmesh(bm));
}

static std::unique_ptr<pbvh::Tree> build_pbvh_from_regular_mesh(Object *ob,
                                                                const Mesh *me_eval_deform)
{
  const Mesh &mesh = *BKE_object_get_original_mesh(ob);
  std::unique_ptr<pbvh::Tree> pbvh = std::make_unique<pbvh::Tree>(pbvh::Tree::from_mesh(mesh));

  const bool is_deformed = check_sculpt_object_deformed(ob, true);
  if (is_deformed && me_eval_deform != nullptr) {
    BKE_pbvh_vert_coords_apply(*pbvh, me_eval_deform->vert_positions());
  }

  return pbvh;
}

static std::unique_ptr<pbvh::Tree> build_pbvh_from_ccg(Object *ob, SubdivCCG &subdiv_ccg)
{
  const Mesh &base_mesh = *BKE_mesh_from_object(ob);
  BKE_sculpt_sync_face_visibility_to_grids(base_mesh, subdiv_ccg);

  return std::make_unique<pbvh::Tree>(pbvh::Tree::from_grids(base_mesh, subdiv_ccg));
}

}  // namespace bke

namespace bke::object {

pbvh::Tree &pbvh_ensure(Depsgraph &depsgraph, Object &object)
{
  if (pbvh::Tree *pbvh = pbvh_get(object)) {
    return *pbvh;
  }
  BLI_assert(object.runtime->sculpt_session != nullptr);
  SculptSession &ss = *object.runtime->sculpt_session;

  if (ss.bm != nullptr) {
    /* Sculpting on a BMesh (dynamic-topology) gets a special pbvh::Tree. */
    ss.pbvh = build_pbvh_for_dynamic_topology(&object);
  }
  else {
    Object *object_eval = DEG_get_evaluated(&depsgraph, &object);
    Mesh *mesh_eval = id_cast<Mesh *>(object_eval->data);
    if (mesh_eval->runtime->subdiv_ccg != nullptr) {
      ss.pbvh = build_pbvh_from_ccg(&object, *mesh_eval->runtime->subdiv_ccg);
    }
    else {
      const Mesh *me_eval_deform = BKE_object_get_mesh_deform_eval(object_eval);
      ss.pbvh = build_pbvh_from_regular_mesh(&object, me_eval_deform);
    }
  }

  return *object::pbvh_get(object);
}

const pbvh::Tree *pbvh_get(const Object &object)
{
  if (!object.runtime->sculpt_session) {
    return nullptr;
  }
  return object.runtime->sculpt_session->pbvh.get();
}

pbvh::Tree *pbvh_get(Object &object)
{
  BLI_assert(object.type == OB_MESH);
  if (!object.runtime->sculpt_session) {
    return nullptr;
  }
  return object.runtime->sculpt_session->pbvh.get();
}

}  // namespace bke::object

bool BKE_object_sculpt_use_dyntopo(const Object *object)
{
  return object->runtime->sculpt_session && object->runtime->sculpt_session->bm;
}

bool BKE_sculptsession_use_pbvh_draw(const Object *ob, const RegionView3D *rv3d)
{
  SculptSession *ss = ob->runtime->sculpt_session;
  if (ss == nullptr || ss->mode_type != OB_MODE_SCULPT) {
    return false;
  }
  const bke::pbvh::Tree *pbvh = bke::object::pbvh_get(*ob);
  if (!pbvh) {
    return false;
  }

  /* External render engines like Cycles do not have access to the pbvh::Tree
   * like Eevee does, and need evaluated mesh geometry to render from. */
  const bool external_engine = rv3d && rv3d->view_render != nullptr;

  if (pbvh->type() == bke::pbvh::Type::Mesh) {
    /* Regular mesh draws from pbvh::Tree without modifiers and without an external render engine.
     * A shape key on its own is allowed: it deforms #deform_cos (which the PBVH draws from) and no
     * other modifier changes the surface, so the tree is a faithful copy of what is displayed. A
     * shape key combined with a real deforming modifier still routes through the evaluated mesh. */
    if (external_engine) {
      return false;
    }
    if (ss->deform_modifiers_active && !ss->shapekey_pbvh_draw) {
      return false;
    }
    return true;
  }

  if (pbvh->type() == bke::pbvh::Type::BMesh) {
    /* Dyntopo draws from pbvh::Tree, except for external render engines. */
    return !external_engine;
  }

  /* Multires always draws directly from the pbvh::Tree. */
  return true;
}

bool BKE_sculptsession_use_pbvh_draw_for_display(const Object *ob, const RegionView3D *rv3d)
{
  if (!BKE_sculptsession_use_pbvh_draw(ob, rv3d)) {
    return false;
  }
  const SculptSession &ss = *ob->runtime->sculpt_session;
  /* Dyntopo keeps drawing from the PBVH unconditionally: the BMesh conversion happens on mode
   * setup, and drawing the evaluated mesh instead would bypass that conversion's state. */
  if (ss.bm != nullptr) {
    return true;
  }
  return ss.pbvh_draw_required;
}

#define GOLDEN_RATIO_CONJUGATE 0.618033988749895f

static void face_set_overlay_color_random(const int face_set, const int seed, uchar r_color[4])
{
  /* #hsv_to_rgb only writes the first three components, but the conversion below reads all four.
   * Callers that use the alpha channel (the Edit Mode Face Sets overlay treats zero alpha as
   * "unassigned") would otherwise depend on uninitialized memory. */
  float rgba[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  float random_mod_hue = GOLDEN_RATIO_CONJUGATE * (face_set + (seed % 10));
  random_mod_hue = random_mod_hue - floorf(random_mod_hue);
  const float random_mod_sat = BLI_hash_int_01(face_set + seed + 1);
  const float random_mod_val = BLI_hash_int_01(face_set + seed + 2);
  hsv_to_rgb(random_mod_hue,
             0.6f + (random_mod_sat * 0.25f),
             1.0f - (random_mod_val * 0.35f),
             &rgba[0],
             &rgba[1],
             &rgba[2]);
  rgba_float_to_uchar(r_color, rgba);
}

/**
 * Index of the custom-color entry for \a face_set_id in \a mesh, or -1 when there is none.
 * Centralizes the linear scan shared by every custom Face Set color query.
 */
static int face_set_color_index(const Mesh *mesh, const int face_set_id)
{
  if (!mesh || face_set_id <= 0) {
    return -1;
  }
  const Span<FaceSetColor> colors(mesh->face_set_colors, mesh->face_set_colors_num);
  for (const int i : colors.index_range()) {
    if (colors[i].face_set_id == face_set_id) {
      return i;
    }
  }
  return -1;
}

void BKE_paint_face_set_overlay_color_get(const int face_set,
                                          const int seed,
                                          uchar r_color[4],
                                          const Mesh *mesh)
{
  /* Face Set 0 is the default/unassigned set. Render it as grey rather than giving it a random
   * hue, so that "no Face Set" reads as neutral next to the custom-colored ones. NOTE: this is a
   * deliberate change from the previous random color, and so also changes the overlay of Face Set
   * 0 in files authored before custom Face Set colors existed. */
  if (face_set == 0) {
    r_color[0] = 128;
    r_color[1] = 128;
    r_color[2] = 128;
    r_color[3] = 255;
    return;
  }

  if (const int i = face_set_color_index(mesh, face_set); i != -1) {
    rgb_float_to_uchar(r_color, mesh->face_set_colors[i].color);
    r_color[3] = 255;
    return;
  }
  face_set_overlay_color_random(face_set, seed, r_color);
}

Map<int, uchar4> BKE_paint_face_set_custom_colors_map(const Mesh *mesh)
{
  Map<int, uchar4> map;
  if (!mesh) {
    return map;
  }
  const Span<FaceSetColor> colors(mesh->face_set_colors, mesh->face_set_colors_num);
  map.reserve(colors.size());
  for (const FaceSetColor &entry : colors) {
    if (entry.face_set_id <= 0) {
      continue;
    }
    uchar4 color(255);
    rgb_float_to_uchar(color, entry.color);
    /* Later entries win, matching the first-match-wins scan of #face_set_color_index only when
     * IDs are unique; duplicates are not expected but must not make the lookup ambiguous. */
    map.add_overwrite(entry.face_set_id, color);
  }
  return map;
}

void BKE_paint_face_set_overlay_color_get(const int face_set,
                                          const int seed,
                                          uchar r_color[4],
                                          const Map<int, uchar4> &custom_colors)
{
  /* Face Set 0 is the default/unassigned set. Render it as grey rather than giving it a random
   * hue, so that "no Face Set" reads as neutral next to the custom-colored ones. NOTE: this is a
   * deliberate change from the previous random color, and so also changes the overlay of Face Set
   * 0 in files authored before custom Face Set colors existed. */
  if (face_set == 0) {
    r_color[0] = 128;
    r_color[1] = 128;
    r_color[2] = 128;
    r_color[3] = 255;
    return;
  }

  if (const uchar4 *color = custom_colors.lookup_ptr(face_set)) {
    copy_v4_v4_uchar(r_color, *color);
    return;
  }
  face_set_overlay_color_random(face_set, seed, r_color);
}

/* Face Set Custom Colors. */
void BKE_paint_face_set_custom_color_set(Mesh *mesh, int face_set_id, const float color[3])
{
  if (!mesh || face_set_id <= 0) {
    return;
  }

  /* Update existing entry if present. */
  if (const int existing = face_set_color_index(mesh, face_set_id); existing != -1) {
    copy_v3_v3(mesh->face_set_colors[existing].color, color);
    return;
  }

  /* Append a new entry. */
  mesh->face_set_colors_num++;
  mesh->face_set_colors = static_cast<FaceSetColor *>(MEM_realloc_uninitialized(
      mesh->face_set_colors, sizeof(FaceSetColor) * mesh->face_set_colors_num));

  FaceSetColor &new_color = mesh->face_set_colors[mesh->face_set_colors_num - 1];
  new_color.face_set_id = face_set_id;
  copy_v3_v3(new_color.color, color);
  memset(new_color._pad0, 0, sizeof(new_color._pad0));
}

void BKE_paint_face_set_custom_color_get(const Mesh *mesh, int face_set_id, float r_color[3])
{
  if (const int i = face_set_color_index(mesh, face_set_id); i != -1) {
    copy_v3_v3(r_color, mesh->face_set_colors[i].color);
    return;
  }
  zero_v3(r_color);
}

bool BKE_paint_face_set_custom_color_exists(const Mesh *mesh, int face_set_id)
{
  return face_set_color_index(mesh, face_set_id) != -1;
}

void BKE_paint_face_set_custom_color_remove(Mesh *mesh, int face_set_id)
{
  const int index = face_set_color_index(mesh, face_set_id);
  if (index == -1) {
    return;
  }

  /* Shift the remaining colors down over the removed entry. */
  MutableSpan<FaceSetColor> colors(mesh->face_set_colors, mesh->face_set_colors_num);
  for (int j = index; j < colors.size() - 1; j++) {
    colors[j] = colors[j + 1];
  }

  mesh->face_set_colors_num--;
  if (mesh->face_set_colors_num == 0) {
    MEM_SAFE_DELETE(mesh->face_set_colors);
  }
  else {
    mesh->face_set_colors = static_cast<FaceSetColor *>(MEM_realloc_uninitialized(
        mesh->face_set_colors, sizeof(FaceSetColor) * mesh->face_set_colors_num));
  }
}

void BKE_paint_face_set_custom_colors_clear(Mesh *mesh)
{
  if (!mesh) {
    return;
  }

  MEM_SAFE_DELETE(mesh->face_set_colors);
  mesh->face_set_colors_num = 0;
}

Span<FaceSetColor> BKE_paint_face_set_custom_colors_get_all(const Mesh *mesh)
{
  if (!mesh) {
    return {};
  }
  return Span<FaceSetColor>(mesh->face_set_colors, mesh->face_set_colors_num);
}

void BKE_paint_face_set_custom_colors_set_all(Mesh *mesh, const Span<FaceSetColor> colors)
{
  if (!mesh) {
    return;
  }
  MEM_SAFE_DELETE(mesh->face_set_colors);
  mesh->face_set_colors_num = colors.size();
  if (colors.is_empty()) {
    return;
  }
  mesh->face_set_colors = MEM_new_array_uninitialized<FaceSetColor>(colors.size(), __func__);
  for (const int i : colors.index_range()) {
    mesh->face_set_colors[i] = colors[i];
  }
}

void BKE_paint_face_set_custom_colors_remove_unused(Mesh *mesh)
{
  if (!mesh || mesh->face_set_colors_num == 0) {
    return;
  }

  const bke::AttributeAccessor attributes = mesh->attributes();
  const VArraySpan face_sets = *attributes.lookup<int>(".sculpt_face_set", bke::AttrDomain::Face);
  if (face_sets.is_empty()) {
    /* Without the attribute no Face Set is in use, so every entry is stale. */
    BKE_paint_face_set_custom_colors_clear(mesh);
    return;
  }

  Set<int> used_ids;
  for (const int face_set : face_sets) {
    used_ids.add(face_set);
  }

  const Span<FaceSetColor> colors(mesh->face_set_colors, mesh->face_set_colors_num);
  Vector<FaceSetColor> kept;
  kept.reserve(colors.size());
  for (const FaceSetColor &entry : colors) {
    if (used_ids.contains(entry.face_set_id)) {
      kept.append(entry);
    }
  }
  if (kept.size() == colors.size()) {
    return;
  }
  BKE_paint_face_set_custom_colors_set_all(mesh, kept);
}

void BKE_paint_face_set_quantize_color(const float color[3], float r_quant[3])
{
  uchar ub[3];
  for (int i = 0; i < 3; i++) {
    ub[i] = unit_float_to_uchar_clamp(color[i]);
  }
  rgb_uchar_to_float(r_quant, ub);
}

/** Channels weaker than this fraction of the strongest channel are treated as fringe. */
static constexpr float face_set_texture_color_chroma_ratio = 0.35f;
/** Below this peak value the sample is treated as color-map background. */
static constexpr float face_set_texture_color_min_luminance = 0.02f;

void BKE_paint_face_set_snap_texture_sample_color(const float color[3], float r_snapped[3])
{
  const float max_c = max_ff(max_ff(color[0], color[1]), color[2]);
  if (max_c < face_set_texture_color_min_luminance) {
    zero_v3(r_snapped);
    return;
  }

  float max_kept = 0.0f;
  for (int i = 0; i < 3; i++) {
    const float kept = (color[i] >= max_c * face_set_texture_color_chroma_ratio) ? color[i] : 0.0f;
    r_snapped[i] = kept;
    max_kept = max_ff(max_kept, kept);
  }

  if (max_kept > 1e-6f) {
    mul_v3_fl(r_snapped, 1.0f / max_kept);
    return;
  }

  /* Near-gray fringe: keep a single dominant channel. */
  zero_v3(r_snapped);
  if (color[0] >= color[1]) {
    r_snapped[color[0] >= color[2] ? 0 : 2] = 1.0f;
  }
  else {
    r_snapped[color[1] >= color[2] ? 1 : 2] = 1.0f;
  }
}

void BKE_paint_face_set_quantize_texture_color(const float color[3], float r_quant[3])
{
  float snapped[3];
  BKE_paint_face_set_snap_texture_sample_color(color, snapped);
  BKE_paint_face_set_quantize_color(snapped, r_quant);
}

uint32_t BKE_paint_face_set_quantize_color_pack(const float color[3])
{
  float quant[3];
  BKE_paint_face_set_quantize_color(color, quant);
  const uint32_t r = uint32_t(unit_float_to_uchar_clamp(quant[0]));
  const uint32_t g = uint32_t(unit_float_to_uchar_clamp(quant[1])) << 8;
  const uint32_t b = uint32_t(unit_float_to_uchar_clamp(quant[2])) << 16;
  return r | g | b;
}

uint32_t BKE_paint_face_set_quantize_texture_color_pack(const float color[3])
{
  float quant[3];
  BKE_paint_face_set_quantize_texture_color(color, quant);
  return BKE_paint_face_set_quantize_color_pack(quant);
}

int BKE_paint_face_set_find_by_custom_color(const Mesh *mesh, const float color[3])
{
  if (!mesh) {
    return 0;
  }
  const float eps = 1.0f / 255.0f;
  const Span<FaceSetColor> colors(mesh->face_set_colors, mesh->face_set_colors_num);
  for (const FaceSetColor &entry : colors) {
    if (fabsf(entry.color[0] - color[0]) <= eps && fabsf(entry.color[1] - color[1]) <= eps &&
        fabsf(entry.color[2] - color[2]) <= eps)
    {
      return entry.face_set_id;
    }
  }
  return 0;
}

/* -------------------------------------------------------------------- */
/** \name Material Painting (Poly Paint)
 * \{ */

/**
 * The one place channel-specific knowledge lives. Rows are ordered by #eMaterialPaintChannel and
 * indexed by it, which #BKE_paint_material_channel_info asserts.
 *
 * The fixed attribute names are deliberately prefixed: an unprefixed `"roughness"` is a common
 * name for unrelated geometry-nodes attributes, and the draw engines switch shading based on the
 * presence of these attributes.
 */
/* Fields in order: channel, ui_name, attribute_name, socket_name, value_min, value_max, is_color,
 * supports_vertex_paint, supports_image_paint, slot_type, bake_float, supports_layer_paint (the
 * last three defaulted; bake_float set for the factors, supports_layer_paint for Height and AO),
 * stored_bias, stored_scale (identity by default, Height alone offsets and halves its relief on
 * storage). */
static constexpr MaterialPaintChannelInfo material_paint_channels[] = {
    {PAINT_MATERIAL_CHANNEL_BASE_COLOR,
     "Base Color",
     "Color",
     "Base Color",
     0.0f,
     1.0f,
     true,
     true,
     true,
     NODE_TEX_IMAGE_SLOT_BASE_COLOR,
     /* A colour: sRGB-coded bytes hold it as well as every other material map does. */
     false},
    {PAINT_MATERIAL_CHANNEL_METALLIC,
     "Metallic",
     "material_metallic",
     "Metallic",
     0.0f,
     1.0f,
     false,
     true,
     true,
     NODE_TEX_IMAGE_SLOT_METALLIC,
     /* A smooth metallic ramp in bytes reads as bands on a reflective surface. */
     true},
    {PAINT_MATERIAL_CHANNEL_ROUGHNESS,
     "Roughness",
     "material_roughness",
     "Roughness",
     0.0f,
     1.0f,
     false,
     true,
     true,
     NODE_TEX_IMAGE_SLOT_ROUGHNESS,
     /* The same as Metallic: the highlight follows every step of the value. */
     true},
    {PAINT_MATERIAL_CHANNEL_SPECULAR,
     "Specular",
     "material_specular",
     "Specular IOR Level",
     0.0f,
     1.0f,
     false,
     true,
     true,
     NODE_TEX_IMAGE_SLOT_SPECULAR,
     true},
    /* Normal is authored as a tangent-space map (Image Texture -> Normal Map); a per-vertex float
     * cannot represent it, so the vertex canvas skips it. */
    {PAINT_MATERIAL_CHANNEL_NORMAL,
     "Normal",
     "material_paint_normal",
     "Normal",
     -1.0f,
     1.0f,
     false,
     false,
     true,
     NODE_TEX_IMAGE_SLOT_NORMAL,
     /* A direction: one byte step is a visible step in the shading. No generator lays this
      * channel today, so the flag costs nothing until one does. */
     true},
    /* Custom targets a user-named attribute. Image paint has no way to resolve a map for it yet -
     * it would need a user-assigned image rather than a Principled input. */
    {PAINT_MATERIAL_CHANNEL_CUSTOM,
     "Custom",
     nullptr,
     nullptr,
     0.0f,
     1.0f,
     false,
     true,
     false,
     NODE_TEX_IMAGE_SLOT_NONE,
     /* An arbitrary float attribute, whose range the user decides. */
     true},
    /* Height has no per-vertex display and no Principled input to resolve a map through; it needs
     * a displacement/bump target before either canvas can take it. Its authored value is a signed
     * relief around 0; storage (maps, graph, composite) is 0..1 around #PAINT_HEIGHT_NEUTRAL, and
     * the encode/decode pair is the one seam between the two. */
    {PAINT_MATERIAL_CHANNEL_HEIGHT,
     "Height",
     "material_height",
     nullptr,
     -1.0f,
     1.0f,
     false,
     false,
     false,
     NODE_TEX_IMAGE_SLOT_NONE,
     /* A height field: 256 levels of it are the terraces displacement is known for. */
     true,
     /* No Principled socket to resolve a map through, but a layered material's row owns its own
      * Height map, so a stroke can paint it there. */
     true,
     /* Stored = neutral + half the signed relief, so relief -1..1 fills the 0..1 map. */
     PAINT_HEIGHT_NEUTRAL,
     0.5f,
     /* A continuous field: its row map is a float buffer. */
     true},
    {PAINT_MATERIAL_CHANNEL_ALPHA,
     "Alpha",
     "material_alpha",
     "Alpha",
     0.0f,
     1.0f,
     false,
     true,
     true,
     NODE_TEX_IMAGE_SLOT_NONE,
     /* A factor the same way as Metallic: a generator's ramp of it is continuous, and 8 bits of it
      * read as terraces on the edge of a coverage. */
     true},
    /* AO has no Principled BSDF socket to resolve an image through (same as Custom). */
    {PAINT_MATERIAL_CHANNEL_AO,
     "AO",
     "material_ao",
     nullptr,
     0.0f,
     1.0f,
     false,
     true,
     false,
     NODE_TEX_IMAGE_SLOT_NONE,
     /* A smooth occlusion ramp in bytes reads as bands on the shading, the same way Metallic's
      * does. */
     true,
     /* No Principled socket, but a layered material's row owns its own AO map, so a stroke can
      * paint it there (same as Height). */
     true},
    /* Emission is a color channel; is_color routes it through the generic color-attribute path. */
    {PAINT_MATERIAL_CHANNEL_EMISSION,
     "Emission",
     "material_emission",
     "Emission Color",
     0.0f,
     1.0f,
     true,
     false,
     true,
     NODE_TEX_IMAGE_SLOT_NONE,
     false},
    /* The eight channels below all reach the shader through a Principled input, so a map resolves
     * the same way the painted factors do; none has a per-vertex representation the draw engines
     * could show, so all eight are map-only like Emission. Their authored range is the socket's own
     * 0..1, which is also the Principled default range of every one of them, and the storage is
     * direct: no bias, no scale.
     *
     * Every factor among them is baked as float (see #MaterialPaintChannelInfo::bake_float): a
     * generator's ramp of it is continuous, and 256 levels of it read as terraces in the shading.
     * Only a colour stays byte, as the material's colour maps are. */
    {PAINT_MATERIAL_CHANNEL_EMISSION_STRENGTH,
     "Emission Strength",
     "material_emission_strength",
     "Emission Strength",
     0.0f,
     1.0f,
     false,
     false,
     true,
     NODE_TEX_IMAGE_SLOT_NONE,
     true},
    {PAINT_MATERIAL_CHANNEL_TRANSMISSION,
     "Transmission",
     "material_transmission",
     "Transmission Weight",
     0.0f,
     1.0f,
     false,
     false,
     true,
     NODE_TEX_IMAGE_SLOT_NONE,
     true},
    {PAINT_MATERIAL_CHANNEL_SUBSURFACE,
     "Subsurface",
     "material_subsurface",
     "Subsurface Weight",
     0.0f,
     1.0f,
     false,
     false,
     true,
     NODE_TEX_IMAGE_SLOT_NONE,
     true},
    {PAINT_MATERIAL_CHANNEL_COAT,
     "Coat",
     "material_coat",
     "Coat Weight",
     0.0f,
     1.0f,
     false,
     false,
     true,
     NODE_TEX_IMAGE_SLOT_NONE,
     true},
    {PAINT_MATERIAL_CHANNEL_COAT_ROUGHNESS,
     "Coat Roughness",
     "material_coat_roughness",
     "Coat Roughness",
     0.0f,
     1.0f,
     false,
     false,
     true,
     NODE_TEX_IMAGE_SLOT_NONE,
     /* The coat's own highlight width, and the Principled starts it at 0.03 rather than at half:
      * the default value is the one place that has to agree with the socket. */
     true},
    {PAINT_MATERIAL_CHANNEL_SHEEN,
     "Sheen",
     "material_sheen",
     "Sheen Weight",
     0.0f,
     1.0f,
     false,
     false,
     true,
     NODE_TEX_IMAGE_SLOT_NONE,
     true},
    /* The one new color channel: like Emission and Base Color it writes through the generic
     * color-attribute path, and its map is a byte color map in the material's colorspace. */
    {PAINT_MATERIAL_CHANNEL_SPECULAR_TINT,
     "Specular Tint",
     "material_specular_tint",
     "Specular Tint",
     0.0f,
     1.0f,
     true,
     false,
     true,
     NODE_TEX_IMAGE_SLOT_NONE,
     false},
    {PAINT_MATERIAL_CHANNEL_ANISOTROPIC,
     "Anisotropic",
     "material_anisotropic",
     "Anisotropic",
     0.0f,
     1.0f,
     false,
     false,
     true,
     NODE_TEX_IMAGE_SLOT_NONE,
     true},
};

static_assert(ARRAY_SIZE(material_paint_channels) == PAINT_MATERIAL_CHANNEL_NUM,
              "Every material paint channel needs a descriptor row");

/* The per-channel DNA arrays spell their length as a plain literal, because makesdna only parses
 * numeric array sizes. Catch the literal and the constant drifting apart here, rather than through
 * a silently truncated channel. */
static_assert(sizeof(BrushMaterialPaint::channels) / sizeof(BrushMaterialPaintChannel) ==
                  PAINT_MATERIAL_CHANNEL_NUM,
              "BrushMaterialPaint::channels must have one entry per channel");
static_assert(sizeof(Material::paint_channel_cache) / sizeof(MaterialPaintChannelCache) ==
                  PAINT_MATERIAL_CHANNEL_NUM,
              "Material::paint_channel_cache must have one entry per channel");
static_assert(sizeof(PaintModeSettings::channel_layer_bindings) /
                      sizeof(MaterialPaintChannelLayerBinding) ==
                  PAINT_MATERIAL_CHANNEL_NUM,
              "PaintModeSettings::channel_layer_bindings must have one entry per channel");

Span<MaterialPaintChannelInfo> BKE_paint_material_channels()
{
  return Span(material_paint_channels, PAINT_MATERIAL_CHANNEL_NUM);
}

const MaterialPaintChannelInfo &BKE_paint_material_channel_info(
    const eMaterialPaintChannel channel)
{
  BLI_assert(channel >= 0 && channel < PAINT_MATERIAL_CHANNEL_NUM);
  const MaterialPaintChannelInfo &info = material_paint_channels[channel];
  BLI_assert(info.channel == channel);
  return info;
}

float BKE_paint_material_channel_value_encode(const eMaterialPaintChannel channel,
                                              const float relief)
{
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(channel);
  /* An encoded channel (Height) owns the authored range here: a typed value above 1 or a stale
   * file value is clamped once, at the seam. An identity channel is already in the caller's
   * domain; Custom's range is per scene (#PaintModeSettings.channel_custom_range) and cannot be
   * re-clamped from the descriptor without narrowing it. */
  const bool encoded = info.stored_bias != 0.0f || info.stored_scale != 1.0f;
  const float authored = encoded ? math::clamp(relief, info.value_min, info.value_max) : relief;
  return info.stored_bias + info.stored_scale * authored;
}

float BKE_paint_material_channel_value_decode(const eMaterialPaintChannel channel,
                                              const float stored)
{
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(channel);
  BLI_assert(info.stored_scale != 0.0f);
  return (stored - info.stored_bias) / info.stored_scale;
}

float BKE_paint_material_channel_delta_encode(const eMaterialPaintChannel channel,
                                              const float relief_delta)
{
  return BKE_paint_material_channel_info(channel).stored_scale * relief_delta;
}

bool BKE_paint_material_channel_is_enabled(const BrushMaterialPaint &brush_paint,
                                           const PaintModeSettings &mode_settings,
                                           const int visible_material_channels,
                                           const eMaterialPaintChannel channel)
{
  BLI_assert(channel >= 0 && channel < PAINT_MATERIAL_CHANNEL_NUM);
  if (brush_paint.channels[channel].use == 0) {
    return false;
  }
  /* The vertex canvas stores one float (or color) per vertex; map-only channels have no such
   * representation. Gating here keeps every caller (stroke init, undo push, paint, draw) from
   * preparing state for a channel that would never be written. */
  if (mode_settings.canvas_source == PAINT_CANVAS_SOURCE_MATERIAL_PAINT &&
      !BKE_paint_material_channel_info(channel).supports_vertex_paint)
  {
    return false;
  }
  /* Custom is gated by the draw-time `show_custom` argument, not this bitmask. */
  if (channel != PAINT_MATERIAL_CHANNEL_CUSTOM) {
    if ((visible_material_channels & (1 << channel)) == 0) {
      return false;
    }
  }
  /* A channel without a fixed attribute name is only usable once the user has named one. */
  return !BKE_paint_material_channel_attribute_name(mode_settings, channel).is_empty();
}

bool BKE_paint_material_channel_in_active_set(Object &ob, const eMaterialPaintChannel channel)
{
  /* A material without a stack has no channel set: every channel it supports takes part. */
  Material *layered = BKE_paint_layers_active_material_get(&ob);
  return layered == nullptr || BKE_paint_layers_channel_in_set(*layered, channel);
}

bool BKE_paint_material_channel_writes_to_target(const BrushMaterialPaint &brush_paint,
                                                  const PaintModeSettings &mode_settings,
                                                  const int visible_material_channels,
                                                  const eMaterialPaintChannel channel)
{
  if (!BKE_paint_material_channel_is_enabled(
          brush_paint, mode_settings, visible_material_channels, channel))
  {
    return false;
  }
  if (channel == PAINT_MATERIAL_CHANNEL_ALPHA) {
    return brush_paint.use_alpha_map != 0;
  }
  /* A channel needs a backend on the canvas it is being painted on. Both flags are declared per
   * channel (see #MaterialPaintChannelInfo), so widening what a canvas supports is a change to
   * the descriptor table, not to this rule. */
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(channel);
  if (mode_settings.canvas_source == PAINT_CANVAS_SOURCE_MATERIAL) {
    /* The Material (image) canvas. A layered material's row owns its channel maps, so
     * #supports_layer_paint (Height, AO) counts here even without a Principled backend. This asks
     * only what the canvas can store; whether a target actually exists is decided where the stroke
     * gathers its images, which honours #supports_layer_paint only for a layered material. */
    return info.stores_image();
  }
  if (mode_settings.canvas_source == PAINT_CANVAS_SOURCE_MATERIAL_PAINT) {
    return info.supports_vertex_paint;
  }
  return info.supports_image_paint || info.supports_vertex_paint;
}

uint32_t BKE_paint_shape_target_channels(const Paint &paint,
                                         const PaintModeSettings &mode_settings,
                                         const PaintShapeSettings &settings,
                                         const eShapeTargetKind kind)
{
  const Brush *brush = BKE_paint_brush_for_read(&paint);
  const BrushMaterialPaint *brush_paint = brush ? brush->material_paint : nullptr;
  const int visible = paint.visible_material_channels;
  const bool override = (settings.flag & PAINT_SHAPE_CHANNELS_OVERRIDE) != 0;

  uint32_t mask = 0;
  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    /* Image maps also carry the channels a layered material paints without a Principled backend
     * (#supports_layer_paint, Height and AO). The mask only names the channels a shape may write;
     * whether a target exists is decided when the shape gathers its maps, which honours the flag
     * only for a layered material. Vertex attributes keep the per-vertex set alone. */
    const bool supported = (kind == eShapeTargetKind::ImageMaps) ?
                               info.stores_image() :
                                                                   info.supports_vertex_paint;
    if (!supported) {
      continue;
    }
    const eMaterialPaintChannel channel = info.channel;
    const bool brush_writes = brush_paint != nullptr &&
                              BKE_paint_material_channel_writes_to_target(
                                  *brush_paint, mode_settings, visible, channel);
    const bool shape_use = (settings.stroke_channels[channel].use != 0) ||
                           (settings.fill_channels[channel].use != 0);
    /* A shape channel only writes when it is both an override and visible; the brush path
     * already applies the visibility test in #BKE_paint_material_channel_writes_to_target. */
    const bool shape_writes = override && shape_use && ((visible & (1 << int(channel))) != 0);
    if (brush_writes || shape_writes) {
      mask |= (1u << int(channel));
    }
  }
  return mask;
}

float2 BKE_paint_material_channel_range(const PaintModeSettings &settings,
                                        const eMaterialPaintChannel channel)
{
  if (channel == PAINT_MATERIAL_CHANNEL_CUSTOM) {
    const float2 range(settings.channel_custom_range[0], settings.channel_custom_range[1]);
    /* Guard against an inverted range configured through the API. */
    return range.x <= range.y ? range : float2(range.y, range.x);
  }
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(channel);
  return float2(info.value_min, info.value_max);
}

MaterialPaintValueGradientMode BKE_paint_material_value_gradient_mode(const float value_min,
                                                                      const float value_max)
{
  /* A range that straddles zero has a meaningful "neutral" value to call out (e.g. Height's
   * signed relief); a range on one side of zero (e.g. the [0,1] factors) does not. */
  if (value_min < 0.0f && value_max > 0.0f) {
    return MaterialPaintValueGradientMode::Bipolar;
  }
  return MaterialPaintValueGradientMode::Unipolar;
}

void BKE_paint_material_value_gradient_color(const float value_min,
                                             const float value_max,
                                             const float t,
                                             float r_rgb[3])
{
  if (BKE_paint_material_value_gradient_mode(value_min, value_max) ==
      MaterialPaintValueGradientMode::Bipolar)
  {
    /* Zero sits wherever it falls in [value_min, value_max], not necessarily at the midpoint. */
    const float t_zero = BKE_paint_material_t_from_value(value_min, value_max, 0.0f);
    if (t <= t_zero) {
      /* White → black. */
      const float u = (t_zero > 0.0f) ? (t / t_zero) : 0.0f;
      const float v = 1.0f - u;
      r_rgb[0] = v;
      r_rgb[1] = v;
      r_rgb[2] = v;
    }
    else {
      /* Black → white. */
      const float u = (t_zero < 1.0f) ? ((t - t_zero) / (1.0f - t_zero)) : 0.0f;
      r_rgb[0] = u;
      r_rgb[1] = u;
      r_rgb[2] = u;
    }
    return;
  }
  /* Unipolar (and defensive fallback): black → white. */
  r_rgb[0] = t;
  r_rgb[1] = t;
  r_rgb[2] = t;
}

float BKE_paint_material_value_from_t(const float value_min, const float value_max, const float t)
{
  if (value_max == value_min) {
    return value_min;
  }
  const float t_clamped = math::clamp(t, 0.0f, 1.0f);
  return value_min + t_clamped * (value_max - value_min);
}

float BKE_paint_material_t_from_value(const float value_min,
                                      const float value_max,
                                      const float value)
{
  if (value_max == value_min) {
    return 0.0f;
  }
  const float value_clamped = math::clamp(value, value_min, value_max);
  return (value_clamped - value_min) / (value_max - value_min);
}

float BKE_paint_material_value_invert(const float value_min,
                                      const float value_max,
                                      const float value)
{
  return math::clamp(value_min + value_max - value, value_min, value_max);
}

/**
 * The per-channel value ramps are a fixed DNA array whose size is spelled as a literal for
 * makesdna; every access is indexed by #eMaterialPaintChannel, so the two must not drift apart.
 */
static_assert(sizeof(PaintModeSettings::gradient_value_ramps) / sizeof(PaintGradientValueRamp) ==
                  PAINT_MATERIAL_CHANNEL_NUM,
              "PaintModeSettings::gradient_value_ramps size out of sync");

ColorBand *BKE_paint_gradient_value_ramp_get(PaintModeSettings &paint_mode,
                                             const eMaterialPaintChannel channel)
{
  /* Only the reference is stripped: the non-const entry point hands out the DNA member for
   * writing, which this one can read but not return as writable. */
  return const_cast<ColorBand *>(
      BKE_paint_gradient_value_ramp_get(static_cast<const PaintModeSettings &>(paint_mode),
                                       channel));
}

const ColorBand *BKE_paint_gradient_value_ramp_get(const PaintModeSettings &paint_mode,
                                                   const eMaterialPaintChannel channel)
{
  /* The channel reaches this from RNA and from files saved by other versions, so an index out of
   * the table's range is a runtime case, not a programmer error. */
  if (channel < 0 || channel >= PAINT_MATERIAL_CHANNEL_NUM) {
    return nullptr;
  }
  if (BKE_paint_material_channel_info(channel).is_color ||
      channel == PAINT_MATERIAL_CHANNEL_NORMAL)
  {
    return nullptr;
  }
  return paint_mode.gradient_value_ramps[channel].ramp;
}

ColorBand *BKE_paint_gradient_value_ramp_ensure(PaintModeSettings &paint_mode,
                                                const eMaterialPaintChannel channel)
{
  ColorBand *ramp = BKE_paint_gradient_value_ramp_get(paint_mode, channel);
  if (ramp != nullptr) {
    return ramp;
  }
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(channel);
  if (info.is_color || channel == PAINT_MATERIAL_CHANNEL_NORMAL) {
    return nullptr;
  }
  ramp = MEM_new<ColorBand>(__func__);
  BKE_colorband_init(ramp, true);
  /* Seed the ramp's outer stops with the channel's own range, like the Gradient Layer does: a
   * fresh value ramp spans the channel's whole range, so enabling it changes nothing until the
   * user edits the stops. */
  const float first = BKE_paint_material_t_from_value(info.value_min, info.value_max, info.value_min);
  const float last = BKE_paint_material_t_from_value(info.value_min, info.value_max, info.value_max);
  ramp->data[0].r = ramp->data[0].g = ramp->data[0].b = first;
  ramp->data[ramp->tot - 1].r = ramp->data[ramp->tot - 1].g = ramp->data[ramp->tot - 1].b = last;
  paint_mode.gradient_value_ramps[channel].ramp = ramp;
  return ramp;
}

void BKE_paint_gradient_value_ramp_free(PaintModeSettings &paint_mode)
{
  for (const int i : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
    MEM_SAFE_DELETE(paint_mode.gradient_value_ramps[i].ramp);
  }
}

/* -------------------------------------------------------------------- */
/* Paint material channel values. */

float BKE_paint_material_channel_value(const BrushMaterialPaint &brush_paint,
                                       const PaintModeSettings &mode_settings,
                                       const eMaterialPaintChannel channel)
{
  BLI_assert(channel >= 0 && channel < PAINT_MATERIAL_CHANNEL_NUM);
  if (BKE_paint_material_channel_info(channel).is_color) {
    return 0.0f;
  }
  const float2 range = BKE_paint_material_channel_range(mode_settings, channel);
  return math::clamp(brush_paint.channels[channel].value[0], range.x, range.y);
}

short BKE_paint_material_channel_blend_mode(const BrushMaterialPaint &brush_paint,
                                            const eMaterialPaintChannel channel,
                                            const bool invert)
{
  BLI_assert(channel >= 0 && channel < PAINT_MATERIAL_CHANNEL_NUM);
  if (channel == PAINT_MATERIAL_CHANNEL_NORMAL) {
    /* Tangent normals must stay unit length, which only the dedicated mode guarantees. */
    return IMB_BLEND_NORMAL_MIX;
  }
  if (invert) {
    /* Erasing interpolates toward the channel default; any other mode would fight that. */
    return IMB_BLEND_MIX;
  }
  if (!BKE_paint_material_channel_info(channel).is_color) {
    /* Scalar channels are data, not color: the non-Mix modes have no meaning for them. */
    return IMB_BLEND_MIX;
  }
  return brush_paint.channels[channel].blend;
}

float BKE_paint_material_channel_default_value(const eMaterialPaintChannel channel)
{
  BLI_assert(channel >= 0 && channel < PAINT_MATERIAL_CHANNEL_NUM);
  switch (channel) {
    case PAINT_MATERIAL_CHANNEL_BASE_COLOR:
      return 0.0f;
    case PAINT_MATERIAL_CHANNEL_METALLIC:
      return 0.0f;
    case PAINT_MATERIAL_CHANNEL_ROUGHNESS:
      return 0.5f;
    case PAINT_MATERIAL_CHANNEL_SPECULAR:
      return 0.5f;
    case PAINT_MATERIAL_CHANNEL_NORMAL:
      /* Flat tangent Z; full default is (0, 0, 1). */
      return 1.0f;
    case PAINT_MATERIAL_CHANNEL_CUSTOM:
      return 0.5f;
    case PAINT_MATERIAL_CHANNEL_HEIGHT:
      /* Stored-space neutral (relief 0), which is what maps, the composite and the eraser use:
       * a fresh map starts flat and the eraser flattens back to it instead of carving down to
       * zero. Matches #BKE_paint_layers_channel_bottom_color. */
      return PAINT_HEIGHT_NEUTRAL;
    case PAINT_MATERIAL_CHANNEL_ALPHA:
      /* Neutral = fully opaque / no masking. */
      return 1.0f;
    case PAINT_MATERIAL_CHANNEL_AO:
      /* Neutral = fully lit / no occlusion. */
      return 1.0f;
    case PAINT_MATERIAL_CHANNEL_EMISSION:
      return 0.0f;
    case PAINT_MATERIAL_CHANNEL_EMISSION_STRENGTH:
      return 0.0f;
    case PAINT_MATERIAL_CHANNEL_TRANSMISSION:
      return 0.0f;
    case PAINT_MATERIAL_CHANNEL_SUBSURFACE:
      return 0.0f;
    case PAINT_MATERIAL_CHANNEL_COAT:
      return 0.0f;
    case PAINT_MATERIAL_CHANNEL_COAT_ROUGHNESS:
      /* The Principled's own start for the coat's roughness, not the half every other factor
       * channel begins at. */
      return 0.03f;
    case PAINT_MATERIAL_CHANNEL_SHEEN:
      return 0.0f;
    case PAINT_MATERIAL_CHANNEL_SPECULAR_TINT:
      /* A white tint leaves the reflection untouched, which is the socket's default. */
      return 1.0f;
    case PAINT_MATERIAL_CHANNEL_ANISOTROPIC:
      return 0.0f;
  }
  BLI_assert_unreachable();
  return 0.0f;
}

void BKE_pbr_normal_pack(const float n[3], const bool is_float, float r_packed[3])
{
  if (is_float) {
    copy_v3_v3(r_packed, n);
  }
  else {
    r_packed[0] = n[0] * 0.5f + 0.5f;
    r_packed[1] = n[1] * 0.5f + 0.5f;
    r_packed[2] = n[2] * 0.5f + 0.5f;
  }
}

void BKE_pbr_normal_blend_mix(const float current_packed[3],
                              const float target_n[3],
                              const float t,
                              const bool is_float,
                              float r_packed[3])
{
  float current_n[3];
  if (is_float) {
    copy_v3_v3(current_n, current_packed);
  }
  else {
    current_n[0] = current_packed[0] * 2.0f - 1.0f;
    current_n[1] = current_packed[1] * 2.0f - 1.0f;
    current_n[2] = current_packed[2] * 2.0f - 1.0f;
  }
  float blended[3];
  interp_v3_v3v3(blended, current_n, target_n, t);
  normalize_v3(blended);
  BKE_pbr_normal_pack(blended, is_float, r_packed);
}

bool BKE_paint_material_normal_from_sample(const float rgb[3], float r_normal[3])
{
  const float3 unpacked = float3(rgb[0], rgb[1], rgb[2]) * 2.0f - 1.0f;
  const float length = math::length(unpacked);
  /* Chosen well above float noise but far below any meaningful normal length. */
  if (length < 1e-6f) {
    return false;
  }
  copy_v3_v3(r_normal, unpacked / length);
  return true;
}

bool BKE_paint_material_channel_has_source(const BrushMaterialPaintChannel &channel)
{
  return channel.source_mtex.tex != nullptr;
}

void BKE_paint_material_channel_effective_mtex(const BrushMaterialPaint &brush_paint,
                                               const BrushMaterialPaintChannel &channel,
                                               MTex &r_mtex)
{
  /* Shallow copy: keeps the channel's own #Tex (and its user-facing image identity) while
   * mapping below is overwritten with the shared one. */
  r_mtex = dna::shallow_copy(channel.source_mtex);
  const MTex &shared = brush_paint.shared_source_mapping;
  r_mtex.brush_map_mode = shared.brush_map_mode;
  /* Preserve Aspect is part of the shared mapping too: the channel's own flag never applies, just
   * like the shared size and angle replace the channel's own. */
  r_mtex.mapping_flags = shared.mapping_flags;
  copy_v3_v3(r_mtex.size, shared.size);
  copy_v3_v3(r_mtex.ofs, shared.ofs);
  r_mtex.rot = shared.rot;
  r_mtex.brush_angle_mode = shared.brush_angle_mode;
  r_mtex.random_angle = shared.random_angle;
}

Span<eMaterialPaintChannel> BKE_paint_material_channel_preview_order()
{
  static const eMaterialPaintChannel priority[] = {
      PAINT_MATERIAL_CHANNEL_BASE_COLOR,
      PAINT_MATERIAL_CHANNEL_ALPHA,
      PAINT_MATERIAL_CHANNEL_METALLIC,
      PAINT_MATERIAL_CHANNEL_ROUGHNESS,
      PAINT_MATERIAL_CHANNEL_SPECULAR,
      PAINT_MATERIAL_CHANNEL_CUSTOM,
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
      PAINT_MATERIAL_CHANNEL_ANISOTROPIC,
      PAINT_MATERIAL_CHANNEL_NORMAL,
  };
  return Span<eMaterialPaintChannel>(priority, ARRAY_SIZE(priority));
}

bool BKE_paint_material_source_is_layer(const BrushMaterialPaint &brush_paint)
{
  return brush_paint.source_mode == BRUSH_MATERIAL_PAINT_SOURCE_MATERIAL &&
         brush_paint.material_source_kind == BRUSH_MATERIAL_PAINT_MATERIAL_SOURCE_LAYER;
}

Material *BKE_paint_material_source_get(const BrushMaterialPaint &brush_paint)
{
  return BKE_paint_material_source_is_layer(brush_paint) ? brush_paint.source_layer_owner :
                                                           brush_paint.source_material;
}

bool BKE_paint_material_preview_mtex_get(const BrushMaterialPaint &brush_paint,
                                         const PaintModeSettings &mode_settings,
                                         const int visible_material_channels,
                                         MTex &r_mtex,
                                         eMaterialPaintChannel *r_channel)
{
  for (const eMaterialPaintChannel channel : BKE_paint_material_channel_preview_order()) {
    if (!BKE_paint_material_channel_is_enabled(
            brush_paint, mode_settings, visible_material_channels, channel))
    {
      continue;
    }
    const BrushMaterialPaintChannel &paint_channel = brush_paint.channels[channel];
    if (BKE_paint_material_channel_has_source(paint_channel)) {
      BKE_paint_material_channel_effective_mtex(brush_paint, paint_channel, r_mtex);
      if (r_channel != nullptr) {
        *r_channel = channel;
      }
      return true;
    }
  }
  r_mtex = dna::shallow_copy(MTex());
  return false;
}

bool BKE_paint_material_mask_preview_mtex_get(const BrushMaterialPaint &brush_paint,
                                              const eMaterialPaintChannel channel,
                                              MTex &r_mtex)
{
  const BrushMaterialPaintChannel &paint_channel = brush_paint.channels[channel];
  if (brush_paint.source_mode == BRUSH_MATERIAL_PAINT_SOURCE_MATERIAL) {
    /* The bake supplies the pixels; only its placement is taken from the channel. */
    BKE_paint_material_channel_effective_mtex(brush_paint, paint_channel, r_mtex);
    r_mtex.tex = nullptr;
    return BKE_paint_material_source_get(brush_paint) != nullptr;
  }
  if (!BKE_paint_material_channel_has_source(paint_channel)) {
    r_mtex = dna::shallow_copy(MTex());
    return false;
  }
  BKE_paint_material_channel_effective_mtex(brush_paint, paint_channel, r_mtex);
  return true;
}

std::optional<eMaterialPaintChannel> BKE_paint_material_channel_from_attribute_name(
    const StringRef attribute_name)
{
  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    if (info.attribute_name != nullptr && attribute_name == info.attribute_name) {
      return info.channel;
    }
  }
  return std::nullopt;
}

std::optional<eMaterialPaintChannel> BKE_paint_material_channel_from_attribute_name(
    const PaintModeSettings &settings, const StringRef attribute_name)
{
  if (attribute_name.is_empty()) {
    return std::nullopt;
  }
  /* A redirect wins over the fixed table in both directions: the bound name now feeds the
   * channel, and the channel's built-in name no longer does. Checking the bindings in a separate
   * first pass matters when one channel is redirected onto another channel's built-in name - the
   * explicit binding is the answer, whichever order the table happens to be in. */
  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    if (attribute_name == StringRef(settings.channel_layer_bindings[info.channel].attribute_name))
    {
      return info.channel;
    }
  }
  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    if (settings.channel_layer_bindings[info.channel].attribute_name[0] != '\0') {
      /* Redirected away; this channel is no longer fed by its built-in name. */
      continue;
    }
    if (info.attribute_name != nullptr && attribute_name == info.attribute_name) {
      return info.channel;
    }
  }
  return std::nullopt;
}

StringRef BKE_paint_material_channel_attribute_name(const PaintModeSettings &settings,
                                                    const eMaterialPaintChannel channel)
{
  BLI_assert(channel >= 0 && channel < PAINT_MATERIAL_CHANNEL_NUM);
  /* A fixed channel's slot is an add-on-managed layer override on top of its built-in name;
   * Custom has no built-in name, so its slot *is* the (user-configured) attribute name. Both
   * cases resolve through the same array - no channel-specific branch needed. */
  const StringRef bound_name = settings.channel_layer_bindings[channel].attribute_name;
  if (!bound_name.is_empty()) {
    return bound_name;
  }

  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(channel);
  return info.attribute_name ? StringRef(info.attribute_name) : StringRef();
}

float3 BKE_paint_material_base_color_get(const BrushMaterialPaint &brush_paint,
                                         const Paint &paint,
                                         const Brush &brush,
                                         bool invert)
{
  if (invert) {
    return BKE_brush_secondary_color_get(&paint, &brush);
  }
  /* When Sync with Brush is on, #base_color is kept equal to the brush color by the RNA
   * update callbacks, so it stays the single source of truth here. */
  return float3(brush_paint.base_color);
}

float3 BKE_paint_material_channel_color_get(const BrushMaterialPaint &brush_paint,
                                            const Paint &paint,
                                            const Brush &brush,
                                            const eMaterialPaintChannel channel,
                                            const bool invert)
{
  BLI_assert(BKE_paint_material_channel_info(channel).is_color);
  if (channel == PAINT_MATERIAL_CHANNEL_BASE_COLOR) {
    return BKE_paint_material_base_color_get(brush_paint, paint, brush, invert);
  }
  if (invert) {
    const float value = BKE_paint_material_channel_default_value(channel);
    return float3(value);
  }
  return float3(brush_paint.channels[channel].value);
}

float3 BKE_paint_material_channel_stroke_color_get(
    const BrushMaterialPaint &brush_paint,
    const Paint &paint,
    const Brush &brush,
    const eMaterialPaintChannel channel,
    const bool invert,
    const std::optional<float3> &initial_hsv_jitter,
    const float stroke_distance,
    const float pressure)
{
  const float3 channel_color = BKE_paint_material_channel_color_get(
      brush_paint, paint, brush, channel, invert);
  /* Randomize Color describes a paintable color, so only Base Color jitters; the scalar channels
   * (and Emission) have no hue to shift. */
  if (channel != PAINT_MATERIAL_CHANNEL_BASE_COLOR) {
    return channel_color;
  }
  return BKE_paint_stroke_color_jitter(
      paint, brush, invert, initial_hsv_jitter, stroke_distance, pressure, channel_color);
}

float BKE_paint_material_mask_luminance(const float3 &linear_rgb)
{
  /* Rec.709 weights: the mask is judged by perceived brightness of the linear color. */
  return 0.2126f * linear_rgb.x + 0.7152f * linear_rgb.y + 0.0722f * linear_rgb.z;
}

bool BKE_paint_material_mask_alpha_active(const BrushMaterialPaint &brush_paint)
{
  /* The default Mask brush always owns an Alpha pair; any other brush must opt in by enabling
   * the Alpha channel, otherwise its Alpha is just an unused PBR value. */
  return brush_paint.channels[PAINT_MATERIAL_CHANNEL_ALPHA].use != 0 ||
         (brush_paint.mask_flag & BRUSH_MATERIAL_PAINT_MASK_DEFAULT_BRUSH) != 0;
}

std::optional<eMaterialPaintChannel> BKE_paint_material_mask_source_channel(
    const BrushMaterialPaint &brush_paint)
{
  switch (eBrushMaterialPaintMaskSource(brush_paint.mask_source)) {
    case BRUSH_MATERIAL_PAINT_MASK_SOURCE_ALPHA:
      if (BKE_paint_material_mask_alpha_active(brush_paint)) {
        return PAINT_MATERIAL_CHANNEL_ALPHA;
      }
      return std::nullopt;
    case BRUSH_MATERIAL_PAINT_MASK_SOURCE_BASE_COLOR:
      return PAINT_MATERIAL_CHANNEL_BASE_COLOR;
    case BRUSH_MATERIAL_PAINT_MASK_SOURCE_COVERAGE:
      break;
  }
  return std::nullopt;
}

float BKE_paint_material_mask_texel_coverage(const float4 &rgba,
                                             const bool use_alpha,
                                             const bool invert)
{
  float value;
  if (use_alpha && rgba.w < 0.999f) {
    /* An alpha mask commonly stores its coverage in alpha while RGB is black; luminance would
     * be zero over the whole image. */
    value = rgba.w;
  }
  else {
    value = BKE_paint_material_mask_luminance(float3(rgba.x, rgba.y, rgba.z));
  }
  value = math::clamp(value, 0.0f, 1.0f);
  return invert ? 1.0f - value : value;
}

float BKE_paint_material_mask_value_get(const BrushMaterialPaint &brush_paint,
                                        const Paint &paint,
                                        const Brush &brush,
                                        const bool invert)
{
  const eBrushMaterialPaintMaskSource source = eBrushMaterialPaintMaskSource(
      brush_paint.mask_source);
  if (source == BRUSH_MATERIAL_PAINT_MASK_SOURCE_BASE_COLOR) {
    return BKE_paint_material_mask_luminance(
        BKE_paint_material_base_color_get(brush_paint, paint, brush, invert));
  }
  /* Only the Alpha channel is read here; the other channels stay out of the Mask stroke. An
   * Alpha that is off falls back to coverage so a Mask brush never paints nothing. */
  if (source == BRUSH_MATERIAL_PAINT_MASK_SOURCE_ALPHA &&
      (BKE_paint_material_mask_alpha_active(brush_paint) ||
       BKE_brush_is_material_erase(brush)))
  {
    /* The Erase brush in Mask mode writes the same pair: its Mask stroke restores coverage with
     * one of two chosen values instead of a fixed fill color. */
    if (invert) {
      /* The Alpha pair's own secondary, not the channel default: the Mask brush paints with
       * a configurable second value instead of always erasing to zero. */
      return brush_paint.channels[PAINT_MATERIAL_CHANNEL_ALPHA].value_secondary;
    }
    return brush_paint.channels[PAINT_MATERIAL_CHANNEL_ALPHA].value[0];
  }
  /* Coverage: grey level of the brush's primary (or secondary on invert) color. */
  const float3 rgb = invert ? BKE_brush_secondary_color_get(&paint, &brush) :
                              BKE_brush_color_get(&paint, &brush);
  return (rgb.x + rgb.y + rgb.z) / 3.0f;
}

/**
 * Finds Principled BSDF connected to Material Output Surface, else the first
 * Principled in the tree. Returns nullptr when none exist.
 */
static bNode *paint_find_principled_bsdf(bNodeTree &ntree)
{
  bNode *first_principled = nullptr;
  for (bNode &node : ntree.nodes) {
    if (node.type_legacy != SH_NODE_BSDF_PRINCIPLED) {
      continue;
    }
    if (first_principled == nullptr) {
      first_principled = &node;
    }
  }

  for (bNode &node : ntree.nodes) {
    if (node.type_legacy != SH_NODE_OUTPUT_MATERIAL) {
      continue;
    }
    const bNodeSocket *surface = bke::node_find_socket(node, SOCK_IN, "Surface"_ustr);
    if (surface == nullptr) {
      continue;
    }
    for (bNodeLink &link : ntree.links) {
      if (link.tosock != surface) {
        continue;
      }
      if (link.fromnode != nullptr && link.fromnode->type_legacy == SH_NODE_BSDF_PRINCIPLED) {
        return link.fromnode;
      }
    }
  }

  return first_principled;
}

static bool paint_material_channel_image_resolve_uncached(Material *ma,
                                                          eMaterialPaintChannel channel,
                                                          Image **r_image,
                                                          ImageUser **r_iuser)
{
  *r_image = nullptr;
  *r_iuser = nullptr;

  const char *socket_name = BKE_paint_material_channel_info(channel).socket_name;
  if (socket_name == nullptr) {
    return false;
  }

  if (ma == nullptr || ma->nodetree == nullptr) {
    return false;
  }

  bNodeTree &ntree = *ma->nodetree;
  bNode *principled = paint_find_principled_bsdf(ntree);
  if (principled == nullptr) {
    return false;
  }

  bNodeSocket *socket = bke::node_find_socket(*principled, SOCK_IN, UString(socket_name));
  if (socket == nullptr) {
    return false;
  }

  for (bNodeLink &link : ntree.links) {
    if (link.tosock != socket) {
      continue;
    }
    bNode *from_node = link.fromnode;
    if (from_node == nullptr) {
      return false;
    }

    /* Normal maps are typically Image Texture → Normal Map → Principled.Normal. */
    if (channel == PAINT_MATERIAL_CHANNEL_NORMAL && from_node->type_legacy == SH_NODE_NORMAL_MAP) {
      bNodeSocket *color_in = bke::node_find_socket(*from_node, SOCK_IN, "Color"_ustr);
      if (color_in == nullptr) {
        return false;
      }
      for (bNodeLink &color_link : ntree.links) {
        if (color_link.tosock != color_in) {
          continue;
        }
        bNode *tex_node = color_link.fromnode;
        if (tex_node == nullptr || tex_node->type_legacy != SH_NODE_TEX_IMAGE) {
          return false;
        }
        if (tex_node->id == nullptr || GS(tex_node->id->name) != ID_IM) {
          return false;
        }
        NodeTexImage *storage = static_cast<NodeTexImage *>(tex_node->storage);
        if (storage == nullptr) {
          return false;
        }
        *r_image = id_cast<Image *>(tex_node->id);
        *r_iuser = &storage->iuser;
        return true;
      }
      return false;
    }

    if (from_node->type_legacy != SH_NODE_TEX_IMAGE) {
      return false;
    }
    if (from_node->id == nullptr || GS(from_node->id->name) != ID_IM) {
      return false;
    }
    NodeTexImage *storage = static_cast<NodeTexImage *>(from_node->storage);
    if (storage == nullptr) {
      return false;
    }
    *r_image = id_cast<Image *>(from_node->id);
    *r_iuser = &storage->iuser;
    return true;
  }

  return false;
}

void BKE_paint_material_channel_cache_invalidate(Material *ma)
{
  if (ma == nullptr) {
    return;
  }
  for (MaterialPaintChannelCache &entry : ma->paint_channel_cache) {
    entry = dna::shallow_zero_initialize();
  }
}


void BKE_paint_material_layer_target_mode_set(Main &bmain,
                                              Scene &scene,
                                              Paint &paint,
                                              PaintModeSettings &mode_settings,
                                              const ePaintLayerTargetMode mode)
{
  const bool want_mask = (mode == PAINT_LAYER_TARGET_MASK);
  const bool was_mask = (mode_settings.layer_target_mode == PAINT_LAYER_TARGET_MASK);
  if (want_mask == was_mask) {
    return;
  }

  if (want_mask) {
    mode_settings.mask_saved_brush = paint.brush;
    if (mode_settings.mask_active_brush == nullptr) {
      /* First mask edit ever: use the local default Mask brush rather than an essentials asset,
       * so the mask works without the library. Mask strokes read no #BrushMaterialPaint.channels[]
       * entry except the one #BrushMaterialPaint.mask_source selects (invariant M6, relaxed for
       * that channel only), so the default only needs its own material paint settings. */
      mode_settings.mask_active_brush = BKE_brush_material_mask_ensure(bmain, scene, paint);
    }
    if (mode_settings.mask_active_brush != nullptr) {
      BKE_brush_material_paint_ensure(mode_settings.mask_active_brush);
      BKE_paint_brush_set_synced(scene, paint, mode_settings.mask_active_brush);
    }
  }
  else {
    mode_settings.mask_active_brush = paint.brush;
    if (mode_settings.mask_saved_brush != nullptr) {
      BKE_paint_brush_set_synced(scene, paint, mode_settings.mask_saved_brush);
    }
    else if (!BKE_paint_brush_set_default(&bmain, &scene, &paint)) {
      /* No brush was saved and the essentials library is unavailable (unit tests, minimal
       * installs), so #BKE_paint_brush_set_default cleared the active brush and restored nothing.
       * A plain local brush, or the paint would be left with none. */
      const eObjectMode ob_mode = paint.runtime != nullptr && paint.runtime->ob_mode != 0 ?
          eObjectMode(paint.runtime->ob_mode) :
          OB_MODE_TEXTURE_PAINT;
      if (Brush *fallback = BKE_brush_add(&bmain, "Mask", ob_mode)) {
        /* Same as `bpy.data.brushes.new`: only the fake user is meant to stay on a new brush. */
        id_us_min(&fallback->id);
        BKE_brush_material_paint_ensure(fallback);
        BKE_paint_brush_set_synced(scene, paint, fallback);
      }
    }
    mode_settings.mask_saved_brush = nullptr;
  }
  mode_settings.layer_target_mode = mode;

  /* The target is scene-wide while the brush is per paint: the paired editor has to put the same
   * brush in hand too, or the Image Editor would keep stroking the mask with the content brush on
   * the way in and the content with the Mask brush on the way out.
   * #BKE_paint_material_mask_brush_set makes the same single call for the tool-driven path. */
  BKE_paint_material_brush_sync(&scene, &paint);
}

bool BKE_paint_material_mask_brush_set(Scene &scene,
                                       Paint &paint,
                                       Brush *brush,
                                       const bool remember)
{
  PaintModeSettings &mode_settings = scene.toolsettings->paint_mode;
  if (mode_settings.layer_target_mode != PAINT_LAYER_TARGET_MASK || brush == nullptr) {
    return false;
  }
  /* Only the paint modes that can paint a mask are handled here; other modes keep their own
   * brush bookkeeping. */
  if (paint.runtime == nullptr ||
      !ELEM(paint.runtime->paint_mode, PaintMode::Sculpt, PaintMode::Texture2D))
  {
    return false;
  }
  /* Applies the brush's stored preset through the synced path, so the Mask brush gets the same
   * stroke settings as any other brush the user activates. */
  if (!BKE_paint_brush_set_synced(scene, paint, brush)) {
    return false;
  }
  /* Recorded only after activation succeeded, so a refused brush never becomes the remembered
   * Mask brush. */
  if (remember) {
    mode_settings.mask_active_brush = brush;
  }
  /* The Sculpt/Image Paint pair shares its brush while synced; the tool system skips that sync in
   * Mask, so without it Image 2D would keep painting the mask with a stale brush. */
  BKE_paint_material_brush_sync(&scene, &paint);
  return true;
}

bool BKE_paint_principled_channel_image_get(Object &ob,
                                            eMaterialPaintChannel channel,
                                            Image **r_image,
                                            ImageUser **r_iuser,
                                            PaintModeSettings *mode_settings)
{
  *r_image = nullptr;
  *r_iuser = nullptr;

  /* A layered material has no Principled-socket map to resolve: its target is the active row's
   * channel map, read from the description. The cache below is only for the graph-truth path. In
   * Mask mode that is the row's mask map, which only Base Color names: the stroke's other channels
   * resolve to nothing, so they are never written into it. */
  if (Material *layered = BKE_paint_layers_active_material_get(&ob)) {
    PaintLayersTarget target;
    if (!BKE_paint_layers_target_get(
            *layered, channel, BKE_paint_layers_target_mode(mode_settings), target))
    {
      return false;
    }
    *r_image = BKE_paint_layers_target_image(target);
    return *r_image != nullptr;
  }

  const char *socket_name = BKE_paint_material_channel_info(channel).socket_name;
  if (socket_name == nullptr) {
    return false;
  }

  Material *ma = BKE_object_material_get(&ob, ob.actcol);
  if (ma == nullptr) {
    return false;
  }

  BLI_assert(channel >= 0 && channel < PAINT_MATERIAL_CHANNEL_NUM);
  MaterialPaintChannelCache &cache = ma->paint_channel_cache[channel];
  if (!cache.resolved) {
    cache.valid = paint_material_channel_image_resolve_uncached(
        ma, channel, &cache.image, &cache.iuser);
    cache.resolved = 1;
  }
  if (!cache.valid) {
    return false;
  }
  *r_image = cache.image;
  *r_iuser = cache.iuser;
  return true;
}

/**
 * The channels whose map best stands for a layer's look, most representative first: Base Color,
 * then the other created maps, with the tangent-space Normal and the masking Alpha last so a
 * missing color map does not land the Image Editor on a tangent or mask image.
 *
 * The one source for both display pickers (#paint_material_layer_display_image and
 * #BKE_paint_material_preferred_display_image), so a channel added to the table shows up in the
 * editor by editing this list alone. Deliberately not
 * #BKE_paint_material_channel_preview_order, which resolves a *brush preview* and wants Alpha
 * early and Custom/Height/AO in: Custom and Height have no Principled socket to resolve a map
 * through, and a display picker falling back to "any map" covers them better than naming them
 * ahead of a color map.
 */
static Span<eMaterialPaintChannel> paint_material_channel_display_order()
{
  static const eMaterialPaintChannel order[] = {
      PAINT_MATERIAL_CHANNEL_BASE_COLOR,
      PAINT_MATERIAL_CHANNEL_METALLIC,
      PAINT_MATERIAL_CHANNEL_ROUGHNESS,
      PAINT_MATERIAL_CHANNEL_SPECULAR,
      PAINT_MATERIAL_CHANNEL_EMISSION,
      PAINT_MATERIAL_CHANNEL_EMISSION_STRENGTH,
      PAINT_MATERIAL_CHANNEL_TRANSMISSION,
      PAINT_MATERIAL_CHANNEL_SUBSURFACE,
      PAINT_MATERIAL_CHANNEL_COAT,
      PAINT_MATERIAL_CHANNEL_COAT_ROUGHNESS,
      PAINT_MATERIAL_CHANNEL_SHEEN,
      PAINT_MATERIAL_CHANNEL_SPECULAR_TINT,
      PAINT_MATERIAL_CHANNEL_ANISOTROPIC,
      PAINT_MATERIAL_CHANNEL_NORMAL,
      PAINT_MATERIAL_CHANNEL_ALPHA,
  };
  return Span<eMaterialPaintChannel>(order, ARRAY_SIZE(order));
}

/** The map of \a layer itself that best stands for its look, or null when it has none. */
static Image *paint_material_layer_display_image(const MaterialPaintLayer &layer)
{
  for (const eMaterialPaintChannel channel : paint_material_channel_display_order()) {
    for (const int i : IndexRange(layer.channels_num)) {
      if (layer.channels[i].channel == channel && layer.channels[i].image != nullptr) {
        return layer.channels[i].image;
      }
    }
  }
  /* Any map, so a channel this list does not name -- AO or a channel the material added later --
   * still makes the composite reachable. */
  for (const int i : IndexRange(layer.channels_num)) {
    if (layer.channels[i].image != nullptr) {
      return layer.channels[i].image;
    }
  }
  return nullptr;
}

/** The first map in \a layer, its corrections or its mask items. */
static Image *paint_material_row_display_image(const MaterialPaintLayer &layer)
{
  if (Image *image = paint_material_layer_display_image(layer)) {
    return image;
  }
  for (const MaterialPaintLayer &effect : layer.effects) {
    if (Image *image = paint_material_layer_display_image(effect)) {
      return image;
    }
  }
  for (const MaterialPaintLayer &item : layer.mask_stack) {
    if (Image *image = paint_material_layer_display_image(item)) {
      return image;
    }
  }
  return nullptr;
}

Image *BKE_paint_material_composite_display_image(Material &ma)
{
  if (!BKE_paint_layers_is_layered(ma)) {
    return nullptr;
  }
  /* The active row's map is what the editor would have shown before this was row-independent, and
   * is the one the user is most likely working on now. */
  if (const MaterialPaintLayer *active = BKE_paint_layers_active_layer_get(ma)) {
    if (Image *image = paint_material_row_display_image(*active)) {
      return image;
    }
  }
  Image *found = nullptr;
  BKE_paint_layers_foreach(
      ma, [&](const MaterialPaintLayer &layer, const MaterialPaintLayer * /*parent*/) -> bool {
        found = paint_material_row_display_image(layer);
        return found == nullptr;
      });
  return found;
}

Image *BKE_paint_material_composite_canvas_image_ensure(Main &bmain, Material &ma)
{
  if (!BKE_paint_layers_is_layered(ma)) {
    return nullptr;
  }
  /* A map is the real canvas when the material has one: a stand-in would only make the editor point
   * at a blank image instead of the layer the user paints. */
  if (Image *image = BKE_paint_material_composite_display_image(ma)) {
    return image;
  }
  if (ma.paint_layers_canvas_image != nullptr) {
    return ma.paint_layers_canvas_image;
  }

  /* The composite is found through an image, and a stack of Gradient/Fill/Material rows may hold
   * none. A tiny generated image stands for the canvas: only the lookup and the size the editor
   * starts from use it, the pixels are shaded from the stack. No fake user: a material that goes
   * away takes the last user with it and the image is purged like any other orphan. */
  char name[192];
  BLI_snprintf(name, sizeof(name), "%s Composite Canvas", ma.id.name + 2);
  const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *image = BKE_image_add_generated(&bmain,
                                        64,
                                        64,
                                        name,
                                        32,
                                        false,
                                        IMA_GENTYPE_BLANK,
                                        black,
                                        false,
                                        false,
                                        false);
  if (image == nullptr) {
    return nullptr;
  }
  /* The stand-in canvas exists to be found through, never to be browsed or edited: the browsers
   * hide it like every other map the stack owns. */
  BKE_paint_layers_image_mark_internal(*image);
  ma.paint_layers_canvas_image = image;
  return image;
}

bool BKE_paint_material_composite_canvas_image_is(Main &bmain, const Image &image)
{
  for (const Material &ma : bmain.materials) {
    if (ma.paint_layers_canvas_image == &image) {
      return true;
    }
  }
  return false;
}

Image *BKE_paint_material_preferred_display_image(Object &ob)
{
  for (const eMaterialPaintChannel channel : paint_material_channel_display_order()) {
    Image *image = nullptr;
    ImageUser *iuser = nullptr;
    if (BKE_paint_principled_channel_image_get(ob, channel, &image, &iuser)) {
      return image;
    }
  }
  return nullptr;
}

bool BKE_paint_principled_channel_image_ensure(Main &bmain,
                                               Object &ob,
                                               eMaterialPaintChannel channel,
                                               int image_size,
                                               Image **r_image,
                                               ImageUser **r_iuser,
                                               PaintModeSettings *mode_settings)
{
  if (BKE_paint_principled_channel_image_get(ob, channel, r_image, r_iuser, mode_settings)) {
    return true;
  }

  /* This is the graph-truth writer: it mints Image and Image Texture nodes into
   * Material.nodetree. A layered material owns its tree through the description, so this must
   * never touch it; its maps are created through #BKE_paint_layers_target_ensure_writable. */
  if (BKE_paint_layers_active_material_get(&ob) != nullptr) {
    return false;
  }

  const char *socket_name = BKE_paint_material_channel_info(channel).socket_name;
  if (socket_name == nullptr) {
    return false;
  }

  Material *ma = BKE_object_material_get(&ob, ob.actcol);
  if (ma == nullptr || ma->nodetree == nullptr) {
    return false;
  }

  bNodeTree &ntree = *ma->nodetree;
  bNode *principled = paint_find_principled_bsdf(ntree);
  if (principled == nullptr) {
    return false;
  }

  bNodeSocket *socket = bke::node_find_socket(*principled, SOCK_IN, UString(socket_name));
  if (socket == nullptr) {
    return false;
  }

  /* Only wire up an unconnected socket. A link that isn't a resolvable Image Texture
   * (invalid image, indirect link, etc.) reflects deliberate user node setup and must not
   * be replaced. */
  for (bNodeLink &link : ntree.links) {
    if (link.tosock == socket) {
      return false;
    }
  }

  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(channel);

  char image_name[MAX_ID_NAME - 2];
  /* Channel-scoped name ("Base Color TexLayer"), so the map reads as a reusable layer rather than
   * being tied to the material it was first created on. Uses the untranslated channel UI name
   * ("Specular" rather than the "Specular IOR Level" socket). */
  SNPRINTF(image_name, "%s TexLayer", info.ui_name);
  /* Flat tangent packed for Normal maps; black otherwise. */
  float color[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  if (channel == PAINT_MATERIAL_CHANNEL_NORMAL) {
    color[0] = 0.5f;
    color[1] = 0.5f;
    color[2] = 1.0f;
  }
  /* Scalar / Normal channels feed non-color Principled inputs; reading them through sRGB would
   * silently skew every painted value. Only the Base Color map stays in the default (sRGB) color
   * space. */
  Image *image = BKE_image_add_generated(&bmain,
                                         image_size,
                                         image_size,
                                         image_name,
                                         24,
                                         false,
                                         IMA_GENTYPE_BLANK,
                                         color,
                                         false,
                                         !info.is_color,
                                         false);
  if (image == nullptr) {
    return false;
  }
  image->flag |= IMA_PAINT_CANVAS;

  bNode *tex_node = bke::node_add_static_node(nullptr, ntree, SH_NODE_TEX_IMAGE);
  bNodeSocket *tex_out = bke::node_find_socket(*tex_node, SOCK_OUT, UString("Color"));
  if (tex_out == nullptr) {
    bke::node_remove_node(&bmain, ntree, *tex_node, false);
    BKE_id_free(&bmain, image);
    return false;
  }
  /* Assign the Image only after the Color socket is known to exist, so a failed setup cannot
   * leave a node pointing at an ID that is about to be freed. */
  tex_node->id = &image->id;
  bke::node_position_relative(*tex_node, *principled, nullptr, *socket);

  if (channel == PAINT_MATERIAL_CHANNEL_NORMAL) {
    bNode *nor_node = bke::node_add_static_node(nullptr, ntree, SH_NODE_NORMAL_MAP);
    bNodeSocket *nor_color_in = bke::node_find_socket(*nor_node, SOCK_IN, "Color"_ustr);
    bNodeSocket *nor_out = bke::node_find_socket(*nor_node, SOCK_OUT, "Normal"_ustr);
    if (nor_color_in == nullptr || nor_out == nullptr) {
      bke::node_remove_node(&bmain, ntree, *nor_node, false);
      tex_node->id = nullptr;
      bke::node_remove_node(&bmain, ntree, *tex_node, false);
      BKE_id_free(&bmain, image);
      return false;
    }
    bke::node_add_link(ntree, *tex_node, *tex_out, *nor_node, *nor_color_in);
    bke::node_add_link(ntree, *nor_node, *nor_out, *principled, *socket);
    bke::node_position_relative(*nor_node, *principled, nor_out, *socket);
    bke::node_position_relative(*tex_node, *nor_node, tex_out, *nor_color_in);
  }
  else {
    bke::node_add_link(ntree, *tex_node, *tex_out, *principled, *socket);
  }

  BKE_main_ensure_invariants(bmain, ntree.id);
  DEG_id_tag_update(&ma->id, ID_RECALC_SHADING);
  DEG_relations_tag_update(&bmain);

  BKE_paint_material_channel_cache_invalidate(ma);

  NodeTexImage *storage = static_cast<NodeTexImage *>(tex_node->storage);
  *r_image = image;
  *r_iuser = &storage->iuser;
  return true;
}

/**
 * Whether a stroke in \a mode_settings has no row of the layered material \a ob to write into: the
 * active row is a Fill, a flat value with an optional map read through its mapping, whose content
 * is edited through corrections. Its mask is still paintable.
 *
 * Only strokes ask this. Readers (the Image Editor's canvas, the outliner, RNA) keep resolving a
 * Fill's map through #BKE_paint_layers_target_get, so a Fill row still gets its images shown.
 */
static bool paint_layers_active_row_blocks_strokes(Object &ob,
                                                   const PaintModeSettings &mode_settings)
{
  Material *ma = BKE_paint_layers_active_material_get(&ob);
  if (ma == nullptr ||
      BKE_paint_layers_target_mode(&mode_settings) != PaintLayersTargetMode::Content)
  {
    return false;
  }
  const MaterialPaintLayer *row = BKE_paint_layers_active_layer_get(*ma);
  return row == nullptr || !BKE_paint_layers_row_is_paintable(*row);
}

/**
 * The layered material's counterpart of the graph path of
 * #paint_material_images_ensure_writable_for_mask: the active row takes every channel in
 * \a channel_mask it has a record for, and copies a map it shares with another row or reads from a
 * linked library before the stroke can write into it (copy-on-paint).
 *
 * A layered material used to grow its description on the first stroke: the active row's record got
 * a map, with no node touched. The stroke's invoke owns the undo group around this.
 *
 * Growing happens when \a create_missing allows it: a stroke passes true, so the active row's
 * record gets the map it lacks on the first stroke (a colour channel's map is minted transparent,
 * laying nothing until painted). false is for a caller that wants only copy-on-paint plus the report
 * of the channels it could not paint. Mask mode keeps growing at the stroke whatever the caller
 * passes.
 */
static PaintMaterialImagesEnsureResult paint_layers_images_ensure_writable_for_mask(
    Main &bmain,
    Object &ob,
    const PaintModeSettings &mode_settings,
    const uint32_t channel_mask,
    const bool create_missing)
{
  PaintMaterialImagesEnsureResult result;
  if (paint_layers_active_row_blocks_strokes(ob, mode_settings)) {
    return result;
  }

  /* The channels the row takes and that have no map yet. Collected first and resolved again one by
   * one below: adding a map edits the row, and a target points into its records. */
  const PaintLayersTargetMode mode = BKE_paint_layers_target_mode(&mode_settings);
  /* A Mask stroke resolves the mask's own map, which keeps growing at the stroke: the mask is the
   * canvas of that mode, not a layer the user assembles first. */
  const bool allow_create = create_missing || mode == PaintLayersTargetMode::Mask;
  Vector<int> channels;
  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    if (!info.stores_image() ||
        (channel_mask & (1u << int(info.channel))) == 0)
    {
      continue;
    }
    PaintLayersTarget target;
    const PaintLayersTargetStatus status = BKE_paint_layers_target_resolve(
        ob, -1, info.channel, mode, target);
    if (status == PaintLayersTargetStatus::OutsideChannelSet ||
        status == PaintLayersTargetStatus::ChannelNotInMode)
    {
      /* Refusals that concern this channel alone: it is outside the set (the user's choice, no map
       * by design) or, in Mask mode, not Base Color. Base Color comes first, so giving up here would
       * leave every channel after it without its map too. */
      continue;
    }
    if (status != PaintLayersTargetStatus::Ok) {
      /* No active row, or one that takes no strokes: nothing to paint into. */
      return result;
    }
    /* Only a record the row already has takes the stroke. A row that lacks the channel, or has
     * switched it off, is the user's choice and is left as it is. */
    if (!BKE_paint_layers_target_is_live(target)) {
      continue;
    }
    const Image *image = BKE_paint_layers_target_image(target);
    if (image == nullptr) {
      /* A map is grown here only when the caller allows it: a stroke starts on what exists, and
       * the user adds a map through the Add Paint Slot dialog. A channel left without one is
       * reported through #PaintMaterialImagesEnsureResult::missing_channels. */
      if (allow_create) {
        channels.append(info.channel);
      }
      else {
        result.missing_channels |= 1u << int(info.channel);
      }
      continue;
    }
    /* A map another row shares, or one from a linked library, is copied by
     * #BKE_paint_layers_target_ensure_writable before the stroke writes into it. */
    if (image->id.us > 1 || ID_IS_LINKED(&image->id)) {
      channels.append(info.channel);
    }
  }

  for (const int channel : channels) {
    PaintLayersTarget target;
    if (!BKE_paint_layers_target_get(ob, -1, channel, mode, target)) {
      continue;
    }
    /* A copy-on-paint is not a new map: only count the channels that had none. */
    const bool had_map = BKE_paint_layers_target_image(target) != nullptr;
    const Image *image = BKE_paint_layers_target_ensure_writable(
        bmain, target, mode_settings.new_channel_image_size);
    if (image != nullptr && !had_map) {
      result.created++;
    }
  }
  return result;
}

/**
 * Ensure the maps for every channel in \a channel_mask (a bit mask of #eMaterialPaintChannel).
 * The shared body of both public entry points, so both the brush and the shape path get it.
 */
static PaintMaterialImagesEnsureResult paint_material_images_ensure_writable_for_mask(
    Main &bmain,
    Object &ob,
    PaintModeSettings &mode_settings,
    const uint32_t channel_mask,
    const bool create_missing)
{
  if (BKE_paint_layers_active_material_get(&ob) != nullptr) {
    return paint_layers_images_ensure_writable_for_mask(
        bmain, ob, mode_settings, channel_mask, create_missing);
  }

  BKE_paint_material_channel_cache_invalidate(BKE_object_material_get(&ob, ob.actcol));

  PaintMaterialImagesEnsureResult result;

  /* Distinct non-nil layer ids already on the channels we are ensuring, and the maps this call
   * newly creates. Only maps in `new_images` get tagged; pre-existing images are never touched. */
  Vector<bUUID> existing_ids;
  Vector<Image *> new_images;

  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    if (!info.supports_image_paint) {
      continue;
    }
    if ((channel_mask & (1u << int(info.channel))) == 0) {
      continue;
    }
    Image *existing = nullptr;
    ImageUser *existing_iuser = nullptr;
    const bool already_had = BKE_paint_principled_channel_image_get(
        ob, info.channel, &existing, &existing_iuser, &mode_settings);

    if (already_had && existing != nullptr && !BLI_uuid_is_nil(existing->paint_layer_id)) {
      bool seen = false;
      for (const bUUID &id : existing_ids) {
        if (BLI_uuid_equal(id, existing->paint_layer_id)) {
          seen = true;
          break;
        }
      }
      if (!seen) {
        existing_ids.append(existing->paint_layer_id);
      }
    }

    Image *image = nullptr;
    ImageUser *iuser = nullptr;
    if (!BKE_paint_principled_channel_image_ensure(bmain,
                                                   ob,
                                                   info.channel,
                                                   mode_settings.new_channel_image_size,
                                                   &image,
                                                   &iuser,
                                                   &mode_settings))
    {
      continue;
    }
    if (!already_had) {
      result.created++;
      if (image != nullptr) {
        new_images.append(image);
      }
    }
  }

  /* No-op rule (spec 5.6): created nothing -> write nothing, mint no UUID. */
  if (new_images.is_empty()) {
    return result;
  }

  /* Pick the layer id for the maps created this call. */
  bUUID layer_id;
  if (existing_ids.is_empty()) {
    layer_id = BLI_uuid_generate_random();
  }
  else if (existing_ids.size() == 1) {
    layer_id = existing_ids[0];
  }
  else {
    layer_id = BLI_uuid_generate_random();
    result.conflicting_layer_ids = true;
  }

  for (Image *image : new_images) {
    image->paint_layer_id = layer_id;
  }

  return result;
}

PaintMaterialImagesEnsureResult BKE_paint_material_images_ensure_writable(
    Main &bmain,
    Object &ob,
    const BrushMaterialPaint &brush_paint,
    PaintModeSettings &mode_settings,
    const int visible_material_channels,
    const bool create_missing)
{
  uint32_t mask = 0;
  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    if (BKE_paint_material_channel_writes_to_target(
            brush_paint, mode_settings, visible_material_channels, info.channel))
    {
      mask |= (1u << int(info.channel));
    }
  }
  return paint_material_images_ensure_writable_for_mask(
      bmain, ob, mode_settings, mask, create_missing);
}

PaintMaterialImagesEnsureResult BKE_paint_material_images_ensure_writable_for_channels(
    Main &bmain,
    Object &ob,
    PaintModeSettings &mode_settings,
    const uint32_t channel_mask,
    const bool create_missing)
{
  return paint_material_images_ensure_writable_for_mask(
      bmain, ob, mode_settings, channel_mask, create_missing);
}

void BKE_paint_material_enable_added_visible_channels(Paint &paint, const int added_channel_bits)
{
  if (added_channel_bits == 0) {
    return;
  }

  Brush *brush = BKE_paint_brush(&paint);
  if (brush == nullptr || brush->material_paint == nullptr) {
    return;
  }
  bool changed = false;
  for (int channel = 0; channel < PAINT_MATERIAL_CHANNEL_NUM; channel++) {
    if ((added_channel_bits & (1 << channel)) == 0) {
      continue;
    }
    BrushMaterialPaintChannel &entry = brush->material_paint->channels[channel];
    if (entry.use == 0) {
      entry.use = 1;
      changed = true;
    }
  }
  if (changed) {
    BKE_brush_tag_unsaved_changes(brush);
  }
}

bool BKE_paint_material_face_matches_active_slot(const Object &ob, const int face_material_index)
{
  if (ob.totcol <= 1) {
    return true;
  }
  return face_material_index == math::max(ob.actcol - 1, 0);
}

/**
 * Resolve the maps for every channel in \a channel_mask (a bit mask of #eMaterialPaintChannel).
 * The shared body of the brush and shape entry points; the layer-aware resolution added when Stack
 * Layers merge hooks in here, so both get it.
 *
 * \param value_source: when non-null, a target's \a value / \a color are filled from this brush
 * (the brush path); when null they stay at their defaults (the shape path takes the value from the
 * shape's own style).
 */
static Vector<PaintMaterialImageTarget> paint_material_image_targets_get_for_mask(
    Object &ob,
    PaintModeSettings &mode_settings,
    const uint32_t channel_mask,
    const BrushMaterialPaint *value_source)
{
  Vector<PaintMaterialImageTarget> targets;

  /* A layered material's active Fill row is not a stroke target: its map is read through the
   * row's mapping and painted only through corrections. Guard both the brush and the shape
   * entry points here, where every stroke gathers its images. */
  if (paint_layers_active_row_blocks_strokes(ob, mode_settings)) {
    return targets;
  }

  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    if (!info.supports_image_paint) {
      /* No Principled image backend for this channel. A layered material's row owns its maps, so a
       * channel declared #supports_layer_paint (Height, AO) resolves through the layer target
       * below; a plain material has no map for it at all, so it is skipped here. */
      if (!info.supports_layer_paint || BKE_paint_layers_active_material_get(&ob) == nullptr) {
        continue;
      }
    }
    if ((channel_mask & (1u << int(info.channel))) == 0) {
      continue;
    }

    Image *image = nullptr;
    ImageUser *iuser = nullptr;
    if (!BKE_paint_principled_channel_image_get(ob, info.channel, &image, &iuser, &mode_settings))
    {
      continue;
    }

    PaintMaterialImageTarget target;
    target.channel = info.channel;
    target.image = image;
    target.iuser = iuser;
    target.is_color_channel = info.is_color;
    target.is_normal_channel = (info.channel == PAINT_MATERIAL_CHANNEL_NORMAL);
    if (value_source == nullptr) {
      targets.append(target);
      continue;
    }
    if (info.is_color) {
      if (info.channel == PAINT_MATERIAL_CHANNEL_BASE_COLOR) {
        copy_v3_v3(target.color, value_source->base_color);
      }
      else {
        copy_v3_v3(target.color, value_source->channels[info.channel].value);
      }
      target.value = 0.0f;
    }
    else if (target.is_normal_channel) {
      const float2 range = BKE_paint_material_channel_range(mode_settings, info.channel);
      target.color[0] = math::clamp(
          value_source->channels[info.channel].value[0], range.x, range.y);
      target.color[1] = math::clamp(
          value_source->channels[info.channel].value[1], range.x, range.y);
      target.color[2] = math::clamp(
          value_source->channels[info.channel].value[2], range.x, range.y);
      normalize_v3(target.color);
      target.value = 0.0f;
    }
    else {
      /* The target lives in storage (for Height, the encoded 0..1 map domain), while the brush
       * holds the authored relief. This is the one seam: every writer below receives a stored
       * value and needs no knowledge of the channel's encoding. */
      const float relief = BKE_paint_material_channel_value(*value_source,
                                                            mode_settings,
                                                            info.channel);
      target.value = BKE_paint_material_channel_value_encode(info.channel, relief);
    }
    targets.append(target);
  }
  return targets;
}

bool BKE_paint_mask_erase_fill_get(Image *image, float r_fill[4])
{
  if (image == nullptr) {
    return false;
  }
  const ImageTile *tile = BKE_image_get_tile(image, 0);
  if (tile == nullptr || tile->gen_color[3] < 1.0f) {
    return false;
  }
  const float grey = (tile->gen_color[0] + tile->gen_color[1] + tile->gen_color[2]) / 3.0f;
  r_fill[0] = grey;
  r_fill[1] = grey;
  r_fill[2] = grey;
  r_fill[3] = 1.0f;
  return true;
}

bool BKE_paint_is_mask_target(const bool mask_stroke, const eMaterialPaintChannel channel)
{
  /* Other maps of a Mask-mode row erase alpha like any image; there is no generated fill for them
   * to restore. */
  return mask_stroke && channel == PAINT_MATERIAL_CHANNEL_BASE_COLOR;
}

Vector<PaintMaterialImageTarget> BKE_paint_material_image_targets_get(
    Object &ob,
    PaintModeSettings &mode_settings,
    const BrushMaterialPaint *brush_paint,
    const int visible_material_channels,
    const uint32_t extra_channel_mask)
{
  if (brush_paint == nullptr) {
    return {};
  }
  uint32_t mask = 0;
  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    const uint32_t bit = 1u << int(info.channel);
    if (BKE_paint_material_channel_writes_to_target(
            *brush_paint, mode_settings, visible_material_channels, info.channel))
    {
      mask |= bit;
    }
    else if ((extra_channel_mask & bit) != 0 && info.channel != PAINT_MATERIAL_CHANNEL_CUSTOM &&
             (visible_material_channels & bit) != 0 &&
             BKE_paint_material_channel_info(info.channel).socket_name != nullptr)
    {
      /* A channel the brush's own list stamps from: hiding it still removes its target. */
      mask |= bit;
    }
  }
  return paint_material_image_targets_get_for_mask(ob, mode_settings, mask, brush_paint);
}

Vector<PaintMaterialImageTarget> BKE_paint_material_image_targets_get_for_channels(
    Object &ob,
    PaintModeSettings &mode_settings,
    const uint32_t channel_mask,
    const float /*mask_stroke_value*/)
{
  return paint_material_image_targets_get_for_mask(ob, mode_settings, channel_mask, nullptr);
}

Vector<PaintMaterialImageTarget> BKE_paint_material_mask_image_targets_get(
    Object &ob, PaintModeSettings &mode_settings)
{
  /* The one map this answers for is the material-layer mask canvas; another canvas source has no
   * material mask to offer, and a Content-mode session must not silently fall through to it. */
  if (mode_settings.canvas_source != PAINT_CANVAS_SOURCE_MATERIAL ||
      BKE_paint_layers_target_mode(&mode_settings) != PaintLayersTargetMode::Mask)
  {
    return {};
  }
  Material *layered = BKE_paint_layers_active_material_get(&ob);
  if (layered == nullptr) {
    return {};
  }
  PaintLayersTarget layer_target;
  if (!BKE_paint_layers_target_get(*layered,
                                   PAINT_MATERIAL_CHANNEL_BASE_COLOR,
                                   PaintLayersTargetMode::Mask,
                                   layer_target))
  {
    return {};
  }
  Image *image = BKE_paint_layers_target_image(layer_target);
  if (image == nullptr) {
    return {};
  }
  PaintMaterialImageTarget target;
  target.channel = PAINT_MATERIAL_CHANNEL_BASE_COLOR;
  target.image = image;
  target.iuser = nullptr;
  target.is_color_channel = true;
  return {target};
}

MaterialPaintAttributeStatus BKE_paint_mesh_material_attribute_ensure(Mesh &mesh,
                                                                      const StringRef attr_name,
                                                                      bool *r_created)
{
  if (r_created) {
    *r_created = false;
  }
  if (attr_name.is_empty()) {
    return MaterialPaintAttributeStatus::InvalidName;
  }

  bke::MutableAttributeAccessor attrs = mesh.attributes_for_write();

  if (attrs.contains(attr_name)) {
    const std::optional<bke::AttributeMetaData> meta_data = attrs.lookup_meta_data(attr_name);
    if (meta_data && meta_data->data_type == bke::AttrType::Float &&
        meta_data->domain == bke::AttrDomain::Point)
    {
      return MaterialPaintAttributeStatus::Ok;
    }
    return MaterialPaintAttributeStatus::TypeMismatch;
  }

  if (!attrs.add<float>(attr_name, bke::AttrDomain::Point, bke::AttributeInitDefaultValue())) {
    return MaterialPaintAttributeStatus::CreationFailed;
  }

  if (r_created) {
    *r_created = true;
  }
  return MaterialPaintAttributeStatus::Ok;
}

MaterialPaintAttributeStatus BKE_paint_mesh_material_color_attribute_ensure(
    Mesh &mesh, const eMaterialPaintChannel channel, bool *r_created)
{
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(channel);
  BLI_assert(info.is_color);
  /* Each color channel owns its attribute; using Base Color's name for every one of them would
   * silently make separate channels share (and overwrite) the same storage. */
  const StringRef attr_name = info.attribute_name;

  bool created = false;
  const MaterialPaintAttributeStatus status = BKE_paint_mesh_material_color_attribute_ensure_named(
      mesh, attr_name, &created);

  if (created && channel == PAINT_MATERIAL_CHANNEL_BASE_COLOR) {
    /* Only Base Color is the mesh's color: making a secondary color channel the active/default
     * color attribute would redirect vertex color display and rendering to it. */
    BKE_id_attributes_active_color_set(&mesh.id, attr_name);
    BKE_id_attributes_default_color_set(&mesh.id, attr_name);
  }

  if (r_created) {
    *r_created = created;
  }
  return status;
}

MaterialPaintAttributeStatus BKE_paint_mesh_material_color_attribute_ensure_named(
    Mesh &mesh, const StringRef attribute_name, bool *r_created)
{
  if (r_created) {
    *r_created = false;
  }
  if (attribute_name.is_empty()) {
    return MaterialPaintAttributeStatus::InvalidName;
  }

  bke::MutableAttributeAccessor attrs = mesh.attributes_for_write();

  if (attrs.contains(attribute_name)) {
    const std::optional<bke::AttributeMetaData> meta_data = attrs.lookup_meta_data(attribute_name);
    /* Color attributes are commonly authored on the Corner domain (e.g. the default vertex paint
     * workflow); painting itself supports either domain via #color::color_vert_get/set, so this
     * must accept both instead of rejecting an existing Corner-domain "Color" attribute. */
    if (bke::mesh::is_color_attribute(meta_data)) {
      return MaterialPaintAttributeStatus::Ok;
    }
    return MaterialPaintAttributeStatus::TypeMismatch;
  }

  if (!attrs.add(attribute_name,
                 bke::AttrDomain::Point,
                 bke::AttrType::ColorFloat,
                 bke::AttributeInitDefaultValue()))
  {
    return MaterialPaintAttributeStatus::CreationFailed;
  }

  if (r_created) {
    *r_created = true;
  }
  return MaterialPaintAttributeStatus::Ok;
}

const char *BKE_paint_material_attribute_status_message(const MaterialPaintAttributeStatus status)
{
  switch (status) {
    case MaterialPaintAttributeStatus::Ok:
      return "";
    case MaterialPaintAttributeStatus::TypeMismatch:
      return N_("An attribute of that name already exists with an incompatible type or domain");
    case MaterialPaintAttributeStatus::InvalidName:
      return N_("Material paint channel has no attribute name set");
    case MaterialPaintAttributeStatus::CreationFailed:
      return N_("Could not create the material paint attribute");
  }
  return "";
}

/** \} */

}  // namespace blender
