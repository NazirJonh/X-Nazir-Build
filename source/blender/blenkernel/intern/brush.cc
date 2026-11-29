/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 */
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <functional>
#include <optional>

#include "MEM_guardedalloc.h"

/* Allow using deprecated functionality for .blend file I/O. */
#define DNA_DEPRECATED_ALLOW

#include "DNA_ID.h"
#include "DNA_brush_types.h"
#include "DNA_material_types.h"
#include "DNA_scene_types.h"

#include "BLI_function_ref.hh"
#include "BLI_index_range.hh"
#include "BLI_listbase.h"
#include "BLI_math_base.hh"
#include "BLI_math_color.h"
#include "BLI_math_vector.h"
#include "BLI_math_vector_types.hh"
#include "BLI_rand.h"
#include "BLI_set.hh"

#include "BLT_translation.hh"

#include "BKE_asset.hh"
#include "BKE_bpath.hh"
#include "BKE_brush.hh"
#include "BKE_brush_material_correction.hh"
#include "BKE_brush_mask_correction.hh"
#include "BKE_colorband.hh"
#include "BKE_colortools.hh"
#include "BKE_grease_pencil.hh"
#include "BKE_idprop.hh"
#include "BKE_idtype.hh"
#include "BKE_image.hh"
#include "BKE_lib_id.hh"
#include "BKE_lib_query.hh"
#include "BKE_lib_remap.hh"
#include "BKE_main.hh"
#include "BKE_material.hh"
#include "BKE_paint.hh"
#include "BKE_paint_material_resolve.hh"
#include "BKE_paint_material_sync.hh"
#include "BKE_paint_types.hh"
#include "BKE_preview_image.hh"
#include "BKE_texture.h"

#include "IMB_colormanagement.hh"
#include "IMB_imbuf.hh"
#include "IMB_imbuf_types.hh"
#include "IMB_interp.hh"

#include "PRF_profile.hh"

#include "RE_texture.h" /* RE_texture_evaluate */

#include "BLO_read_write.hh"

namespace blender {

static void brush_init_data(ID *id)
{
  Brush *brush = reinterpret_cast<Brush *>(id);
  INIT_DEFAULT_STRUCT_AFTER(brush, id);

  /* enable fake user by default */
  id_fake_user_set(&brush->id);

  /* the default alpha falloff curve */
  BKE_brush_curve_preset(brush, CURVE_PRESET_SMOOTH);

  brush->curve_rand_hue = BKE_paint_default_curve();
  brush->curve_rand_saturation = BKE_paint_default_curve();
  brush->curve_rand_value = BKE_paint_default_curve();

  brush->curve_size = BKE_paint_default_curve();
  brush->curve_strength = BKE_paint_default_curve();
  brush->curve_jitter = BKE_paint_default_curve();
}

/**
 * Give every channel of \a material_paint its own correction.
 *
 * Call it right after the shallow copy that produced \a material_paint: the pointers it holds are
 * then shared with the other owner, and this replaces each of them with an independent copy. It
 * assumes ownership of what it replaces, so calling it on a value that is not a fresh shallow copy
 * would leak.
 */
static void material_paint_corrections_deep_copy(BrushMaterialPaint &material_paint)
{
  for (BrushMaterialPaintChannel &channel : material_paint.channels) {
    if (channel.correction != nullptr) {
      const BrushMaterialPaintCorrection *src = channel.correction;
      channel.correction = MEM_new<BrushMaterialPaintCorrection>(
          __func__, dna::shallow_copy(*src));
      channel.correction->curve = BKE_curvemapping_copy(src->curve);
    }
  }
}

/** Releases every correction owned by \a material_paint, leaving the channels pointing at null. */
static void material_paint_corrections_free(BrushMaterialPaint &material_paint)
{
  for (BrushMaterialPaintChannel &channel : material_paint.channels) {
    if (channel.correction != nullptr) {
      BKE_curvemapping_free(channel.correction->curve);
    }
    MEM_SAFE_DELETE(channel.correction);
  }
}

static void brush_copy_data(Main * /*bmain*/,
                            std::optional<Library *> /*owner_library*/,
                            ID *id_dst,
                            const ID *id_src,
                            const int flag)
{
  Brush *brush_dst = reinterpret_cast<Brush *>(id_dst);
  const Brush *brush_src = reinterpret_cast<const Brush *>(id_src);

  if ((flag & LIB_ID_COPY_NO_PREVIEW) == 0) {
    BKE_previewimg_id_copy(&brush_dst->id, &brush_src->id);
  }
  else {
    brush_dst->preview = nullptr;
  }

  brush_dst->curve_distance_falloff = BKE_curvemapping_copy(brush_src->curve_distance_falloff);
  brush_dst->automasking_cavity_curve = BKE_curvemapping_copy(brush_src->automasking_cavity_curve);

  brush_dst->curve_rand_hue = BKE_curvemapping_copy(brush_src->curve_rand_hue);
  brush_dst->curve_rand_saturation = BKE_curvemapping_copy(brush_src->curve_rand_saturation);
  brush_dst->curve_rand_value = BKE_curvemapping_copy(brush_src->curve_rand_value);

  brush_dst->curve_size = BKE_curvemapping_copy(brush_src->curve_size);
  brush_dst->curve_strength = BKE_curvemapping_copy(brush_src->curve_strength);
  brush_dst->curve_jitter = BKE_curvemapping_copy(brush_src->curve_jitter);

  if (brush_src->gpencil_settings != nullptr) {
    brush_dst->gpencil_settings = MEM_new<BrushGpencilSettings>(
        __func__, dna::shallow_copy(*(brush_src->gpencil_settings)));
    brush_dst->gpencil_settings->curve_sensitivity = BKE_curvemapping_copy(
        brush_src->gpencil_settings->curve_sensitivity);
    brush_dst->gpencil_settings->curve_strength = BKE_curvemapping_copy(
        brush_src->gpencil_settings->curve_strength);
    brush_dst->gpencil_settings->curve_jitter = BKE_curvemapping_copy(
        brush_src->gpencil_settings->curve_jitter);

    brush_dst->gpencil_settings->curve_rand_pressure = BKE_curvemapping_copy(
        brush_src->gpencil_settings->curve_rand_pressure);
    brush_dst->gpencil_settings->curve_rand_strength = BKE_curvemapping_copy(
        brush_src->gpencil_settings->curve_rand_strength);
    brush_dst->gpencil_settings->curve_rand_uv = BKE_curvemapping_copy(
        brush_src->gpencil_settings->curve_rand_uv);
    brush_dst->gpencil_settings->curve_rand_hue = BKE_curvemapping_copy(
        brush_src->gpencil_settings->curve_rand_hue);
    brush_dst->gpencil_settings->curve_rand_saturation = BKE_curvemapping_copy(
        brush_src->gpencil_settings->curve_rand_saturation);
    brush_dst->gpencil_settings->curve_rand_value = BKE_curvemapping_copy(
        brush_src->gpencil_settings->curve_rand_value);
  }
  if (brush_src->curves_sculpt_settings != nullptr) {
    brush_dst->curves_sculpt_settings = MEM_new<BrushCurvesSculptSettings>(
        __func__, *(brush_src->curves_sculpt_settings));
    brush_dst->curves_sculpt_settings->curve_parameter_falloff = BKE_curvemapping_copy(
        brush_src->curves_sculpt_settings->curve_parameter_falloff);
  }
  if (brush_src->material_paint != nullptr) {
    brush_dst->material_paint = MEM_new<BrushMaterialPaint>(
        __func__, dna::shallow_copy(*(brush_src->material_paint)));
    /* A duplicate is a brush of the user's own, not "the" default Mask brush: if it kept the flag,
     * #BKE_brush_material_mask_ensure could pick the copy over the original and Reset would stop
     * being deterministic. Only this ID copy clears it; the preset snapshot/apply path goes
     * through #BKE_brush_material_paint_copy_into and must keep the flag of its own brush. */
    brush_dst->material_paint->mask_flag &= char(~BRUSH_MATERIAL_PAINT_MASK_DEFAULT_BRUSH);
    /* Channel corrections are heap payloads the shallow copy above shares; give each channel its
     * own, like the curves further up. */
    material_paint_corrections_deep_copy(*brush_dst->material_paint);
  }
  if (brush_src->mesh_automasking_settings != nullptr) {
    brush_dst->mesh_automasking_settings = MEM_new<MeshAutomaskingSettings>(
        __func__, dna::shallow_copy(*(brush_src->mesh_automasking_settings)));
    brush_dst->mesh_automasking_settings->cavity_curve = BKE_curvemapping_copy(
        brush_src->mesh_automasking_settings->cavity_curve);

    /* The "operator" level cavity curve is never used for the brush. Ensure it is nullptr */
    brush_dst->mesh_automasking_settings->cavity_curve_op = nullptr;
  }

  /* enable fake user by default */
  id_fake_user_set(&brush_dst->id);

  /* The Mask correction and its curve are heap payloads owned by the brush; the ID copy above
   * shares the pointer, so give the duplicate its own. */
  brush_dst->mask_correction = BKE_brush_mask_correction_copy(brush_src->mask_correction);

  /* Deep-copy the Curve Patch texture list. The `Tex` user counts inside it are handled
   * generically by `brush_foreach_id()` during the copy, so nothing here calls `id_us_plus()`. */
  BLI_duplicatelist(&brush_dst->curve_patch.texture_slots, &brush_src->curve_patch.texture_slots);
}

static void brush_free_data(ID *id)
{
  Brush *brush = reinterpret_cast<Brush *>(id);
  BKE_curvemapping_free(brush->curve_distance_falloff);
  BKE_curvemapping_free(brush->automasking_cavity_curve);

  BKE_curvemapping_free(brush->curve_rand_hue);
  BKE_curvemapping_free(brush->curve_rand_saturation);
  BKE_curvemapping_free(brush->curve_rand_value);

  BKE_curvemapping_free(brush->curve_size);
  BKE_curvemapping_free(brush->curve_strength);
  BKE_curvemapping_free(brush->curve_jitter);

  if (brush->gpencil_settings != nullptr) {
    BKE_curvemapping_free(brush->gpencil_settings->curve_sensitivity);
    BKE_curvemapping_free(brush->gpencil_settings->curve_strength);
    BKE_curvemapping_free(brush->gpencil_settings->curve_jitter);

    BKE_curvemapping_free(brush->gpencil_settings->curve_rand_pressure);
    BKE_curvemapping_free(brush->gpencil_settings->curve_rand_strength);
    BKE_curvemapping_free(brush->gpencil_settings->curve_rand_uv);
    BKE_curvemapping_free(brush->gpencil_settings->curve_rand_hue);
    BKE_curvemapping_free(brush->gpencil_settings->curve_rand_saturation);
    BKE_curvemapping_free(brush->gpencil_settings->curve_rand_value);

    MEM_SAFE_DELETE(brush->gpencil_settings);
  }
  if (brush->curves_sculpt_settings != nullptr) {
    BKE_curvemapping_free(brush->curves_sculpt_settings->curve_parameter_falloff);
    MEM_delete(brush->curves_sculpt_settings);
  }
  if (brush->material_paint != nullptr) {
    material_paint_corrections_free(*brush->material_paint);
  }
  MEM_SAFE_DELETE(brush->material_paint);
  BKE_brush_mask_correction_delete(*brush);
  if (brush->mesh_automasking_settings != nullptr) {
    BKE_curvemapping_free(brush->mesh_automasking_settings->cavity_curve);
    MEM_delete(brush->mesh_automasking_settings);
  }

  MEM_SAFE_DELETE(brush->gradient);

  BKE_previewimg_id_free(&brush->id);

  BLI_freelistN(&brush->curve_patch.texture_slots);
}

static void brush_make_local(Main *bmain, ID *id, const int flags)
{
  if (!ID_IS_LINKED(id)) {
    return;
  }

  Brush *brush = reinterpret_cast<Brush *>(id);
  const bool lib_local = (flags & LIB_ID_MAKELOCAL_FULL_LIBRARY) != 0;

  bool force_local, force_copy;
  BKE_lib_id_make_local_generic_action_define(bmain, id, flags, &force_local, &force_copy);

  if (force_local) {
    BKE_lib_id_clear_library_data(bmain, &brush->id, flags);
    BKE_lib_id_expand_local(bmain, &brush->id, flags);

    /* enable fake user by default */
    id_fake_user_set(&brush->id);
  }
  else if (force_copy) {
    Brush *brush_new = reinterpret_cast<Brush *>(
        BKE_id_copy(bmain, &brush->id)); /* Ensures FAKE_USER is set */

    id_us_min(&brush_new->id);

    BLI_assert(brush_new->id.flag & ID_FLAG_FAKEUSER);
    BLI_assert(brush_new->id.us == 1);

    /* Setting `newid` is mandatory for complex #make_lib_local logic. */
    ID_NEW_SET(brush, brush_new);

    if (!lib_local) {
      BKE_libblock_remap(bmain, brush, brush_new, ID_REMAP_SKIP_INDIRECT_USAGE);
    }
  }
}

static void brush_foreach_id(ID *id, LibraryForeachIDData *data)
{
  Brush *brush = reinterpret_cast<Brush *>(id);

  BKE_LIB_FOREACHID_PROCESS_IDSUPER(data, brush->paint_curve, IDWALK_CB_USER);
  if (brush->gpencil_settings) {
    BKE_LIB_FOREACHID_PROCESS_IDSUPER(data, brush->gpencil_settings->material, IDWALK_CB_USER);
    BKE_LIB_FOREACHID_PROCESS_IDSUPER(data, brush->gpencil_settings->material_alt, IDWALK_CB_USER);
  }
  /* Registered directly rather than through `BKE_texture_mtex_foreach_id()`: that wrapper exists
   * for the shared `MTex` struct, while these are plain `Tex` pointers owned by the brush. This is
   * what gives them user counts, library override and ID remapping -- brush copy and free rely on
   * it. */
  BKE_LIB_FOREACHID_PROCESS_IDSUPER(data, brush->curve_patch.tex_start, IDWALK_CB_USER);
  BKE_LIB_FOREACHID_PROCESS_IDSUPER(data, brush->curve_patch.tex_middle, IDWALK_CB_USER);
  BKE_LIB_FOREACHID_PROCESS_IDSUPER(data, brush->curve_patch.tex_end, IDWALK_CB_USER);
  for (BrushCurvePatchTextureSlot &slot : brush->curve_patch.texture_slots) {
    BKE_LIB_FOREACHID_PROCESS_IDSUPER(data, slot.tex, IDWALK_CB_USER);
    BKE_LIB_FOREACHID_PROCESS_IDSUPER(data, slot.material, IDWALK_CB_USER);
    /* The PBR slot's channel images are ID references like its texture: the list holds a user on
     * every non-null entry, and remapping / library overrides / unused-data purging must see them.
     * A non-PBR slot keeps its channel images null, so this walks 18 nulls -- cheap enough to not
     * branch on the kind here. */
    for (BrushCurvePatchSlotChannel &channel : slot.channels) {
      BKE_LIB_FOREACHID_PROCESS_IDSUPER(data, channel.image, IDWALK_CB_USER);
    }
  }

  BKE_LIB_FOREACHID_PROCESS_FUNCTION_CALL(data, BKE_texture_mtex_foreach_id(data, &brush->mtex));
  BKE_LIB_FOREACHID_PROCESS_FUNCTION_CALL(data,
                                          BKE_texture_mtex_foreach_id(data, &brush->mask_mtex));
  BKE_LIB_FOREACHID_PROCESS_FUNCTION_CALL(
      data, BKE_texture_mtex_foreach_id(data, &brush->face_set_color_mtex));
  /* Each channel owns its own source texture; without this the user count is never updated and
   * remapping, library overrides and unused-data purging all miss them. */
  if (brush->material_paint) {
    for (int i = 0; i < PAINT_MATERIAL_CHANNEL_NUM; i++) {
      BKE_LIB_FOREACHID_PROCESS_FUNCTION_CALL(
          data,
          BKE_texture_mtex_foreach_id(data, &brush->material_paint->channels[i].source_mtex));
    }
    /* The source materials are ID references like any channel texture: without this the user
     * count is never updated and remapping, library overrides and unused-data purging all miss
     * them. */
    BKE_LIB_FOREACHID_PROCESS_IDSUPER(data, brush->material_paint->source_material, IDWALK_CB_USER);
    BKE_LIB_FOREACHID_PROCESS_IDSUPER(
        data, brush->material_paint->source_layer_owner, IDWALK_CB_USER);
  }
}

/* -------------------------------------------------------------------- */
/** \name Brush textures unsharing
 * \{ */

/** Call \a callback for every `Tex` slot pointer the brush holds: the brush, mask and face-set
 * textures, the Curve Patch zone and stamp-list textures, and the PBR channel sources (plus the
 * shared mapping slot, whose `Tex` stays null but is walked the way its readers do). Keep this in
 * sync with #brush_foreach_id above, which walks the same slots for user counts, remapping and
 * library overrides: a new `Tex` field on the brush has to be added to both, or the new slot
 * either loses its user count (#brush_foreach_id) or keeps sharing a `Tex` after a copy
 * (#BKE_brush_textures_unshare). */
static void brush_tex_slots_foreach(Brush &brush, FunctionRef<void(Tex *&tex)> callback)
{
  callback(brush.mtex.tex);
  callback(brush.mask_mtex.tex);
  callback(brush.face_set_color_mtex.tex);
  callback(brush.curve_patch.tex_start);
  callback(brush.curve_patch.tex_middle);
  callback(brush.curve_patch.tex_end);
  for (BrushCurvePatchTextureSlot &slot : brush.curve_patch.texture_slots) {
    callback(slot.tex);
  }
  if (brush.material_paint != nullptr) {
    for (BrushMaterialPaintChannel &channel : brush.material_paint->channels) {
      callback(channel.source_mtex.tex);
    }
    callback(brush.material_paint->shared_source_mapping.tex);
  }
}

/** Replace \a tex by a private copy when another owner uses it too. #BKE_id_copy leaves the copy
 * one user, which is the slot's; the slot's user on the shared original is dropped. #ID_REAL_USERS
 * folds the fake user out of #ID::us (#id_fake_user_set counts the fake user in), so a fake-user
 * texture reads exactly as shared as it is. */
static void brush_tex_unshare(Main &bmain, Tex *&tex)
{
  if (tex == nullptr || ID_REAL_USERS(&tex->id) <= 1) {
    return;
  }
  Tex *copy = id_cast<Tex *>(BKE_id_copy(&bmain, &tex->id));
  if (copy == nullptr) {
    return;
  }
  id_us_min(&tex->id);
  tex = copy;
}

void BKE_brush_textures_unshare(Main &bmain, Brush &brush)
{
  brush_tex_slots_foreach(brush, [&](Tex *&tex) { brush_tex_unshare(bmain, tex); });
}

/** \} */

static void brush_foreach_working_space_color(ID *id, const IDTypeForeachColorFunctionCallback &fn)
{
  Brush *brush = reinterpret_cast<Brush *>(id);

  fn.single(brush->color);
  fn.single(brush->secondary_color);
  if (brush->gradient) {
    BKE_colorband_foreach_working_space_color(brush->gradient, fn);
  }

  BKE_brush_color_sync_legacy(brush);
}

static void brush_blend_write(BlendWriter *writer, ID *id, const void *id_address)
{
  Brush *brush = reinterpret_cast<Brush *>(id);

  writer->write_id_struct(id_address, brush);
  BKE_id_blend_write(writer, &brush->id);

  if (brush->curve_distance_falloff) {
    BKE_curvemapping_blend_write(writer, brush->curve_distance_falloff);
  }

  if (brush->automasking_cavity_curve) {
    BKE_curvemapping_blend_write(writer, brush->automasking_cavity_curve);
  }

  if (brush->curve_rand_hue) {
    BKE_curvemapping_blend_write(writer, brush->curve_rand_hue);
  }
  if (brush->curve_rand_saturation) {
    BKE_curvemapping_blend_write(writer, brush->curve_rand_saturation);
  }
  if (brush->curve_rand_value) {
    BKE_curvemapping_blend_write(writer, brush->curve_rand_value);
  }

  if (brush->curve_size) {
    BKE_curvemapping_blend_write(writer, brush->curve_size);
  }
  if (brush->curve_strength) {
    BKE_curvemapping_blend_write(writer, brush->curve_strength);
  }
  if (brush->curve_jitter) {
    BKE_curvemapping_blend_write(writer, brush->curve_jitter);
  }

  if (brush->gpencil_settings) {
    writer->write_struct(brush->gpencil_settings);

    if (brush->gpencil_settings->curve_sensitivity) {
      BKE_curvemapping_blend_write(writer, brush->gpencil_settings->curve_sensitivity);
    }
    if (brush->gpencil_settings->curve_strength) {
      BKE_curvemapping_blend_write(writer, brush->gpencil_settings->curve_strength);
    }
    if (brush->gpencil_settings->curve_jitter) {
      BKE_curvemapping_blend_write(writer, brush->gpencil_settings->curve_jitter);
    }
    if (brush->gpencil_settings->curve_rand_pressure) {
      BKE_curvemapping_blend_write(writer, brush->gpencil_settings->curve_rand_pressure);
    }
    if (brush->gpencil_settings->curve_rand_strength) {
      BKE_curvemapping_blend_write(writer, brush->gpencil_settings->curve_rand_strength);
    }
    if (brush->gpencil_settings->curve_rand_uv) {
      BKE_curvemapping_blend_write(writer, brush->gpencil_settings->curve_rand_uv);
    }
    if (brush->gpencil_settings->curve_rand_hue) {
      BKE_curvemapping_blend_write(writer, brush->gpencil_settings->curve_rand_hue);
    }
    if (brush->gpencil_settings->curve_rand_saturation) {
      BKE_curvemapping_blend_write(writer, brush->gpencil_settings->curve_rand_saturation);
    }
    if (brush->gpencil_settings->curve_rand_value) {
      BKE_curvemapping_blend_write(writer, brush->gpencil_settings->curve_rand_value);
    }
  }
  if (brush->curves_sculpt_settings) {
    writer->write_struct(brush->curves_sculpt_settings);
    BKE_curvemapping_blend_write(writer, brush->curves_sculpt_settings->curve_parameter_falloff);
  }
  if (brush->material_paint) {
    if (BKE_brush_is_material_mask_default(*brush) ||
        brush->material_paint->mask_source == BRUSH_MATERIAL_PAINT_MASK_SOURCE_ALPHA)
    {
      writer->write_struct(brush->material_paint);
    }
    else {
      /* Only the default Mask brush may persist a Mask source. On any other brush (an asset used
       * as the Mask brush) the choice lives in the scene's #PaintMaterialBrushPreset, so saving the
       * brush or exporting it as an asset never turns it into a Mask brush by accident. */
      BrushMaterialPaint material_paint_copy = dna::shallow_copy(*brush->material_paint);
      material_paint_copy.mask_source = BRUSH_MATERIAL_PAINT_MASK_SOURCE_ALPHA;
      writer->write_struct_at_address(brush->material_paint, &material_paint_copy);
    }
    /* After the parent struct, matching #brush_blend_read_data and #scene_blend_write: the reader
     * takes the parent first and the corrections right after it. */
    BKE_brush_material_paint_corrections_blend_write(writer, *brush->material_paint);
  }
  if (brush->mesh_automasking_settings) {
    writer->write_struct(brush->mesh_automasking_settings);
    BKE_curvemapping_blend_write(writer, brush->mesh_automasking_settings->cavity_curve);
  }

  if (brush->gradient) {
    writer->write_struct(brush->gradient);
  }

  BKE_previewimg_blend_write(writer, brush->preview);

  BKE_brush_mask_correction_blend_write(writer, *brush);

  writer->write_struct_list(&brush->curve_patch.texture_slots);
}

static void brush_blend_read_data(BlendDataReader *reader, ID *id)
{
  Brush *brush = reinterpret_cast<Brush *>(id);

  /* Falloff curve. */
  BLO_read_struct(reader, CurveMapping, &brush->curve_distance_falloff);

  BLO_read_struct(reader, ColorBand, &brush->gradient);

  if (brush->curve_distance_falloff) {
    BKE_curvemapping_blend_read(reader, brush->curve_distance_falloff);
  }
  else {
    BKE_brush_curve_preset(brush, CURVE_PRESET_SHARP);
  }

  BLO_read_struct(reader, CurveMapping, &brush->automasking_cavity_curve);
  if (brush->automasking_cavity_curve) {
    BKE_curvemapping_blend_read(reader, brush->automasking_cavity_curve);
  }
  else {
    brush->automasking_cavity_curve = BKE_sculpt_default_cavity_curve();
  }

  BLO_read_struct(reader, CurveMapping, &brush->curve_rand_hue);
  if (brush->curve_rand_hue) {
    BKE_curvemapping_blend_read(reader, brush->curve_rand_hue);
  }
  else {
    brush->curve_rand_hue = BKE_paint_default_curve();
  }

  BLO_read_struct(reader, CurveMapping, &brush->curve_rand_saturation);
  if (brush->curve_rand_saturation) {
    BKE_curvemapping_blend_read(reader, brush->curve_rand_saturation);
  }
  else {
    brush->curve_rand_saturation = BKE_paint_default_curve();
  }

  BLO_read_struct(reader, CurveMapping, &brush->curve_rand_value);
  if (brush->curve_rand_value) {
    BKE_curvemapping_blend_read(reader, brush->curve_rand_value);
  }
  else {
    brush->curve_rand_value = BKE_paint_default_curve();
  }

  BLO_read_struct(reader, CurveMapping, &brush->curve_size);
  if (brush->curve_size) {
    BKE_curvemapping_blend_read(reader, brush->curve_size);
  }
  else {
    brush->curve_size = BKE_paint_default_curve();
  }

  BLO_read_struct(reader, CurveMapping, &brush->curve_strength);
  if (brush->curve_strength) {
    BKE_curvemapping_blend_read(reader, brush->curve_strength);
  }
  else {
    brush->curve_strength = BKE_paint_default_curve();
  }

  BLO_read_struct(reader, CurveMapping, &brush->curve_jitter);
  if (brush->curve_jitter) {
    BKE_curvemapping_blend_read(reader, brush->curve_jitter);
  }
  else {
    brush->curve_jitter = BKE_paint_default_curve();
  }

  /* grease pencil */
  BLO_read_struct(reader, BrushGpencilSettings, &brush->gpencil_settings);
  if (brush->gpencil_settings != nullptr) {
    BLO_read_struct(reader, CurveMapping, &brush->gpencil_settings->curve_sensitivity);
    BLO_read_struct(reader, CurveMapping, &brush->gpencil_settings->curve_strength);
    BLO_read_struct(reader, CurveMapping, &brush->gpencil_settings->curve_jitter);

    BLO_read_struct(reader, CurveMapping, &brush->gpencil_settings->curve_rand_pressure);
    BLO_read_struct(reader, CurveMapping, &brush->gpencil_settings->curve_rand_strength);
    BLO_read_struct(reader, CurveMapping, &brush->gpencil_settings->curve_rand_uv);
    BLO_read_struct(reader, CurveMapping, &brush->gpencil_settings->curve_rand_hue);
    BLO_read_struct(reader, CurveMapping, &brush->gpencil_settings->curve_rand_saturation);
    BLO_read_struct(reader, CurveMapping, &brush->gpencil_settings->curve_rand_value);

    if (brush->gpencil_settings->curve_sensitivity) {
      BKE_curvemapping_blend_read(reader, brush->gpencil_settings->curve_sensitivity);
    }

    if (brush->gpencil_settings->curve_strength) {
      BKE_curvemapping_blend_read(reader, brush->gpencil_settings->curve_strength);
    }

    if (brush->gpencil_settings->curve_jitter) {
      BKE_curvemapping_blend_read(reader, brush->gpencil_settings->curve_jitter);
    }

    if (brush->gpencil_settings->curve_rand_pressure) {
      BKE_curvemapping_blend_read(reader, brush->gpencil_settings->curve_rand_pressure);
    }

    if (brush->gpencil_settings->curve_rand_strength) {
      BKE_curvemapping_blend_read(reader, brush->gpencil_settings->curve_rand_strength);
    }

    if (brush->gpencil_settings->curve_rand_uv) {
      BKE_curvemapping_blend_read(reader, brush->gpencil_settings->curve_rand_uv);
    }

    if (brush->gpencil_settings->curve_rand_hue) {
      BKE_curvemapping_blend_read(reader, brush->gpencil_settings->curve_rand_hue);
    }

    if (brush->gpencil_settings->curve_rand_saturation) {
      BKE_curvemapping_blend_read(reader, brush->gpencil_settings->curve_rand_saturation);
    }

    if (brush->gpencil_settings->curve_rand_value) {
      BKE_curvemapping_blend_read(reader, brush->gpencil_settings->curve_rand_value);
    }
  }

  BLO_read_struct(reader, BrushCurvesSculptSettings, &brush->curves_sculpt_settings);
  if (brush->curves_sculpt_settings) {
    BLO_read_struct(reader, CurveMapping, &brush->curves_sculpt_settings->curve_parameter_falloff);
    if (brush->curves_sculpt_settings->curve_parameter_falloff) {
      BKE_curvemapping_blend_read(reader, brush->curves_sculpt_settings->curve_parameter_falloff);
    }
  }

  BLO_read_struct(reader, BrushMaterialPaint, &brush->material_paint);
  if (brush->material_paint) {
    BKE_brush_material_paint_corrections_blend_read(reader, *brush->material_paint);
  }

  BLO_read_struct(reader, MeshAutomaskingSettings, &brush->mesh_automasking_settings);
  if (brush->mesh_automasking_settings) {
    BLO_read_struct(reader, CurveMapping, &brush->mesh_automasking_settings->cavity_curve);
    if (brush->mesh_automasking_settings->cavity_curve) {
      BKE_curvemapping_blend_read(reader, brush->mesh_automasking_settings->cavity_curve);
    }

    /* The "operator" level curve is never used on the brush, ensure it is nullptr */
    brush->mesh_automasking_settings->cavity_curve_op = nullptr;
  }

  BLO_read_struct(reader, PreviewImage, &brush->preview);
  BKE_previewimg_blend_read(reader, brush->preview);

  BKE_brush_mask_correction_blend_read(reader, *brush);

  brush->has_unsaved_changes = false;

  /* The `Tex` pointers inside are resolved automatically through `brush_foreach_id()`, so there is
   * nothing for `brush_blend_read_after_liblink()` to do here. */
  BLO_read_struct_list(reader, BrushCurvePatchTextureSlot, &brush->curve_patch.texture_slots);
  /* Files written before `bake_size` existed read it as zero, which is not an RNA enum value (the
   * UI would show an empty entry), so normalize it to the DNA default here. */
  for (BrushCurvePatchTextureSlot &slot : brush->curve_patch.texture_slots) {
    if (slot.bake_size <= 0) {
      slot.bake_size = 2048;
    }
  }
}

static void brush_blend_read_after_liblink(BlendLibReader * /*reader*/, ID *id)
{
  Brush *brush = reinterpret_cast<Brush *>(id);

  /* Update brush settings depending on availability of other IDs. */
  if (brush->gpencil_settings != nullptr) {
    if (brush->gpencil_settings->flag & GP_BRUSH_MATERIAL_PINNED) {
      if (!brush->gpencil_settings->material) {
        brush->gpencil_settings->flag &= ~GP_BRUSH_MATERIAL_PINNED;
      }
    }
    else {
      brush->gpencil_settings->material = nullptr;
    }
  }
}

static void brush_asset_metadata_ensure(void *asset_ptr, AssetMetaData *asset_data)
{
  using namespace blender::bke;

  Brush *brush = reinterpret_cast<Brush *>(asset_ptr);
  BLI_assert(GS(brush->id.name) == ID_BR);

  /* Most names copied from brush RNA (not all are available there though). */
  constexpr std::array mode_map{
      std::tuple{"use_paint_sculpt", OB_MODE_SCULPT, blender::bke::brush::sculpt_brush_type_asset_key},
      std::tuple{"use_paint_vertex", OB_MODE_VERTEX_PAINT, "vertex_brush_type"},
      std::tuple{"use_paint_weight", OB_MODE_WEIGHT_PAINT, "weight_brush_type"},
      std::tuple{"use_paint_image", OB_MODE_TEXTURE_PAINT, "image_brush_type"},
      /* Sculpt UVs in the image editor while in edit mode. */
      std::tuple{"use_paint_uv_sculpt", OB_MODE_EDIT, "image_brush_type"},
      std::tuple{"use_paint_grease_pencil", OB_MODE_PAINT_GREASE_PENCIL, "gpencil_brush_type"},
      /* Note: Not defined in brush RNA, own name. */
      std::tuple{
          "use_sculpt_grease_pencil", OB_MODE_SCULPT_GREASE_PENCIL, "gpencil_sculpt_brush_type"},
      std::tuple{
          "use_vertex_grease_pencil", OB_MODE_VERTEX_GREASE_PENCIL, "gpencil_vertex_brush_type"},
      std::tuple{"use_weight_gpencil", OB_MODE_WEIGHT_GREASE_PENCIL, "gpencil_weight_brush_type"},
      std::tuple{"use_paint_sculpt_curves", OB_MODE_SCULPT_CURVES, "curves_sculpt_brush_type"},
  };

  for (const auto &[prop_name, mode, tool_prop_name] : mode_map) {
    /* Only add booleans for supported modes. */
    if (!(brush->ob_mode & mode)) {
      continue;
    }
    auto mode_property = idprop::create_bool(prop_name, true);
    BKE_asset_metadata_idprop_ensure(asset_data, mode_property.release());

    if (std::optional<int> brush_tool = BKE_paint_get_brush_type_from_obmode(brush, mode)) {
      auto type_property = idprop::create(tool_prop_name, *brush_tool);
      BKE_asset_metadata_idprop_ensure(asset_data, type_property.release());
    }
    else {
      BLI_assert_unreachable();
    }
  }
}

static AssetTypeInfo AssetType_BR = {
    /*pre_save_fn*/ brush_asset_metadata_ensure,
    /*on_mark_asset_fn*/ brush_asset_metadata_ensure,
};

IDTypeInfo IDType_ID_BR = {
    .id_code = Brush::id_type,
    .id_filter = FILTER_ID_BR,
    .dependencies_id_types = (FILTER_ID_IM | FILTER_ID_PC | FILTER_ID_TE | FILTER_ID_MA),
    .main_listbase_index = INDEX_ID_BR,
    .struct_size = sizeof(Brush),
    .name = "Brush",
    .name_plural = N_("brushes"),
    .translation_context = BLT_I18NCONTEXT_ID_BRUSH,
    .flags = IDTYPE_FLAGS_NO_ANIMDATA | IDTYPE_FLAGS_NO_MEMFILE_UNDO,
    .asset_type_info = &AssetType_BR,

    .init_data = brush_init_data,
    .copy_data = brush_copy_data,
    .free_data = brush_free_data,
    .make_local = brush_make_local,
    .foreach_id = brush_foreach_id,
    .foreach_cache = nullptr,
    .foreach_path = nullptr,
    .foreach_working_space_color = brush_foreach_working_space_color,
    .owner_pointer_get = nullptr,

    .blend_write = brush_blend_write,
    .blend_read_data = brush_blend_read_data,
    .blend_read_after_liblink = brush_blend_read_after_liblink,

    .blend_read_undo_preserve = nullptr,

    .lib_override_apply_post = nullptr,
};

static RNG *brush_rng;

void BKE_brush_system_init()
{
  brush_rng = BLI_rng_new(0);
  BLI_rng_srandom(brush_rng, 31415682);
  /* The spatial Mask cache is BKE-owned; make sure a restart does not inherit entries from a
   * previous context. */
  BKE_brush_mask_correction_cache_clear();
}

void BKE_brush_system_exit()
{
  /* Clear before the RNG early-out: the cache's static buffers must not outlive the guarded
   * allocator even in a headless context that never created the RNG. */
  BKE_brush_mask_correction_cache_clear();
  /* The preview window's stamp is session-static state like the cache, so it must go down with the
   * brush data it refers to. */
  BKE_paint_correction_preview_clear();
  if (brush_rng == nullptr) {
    return;
  }
  BLI_rng_free(brush_rng);
  brush_rng = nullptr;
}

static void brush_defaults(Brush *brush)
{
  const Brush brush_def = {};

#define FROM_DEFAULT(member) \
  memcpy((void *)&brush->member, (void *)&brush_def.member, sizeof(brush->member))
#define FROM_DEFAULT_PTR(member) memcpy(brush->member, brush_def.member, sizeof(brush->member))

  FROM_DEFAULT(blend);
  FROM_DEFAULT(flag);
  FROM_DEFAULT(weight);
  FROM_DEFAULT(size);
  FROM_DEFAULT(alpha);
  FROM_DEFAULT(hardness);
  FROM_DEFAULT(autosmooth_factor);
  FROM_DEFAULT(topology_rake_factor);
  FROM_DEFAULT(crease_pinch_factor);
  FROM_DEFAULT(normal_radius_factor);
  FROM_DEFAULT(wet_paint_radius_factor);
  FROM_DEFAULT(area_radius_factor);
  FROM_DEFAULT(disconnected_distance_max);
  FROM_DEFAULT(sculpt_plane);
  FROM_DEFAULT(plane_offset);
  FROM_DEFAULT(normal_weight);
  FROM_DEFAULT(fill_threshold);
  FROM_DEFAULT(flag);
  FROM_DEFAULT(sampling_flag);
  FROM_DEFAULT_PTR(color);
  FROM_DEFAULT_PTR(secondary_color);
  FROM_DEFAULT(spacing);
  FROM_DEFAULT(smooth_stroke_radius);
  FROM_DEFAULT(smooth_stroke_factor);
  FROM_DEFAULT(rate);
  FROM_DEFAULT(jitter);
  FROM_DEFAULT(size_min);
  FROM_DEFAULT(strength_min);
  FROM_DEFAULT(size_random);
  FROM_DEFAULT(strength_random);
  FROM_DEFAULT(spacing_random);
  FROM_DEFAULT(texture_sample_bias);
  FROM_DEFAULT(texture_overlay_alpha);
  FROM_DEFAULT(mask_overlay_alpha);
  FROM_DEFAULT(cursor_overlay_alpha);
  FROM_DEFAULT(overlay_flags);
  FROM_DEFAULT_PTR(add_col);
  FROM_DEFAULT_PTR(sub_col);
  FROM_DEFAULT(stencil_pos);
  FROM_DEFAULT(stencil_dimension);
  FROM_DEFAULT(mtex);
  FROM_DEFAULT(mask_mtex);
  FROM_DEFAULT(face_set_color_mtex);
  FROM_DEFAULT(falloff_shape);
  FROM_DEFAULT(texture_clip_shape);
  FROM_DEFAULT(tip_scale_x);
  FROM_DEFAULT(tip_roundness);
  FROM_DEFAULT(curve_patch.cap_start_length);
  FROM_DEFAULT(curve_patch.cap_end_length);

#undef FROM_DEFAULT
#undef FROM_DEFAULT_PTR
}

/* Datablock add/copy/free/make_local */

Brush *BKE_brush_add(Main *bmain, const char *name, const eObjectMode ob_mode)
{
  Brush *brush = BKE_id_new<Brush>(bmain, name);

  brush->ob_mode = ob_mode;

  if (ob_mode == OB_MODE_SCULPT_CURVES) {
    BKE_brush_init_curves_sculpt_settings(brush);
  }
  else if (ELEM(ob_mode,
                OB_MODE_PAINT_GREASE_PENCIL,
                OB_MODE_SCULPT_GREASE_PENCIL,
                OB_MODE_WEIGHT_GREASE_PENCIL,
                OB_MODE_VERTEX_GREASE_PENCIL))
  {
    BKE_brush_init_gpencil_settings(brush);
  }
  else if (ob_mode == OB_MODE_SCULPT) {
    BKE_brush_init_mesh_automasking_settings(brush);
  }

  return brush;
}

void BKE_brush_init_gpencil_settings(Brush *brush)
{
  if (brush->gpencil_settings == nullptr) {
    brush->gpencil_settings = MEM_new<BrushGpencilSettings>("BrushGpencilSettings");
  }

  brush->gpencil_settings->draw_smoothlvl = 1;
  brush->gpencil_settings->flag = eGPDbrush_Flag{};
  brush->gpencil_settings->flag |= GP_BRUSH_USE_PRESSURE;
  brush->gpencil_settings->draw_strength = 1.0f;
  brush->gpencil_settings->draw_jitter = 0.0f;
  brush->gpencil_settings->flag |= GP_BRUSH_USE_JITTER_PRESSURE;

  /* curves */
  brush->gpencil_settings->curve_sensitivity = BKE_curvemapping_add(1, 0.0f, 0.0f, 1.0f, 1.0f);
  brush->gpencil_settings->curve_strength = BKE_curvemapping_add(1, 0.0f, 0.0f, 1.0f, 1.0f);
  brush->gpencil_settings->curve_jitter = BKE_curvemapping_add(1, 0.0f, 0.0f, 1.0f, 1.0f);

  brush->gpencil_settings->curve_rand_pressure = BKE_curvemapping_add(1, 0.0f, 0.0f, 1.0f, 1.0f);
  brush->gpencil_settings->curve_rand_strength = BKE_curvemapping_add(1, 0.0f, 0.0f, 1.0f, 1.0f);
  brush->gpencil_settings->curve_rand_uv = BKE_curvemapping_add(1, 0.0f, 0.0f, 1.0f, 1.0f);
  brush->gpencil_settings->curve_rand_hue = BKE_curvemapping_add(1, 0.0f, 0.0f, 1.0f, 1.0f);
  brush->gpencil_settings->curve_rand_saturation = BKE_curvemapping_add(1, 0.0f, 0.0f, 1.0f, 1.0f);
  brush->gpencil_settings->curve_rand_value = BKE_curvemapping_add(1, 0.0f, 0.0f, 1.0f, 1.0f);
}

bool BKE_brush_delete(Main *bmain, Brush *brush)
{
  if (brush->id.tag & ID_TAG_INDIRECT) {
    return false;
  }
  if (ID_REAL_USERS(brush) <= 1 && ID_EXTRA_USERS(brush) == 0 &&
      BKE_library_ID_is_indirectly_used(bmain, brush))
  {
    return false;
  }

  BKE_id_delete(bmain, brush);

  return true;
}

Brush *BKE_brush_duplicate(Main *bmain,
                           Brush *brush,
                           eDupli_ID_Flags /*dupflag*/,
                           /*eLibIDDuplicateFlags*/ uint duplicate_options)
{
  const bool is_subprocess = (duplicate_options & LIB_ID_DUPLICATE_IS_SUBPROCESS) != 0;
  const bool is_root_id = (duplicate_options & LIB_ID_DUPLICATE_IS_ROOT_ID) != 0;

  const eDupli_ID_Flags dupflag = USER_DUP_OBDATA | USER_DUP_LINKED_ID;

  if (!is_subprocess) {
    BKE_main_id_newptr_and_tag_clear(bmain);
  }
  if (is_root_id) {
    duplicate_options &= ~LIB_ID_DUPLICATE_IS_ROOT_ID;
  }

  constexpr int id_copy_flag = LIB_ID_COPY_DEFAULT;

  Brush *new_brush = reinterpret_cast<Brush *>(
      BKE_id_copy_for_duplicate(bmain, &brush->id, dupflag, id_copy_flag));

  /* Currently this duplicates everything and the passed in value of `dupflag` is ignored. Ideally,
   * this should both check user preferences and do further filtering based on eDupli_ID_Flags. */
  auto dependencies_cb = [&](const LibraryIDLinkCallbackData *cb_data) -> int {
    if (cb_data->cb_flag & (IDWALK_CB_EMBEDDED | IDWALK_CB_EMBEDDED_NOT_OWNING)) {
      return IDWALK_NOP;
    }
    if (cb_data->cb_flag & IDWALK_CB_LOOPBACK) {
      return IDWALK_NOP;
    }

    BKE_id_copy_for_duplicate(bmain, *cb_data->id_pointer, dupflag, id_copy_flag);
    return IDWALK_NOP;
  };

  BKE_library_foreach_ID_link(bmain, &new_brush->id, dependencies_cb, nullptr, IDWALK_RECURSE);

  if (!is_subprocess) {
    /* This code will follow into all ID links using an ID tagged with ID_TAG_NEW. */
    BKE_libblock_relink_to_newid(bmain, &new_brush->id, ID_REMAP_SKIP_USER_CLEAR);

#ifndef NDEBUG
    /* Call to `BKE_libblock_relink_to_newid` above is supposed to have cleared all those flags. */
    ID *id_iter;
    FOREACH_MAIN_ID_BEGIN (bmain, id_iter) {
      BLI_assert((id_iter->tag & ID_TAG_NEW) == 0);
    }
    FOREACH_MAIN_ID_END;
#endif

    /* Cleanup. */
    BKE_main_id_newptr_and_tag_clear(bmain);
  }

  return new_brush;
}

void BKE_brush_init_mesh_automasking_settings(Brush *brush)
{
  if (brush->mesh_automasking_settings == nullptr) {
    brush->mesh_automasking_settings = MEM_new<MeshAutomaskingSettings>(__func__);
    brush->mesh_automasking_settings->cavity_curve = BKE_paint_default_curve();
  }
}

void BKE_brush_enable_sculpt_mode_from_image_paint(Brush *brush)
{
  if (brush->ob_mode & OB_MODE_SCULPT) {
    return;
  }
  brush->ob_mode |= OB_MODE_SCULPT;

  /* Temporary, until material paint has proper Sculpt Mode support: the brush was never authored
   * for Sculpt, so #Brush.sculpt_brush_type is still the default Draw. Map the image brush type so
   * it paints instead of displacing geometry. */
  switch (brush->image_brush_type) {
    case IMAGE_PAINT_BRUSH_TYPE_SOFTEN:
      brush->sculpt_brush_type = SCULPT_BRUSH_TYPE_BLUR;
      break;
    case IMAGE_PAINT_BRUSH_TYPE_SMEAR:
      brush->sculpt_brush_type = SCULPT_BRUSH_TYPE_SMEAR;
      break;
    default:
      brush->sculpt_brush_type = SCULPT_BRUSH_TYPE_PAINT;
      break;
  }

  BKE_brush_init_mesh_automasking_settings(brush);
}

void BKE_brush_init_curves_sculpt_settings(Brush *brush)
{
  if (brush->curves_sculpt_settings == nullptr) {
    brush->curves_sculpt_settings = MEM_new<BrushCurvesSculptSettings>(__func__);
  }
  BrushCurvesSculptSettings *settings = brush->curves_sculpt_settings;
  settings->flag = BRUSH_CURVES_SCULPT_FLAG_INTERPOLATE_RADIUS;
  settings->add_amount = 1;
  settings->points_per_curve = 8;
  settings->minimum_length = 0.01f;
  settings->curve_length = 0.3f;
  settings->curve_radius = 0.01f;
  settings->density_add_attempts = 100;
  settings->curve_parameter_falloff = BKE_curvemapping_add(1, 0.0f, 0.0f, 1.0f, 1.0f);
}

BrushMaterialPaint *BKE_brush_material_paint_create_default()
{
  BrushMaterialPaint *settings = MEM_new<BrushMaterialPaint>(__func__);
  /* Match former scene-level #PaintModeSettings defaults. Base Color, Metallic, Roughness and
   * Normal are the channels a PBR material is almost always painted through, so they start
   * enabled; the rest stay opt-in.
   *
   * NOTE: brushes saved with `material_paint` already allocated by an earlier build only pick up
   * a new channel's non-zero default here via a matching versioning function in
   * `versioning_520.cc` (see e.g. #version_material_paint_channel_height_defaults) - DNA trailing
   * growth otherwise zero-fills the field instead of applying this default. Add that versioning
   * entry whenever a new channel is added here with a non-zero default. */
  settings->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].use = 1;
  settings->channels[PAINT_MATERIAL_CHANNEL_METALLIC].use = 1;
  settings->channels[PAINT_MATERIAL_CHANNEL_METALLIC].value[0] = 0.5f;
  settings->channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].use = 1;
  settings->channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].value[0] = 0.5f;
  settings->channels[PAINT_MATERIAL_CHANNEL_SPECULAR].value[0] = 0.5f;
  settings->channels[PAINT_MATERIAL_CHANNEL_NORMAL].use = 1;
  settings->channels[PAINT_MATERIAL_CHANNEL_NORMAL].value[0] = 0.0f;
  settings->channels[PAINT_MATERIAL_CHANNEL_NORMAL].value[1] = 0.0f;
  settings->channels[PAINT_MATERIAL_CHANNEL_NORMAL].value[2] = 1.0f;
  settings->channels[PAINT_MATERIAL_CHANNEL_CUSTOM].value[0] = 0.5f;
  /* Height's authored value is a signed relief: 0 leaves the surface flat. Storage adds the
   * neutral offset at the paint seam, so an enabled Height brush neither raises nor carves until
   * the user moves the value. */
  settings->channels[PAINT_MATERIAL_CHANNEL_HEIGHT].value[0] = 0.0f;
  settings->channels[PAINT_MATERIAL_CHANNEL_HEIGHT].use = 0;
  /* Neutral = fully opaque / no masking; masking only activates once the user opts in via use. */
  settings->channels[PAINT_MATERIAL_CHANNEL_ALPHA].value[0] = 1.0f;
  settings->channels[PAINT_MATERIAL_CHANNEL_ALPHA].use = 0;
  /* Neutral = fully lit / no occlusion. */
  settings->channels[PAINT_MATERIAL_CHANNEL_AO].value[0] = 1.0f;
  settings->channels[PAINT_MATERIAL_CHANNEL_EMISSION].value[0] = 0.0f;
  settings->channels[PAINT_MATERIAL_CHANNEL_EMISSION].value[1] = 0.0f;
  settings->channels[PAINT_MATERIAL_CHANNEL_EMISSION].value[2] = 0.0f;
  /* Of the channels added after Emission, only these two start away from zero: the rest take the
   * zeroed state as their default, which is also their Principled socket's default. */
  settings->channels[PAINT_MATERIAL_CHANNEL_COAT_ROUGHNESS].value[0] = 0.03f;
  copy_v3_fl(settings->channels[PAINT_MATERIAL_CHANNEL_SPECULAR_TINT].value, 1.0f);
  copy_v3_fl(settings->base_color, 1.0f);
  settings->use_sync_base_color_with_brush = 1;
  settings->use_alpha_map = 0;
  settings->use_alpha_stroke_mask = 1;
  settings->shared_source_mapping.brush_map_mode = MTEX_MAP_MODE_AREA;
  return settings;
}

void BKE_brush_material_paint_ensure(Brush *brush)
{
  if (brush->material_paint != nullptr) {
    return;
  }
  brush->material_paint = BKE_brush_material_paint_create_default();
  /* The Mask is projected like the PBR sources (Area Plane); an untouched slot still holds the
   * stock View Plane default, which would make the Mask follow the screen instead of the surface. */
  if (brush->mask_mtex.tex == nullptr &&
      ELEM(brush->mask_mtex.brush_map_mode, MTEX_MAP_MODE_VIEW, MTEX_MAP_MODE_TILED))
  {
    brush->mask_mtex.brush_map_mode = MTEX_MAP_MODE_AREA;
  }
}

/** Replaces the distance falloff points with the stock Erase Hard profile: full strength until
 *  ~75% of the radius, then a short ramp down to zero at the edge. Point values come from the
 *  essentials asset dump; re-check against the asset if it is ever regenerated. */
static void brush_material_erase_hard_curve_set(Brush *brush)
{
  /* Creates #Brush.curve_distance_falloff when missing, and gives the mapping a sane base to
   * replace the points of. The function never writes #Brush.curve_distance_falloff_preset and
   * has no CUSTOM choice, so both are set below. */
  BKE_brush_curve_preset(brush, CURVE_PRESET_LINE);

  constexpr int hard_point_num = 4;
  static constexpr float hard_points[hard_point_num][2] = {
      {0.753f, 1.0f}, {0.812f, 0.946f}, {0.965f, 0.058f}, {1.0f, 0.0f}};

  CurveMapping *cumap = brush->curve_distance_falloff;
  CurveMap *cuma = &cumap->cm[0];
  MEM_delete(cuma->curve);
  cuma->totpoint = hard_point_num;
  cuma->curve = MEM_new_array<CurveMapPoint>(hard_point_num, "erase falloff points");
  for (int i = 0; i < hard_point_num; i++) {
    cuma->curve[i].x = hard_points[i][0];
    cuma->curve[i].y = hard_points[i][1];
    cuma->curve[i].flag = cuma->default_handle_type;
  }
  brush->curve_distance_falloff_preset = BRUSH_CURVE_CUSTOM;

  BKE_curvemapping_changed(cumap, false);
}

void BKE_brush_material_erase_mode_apply(Brush *brush, const ePaintMaterialEraseMode mode)
{
  /* The presets set only falloff and antialiasing (#Brush.sampling_flag &
   * #BRUSH_PAINT_ANTIALIASING); pressure toggles stay under the user's control. */
  switch (mode) {
    case BRUSH_MATERIAL_PAINT_ERASE_HARD:
      brush_material_erase_hard_curve_set(brush);
      brush->sampling_flag |= BRUSH_PAINT_ANTIALIASING;
      break;
    case BRUSH_MATERIAL_PAINT_ERASE_SOFT:
      /* Analytic smooth falloff, no curve points needed. */
      brush->curve_distance_falloff_preset = BRUSH_CURVE_SMOOTH;
      brush->sampling_flag |= BRUSH_PAINT_ANTIALIASING;
      break;
    case BRUSH_MATERIAL_PAINT_ERASE_PIXEL_ART:
      brush->curve_distance_falloff_preset = BRUSH_CURVE_CONSTANT;
      brush->sampling_flag &= ~BRUSH_PAINT_ANTIALIASING;
      break;
  }
}

bool BKE_brush_is_material_erase(const Brush &brush)
{
  return brush.sculpt_brush_type == SCULPT_BRUSH_TYPE_ERASE;
}

Brush *BKE_brush_material_erase_create_default(Main *bmain, Paint *paint)
{
  /* One Erase brush serves Sculpt and Texture/Image paint; the image brush type stays at its
   * Draw default and the erase behavior is keyed on #Brush.sculpt_brush_type. */
  /* Created as a Sculpt brush first: #BKE_brush_add only allocates the sculpt-only settings
   * (#Brush.mesh_automasking_settings) for an exact #OB_MODE_SCULPT, and Sculpt code dereferences
   * them unconditionally. */
  Brush *brush = BKE_brush_add(bmain, "Erase", OB_MODE_SCULPT);
  /* Drops the allocation user #BKE_brush_add leaves next to the default fake user, as
   * `bpy.data.brushes.new` does; nothing holds it, and it would keep the brush from being purged. */
  id_us_min(&brush->id);
  brush->ob_mode |= OB_MODE_TEXTURE_PAINT;
  brush->sculpt_brush_type = SCULPT_BRUSH_TYPE_ERASE;

  /* The default material-paint channel selection (Base Color, Metallic, Roughness, Normal) is
   * the starting point for "Channels to Erase". */
  BKE_brush_material_paint_ensure(brush);
  brush->material_paint->erase_mode = BRUSH_MATERIAL_PAINT_ERASE_HARD;

  /* Brush-wide erase blend, so the brush works as a stock eraser on non-material (Mode=Image)
   * canvases without extra engine code. */
  brush->blend = IMB_BLEND_ERASE_ALPHA;

  /* Stock Erase stroke numbers. */
  BKE_brush_size_set(paint, brush, 70);
  brush->spacing = 10;
  brush->jitter = 0.0f;
  brush->alpha = 1.0f;
  brush->flow = 1.0f;

  /* Same placement as the Paint brush sources: the texture lies on the surface in the brush's
   * Area Plane instead of following the screen. The Mask slot follows the same projection by
   * default, so a freshly created brush masks in the surface frame like it paints. */
  brush->mtex.brush_map_mode = MTEX_MAP_MODE_AREA;
  brush->mask_mtex.brush_map_mode = MTEX_MAP_MODE_AREA;

  BKE_brush_material_erase_mode_apply(brush, BRUSH_MATERIAL_PAINT_ERASE_HARD);

  return brush;
}

Brush *BKE_brush_material_erase_ensure(Main &bmain, Scene &scene, Paint &paint, bool *r_created)
{
  /* Reuse the local Erase brush when one exists: re-activating after another tool took over must
   * return to the same brush instead of piling up duplicates. A linked Erase brush is not reused -
   * it would keep its library defaults and cannot be freely configured. */
  Brush *found = nullptr;
  for (Brush &iter : bmain.brushes) {
    if (ID_IS_LINKED(&iter) || !(iter.ob_mode & (OB_MODE_SCULPT | OB_MODE_TEXTURE_PAINT)) ||
        !BKE_brush_is_material_erase(iter))
    {
      continue;
    }
    if (found == nullptr || STREQ(iter.id.name + 2, "Erase")) {
      found = &iter;
    }
  }
  if (r_created) {
    *r_created = (found == nullptr);
  }
  if (found) {
    /* Brushes made before the shared Erase brush only carry the Sculpt mode. */
    found->ob_mode |= OB_MODE_SCULPT | OB_MODE_TEXTURE_PAINT;
    /* Erase brushes created with both modes at once missed the sculpt-only settings. */
    BKE_brush_init_mesh_automasking_settings(found);
    return found;
  }
  Brush *brush = BKE_brush_material_erase_create_default(&bmain, &paint);
  /* Activation applies the scene-side preset over #Brush.material_paint; snapshot first so the
   * default channel selection is not overwritten by a missing or stale preset. */
  BKE_paint_material_brush_preset_snapshot(scene, *brush);
  return brush;
}

bool BKE_brush_is_material_mask_default(const Brush &brush)
{
  return brush.material_paint != nullptr &&
         (brush.material_paint->mask_flag & BRUSH_MATERIAL_PAINT_MASK_DEFAULT_BRUSH) != 0;
}

/**
 * A local, non-asset copy of the stock "Paint Soft" brush, or null when the essentials library is
 * unavailable (unit tests, minimal installs).
 *
 * The Mask brush has to stroke exactly like a regular paint brush, so every hidden setting
 * (falloff curve, spacing and the overlap compensation derived from it, pressure flags, stroke
 * method) is inherited from the real brush instead of being retyped here.
 */
static Brush *brush_material_mask_copy_from_paint_soft(Main &bmain)
{
  Brush *source = BKE_paint_brush_from_essentials(&bmain, PaintMode::Sculpt, "Paint Soft");
  if (source == nullptr) {
    source = BKE_paint_brush_from_essentials(&bmain, PaintMode::Texture3D, "Paint Soft");
  }
  if (source == nullptr) {
    return nullptr;
  }
  /* A plain copy is a local ID and does not carry the asset metadata, so the result never shows up
   * in the asset shelf. */
  Brush *brush = id_cast<Brush *>(BKE_id_copy(&bmain, &source->id));
  if (brush == nullptr) {
    return nullptr;
  }
  BKE_libblock_rename(bmain, brush->id, "Mask");
  return brush;
}

Brush *BKE_brush_material_mask_create_default(Main *bmain, Paint *paint)
{
  Brush *brush = brush_material_mask_copy_from_paint_soft(*bmain);
  if (brush == nullptr) {
    /* Created as a Sculpt brush first for the same reason as the Erase brush: the sculpt-only
     * settings are only allocated for an exact #OB_MODE_SCULPT. */
    brush = BKE_brush_add(bmain, "Mask", OB_MODE_SCULPT);
    BKE_brush_size_set(paint, brush, 70);
    brush->spacing = 10;
    brush->jitter = 0.0f;
    brush->alpha = 1.0f;
    brush->flow = 1.0f;
    brush->mtex.brush_map_mode = MTEX_MAP_MODE_AREA;
    brush->mask_mtex.brush_map_mode = MTEX_MAP_MODE_AREA;
  }
  /* A new brush carries the allocation user plus the fake user it gets by default. Nothing holds
   * the first one, and left in place it would keep the brush from ever being purged. */
  id_us_min(&brush->id);

  /* One brush serves Sculpt and Texture/Image paint, like the Erase brush. */
  brush->ob_mode |= OB_MODE_SCULPT | OB_MODE_TEXTURE_PAINT;
  BKE_brush_init_mesh_automasking_settings(brush);
  /* Sculpt Mode only paints into the material maps with a Paint brush; any other type would
   * displace the mesh instead of painting the mask. */
  brush->sculpt_brush_type = SCULPT_BRUSH_TYPE_PAINT;
  brush->image_brush_type = IMAGE_PAINT_BRUSH_TYPE_DRAW;

  BKE_brush_material_paint_ensure(brush);
  brush->material_paint->mask_flag |= BRUSH_MATERIAL_PAINT_MASK_DEFAULT_BRUSH;
  /* The Alpha pair is the Mask value pair (white paints, black erases back); it is independent of
   * the brush colors, which a copied Paint Soft would otherwise leave to drive the value. */
  brush->material_paint->mask_source = BRUSH_MATERIAL_PAINT_MASK_SOURCE_ALPHA;
  BrushMaterialPaintChannel &mask_alpha =
      brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_ALPHA];
  mask_alpha.value[0] = 1.0f;
  mask_alpha.value_secondary = 0.0f;
  mask_alpha.source_invert = 0;

  return brush;
}

Brush *BKE_brush_material_mask_ensure(Main &bmain, Scene &scene, Paint &paint, bool *r_created)
{
  /* Reuse the default Mask brush when one exists, so entering Mask again does not pile up
   * duplicates. The brush the user picked for Mask is tracked by #PaintModeSettings, not here. A
   * linked brush is not reused, for the same reason as in #BKE_brush_material_erase_ensure. */
  Brush *found = nullptr;
  for (Brush &iter : bmain.brushes) {
    if (ID_IS_LINKED(&iter) || !(iter.ob_mode & (OB_MODE_SCULPT | OB_MODE_TEXTURE_PAINT)) ||
        !BKE_brush_is_material_mask_default(iter))
    {
      continue;
    }
    if (found == nullptr || STREQ(iter.id.name + 2, "Mask")) {
      found = &iter;
    }
  }
  if (r_created) {
    *r_created = (found == nullptr);
  }
  if (found) {
    /* Brushes made before the shared Mask brush only carry the Sculpt mode. */
    found->ob_mode |= OB_MODE_SCULPT | OB_MODE_TEXTURE_PAINT;
    BKE_brush_init_mesh_automasking_settings(found);
    return found;
  }
  Brush *brush = BKE_brush_material_mask_create_default(&bmain, &paint);
  /* Same snapshot as the Erase brush: activation must not overwrite the default settings with a
   * missing or stale preset. */
  BKE_paint_material_brush_preset_snapshot(scene, *brush);
  return brush;
}

/** Adjusts the counted reference on \a mtex's #MTex.tex by \a delta (+1 or -1). No-op if
 *  #MTex.tex is null. */
static void material_paint_mtex_tex_user_adjust(MTex &mtex, const int delta)
{
  if (mtex.tex == nullptr) {
    return;
  }
  BLI_assert(ELEM(delta, 1, -1));
  if (delta > 0) {
    id_us_plus(&mtex.tex->id);
  }
  else {
    id_us_min(&mtex.tex->id);
  }
}

/** Adjusts the user count of every ID embedded in \a material_paint: each channel's
 *  #BrushMaterialPaintChannel.source_mtex, #BrushMaterialPaint.shared_source_mapping and both
 *  source material owners. */
static void material_paint_all_id_user_adjust(BrushMaterialPaint &material_paint, const int delta)
{
  for (BrushMaterialPaintChannel &channel : material_paint.channels) {
    material_paint_mtex_tex_user_adjust(channel.source_mtex, delta);
  }
  /* #BrushMaterialPaint.shared_source_mapping.tex is documented as always null (see
   * DNA_brush_types.h), but adjust it defensively rather than assume the invariant holds for
   * every future caller — the adjust helper is already a no-op when tex is null, so this
   * costs nothing when the invariant does hold. */
  material_paint_mtex_tex_user_adjust(material_paint.shared_source_mapping, delta);

  auto adjust_material = [delta](Material *&material) {
    if (material == nullptr) {
      return;
    }
    if (delta == 1) {
      id_us_plus(&material->id);
    }
    else {
      id_us_min(&material->id);
    }
  };
  adjust_material(material_paint.source_material);
  adjust_material(material_paint.source_layer_owner);
}

BrushMaterialPaint *BKE_brush_material_paint_copy(const BrushMaterialPaint &src, const int flag)
{
  BrushMaterialPaint *dst = MEM_new<BrushMaterialPaint>(__func__, dna::shallow_copy(src));
  /* The shallow copy above shares the channel corrections; every owner needs its own copy so
   * editing or freeing one side cannot affect the other. */
  material_paint_corrections_deep_copy(*dst);
  if ((flag & LIB_ID_CREATE_NO_USER_REFCOUNT) == 0) {
    material_paint_all_id_user_adjust(*dst, 1);
  }
  return dst;
}

void BKE_brush_material_paint_free(BrushMaterialPaint *material_paint,
                                   const bool do_user_refcount)
{
  if (material_paint == nullptr) {
    return;
  }
  if (do_user_refcount) {
    material_paint_all_id_user_adjust(*material_paint, -1);
  }
  material_paint_corrections_free(*material_paint);
  MEM_delete(material_paint);
}

int BKE_brush_material_paint_stale_ids_clear(Main &bmain)
{
  bool any_material_paint = false;
  for (const Brush &brush : bmain.brushes) {
    if (brush.material_paint != nullptr) {
      any_material_paint = true;
      break;
    }
  }
  if (!any_material_paint) {
    return 0;
  }

  /* Address sets, built once rather than re-scanning #Main for every pointer: a brush carries one
   * texture pointer per channel, so the linear alternative is quadratic in practice. Stored as
   * `void *` and one set per ID type, so a stale pointer is only ever compared, never
   * dereferenced, and cannot be mistaken for an ID of another type. */
  Set<const void *> textures;
  for (const Tex &tex : bmain.textures) {
    textures.add(&tex);
  }
  Set<const void *> materials;
  for (const Material &material : bmain.materials) {
    materials.add(&material);
  }

  int cleared = 0;
  /* Deliberately no #id_us_min in either helper: the ID is gone, so there is no user count left to
   * drop and writing to it would touch freed memory. */
  auto clear_stale_tex = [&](Tex *&tex) {
    if (tex != nullptr && !textures.contains(tex)) {
      tex = nullptr;
      cleared++;
    }
  };
  auto clear_stale_material = [&](Material *&material) {
    if (material != nullptr && !materials.contains(material)) {
      material = nullptr;
      cleared++;
    }
  };

  for (Brush &brush : bmain.brushes) {
    if (brush.material_paint == nullptr) {
      continue;
    }
    for (BrushMaterialPaintChannel &channel : brush.material_paint->channels) {
      clear_stale_tex(channel.source_mtex.tex);
    }
    /* `shared_source_mapping.tex` is documented as always null (see `DNA_brush_types.h`), but the
     * backstop exists precisely for corrupted/stale states, so relying on the invariant here
     * would be wrong, and the cost of the check is zero. */
    clear_stale_tex(brush.material_paint->shared_source_mapping.tex);
    /* Same class of risk as #Tex: a regular data-block an undo step can remove while the brush
     * carries the raw pointer across the boundary. */
    clear_stale_material(brush.material_paint->source_material);
    clear_stale_material(brush.material_paint->source_layer_owner);
  }
  return cleared;
}

void BKE_brush_material_paint_copy_into(BrushMaterialPaint &dst, const BrushMaterialPaint &src)
{
  if (&dst == &src) {
    return;
  }
  material_paint_all_id_user_adjust(dst, -1);

  /* Deep-copy the source's corrections before freeing dst's: dst and src may still share pointers
   * (copies made before corrections became deep-copied), so freeing dst's old ones first could
   * free what is about to be copied. */
  BrushMaterialPaint incoming = dna::shallow_copy(src);
  material_paint_corrections_deep_copy(incoming);
  material_paint_corrections_free(dst);
  dst = dna::shallow_copy(incoming);

  material_paint_all_id_user_adjust(dst, 1);
}

/**
 * Shared by both sync directions so that writing one side cannot re-enter and overwrite the other.
 * A single flag is enough because the sync is always driven from the UI thread, one property edit
 * at a time.
 */
static bool brush_material_paint_base_color_sync_guard = false;

/** The state both sync directions need, or null when there is nothing to sync. */
static BrushMaterialPaint *brush_material_paint_sync_settings_get(const Brush *brush)
{
  if (brush == nullptr || brush->material_paint == nullptr ||
      brush_material_paint_base_color_sync_guard)
  {
    return nullptr;
  }
  BrushMaterialPaint *settings = brush->material_paint;
  if (!settings->use_sync_base_color_with_brush) {
    return nullptr;
  }
  return settings;
}

void BKE_brush_material_paint_base_color_sync_to_channel(const Paint *paint, Brush *brush)
{
  BrushMaterialPaint *settings = brush_material_paint_sync_settings_get(brush);
  if (settings == nullptr) {
    return;
  }

  /* Without a Paint the unified color is unreachable, so fall back to the brush's own color. */
  const float3 color = paint ? BKE_brush_color_get(paint, brush) : float3(brush->color);
  if (equals_v3v3(settings->base_color, color)) {
    return;
  }

  brush_material_paint_base_color_sync_guard = true;
  copy_v3_v3(settings->base_color, color);
  brush_material_paint_base_color_sync_guard = false;
}

void BKE_brush_material_paint_base_color_sync_to_brush(Paint *paint, Brush *brush, Scene *scene)
{
  BrushMaterialPaint *settings = brush_material_paint_sync_settings_get(brush);
  if (settings == nullptr || paint == nullptr) {
    return;
  }

  const float3 color = float3(settings->base_color);
  Paint *other = scene != nullptr ? BKE_paint_material_sync_target_get(scene, paint) : nullptr;
  if (equals_v3v3(BKE_brush_color_get(paint, brush), color) &&
      (other == nullptr || equals_v3v3(BKE_brush_color_get(other, brush), color)))
  {
    return;
  }

  brush_material_paint_base_color_sync_guard = true;
  BKE_brush_color_set(paint, brush, color);
  if (other != nullptr) {
    BKE_brush_color_set(other, brush, color);
  }
  brush_material_paint_base_color_sync_guard = false;
}

void BKE_brush_tag_unsaved_changes(Brush *brush)
{
  if (brush && ID_IS_LINKED(brush)) {
    brush->has_unsaved_changes = true;
  }
}

void BKE_brush_drag_kind_update(Brush *brush)
{
  /* In these brushes the grab delta is calculated always from the initial stroke location,
   * which is generally used to create grab deformations. Kept in sync (by construction, this is
   * the single place both classifications live) with #ed::sculpt_paint's former
   * `need_delta_from_anchored_origin` / `need_delta_for_tip_orientation`, which now just read
   * #Brush.drag_kind instead of re-deriving it. */
  if (brush->sculpt_brush_type == SCULPT_BRUSH_TYPE_SMEAR &&
      brush->stroke_method == BRUSH_STROKE_ANCHORED)
  {
    brush->drag_kind = BRUSH_DRAG_KIND_ANCHORED_ORIGIN;
    return;
  }
  if (ELEM(brush->sculpt_brush_type,
           SCULPT_BRUSH_TYPE_GRAB,
           SCULPT_BRUSH_TYPE_POSE,
           SCULPT_BRUSH_TYPE_BOUNDARY,
           SCULPT_BRUSH_TYPE_THUMB,
           SCULPT_BRUSH_TYPE_ELASTIC_DEFORM))
  {
    brush->drag_kind = BRUSH_DRAG_KIND_ANCHORED_ORIGIN;
    return;
  }
  if (brush->sculpt_brush_type == SCULPT_BRUSH_TYPE_CLOTH) {
    /* The grab delta is calculated from the previous stroke location (tip-orientation) for every
     * Cloth deform type except Grab, which is anchored-origin like the other grab-like tools. */
    brush->drag_kind = (brush->cloth_deform_type == BRUSH_CLOTH_DEFORM_GRAB) ?
                           BRUSH_DRAG_KIND_ANCHORED_ORIGIN :
                           BRUSH_DRAG_KIND_TIP_ORIENTATION;
    return;
  }
  /* In these brushes the grab delta is calculated from the previous stroke location, which is
   * used to orient the brush tip and deformation towards the stroke direction. */
  if (ELEM(brush->sculpt_brush_type,
           SCULPT_BRUSH_TYPE_CLAY_STRIPS,
           SCULPT_BRUSH_TYPE_PINCH,
           SCULPT_BRUSH_TYPE_MULTIPLANE_SCRAPE,
           SCULPT_BRUSH_TYPE_CLAY_THUMB,
           SCULPT_BRUSH_TYPE_NUDGE,
           SCULPT_BRUSH_TYPE_SNAKE_HOOK))
  {
    brush->drag_kind = BRUSH_DRAG_KIND_TIP_ORIENTATION;
    return;
  }
  brush->drag_kind = BRUSH_DRAG_KIND_NONE;
}

BrushCurvePatchTextureSlot *BKE_brush_curve_patch_texture_slot_add(Brush &brush)
{
  /* `MEM_new` runs the struct's default constructor, so the `weight = 1.0f` DNA member initializer
   * already applies -- unlike a C-style zeroing allocation. */
  BrushCurvePatchTextureSlot *slot = MEM_new<BrushCurvePatchTextureSlot>(__func__);
  BLI_addtail(&brush.curve_patch.texture_slots, slot);
  brush.curve_patch.texture_active_index = brush.curve_patch.texture_slots.count() - 1;
  return slot;
}

bool BKE_brush_curve_patch_texture_slot_remove(Brush &brush, BrushCurvePatchTextureSlot &slot)
{
  const int removed_index = BLI_findindex(&brush.curve_patch.texture_slots, &slot);
  if (removed_index == -1) {
    return false;
  }

  /* The list holds a user on its texture, so dropping the slot must drop that user too --
   * `BLI_freelinkN` knows nothing about ID reference counts. Cleared as well as decremented so the
   * slot never sits in the list holding a pointer it no longer owns a user on. The PBR slot's
   * channel images are users of the same kind; see #brush_foreach_id. */
  if (slot.tex != nullptr) {
    id_us_min(&slot.tex->id);
    slot.tex = nullptr;
  }
  if (slot.material != nullptr) {
    id_us_min(&slot.material->id);
    slot.material = nullptr;
  }
  for (BrushCurvePatchSlotChannel &channel : slot.channels) {
    if (channel.image != nullptr) {
      id_us_min(&channel.image->id);
      channel.image = nullptr;
    }
  }
  BLI_freelinkN(&brush.curve_patch.texture_slots, &slot);

  /* Keep `texture_active_index` pointing at the same remaining slot. Decrement only when the
   * removed entry sat before it (so the survivor shifted down); clamp when the active slot itself
   * was the last entry. Unconditional decrement would move the UI selection when a later slot was
   * deleted. */
  const int new_count = int(brush.curve_patch.texture_slots.count());
  if (new_count == 0) {
    brush.curve_patch.texture_active_index = 0;
  }
  else if (removed_index < brush.curve_patch.texture_active_index) {
    brush.curve_patch.texture_active_index -= 1;
  }
  else if (brush.curve_patch.texture_active_index >= new_count) {
    brush.curve_patch.texture_active_index = new_count - 1;
  }
  return true;
}

Image *BKE_brush_curve_patch_slot_image_get(const BrushCurvePatchTextureSlot &slot, int channel)
{
  /* Range-checked rather than asserted: `channel` comes from a per-channel UI loop and a Python
   * caller is free to pass a nonsense index into a property setter. The kind is deliberately not
   * tested here -- the data outlives a kind flip, and consumers that stamp filter by kind. */
  if (channel < 0 || channel >= PAINT_MATERIAL_CHANNEL_NUM) {
    return nullptr;
  }
  return slot.channels[channel].image;
}

void BKE_brush_curve_patch_slot_image_set(BrushCurvePatchTextureSlot &slot,
                                          int channel,
                                          Image *image)
{
  if (channel < 0 || channel >= PAINT_MATERIAL_CHANNEL_NUM) {
    return;
  }
  Image *existing = slot.channels[channel].image;
  if (existing == image) {
    return;
  }
  /* Same user bookkeeping `BKE_brush_curve_patch_texture_slot_remove()` does for `tex`: the list
   * holds a user on every non-null channel image. Cleared as well as decremented so the slot
   * never keeps a pointer it no longer owns a user on. */
  if (existing != nullptr) {
    id_us_min(&existing->id);
    slot.channels[channel].image = nullptr;
  }
  if (image != nullptr) {
    id_us_plus(&image->id);
    slot.channels[channel].image = image;
  }
}

bool BKE_brush_curve_patch_slot_channel_enabled(const BrushCurvePatchTextureSlot &slot,
                                                int channel)
{
  return channel >= 0 && channel < PAINT_MATERIAL_CHANNEL_NUM &&
         slot.channels[channel].enabled != 0;
}

bool BKE_brush_curve_patch_slot_channel_active(const BrushCurvePatchTextureSlot &slot, int channel)
{
  return BKE_brush_curve_patch_slot_channel_enabled(slot, channel) &&
         BKE_brush_curve_patch_slot_image_get(slot, channel) != nullptr;
}

int BKE_brush_curve_patch_slot_drop_channel(const BrushCurvePatchTextureSlot &slot)
{
  for (const int channel : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
    if (BKE_brush_curve_patch_slot_channel_enabled(slot, channel) &&
        BKE_brush_curve_patch_slot_image_get(slot, channel) == nullptr)
    {
      return channel;
    }
  }
  return PAINT_MATERIAL_CHANNEL_BASE_COLOR;
}

void BKE_brush_curve_patch_slot_channel_enable(BrushCurvePatchTextureSlot &slot,
                                               int channel,
                                               bool enable)
{
  if (channel < 0 || channel >= PAINT_MATERIAL_CHANNEL_NUM) {
    return;
  }
  slot.channels[channel].enabled = enable ? 1 : 0;
}

int BKE_brush_curve_patch_slot_image_count(const BrushCurvePatchTextureSlot &slot)
{
  if (slot.kind != BRUSH_CURVE_PATCH_SLOT_PBR) {
    return 0;
  }
  int count = 0;
  /* Count the channels the UI actually shows: enabled AND carrying an image. An image left on a
   * disabled channel is invisible data, not a usable one. */
  for (const int channel : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
    if (BKE_brush_curve_patch_slot_channel_active(slot, channel)) {
      count++;
    }
  }
  return count;
}

/* The DNA arrays spell their length as a literal 18 (see #BrushCurvePatchTextureSlot::channels);
 * this keeps the two in step the moment a channel is added to the paint enum. */
static_assert(PAINT_MATERIAL_CHANNEL_NUM == 18,
              "Update the literal channel-array length in DNA_brush_types.h");

/* Shared by both overloads so neither needs a `const_cast`. `std::less` gives a total order on
 * pointers into different objects, unlike the built-in relational operators. */
template<typename BrushT, typename SlotT>
static SlotT *curve_patch_slot_from_channel_impl(BrushT &brush,
                                                 const BrushCurvePatchSlotChannel &channel,
                                                 int *r_channel_index)
{
  /* A fixed-array collection exposes its elements as raw pointers with no back-pointer to the
   * owning slot, so the range test is the only way to recover it. */
  const std::less<const BrushCurvePatchSlotChannel *> less;
  for (SlotT &slot : brush.curve_patch.texture_slots) {
    const BrushCurvePatchSlotChannel *first = slot.channels;
    const BrushCurvePatchSlotChannel *last = slot.channels + PAINT_MATERIAL_CHANNEL_NUM;
    if (!less(&channel, first) && less(&channel, last)) {
      if (r_channel_index != nullptr) {
        *r_channel_index = int(&channel - first);
      }
      return &slot;
    }
  }
  return nullptr;
}

BrushCurvePatchTextureSlot *BKE_brush_curve_patch_slot_from_channel(
    Brush &brush, const BrushCurvePatchSlotChannel &channel, int *r_channel_index)
{
  return curve_patch_slot_from_channel_impl<Brush, BrushCurvePatchTextureSlot>(
      brush, channel, r_channel_index);
}

const BrushCurvePatchTextureSlot *BKE_brush_curve_patch_slot_from_channel(
    const Brush &brush, const BrushCurvePatchSlotChannel &channel, int *r_channel_index)
{
  return curve_patch_slot_from_channel_impl<const Brush, const BrushCurvePatchTextureSlot>(
      brush, channel, r_channel_index);
}

int BKE_brush_curve_patch_slot_index_from_channel(const Brush &brush,
                                                  const BrushCurvePatchSlotChannel &channel)
{
  const BrushCurvePatchTextureSlot *slot = BKE_brush_curve_patch_slot_from_channel(brush, channel);
  if (slot == nullptr) {
    return -1;
  }
  return BLI_findindex(&brush.curve_patch.texture_slots, slot);
}

uint32_t BKE_brush_curve_patch_slot_channel_mask(const Brush &brush)
{
  const BrushCurvePatchSettings &settings = brush.curve_patch;
  if (!bke::brush::supports_curve_patch(brush) ||
      settings.stamp_mode != BRUSH_CURVE_PATCH_STAMP_STAMPS ||
      settings.stamp_texture_source != BRUSH_CURVE_PATCH_TEX_MULTI)
  {
    return 0;
  }
  uint32_t mask = 0;
  for (const BrushCurvePatchTextureSlot &slot : settings.texture_slots) {
    if (slot.weight <= 0.0f) {
      continue;
    }
    if (slot.kind == BRUSH_CURVE_PATCH_SLOT_PBR) {
      for (const int channel : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
        if (BKE_brush_curve_patch_slot_channel_active(slot, channel)) {
          mask |= 1u << channel;
        }
      }
    }
    else if (slot.kind == BRUSH_CURVE_PATCH_SLOT_MATERIAL && slot.material != nullptr) {
      const MaterialSourceResolve resolve = BKE_paint_material_source_resolve(slot.material);
      for (const int channel : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
        if (resolve.channels[channel] != ChannelResolution::Unavailable) {
          mask |= 1u << channel;
        }
      }
    }
  }
  return mask;
}

int BKE_brush_curve_patch_slot_bake_size(const BrushCurvePatchTextureSlot &slot)
{
  /* Defensive: the reader normalizes zero, but a slot built in memory by other code may not. */
  return slot.bake_size > 0 ? int(slot.bake_size) : 2048;
}

StringRefNull BKE_brush_curve_patch_slot_display_name(const BrushCurvePatchTextureSlot &slot)
{
  if (slot.kind == BRUSH_CURVE_PATCH_SLOT_PBR) {
    /* Named after the first stamped image (the same channel order the stamps use), so the list
     * row reads like the image the user dropped rather than a generic "PBR Set" for every set. */
    for (const int channel : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
      if (BKE_brush_curve_patch_slot_channel_active(slot, channel)) {
        return slot.channels[channel].image->id.name + 2;
      }
    }
    return "PBR Set";
  }
  if (slot.kind == BRUSH_CURVE_PATCH_SLOT_MATERIAL) {
    return slot.material != nullptr ? StringRefNull(slot.material->id.name + 2) :
                                      StringRefNull("Material");
  }
  return slot.tex != nullptr ? StringRefNull(slot.tex->id.name + 2) : StringRefNull();
}

void BKE_brush_debug_print_state(Brush *br)
{
  /* create a fake brush and set it to the defaults */
  Brush def = dna::shallow_zero_initialize();
  brush_defaults(&def);

#define BR_TEST(field, t) \
  if (br->field != def.field) { \
    printf("br->" #field " = %" #t ";\n", br->field); \
  } \
  ((void)0)

#define BR_TEST_FLAG(_f) \
  if ((br->flag & _f) && !(def.flag & _f)) { \
    printf("br->flag |= " #_f ";\n"); \
  } \
  else if (!(br->flag & _f) && (def.flag & _f)) { \
    printf("br->flag &= ~" #_f ";\n"); \
  } \
  ((void)0)

#define BR_TEST_FLAG_OVERLAY(_f) \
  if ((br->overlay_flags & _f) && !(def.overlay_flags & _f)) { \
    printf("br->overlay_flags |= " #_f ";\n"); \
  } \
  else if (!(br->overlay_flags & _f) && (def.overlay_flags & _f)) { \
    printf("br->overlay_flags &= ~" #_f ";\n"); \
  } \
  ((void)0)

  /* print out any non-default brush state */
  BR_TEST(normal_weight, f);

  BR_TEST(blend, d);
  BR_TEST(size, d);

  /* br->flag */
  BR_TEST_FLAG(BRUSH_ALPHA_PRESSURE);
  BR_TEST_FLAG(BRUSH_SIZE_PRESSURE);
  BR_TEST_FLAG(BRUSH_JITTER_PRESSURE);
  BR_TEST_FLAG(BRUSH_SPACING_PRESSURE);
  BR_TEST_FLAG(BRUSH_DIR_IN);
  BR_TEST_FLAG(BRUSH_SMOOTH_STROKE);
  BR_TEST_FLAG(BRUSH_PERSISTENT);
  BR_TEST_FLAG(BRUSH_ACCUMULATE);
  BR_TEST_FLAG(BRUSH_LOCK_ALPHA);
  BR_TEST_FLAG(BRUSH_ORIGINAL_NORMAL);
  BR_TEST_FLAG(BRUSH_OFFSET_PRESSURE);
  BR_TEST_FLAG(BRUSH_SPACE_ATTEN);
  BR_TEST_FLAG(BRUSH_ADAPTIVE_SPACE);
  BR_TEST_FLAG(BRUSH_LOCK_SIZE);
  BR_TEST_FLAG(BRUSH_EDGE_TO_EDGE);
  BR_TEST_FLAG(BRUSH_INVERSE_SMOOTH_PRESSURE);
  BR_TEST_FLAG(BRUSH_PLANE_TRIM);
  BR_TEST_FLAG(BRUSH_FRONTFACE);

  BR_TEST_FLAG_OVERLAY(BRUSH_OVERLAY_CURSOR);
  BR_TEST_FLAG_OVERLAY(BRUSH_OVERLAY_PRIMARY);
  BR_TEST_FLAG_OVERLAY(BRUSH_OVERLAY_SECONDARY);
  BR_TEST_FLAG_OVERLAY(BRUSH_OVERLAY_CURSOR_OVERRIDE_ON_STROKE);
  BR_TEST_FLAG_OVERLAY(BRUSH_OVERLAY_PRIMARY_OVERRIDE_ON_STROKE);
  BR_TEST_FLAG_OVERLAY(BRUSH_OVERLAY_SECONDARY_OVERRIDE_ON_STROKE);

  BR_TEST(jitter, f);
  BR_TEST(size_random, f);
  BR_TEST(strength_random, f);
  BR_TEST(spacing_random, f);
  BR_TEST(spacing, d);
  BR_TEST(smooth_stroke_radius, d);
  BR_TEST(smooth_stroke_factor, f);
  BR_TEST(rate, f);

  BR_TEST(alpha, f);

  BR_TEST(sculpt_plane, d);

  BR_TEST(plane_offset, f);

  BR_TEST(autosmooth_factor, f);

  BR_TEST(topology_rake_factor, f);

  BR_TEST(crease_pinch_factor, f);

  BR_TEST(plane_trim, f);

  BR_TEST(texture_sample_bias, f);
  BR_TEST(texture_overlay_alpha, d);

  BR_TEST(add_col[0], f);
  BR_TEST(add_col[1], f);
  BR_TEST(add_col[2], f);
  BR_TEST(add_col[3], f);
  BR_TEST(sub_col[0], f);
  BR_TEST(sub_col[1], f);
  BR_TEST(sub_col[2], f);
  BR_TEST(sub_col[3], f);

  printf("\n");

#undef BR_TEST
#undef BR_TEST_FLAG
}

void BKE_brush_curve_preset(Brush *b, eCurveMappingPreset preset)
{
  CurveMapping *cumap = nullptr;
  CurveMap *cuma = nullptr;

  if (!b->curve_distance_falloff) {
    b->curve_distance_falloff = BKE_curvemapping_add(1, 0, 0, 1, 1);
  }
  cumap = b->curve_distance_falloff;
  cumap->flag &= ~CUMA_EXTEND_EXTRAPOLATE;
  cumap->preset = preset;

  cuma = b->curve_distance_falloff->cm;
  BKE_curvemap_reset(cuma, &cumap->clipr, cumap->preset, CurveMapSlopeType::Negative);
  BKE_curvemapping_changed(cumap, false);
  BKE_brush_tag_unsaved_changes(b);
}

const MTex *BKE_brush_mask_texture_get(const Brush *brush, const eObjectMode object_mode)
{
  if (object_mode == OB_MODE_SCULPT) {
    return &brush->mtex;
  }
  return &brush->mask_mtex;
}

const MTex *BKE_brush_color_texture_get(const Brush *brush, const eObjectMode object_mode)
{
  if (object_mode == OB_MODE_SCULPT) {
    return &brush->mask_mtex;
  }
  return &brush->mtex;
}

BrushMaskSlotView BKE_brush_mask_slot_view_get(const Brush &brush, const eObjectMode object_mode)
{
  if (object_mode == OB_MODE_SCULPT) {
    return {&brush.mtex, eBrushTextureSlot::Brush, (brush.flag2 & BRUSH_TEXTURE_INVERT) != 0};
  }
  return {&brush.mask_mtex, eBrushTextureSlot::Mask, BKE_brush_mask_texture_invert_get(brush)};
}

const MTex *BKE_brush_face_set_color_texture_get(const Brush *brush,
                                                 const eObjectMode /*object_mode*/)
{
  return &brush->face_set_color_mtex;
}

void BKE_brush_face_set_color_mtex_sync_mapping_from_mask(Brush &brush)
{
  const MTex &mask_mtex = *BKE_brush_mask_texture_get(&brush, OB_MODE_SCULPT);
  MTex &color_mtex = brush.face_set_color_mtex;

  color_mtex.brush_map_mode = mask_mtex.brush_map_mode;
  copy_v3_v3(color_mtex.ofs, mask_mtex.ofs);
  copy_v3_v3(color_mtex.size, mask_mtex.size);
  color_mtex.rot = mask_mtex.rot;
  color_mtex.brush_angle_mode = mask_mtex.brush_angle_mode;
  color_mtex.random_angle = mask_mtex.random_angle;
}

void BKE_brush_face_sets_texture_mode_set(Brush &brush, const eBrushTextureDataMode mode)
{
  BLI_assert(ELEM(mode,
                  BRUSH_TEXTURE_DATA_MODE_FACE_SETS_FROM_TEXTURE,
                  BRUSH_TEXTURE_DATA_MODE_FACE_SETS_COLOR_FROM_TEXTURE));

  brush.face_sets_texture_mode = mode;
  brush.texture_data_mode = mode;
  brush.vcol_channel = BRUSH_VCOL_CHANNEL_RGB;
  BKE_brush_face_set_color_mtex_sync_mapping_from_mask(brush);
}

float2 BKE_brush_get_aspect_correction_from_ibuf(const MTex *mtex, const ImBuf *ibuf)
{
  if ((mtex->mapping_flags & MTEX_MAPPING_PRESERVE_ASPECT) == 0) {
    return float2(1.0f);
  }
  /* Stencil is placed by its own dimensions and 3D mapping samples the texture in object space,
   * neither has a square footprint to correct for. */
  if (ELEM(mtex->brush_map_mode, MTEX_MAP_MODE_STENCIL, MTEX_MAP_MODE_3D)) {
    return float2(1.0f);
  }
  if (!ibuf || ibuf->x <= 0 || ibuf->y <= 0) {
    return float2(1.0f);
  }

  /* Widen the sampled coordinate range along the image's longer axis, so that the image shrinks
   * within the square brush footprint instead of being stretched to fill it. */
  const float aspect = float(ibuf->y) / float(ibuf->x);
  return (aspect > 1.0f) ? float2(aspect, 1.0f) : float2(1.0f, 1.0f / aspect);
}

float2 BKE_brush_get_aspect_correction(const MTex *mtex, ImagePool *pool)
{
  if ((mtex->mapping_flags & MTEX_MAPPING_PRESERVE_ASPECT) == 0) {
    return float2(1.0f);
  }
  if (ELEM(mtex->brush_map_mode, MTEX_MAP_MODE_STENCIL, MTEX_MAP_MODE_3D)) {
    return float2(1.0f);
  }
  if (!mtex->tex || mtex->tex->type != TEX_IMAGE || !mtex->tex->ima) {
    return float2(1.0f);
  }

  ImBuf *ibuf = BKE_image_pool_acquire_ibuf(mtex->tex->ima, &mtex->tex->iuser, pool);
  const float2 correction = BKE_brush_get_aspect_correction_from_ibuf(mtex, ibuf);
  BKE_image_pool_release_ibuf(mtex->tex->ima, ibuf, pool);
  return correction;
}

void BKE_brush_tex_aspect_correction_update(const Paint &paint, const Brush &brush)
{
  bke::PaintRuntime &paint_runtime = *paint.runtime;
  paint_runtime.tex_aspect_correction = BKE_brush_get_aspect_correction(&brush.mtex, nullptr);
  paint_runtime.mask_tex_aspect_correction = BKE_brush_get_aspect_correction(&brush.mask_mtex,
                                                                             nullptr);
}

/** This dab's random flip of \a slot on one axis; false for slots without stroke-lifetime state. */
static bool brush_tex_flip_random(const Paint *paint, const eBrushTextureSlot slot, const bool x)
{
  if (paint == nullptr || paint->runtime == nullptr) {
    return false;
  }
  const bke::BrushTexFlipState &state = paint->runtime->tex_flip;
  switch (slot) {
    case eBrushTextureSlot::Brush:
      return x ? state.brush_x : state.brush_y;
    case eBrushTextureSlot::Mask:
      return x ? state.mask_x : state.mask_y;
    case eBrushTextureSlot::ChannelSource:
      return x ? state.channel_x : state.channel_y;
    case eBrushTextureSlot::FaceSetColor:
      return false;
  }
  return false;
}

constexpr int mtex_flip_random_bits()
{
  return MTEX_MAPPING_FLIP_X_RANDOM | MTEX_MAPPING_FLIP_Y_RANDOM;
}

bool BKE_brush_mtex_flip_random_eligible(const MTex &mtex)
{
  return mtex.tex != nullptr && mtex.brush_map_mode != MTEX_MAP_MODE_3D &&
         (mtex.mapping_flags & mtex_flip_random_bits()) != 0;
}

bool BKE_brush_material_source_flip_random_eligible(const BrushMaterialPaint *material_paint)
{
  if (material_paint == nullptr) {
    return false;
  }
  const MTex &mapping = material_paint->shared_source_mapping;
  return mapping.brush_map_mode != MTEX_MAP_MODE_3D &&
         (int(mapping.mapping_flags) & mtex_flip_random_bits()) != 0;
}

/** Shared body of #BKE_brush_mtex_flip_x / _y: one axis, static bit XOR random draw. */
static bool brush_mtex_flip_axis(const Paint *paint,
                                 const MTex &mtex,
                                 const eBrushTextureSlot slot,
                                 const bool x)
{
  /* Object space samples the texture at a 3D point, so there is no 2D coordinate to mirror and
   * every sampler skips the flip in that mode. Enforcing it here keeps the stroke paths and the
   * previews (which read the same helper) from disagreeing on a #MTEX_MAP_MODE_3D slot. */
  if (mtex.brush_map_mode == MTEX_MAP_MODE_3D) {
    return false;
  }
  const eMTex_BrushMappingFlags static_bit = x ? MTEX_MAPPING_FLIP_X : MTEX_MAPPING_FLIP_Y;
  const eMTex_BrushMappingFlags random_bit = x ? MTEX_MAPPING_FLIP_X_RANDOM :
                                                MTEX_MAPPING_FLIP_Y_RANDOM;
  bool flip = (mtex.mapping_flags & static_bit) != 0;
  if ((mtex.mapping_flags & random_bit) != 0) {
    flip = flip != brush_tex_flip_random(paint, slot, x);
  }
  return flip;
}

bool BKE_brush_mtex_flip_x(const Paint *paint, const MTex &mtex, const eBrushTextureSlot slot)
{
  return brush_mtex_flip_axis(paint, mtex, slot, true);
}

bool BKE_brush_mtex_flip_y(const Paint *paint, const MTex &mtex, const eBrushTextureSlot slot)
{
  return brush_mtex_flip_axis(paint, mtex, slot, false);
}

/** Wrap a stencil coordinate into `[-dim, dim)` so the stencil repeats instead of cutting off
 * (#MTEX_MAPPING_STENCIL_TILE_X / _Y, Substance Painter-like Stencil Tiling). A non-positive
 * dimension has no finite tile to repeat, so it keeps the coordinate; the samplers then treat the
 * axis as untiled and let the outside-is-empty rule reject it. */
float BKE_brush_stencil_wrap_coord(const float x, const float dim)
{
  if (!(dim > 0.0f)) {
    return x;
  }
  const float span = 2.0f * dim;
  float tiled = std::fmod(x, span);
  if (tiled < -dim) {
    tiled += span;
  }
  if (tiled >= dim) {
    tiled -= span;
  }
  return tiled;
}

/** Mirrors the sampled coordinates of an already resolved flip pair. Shared by every sampler. */
static void mtex_flip_coords(const bool flip_x, const bool flip_y, float &x, float &y)
{
  if (flip_x) {
    x = -x;
  }
  if (flip_y) {
    y = -y;
  }
}

void BKE_brush_texture_invert_value(const bool has_rgb, float *r_intensity, float r_rgba[4])
{
  if (has_rgb) {
    r_rgba[3] = 1.0f - r_rgba[3];
    *r_intensity = 1.0f - *r_intensity;
  }
  else {
    *r_intensity = 1.0f - *r_intensity;
    r_rgba[0] = r_rgba[1] = r_rgba[2] = *r_intensity;
  }
}

void BKE_brush_texture_invert_apply(const eBrushTextureSlot slot,
                                    const Brush &brush,
                                    const bool has_rgb,
                                    float *r_intensity,
                                    float r_rgba[4])
{
  if (slot != eBrushTextureSlot::Brush || (brush.flag2 & BRUSH_TEXTURE_INVERT) == 0) {
    return;
  }
  BKE_brush_texture_invert_value(has_rgb, r_intensity, r_rgba);
}

float BKE_brush_sample_tex_3d(const Paint *paint,
                              const Brush *br,
                              const MTex *mtex,
                              const eBrushTextureSlot slot,
                              const float3 &point,
                              float4 &rgba,
                              const int thread,
                              ImagePool *pool,
                              const bool apply_texture_clip)
{
  const bke::PaintRuntime *paint_runtime = paint->runtime;
  float intensity = 1.0;
  bool hasrgb = false;

  if (mtex == nullptr || mtex->tex == nullptr) {
    intensity = 1;
  }
  else if (mtex->brush_map_mode == MTEX_MAP_MODE_3D) {
    /* Get strength by feeding the vertex
     * location directly into a texture */
    hasrgb = RE_texture_evaluate(mtex, point, thread, pool, false, false, &intensity, rgba);
  }
  else if (mtex->brush_map_mode == MTEX_MAP_MODE_STENCIL) {
    float rotation = -mtex->rot;
    const float2 point_2d = point.xy();
    float x, y;

    x = point_2d[0] - br->stencil_pos[0];
    y = point_2d[1] - br->stencil_pos[1];

    if (rotation > 0.001f || rotation < -0.001f) {
      const float angle = atan2f(y, x) + rotation;
      const float flen = sqrtf(x * x + y * y);

      x = flen * cosf(angle);
      y = flen * sinf(angle);
    }

    /* A tiled axis needs a positive dimension: without one there is no finite tile, so the axis
     * stays untiled and the outside-is-empty rule below rejects the sample. */
    const bool tile_x = (mtex->mapping_flags & MTEX_MAPPING_STENCIL_TILE_X) != 0 &&
                        br->stencil_dimension[0] > 0.0f;
    const bool tile_y = (mtex->mapping_flags & MTEX_MAPPING_STENCIL_TILE_Y) != 0 &&
                        br->stencil_dimension[1] > 0.0f;
    if (tile_x) {
      x = BKE_brush_stencil_wrap_coord(x, br->stencil_dimension[0]);
    }
    if (tile_y) {
      y = BKE_brush_stencil_wrap_coord(y, br->stencil_dimension[1]);
    }
    /* A tiled axis repeats past the stencil bounds instead of cutting off, so only the untiled
     * axes keep the outside-is-empty rule. */
    if ((!tile_x && fabsf(x) > br->stencil_dimension[0]) ||
        (!tile_y && fabsf(y) > br->stencil_dimension[1]))
    {
      zero_v4(rgba);
      return 0.0f;
    }
    x /= (br->stencil_dimension[0]);
    y /= (br->stencil_dimension[1]);

    /* The slot's flip contract: static bits XOR this dab's random draw, resolved once per sample.
     * The helpers read a 3D slot as unflipped, but this branch is stencil-mapped by definition. */
    mtex_flip_coords(BKE_brush_mtex_flip_x(paint, *mtex, slot),
                     BKE_brush_mtex_flip_y(paint, *mtex, slot),
                     x,
                     y);

    float3 co(x, y, 0.0f);
    hasrgb = RE_texture_evaluate(mtex, co, thread, pool, false, false, &intensity, rgba);
  }
  else {
    float rotation = -mtex->rot;
    const float2 point_2d = point.xy();
    float x = 0.0f, y = 0.0f; /* Quite warnings */
    float invradius = 1.0f;   /* Quite warnings */

    if (mtex->brush_map_mode == MTEX_MAP_MODE_VIEW) {
      /* keep coordinates relative to mouse */

      rotation -= paint_runtime->brush_rotation;

      x = point_2d[0] - paint_runtime->tex_mouse[0];
      y = point_2d[1] - paint_runtime->tex_mouse[1];

      /* use pressure adjusted size for fixed mode */
      invradius = 1.0f / paint_runtime->pixel_radius;
    }
    else if (mtex->brush_map_mode == MTEX_MAP_MODE_TILED) {
      /* leave the coordinates relative to the screen */

      /* use unadjusted size for tiled mode */
      invradius = 1.0f / paint_runtime->start_pixel_radius;

      x = point_2d[0];
      y = point_2d[1];
    }
    else if (mtex->brush_map_mode == MTEX_MAP_MODE_RANDOM) {
      rotation -= paint_runtime->brush_rotation;
      /* these contain a random coordinate */
      x = point_2d[0] - paint_runtime->tex_mouse[0];
      y = point_2d[1] - paint_runtime->tex_mouse[1];

      invradius = 1.0f / paint_runtime->pixel_radius;
    }

    x *= invradius;
    y *= invradius;

    /* it is probably worth optimizing for those cases where
     * the texture is not rotated by skipping the calls to
     * atan2, sqrtf, sin, and cos. */
    if (rotation > 0.001f || rotation < -0.001f) {
      const float angle = atan2f(y, x) + rotation;
      const float flen = sqrtf(x * x + y * y);

      x = flen * cosf(angle);
      y = flen * sinf(angle);
    }

    /* Clip before the aspect correction, so the rectangular boundary matches the one tested by the
     * paint cursor and by the sculpt brush-local bounds check.
     *
     * Tiled and Random sample the texture in absolute screen coordinates (for Random,
     * #bke::PaintRuntime.tex_mouse holds a random offset rather than the brush position, see
     * #BKE_brush_randomize_texture_coords), so `x`/`y` are not brush-relative there and the
     * rectangle bounds must not be tested against them — the rectangular boundary comes from the
     * brush falloff instead. */
    if (apply_texture_clip && br->texture_clip_shape == BRUSH_TEXTURE_CLIP_RECTANGLE &&
        !ELEM(mtex->brush_map_mode, MTEX_MAP_MODE_TILED, MTEX_MAP_MODE_RANDOM))
    {
      if (std::max(std::fabs(x), std::fabs(y)) > 1.0f) {
        zero_v4(rgba);
        return 0.0f;
      }
    }

    x *= paint_runtime->tex_aspect_correction[0];
    y *= paint_runtime->tex_aspect_correction[1];

    mtex_flip_coords(BKE_brush_mtex_flip_x(paint, *mtex, slot),
                     BKE_brush_mtex_flip_y(paint, *mtex, slot),
                     x,
                     y);

    float3 co(x, y, 0.0f);

    hasrgb = RE_texture_evaluate(mtex, co, thread, pool, false, false, &intensity, rgba);
  }

  /* Invert contract: part of the raw sample, before the bias and before any colorspace decode the
   * caller applies (see #BKE_brush_texture_invert_apply). A brush without a texture samples as
   * 1.0 (no clipping), so it must not be inverted either: a leftover #BRUSH_TEXTURE_INVERT would
   * otherwise turn "no texture" into "paint nothing". */
  if (mtex != nullptr && mtex->tex != nullptr) {
    BKE_brush_texture_invert_apply(slot, *br, hasrgb, &intensity, rgba);
  }

  /* The Mask slot applies its bias after channel selection, through
   * #BKE_brush_mask_tex_bias_apply; adding it here as well would double-apply it and put it on the
   * wrong side of the channel. The brush texture keeps the historical pre-channel `+=` order. */
  if (slot != eBrushTextureSlot::Mask) {
    intensity += br->texture_sample_bias;
  }

  if (!hasrgb) {
    rgba[0] = intensity;
    rgba[1] = intensity;
    rgba[2] = intensity;
    rgba[3] = 1.0f;
  }
  /* For consistency, sampling always returns color in linear space */
  else if (paint_runtime->do_linear_conversion) {
    IMB_colormanagement_colorspace_to_scene_linear_v3(rgba, paint_runtime->colorspace);
  }

  return intensity;
}

bool BKE_brush_mask_texture_invert_get(const Brush &brush)
{
  return (brush.flag2 & BRUSH_MASK_TEXTURE_INVERT) != 0;
}

bool BKE_brush_material_mask_texture_active(const Brush &brush)
{
  if (brush.mask_mtex.tex == nullptr) {
    return false;
  }
  /* Stored inverted, so a brush (or file) that predates the setting reads as enabled. */
  return brush.material_paint == nullptr || brush.material_paint->mask_texture_disabled == 0;
}

float BKE_brush_mask_tex_coverage_finish(const Brush &brush, const float raw)
{
  return BKE_brush_mask_coverage_finish(BKE_brush_mask_texture_invert_get(brush), raw);
}

float BKE_brush_mask_tex_bias_apply(const Brush &brush, const float value)
{
  return math::clamp(value - brush.texture_sample_bias, 0.0f, 1.0f);
}

float BKE_brush_sample_masktex(const Paint *paint,
                               Brush *br,
                               const float2 &point,
                               const int thread,
                               ImagePool *pool,
                               const BrushMaskCorrectionSampler *correction_sampler)
{
  const bke::PaintRuntime *paint_runtime = paint->runtime;
  MTex *mtex = &br->mask_mtex;
  if (!BKE_brush_material_mask_texture_active(*br)) {
    /* The checkbox switched the slot's texture out; the assignment itself is kept. */
    return 1.0f;
  }
  /* The Mask slot's flip contract resolves once per sample (see #BKE_brush_mtex_flip_x). */
  const bool flip_x = BKE_brush_mtex_flip_x(paint, *mtex, eBrushTextureSlot::Mask);
  const bool flip_y = BKE_brush_mtex_flip_y(paint, *mtex, eBrushTextureSlot::Mask);
  float intensity = 1.0f;
  float4 dummy_rgba = float4(1.0f);
  bool spatial_used = false;
  const BrushMaskCorrection *correction = BKE_brush_mask_correction_get(*br);

  if (!mtex->tex) {
    return 1.0f;
  }

  /* Use the stroke's resolved sampler when it has one; the local fallback keeps the one-shot
   * contract for callers that have nowhere to store it. */
  BrushMaskCorrectionSampler local_sampler;
  const BrushMaskCorrectionSampler *sampler = correction_sampler;
  if (sampler == nullptr && correction != nullptr) {
    local_sampler = BrushMaskCorrectionSampler::resolve(*br, *mtex, pool);
    sampler = &local_sampler;
  }

  /* One place for both paths: a spatial image filter, when available, replaces the engine sample
   * entirely; otherwise the engine evaluates the texture at \a x / \a y. Keeping them exclusive
   * avoids paying for a texture evaluation whose result a cached map would overwrite. */
  auto sample_mask_texture = [&](const float x, const float y) {
    if (sampler != nullptr) {
      if (const std::optional<float> sampled = sampler->sample_image(x, y)) {
        intensity = *sampled;
        spatial_used = true;
        return;
      }
    }
    const float co[3] = {x, y, 0.0f};
    /* The engine may decline to write the return arguments (an image texture without a pixel
     * buffer, for one), so keep the neutral values a mask should fall back to instead of reading
     * them uninitialized. */
    if (!RE_texture_evaluate(
            mtex, co, thread, pool, false, false, &intensity, dummy_rgba))
    {
      intensity = 1.0f;
      dummy_rgba = float4(1.0f);
    }
  };

  if (mtex->brush_map_mode == MTEX_MAP_MODE_STENCIL) {
    float rotation = -mtex->rot;
    const float2 point_2d = point;
    float x, y;

    x = point_2d[0] - br->mask_stencil_pos[0];
    y = point_2d[1] - br->mask_stencil_pos[1];

    if (rotation > 0.001f || rotation < -0.001f) {
      const float angle = atan2f(y, x) + rotation;
      const float flen = sqrtf(x * x + y * y);

      x = flen * cosf(angle);
      y = flen * sinf(angle);
    }

    /* A tiled axis needs a positive dimension: without one there is no finite tile, so the axis
     * stays untiled and the outside-is-empty rule below rejects the sample. */
    const bool tile_x = (mtex->mapping_flags & MTEX_MAPPING_STENCIL_TILE_X) != 0 &&
                        br->mask_stencil_dimension[0] > 0.0f;
    const bool tile_y = (mtex->mapping_flags & MTEX_MAPPING_STENCIL_TILE_Y) != 0 &&
                        br->mask_stencil_dimension[1] > 0.0f;
    if (tile_x) {
      x = BKE_brush_stencil_wrap_coord(x, br->mask_stencil_dimension[0]);
    }
    if (tile_y) {
      y = BKE_brush_stencil_wrap_coord(y, br->mask_stencil_dimension[1]);
    }
    if ((!tile_x && fabsf(x) > br->mask_stencil_dimension[0]) ||
        (!tile_y && fabsf(y) > br->mask_stencil_dimension[1]))
    {
      zero_v4(dummy_rgba);
      return 0.0f;
    }
    x /= (br->mask_stencil_dimension[0]);
    y /= (br->mask_stencil_dimension[1]);

    mtex_flip_coords(flip_x, flip_y, x, y);

    sample_mask_texture(x, y);
  }
  else {
    float rotation = -mtex->rot;
    const float2 point_2d = point;
    float x = 0.0f, y = 0.0f; /* Quite warnings */
    float invradius = 1.0f;   /* Quite warnings */

    if (mtex->brush_map_mode == MTEX_MAP_MODE_VIEW) {
      /* keep coordinates relative to mouse */

      rotation -= paint_runtime->brush_rotation_sec;

      x = point_2d[0] - paint_runtime->mask_tex_mouse[0];
      y = point_2d[1] - paint_runtime->mask_tex_mouse[1];

      /* use pressure adjusted size for fixed mode */
      invradius = 1.0f / paint_runtime->pixel_radius;
    }
    else if (mtex->brush_map_mode == MTEX_MAP_MODE_TILED) {
      /* leave the coordinates relative to the screen */

      /* use unadjusted size for tiled mode */
      invradius = 1.0f / paint_runtime->start_pixel_radius;

      x = point_2d[0];
      y = point_2d[1];
    }
    else if (mtex->brush_map_mode == MTEX_MAP_MODE_RANDOM) {
      rotation -= paint_runtime->brush_rotation_sec;
      /* these contain a random coordinate */
      x = point_2d[0] - paint_runtime->mask_tex_mouse[0];
      y = point_2d[1] - paint_runtime->mask_tex_mouse[1];

      invradius = 1.0f / paint_runtime->pixel_radius;
    }

    x *= invradius;
    y *= invradius;

    /* it is probably worth optimizing for those cases where
     * the texture is not rotated by skipping the calls to
     * atan2, sqrtf, sin, and cos. */
    if (rotation > 0.001f || rotation < -0.001f) {
      const float angle = atan2f(y, x) + rotation;
      const float flen = sqrtf(x * x + y * y);

      x = flen * cosf(angle);
      y = flen * sinf(angle);
    }

    /* See the note in #BKE_brush_sample_tex_3d: screen-mapped modes have no brush-relative
     * coordinates to test the rectangle bounds against. */
    if (br->texture_clip_shape == BRUSH_TEXTURE_CLIP_RECTANGLE &&
        !ELEM(mtex->brush_map_mode, MTEX_MAP_MODE_TILED, MTEX_MAP_MODE_RANDOM))
    {
      if (std::max(std::fabs(x), std::fabs(y)) > 1.0f) {
        zero_v4(dummy_rgba);
        return 0.0f;
      }
    }

    x *= paint_runtime->mask_tex_aspect_correction[0];
    y *= paint_runtime->mask_tex_aspect_correction[1];

    mtex_flip_coords(flip_x, flip_y, x, y);

    sample_mask_texture(x, y);
  }

  /* Channel selection only when the spatial map did not already do it; the engine sample is the
   * luminance, which is what Luminance means. */
  if (correction != nullptr && !spatial_used) {
    intensity = BKE_brush_mask_correction_channel_value(*correction, intensity, dummy_rgba);
  }

  /* Mask bias is subtracted after channel selection and before pressure (the contract in
   * #BKE_brush_mask_tex_bias_apply), matching the Area path. */
  intensity = BKE_brush_mask_tex_bias_apply(*br, intensity);

  float value = BKE_brush_mask_tex_pressure_apply(*br, *paint, intensity);
  value = BKE_brush_mask_tex_coverage_finish(*br, value);
  /* Pointwise stack after the slot's own invert and before the random influence, matching the
   * fixed order documented in the spec. */
  value = sampler != nullptr ? sampler->apply_pointwise(value) : value;
  return BKE_brush_mask_tex_influence_apply(paint, value);
}

float BKE_brush_mask_tex_influence_apply(const Paint *paint, const float coverage)
{
  if (paint == nullptr || paint->runtime == nullptr) {
    return coverage;
  }
  /* 1 means no clipping, so a weakened factor pulls the coverage toward it. */
  return blender::math::interpolate(1.0f, coverage, paint->runtime->mask_influence_random_value);
}

float BKE_brush_mask_tex_pressure_apply(const Brush &brush, const Paint &paint, float value)
{
  const bke::PaintRuntime *paint_runtime = paint.runtime;
  if (paint_runtime == nullptr) {
    return value;
  }
  switch (brush.mask_pressure) {
    case BRUSH_MASK_PRESSURE_CUTOFF:
      return ((1.0f - value) < paint_runtime->size_pressure_value) ? 1.0f : 0.0f;
    case BRUSH_MASK_PRESSURE_RAMP:
      return paint_runtime->size_pressure_value +
             value * (1.0f - paint_runtime->size_pressure_value);
    default:
      return value;
  }
}

namespace bke {

/* -------------------------------------------------------------------- */
/** \name Mask Texture Lookup Table
 * \{ */

void BrushMaskLut::prepare(const Brush &brush, const float2 &aspect_correction) const
{
  /* Beyond this the table is bigger than evaluating directly is worth (about 19 MB). */
  constexpr int max_cells_per_axis = 4096;
  constexpr int64_t max_cells = int64_t(3072) * 3072;

  this->usable_ = false;
  this->aspect_ = aspect_correction;

  const MTex &mtex = brush.mask_mtex;
  const Tex *tex = mtex.tex;
  /* Node trees and procedural textures depend on state a table cannot capture, and the table pitch
   * is derived from the image resolution. */
  if (tex == nullptr || tex->type != TEX_IMAGE || tex->ima == nullptr || tex->nodetree != nullptr) {
    return;
  }

  void *lock = nullptr;
  ImBuf *ibuf = BKE_image_acquire_ibuf(tex->ima, const_cast<ImageUser *>(&tex->iuser), &lock);
  const int2 image_size = ibuf != nullptr ? int2(ibuf->x, ibuf->y) : int2(0);
  BKE_image_release_ibuf(tex->ima, ibuf, lock);
  if (image_size.x <= 0 || image_size.y <= 0) {
    return;
  }

  /* Every query is `rotate(local) * size + ofs` with `local` inside the footprint square, so its
   * magnitude per axis stays below `sqrt(2) * size + |ofs|` whatever the rotation. */
  const float2 half_extent((1.4142136f * math::abs(mtex.size[0]) + math::abs(mtex.ofs[0])) *
                               math::abs(aspect_correction.x),
                           (1.4142136f * math::abs(mtex.size[1]) + math::abs(mtex.ofs[1])) *
                               math::abs(aspect_correction.y));
  if (!(half_extent.x > 1e-4f) || !(half_extent.y > 1e-4f)) {
    return;
  }

  /* The image spans two texture-space units, so this is one cell per image texel. */
  const double cells_x = std::ceil(double(half_extent.x) * double(image_size.x));
  const double cells_y = std::ceil(double(half_extent.y) * double(image_size.y));
  if (cells_x < 1.0 || cells_y < 1.0 || cells_x > max_cells_per_axis ||
      cells_y > max_cells_per_axis || int64_t(cells_x) * int64_t(cells_y) > max_cells)
  {
    return;
  }

  this->half_extent_ = half_extent;
  this->cells_ = int2(int(cells_x), int(cells_y));
  this->tiles_ = int2((this->cells_.x + tile_size_ - 1) / tile_size_,
                      (this->cells_.y + tile_size_ - 1) / tile_size_);
  this->values_ = Array<uint16_t>(int64_t(this->cells_.x) * this->cells_.y, NoInitialization());
  this->tile_state_ = std::make_unique<std::atomic<uint8_t>[]>(
      size_t(this->tiles_.x) * size_t(this->tiles_.y));
  this->usable_ = true;
}

void BrushMaskLut::bake_tile(
    const Brush &brush, const int tile_x, const int tile_y, const int thread, ImagePool *pool) const
{
  const MTex &mtex = brush.mask_mtex;
  const int x_begin = tile_x * tile_size_;
  const int y_begin = tile_y * tile_size_;
  const int x_end = std::min(x_begin + tile_size_, this->cells_.x);
  const int y_end = std::min(y_begin + tile_size_, this->cells_.y);
  const float2 pitch(2.0f * this->half_extent_.x / float(this->cells_.x),
                     2.0f * this->half_extent_.y / float(this->cells_.y));
  for (int cy = y_begin; cy < y_end; cy++) {
    for (int cx = x_begin; cx < x_end; cx++) {
      const float co[3] = {-this->half_extent_.x + (float(cx) + 0.5f) * pitch.x,
                           -this->half_extent_.y + (float(cy) + 0.5f) * pitch.y,
                           0.0f};
      float value = 1.0f;
      float rgba[4];
      RE_texture_evaluate(&mtex, co, thread, pool, false, false, &value, rgba);
      this->values_[int64_t(cy) * this->cells_.x + cx] = uint16_t(
          math::clamp(value, 0.0f, 1.0f) * 65535.0f + 0.5f);
    }
  }
}

bool BrushMaskLut::tile_ready(
    const Brush &brush, const int cell_x, const int cell_y, const int thread, ImagePool *pool) const
{
  const int tile_x = cell_x / tile_size_;
  const int tile_y = cell_y / tile_size_;
  std::atomic<uint8_t> &state = this->tile_state_[size_t(tile_y) * this->tiles_.x + tile_x];
  if (state.load(std::memory_order_acquire) == 2) {
    return true;
  }
  uint8_t expected = 0;
  if (state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
    this->bake_tile(brush, tile_x, tile_y, thread, pool);
    state.store(2, std::memory_order_release);
    return true;
  }
  /* Another thread is baking it: evaluate directly instead of waiting. */
  return false;
}

bool BrushMaskLut::sample(const Brush &brush,
                          const float2 &aspect_correction,
                          const float x,
                          const float y,
                          const int thread,
                          ImagePool *pool,
                          float &r_value) const
{
  if (!this->prepared_.load(std::memory_order_acquire)) {
    std::lock_guard lock(this->mutex_);
    if (!this->prepared_.load(std::memory_order_relaxed)) {
      this->prepare(brush, aspect_correction);
      this->prepared_.store(true, std::memory_order_release);
    }
  }
  if (!this->usable_ || this->aspect_ != aspect_correction) {
    return false;
  }

  const float fx = (x + this->half_extent_.x) * float(this->cells_.x) /
                       (2.0f * this->half_extent_.x) -
                   0.5f;
  const float fy = (y + this->half_extent_.y) * float(this->cells_.y) /
                       (2.0f * this->half_extent_.y) -
                   0.5f;
  /* Outside the table, or on its edge where the interpolation would need a missing neighbor. */
  if (!(fx >= 0.0f) || !(fy >= 0.0f) || fx > float(this->cells_.x - 1) ||
      fy > float(this->cells_.y - 1))
  {
    return false;
  }

  const int x0 = int(fx);
  const int y0 = int(fy);
  const int x1 = std::min(x0 + 1, this->cells_.x - 1);
  const int y1 = std::min(y0 + 1, this->cells_.y - 1);
  if (!this->tile_ready(brush, x0, y0, thread, pool) ||
      !this->tile_ready(brush, x1, y0, thread, pool) ||
      !this->tile_ready(brush, x0, y1, thread, pool) ||
      !this->tile_ready(brush, x1, y1, thread, pool))
  {
    return false;
  }

  const float tx = fx - float(x0);
  const float ty = fy - float(y0);
  const int64_t row0 = int64_t(y0) * this->cells_.x;
  const int64_t row1 = int64_t(y1) * this->cells_.x;
  const float bottom = math::interpolate(
      float(this->values_[row0 + x0]), float(this->values_[row0 + x1]), tx);
  const float top = math::interpolate(
      float(this->values_[row1 + x0]), float(this->values_[row1 + x1]), tx);
  r_value = math::interpolate(bottom, top, ty) * (1.0f / 65535.0f);
  return true;
}

/** \} */

}  // namespace bke

float BKE_brush_mask_tex_area_coverage_slot(const Brush &brush,
                                            const MTex &mtex,
                                            const eBrushTextureSlot slot,
                                            const bool invert,
                                            const Paint *paint,
                                            const float2 &local,
                                            const float rake_rotation,
                                            const float2 &aspect_correction,
                                            const int thread,
                                            ImagePool *pool,
                                            const bke::BrushMaskLut *lut,
                                            const bool apply_influence_random,
                                            const BrushMaskCorrectionSampler *correction_sampler)
{
  if (mtex.tex == nullptr) {
    return 1.0f;
  }
  if (&mtex == &brush.mask_mtex && !BKE_brush_material_mask_texture_active(brush)) {
    /* The Mask slot's checkbox switches its texture out of the stroke; a legacy slot (mtex in
     * Sculpt) keeps the stock behavior. */
    return 1.0f;
  }

  float local_x = local.x;
  float local_y = local.y;
  const float rotation = -mtex.rot - rake_rotation;
  if (rotation > 0.001f || rotation < -0.001f) {
    const float angle = atan2f(local_y, local_x) + rotation;
    const float len = sqrtf(local_x * local_x + local_y * local_y);
    local_x = len * cosf(angle);
    local_y = len * sinf(angle);
  }

  float x = local_x * mtex.size[0] + mtex.ofs[0];
  float y = local_y * mtex.size[1] + mtex.ofs[1];

  if (brush.texture_clip_shape == BRUSH_TEXTURE_CLIP_RECTANGLE &&
      std::max(std::fabs(x), std::fabs(y)) > 1.0f)
  {
    return 0.0f;
  }

  x *= aspect_correction.x;
  y *= aspect_correction.y;

  /* The slot's flip contract: mirrors the query point the same way #BKE_brush_sample_masktex does
   * (after the aspect correction, before the evaluation). The LUT caches values in mask-texture
   * space, so the flip is a transform of the request, not of the cache, and the same table serves
   * flipped and unflipped queries. The slot passed in decides which random bits apply. */
  mtex_flip_coords(
      BKE_brush_mtex_flip_x(paint, mtex, slot), BKE_brush_mtex_flip_y(paint, mtex, slot), x, y);

  /* Resolve once: the supplied sampler comes from a stroke/chunk, the local one keeps the old
   * per-call contract for callers that have nowhere to store it. Without this, area coverage did
   * `prepare()` twice per sample (once for the map, once for the LUT gate). */
  BrushMaskCorrectionSampler local_sampler;
  const BrushMaskCorrectionSampler *sampler = correction_sampler;
  if (sampler == nullptr && BKE_brush_mask_correction_active(brush)) {
    local_sampler = BrushMaskCorrectionSampler::resolve(brush, mtex, pool);
    sampler = &local_sampler;
  }
  const BrushMaskCorrection *correction = BKE_brush_mask_correction_get(brush);

  float value = 1.0f;
  bool spatial_sample = false;
  if (sampler != nullptr) {
    /* Image-only: the corrected map is built once and sampled bilinearly; anything the filter
     * cannot represent (procedural texture, 3D mapping, missing buffer) falls through to the
     * engine + pointwise path below. */
    if (const std::optional<float> sampled = sampler->sample_image(x, y)) {
      value = *sampled;
      spatial_sample = true;
    }
  }
  /* The LUT bakes the raw engine value of #Brush.mask_mtex: it cannot serve another slot, it is
   * stale once a spatial stage is on, and it only carries the luminance, so a correction reading
   * another channel needs the RGBA. */
  const bool lut_allowed = lut != nullptr && &mtex == &brush.mask_mtex;
  const bool spatial_enabled = sampler != nullptr && sampler->prepared().use_spatial();
  const bool channel_needs_rgba = correction != nullptr &&
                                  correction->channel != BRUSH_MASK_CORRECTION_CHANNEL_LUMINANCE;
  if (!spatial_sample &&
      (!lut_allowed || spatial_enabled || channel_needs_rgba ||
       !lut->sample(brush, aspect_correction, x, y, thread, pool, value)))
  {
    const float co[3] = {x, y, 0.0f};
    float rgba[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    /* Same fallback as #BKE_brush_sample_masktex: never trust the engine to have written its
     * return arguments. */
    if (!RE_texture_evaluate(&mtex, co, thread, pool, false, false, &value, rgba)) {
      value = 1.0f;
      copy_v4_fl(rgba, 1.0f);
    }
    if (correction != nullptr) {
      value = BKE_brush_mask_correction_channel_value(*correction, value, rgba);
    }
  }
  value = BKE_brush_mask_tex_bias_apply(brush, value);
  if (paint != nullptr) {
    value = BKE_brush_mask_tex_pressure_apply(brush, *paint, value);
  }
  /* The slot's own mirror, resolved by the caller: Sculpt uses the brush texture's invert, every
   * other mode the Mask slot's. */
  value = BKE_brush_mask_coverage_finish(invert, value);
  /* Pointwise stack last, before the random influence, see #BKE_brush_sample_masktex. A supplied
   * sampler already holds the prepared stack, so this does not rebuild it. */
  BLI_assert_msg(sampler != nullptr || correction == nullptr,
                 "A Mask correction on a sampling path must use a resolved "
                 "BrushMaskCorrectionSampler; the one-shot apply() borrows the live curve and is "
                 "not safe from worker threads.");
  value = sampler != nullptr ? sampler->apply_pointwise(value) :
                               BKE_brush_mask_correction_apply(brush, value);
  return apply_influence_random ? BKE_brush_mask_tex_influence_apply(paint, value) : value;
}

float BKE_brush_mask_tex_area_coverage(const Brush &brush,
                                       const Paint *paint,
                                       const float2 &local,
                                       const float rake_rotation,
                                       const float2 &aspect_correction,
                                       const int thread,
                                       ImagePool *pool,
                                       const bke::BrushMaskLut *lut,
                                       const bool apply_influence_random,
                                       const BrushMaskCorrectionSampler *correction_sampler)
{
  return BKE_brush_mask_tex_area_coverage_slot(brush,
                                               brush.mask_mtex,
                                               eBrushTextureSlot::Mask,
                                               BKE_brush_mask_texture_invert_get(brush),
                                               paint,
                                               local,
                                               rake_rotation,
                                               aspect_correction,
                                               thread,
                                               pool,
                                               lut,
                                               apply_influence_random,
                                               correction_sampler);
}

/* -------------------------------------------------------------------- */
/** \name Unified Settings
 * \{ */

float3 BKE_brush_color_get(const Paint *paint, const Brush *brush)
{
  if (BKE_paint_use_unified_color(paint)) {
    return paint->unified_paint_settings.color;
  }
  return brush->color;
}

/** Get color jitter settings if enabled. */
std::optional<BrushColorJitterSettings> BKE_brush_color_jitter_get_settings(const Paint *paint,
                                                                            const Brush *brush)
{
  if (BKE_paint_use_unified_color(paint)) {
    if ((paint->unified_paint_settings.flag & UNIFIED_PAINT_COLOR_JITTER) == 0) {
      return std::nullopt;
    }

    const UnifiedPaintSettings &settings = paint->unified_paint_settings;
    return BrushColorJitterSettings{
        settings.color_jitter_flag,
        settings.hsv_jitter[0],
        settings.hsv_jitter[1],
        settings.hsv_jitter[2],
        settings.curve_rand_hue,
        settings.curve_rand_saturation,
        settings.curve_rand_value,
    };
  }

  if ((brush->flag2 & BRUSH_JITTER_COLOR) == 0) {
    return std::nullopt;
  }

  return BrushColorJitterSettings{
      brush->color_jitter_flag,
      brush->hsv_jitter[0],
      brush->hsv_jitter[1],
      brush->hsv_jitter[2],
      brush->curve_rand_hue,
      brush->curve_rand_saturation,
      brush->curve_rand_value,
  };
}

float3 BKE_brush_secondary_color_get(const Paint *paint, const Brush *brush)
{
  if (BKE_paint_use_unified_color(paint)) {
    return paint->unified_paint_settings.secondary_color;
  }
  return brush->secondary_color;
}

void BKE_brush_color_set(Paint *paint, Brush *brush, const float3 &color)
{
  if (BKE_paint_use_unified_color(paint)) {
    UnifiedPaintSettings *ups = &paint->unified_paint_settings;
    copy_v3_v3(ups->color, color);
    BKE_brush_color_sync_legacy(ups);
  }
  else {
    copy_v3_v3(brush->color, color);
    BKE_brush_tag_unsaved_changes(brush);
    BKE_brush_color_sync_legacy(brush);
  }
}

void BKE_brush_color_sync_legacy(Brush *brush)
{
  /* For forward compatibility. */
  linearrgb_to_srgb_v3_v3(brush->rgb, brush->color);
  linearrgb_to_srgb_v3_v3(brush->secondary_rgb, brush->secondary_color);
}

void BKE_brush_color_sync_legacy(UnifiedPaintSettings *ups)
{
  /* For forward compatibility. */
  linearrgb_to_srgb_v3_v3(ups->rgb, ups->color);
  linearrgb_to_srgb_v3_v3(ups->secondary_rgb, ups->secondary_color);
}

/* Be careful about setting size and unprojected size because they depend on one another these
 * functions do not set the other corresponding value this can lead to odd behavior if size and
 * unprojected radius become inconsistent. The biggest problem is that it isn't possible to change
 * unprojected radius because a view context is not available. My usual solution to this is to use
 * the ratio of change of the size to change the unprojected radius. Not completely convinced that
 * is correct. In any case, a better solution is needed to prevent inconsistency. */

void BKE_brush_size_set(Paint *paint, Brush *brush, int size)
{
  UnifiedPaintSettings *ups = &paint->unified_paint_settings;

  /* make sure range is sane */
  CLAMP(size, 1, MAX_BRUSH_PIXEL_DIAMETER);

  if (BKE_paint_use_unified_size(paint)) {
    ups->size = size;
  }
  else {
    brush->size = size;
    BKE_brush_tag_unsaved_changes(brush);
  }
}

int BKE_brush_size_get(const Paint *paint, const Brush *brush)
{
  const UnifiedPaintSettings *ups = &paint->unified_paint_settings;

  if (BKE_paint_use_unified_size(paint)) {
    return ups->size;
  }
  return brush->size;
}

float BKE_brush_radius_get(const Paint *paint, const Brush *brush)
{
  return BKE_brush_size_get(paint, brush) / 2.0f;
}

bool BKE_brush_use_locked_size(const Paint *paint, const Brush *brush)
{
  const short us_flag = paint->unified_paint_settings.flag;

  return (us_flag & UNIFIED_PAINT_SIZE) ? (us_flag & UNIFIED_PAINT_BRUSH_LOCK_SIZE) != 0 :
                                          (brush->flag & BRUSH_LOCK_SIZE) != 0;
}

bool BKE_brush_use_size_pressure(const Brush *brush)
{
  return brush->flag & BRUSH_SIZE_PRESSURE;
}

bool BKE_brush_use_alpha_pressure(const Brush *brush)
{
  return brush->flag & BRUSH_ALPHA_PRESSURE;
}

float BKE_brush_pressure_floor_apply(float value, float floor)
{
  const float clamped_floor = clamp_f(floor, 0.0f, 1.0f);
  return clamped_floor + (1.0f - clamped_floor) * value;
}

float BKE_brush_size_pressure_evaluate(const Brush &brush, float pressure)
{
  if (!BKE_brush_use_size_pressure(&brush)) {
    return 1.0f;
  }
  return BKE_brush_pressure_floor_apply(
      BKE_curvemapping_evaluateF(brush.curve_size, 0, pressure), brush.size_min);
}

float BKE_brush_strength_pressure_evaluate(const Brush &brush, float pressure)
{
  if (!BKE_brush_use_alpha_pressure(&brush)) {
    return 1.0f;
  }
  return BKE_brush_pressure_floor_apply(
      BKE_curvemapping_evaluateF(brush.curve_strength, 0, pressure), brush.strength_min);
}

float BKE_brush_flow_pressure_evaluate(const Brush &brush, float pressure)
{
  float flow = brush.flow;
  if (brush.paint_flags & BRUSH_PAINT_FLOW_PRESSURE) {
    flow *= (brush.paint_flags & BRUSH_PAINT_FLOW_PRESSURE_INVERT) ? 1.0f - pressure : pressure;
  }
  return flow;
}

void BKE_brush_unprojected_size_set(Paint *paint, Brush *brush, float unprojected_size)
{
  UnifiedPaintSettings *ups = &paint->unified_paint_settings;

  if (BKE_paint_use_unified_size(paint)) {
    ups->unprojected_size = unprojected_size;
  }
  else {
    brush->unprojected_size = unprojected_size;
    BKE_brush_tag_unsaved_changes(brush);
  }
}

float BKE_brush_unprojected_size_get(const Paint *paint, const Brush *brush)
{
  const UnifiedPaintSettings *ups = &paint->unified_paint_settings;
  if (BKE_paint_use_unified_size(paint)) {
    return ups->unprojected_size;
  }
  return brush->unprojected_size;
}

float BKE_brush_unprojected_radius_get(const Paint *paint, const Brush *brush)
{
  return BKE_brush_unprojected_size_get(paint, brush) / 2.0f;
}

void BKE_brush_scale_unprojected_size(float *unprojected_size,
                                      int new_brush_size,
                                      int old_brush_size)
{
  float scale = new_brush_size;
  /* avoid division by zero */
  if (old_brush_size != 0) {
    scale /= float(old_brush_size);
  }
  (*unprojected_size) *= scale;
}

void BKE_brush_scale_size(int *r_brush_size,
                          float new_unprojected_size,
                          float old_unprojected_size)
{
  float scale = new_unprojected_size;
  /* avoid division by zero */
  if (old_unprojected_size != 0) {
    scale /= new_unprojected_size;
  }
  (*r_brush_size) = int(float(*r_brush_size) * scale);
}

void BKE_brush_alpha_set(Paint *paint, Brush *brush, float alpha)
{
  UnifiedPaintSettings *ups = &paint->unified_paint_settings;

  if (BKE_paint_use_unified_strength(paint)) {
    ups->alpha = alpha;
  }
  else {
    brush->alpha = alpha;
    BKE_brush_tag_unsaved_changes(brush);
  }
}

float BKE_brush_alpha_get(const Paint *paint, const Brush *brush)
{
  const UnifiedPaintSettings *ups = &paint->unified_paint_settings;

  if (BKE_paint_use_unified_strength(paint)) {
    return ups->alpha;
  }
  return brush->alpha;
}

float BKE_brush_weight_get(const Paint *paint, const Brush *brush)
{
  const UnifiedPaintSettings *ups = &paint->unified_paint_settings;

  return (ups->flag & UNIFIED_PAINT_WEIGHT) ? ups->weight : brush->weight;
}

void BKE_brush_weight_set(Paint *paint, Brush *brush, float value)
{
  UnifiedPaintSettings *ups = &paint->unified_paint_settings;

  if (ups->flag & UNIFIED_PAINT_WEIGHT) {
    ups->weight = value;
  }
  else {
    brush->weight = value;
    BKE_brush_tag_unsaved_changes(brush);
  }
}

int BKE_brush_input_samples_get(const Paint *paint, const Brush *brush)
{
  const UnifiedPaintSettings *ups = &paint->unified_paint_settings;

  return (ups->flag & UNIFIED_PAINT_INPUT_SAMPLES) ? ups->input_samples : brush->input_samples;
}

void BKE_brush_input_samples_set(Paint *paint, Brush *brush, int value)
{
  UnifiedPaintSettings *ups = &paint->unified_paint_settings;

  if (ups->flag & UNIFIED_PAINT_INPUT_SAMPLES) {
    ups->input_samples = value;
  }
  else {
    brush->input_samples = value;
    BKE_brush_tag_unsaved_changes(brush);
  }
}

/** \} */

float2 BKE_brush_jitter_pos(const Paint &paint, const Brush &brush, const float2 &pos)
{
  float2 rand_pos;
  float spread;
  int diameter;

  const eBrushJitterAxis jitter_axis = eBrushJitterAxis(brush.jitter_axis);
  if (jitter_axis == BRUSH_JITTER_AXIS_X) {
    /* Single-axis jitter samples the axis uniformly (#Brush.jitter_axis). */
    rand_pos[0] = BLI_rng_get_float(brush_rng) - 0.5f;
    rand_pos[1] = 0.0f;
  }
  else if (jitter_axis == BRUSH_JITTER_AXIS_Y) {
    rand_pos[0] = 0.0f;
    rand_pos[1] = BLI_rng_get_float(brush_rng) - 0.5f;
  }
  else {
    do {
      rand_pos[0] = BLI_rng_get_float(brush_rng) - 0.5f;
      rand_pos[1] = BLI_rng_get_float(brush_rng) - 0.5f;
    } while (len_squared_v2(rand_pos) > square_f(0.5f));
  }

  if (brush.flag & BRUSH_ABSOLUTE_JITTER) {
    diameter = 2 * brush.jitter_absolute;
    spread = 1.0;
  }
  else {
    diameter = 2 * BKE_brush_radius_get(&paint, &brush);
    spread = brush.jitter;
  }
  /* find random position within a circle of diameter 1 */
  return float2(pos[0] + 2 * rand_pos[0] * diameter * spread,
                pos[1] + 2 * rand_pos[1] * diameter * spread);
}

void BKE_brush_randomize_texture_coords(Paint *paint, bool mask)
{
  bke::PaintRuntime &paint_runtime = *paint->runtime;
  /* we multiply with brush radius as an optimization for the brush
   * texture sampling functions */
  if (mask) {
    paint_runtime.mask_tex_mouse[0] = BLI_rng_get_float(brush_rng) * paint_runtime.pixel_radius;
    paint_runtime.mask_tex_mouse[1] = BLI_rng_get_float(brush_rng) * paint_runtime.pixel_radius;
  }
  else {
    paint_runtime.tex_mouse[0] = BLI_rng_get_float(brush_rng) * paint_runtime.pixel_radius;
    paint_runtime.tex_mouse[1] = BLI_rng_get_float(brush_rng) * paint_runtime.pixel_radius;
  }
}

namespace bke::brush {
void common_pressure_curves_init(Brush &brush)
{
  BKE_curvemapping_init(brush.curve_size);
  BKE_curvemapping_init(brush.curve_strength);
  BKE_curvemapping_init(brush.curve_jitter);
  BKE_curvemapping_init(brush.curve_distance_falloff);
}
}  // namespace bke::brush

void BKE_brush_calc_curve_factors(const eBrushCurvePreset preset,
                                  const CurveMapping *cumap,
                                  const Span<float> distances,
                                  const float brush_radius,
                                  const MutableSpan<float> factors)
{
  PRF_scope(ProfileCategory::Editor);
  BLI_assert(factors.size() == distances.size());

  const float radius_rcp = math::rcp(brush_radius);
  switch (preset) {
    case BRUSH_CURVE_CUSTOM: {
      for (const int i : distances.index_range()) {
        const float distance = distances[i];
        if (distance >= brush_radius) {
          factors[i] = 0.0f;
          continue;
        }
        factors[i] *= BKE_curvemapping_evaluateF(cumap, 0, distance * radius_rcp);
      }
      break;
    }
    case BRUSH_CURVE_SHARP: {
      for (const int i : distances.index_range()) {
        const float distance = distances[i];
        if (distance >= brush_radius) {
          factors[i] = 0.0f;
          continue;
        }
        const float factor = 1.0f - distance * radius_rcp;
        factors[i] *= factor * factor;
      }
      break;
    }
    case BRUSH_CURVE_SMOOTH: {
      for (const int i : distances.index_range()) {
        const float distance = distances[i];
        if (distance >= brush_radius) {
          factors[i] = 0.0f;
          continue;
        }
        const float factor = 1.0f - distance * radius_rcp;
        factors[i] *= 3.0f * factor * factor - 2.0f * factor * factor * factor;
      }
      break;
    }
    case BRUSH_CURVE_SMOOTHER: {
      for (const int i : distances.index_range()) {
        const float distance = distances[i];
        if (distance >= brush_radius) {
          factors[i] = 0.0f;
          continue;
        }
        const float factor = 1.0f - distance * radius_rcp;
        factors[i] *= pow3f(factor) * (factor * (factor * 6.0f - 15.0f) + 10.0f);
      }
      break;
    }
    case BRUSH_CURVE_ROOT: {
      for (const int i : distances.index_range()) {
        const float distance = distances[i];
        if (distance >= brush_radius) {
          factors[i] = 0.0f;
          continue;
        }
        const float factor = 1.0f - distance * radius_rcp;
        factors[i] *= sqrtf(factor);
      }
      break;
    }
    case BRUSH_CURVE_LIN: {
      for (const int i : distances.index_range()) {
        const float distance = distances[i];
        if (distance >= brush_radius) {
          factors[i] = 0.0f;
          continue;
        }
        const float factor = 1.0f - distance * radius_rcp;
        factors[i] *= factor;
      }
      break;
    }
    case BRUSH_CURVE_CONSTANT: {
      for (const int i : distances.index_range()) {
        const float distance = distances[i];
        if (distance >= brush_radius) {
          factors[i] = 0.0f;
        }
      }
      break;
    }
    case BRUSH_CURVE_SPHERE: {
      for (const int i : distances.index_range()) {
        const float distance = distances[i];
        if (distance >= brush_radius) {
          factors[i] = 0.0f;
          continue;
        }
        const float factor = 1.0f - distance * radius_rcp;
        factors[i] *= sqrtf(2 * factor - factor * factor);
      }
      break;
    }
    case BRUSH_CURVE_POW4: {
      for (const int i : distances.index_range()) {
        const float distance = distances[i];
        if (distance >= brush_radius) {
          factors[i] = 0.0f;
          continue;
        }
        const float factor = 1.0f - distance * radius_rcp;
        factors[i] *= factor * factor * factor * factor;
      }
      break;
    }
    case BRUSH_CURVE_INVSQUARE: {
      for (const int i : distances.index_range()) {
        const float distance = distances[i];
        if (distance >= brush_radius) {
          factors[i] = 0.0f;
          continue;
        }
        const float factor = 1.0f - distance * radius_rcp;
        factors[i] *= factor * (2.0f - factor);
      }
      break;
    }
  }
}

float BKE_brush_curve_strength(const eBrushCurvePreset preset,
                               const CurveMapping *cumap,
                               const float distance,
                               const float brush_radius)
{
  BLI_assert(distance >= 0.0f);
  BLI_assert(brush_radius >= 0.0f);

  float p = distance;
  float strength = 1.0f;

  if (p >= brush_radius) {
    return 0;
  }

  p = p / brush_radius;
  p = 1.0f - p;

  switch (preset) {
    case BRUSH_CURVE_CUSTOM:
      strength = BKE_curvemapping_evaluateF(cumap, 0, 1.0f - p);
      break;
    case BRUSH_CURVE_SHARP:
      strength = p * p;
      break;
    case BRUSH_CURVE_SMOOTH:
      strength = 3.0f * p * p - 2.0f * p * p * p;
      break;
    case BRUSH_CURVE_SMOOTHER:
      strength = pow3f(p) * (p * (p * 6.0f - 15.0f) + 10.0f);
      break;
    case BRUSH_CURVE_ROOT:
      strength = sqrtf(p);
      break;
    case BRUSH_CURVE_LIN:
      strength = p;
      break;
    case BRUSH_CURVE_CONSTANT:
      strength = 1.0f;
      break;
    case BRUSH_CURVE_SPHERE:
      strength = sqrtf(2 * p - p * p);
      break;
    case BRUSH_CURVE_POW4:
      strength = p * p * p * p;
      break;
    case BRUSH_CURVE_INVSQUARE:
      strength = p * (2.0f - p);
      break;
  }

  return strength;
}

float BKE_brush_curve_strength(const Brush *br, float p, const float len)
{
  return BKE_brush_curve_strength(
      eBrushCurvePreset(br->curve_distance_falloff_preset), br->curve_distance_falloff, p, len);
}

float BKE_brush_curve_strength_clamped(const Brush *br, float p, const float len)
{
  float strength = BKE_brush_curve_strength(br, p, len);

  CLAMP(strength, 0.0f, 1.0f);

  return strength;
}

static const MTex *brush_radial_preview_mtex(const Brush *br,
                                             const bool use_secondary,
                                             MTex &r_storage,
                                             eMaterialPaintChannel *r_channel = nullptr,
                                             bool *r_is_channel = nullptr)
{
  if (r_channel != nullptr) {
    *r_channel = PAINT_MATERIAL_CHANNEL_BASE_COLOR;
  }
  if (r_is_channel != nullptr) {
    *r_is_channel = false;
  }
  /* Image Paint F / Shift+F set #RadialControl.use_secondary_tex because the keymap also binds
   * mask-texture rotation (Ctrl+Alt+F). With no mask texture that would preview an empty slot
   * (solid black). Fall through to the primary / Material Paint source, matching Ctrl+F. */
  if (use_secondary && br->mask_mtex.tex != nullptr) {
    return &br->mask_mtex;
  }
  if (br->mtex.tex != nullptr) {
    return &br->mtex;
  }
  if (br->material_paint == nullptr) {
    return &br->mtex;
  }
  const BrushMaterialPaint &brush_paint = *br->material_paint;
  /* Radial control only has the Brush, so there is no #Paint to take a visibility set from. */
  const PaintModeSettings mode_settings{};
  if (BKE_paint_material_preview_mtex_get(
          brush_paint, mode_settings, PAINT_MATERIAL_CHANNELS_VISIBLE_ALL, r_storage, r_channel))
  {
    if (r_is_channel != nullptr) {
      *r_is_channel = true;
    }
    return &r_storage;
  }
  /* Same priority as the cursor overlay, but ignore canvas/visibility so F still previews a
   * source when #PaintModeSettings is not in context (radial control only has the Brush). */
  for (const eMaterialPaintChannel channel : BKE_paint_material_channel_preview_order()) {
    const BrushMaterialPaintChannel &paint_channel = brush_paint.channels[channel];
    if (paint_channel.use == 0 || !BKE_paint_material_channel_has_source(paint_channel)) {
      continue;
    }
    BKE_paint_material_channel_effective_mtex(brush_paint, paint_channel, r_storage);
    if (r_channel != nullptr) {
      *r_channel = channel;
    }
    if (r_is_channel != nullptr) {
      *r_is_channel = true;
    }
    return &r_storage;
  }
  return &br->mtex;
}

/**
 * The Mask layer (#Brush.mask_mtex) that cuts a PBR brush's preview, exactly like it cuts the
 * stroke. Null for other brushes, where the Mask is the legacy secondary texture previewed on its
 * own (Ctrl+Alt+F), and when the Mask is the texture being previewed.
 */
static const MTex *brush_radial_stroke_mask_mtex(const Brush *br,
                                                 const bool use_secondary,
                                                 const MTex *previewed)
{
  if (use_secondary || br->material_paint == nullptr ||
      !BKE_brush_material_mask_texture_active(*br) || br->mask_mtex.tex == previewed->tex)
  {
    return nullptr;
  }
  return &br->mask_mtex;
}

/**
 * Optional inputs of the texture preview that only the corrected previews need -- the Correction
 * preview and the radial control's channel preview. Left at their defaults, #brush_gen_texture
 * previews the radial-control priority slot exactly like the stock bake did.
 */
struct BrushTexturePreviewExtra {
  /** Pin the previewed slot instead of #brush_radial_preview_mtex's priority. */
  const MTex *mtex = nullptr;
  /** The channel #mtex belongs to, when it is a Material Paint channel source. Two channels can
   * share one #Tex, so the channel cannot be found back from the texture. */
  const eMaterialPaintChannel *channel = nullptr;
  /** Apply the channel's "Correction Image" to every sampled texel. */
  bool apply_corrections = false;
};

/* TODO: should probably be unified with BrushPainter stuff? */
static bool brush_gen_texture(const Brush *br,
                              const int side,
                              const bool use_secondary,
                              float *rect,
                              bool *r_is_color,
                              const ImBuf *material_source_ibuf,
                              const MTex *material_source_mtex,
                              const BrushTexturePreviewExtra &extra = {})
{
  MTex material_preview = {};
  /* In Source Mode: Material no channel has a #Tex, so the caller resolves the pixels from the
   * bake and hands them over; the #MTex then carries placement only. */
  const bool use_material_source = material_source_ibuf != nullptr &&
                                   material_source_mtex != nullptr;
  const MTex *mtex = extra.mtex;
  if (mtex == nullptr) {
    mtex = use_material_source ? material_source_mtex :
                                 brush_radial_preview_mtex(br, use_secondary, material_preview);
  }
  if (!use_material_source && mtex->tex == nullptr) {
    return false;
  }
  const MTex *mask_mtex = brush_radial_stroke_mask_mtex(br, use_secondary, mtex);
  const bool is_color_preview = use_material_source ||
                                (mtex != &br->mtex && mtex != &br->mask_mtex);
  /* Which slot is previewed, so the flip and invert contract below matches what the stroke does:
   * the brush texture takes both, the Mask slot takes its own flip only, a PBR channel source
   * reads the shared source mapping's flip and never the brush texture's invert. */
  eBrushTextureSlot preview_slot = eBrushTextureSlot::ChannelSource;
  if (mtex == &br->mask_mtex) {
    preview_slot = eBrushTextureSlot::Mask;
  }
  else if (mtex == &br->mtex) {
    preview_slot = eBrushTextureSlot::Brush;
  }
  /* The slot's static flip resolves once for the whole preview; the per-dab random flip is stroke
   * state the preview cannot see (no #Paint here, see #BKE_brush_mtex_flip_x). */
  bool preview_flip_x = false;
  bool preview_flip_y = false;
  if (preview_slot == eBrushTextureSlot::ChannelSource) {
    if (br->material_paint != nullptr &&
        br->material_paint->shared_source_mapping.brush_map_mode != MTEX_MAP_MODE_3D)
    {
      const eMTex_BrushMappingFlags flags =
          br->material_paint->shared_source_mapping.mapping_flags;
      preview_flip_x = (flags & MTEX_MAPPING_FLIP_X) != 0;
      preview_flip_y = (flags & MTEX_MAPPING_FLIP_Y) != 0;
    }
  }
  else {
    preview_flip_x = BKE_brush_mtex_flip_x(nullptr, *mtex, preview_slot);
    preview_flip_y = BKE_brush_mtex_flip_y(nullptr, *mtex, preview_slot);
  }
  if (r_is_color != nullptr) {
    *r_is_color = is_color_preview;
  }

  ImagePool *pool = BKE_image_pool_new();
  /* #RE_texture_evaluate returns byte-buffer values in the image's stored encoding, not scene
   * linear. Match the paint cursor overlay: linearize sRGB (or other display spaces), then encode
   * once for the GPU. Data/"Non-Color" spaces are already the stored 0–1 values — applying
   * #linearrgb_to_srgb on top washes the preview. */
  bool convert_to_linear = false;
  const ColorSpace *colorspace = nullptr;
  bool colorspace_is_data = false;
  if (is_color_preview && mtex->tex != nullptr && mtex->tex->type == TEX_IMAGE &&
      mtex->tex->ima != nullptr)
  {
    ImBuf *tex_ibuf = BKE_image_pool_acquire_ibuf(mtex->tex->ima, &mtex->tex->iuser, pool);
    if (tex_ibuf != nullptr && tex_ibuf->float_data() == nullptr) {
      convert_to_linear = true;
      colorspace = tex_ibuf->byte_buffer.colorspace;
      colorspace_is_data = IMB_colormanagement_space_is_data(colorspace);
    }
    BKE_image_pool_release_ibuf(mtex->tex->ima, tex_ibuf, pool);
  }

  const float2 aspect = BKE_brush_get_aspect_correction(mtex, nullptr);
  const float2 mask_aspect = mask_mtex != nullptr ? BKE_brush_get_aspect_correction(mask_mtex,
                                                                                    nullptr) :
                                                    float2(1.0f);

  /* The previewed channel's "Correction Image", resolved once for the whole buffer like the
   * stroke and the cursor overlay resolve theirs: preparing the stack per texel would redo the
   * divisions every sample. Null when the channel must not be corrected (Source Mode: Material,
   * the tangent-space Normal map, the stage switched off) and the preview stays uncorrected. */
  const BrushMaterialPaintCorrection *channel_correction = nullptr;
  if (extra.apply_corrections && extra.channel != nullptr && br->material_paint != nullptr) {
    channel_correction = BKE_brush_material_paint_correction_for_channel(*br->material_paint,
                                                                         *extra.channel);
  }

  const float step = 2.0f / side;
  int ix, iy;
  float x, y;

  /* Normalized canonical view coords; write RGBA (the ImBuf is 4-channel). */
  for (y = -1.0, iy = 0; iy < side; iy++, y += step) {
    for (x = -1.0, ix = 0; ix < side; ix++, x += step) {
      const float co[3] = {x * aspect[0], y * aspect[1], 0.0f};

      float intensity;
      float rgba[4];
      bool has_rgb;
      float source_alpha = 1.0f;
      if (use_material_source) {
        /* Same placement as the cursor overlay and the stroke: #MTex size/ofs, the [-1, 1] to
         * [0, 1] remap, then a wrapped bilinear fetch. A baked buffer has no #Tex and therefore
         * no extension mode of its own, so it always repeats. */
        const float vx = mtex->size[0] * (x + mtex->ofs[0]);
        const float vy = mtex->size[1] * (y + mtex->ofs[1]);
        const float4 sampled = imbuf::interpolate_bilinear_wrap_fl(
            material_source_ibuf,
            (vx + 1.0f) * 0.5f * float(material_source_ibuf->x),
            (vy + 1.0f) * 0.5f * float(material_source_ibuf->y));
        copy_v4_v4(rgba, sampled);
        /* A baked layer is transparent where it has no content, and those texels hold black. Keep
         * the alpha so the preview shows the hole, and undo its pull on the color at the edges:
         * black texels add nothing to the sum, so dividing by alpha restores the color. */
        source_alpha = math::clamp(sampled.w, 0.0f, 1.0f);
        if (source_alpha > 1e-4f) {
          mul_v3_fl(rgba, 1.0f / source_alpha);
        }
        intensity = IMB_colormanagement_get_luminance(sampled);
        has_rgb = true;
      }
      else {
        /* Preview the slot's flip; #preview_slot gates the invert to the brush texture only, the
         * same rule the stroke's samplers follow. Applied before any bias-like step, matching the
         * invert contract (#BKE_brush_texture_invert_apply). */
        float co_flipped[3] = {co[0], co[1], co[2]};
        mtex_flip_coords(preview_flip_x, preview_flip_y, co_flipped[0], co_flipped[1]);
        has_rgb = RE_texture_evaluate(mtex, co_flipped, 0, pool, false, false, &intensity, rgba);
        BKE_brush_texture_invert_apply(preview_slot, *br, has_rgb, &intensity, rgba);
      }
      float *px = &rect[(iy * side + ix) * 4];
      if (has_rgb && is_color_preview) {
        if (convert_to_linear && colorspace != nullptr && !colorspace_is_data) {
          IMB_colormanagement_colorspace_to_scene_linear_v3(rgba, colorspace);
        }
        /* "Correction Image" of the previewed channel, applied in the same linear state the
         * stroke's #finish_color_sample corrects: after the decode, before the single encode for
         * the GPU (the cursor overlay keeps the same order). */
        if (channel_correction != nullptr) {
          BKE_brush_material_paint_correction_apply_rgb(*channel_correction, rgba);
        }
        if (convert_to_linear && colorspace != nullptr && !colorspace_is_data) {
          linearrgb_to_srgb_v3_v3(rgba, rgba);
        }
        else if (!convert_to_linear) {
          /* Float buffers are already scene linear. */
          linearrgb_to_srgb_v3_v3(rgba, rgba);
        }
        px[0] = rgba[0];
        px[1] = rgba[1];
        px[2] = rgba[2];
        px[3] = source_alpha;
      }
      else {
        if (channel_correction != nullptr) {
          /* The cursor overlay and the scalar stroke samplers add #texture_sample_bias before the
           * channel correction; without it the preview drifts from what the stroke writes. */
          intensity += br->texture_sample_bias;
          /* The scalar correction through the channel's own stored range, the same order the
           * stroke's scalar sources and the cursor's intensity overlay keep: correction, then
           * clamp. */
          const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(*extra.channel);
          intensity = BKE_brush_material_paint_correction_apply_value(
              *channel_correction,
              BKE_paint_material_channel_value_encode(*extra.channel, info.value_min),
              BKE_paint_material_channel_value_encode(*extra.channel, info.value_max),
              intensity);
          /* Clamp to avoid precision overflow. */
          CLAMP(intensity, 0.0f, 1.0f);
        }
        /* Classic intensity preview. #radial_control_paint_tex tints this with the brush fill
         * color, which is black for brushes without a color property (any deform brush), so the
         * pattern has to live in alpha -- what the "111r" swizzle used to do. In RGB it would be
         * multiplied away and the preview would show the bare falloff disc. */
        px[0] = 1.0f;
        px[1] = 1.0f;
        px[2] = 1.0f;
        px[3] = intensity;
      }
      if (mask_mtex != nullptr) {
        /* No #Paint here, so no pressure curve and no rake/random angle: the preview shows the
         * Mask's static placement. */
        px[3] *= BKE_brush_mask_tex_area_coverage(
            *br, nullptr, float2(x, y), 0.0f, mask_aspect, 0, pool);
      }
    }
  }

  BKE_image_pool_free(pool);
  return true;
}

/* Bake the brush's distance falloff into the alpha of an already-filled preview ImBuf: with a
 * texture the filled RGB is kept and alpha fades with the curve, so the region outside it is
 * transparent instead of opaque black; without one the falloff alone carries the shape (tinted
 * white, the alpha-carries-the-shape rule #brush_gen_texture keeps for intensity previews). */
static void brush_imbuf_falloff_bake(const Brush *br,
                                     float *float_data,
                                     const int side,
                                     const bool have_texture,
                                     const bool display_gradient)
{
  if (!(display_gradient || have_texture)) {
    return;
  }

  const int half = side / 2;
  for (int i = 0; i < side; i++) {
    for (int j = 0; j < side; j++) {
      const float magn = sqrtf(pow2f(i - half) + pow2f(j - half));
      const float strength = BKE_brush_curve_strength_clamped(br, magn, half);
      float *px = &float_data[(i * side + j) * 4];
      if (have_texture) {
        /* Keep source RGB; fade with falloff in alpha so the region outside the curve is
         * transparent instead of opaque black. */
        px[3] *= strength;
      }
      else {
        /* Falloff-only preview, tinted by the brush fill color: same alpha-carries-the-shape
         * rule as the texture case above. */
        px[0] = 1.0f;
        px[1] = 1.0f;
        px[2] = 1.0f;
        px[3] = strength;
      }
    }
  }
}

/* Fill \a im with the Mask slot's corrected coverage (RGB = 1, alpha = coverage), resolved once
 * for the whole image. */
static void brush_fill_mask_coverage_preview(const Brush &br,
                                             const BrushMaskSlotView &view,
                                             const int side,
                                             ImBuf &im)
{
  BLI_assert(view.mtex != nullptr);
  ImagePool *pool = BKE_image_pool_new();
  /* Resolved once for the whole preview -- the hot-path contract of the coverage function: the
   * pointwise stack is prepared once, and the corrected spatial map (when any filter stage is
   * on) is looked up once instead of per texel. */
  const BrushMaskCorrectionSampler sampler = BrushMaskCorrectionSampler::resolve(
      br, *view.mtex, pool);
  /* Acquiring the image buffer is expensive; hoisted out of the texel loop like the cursor
   * overlay does. */
  const float2 aspect = BKE_brush_get_aspect_correction(view.mtex, pool);

  float *float_data = im.float_data_for_write();
  const float step = 2.0f / side;
  int ix, iy;
  float x, y;

  /* Normalized canonical view coords, the same [-1, 1] range #load_tex_mask_coverage hands the
   * coverage function. */
  for (y = -1.0, iy = 0; iy < side; iy++, y += step) {
    for (x = -1.0, ix = 0; ix < side; ix++, x += step) {
      /* The stroke's whole coverage pipeline in one call: placement, the slot's flip, the
       * engine or the corrected spatial map, channel select, then the pointwise stack after
       * the slot's invert. No #Paint here, so no pressure or rake/random state: the preview
       * shows the Mask's static shape, like the texture previews do. */
      const float coverage = BKE_brush_mask_tex_area_coverage_slot(br,
                                                                   *view.mtex,
                                                                   view.slot,
                                                                   view.invert,
                                                                   /*paint=*/nullptr,
                                                                   float2(x, y),
                                                                   /*rake_rotation=*/0.0f,
                                                                   aspect,
                                                                   /*thread=*/0,
                                                                   pool,
                                                                   /*lut=*/nullptr,
                                                                   /*apply_influence_random=*/
                                                                       false,
                                                                   &sampler);
      /* Scalar preview: the pattern lives in alpha, RGB carries the fill the radial control
       * tints with (see #brush_gen_texture's intensity branch). */
      float *px = &float_data[(iy * side + ix) * 4];
      px[0] = 1.0f;
      px[1] = 1.0f;
      px[2] = 1.0f;
      px[3] = coverage;
    }
  }

  BKE_image_pool_free(pool);
}

ImBuf *BKE_brush_gen_radial_control_imbuf(Brush *br,
                                          const eObjectMode object_mode,
                                          const bool secondary,
                                          const bool display_gradient,
                                          bool *r_is_color,
                                          const ImBuf *material_source_ibuf,
                                          const MTex *material_source_mtex)
{
  const int side = 512;

  BKE_curvemapping_init(br->curve_distance_falloff);

  ImBuf *im = IMB_allocImBuf(side, side, ImBufFlags::FloatData);

  const bool use_material_source = material_source_ibuf != nullptr &&
                                   material_source_mtex != nullptr;
  /* Source Mode: Material previews the bake, which has no channel #Tex and carries no channel
   * correction: resolve the radial-control slot only for the other modes. */
  MTex preview_storage = {};
  eMaterialPaintChannel preview_channel = PAINT_MATERIAL_CHANNEL_BASE_COLOR;
  bool preview_is_channel = false;
  const MTex *preview_mtex = nullptr;
  if (!use_material_source) {
    preview_mtex = brush_radial_preview_mtex(
        br, secondary, preview_storage, &preview_channel, &preview_is_channel);
  }

  /* A corrected Mask slot previews the same coverage pipeline the stroke samples. */
  const BrushMaskSlotView mask_view = BKE_brush_mask_slot_view_get(*br, object_mode);
  if (preview_mtex != nullptr && BKE_brush_mask_correction_active(*br) &&
      preview_mtex == mask_view.mtex)
  {
    brush_fill_mask_coverage_preview(*br, mask_view, side, *im);
    if (r_is_color != nullptr) {
      *r_is_color = false;
    }
    brush_imbuf_falloff_bake(br, im->float_data_for_write(), side, true, display_gradient);
    return im;
  }

  bool is_color = false;
  BrushTexturePreviewExtra preview_extra;
  preview_extra.mtex = preview_mtex;
  preview_extra.channel = preview_is_channel ? &preview_channel : nullptr;
  preview_extra.apply_corrections = true;
  const bool have_texture = brush_gen_texture(br,
                                              side,
                                              secondary,
                                              im->float_data_for_write(),
                                              &is_color,
                                              material_source_ibuf,
                                              material_source_mtex,
                                              preview_extra);
  if (r_is_color != nullptr) {
    *r_is_color = have_texture && is_color;
  }
  brush_imbuf_falloff_bake(br, im->float_data_for_write(), side, have_texture, display_gradient);
  return im;
}

/* #BrushCorrectionPreviewSlot.channel's default initializer cannot name the enumerator: BKE_brush.hh
 * declares the enum opaquely. Keep the two definitions tied. */
static_assert(int(PAINT_MATERIAL_CHANNEL_BASE_COLOR) == 0,
              "BrushCorrectionPreviewSlot.channel defaults to eMaterialPaintChannel(0)");

BrushCorrectionPreviewSlot BKE_brush_correction_preview_slot_get(const Brush &brush,
                                                                 const eObjectMode object_mode,
                                                                 const bool prefer_material,
                                                                 const int preferred_channel,
                                                                 MTex &r_storage)
{
  /* Value-initialized so #BrushCorrectionPreviewSlot.channel is the Base Color default on the Mask
   * path, which never assigns it. */
  BrushCorrectionPreviewSlot slot{};
  const BrushMaskSlotView mask_view = BKE_brush_mask_slot_view_get(brush, object_mode);
  /* The slot the stroke samples in this mode: the legacy Sculpt slot (#Brush.mtex) or the Mask
   * slot (#Brush.mask_mtex). A Mask slot switched off by the PBR settings is not applied by the
   * stroke, so it must not win the preview either. */
  const bool mode_mask_usable = mask_view.mtex->tex != nullptr &&
                                (mask_view.mtex != &brush.mask_mtex ||
                                 BKE_brush_material_mask_texture_active(brush));
  /* PBR brushes paint their Mask layer even where the mode's legacy slot is empty -- Sculpt's
   * #Brush.mtex usually is on such brushes -- so fall back to that layer when the mode's own slot
   * has no texture. The mode's slot wins when both are set: that is the one the stroke reads. */
  const bool pbr_mask_fallback = !mode_mask_usable && brush.material_paint != nullptr &&
                                 brush.mask_mtex.tex != nullptr &&
                                 BKE_brush_material_mask_texture_active(brush);
  const bool mask_active = BKE_brush_mask_correction_active(brush);
  const bool mask_usable = mask_active && (mode_mask_usable || pbr_mask_fallback);

  const auto try_mask = [&]() -> bool {
    if (!mask_usable) {
      return false;
    }
    if (mode_mask_usable) {
      slot.mtex = mask_view.mtex;
      slot.mask_slot = mask_view.slot;
      slot.mask_invert = mask_view.invert;
    }
    else {
      slot.mtex = &brush.mask_mtex;
      slot.mask_slot = eBrushTextureSlot::Mask;
      slot.mask_invert = BKE_brush_mask_texture_invert_get(brush);
    }
    slot.is_mask = true;
    return true;
  };

  /* One channel, with this preview's own gate: only a channel whose "Correction Image" is
   * switched on is what the user just edited, so a corrected Roughness is shown even when an
   * uncorrected Base Color comes first. No #Paint is in context, so every enabled channel counts
   * as visible. */
  const auto try_channel = [&](const eMaterialPaintChannel channel) -> bool {
    if (brush.material_paint == nullptr) {
      return false;
    }
    const BrushMaterialPaintChannel &paint_channel = brush.material_paint->channels[channel];
    if (paint_channel.use == 0 || !BKE_paint_material_channel_has_source(paint_channel)) {
      return false;
    }
    /* The enabled gate: rules out switched-off corrections, the Source Mode: Material bake (no
     * #Tex to correct) and the tangent-space Normal map in one call. */
    if (BKE_brush_material_paint_correction_for_channel(*brush.material_paint, channel) == nullptr)
    {
      return false;
    }
    BKE_paint_material_channel_effective_mtex(*brush.material_paint, paint_channel, r_storage);
    if (r_storage.tex == nullptr) {
      return false;
    }
    slot.mtex = &r_storage;
    slot.is_mask = false;
    slot.channel = channel;
    return true;
  };

  if (prefer_material) {
    if (preferred_channel >= 0 && preferred_channel < PAINT_MATERIAL_CHANNEL_NUM &&
        try_channel(eMaterialPaintChannel(preferred_channel)))
    {
      return slot;
    }
    for (const eMaterialPaintChannel channel : BKE_paint_material_channel_preview_order()) {
      if (try_channel(channel)) {
        return slot;
      }
    }
    return {};
  }
  return try_mask() ? slot : BrushCorrectionPreviewSlot{};
}

ImBuf *BKE_brush_gen_correction_preview_imbuf(Brush &br,
                                              const eObjectMode object_mode,
                                              const bool prefer_material,
                                              const int preferred_channel,
                                              bool *r_is_color)
{
  const int side = 512;

  /* Correction-oriented slot choice, not the radial control's: the preview must show the slot the
   * corrected stroke actually samples, and the system the user just edited when both are live. */
  MTex channel_storage = {};
  const BrushCorrectionPreviewSlot slot = BKE_brush_correction_preview_slot_get(
      br, object_mode, prefer_material, preferred_channel, channel_storage);

  if (slot.mtex == nullptr) {
    /* Nothing correction-related with a usable texture: the caller shows no overlay. */
    return nullptr;
  }

  /* The falloff below reads the curve's compiled table. */
  BKE_curvemapping_init(br.curve_distance_falloff);
  ImBuf *im = IMB_allocImBuf(side, side, ImBufFlags::FloatData);

  bool is_color = false;
  /* True for the Mask preview, and for a channel preview only when the shared pipeline really
   * found a texture to sample. */
  bool have_texture = true;
  if (slot.is_mask) {
    BrushMaskSlotView view;
    view.mtex = slot.mtex;
    view.slot = slot.mask_slot;
    view.invert = slot.mask_invert;
    brush_fill_mask_coverage_preview(br, view, side, *im);
  }
  else {
    /* A PBR channel source goes through the shared texture-preview pipeline: flip, the invert
     * contract (a channel source never takes the brush texture's invert), colorspace handling
     * and the Mask cut are the radial control's, and the channel's correction applies inside. The
     * channel needs a non-const pointer, so hand over a local copy of the resolved slot. */
    eMaterialPaintChannel preview_channel = slot.channel;
    BrushTexturePreviewExtra extra;
    extra.mtex = slot.mtex;
    extra.channel = &preview_channel;
    extra.apply_corrections = true;
    have_texture = brush_gen_texture(&br,
                                     side,
                                     /*use_secondary=*/false,
                                     im->float_data_for_write(),
                                     &is_color,
                                     /*material_source_ibuf=*/nullptr,
                                     /*material_source_mtex=*/nullptr,
                                     extra);
    is_color = have_texture && is_color;
  }

  if (r_is_color != nullptr) {
    *r_is_color = is_color;
  }

  /* One dab: the distance falloff bakes into alpha exactly like the radial-control texture. */
  brush_imbuf_falloff_bake(&br, im->float_data_for_write(), side, have_texture, false);

  return im;
}

bool BKE_brush_has_cube_tip(const Brush *brush, PaintMode paint_mode)
{
  switch (paint_mode) {
    case PaintMode::Sculpt: {
      if (brush->sculpt_brush_type == SCULPT_BRUSH_TYPE_MULTIPLANE_SCRAPE) {
        return true;
      }

      if (ELEM(brush->sculpt_brush_type,
               SCULPT_BRUSH_TYPE_CLAY_STRIPS,
               SCULPT_BRUSH_TYPE_PAINT,
               SCULPT_BRUSH_TYPE_ERASE) &&
          (brush->tip_roundness < 1.0f || brush->tip_scale_x != 1.0f))
      {
        return true;
      }

      break;
    }
    default: {
      break;
    }
  }

  return false;
}

namespace bke::brush {
float normal_weight_get(const Brush &brush, const bool invert)
{
  BLI_assert(supports_normal_weight(brush));
  if (!invert) {
    return brush.normal_weight;
  }

  return brush.normal_weight == 0.0f;
}
}  // namespace bke::brush

/* -------------------------------------------------------------------- */
/** \name Brush Capabilities
 * \{ */

namespace bke::brush {
static bool is_paint_tool(const Brush &brush)
{
  return ELEM(brush.sculpt_brush_type,
              SCULPT_BRUSH_TYPE_PAINT,
              SCULPT_BRUSH_TYPE_ERASE,
              SCULPT_BRUSH_TYPE_SMEAR,
              SCULPT_BRUSH_TYPE_BLUR,
              SCULPT_BRUSH_TYPE_CLONE);
}
/**
 * A helper method for classifying a certain subset of brush types.
 *
 * Certain sculpt deformations are 'grab-like' in that they behave as if they have an anchored
 * start point.
 */
static bool is_grab_tool(const Brush &brush)
{
  return (brush.sculpt_brush_type == SCULPT_BRUSH_TYPE_CLOTH &&
          brush.cloth_deform_type == BRUSH_CLOTH_DEFORM_GRAB) ||
         ELEM(brush.sculpt_brush_type,
              SCULPT_BRUSH_TYPE_GRAB,
              SCULPT_BRUSH_TYPE_SNAKE_HOOK,
              SCULPT_BRUSH_TYPE_ELASTIC_DEFORM,
              SCULPT_BRUSH_TYPE_POSE,
              SCULPT_BRUSH_TYPE_BOUNDARY,
              SCULPT_BRUSH_TYPE_THUMB,
              SCULPT_BRUSH_TYPE_ROTATE);
}
bool supports_dyntopo(const Brush &brush)
{
  return !ELEM(brush.sculpt_brush_type,
               /* These brushes, as currently coded, cannot support dynamic topology */
               SCULPT_BRUSH_TYPE_GRAB,
               SCULPT_BRUSH_TYPE_ROTATE,
               SCULPT_BRUSH_TYPE_CLOTH,
               SCULPT_BRUSH_TYPE_THUMB,
               SCULPT_BRUSH_TYPE_LAYER,
               SCULPT_BRUSH_TYPE_DISPLACEMENT_ERASER,
               SCULPT_BRUSH_TYPE_LAYER_ERASER,
               SCULPT_BRUSH_TYPE_DRAW_SHARP,
               SCULPT_BRUSH_TYPE_SLIDE_RELAX,
               SCULPT_BRUSH_TYPE_ELASTIC_DEFORM,
               SCULPT_BRUSH_TYPE_BOUNDARY,
               SCULPT_BRUSH_TYPE_POSE,
               SCULPT_BRUSH_TYPE_DRAW_FACE_SETS,

               /* These brushes could handle dynamic topology,
                * but user feedback indicates it's better not to */
               SCULPT_BRUSH_TYPE_SMOOTH,
               SCULPT_BRUSH_TYPE_MASK) &&
         !is_paint_tool(brush);
}
bool supports_accumulate(const Brush &brush)
{
  return ELEM(brush.sculpt_brush_type,
              SCULPT_BRUSH_TYPE_DRAW,
              SCULPT_BRUSH_TYPE_DRAW_SHARP,
              SCULPT_BRUSH_TYPE_SLIDE_RELAX,
              SCULPT_BRUSH_TYPE_CREASE,
              SCULPT_BRUSH_TYPE_BLOB,
              SCULPT_BRUSH_TYPE_INFLATE,
              SCULPT_BRUSH_TYPE_CLAY,
              SCULPT_BRUSH_TYPE_CLAY_STRIPS,
              SCULPT_BRUSH_TYPE_CLAY_THUMB,
              SCULPT_BRUSH_TYPE_ROTATE,
              SCULPT_BRUSH_TYPE_PLANE,
              SCULPT_BRUSH_TYPE_SCENE_PROJECT);
}
bool supports_topology_rake(const Brush &brush)
{
  return !ELEM(brush.sculpt_brush_type,
               SCULPT_BRUSH_TYPE_GRAB,
               SCULPT_BRUSH_TYPE_ROTATE,
               SCULPT_BRUSH_TYPE_THUMB,
               SCULPT_BRUSH_TYPE_DRAW_SHARP,
               SCULPT_BRUSH_TYPE_DISPLACEMENT_ERASER,
               SCULPT_BRUSH_TYPE_LAYER_ERASER,
               SCULPT_BRUSH_TYPE_SLIDE_RELAX,
               SCULPT_BRUSH_TYPE_MASK);
}
bool supports_auto_smooth(const Brush &brush)
{
  /* TODO: Should this support face sets...? */
  return !ELEM(brush.sculpt_brush_type, SCULPT_BRUSH_TYPE_MASK, SCULPT_BRUSH_TYPE_SMOOTH) &&
         !is_paint_tool(brush);
}
bool supports_normal_radius(const Brush &brush)
{
  /* TODO: This setting is closely tied to #supports_sculpt_plane, they should be merged in some
   * way. Update after initial commit to avoid confusing PRs. */
  return !ELEM(brush.sculpt_brush_type, SCULPT_BRUSH_TYPE_POSE);
}
bool supports_hardness(const Brush &brush)
{
  return brush.sculpt_brush_type != SCULPT_BRUSH_TYPE_POSE;
}
bool supports_height(const Brush &brush)
{
  return brush.sculpt_brush_type == SCULPT_BRUSH_TYPE_LAYER;
}
bool supports_plane_height(const Brush &brush)
{
  return ELEM(brush.sculpt_brush_type, SCULPT_BRUSH_TYPE_PLANE);
}
bool supports_plane_depth(const Brush &brush)
{
  return ELEM(brush.sculpt_brush_type, SCULPT_BRUSH_TYPE_PLANE);
}
bool supports_jitter(const Brush &brush)
{
  return !(ELEM(brush.stroke_method, BRUSH_STROKE_ANCHORED, BRUSH_STROKE_DRAG_DOT)) &&
         !is_grab_tool(brush);
}
bool supports_normal_weight(const Brush &brush)
{
  return ELEM(brush.sculpt_brush_type,
              SCULPT_BRUSH_TYPE_GRAB,
              SCULPT_BRUSH_TYPE_SNAKE_HOOK,
              SCULPT_BRUSH_TYPE_ELASTIC_DEFORM);
}
bool supports_rake_factor(const Brush &brush)
{
  return ELEM(brush.sculpt_brush_type, SCULPT_BRUSH_TYPE_SNAKE_HOOK);
}
bool supports_persistence(const Brush &brush)
{
  return ELEM(brush.sculpt_brush_type, SCULPT_BRUSH_TYPE_LAYER, SCULPT_BRUSH_TYPE_CLOTH);
}
bool supports_pinch_factor(const Brush &brush)
{
  return ELEM(brush.sculpt_brush_type,
              SCULPT_BRUSH_TYPE_BLOB,
              SCULPT_BRUSH_TYPE_CREASE,
              SCULPT_BRUSH_TYPE_SNAKE_HOOK);
}
bool supports_plane_offset(const Brush &brush)
{
  return ELEM(brush.sculpt_brush_type,
              SCULPT_BRUSH_TYPE_CLAY,
              SCULPT_BRUSH_TYPE_CLAY_STRIPS,
              SCULPT_BRUSH_TYPE_CLAY_THUMB,
              SCULPT_BRUSH_TYPE_PLANE);
}
bool supports_random_texture_angle(const Brush &brush)
{
  return !is_grab_tool(brush);
}
bool supports_sculpt_plane(const Brush &brush)
{
  /* TODO: Should the face set brush be here...? */
  return !ELEM(brush.sculpt_brush_type,
               SCULPT_BRUSH_TYPE_MASK,
               SCULPT_BRUSH_TYPE_SMOOTH,
               SCULPT_BRUSH_TYPE_INFLATE,
               SCULPT_BRUSH_TYPE_PINCH,
               SCULPT_BRUSH_TYPE_POSE);
}
bool supports_color(const Brush &brush)
{
  return ELEM(brush.sculpt_brush_type, SCULPT_BRUSH_TYPE_PAINT);
}
bool supports_curve_patch(const Brush &brush)
{
  /* Mask Smooth needs neighboring mask values. Curve Patch currently has no neighborhood-aware
   * smoothing pass, while Mask Draw maps directly to the sampler's per-element value. */
  if (brush.sculpt_brush_type == SCULPT_BRUSH_TYPE_MASK) {
    return brush.mask_tool == BRUSH_MASK_DRAW;
  }
  /* Stamping brushes: relief along the surface normal is what they do anyway. Planar brushes are
   * included because carving a groove along a curve is a natural reach for Scrape and already
   * works. `LAYER` is deliberately absent: its persistent-base semantics are never reached, so
   * listing it would advertise support that does not exist. `SCENE_PROJECT` is absent because it
   * projects onto other scene geometry and has no standalone meaning here. */
  return ELEM(brush.sculpt_brush_type,
              SCULPT_BRUSH_TYPE_DRAW,
              SCULPT_BRUSH_TYPE_DRAW_SHARP,
              SCULPT_BRUSH_TYPE_CLAY,
              SCULPT_BRUSH_TYPE_CLAY_STRIPS,
              SCULPT_BRUSH_TYPE_CLAY_THUMB,
              SCULPT_BRUSH_TYPE_INFLATE,
              SCULPT_BRUSH_TYPE_BLOB,
              SCULPT_BRUSH_TYPE_CREASE,
              SCULPT_BRUSH_TYPE_FLATTEN,
              SCULPT_BRUSH_TYPE_FILL,
              SCULPT_BRUSH_TYPE_SCRAPE,
              SCULPT_BRUSH_TYPE_MULTIPLANE_SCRAPE,
              SCULPT_BRUSH_TYPE_PLANE,
              /* Paints instead of displacing. WHICH array it paints is decided by the Paint Mode
               * canvas, not here: the active color attribute, Poly Paint's material attributes,
               * or the image maps of a Principled material -- see
               * `curve_patch_effect_type_for_brush()` and the two factories it dispatches to.
               * `SMEAR` and `BLUR` stay out -- both are iterative, and Curve Patch recomputes
               * from the original on every curve edit. */
              SCULPT_BRUSH_TYPE_PAINT);
}
bool supports_secondary_cursor_color(const Brush &brush)
{
  return ELEM(brush.sculpt_brush_type,
              SCULPT_BRUSH_TYPE_BLOB,
              SCULPT_BRUSH_TYPE_DRAW,
              SCULPT_BRUSH_TYPE_DRAW_SHARP,
              SCULPT_BRUSH_TYPE_INFLATE,
              SCULPT_BRUSH_TYPE_CLAY,
              SCULPT_BRUSH_TYPE_CLAY_STRIPS,
              SCULPT_BRUSH_TYPE_CLAY_THUMB,
              SCULPT_BRUSH_TYPE_PINCH,
              SCULPT_BRUSH_TYPE_CREASE,
              SCULPT_BRUSH_TYPE_LAYER,
              SCULPT_BRUSH_TYPE_MASK);
}
bool supports_face_set_texture(const Brush &brush)
{
  return ELEM(brush.sculpt_brush_type,
              SCULPT_BRUSH_TYPE_DRAW,
              SCULPT_BRUSH_TYPE_CLAY,
              SCULPT_BRUSH_TYPE_CLAY_STRIPS,
              SCULPT_BRUSH_TYPE_CREASE,
              SCULPT_BRUSH_TYPE_BLOB,
              SCULPT_BRUSH_TYPE_INFLATE,
              SCULPT_BRUSH_TYPE_SMOOTH,
              SCULPT_BRUSH_TYPE_PINCH,
              SCULPT_BRUSH_TYPE_DRAW_SHARP,
              SCULPT_BRUSH_TYPE_MULTIPLANE_SCRAPE,
              SCULPT_BRUSH_TYPE_LAYER);
}
bool supports_smooth_stroke(const Brush &brush)
{
  return !(ELEM(brush.stroke_method,
                BRUSH_STROKE_ANCHORED,
                BRUSH_STROKE_DRAG_DOT,
                BRUSH_STROKE_LINE,
                BRUSH_STROKE_CURVE)) &&
         !is_grab_tool(brush);
}
bool supports_space_attenuation(const Brush &brush)
{
  return ELEM(brush.stroke_method, BRUSH_STROKE_SPACE, BRUSH_STROKE_LINE, BRUSH_STROKE_CURVE) &&
         !is_grab_tool(brush);
}
bool supports_strength_pressure(const Brush &brush)
{
  return !is_grab_tool(brush);
}
bool supports_size_pressure(const Brush &brush)
{
  return !is_grab_tool(brush);
}
bool supports_auto_smooth_pressure(const Brush &brush)
{
  return !is_grab_tool(brush);
}
bool supports_hardness_pressure(const Brush &brush)
{
  return !is_grab_tool(brush);
}
bool supports_inverted_direction(const Brush &brush)
{
  return ELEM(brush.sculpt_brush_type,
              SCULPT_BRUSH_TYPE_DRAW,
              SCULPT_BRUSH_TYPE_DRAW_SHARP,
              SCULPT_BRUSH_TYPE_CLAY,
              SCULPT_BRUSH_TYPE_CLAY_STRIPS,
              SCULPT_BRUSH_TYPE_SMOOTH,
              SCULPT_BRUSH_TYPE_LAYER,
              SCULPT_BRUSH_TYPE_INFLATE,
              SCULPT_BRUSH_TYPE_BLOB,
              SCULPT_BRUSH_TYPE_CREASE,
              SCULPT_BRUSH_TYPE_PLANE,
              SCULPT_BRUSH_TYPE_CLAY,
              SCULPT_BRUSH_TYPE_PINCH,
              SCULPT_BRUSH_TYPE_MASK,
              SCULPT_BRUSH_TYPE_SCENE_PROJECT);
}
bool supports_gravity(const Brush &brush)
{
  return !ELEM(brush.sculpt_brush_type,
               SCULPT_BRUSH_TYPE_MASK,
               SCULPT_BRUSH_TYPE_DRAW_FACE_SETS,
               SCULPT_BRUSH_TYPE_BOUNDARY,
               SCULPT_BRUSH_TYPE_SMOOTH,
               SCULPT_BRUSH_TYPE_SIMPLIFY,
               SCULPT_BRUSH_TYPE_DISPLACEMENT_SMEAR,
               SCULPT_BRUSH_TYPE_DISPLACEMENT_ERASER,
               SCULPT_BRUSH_TYPE_LAYER_ERASER) &&
         !is_paint_tool(brush);
}
bool supports_tilt(const Brush &brush)
{
  return ELEM(brush.sculpt_brush_type,
              SCULPT_BRUSH_TYPE_DRAW,
              SCULPT_BRUSH_TYPE_DRAW_SHARP,
              SCULPT_BRUSH_TYPE_PLANE,
              SCULPT_BRUSH_TYPE_CLAY_STRIPS);
}
}  // namespace bke::brush

/** \} */

}  // namespace blender
