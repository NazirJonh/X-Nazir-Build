/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup edsculpt
 */

#include "BKE_brush.hh"
#include "BKE_brush_material_correction.hh"
#include "BKE_brush_mask_correction.hh"
#include "BKE_image.hh"
#include "BKE_paint.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_target.hh"
#include "BKE_paint_material_resolve.hh"
#include "BKE_paint_types.hh"
#include "BKE_report.hh"

#include "BLT_translation.hh"

#include "DNA_brush_types.h"
#include "DNA_image_types.h"
#include "DNA_material_types.h"
#include "DNA_texture_types.h"

#include "IMB_colormanagement.hh"
#include "IMB_imbuf_types.hh"
#include "IMB_interp.hh"

#include <cfloat>
#include <string>

#include "DNA_screen_types.h"

#include "BLI_assert.h"
#include "BLI_index_range.hh"
#include "BLI_math_color.h"
#include "BLI_math_interp.hh"
#include "BLI_math_matrix.h"
#include "BLI_math_vector.h"
#include "BLI_math_vector.hh"
#include "BLI_simd.hh"
#include "BLI_time.h"
#include "BLI_utildefines.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <type_traits>
#include <utility>

#include "WM_api.hh"

#include "ED_brush_layer_source.hh"
#include "ED_material_bake.hh"
#include "ED_view3d.hh"

#include "../paint_curve_patch_layer.hh"

#include "../paint_intern.hh"
#include "paint_dab_timing.hh"
#include "paint_material_blend.hh"
#include "paint_material_correction_cache.hh"
#include "paint_material_source.hh"
#include "paint_mask_coverage_cache.hh"
#include "sculpt_intern.hh"

namespace blender::ed::sculpt_paint::material {

/**
 * True when the #ImBuf behind a #ShaderNodeTexImage source can be bilinear-sampled through
 * \a mtex's placement.
 *
 * Shorter than #channel_source_image_direct_ok because there is no #Tex: an Image Texture node
 * has no crop, filter, colorband or repeat of its own, so only the shared placement and the
 * buffer's own layout can rule it out.
 */
static bool channel_source_image_node_direct_ok(const MTex &mtex, const ImBuf *ibuf)
{
  if (mtex.mapping != MTEX_FLAT) {
    return false;
  }
  if (mtex.projx != PROJ_X || mtex.projy != PROJ_Y) {
    return false;
  }
  if (ibuf->x <= 0 || ibuf->y <= 0) {
    return false;
  }
  if (ibuf->float_data() != nullptr) {
    return ibuf->channels == 4;
  }
  return ibuf->byte_data() != nullptr;
}

static bool channel_source_image_direct_ok(const Tex *tex, const MTex *mtex, const ImBuf *ibuf)
{
  if (tex->use_nodes && tex->nodetree != nullptr) {
    return false;
  }
  if (tex->ima == nullptr || tex->ima->source == IMA_SRC_TILED) {
    return false;
  }
  if (mtex->mapping != MTEX_FLAT) {
    return false;
  }
  if (mtex->projx != PROJ_X || mtex->projy != PROJ_Y) {
    return false;
  }
  if (!ELEM(tex->extend, TEX_REPEAT, TEX_EXTEND, TEX_CLIP)) {
    return false;
  }
  if (tex->flag & TEX_COLORBAND) {
    return false;
  }
  if (tex->imaflag & TEX_IMAROT) {
    return false;
  }
  if ((tex->imaflag & TEX_INTERPOL) == 0) {
    return false;
  }
  if (tex->xrepeat > 1 || tex->yrepeat > 1) {
    return false;
  }
  if (tex->cropxmin != 0.0f || tex->cropxmax != 1.0f || tex->cropymin != 0.0f ||
      tex->cropymax != 1.0f)
  {
    return false;
  }
  if (tex->filtersize != 1.0f) {
    return false;
  }
  if (tex->bright != 1.0f || tex->contrast != 1.0f || tex->saturation != 1.0f ||
      tex->rfac != 1.0f || tex->gfac != 1.0f || tex->bfac != 1.0f)
  {
    return false;
  }
  if (ibuf->float_data() != nullptr) {
    if (ibuf->channels != 4) {
      return false;
    }
  }
  else if (ibuf->byte_data() == nullptr) {
    return false;
  }
  return true;
}

std::optional<eMaterialPaintChannel> mask_source_channel_get(const BrushMaterialPaint &brush_paint)
{
  /* Thin wrapper over the BKE rule so the RNA brush panel and this module cannot disagree. */
  return BKE_paint_material_mask_source_channel(brush_paint);
}

float paint_mask_texture_coverage(const Brush &brush,
                                  const Paint *paint,
                                  const float3 &point,
                                  const float3 &area_point,
                                  const float2 &view_point_2d,
                                  const int thread,
                                  ImagePool *pool,
                                  const bke::BrushMaskLut *lut,
                                  const BrushMaskCorrectionSampler *correction_sampler)
{
  const MTex &mask_mtex = brush.mask_mtex;
  if (!BKE_brush_material_mask_texture_active(brush)) {
    return 1.0f;
  }
  const bke::PaintRuntime *paint_runtime = paint != nullptr ? paint->runtime : nullptr;

  if (mask_mtex.brush_map_mode == MTEX_MAP_MODE_3D && paint_runtime != nullptr) {
    /* Object space, like the main texture in this mode: size and offset do not apply. The Mask
     * slot takes the flip but never the brush texture's invert; the slot's own invert runs in
     * #BKE_brush_mask_tex_coverage_finish below. */
    float4 rgba = float4(1.0f);
    float value = BKE_brush_sample_tex_3d(
        paint, &brush, &mask_mtex, eBrushTextureSlot::Mask, point, rgba, thread, pool);
    value = math::clamp(value, 0.0f, 1.0f);
    if (BKE_brush_mask_correction_active(brush)) {
      /* Object-space sampling has no image buffer to filter, but the pointwise stack still
       * applies: channel selection first, pointwise after the slot's own invert. */
      const float rgba_array[4] = {rgba.x, rgba.y, rgba.z, rgba.w};
      value = BKE_brush_mask_correction_channel_value_for_brush(
          brush, value, rgba_array);
    }
    /* The 3D sampler skips the Mask bias so it can run here, after the channel and before
     * pressure, exactly as in the region and Area paths. */
    value = BKE_brush_mask_tex_bias_apply(brush, value);
    if (paint != nullptr) {
      value = BKE_brush_mask_tex_pressure_apply(brush, *paint, value);
    }
    value = BKE_brush_mask_tex_coverage_finish(brush, value);
    /* The one-shot fallback borrows the live curve; a worker must supply a resolved sampler. */
    BLI_assert_msg(correction_sampler != nullptr || !BKE_brush_mask_correction_active(brush),
                   "A Mask correction on a sampling path must use a resolved "
                   "BrushMaskCorrectionSampler.");
    value = correction_sampler != nullptr ? correction_sampler->apply_pointwise(value) :
                                            BKE_brush_mask_correction_apply(brush, value);
    return BKE_brush_mask_tex_influence_apply(paint, value);
  }

  const bool region_available = view_point_2d.x >= 0.0f && view_point_2d.y >= 0.0f;
  if (mask_mtex.brush_map_mode != MTEX_MAP_MODE_AREA && paint != nullptr &&
      paint_runtime != nullptr && region_available)
  {
    /* Region-space modes keep the stock mask sampler: it already applies this slot's own mouse
     * offset, angle, aspect correction, clip shape and pressure curve. */
    return BKE_brush_sample_masktex(
        paint, const_cast<Brush *>(&brush), view_point_2d, thread, pool, correction_sampler);
  }

  /* Area Plane: the projection the PBR strokes use for the main texture too, with the Mask
   * slot's own size and offset. The stroke has already folded this slot's rake/random angle into
   * #bke::PaintRuntime::brush_rotation_sec, so the Mask turns with its own settings and not with
   * the primary texture's. */
  const float rake_rotation = paint_runtime != nullptr ? paint_runtime->brush_rotation_sec : 0.0f;
  const float2 aspect_correction = paint_runtime != nullptr ?
                                       paint_runtime->mask_tex_aspect_correction :
                                       float2(1.0f);
  return BKE_brush_mask_tex_area_coverage(brush,
                                          paint,
                                          float2(area_point.x, area_point.y),
                                          rake_rotation,
                                          aspect_correction,
                                          thread,
                                          pool,
                                          lut,
                                          true,
                                          correction_sampler);
}

/* The scalar samplers hand the stroke writers values in storage, the domain the maps are painted
 * in: a texture's intensity already is a storage level, while the brush value and a constant are
 * authored reliefs and cross the channel's encode seam here. Identity channels pass through. */
float2 stored_scalar_range(const PaintModeSettings &settings, const eMaterialPaintChannel channel)
{
  const float2 range = BKE_paint_material_channel_range(settings, channel);
  return float2(BKE_paint_material_channel_value_encode(channel, range.x),
                BKE_paint_material_channel_value_encode(channel, range.y));
}

static float stored_scalar_brush_value(const BrushMaterialPaint &brush_paint,
                                       const PaintModeSettings &settings,
                                       const eMaterialPaintChannel channel)
{
  return BKE_paint_material_channel_value_encode(
      channel, BKE_paint_material_channel_value(brush_paint, settings, channel));
}

static float stored_scalar_constant(const PaintModeSettings &settings,
                                    const eMaterialPaintChannel channel,
                                    const float constant)
{
  const float2 range = BKE_paint_material_channel_range(settings, channel);
  return BKE_paint_material_channel_value_encode(channel,
                                                 math::clamp(constant, range.x, range.y));
}

bool channel_source_invertible(const eMaterialPaintChannel channel)
{
  /* Roughness joins the two: a glossiness texture is as often the source at hand as its inverse,
   * and the brush's Source Invert reads it as the roughness the stroke paints -- the brush-side
   * counterpart of a Roughness record's own map encoding. */
  return ELEM(channel,
              PAINT_MATERIAL_CHANNEL_ALPHA,
              PAINT_MATERIAL_CHANNEL_HEIGHT,
              PAINT_MATERIAL_CHANNEL_ROUGHNESS);
}

float scalar_source_finish_prepared(const BrushMaterialPaint &brush_paint,
                                    const eMaterialPaintChannel channel,
                                    const float2 &range,
                                    const float sampled,
                                    const BrushMaterialPaintCorrectionPrepared *prepared)
{
  /* Inversion belongs to the texture itself, so every read of an invertible channel goes through
   * here and the Sculpt and Image 2D engines cannot disagree. Off by default, which leaves the
   * plain clamp. */
  float value = sampled;
  if (channel_source_invertible(channel) && brush_paint.channels[channel].source_invert != 0) {
    value = BKE_paint_material_value_invert(range.x, range.y, value);
  }
  else {
    value = math::clamp(value, range.x, range.y);
  }
  /* "Correction Image": the channel's own pointwise adjustments of its source, applied after the
   * fixed clamp/invert so both layers of the pipeline stay deterministic. Null \a prepared means
   * the channel has no correction to apply. */
  if (prepared != nullptr) {
    value = BKE_brush_material_paint_correction_apply_prepared_value(
        *prepared, range.x, range.y, value);
  }
  return value;
}

float mask_coverage_correct_raw(const BrushMaterialPaintCorrectionPrepared *prepared,
                                const float raw_coverage)
{
  const float coverage = math::clamp(raw_coverage, 0.0f, 1.0f);
  if (prepared == nullptr) {
    return coverage;
  }
  return BKE_brush_material_paint_correction_apply_prepared_value(
      *prepared, 0.0f, 1.0f, coverage);
}

float scalar_source_finish(const BrushMaterialPaint &brush_paint,
                           const ChannelSourceSet::ChannelSource *source,
                           const eMaterialPaintChannel channel,
                           const float2 &range,
                           const float sampled)
{
  if (source != nullptr && source->correction_baked) {
    /* The cached texels already hold this function's answer - clamp, Source Invert and correction.
     * Running any of it again would invert twice. */
    BLI_assert(source->has_correction);
    return sampled;
  }
  const BrushMaterialPaintCorrectionPrepared *prepared =
      source != nullptr ? channel_sample_correction(*source) : nullptr;
  BrushMaterialPaintCorrectionPrepared on_the_fly;
  if (source == nullptr) {
    /* A caller without a per-stroke resolution - the cursor and the tests - resolves here. Rare,
     * so preparing on the spot is fine; every sampler passes its #ChannelSource. */
    if (const BrushMaterialPaintCorrection *correction =
            BKE_brush_material_paint_correction_for_channel(brush_paint, channel))
    {
      on_the_fly = BKE_brush_material_paint_correction_prepare(*correction);
      prepared = &on_the_fly;
    }
  }
  return scalar_source_finish_prepared(brush_paint, channel, range, sampled, prepared);
}

MaskValuePair mask_value_pair_get(const BrushMaterialPaint &brush_paint,
                                  const Paint &paint,
                                  const Brush &brush)
{
  MaskValuePair values;
  values.primary = BKE_paint_material_mask_value_get(brush_paint, paint, brush, false);
  values.secondary = BKE_paint_material_mask_value_get(brush_paint, paint, brush, true);
  return values;
}

float mask_source_coverage_at_uv(const ChannelUvSampler &sampler,
                                 const BrushMaterialPaint &brush_paint,
                                 const float2 &uv,
                                 const int thread)
{
  const std::optional<eMaterialPaintChannel> channel = mask_source_channel_get(brush_paint);
  if (!channel || !sampler.has_texture_source(*channel)) {
    return 1.0f;
  }
  float coverage;
  if (*channel == PAINT_MATERIAL_CHANNEL_BASE_COLOR) {
    coverage = math::clamp(
        BKE_paint_material_mask_luminance(sampler.color_at_uv(*channel, uv, thread)), 0.0f, 1.0f);
  }
  else if (*channel == PAINT_MATERIAL_CHANNEL_ALPHA) {
    /* An alpha mask commonly stores its coverage in the image's alpha while RGB is black.
     * Luminance would then be zero over the whole mask. Opaque images (alpha == 1) keep the
     * long-standing intensity path, so grayscale mask images still work. */
    const float alpha = sampler.alpha_at_uv(*channel, uv, thread);
    if (alpha < 0.999f) {
      /* The alpha read here is the image's own, never a cached corrected buffer's, so the
       * "Correction Image" applies even for a channel whose texel samples are already corrected -
       * hence the sampler's unconditional accessor. It runs before the Mask Source's invert
       * below, like on the scalar path, through the one shared coverage rule. */
      coverage = mask_coverage_correct_raw(sampler.channel_correction(*channel), alpha);
    }
    else {
      /* Raw scalar: the channel's own Source Invert must not double with the Mask Source's one
       * below, so this read skips it (see #ChannelUvSampler::scalar_coverage_at_uv). */
      coverage = sampler.scalar_coverage_at_uv(*channel, uv, thread);
    }
  }
  else {
    coverage = sampler.scalar_coverage_at_uv(*channel, uv, thread);
  }
  /* The Mask Source's invert mirrors whatever the selected source reduced to - Alpha and Base
   * Color alike - and is applied here, once, instead of inside each per-texel branch, through the
   * module's shared rule (the branches above are already clamped; the second clamp is a no-op). */
  return mask_coverage_finish(mask_source_invert_get(brush_paint), coverage);
}

void mask_values_flip(Paint &paint, Brush &brush)
{
  /* Alpha reads the channel pair directly, while Base Color and Coverage read the brush colors.
   * Swap both so X does something useful for every Mask Source, and mirror
   * `PAINT_OT_brush_colors_flip`'s unified-color handling. */
  if (BKE_paint_use_unified_color(&paint)) {
    UnifiedPaintSettings &ups = paint.unified_paint_settings;
    swap_v3_v3(ups.color, ups.secondary_color);
    BKE_brush_color_sync_legacy(&ups);
  }
  else {
    swap_v3_v3(brush.color, brush.secondary_color);
    BKE_brush_color_sync_legacy(&brush);
  }
  BKE_brush_material_paint_base_color_sync_to_channel(&paint, &brush);

  if (brush.material_paint != nullptr) {
    BrushMaterialPaintChannel &alpha =
        brush.material_paint->channels[PAINT_MATERIAL_CHANNEL_ALPHA];
    SWAP(float, alpha.value[0], alpha.value_secondary);
  }
  BKE_brush_tag_unsaved_changes(&brush);
}

bool mask_target_get(Object &ob, PaintLayersTarget &r_target)
{
  /* Only Base Color names a mask row (see #BKE_paint_layers_target_get). The object resolver also
   * carries object-mask state, so a hidden row is not painted. */
  return BKE_paint_layers_target_get(
             ob, -1, int(PAINT_MATERIAL_CHANNEL_BASE_COLOR), PaintLayersTargetMode::Mask, r_target) &&
         !r_target.object_masked;
}

Image *mask_target_image_get(Object &ob)
{
  PaintLayersTarget target;
  return mask_target_get(ob, target) ? BKE_paint_layers_target_image(target) : nullptr;
}

/**
 * Tell the user why a stroke into \a row writes nothing visible: the row itself, the row a mask
 * item or correction hangs on, or one of its folders is \a kind (locked, hidden). \a blocker and
 * \a reason are #BKE_paint_layers_lock_blocker's or #BKE_paint_layers_hidden_blocker's answer; this
 * only formats it. The texts stay literals so the translation catalog can find them.
 */
static void paint_layer_block_report(const PaintLayersBlockKind kind,
                                     const MaterialPaintLayer &row,
                                     const MaterialPaintLayer *blocker,
                                     const PaintLayersBlockerPlace reason,
                                     ReportList *reports)
{
  if (blocker == nullptr || reports == nullptr) {
    return;
  }
  switch (kind) {
    case PaintLayersBlockKind::Locked:
      switch (reason) {
        case PaintLayersBlockerPlace::Self:
          BKE_reportf(reports, RPT_WARNING, TIP_("Layer \"%s\" is locked"), row.name);
          return;
        case PaintLayersBlockerPlace::Owner:
          BKE_reportf(reports,
                      RPT_WARNING,
                      TIP_("Layer \"%s\" is locked because its layer \"%s\" is locked"),
                      row.name,
                      blocker->name);
          return;
        case PaintLayersBlockerPlace::Folder:
          BKE_reportf(reports,
                      RPT_WARNING,
                      TIP_("Layer \"%s\" is locked because its folder \"%s\" is locked"),
                      row.name,
                      blocker->name);
          return;
      }
      break;
    case PaintLayersBlockKind::Hidden:
      switch (reason) {
        case PaintLayersBlockerPlace::Self:
          BKE_reportf(reports, RPT_WARNING, TIP_("Layer \"%s\" is hidden"), row.name);
          return;
        case PaintLayersBlockerPlace::Owner:
          BKE_reportf(reports,
                      RPT_WARNING,
                      TIP_("Layer \"%s\" is hidden because its layer \"%s\" is hidden"),
                      row.name,
                      blocker->name);
          return;
        case PaintLayersBlockerPlace::Folder:
          BKE_reportf(reports,
                      RPT_WARNING,
                      TIP_("Layer \"%s\" is hidden because its folder \"%s\" is hidden"),
                      row.name,
                      blocker->name);
          return;
      }
      break;
  }
  BLI_assert_unreachable();
}

bool paint_layers_status_report(Material &ma,
                                const PaintLayersTargetStatus status,
                                ReportList *reports)
{
  if (status == PaintLayersTargetStatus::Frozen) {
    BKE_report(reports, RPT_ERROR, TIP_("Material stack is frozen. Turn off Frozen to edit it."));
    return true;
  }
  if (status != PaintLayersTargetStatus::Locked && status != PaintLayersTargetStatus::Hidden) {
    return false;
  }
  const MaterialPaintLayer *row = BKE_paint_layers_active_layer_get(ma);
  if (row == nullptr) {
    return false;
  }
  PaintLayersBlockerPlace reason = PaintLayersBlockerPlace::Self;
  const MaterialPaintLayer *blocker = nullptr;
  if (status == PaintLayersTargetStatus::Locked) {
    blocker = BKE_paint_layers_lock_blocker(ma, *row, &reason);
    if (blocker == nullptr) {
      /* The row is not locked, so in Mask mode the resolve must have refused on the mask item the
       * stroke would paint. Name that item instead of the row. */
      const MaterialPaintLayer *item = BKE_paint_layers_active_mask_item_get(ma);
      if (item == nullptr) {
        item = BKE_paint_layers_mask_base(*row);
      }
      if (item != nullptr) {
        const MaterialPaintLayer *item_blocker = BKE_paint_layers_lock_blocker(ma, *item, &reason);
        if (item_blocker != nullptr) {
          row = item;
          blocker = item_blocker;
        }
      }
    }
  }
  else {
    blocker = BKE_paint_layers_hidden_blocker(ma, *row, &reason);
  }
  if (blocker == nullptr) {
    return false;
  }
  const PaintLayersBlockKind kind = status == PaintLayersTargetStatus::Locked ?
                                        PaintLayersBlockKind::Locked :
                                        PaintLayersBlockKind::Hidden;
  paint_layer_block_report(kind, *row, blocker, reason, reports);
  return true;
}

bool paint_layers_row_takes_no_fill_stroke(const MaterialPaintLayer *row,
                                           const PaintModeSettings &settings)
{
  return row != nullptr &&
         BKE_paint_layers_target_mode(&settings) == PaintLayersTargetMode::Content &&
         BKE_paint_layers_row_is_fill(*row);
}

void paint_layers_missing_maps_report(const uint32_t missing_channels, ReportList *reports)
{
  if (missing_channels == 0 || reports == nullptr) {
    return;
  }
  std::string names;
  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    if ((missing_channels & (1u << int(info.channel))) == 0) {
      continue;
    }
    if (!names.empty()) {
      names += ", ";
    }
    names += info.ui_name;
  }
  if (names.empty()) {
    return;
  }
  BKE_reportf(reports,
              RPT_WARNING,
              TIP_("The active layer has no map for %s -- add one with the Add Paint Slot button"),
              names.c_str());
}

bool paint_layers_stroke_gate_report(bContext &C,
                                     Object &ob,
                                     const PaintModeSettings &settings,
                                     ReportList *reports,
                                     const Brush *brush)
{
  if (settings.canvas_source != PAINT_CANVAS_SOURCE_MATERIAL) {
    return false;
  }
  Material *ma = BKE_paint_layers_active_material_get(&ob);
  if (ma == nullptr) {
    return false;
  }
  /* Base Color is enough to ask whether the stroke is refused: resolve answers Locked and Hidden
   * before any channel or mode logic (only NotLayered, InvalidChannel and NoActiveRow come first,
   * and the gate reports none of those), so the channel and the mode decide which row a later
   * stroke would paint, not whether it is refused. */
  PaintLayersTarget target;
  const PaintLayersTargetStatus status = BKE_paint_layers_target_resolve(
      *ma,
      int(PAINT_MATERIAL_CHANNEL_BASE_COLOR),
      BKE_paint_layers_target_mode(&settings),
      target);
  if (status == PaintLayersTargetStatus::RowTakesNoStrokes) {
    /* A generated kind names its own reason in the kind table; the other rows that take no stroke
     * have their own answers further along the stroke start, and a refusal here would pre-empt
     * them. */
    const MaterialPaintLayer *generated = (target.mode == PaintLayersTargetMode::Mask) ?
                                              target.mask_item :
                                              target.layer;
    if (generated != nullptr && BKE_paint_layers_row_takes_no_strokes(*generated)) {
      const char *reason = BKE_paint_layers_row_no_stroke_reason(*generated);
      BKE_report(reports,
                 RPT_ERROR,
                 TIP_(reason != nullptr ? reason : "This row is generated and cannot be painted"));
      return true;
    }
  }
  if (paint_layers_status_report(*ma, status, reports)) {
    return true;
  }
  /* A Fill row (a layer or a content correction) lays the flat value or the texture its slots
   * carry: its maps are assigned, not painted, and a stroke into them would overwrite the slot's
   * texture. The resolve keeps answering Ok for its readers (the slot list, the Image Editor), so
   * the stroke side asks the row's kind instead; #paint_layers_row_takes_no_fill_stroke is the one
   * place that turns it into the answer every stroke entry and fill path shares. */
  const MaterialPaintLayer *fill_row = BKE_paint_layers_active_layer_get(*ma);
  if (paint_layers_row_takes_no_fill_stroke(fill_row, settings)) {
    BKE_reportf(reports,
                RPT_WARNING,
                TIP_("Layer \"%s\" is a Fill and takes no stroke: assign textures to its slots "
                     "instead"),
                fill_row->name);
    return true;
  }
  /* A Curve Patch effect is stamped only through its own snapshot, entered from the row. Another
   * brush either writes ordinary dabs into the effect's maps (the next bake overwrites them) or,
   * with the Curve Patch stroke method, starts a free-standing patch session whose curve is not
   * stored in the effect. The resolve decides between taking the brush in hand (#Adopt), entering
   * the row's tool (#Redirect) and refusing, and carries the answer out. */
  return paint_layers_curve_patch_stroke_gate_report(C, ob, settings, reports, brush);
}

bool paint_layers_curve_patch_stroke_gate_report(bContext &C,
                                                 Object &ob,
                                                 const PaintModeSettings &settings,
                                                 ReportList *reports,
                                                 const Brush *brush)
{
  if (settings.canvas_source != PAINT_CANVAS_SOURCE_MATERIAL) {
    return false;
  }
  Material *ma = BKE_paint_layers_active_material_get(&ob);
  if (ma == nullptr) {
    return false;
  }
  PaintLayersTarget target;
  const PaintLayersTargetStatus status = BKE_paint_layers_target_resolve(
      *ma,
      int(PAINT_MATERIAL_CHANNEL_BASE_COLOR),
      BKE_paint_layers_target_mode(&settings),
      target);
  if (status != PaintLayersTargetStatus::Ok || target.mode != PaintLayersTargetMode::Content ||
      target.layer == nullptr)
  {
    return false;
  }
  return curve_patch_layer_stroke_target_resolve(C, *ma, *target.layer, brush, reports) !=
         CurvePatchStrokeTarget::Allow;
}

Image *mask_target_image_ensure(Main *bmain, Object &ob, const PaintModeSettings &settings)
{
  PaintLayersTarget target;
  if (!mask_target_get(ob, target)) {
    return nullptr;
  }
  Image *image = BKE_paint_layers_target_image(target);
  if (image == nullptr && bmain != nullptr) {
    image = BKE_paint_layers_target_ensure_writable(
        *bmain, target, settings.new_channel_image_size);
  }
  return image;
}

bool mask_target_image_create_if_missing(Main *bmain, Object &ob, const PaintModeSettings &settings)
{
  if (mask_target_image_get(ob) != nullptr || mask_target_image_ensure(bmain, ob, settings) == nullptr)
  {
    return false;
  }
  layer_maps_created_tag();
  return true;
}

void layer_maps_created_tag()
{
  WM_file_tag_modified();
}

ChannelSourceSet::ChannelSourceSet(const BrushMaterialPaint &brush_paint,
                                   const PaintModeSettings &settings,
                                   const int visible_material_channels,
                                   const bool resolve_mask_source)
{
  const bool mask_mode = settings.layer_target_mode == PAINT_LAYER_TARGET_MASK;
  std::optional<eMaterialPaintChannel> mask_channel;
  if (mask_mode) {
    /* A Mask stroke is a flat scalar unless the caller asked for the one source channel the brush
     * selects: #is_active() stays false and no other brush_paint.channels[] entry is read or has
     * an image opened. This keeps invariant M6 intact for every channel but that one. */
    if (!resolve_mask_source) {
      return;
    }
    mask_channel = mask_source_channel_get(brush_paint);
    if (!mask_channel) {
      return;
    }
  }
  bool any_source = false;
  const bool material_mode = brush_paint.source_mode == BRUSH_MATERIAL_PAINT_SOURCE_MATERIAL;
  const bool layer_source = BKE_paint_material_source_is_layer(brush_paint);
  const bool layer_row = layer_source &&
                         brush_paint.layer_source_scope ==
                             BRUSH_MATERIAL_PAINT_LAYER_SOURCE_SCOPE_ROW;
  const Material *material_for_resolve = nullptr;
  if (material_mode && !layer_row) {
    material_for_resolve = layer_source ? brush_paint.source_layer_owner :
                                          brush_paint.source_material;
  }
  const MaterialSourceResolve material_resolve =
      material_for_resolve != nullptr ? BKE_paint_material_source_resolve(material_for_resolve) :
                                        MaterialSourceResolve{};
  if (material_mode) {
    if (layer_row) {
      /* The row bake's own resolve decides which channels it could supply; it is null until the
       * first bake lands, which is what makes the channel unusable for a stroke in the meantime. */
      bake_ = ed::brush_layer_source::brush_layer_source_bake_get(brush_paint);
    }
    else if (material_for_resolve != nullptr) {
      bool any_baked = false;
      for (const int channel : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
        if (mask_channel && channel != *mask_channel) {
          continue;
        }
        any_baked |= material_resolve.channels[channel] == ChannelResolution::Baked;
      }
      if (any_baked) {
        /* Whatever is cached right now; the bake itself runs in a job (see
         * #material_source_bake_ensure), so a stroke never waits on a render. A channel with no bake
         * yet keeps painting its own value until one lands. */
        bake_ = ed::material_bake::material_source_bake_get(*material_for_resolve,
                                                            brush_paint.source_bake_size);
      }
    }
  }
  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    if (mask_channel && info.channel != *mask_channel) {
      continue;
    }
    /* The mask channel is picked by #mask_source_channel_get, not by what the brush paints into
     * the material, so the visibility gate of ordinary strokes must not veto it. */
    const bool channel_enabled = mask_mode ? true :
                                             BKE_paint_material_channel_is_enabled(
                                                 brush_paint,
                                                 settings,
                                                 visible_material_channels,
                                                 info.channel);
    if (!channel_enabled) {
      continue;
    }
    const BrushMaterialPaintChannel &channel = brush_paint.channels[info.channel];
    ChannelSource &source = sources_[info.channel];
    if (brush_paint.source_mode == BRUSH_MATERIAL_PAINT_SOURCE_MATERIAL) {
      const ChannelResolution resolution =
          layer_row ?
              (bake_ != nullptr ? bake_->resolution(info.channel) : ChannelResolution::Unavailable) :
              material_resolve.channels[info.channel];
      switch (resolution) {
        case ChannelResolution::Constant: {
          source.kind = ChannelSourceKind::Constant;
          source.constant_value = layer_row ?
                                      (bake_ != nullptr ? bake_->channel_constant(info.channel) :
                                                          float4(0.0f)) :
                                      material_resolve.constants[info.channel];
          source.usable = true;
          source.flip_green_channel = false;
          any_source = true;
          break;
        }
        case ChannelResolution::Image: {
          const ChannelSourceImage &resolved = material_resolve.images[info.channel];
          if (resolved.image == nullptr) {
            break;
          }
          source.kind = ChannelSourceKind::Image;
          source.image = resolved.image;
          source.image_iuser = resolved.iuser;
          /* The node carries no placement of its own, so the source is laid out by the mapping
           * every channel shares - the same one the Maps slots use. Built through the same helper
           * rather than from #shared_source_mapping directly: that #MTex only carries
           * `brush_map_mode`, and projection and size come from the channel's own defaulted slot.
           * The #Tex is dropped because the pixels come from the node's #Image instead. */
          BKE_paint_material_channel_effective_mtex(brush_paint, channel, source.effective_mtex);
          source.effective_mtex.tex = nullptr;
          source.mtex = &source.effective_mtex;
          source.flip_green_channel = info.channel == PAINT_MATERIAL_CHANNEL_NORMAL &&
                                      channel.normal_space ==
                                          BRUSH_MATERIAL_PAINT_NORMAL_SPACE_DIRECTX;
          any_source = true;
          break;
        }
        case ChannelResolution::Baked: {
          source.kind = ChannelSourceKind::Baked;
          source.alpha_weighted = layer_source;
          source.ibuf = bake_ != nullptr ?
                            const_cast<ImBuf *>(bake_->channel_image(info.channel)) :
                            nullptr;
          source.baked_revision = bake_ != nullptr ? bake_->revision() : 0;
          BKE_paint_material_channel_effective_mtex(brush_paint, channel, source.effective_mtex);
          source.effective_mtex.tex = nullptr;
          source.mtex = &source.effective_mtex;
          source.baked_target_uv =
              brush_paint.source_layout == BRUSH_MATERIAL_PAINT_SOURCE_LAYOUT_TARGET_UV;
          /* Target UV placement is sampled through #baked_target_uv, not the brush-relative
           * direct layout below: #sample_channel_source_with_layout tries the direct layout
           * first, so leaving this true would silently sample the bake with the brush's Area/View
           * mapping instead of the mesh UV it was actually baked against. */
          /* The direct samplers stride a float buffer by four, so a buffer of any other shape
           * would be read out of bounds. #bake_requests_render already normalizes every baked
           * buffer to four channels; this mirrors the identical guard the Mtex and Image kinds
           * apply, so a buffer that ever stops conforming disables direct sampling instead of
           * crashing. */
          const bool baked_buffer_ok = source.ibuf != nullptr &&
                                       source.ibuf->float_data() != nullptr &&
                                       source.ibuf->channels == 4;
          source.image_direct_sample = baked_buffer_ok && !source.baked_target_uv;
          /* A baked source has no #Tex for the texture engine to fall back on, so it can only be
           * sampled through a direct layout -- and #build_direct_layout supports every map mode
           * except 3D. Left usable, a 3D-mapped channel would reach the samplers, find no layout
           * and write zeros for the whole stroke: black Base Color, zero Roughness. Unusable is
           * the documented answer instead, and leaves the channel on its own value.
           * Target UV placement carries its own coordinates and needs no layout. */
          const bool map_mode_supported = source.baked_target_uv ||
                                          source.effective_mtex.brush_map_mode !=
                                              MTEX_MAP_MODE_3D;
          source.usable = baked_buffer_ok && map_mode_supported;
          source.flip_green_channel = info.channel == PAINT_MATERIAL_CHANNEL_NORMAL &&
                                      channel.normal_space ==
                                          BRUSH_MATERIAL_PAINT_NORMAL_SPACE_DIRECTX;
          any_source |= source.usable;
          break;
        }
        default:
          /* In Material mode the per-channel slots are not the configured source. */
          break;
      }
      continue;
    }
    if (!BKE_paint_material_channel_has_source(channel)) {
      continue;
    }
    source.kind = ChannelSourceKind::Mtex;
    BKE_paint_material_channel_effective_mtex(brush_paint, channel, source.effective_mtex);
    source.mtex = &source.effective_mtex;
    /* Resolved once per stroke, from the DNA flag, instead of on every sample. */
    source.flip_green_channel = info.channel == PAINT_MATERIAL_CHANNEL_NORMAL &&
                                channel.normal_space == BRUSH_MATERIAL_PAINT_NORMAL_SPACE_DIRECTX;
    any_source = true;
  }

  if (!any_source) {
    return;
  }

  pool_ = BKE_image_pool_new();

  /* Usability is decided once here rather than per sample, so the UI warning and the engine can
   * never disagree in the middle of a stroke. For IMAGE sources, probe ImBuf acquisition via the
   * stroke pool; a failed acquire marks the source unusable for the whole stroke. */
  for (const int i : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
    ChannelSource &source = sources_[i];
    /* "Correction Image" constants resolved once per stroke, next to the correction bake below:
     * every sample path then reads #prepared_correction instead of asking BKE and doing its
     * divisions again per texel (see #channel_sample_correction for the one gate). */
    if (const BrushMaterialPaintCorrection *correction =
            BKE_brush_material_paint_correction_for_channel(brush_paint, eMaterialPaintChannel(i)))
    {
      source.has_correction = true;
      source.prepared_correction = BKE_brush_material_paint_correction_prepare(*correction);
    }
    if (source.kind == ChannelSourceKind::Image) {
      /* An Image source has no #Tex to fall back on, so it is usable only when the pinned buffer
       * can be sampled directly. Anything else leaves the channel on its own value rather than
       * silently painting something the material does not describe. */
      ImageUser iuser = *source.image_iuser;
      ImBuf *ibuf = BKE_image_pool_acquire_ibuf(source.image, &iuser, pool_);
      const bool direct_sample = ibuf != nullptr &&
                                 channel_source_image_node_direct_ok(*source.mtex, ibuf);
      if (direct_sample) {
        if (ibuf->float_data() == nullptr) {
          source.do_linear_conversion = true;
          source.colorspace = ibuf->byte_buffer.colorspace;
        }
        source.ibuf = ibuf;
        source.pooled_ibuf = ibuf;
        source.pooled_do_linear_conversion = source.do_linear_conversion;
        source.pooled_colorspace = source.colorspace;
        source.image_direct_sample = true;
        source.usable = true;
      }
      else if (ibuf != nullptr) {
        BKE_image_pool_release_ibuf(source.image, ibuf, pool_);
      }
      active_ |= source.usable;
      continue;
    }
    if (source.kind != ChannelSourceKind::Mtex) {
      /* Constant and Baked settled their usability in the Material-mode branch above and own no
       * pooled #ImBuf to probe here, but they still make the sampler active. Without this the
       * whole sampler reported #is_active false for a Material-mode stroke, callers dropped it
       * (see #active_sampler in `sculpt_paint_image.cc`), and nothing ever sampled the bake. */
      active_ |= source.usable;
      continue;
    }
    const Tex *tex = source.mtex->tex;
    if (tex == nullptr) {
      source.usable = false;
      continue;
    }
    if (tex->type == TEX_IMAGE) {
      if (tex->ima == nullptr) {
        source.usable = false;
        continue;
      }
      /* Acquire may update ImageUser; keep a local copy so the const Tex on the brush is not
       * mutated through a const path. */
      ImageUser iuser = tex->iuser;
      ImBuf *ibuf = BKE_image_pool_acquire_ibuf(tex->ima, &iuser, pool_);
      source.usable = ibuf != nullptr;
      if (ibuf && ibuf->float_data() == nullptr) {
        source.do_linear_conversion = true;
        source.colorspace = ibuf->byte_buffer.colorspace;
      }
      /* Keep the ImBuf pinned for the stroke when a direct bilinear sample can replace
       * #RE_texture_evaluate. Otherwise release as before; usability is already decided. */
      const bool direct_sample = ibuf != nullptr &&
                                 channel_source_image_direct_ok(tex, source.mtex, ibuf);
      if (direct_sample) {
        source.image = tex->ima;
        source.ibuf = ibuf;
        source.pooled_ibuf = ibuf;
        source.pooled_do_linear_conversion = source.do_linear_conversion;
        source.pooled_colorspace = source.colorspace;
        source.image_direct_sample = true;
        /* In Mask mode only the Mask Source's channel resolves, so the flag below says exactly
         * "this channel's buffer feeds a Mask coverage read" (see #channel_source_bake_correction).
         */
        BLI_assert(!mask_mode || (mask_channel && eMaterialPaintChannel(i) == *mask_channel));
        channel_source_bake_correction(brush_paint,
                                       settings,
                                       *tex->ima,
                                       iuser,
                                       *ibuf,
                                       source,
                                       eMaterialPaintChannel(i),
                                       correction_buffers_[i],
                                       /*for_mask=*/mask_mode);
      }
      else {
        BKE_image_pool_release_ibuf(tex->ima, ibuf, pool_);
      }
    }
    else {
      source.usable = true;
    }
    active_ |= source.usable;
  }

  /* Resolve Preserve Aspect once per stroke. The per-texel 2D and UV samplers read this instead
   * of acquiring the image buffer again; a source without a placement keeps (1, 1). */
  for (ChannelSource &source : sources_) {
    if (source.mtex == nullptr) {
      continue;
    }
    source.aspect = source.ibuf != nullptr ?
                        BKE_brush_get_aspect_correction_from_ibuf(source.mtex, source.ibuf) :
                        BKE_brush_get_aspect_correction(source.mtex, nullptr);
  }
}

ChannelSourceSet::~ChannelSourceSet()
{
  if (pool_ != nullptr) {
    for (ChannelSource &source : sources_) {
      /* #pooled_ibuf, not #ibuf: a channel served from the correction cache samples the cache's
       * copy, and giving that back to the pool would corrupt it. */
      if (source.pooled_ibuf == nullptr || source.image == nullptr) {
        continue;
      }
      BKE_image_pool_release_ibuf(source.image, source.pooled_ibuf, pool_);
      source.pooled_ibuf = nullptr;
    }
    BKE_image_pool_free(pool_);
  }
}

bool ChannelSourceSet::is_active() const
{
  return active_;
}

bool ChannelSourceSet::channel_source_failed(const eMaterialPaintChannel channel) const
{
  const ChannelSource &source = sources_[channel];
  return (source.mtex != nullptr || source.kind == ChannelSourceKind::Baked) && !source.usable;
}

const ChannelSourceSet::ChannelSource &ChannelSourceSet::source(const int channel) const
{
  return sources_[channel];
}

ImagePool *ChannelSourceSet::pool() const
{
  return pool_;
}

static void attach_direct_sample_image(DirectSampleLayout &layout,
                                       const ChannelSourceSet::ChannelSource &source,
                                       const MTex &mtex)
{
  if (layout.kind == DirectSampleKind::Disabled) {
    return;
  }
  /* Image and Baked sources have no #Tex: their buffer is the whole description, so only #Mtex
   * has to prove that its texture is still there. */
  const bool has_buffer = source.ibuf != nullptr &&
                          ((source.kind == ChannelSourceKind::Image ||
                            source.kind == ChannelSourceKind::Baked) ||
                           (source.kind == ChannelSourceKind::Mtex && mtex.tex != nullptr));
  if (!has_buffer) {
    layout.kind = DirectSampleKind::Disabled;
    return;
  }
  const ImBuf *ibuf = source.ibuf;
  if (ibuf->x <= 0 || ibuf->y <= 0) {
    layout.kind = DirectSampleKind::Disabled;
    return;
  }
  layout.float_pixels = ibuf->float_data();
  layout.byte_pixels = reinterpret_cast<const uchar *>(ibuf->byte_data());
  if (layout.float_pixels == nullptr && layout.byte_pixels == nullptr) {
    layout.kind = DirectSampleKind::Disabled;
    return;
  }
  layout.ibuf_x = ibuf->x;
  layout.ibuf_y = ibuf->y;
  /* Image and Baked have no #Tex, so repeat wrapping is their complete extension description.
   * Kept in step with #ChannelSourceSet::sample_image_direct. */
  const Tex *tex = mtex.tex;
  layout.wrap = tex == nullptr || tex->extend == TEX_REPEAT;
  layout.clip = tex != nullptr && tex->extend == TEX_CLIP;
  layout.alpha_weighted = source.alpha_weighted;
  layout.eval_size_x = mtex.size[0];
  layout.eval_size_y = mtex.size[1];
  layout.eval_ofs_x = mtex.ofs[0];
  layout.eval_ofs_y = mtex.ofs[1];
}

SourceFlip material_source_flip(const Brush &brush, const bke::PaintRuntime *runtime)
{
  /* No 3D veto here: a 3D-mapped source is never sampled through these 2D coordinates -- the
   * object-space paths sample with #BKE_brush_sample_tex_3d, whose 3D branch takes no flip, and
   * the 2D canvas deliberately remaps 3D to a 2D mode (see paint_2d_source_map_mode_for_2d), so
   * it does mirror. Callers that preview a 3D-mapped source decide for themselves. */
  SourceFlip flip;
  const BrushMaterialPaint *material_paint = brush.material_paint;
  if (material_paint == nullptr) {
    return flip;
  }
  const eMTex_BrushMappingFlags flags = material_paint->shared_source_mapping.mapping_flags;
  flip.x = (flags & MTEX_MAPPING_FLIP_X) != 0;
  flip.y = (flags & MTEX_MAPPING_FLIP_Y) != 0;
  if (runtime != nullptr) {
    /* XOR, the same static-plus-random rule as #BKE_brush_mtex_flip_x: the draw is 50/50, so each
     * dab lands on the mirrored or the unmirrored sample. */
    if (flags & MTEX_MAPPING_FLIP_X_RANDOM) {
      flip.x = flip.x != runtime->tex_flip.channel_x;
    }
    if (flags & MTEX_MAPPING_FLIP_Y_RANDOM) {
      flip.y = flip.y != runtime->tex_flip.channel_y;
    }
  }
  return flip;
}

void material_source_flip_coords(const SourceFlip &flip, float &x, float &y)
{
  if (flip.x) {
    x = -x;
  }
  if (flip.y) {
    y = -y;
  }
}

void material_source_mtex_apply_flip(const Brush &brush, MTex &mtex)
{
  const BrushMaterialPaint *material_paint = brush.material_paint;
  if (material_paint == nullptr) {
    return;
  }
  const int flip_bits = MTEX_MAPPING_FLIP_X | MTEX_MAPPING_FLIP_Y |
                        MTEX_MAPPING_FLIP_X_RANDOM | MTEX_MAPPING_FLIP_Y_RANDOM;
  const int shared_bits = int(material_paint->shared_source_mapping.mapping_flags) & flip_bits;
  mtex.mapping_flags = eMTex_BrushMappingFlags(int(mtex.mapping_flags) | shared_bits);
}

DirectSampleLayout make_direct_sample_layout(const ChannelSourceSet::ChannelSource &source,
                                             const MTex &mtex,
                                             const bke::PaintRuntime *paint_runtime,
                                             const Brush &brush,
                                             const float4x4 *area_local_mat)
{
  DirectSampleLayout layout;
  if (!source.image_direct_sample) {
    return layout;
  }

  const SourceFlip flip = material_source_flip(brush, paint_runtime);
  layout.flip_x = flip.x;
  layout.flip_y = flip.y;

  layout.size_x = mtex.size[0];
  layout.size_y = mtex.size[1];
  layout.ofs_x = mtex.ofs[0];
  layout.ofs_y = mtex.ofs[1];
  /* Preserve Aspect reads the source's own pixels: for Image and Baked the #MTex carries no #Tex,
   * so the pinned buffer is the only place the image's ratio is visible; an #Mtex source without a
   * pinned buffer goes through its own image. Taken from the #MTex passed in, not from
   * #ChannelSource::aspect: the Image Editor builds the layout against a remapped copy (3D becomes
   * View Plane) and the sampler must follow that copy's mapping mode. Once per layout, never per
   * texel. */
  const float2 aspect = source.ibuf != nullptr ?
                            BKE_brush_get_aspect_correction_from_ibuf(&mtex, source.ibuf) :
                            BKE_brush_get_aspect_correction(&mtex, nullptr);
  layout.aspect_x = aspect.x;
  layout.aspect_y = aspect.y;
  layout.sample_bias = brush.texture_sample_bias;

  if (mtex.brush_map_mode == MTEX_MAP_MODE_AREA) {
    if (area_local_mat == nullptr) {
      return layout;
    }
    layout.kind = DirectSampleKind::Area;
    layout.local_mat = area_local_mat;
  }
  else if (mtex.brush_map_mode == MTEX_MAP_MODE_3D) {
    return layout;
  }
  else if (mtex.brush_map_mode == MTEX_MAP_MODE_STENCIL) {
    layout.kind = DirectSampleKind::Stencil;
    layout.rotation = -mtex.rot;
    layout.rotate = layout.rotation > 0.001f || layout.rotation < -0.001f;
    layout.stencil_pos_x = brush.stencil_pos[0];
    layout.stencil_pos_y = brush.stencil_pos[1];
    layout.stencil_dim_x = brush.stencil_dimension[0];
    layout.stencil_dim_y = brush.stencil_dimension[1];
  }
  else {
    if (paint_runtime == nullptr) {
      return layout;
    }
    layout.rotation = -mtex.rot;
    if (mtex.brush_map_mode == MTEX_MAP_MODE_VIEW) {
      layout.kind = DirectSampleKind::View;
      layout.rotation -= paint_runtime->brush_rotation;
      layout.tex_mouse_x = paint_runtime->tex_mouse[0];
      layout.tex_mouse_y = paint_runtime->tex_mouse[1];
      layout.invradius = 1.0f / paint_runtime->pixel_radius;
    }
    else if (mtex.brush_map_mode == MTEX_MAP_MODE_TILED) {
      layout.kind = DirectSampleKind::Tiled;
      layout.invradius = 1.0f / paint_runtime->start_pixel_radius;
    }
    else if (mtex.brush_map_mode == MTEX_MAP_MODE_RANDOM) {
      layout.kind = DirectSampleKind::Random;
      layout.rotation -= paint_runtime->brush_rotation;
      layout.tex_mouse_x = paint_runtime->tex_mouse[0];
      layout.tex_mouse_y = paint_runtime->tex_mouse[1];
      layout.invradius = 1.0f / paint_runtime->pixel_radius;
    }
    else {
      return layout;
    }
    layout.rotate = layout.rotation > 0.001f || layout.rotation < -0.001f;
  }

  attach_direct_sample_image(layout, source, mtex);
  return layout;
}

static void apply_direct_sample_rotation(const DirectSampleLayout &layout, float &x, float &y)
{
  if (!layout.rotate) {
    return;
  }
  const float angle = atan2f(y, x) + layout.rotation;
  const float flen = sqrtf(x * x + y * y);
  x = flen * cosf(angle);
  y = flen * sinf(angle);
}

/**
 * Bilinear sample of a four-channel float buffer that weights each texel's color by its alpha.
 *
 * A baked layer is transparent where the layer has no content, and those texels hold black. A
 * plain bilinear blend drags that black into the color along every transparent edge, which reads
 * as dark rims in Base Color and as zero Metallic or Roughness; weighting by alpha keeps the color
 * of the opaque neighbors and leaves the coverage to the alpha. Same texel convention as
 * #math::interpolate_bilinear_fl: no half-texel offset.
 */
float4 interpolate_bilinear_alpha_weighted_fl(
    const float *pixels, const int width, const int height, const float px, const float py,
    const bool wrap)
{
  const float fx = math::floor(px);
  const float fy = math::floor(py);
  const float tx = px - fx;
  const float ty = py - fy;
  const int x0 = int(fx);
  const int y0 = int(fy);
  const float weights[4] = {(1.0f - tx) * (1.0f - ty), tx * (1.0f - ty), (1.0f - tx) * ty, tx * ty};
  const int2 offsets[4] = {int2(0, 0), int2(1, 0), int2(0, 1), int2(1, 1)};
  float3 rgb_weighted(0.0f);
  float alpha = 0.0f;
  for (const int i : IndexRange(4)) {
    int x = x0 + offsets[i].x;
    int y = y0 + offsets[i].y;
    if (wrap) {
      x = ((x % width) + width) % width;
      y = ((y % height) + height) % height;
    }
    else {
      x = math::clamp(x, 0, width - 1);
      y = math::clamp(y, 0, height - 1);
    }
    const float *texel = pixels + (int64_t(y) * int64_t(width) + int64_t(x)) * 4;
    const float texel_alpha = texel[3] * weights[i];
    rgb_weighted += float3(texel[0], texel[1], texel[2]) * texel_alpha;
    alpha += texel_alpha;
  }
  const float3 rgb = alpha > 1e-6f ? rgb_weighted / alpha : float3(0.0f);
  return float4(rgb.x, rgb.y, rgb.z, alpha);
}

static bool sample_layout_image(const DirectSampleLayout &layout,
                                const float tex_x,
                                const float tex_y,
                                float *r_value,
                                float4 &r_rgba)
{
  if (layout.ibuf_x <= 0 || layout.ibuf_y <= 0) {
    return false;
  }

  /* Same placement as #RE_texture_evaluate: size/ofs applied again on top of the already
   * mapped \a tex_x / \a tex_y, then #do_2d_mapping for #MTEX_FLAT. */
  const float vx = layout.eval_size_x * (tex_x + layout.eval_ofs_x);
  const float vy = layout.eval_size_y * (tex_y + layout.eval_ofs_y);
  const float u = (vx + 1.0f) * 0.5f;
  const float v = (vy + 1.0f) * 0.5f;

  if (layout.clip) {
    const int x = int(math::floor(u * float(layout.ibuf_x)));
    const int y = int(math::floor(v * float(layout.ibuf_y)));
    if (x < 0 || y < 0 || x >= layout.ibuf_x || y >= layout.ibuf_y) {
      r_rgba = float4(0.0f);
      if (r_value != nullptr) {
        *r_value = 0.0f;
      }
      return true;
    }
  }

  /* Pixel coordinates matching #imagewrap's `fx * ibuf->x` (no half-texel offset). */
  const float px = u * float(layout.ibuf_x);
  const float py = v * float(layout.ibuf_y);

  if (layout.coverage_pixels != nullptr) {
    /* A Mask Source's precomputed coverage: single channel, and the same placement math as the
     * image branches below - the reduction happened once per source texel, not once per dab. */
    const float value = interpolate_bilinear_channel_fl(
        layout.coverage_pixels, layout.ibuf_x, layout.ibuf_y, px, py, layout.wrap);
    if (r_value != nullptr) {
      *r_value = value;
    }
    r_rgba = float4(value, value, value, 1.0f);
    return true;
  }

  if (layout.float_pixels != nullptr && layout.alpha_weighted) {
    r_rgba = interpolate_bilinear_alpha_weighted_fl(
        layout.float_pixels, layout.ibuf_x, layout.ibuf_y, px, py, layout.wrap);
  }
  else if (layout.float_pixels != nullptr) {
    r_rgba = layout.wrap ? math::interpolate_bilinear_wrap_fl(
                               layout.float_pixels, layout.ibuf_x, layout.ibuf_y, px, py) :
                           math::interpolate_bilinear_fl(
                               layout.float_pixels, layout.ibuf_x, layout.ibuf_y, px, py);
  }
  else {
    const uchar4 col = layout.wrap ? math::interpolate_bilinear_wrap_byte(
                                         layout.byte_pixels, layout.ibuf_x, layout.ibuf_y, px, py) :
                                     math::interpolate_bilinear_byte(
                                         layout.byte_pixels, layout.ibuf_x, layout.ibuf_y, px, py);
    rgba_uchar_to_float(r_rgba, col);
  }

  if (r_value != nullptr) {
    *r_value = IMB_colormanagement_get_luminance(r_rgba);
  }
  return true;
}

/**
 * #make_direct_sample_layout for the Sculpt path, which reaches the mapping state through the
 * stroke cache and defaults #MTEX_MAP_MODE_AREA to the brush's shared local matrix.
 */
static DirectSampleLayout make_direct_sample_layout_sculpt(
    const ChannelSourceSet::ChannelSource &source,
    const SculptSession &ss,
    const Brush &brush,
    const float4x4 *area_local_mat)
{
  if (ss.cache == nullptr || source.mtex == nullptr) {
    return {};
  }
  const bke::PaintRuntime *paint_runtime = ss.cache->paint != nullptr ? ss.cache->paint->runtime :
                                                                        nullptr;
  return make_direct_sample_layout(
      source,
      *source.mtex,
      paint_runtime,
      brush,
      area_local_mat != nullptr ? area_local_mat : &ss.cache->brush_local_mat);
}

bool sample_direct_layout(const DirectSampleLayout &layout,
                          const float3 &symm_point,
                          const float2 &view_point_2d,
                          float *r_value,
                          float4 &r_rgba)
{
  float tex_x = 0.0f;
  float tex_y = 0.0f;
  switch (layout.kind) {
    case DirectSampleKind::Disabled: {
      return false;
    }
    case DirectSampleKind::Area: {
      float3 point = symm_point;
      mul_m4_v3(layout.local_mat->ptr(), point);
      tex_x = point.x * layout.aspect_x * layout.size_x + layout.ofs_x;
      tex_y = point.y * layout.aspect_y * layout.size_y + layout.ofs_y;
      break;
    }
    case DirectSampleKind::Stencil: {
      float x = view_point_2d[0] - layout.stencil_pos_x;
      float y = view_point_2d[1] - layout.stencil_pos_y;
      apply_direct_sample_rotation(layout, x, y);
      if (fabsf(x) > layout.stencil_dim_x || fabsf(y) > layout.stencil_dim_y) {
        zero_v4(r_rgba);
        if (r_value != nullptr) {
          *r_value = 0.0f;
        }
        return true;
      }
      tex_x = x / layout.stencil_dim_x;
      tex_y = y / layout.stencil_dim_y;
      break;
    }
    case DirectSampleKind::View:
    case DirectSampleKind::Random: {
      float x = (view_point_2d[0] - layout.tex_mouse_x) * layout.invradius;
      float y = (view_point_2d[1] - layout.tex_mouse_y) * layout.invradius;
      apply_direct_sample_rotation(layout, x, y);
      /* Aspect widens the rotated coordinates, exactly where #BKE_brush_sample_tex_3d applies it
       * for the same mapping modes (before Size, after rotation). */
      x *= layout.aspect_x;
      y *= layout.aspect_y;
      tex_x = x;
      tex_y = y;
      break;
    }
    case DirectSampleKind::Tiled: {
      float x = view_point_2d[0] * layout.invradius;
      float y = view_point_2d[1] * layout.invradius;
      apply_direct_sample_rotation(layout, x, y);
      x *= layout.aspect_x;
      y *= layout.aspect_y;
      tex_x = x;
      tex_y = y;
      break;
    }
  }

  material_source_flip_coords({layout.flip_x, layout.flip_y}, tex_x, tex_y);

  if (!sample_layout_image(layout, tex_x, tex_y, r_value, r_rgba)) {
    return false;
  }
  /* Match #sculpt_apply_texture (Area) vs #BKE_brush_sample_tex_3d (view-relative) bias. */
  if (layout.kind == DirectSampleKind::Area) {
    add_v3_fl(r_rgba, layout.sample_bias);
    if (r_value != nullptr) {
      *r_value -= layout.sample_bias;
    }
  }
  else if (r_value != nullptr) {
    *r_value += layout.sample_bias;
  }
  return true;
}

/* How many texels ahead of the one being sampled the source rows are requested. */
static constexpr int direct_prefetch_ahead = 8;

#if BLI_HAVE_SSE2
/**
 * Request the cache lines of the two image rows a bilinear sample at (\a px, \a py) reads. The
 * right-hand neighbor usually shares the line and is requested too for the quarter of samples where
 * it does not. A hint only: a wrong address costs speed, never correctness.
 */
static void prefetch_bilinear_footprint(const float *float_pixels,
                                        const uchar *byte_pixels,
                                        const int width,
                                        const int height,
                                        const float px,
                                        const float py,
                                        const bool wrap)
{
  /* Also rejects NaN, whose conversion to int is undefined. */
  if (!(fabsf(px) < 1.0e8f && fabsf(py) < 1.0e8f)) {
    return;
  }

  int x = int(floorf(px));
  int y = int(floorf(py));
  int y_next = y + 1;
  if (wrap) {
    x %= width;
    x += x < 0 ? width : 0;
    y %= height;
    y += y < 0 ? height : 0;
    y_next = y + 1 == height ? 0 : y + 1;
  }
  else {
    x = math::clamp(x, 0, width - 1);
    y = math::clamp(y, 0, height - 1);
    y_next = math::min(y + 1, height - 1);
  }

  const bool has_right = x + 1 < width;
  if (float_pixels != nullptr) {
    const float *row_a = float_pixels + (int64_t(y) * width + x) * 4;
    const float *row_b = float_pixels + (int64_t(y_next) * width + x) * 4;
    _mm_prefetch(reinterpret_cast<const char *>(row_a), _MM_HINT_T0);
    _mm_prefetch(reinterpret_cast<const char *>(row_b), _MM_HINT_T0);
    if (has_right) {
      _mm_prefetch(reinterpret_cast<const char *>(row_a + 4), _MM_HINT_T0);
      _mm_prefetch(reinterpret_cast<const char *>(row_b + 4), _MM_HINT_T0);
    }
  }
  else if (byte_pixels != nullptr) {
    const uchar *row_a = byte_pixels + (int64_t(y) * width + x) * 4;
    const uchar *row_b = byte_pixels + (int64_t(y_next) * width + x) * 4;
    _mm_prefetch(reinterpret_cast<const char *>(row_a), _MM_HINT_T0);
    _mm_prefetch(reinterpret_cast<const char *>(row_b), _MM_HINT_T0);
  }
}

/**
 * Ask the CPU to load the source rows #sample_direct_layout will read for this texel.
 *
 * Sampling a large source (a 2048x2048 float image is 64 MB) is bound by memory latency, not math:
 * with the image shrunk to 128x128 the same loop runs about five times faster. The texels of a
 * chunk are independent, so their loads can overlap if they are issued early; the out-of-order
 * window alone covers only two or three iterations of this loop.
 *
 * This is a hint, so it cannot change a result: the arithmetic below mirrors the coordinate math of
 * #sample_direct_layout and #sample_layout_image only to find the same addresses, and an address
 * that is a little off costs speed, never correctness. The sampling itself is untouched.
 */
static void prefetch_direct_layout(const DirectSampleLayout &layout,
                                   const float3 &symm_point,
                                   const float2 &view_point_2d)
{
  float tex_x = 0.0f;
  float tex_y = 0.0f;
  switch (layout.kind) {
    case DirectSampleKind::Disabled: {
      return;
    }
    case DirectSampleKind::Area: {
      float3 point = symm_point;
      mul_m4_v3(layout.local_mat->ptr(), point);
      tex_x = point.x * layout.aspect_x * layout.size_x + layout.ofs_x;
      tex_y = point.y * layout.aspect_y * layout.size_y + layout.ofs_y;
      break;
    }
    case DirectSampleKind::Stencil: {
      float x = view_point_2d[0] - layout.stencil_pos_x;
      float y = view_point_2d[1] - layout.stencil_pos_y;
      apply_direct_sample_rotation(layout, x, y);
      if (fabsf(x) > layout.stencil_dim_x || fabsf(y) > layout.stencil_dim_y) {
        /* Sampled as transparent without reading the image. */
        return;
      }
      tex_x = x / layout.stencil_dim_x;
      tex_y = y / layout.stencil_dim_y;
      break;
    }
    case DirectSampleKind::View:
    case DirectSampleKind::Random: {
      float x = (view_point_2d[0] - layout.tex_mouse_x) * layout.invradius;
      float y = (view_point_2d[1] - layout.tex_mouse_y) * layout.invradius;
      apply_direct_sample_rotation(layout, x, y);
      x *= layout.aspect_x;
      y *= layout.aspect_y;
      tex_x = x;
      tex_y = y;
      break;
    }
    case DirectSampleKind::Tiled: {
      float x = view_point_2d[0] * layout.invradius;
      float y = view_point_2d[1] * layout.invradius;
      apply_direct_sample_rotation(layout, x, y);
      x *= layout.aspect_x;
      y *= layout.aspect_y;
      tex_x = x;
      tex_y = y;
      break;
    }
  }
  if (layout.ibuf_x <= 0 || layout.ibuf_y <= 0) {
    return;
  }

  material_source_flip_coords({layout.flip_x, layout.flip_y}, tex_x, tex_y);

  const float u = (layout.eval_size_x * (tex_x + layout.eval_ofs_x) + 1.0f) * 0.5f;
  const float v = (layout.eval_size_y * (tex_y + layout.eval_ofs_y) + 1.0f) * 0.5f;
  prefetch_bilinear_footprint(layout.float_pixels,
                              layout.byte_pixels,
                              layout.ibuf_x,
                              layout.ibuf_y,
                              u * float(layout.ibuf_x),
                              v * float(layout.ibuf_y),
                              layout.wrap);
}
#else
static void prefetch_direct_layout(const DirectSampleLayout & /*layout*/,
                                   const float3 & /*symm_point*/,
                                   const float2 & /*view_point_2d*/)
{
}
#endif

/** Start the loads for the first texels of a chunk, so the loop only has to keep ahead of them. */
static void prefetch_direct_prime(const DirectSampleLayout &layout,
                                  const Span<TexelSampleContext> contexts,
                                  const Span<float> factors)
{
  if (layout.kind == DirectSampleKind::Disabled) {
    return;
  }
  const int num = int(std::min<int64_t>(direct_prefetch_ahead, contexts.size()));
  for (const int i : IndexRange(num)) {
    if (factors[i] != 0.0f) {
      prefetch_direct_layout(layout, contexts[i].symm_point, contexts[i].view_point_2d);
    }
  }
}

/** Request the loads for the texel #direct_prefetch_ahead iterations after \a i. */
static void prefetch_direct_ahead(const DirectSampleLayout &layout,
                                  const Span<TexelSampleContext> contexts,
                                  const Span<float> factors,
                                  const int i)
{
  const int64_t ahead = int64_t(i) + direct_prefetch_ahead;
  if (ahead < contexts.size() && factors[ahead] != 0.0f &&
      layout.kind != DirectSampleKind::Disabled)
  {
    prefetch_direct_layout(layout, contexts[ahead].symm_point, contexts[ahead].view_point_2d);
  }
}

static void sample_channel_source_with_layout(const DirectSampleLayout &layout,
                                              const ChannelSourceSet &sources,
                                              const ChannelSourceSet::ChannelSource &source,
                                              const SculptSession &ss,
                                              const Brush &brush,
                                              const TexelSampleContext &ctx,
                                              const int thread,
                                              const float4x4 *area_local_mat,
                                              float *r_value,
                                              float4 &r_rgba)
{
  /* TODO(perf): the texture sample is the largest CPU term of a PBR dab and it is bound by memory
   * latency: a 2048x2048 float source costs ~70-100 ns per texel with Area Plane mapping, a 128x128
   * one ~30 ns. #prefetch_direct_layout already overlaps the loads (about 155 ns before it). Ideas:
   * - A copy of the source in a tiled/swizzled layout, built once per stroke, so the four taps of
   *   a bilinear sample share a cache line and a page.
   * - A larger prefetch window, or requesting every row of a chunk before sampling it.
   * - Stencil mapping does not follow the brush, so its value for a texel could be kept for the
   *   whole stroke while the view stays fixed; an Area sample moves with the brush and cannot.
   * - Sampling once per mouse event does not pay: an event holds only ~1.5 dabs. */
  if (sample_direct_layout(layout, ctx.symm_point, ctx.view_point_2d, r_value, r_rgba)) {
    return;
  }
  if (source.kind == ChannelSourceKind::Baked && source.baked_target_uv) {
    /* Target UV is an explicit alternative to brush placement for baked sources. */
    if (ctx.uv.x >= 0.0f && sources.sample_baked(source, ctx.uv.x, ctx.uv.y, r_value, r_rgba)) {
      return;
    }
    r_rgba = float4(0.0f);
    if (r_value != nullptr) {
      *r_value = 0.0f;
    }
    return;
  }
  if (source.kind == ChannelSourceKind::Image || source.kind == ChannelSourceKind::Baked) {
    /* #RE_texture_evaluate needs a #Tex, while Image and brush-mapped Baked sources have none.
     * Reaching here means the direct placement could not be built, so report nothing rather than
     * dereferencing the null texture. */
    r_rgba = float4(0.0f);
    if (r_value != nullptr) {
      *r_value = 0.0f;
    }
    return;
  }
  float dummy_value = 0.0f;
  float *value_ptr = r_value != nullptr ? r_value : &dummy_value;
  /* The texture-engine fallback samples this channel's own MTex, so carry the shared mapping's
   * static flip bits into it; the stroke state supplies the random part. */
  MTex mtex = dna::shallow_copy(*source.mtex);
  material_source_mtex_apply_flip(brush, mtex);
  sculpt_apply_texture(ss,
                       brush,
                       mtex,
                       eBrushTextureSlot::ChannelSource,
                       ctx,
                       thread,
                       value_ptr,
                       r_rgba,
                       sources.pool(),
                       area_local_mat);
}

static void sample_channel_source(const ChannelSourceSet &sources,
                                  const ChannelSourceSet::ChannelSource &source,
                                  const SculptSession &ss,
                                  const Brush &brush,
                                  const TexelSampleContext &ctx,
                                  const int thread,
                                  const float4x4 *area_local_mat,
                                  float *r_value,
                                  float4 &r_rgba)
{
  const DirectSampleLayout layout = make_direct_sample_layout_sculpt(
      source, ss, brush, area_local_mat);
  sample_channel_source_with_layout(
      layout, sources, source, ss, brush, ctx, thread, area_local_mat, r_value, r_rgba);
}

/**
 * Where \a tex_x / \a tex_y land in \a source's pixel grid: the placement #ChannelSourceSet
 * ::sample_image_direct applies (Size / Offset on top of the already mapped coordinates, then the
 * FLAT mapping to [0, 1], with the #TEX_CLIP bounds checked against the source's texture). Shared
 * with the coverage read below, whose precomputed grey must land exactly where this sampler puts
 * the source's colors.
 *
 * \param r_px, r_py: pixel coordinates matching #imagewrap's `fx * ibuf->x` (no half-texel
 *                     offset).
 * \param r_wrap: whether out-of-grid coordinates repeat rather than clamp (no #Tex, or
 *                #TEX_REPEAT).
 * \return false when the placement falls outside #TEX_CLIP bounds; the caller reports an empty
 *         sample, exactly as #sample_image_direct does.
 */
static bool sample_image_direct_placement(const ChannelSourceSet::ChannelSource &source,
                                          const float tex_x,
                                          const float tex_y,
                                          float *r_px,
                                          float *r_py,
                                          bool *r_wrap)
{
  const MTex *mtex = source.mtex;
  const Tex *tex = mtex->tex;
  const ImBuf *ibuf = source.ibuf;

  /* Same placement as #RE_texture_evaluate: size/ofs applied again on top of the already
   * mapped \a tex_x / \a tex_y, then #do_2d_mapping for #MTEX_FLAT. */
  const float vx = mtex->size[0] * (tex_x + mtex->ofs[0]);
  const float vy = mtex->size[1] * (tex_y + mtex->ofs[1]);
  const float u = (vx + 1.0f) * 0.5f;
  const float v = (vy + 1.0f) * 0.5f;

  if (tex != nullptr && tex->extend == TEX_CLIP) {
    const int x = int(math::floor(u * float(ibuf->x)));
    const int y = int(math::floor(v * float(ibuf->y)));
    if (x < 0 || y < 0 || x >= ibuf->x || y >= ibuf->y) {
      return false;
    }
  }

  /* Pixel coordinates matching #imagewrap's `fx * ibuf->x` (no half-texel offset). */
  *r_px = u * float(ibuf->x);
  *r_py = v * float(ibuf->y);
  /* Image and Baked have no #Tex, so repeat is their complete extension description. */
  *r_wrap = tex == nullptr || tex->extend == TEX_REPEAT;
  return true;
}

bool ChannelSourceSet::sample_image_direct(const ChannelSource &source,
                                           const float tex_x,
                                           const float tex_y,
                                           float *r_value,
                                           float4 &r_rgba) const
{
  if (!source.image_direct_sample || source.ibuf == nullptr || source.mtex == nullptr) {
    return false;
  }

  const MTex *mtex = source.mtex;
  /* Image and Baked sources have no #Tex, so repeat is their complete extension description. */
  const Tex *tex = mtex->tex;
  if (tex == nullptr && source.kind != ChannelSourceKind::Image &&
      source.kind != ChannelSourceKind::Baked)
  {
    return false;
  }
  const ImBuf *ibuf = source.ibuf;
  if (ibuf->x <= 0 || ibuf->y <= 0) {
    return false;
  }

  float px, py;
  bool wrap;
  if (!sample_image_direct_placement(source, tex_x, tex_y, &px, &py, &wrap)) {
    r_rgba = float4(0.0f);
    if (r_value != nullptr) {
      *r_value = 0.0f;
    }
    return true;
  }

  if (ibuf->float_data() != nullptr) {
    if (source.alpha_weighted) {
      r_rgba = interpolate_bilinear_alpha_weighted_fl(
          ibuf->float_data(), ibuf->x, ibuf->y, px, py, wrap);
    }
    else {
      r_rgba = wrap ? imbuf::interpolate_bilinear_wrap_fl(ibuf, px, py) :
                      imbuf::interpolate_bilinear_fl(ibuf, px, py);
    }
  }
  else {
    const uchar4 col = wrap ? imbuf::interpolate_bilinear_wrap_byte(ibuf, px, py) :
                              imbuf::interpolate_bilinear_byte(ibuf, px, py);
    rgba_uchar_to_float(r_rgba, col);
  }

  if (r_value != nullptr) {
    *r_value = IMB_colormanagement_get_luminance(r_rgba);
  }
  return true;
}

bool ChannelSourceSet::sample_image_direct_coverage(const ChannelSource &source,
                                                    const MaskSourceCoverage &coverage,
                                                    const float tex_x,
                                                    const float tex_y,
                                                    float *r_value,
                                                    float4 &r_rgba) const
{
  if (source.mtex == nullptr || source.ibuf == nullptr || !coverage.matches(*source.ibuf)) {
    /* No placement to apply, or the grey was not built for this grid: the caller samples the
     * image itself, exactly as when the source is not directly sampleable. */
    return false;
  }
  float px, py;
  bool wrap;
  if (!sample_image_direct_placement(source, tex_x, tex_y, &px, &py, &wrap)) {
    /* Outside the clip bounds: the same empty grey #sample_image_direct reports. */
    r_rgba = float4(0.0f);
    if (r_value != nullptr) {
      *r_value = 0.0f;
    }
    return true;
  }
  const float value = interpolate_bilinear_channel_fl(
      coverage.data().data(), coverage.width(), coverage.height(), px, py, wrap);
  if (r_value != nullptr) {
    *r_value = value;
  }
  r_rgba = float4(value, value, value, 1.0f);
  return true;
}

bool ChannelSourceSet::sample_image_unit(const ChannelSource &source,
                                         const float u,
                                         const float v,
                                         float *r_value,
                                         float4 &r_rgba) const
{
  if (!source.image_direct_sample || source.ibuf == nullptr || source.mtex == nullptr) {
    return false;
  }
  const ImBuf *ibuf = source.ibuf;
  if (ibuf->x <= 0 || ibuf->y <= 0) {
    return false;
  }
  /* Same pixel convention as #sample_image_direct (`u * width`), but over [0, 1] and clamped, so
   * the edge texel does not blend with the opposite side of the image. */
  const float px = math::clamp(u, 0.0f, 1.0f) * float(ibuf->x);
  const float py = math::clamp(v, 0.0f, 1.0f) * float(ibuf->y);
  if (ibuf->float_data() != nullptr) {
    r_rgba = source.alpha_weighted ?
                 interpolate_bilinear_alpha_weighted_fl(
                     ibuf->float_data(), ibuf->x, ibuf->y, px, py, false) :
                 imbuf::interpolate_bilinear_fl(ibuf, px, py);
  }
  else {
    const uchar4 col = imbuf::interpolate_bilinear_byte(ibuf, px, py);
    rgba_uchar_to_float(r_rgba, col);
  }
  if (r_value != nullptr) {
    *r_value = IMB_colormanagement_get_luminance(r_rgba);
  }
  return true;
}

bool ChannelSourceSet::sample_baked(const ChannelSource &source,
                                    const float u,
                                    const float v,
                                    float *r_value,
                                    float4 &r_rgba) const
{
  if (source.kind != ChannelSourceKind::Baked || source.ibuf == nullptr || source.ibuf->x <= 0 ||
      source.ibuf->y <= 0)
  {
    return false;
  }

  const float px = u * float(source.ibuf->x);
  const float py = v * float(source.ibuf->y);
  if (source.ibuf->float_data() != nullptr) {
    r_rgba = source.alpha_weighted ?
                 interpolate_bilinear_alpha_weighted_fl(
                     source.ibuf->float_data(), source.ibuf->x, source.ibuf->y, px, py, true) :
                 imbuf::interpolate_bilinear_wrap_fl(source.ibuf, px, py);
  }
  else if (source.ibuf->byte_data() != nullptr) {
    const uchar4 col = imbuf::interpolate_bilinear_wrap_byte(source.ibuf, px, py);
    rgba_uchar_to_float(r_rgba, col);
  }
  else {
    return false;
  }
  if (r_value != nullptr) {
    *r_value = r_rgba.x;
  }
  return true;
}

ChannelSourceSampler::ChannelSourceSampler(const SculptSession &ss,
                                            const Brush &brush,
                                            const BrushMaterialPaint &brush_paint,
                                            const PaintModeSettings &settings,
                                            const int visible_material_channels,
                                            const bool resolve_mask_source)
    : ss_(ss),
      brush_(brush),
      settings_(settings),
      brush_paint_(brush_paint),
      sources_(brush_paint, settings, visible_material_channels, resolve_mask_source)
{
  /* A Mask stroke resolves its one source channel here, once per stroke: the invert flag and the
   * precomputed coverage become members, so a texel loop never re-reads the brush. */
  if (resolve_mask_source && sources_.is_active()) {
    const std::optional<eMaterialPaintChannel> mask_channel = mask_source_channel_get(brush_paint);
    if (mask_channel && sources_.source(*mask_channel).usable) {
      mask_coverage_channel_ = *mask_channel;
      mask_invert_ = mask_source_invert_get(brush_paint);
      mask_coverage_ = mask_source_coverage_cache_get(brush_paint, sources_, settings);
    }
  }
}

bool ChannelSourceSampler::is_active() const
{
  return sources_.is_active();
}

void ChannelSourceSampler::update_area_local_mats(const Object &ob)
{
  if (!sources_.is_active()) {
    return;
  }
  /* Match the plane normal the brush's own Area frame is built from in #update_brush_local_mat:
   * a rectangle texture clip bounds the stamp in the surface-aligned #texture_plane_normal_symm
   * plane, everything else in the #Brush.sculpt_plane driven #sculpt_normal_symm. Using the wrong
   * one projected the source through a plane that did not match the cursor's rectangle, shearing
   * the stamp. */
  const float3 &plane_normal = (brush_.texture_clip_shape == BRUSH_TEXTURE_CLIP_RECTANGLE) ?
                                   ss_.cache->texture_plane_normal_symm :
                                   ss_.cache->sculpt_normal_symm;
  for (const int i : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
    const ChannelSource &source = sources_.source(i);
    if (!source.usable || !channel_source_kind_has_placement(source.kind) ||
        source.mtex->brush_map_mode != MTEX_MAP_MODE_AREA)
    {
      continue;
    }
    area_local_mats_[i] = calc_area_local_mat(ob, source.mtex->rot, plane_normal);
  }
  if (mask_coverage_ != nullptr) {
    /* Rebuild the coverage layout in the same per-dab pass, so a texel loop never builds one: the
     * layout reads the same mapping state the matrices above do, and #mask_coverage samples
     * through it as-is. */
    const ChannelSource &source = sources_.source(*mask_coverage_channel_);
    DirectSampleLayout layout = make_direct_sample_layout_sculpt(
        source, ss_, brush_, area_local_mat_for(*mask_coverage_channel_, source));
    attach_direct_sample_coverage(layout, *mask_coverage_);
    mask_coverage_layout_ = std::move(layout);
  }
}

bool ChannelSourceSampler::channel_source_failed(const eMaterialPaintChannel channel) const
{
  return sources_.channel_source_failed(channel);
}

bool ChannelSourceSampler::has_usable_source(const eMaterialPaintChannel channel) const
{
  return sources_.source(channel).usable;
}

bool ChannelSourceSampler::uses_baked_target_uv() const
{
  for (const int i : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
    const ChannelSource &source = sources_.source(i);
    if (source.usable && source.kind == ChannelSourceKind::Baked && source.baked_target_uv) {
      return true;
    }
  }
  return false;
}

const float4x4 *ChannelSourceSampler::area_local_mat_for(const int channel,
                                                         const ChannelSource &source) const
{
  if (!channel_source_kind_has_placement(source.kind) ||
      source.mtex->brush_map_mode != MTEX_MAP_MODE_AREA)
  {
    return nullptr;
  }
  return &area_local_mats_[channel];
}

float ChannelSourceSampler::scalar(const eMaterialPaintChannel channel,
                                   const float3 &position,
                                   const int thread) const
{
  const float2 range = stored_scalar_range(settings_, channel);
  const float fallback = stored_scalar_brush_value(brush_paint_, settings_, channel);

  const ChannelSource &source = sources_.source(channel);
  if (source.kind == ChannelSourceKind::Constant) {
    return stored_scalar_constant(settings_, channel, source.constant_value.x);
  }
  if (!source.usable) {
    return fallback;
  }

  float value;
  float4 rgba;
  const TexelSampleContext ctx = sculpt_texel_sample_context(ss_, position);
  sample_channel_source(sources_,
                        source,
                        ss_,
                        brush_,
                        ctx,
                        thread,
                        area_local_mat_for(channel, source),
                        &value,
                        rgba);
  /* Scalar channels use the texture's intensity (mask/factor), not its color, so unlike
   * #color() below there is no RGB to decode here. */
  return scalar_source_finish(brush_paint_, &source, channel, range, value);
}

float ChannelSourceSampler::scalar(const eMaterialPaintChannel channel,
                                   const TexelSampleContext &ctx,
                                   const int thread) const
{
  const float2 range = stored_scalar_range(settings_, channel);
  const float fallback = stored_scalar_brush_value(brush_paint_, settings_, channel);

  const ChannelSource &source = sources_.source(channel);
  if (source.kind == ChannelSourceKind::Constant) {
    return stored_scalar_constant(settings_, channel, source.constant_value.x);
  }
  if (!source.usable) {
    return fallback;
  }

  float value;
  float4 rgba;
  sample_channel_source(sources_,
                        source,
                        ss_,
                        brush_,
                        ctx,
                        thread,
                        area_local_mat_for(channel, source),
                        &value,
                        rgba);
  return scalar_source_finish(brush_paint_, &source, channel, range, value);
}

float ChannelSourceSampler::mask_coverage(const eMaterialPaintChannel channel,
                                          const TexelSampleContext &ctx,
                                          const int thread) const
{
  const ChannelSource &source = sources_.source(channel);
  if (source.kind == ChannelSourceKind::Constant) {
    /* No texture, hence no pattern: the constant's own grey is the same at every texel. Base
     * Color reads its luminance, Alpha its x - the same reduction the non-constant branches
     * below apply to a sampled texel. */
    const float raw = (channel == PAINT_MATERIAL_CHANNEL_BASE_COLOR) ?
                          BKE_paint_material_mask_luminance(float3(source.constant_value)) :
                          source.constant_value.x;
    return mask_coverage_finish(mask_invert_, raw);
  }
  if (!source.usable) {
    return 1.0f;
  }

  /* Directly sampleable sources read the precomputed coverage through the same placement the
   * per-texel path would build, so the mapping (Area / View / Stencil, Size / Offset) still
   * decides where the buffer is read. The layout itself was built once for this dab by
   * #update_area_local_mats (see #mask_coverage_layout_), so the loop over the stroke's texels
   * only samples. The texture bias rides on the sample the same way it rides on #scalar's value
   * (Area subtracts, the view-relative modes add), which is the scalar convention a coverage read
   * follows - identical to the color path's own bias handling at the default bias of zero. */
  if (mask_coverage_ != nullptr && channel == mask_coverage_channel_) {
    if (mask_coverage_layout_.coverage_pixels != nullptr) {
      float value;
      float4 rgba;
      if (sample_direct_layout(
              mask_coverage_layout_, ctx.symm_point, ctx.view_point_2d, &value, rgba))
      {
        return mask_coverage_finish(mask_invert_, value);
      }
    }
    /* Target UV placement has no layout; the coverage replaces #ChannelSourceSet::sample_baked
     * stride-for-stride. */
    if (source.kind == ChannelSourceKind::Baked && source.baked_target_uv && ctx.uv.x >= 0.0f &&
        mask_coverage_->matches(*source.ibuf))
    {
      return mask_coverage_finish(mask_invert_,
                                  mask_coverage_->sample_unit_wrap(ctx.uv.x, ctx.uv.y));
    }
  }

  /* No cache for this source - procedural texture, alpha-weighted layer bake, oversized image:
   * sample and reduce on the fly, one texel at a time. The channel's own Source Invert is NOT
   * applied here (unlike #scalar below): the Mask Source's invert is the only mirror a Mask
   * coverage read applies, and it happens once, in #mask_coverage_finish. */
  float value;
  float4 rgba;
  if (channel == PAINT_MATERIAL_CHANNEL_BASE_COLOR) {
    sample_channel_source(sources_,
                          source,
                          ss_,
                          brush_,
                          ctx,
                          thread,
                          area_local_mat_for(channel, source),
                          nullptr,
                          rgba);
    if (source.do_linear_conversion) {
      IMB_colormanagement_colorspace_to_scene_linear_v3(rgba, source.colorspace);
    }
    /* A source whose texels are not already corrected (procedural texture, alpha-weighted bake)
     * owes the "Correction Image" here, as a color before its luminance - the same order the UV
     * path (#mask_source_coverage_at_uv) and the correction cache follow. */
    if (const BrushMaterialPaintCorrectionPrepared *prepared = channel_sample_correction(source)) {
      float rgb[3] = {rgba.x, rgba.y, rgba.z};
      BKE_brush_material_paint_correction_apply_prepared_rgb(*prepared, rgb);
      rgba = float4(rgb[0], rgb[1], rgb[2], rgba.w);
    }
    value = BKE_paint_material_mask_luminance(float3(rgba.x, rgba.y, rgba.z));
  }
  else {
    sample_channel_source(sources_,
                          source,
                          ss_,
                          brush_,
                          ctx,
                          thread,
                          area_local_mat_for(channel, source),
                          &value,
                          rgba);
    value = mask_coverage_correct_raw(channel_sample_correction(source), value);
  }
  return mask_coverage_finish(mask_invert_, value);
}

bool ChannelSourceSampler::needs_linear_conversion(const eMaterialPaintChannel channel) const
{
  return sources_.source(channel).do_linear_conversion;
}

const ocio::ColorSpace *ChannelSourceSampler::colorspace(const eMaterialPaintChannel channel) const
{
  return sources_.source(channel).colorspace;
}

bool ChannelSourceSampler::correction_baked(const eMaterialPaintChannel channel) const
{
  return sources_.source(channel).correction_baked;
}

void ChannelSourceSampler::decode_linear_batch(MutableSpan<float3> colors,
                                               const ocio::ColorSpace *colorspace)
{
  if (colors.is_empty()) {
    return;
  }
  IMB_colormanagement_colorspace_to_scene_linear(
      reinterpret_cast<float *>(colors.data()), int(colors.size()), 1, 3, colorspace, false);
}

void ChannelSourceSampler::apply_correction_batch(MutableSpan<float3> colors,
                                                  const ChannelSourceSet::ChannelSource &source)
{
  const BrushMaterialPaintCorrectionPrepared *prepared = channel_sample_correction(source);
  if (prepared == nullptr) {
    return;
  }
  BKE_brush_material_paint_correction_apply_prepared_rgb_batch(*prepared, colors);
}

void ChannelSourceSampler::apply_correction_batch(MutableSpan<float3> colors,
                                                  const eMaterialPaintChannel channel) const
{
  apply_correction_batch(colors, sources_.source(channel));
}

static float3 color_channel_fallback(const eMaterialPaintChannel channel,
                                     const BrushMaterialPaint &brush_paint,
                                     const Paint &paint,
                                     const Brush &brush)
{
  const bool is_normal = channel == PAINT_MATERIAL_CHANNEL_NORMAL;
  const bool is_base_color = channel == PAINT_MATERIAL_CHANNEL_BASE_COLOR;
  /* Base Color is the one color channel with a dedicated fallback (the resolved brush/shape
   * colors); every other color channel (Emission, Specular Tint) keeps its color in the channel's
   * own value, which the tail below returns. A scalar channel reaching here would need its own
   * fallback rather than silently reusing one of those. */
  BLI_assert(is_normal || is_base_color ||
             BKE_paint_material_channel_info(channel).is_color);
  if (is_normal) {
    return float3(brush_paint.channels[channel].value);
  }
  if (is_base_color) {
    return BKE_paint_material_base_color_get(brush_paint, paint, brush, false);
  }
  return float3(brush_paint.channels[channel].value);
}

/** Shared tail of both #color overloads: turns a raw \a rgba sample into the channel's target
 * color/normal. Factored out so the \a position and #TexelSampleContext overloads only differ in
 * how they call #sculpt_apply_texture, not in how the result is interpreted.
 * \a correction is the channel's prepared "Correction Image" (null for the Normal channel, channels
 * without one, and channels whose texels already came out corrected - see
 * #channel_sample_correction); it is applied to the decoded linear color, the same state the stroke
 * paints. */
static float3 finish_color_sample(const bool is_normal,
                                  const float3 &fallback,
                                  const bool do_linear_conversion,
                                  const ocio::ColorSpace *colorspace,
                                  const float4 &rgba,
                                  const bool decode_linear,
                                  const bool flip_green,
                                  const BrushMaterialPaintCorrectionPrepared *correction)
{
  if (!is_normal) {
    /* Every color channel (Base Color, Emission, Specular Tint) decodes here; the Normal map
     * below is tangent data and must never be gamma-decoded. */
    float3 rgb;
    if (do_linear_conversion && decode_linear) {
      float4 decoded = rgba;
      IMB_colormanagement_colorspace_to_scene_linear_v3(decoded, colorspace);
      rgb = float3(decoded.x, decoded.y, decoded.z);
    }
    else {
      rgb = float3(rgba.x, rgba.y, rgba.z);
    }
    /* A deferred #decode_linear_batch is about to run on this sample: the correction must wait
     * for it too, or it would run in the stored encoding instead of scene-linear space. */
    if (correction != nullptr && (!do_linear_conversion || decode_linear)) {
      float rgb_array[3] = {rgb.x, rgb.y, rgb.z};
      BKE_brush_material_paint_correction_apply_prepared_rgb(*correction, rgb_array);
      rgb = float3(rgb_array[0], rgb_array[1], rgb_array[2]);
    }
    return rgb;
  }

  float3 decal_normal;
  /* DirectX-convention normal maps store the green channel flipped relative to OpenGL; flip it
   * back before unpacking so both conventions land in the same tangent-space basis. */
  const float rgb[3] = {rgba.x, flip_green ? 1.0f - rgba.y : rgba.y, rgba.z};
  /* A degenerate sample cannot be normalized; the channel's own tangent is the safe answer. */
  if (!BKE_paint_material_normal_from_sample(rgb, decal_normal)) {
    return fallback;
  }
  /* Still in the decal's own basis (screen right/up/backward for a View-mapped texture); the
   * caller re-expresses this relative to the destination surface (surface-attached: a neutral
   * decal stays neutral regardless of the surface's orientation to the camera), which needs the
   * surface normal this function does not have access to. */
  return decal_normal;
}

/**
 * Sample \a source at explicit 2D coordinates in the caller's own parametrization.
 *
 * The channel's own Size / Offset are applied here, so the mapping controls behave the same as
 * on the position-based path; only the coordinate SOURCE differs. The direct image path is tried
 * first for the same reason it is everywhere else, and #paint_get_tex_pixel covers procedural
 * textures and any image the direct path declines.
 */
static bool sample_channel_source_at_uv(const ChannelSourceSet &sources,
                                        const ChannelSourceSet::ChannelSource &source,
                                        const float2 &uv,
                                        const int thread,
                                        float *r_value,
                                        float4 &r_rgba,
                                        const SourceFlip &flip,
                                        const bool unit_space = false)
{
  const MTex *mtex = source.mtex;
  if (mtex == nullptr) {
    return false;
  }
  /* UV-space callers have no stroke step of their own, so the random half is not available here:
   * the shared static bits still mirror the source, while the per-dab draw is #SourceFlip{} (all
   * channels of a Curve Patch stamp already carry their own per-stamp mirror in the UV they pass
   * in -- see #CurvePatchStamp::flip). */
  float2 uv_flipped = uv;
  if (unit_space) {
    /* \a uv is a position over the whole image: mirror inside that [0, 1] frame. */
    if (flip.x) {
      uv_flipped.x = 1.0f - uv_flipped.x;
    }
    if (flip.y) {
      uv_flipped.y = 1.0f - uv_flipped.y;
    }
    /* The caller already placed the texture: \a uv is a position over the whole image. A baked
     * image is stored in the same [0, 1] frame; anything else (a procedural texture) is
     * evaluated in the brush-local [-1, 1] frame, so map the position into it. */
    if (source.kind == ChannelSourceKind::Baked) {
      return sources.sample_baked(source, uv_flipped.x, uv_flipped.y, r_value, r_rgba);
    }
    float unit_value = 0.0f;
    float *unit_value_ptr = r_value != nullptr ? r_value : &unit_value;
    if (sources.sample_image_unit(source, uv_flipped.x, uv_flipped.y, unit_value_ptr, r_rgba)) {
      return true;
    }
    paint_get_tex_pixel(mtex,
                        uv_flipped.x * 2.0f - 1.0f,
                        uv_flipped.y * 2.0f - 1.0f,
                        sources.pool(),
                        thread,
                        unit_value_ptr,
                        r_rgba);
    return true;
  }
  /* Brush-local frame: apply the placement first, then mirror the final coordinates around the
   * stamp center, matching #sample_direct_layout's order. */
  /* Preserve Aspect widens the raw coordinates before Size, in the same slot the position-based
   * path applies it (#sample_direct_layout). Resolved once with the source, never per sample. */
  const float tex_x = uv.x * source.aspect.x * mtex->size[0] + mtex->ofs[0];
  const float tex_y = uv.y * source.aspect.y * mtex->size[1] + mtex->ofs[1];
  float tex_x_flipped = tex_x;
  float tex_y_flipped = tex_y;
  material_source_flip_coords(flip, tex_x_flipped, tex_y_flipped);
  if (source.kind == ChannelSourceKind::Baked) {
    /* Placed like every other kind. Sampling the bake at the raw UV instead would make the same
     * channel jump as soon as the material stops resolving to a plain image and starts being
     * baked, since the Image path here has always applied the placement. */
    return sources.sample_baked(source, tex_x_flipped, tex_y_flipped, r_value, r_rgba);
  }
  float dummy_value = 0.0f;
  float *value_ptr = r_value != nullptr ? r_value : &dummy_value;
  if (sources.sample_image_direct(source, tex_x_flipped, tex_y_flipped, value_ptr, r_rgba)) {
    return true;
  }
  paint_get_tex_pixel(
      mtex, tex_x_flipped, tex_y_flipped, sources.pool(), thread, value_ptr, r_rgba);
  return true;
}

bool ChannelUvSampler::has_usable_source(const eMaterialPaintChannel channel) const
{
  return sources_.source(channel).usable;
}

bool ChannelUvSampler::has_texture_source(const eMaterialPaintChannel channel) const
{
  const ChannelSourceSet::ChannelSource &source = sources_.source(channel);
  return source.usable && source.kind != ChannelSourceKind::Constant;
}

float ChannelUvSampler::scalar_at_uv(const eMaterialPaintChannel channel,
                                     const float2 &uv,
                                     const int thread) const
{
  const ChannelSourceSet::ChannelSource &source = sources_.source(channel);
  if (source.kind == ChannelSourceKind::Constant) {
    return BKE_paint_material_channel_value_encode(channel, source.constant_value.x);
  }
  /* Resolved only on the paths that need it: this runs once per pixel on the flat canvas, and the
   * common sampled path uses neither the fallback nor the unclamped brush value. */
  const float fallback = stored_scalar_brush_value(brush_paint_, settings_, channel);
  if (!source.usable) {
    return fallback;
  }
  float value = fallback;
  float4 rgba;
  if (!sample_channel_source_at_uv(sources_,
                                   source,
                                   uv,
                                   thread,
                                   &value,
                                   rgba,
                                   material_source_flip(brush_, nullptr),
                                   unit_uv_space_))
  {
    return fallback;
  }
  const float2 range = stored_scalar_range(settings_, channel);
  return scalar_source_finish(brush_paint_, &source, channel, range, value);
}

float ChannelUvSampler::scalar_coverage_at_uv(const eMaterialPaintChannel channel,
                                              const float2 &uv,
                                              const int thread) const
{
  const ChannelSourceSet::ChannelSource &source = sources_.source(channel);
  if (source.kind == ChannelSourceKind::Constant) {
    return math::clamp(source.constant_value.x, 0.0f, 1.0f);
  }
  if (!source.usable) {
    return 1.0f;
  }
  float value;
  float4 rgba;
  if (!sample_channel_source_at_uv(sources_,
                                   source,
                                   uv,
                                   thread,
                                   &value,
                                   rgba,
                                   material_source_flip(brush_, nullptr),
                                   unit_uv_space_))
  {
    return 1.0f;
  }
  /* No Source Invert here (see the declaration): the Mask Source's invert applies once, where
   * this raw scalar becomes coverage. The clamp and the "Correction Image" are the module's one
   * raw-coverage rule. */
  return mask_coverage_correct_raw(channel_sample_correction(source), value);
}

float ChannelUvSampler::alpha_at_uv(const eMaterialPaintChannel channel,
                                    const float2 &uv,
                                    const int thread) const
{
  const ChannelSourceSet::ChannelSource &source = sources_.source(channel);
  if (source.kind == ChannelSourceKind::Constant) {
    return source.constant_value.w;
  }
  if (!source.usable) {
    return 1.0f;
  }
  float4 rgba;
  if (!sample_channel_source_at_uv(sources_,
                                   source,
                                   uv,
                                   thread,
                                   nullptr,
                                   rgba,
                                   material_source_flip(brush_, nullptr),
                                   unit_uv_space_))
  {
    return 1.0f;
  }
  return rgba.w;
}

bool ChannelUvSampler::needs_linear_conversion(const eMaterialPaintChannel channel) const
{
  const ChannelSourceSet::ChannelSource &source = sources_.source(channel);
  /* A constant is returned by #color_at_uv as is, never decoded. */
  return source.kind != ChannelSourceKind::Constant && source.do_linear_conversion;
}

const ocio::ColorSpace *ChannelUvSampler::colorspace(const eMaterialPaintChannel channel) const
{
  return sources_.source(channel).colorspace;
}

bool ChannelUvSampler::correction_baked(const eMaterialPaintChannel channel) const
{
  return sources_.source(channel).correction_baked;
}

void ChannelUvSampler::apply_correction_batch(MutableSpan<float3> colors,
                                              const eMaterialPaintChannel channel) const
{
  ChannelSourceSampler::apply_correction_batch(colors, sources_.source(channel));
}

const BrushMaterialPaintCorrectionPrepared *ChannelUvSampler::channel_correction(
    const eMaterialPaintChannel channel) const
{
  const ChannelSourceSet::ChannelSource &source = sources_.source(channel);
  return source.has_correction ? &source.prepared_correction : nullptr;
}

float3 ChannelUvSampler::color_at_uv(const eMaterialPaintChannel channel,
                                     const float2 &uv,
                                     const int thread,
                                     const bool decode_linear) const
{
  const bool is_normal = channel == PAINT_MATERIAL_CHANNEL_NORMAL;

  const ChannelSourceSet::ChannelSource &source = sources_.source(channel);
  if (source.kind == ChannelSourceKind::Constant) {
    return float3(source.constant_value);
  }
  const float3 fallback = color_channel_fallback(channel, brush_paint_, paint_, brush_);
  if (!source.usable) {
    return fallback;
  }
  float4 rgba;
  if (!sample_channel_source_at_uv(sources_,
                                   source,
                                   uv,
                                   thread,
                                   nullptr,
                                   rgba,
                                   material_source_flip(brush_, nullptr),
                                   unit_uv_space_))
  {
    return fallback;
  }
  return finish_color_sample(is_normal,
                             fallback,
                             source.do_linear_conversion,
                             source.colorspace,
                             rgba,
                             decode_linear,
                             source.flip_green_channel,
                             channel_sample_correction(source));
}

const Paint &ChannelSourceSampler::paint() const
{
  return *ss_.cache->paint;
}

/** The UV view of this sampler; every `*_at_uv` method is exactly this object's counterpart. */
static ChannelUvSampler uv_view(const ChannelSourceSet &sources,
                                const BrushMaterialPaint &brush_paint,
                                const PaintModeSettings &settings,
                                const Paint &paint,
                                const Brush &brush)
{
  return ChannelUvSampler(sources, brush_paint, settings, paint, brush);
}

float ChannelSourceSampler::scalar_at_uv(const eMaterialPaintChannel channel,
                                         const float2 &uv,
                                         const int thread) const
{
  return uv_view(sources_, brush_paint_, settings_, this->paint(), brush_)
      .scalar_at_uv(channel, uv, thread);
}

float3 ChannelSourceSampler::color_at_uv(const eMaterialPaintChannel channel,
                                         const float2 &uv,
                                         const int thread,
                                         const bool decode_linear) const
{
  return uv_view(sources_, brush_paint_, settings_, this->paint(), brush_)
      .color_at_uv(channel, uv, thread, decode_linear);
}

float3 ChannelSourceSampler::color(const eMaterialPaintChannel channel,
                                   const float3 &position,
                                   const int thread,
                                   const bool decode_linear) const
{
  const bool is_normal = channel == PAINT_MATERIAL_CHANNEL_NORMAL;
  const float3 fallback = color_channel_fallback(channel, brush_paint_, this->paint(), brush_);

  const ChannelSource &source = sources_.source(channel);
  if (source.kind == ChannelSourceKind::Constant) {
    return float3(source.constant_value);
  }
  if (!source.usable) {
    return fallback;
  }

  float4 rgba;
  const TexelSampleContext ctx = sculpt_texel_sample_context(ss_, position);
  sample_channel_source(sources_,
                        source,
                        ss_,
                        brush_,
                        ctx,
                        thread,
                        area_local_mat_for(channel, source),
                        nullptr,
                        rgba);
  return finish_color_sample(is_normal,
                             fallback,
                             source.do_linear_conversion,
                             source.colorspace,
                             rgba,
                             decode_linear,
                             source.flip_green_channel,
                             channel_sample_correction(source));
}

float3 ChannelSourceSampler::color(const eMaterialPaintChannel channel,
                                   const TexelSampleContext &ctx,
                                   const int thread,
                                   const bool decode_linear) const
{
  const bool is_normal = channel == PAINT_MATERIAL_CHANNEL_NORMAL;
  const float3 fallback = color_channel_fallback(channel, brush_paint_, this->paint(), brush_);

  const ChannelSource &source = sources_.source(channel);
  if (source.kind == ChannelSourceKind::Constant) {
    return float3(source.constant_value);
  }
  if (!source.usable) {
    return fallback;
  }

  float4 rgba;
  sample_channel_source(sources_,
                        source,
                        ss_,
                        brush_,
                        ctx,
                        thread,
                        area_local_mat_for(channel, source),
                        nullptr,
                        rgba);
  return finish_color_sample(is_normal,
                             fallback,
                             source.do_linear_conversion,
                             source.colorspace,
                             rgba,
                             decode_linear,
                             source.flip_green_channel,
                             channel_sample_correction(source));
}

/**
 * Describe once per stroke how a textured channel will be sampled. The line that matters is
 * `layout`: 0 means the direct path is not available and every texel goes through the much slower
 * texture engine (#sculpt_apply_texture). Only compiled in for the opt-in stdout timing.
 */
#ifdef DEBUG_PAINT_DAB_TIMING
static void dab_timer_log_source(const eMaterialPaintChannel channel,
                                 const ChannelSourceSet::ChannelSource &source,
                                 const DirectSampleLayout &layout)
{
  if (!paint_dab_timer_first_report(&source, int(channel))) {
    return;
  }
  printf(
      "[pbr-dab-timing] source: channel=%d kind=%d map_mode=%d layout=%d(0=Disabled) pixels=%s "
      "%dx%d wrap=%d clip=%d rotate=%d alpha_weighted=%d linear_conversion=%d usable=%d\n",
      int(channel),
      int(source.kind),
      int(source.effective_mtex.brush_map_mode),
      int(layout.kind),
      layout.float_pixels != nullptr ? "float" : (layout.byte_pixels != nullptr ? "byte" : "none"),
      layout.ibuf_x,
      layout.ibuf_y,
      int(layout.wrap),
      int(layout.clip),
      int(layout.rotate),
      int(layout.alpha_weighted),
      int(source.do_linear_conversion),
      int(source.usable));
  fflush(stdout);
}
#else
static void dab_timer_log_source(const eMaterialPaintChannel /*channel*/,
                                 const ChannelSourceSet::ChannelSource & /*source*/,
                                 const DirectSampleLayout & /*layout*/)
{
}
#endif

/**
 * The timing bucket for the texture loop of a source, so the cost of Area Plane and Stencil
 * mappings can be read off separately. Only used by the opt-in stdout timing.
 */
static ePaintDabTimerStage dab_timer_source_stage(const ChannelSourceKind kind, const MTex &mtex)
{
  if (kind == ChannelSourceKind::Baked) {
    return PAINT_DAB_TIMER_SOURCE_OTHER;
  }
  switch (mtex.brush_map_mode) {
    case MTEX_MAP_MODE_AREA:
      return PAINT_DAB_TIMER_SOURCE_AREA;
    case MTEX_MAP_MODE_STENCIL:
      return PAINT_DAB_TIMER_SOURCE_STENCIL;
    default:
      return PAINT_DAB_TIMER_SOURCE_OTHER;
  }
}

void ChannelSourceSampler::gather_colors(const eMaterialPaintChannel channel,
                                         const Span<TexelSampleContext> contexts,
                                         const Span<float> factors,
                                         const int thread,
                                         const bool decode_linear,
                                         MutableSpan<float3> r_colors) const
{
  BLI_assert(contexts.size() == factors.size());
  BLI_assert(r_colors.size() == contexts.size());
  PRF_scope_with_name("pbr_paint.source_sampling", ProfileCategory::Editor);
  const PaintDabTimer sample_timer(PAINT_DAB_TIMER_SOURCE_SAMPLING, contexts.size());

  const bool is_normal = channel == PAINT_MATERIAL_CHANNEL_NORMAL;
  const float3 fallback = color_channel_fallback(channel, brush_paint_, this->paint(), brush_);
  const ChannelSource &source = sources_.source(channel);
  if (source.kind == ChannelSourceKind::Constant) {
    for (const int i : contexts.index_range()) {
      r_colors[i] = factors[i] == 0.0f ? float3(0.0f) : float3(source.constant_value);
    }
    return;
  }
  if (!source.usable) {
    for (const int i : contexts.index_range()) {
      r_colors[i] = factors[i] == 0.0f ? float3(0.0f) : fallback;
    }
    return;
  }

  const float4x4 *area_local_mat = area_local_mat_for(channel, source);
  const DirectSampleLayout layout = make_direct_sample_layout_sculpt(
      source, ss_, brush_, area_local_mat);
  dab_timer_log_source(channel, source, layout);
  const PaintDabTimer texture_timer(dab_timer_source_stage(source.kind, source.effective_mtex),
                                    contexts.size());

  prefetch_direct_prime(layout, contexts, factors);
  for (const int i : contexts.index_range()) {
    prefetch_direct_ahead(layout, contexts, factors, i);
    if (factors[i] == 0.0f) {
      r_colors[i] = float3(0.0f);
      continue;
    }
    float4 rgba;
    sample_channel_source_with_layout(layout,
                                      sources_,
                                      source,
                                      ss_,
                                      brush_,
                                      contexts[i],
                                      thread,
                                      area_local_mat,
                                      nullptr,
                                      rgba);
    r_colors[i] = finish_color_sample(is_normal,
                                      fallback,
                                      source.do_linear_conversion,
                                      source.colorspace,
                                      rgba,
                                      decode_linear,
                                      source.flip_green_channel,
                                      channel_sample_correction(source));
  }
}

void ChannelSourceSampler::gather_scalars(const eMaterialPaintChannel channel,
                                          const Span<TexelSampleContext> contexts,
                                          const Span<float> factors,
                                          const int thread,
                                          MutableSpan<float> r_values) const
{
  BLI_assert(contexts.size() == factors.size());
  BLI_assert(r_values.size() == contexts.size());
  PRF_scope_with_name("pbr_paint.source_sampling", ProfileCategory::Editor);
  const PaintDabTimer sample_timer(PAINT_DAB_TIMER_SOURCE_SAMPLING, contexts.size());

  const float2 range = stored_scalar_range(settings_, channel);
  const float fallback = stored_scalar_brush_value(brush_paint_, settings_, channel);
  const ChannelSource &source = sources_.source(channel);
  if (source.kind == ChannelSourceKind::Constant) {
    const float constant = stored_scalar_constant(settings_, channel, source.constant_value.x);
    for (const int i : contexts.index_range()) {
      r_values[i] = factors[i] == 0.0f ? 0.0f : constant;
    }
    return;
  }
  if (!source.usable) {
    for (const int i : contexts.index_range()) {
      r_values[i] = factors[i] == 0.0f ? 0.0f : fallback;
    }
    return;
  }

  const float4x4 *area_local_mat = area_local_mat_for(channel, source);
  const DirectSampleLayout layout = make_direct_sample_layout_sculpt(
      source, ss_, brush_, area_local_mat);
  dab_timer_log_source(channel, source, layout);
  const PaintDabTimer texture_timer(dab_timer_source_stage(source.kind, source.effective_mtex),
                                    contexts.size());

  prefetch_direct_prime(layout, contexts, factors);
  for (const int i : contexts.index_range()) {
    prefetch_direct_ahead(layout, contexts, factors, i);
    if (factors[i] == 0.0f) {
      r_values[i] = 0.0f;
      continue;
    }
    float value;
    float4 rgba;
    sample_channel_source_with_layout(layout,
                                      sources_,
                                      source,
                                      ss_,
                                      brush_,
                                      contexts[i],
                                      thread,
                                      area_local_mat,
                                      &value,
                                      rgba);
    r_values[i] = scalar_source_finish(brush_paint_, &source, channel, range, value);
  }
}

bool ChannelSourceSampler::gather_source_coverage(const Span<TexelSampleContext> contexts,
                                                  const Span<float> factors,
                                                  const int thread,
                                                  MutableSpan<float> r_coverage) const
{
  BLI_assert(contexts.size() == factors.size());
  BLI_assert(r_coverage.size() == contexts.size());
  PRF_scope_with_name("pbr_paint.source_sampling", ProfileCategory::Editor);
  const PaintDabTimer sample_timer(PAINT_DAB_TIMER_SOURCE_SAMPLING, contexts.size());

  if (brush_paint_.source_mode != BRUSH_MATERIAL_PAINT_SOURCE_MATERIAL ||
      brush_paint_.material_source_kind != BRUSH_MATERIAL_PAINT_MATERIAL_SOURCE_LAYER)
  {
    return false;
  }
  /* The content alpha belongs to the layer, so every channel map carries the same one; the first
   * usable baked map stands for all of them. */
  const ChannelSource *source = nullptr;
  int channel = 0;
  for (const int i : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
    const ChannelSource &candidate = sources_.source(i);
    if (candidate.usable && candidate.kind == ChannelSourceKind::Baked) {
      source = &candidate;
      channel = i;
      break;
    }
  }
  if (source == nullptr) {
    return false;
  }

  const float4x4 *area_local_mat = area_local_mat_for(channel, *source);
  const DirectSampleLayout layout = make_direct_sample_layout_sculpt(
      *source, ss_, brush_, area_local_mat);
  for (const int i : contexts.index_range()) {
    if (factors[i] == 0.0f) {
      r_coverage[i] = 0.0f;
      continue;
    }
    float4 rgba;
    sample_channel_source_with_layout(
        layout, sources_, *source, ss_, brush_, contexts[i], thread, area_local_mat, nullptr, rgba);
    r_coverage[i] = math::clamp(rgba.w, 0.0f, 1.0f);
  }
  return true;
}

/** Shared body: the screen basis is derived from \a win_size; a non-positive size means "no
 * view", so the \a view_right fallback is used. */
static void build_normal_write_basis_impl(const float3 &tri_tangent,
                                          const float tri_bitangent_sign,
                                          const Span<float3> tri_positions,
                                          const float3 &view_right,
                                          const int2 &win_size,
                                          const float4x4 &projection_mat,
                                          float3 &r_t_screen,
                                          float3 &r_b_screen,
                                          float3 &r_n_m,
                                          float3 &r_t_m,
                                          float3 &r_b_m)
{
  BLI_assert(tri_positions.size() == 3);
  const float3 edge1 = tri_positions[1] - tri_positions[0];
  const float3 edge2 = tri_positions[2] - tri_positions[0];
  r_n_m = math::normalize(math::cross(edge1, edge2));

  /* Screen right/up carried onto the surface, obtained from how the primitive's own screen
   * projection relates to its object-space edges. */
  bool screen_basis_ready = false;
  if (win_size.x > 0 && win_size.y > 0) {
    /* The same object-space projection #ED_view3d_project_float_v2_m4 applies, but from a saved
     * region size instead of a live #ARegion. */
    const auto project = [&](const float3 &co) -> float2 {
      float vec4[4] = {co.x, co.y, co.z, 1.0f};
      mul_m4_v4(projection_mat.ptr(), vec4);
      if (vec4[3] > FLT_EPSILON) {
        const float hx = float(win_size.x) / 2.0f;
        const float hy = float(win_size.y) / 2.0f;
        return float2(hx + hx * vec4[0] / vec4[3], hy + hy * vec4[1] / vec4[3]);
      }
      return float2(0.0f);
    };
    const float2 screen0 = project(tri_positions[0]);
    const float2 screen1 = project(tri_positions[1]);
    const float2 screen2 = project(tri_positions[2]);
    const float2 sx = screen1 - screen0;
    const float2 sy = screen2 - screen0;
    const float det = sx.x * sy.y - sx.y * sy.x;
    if (math::abs(det) > 1e-8f) {
      const float3 dp_dx = (edge1 * sy.y - edge2 * sx.y) / det;
      r_t_screen = dp_dx - r_n_m * math::dot(dp_dx, r_n_m);
      r_b_screen = math::cross(r_n_m, r_t_screen);
      const float t_screen_len = math::length(r_t_screen);
      const float b_screen_len = math::length(r_b_screen);
      if (t_screen_len > 1e-6f) {
        r_t_screen /= t_screen_len;
      }
      if (b_screen_len > 1e-6f) {
        r_b_screen /= b_screen_len;
      }
      screen_basis_ready = true;
    }
  }
  if (!screen_basis_ready) {
    /* Edge-on, or no view to project into: the view's own right vector flattened onto the
     * surface is the closest thing to "screen right" still available. A caller with no view at
     * all leaves `view_right` zero, so the flattening can come back empty -- any in-plane axis
     * then keeps the basis finite rather than filling the map with NaNs. */
    const float3 flat_right = view_right - r_n_m * math::dot(view_right, r_n_m);
    const float flat_right_len = math::length(flat_right);
    if (flat_right_len > 1e-6f) {
      r_t_screen = flat_right / flat_right_len;
    }
    else {
      float fallback[3];
      ortho_v3_v3(fallback, r_n_m);
      r_t_screen = math::normalize(float3(fallback));
    }
    r_b_screen = math::cross(r_n_m, r_t_screen);
  }

  r_t_m = tri_tangent - r_n_m * math::dot(tri_tangent, r_n_m);
  const float t_len = math::length(r_t_m);
  if (t_len > 1e-6f) {
    r_t_m /= t_len;
  }
  else {
    /* A tangent parallel to the normal carries no direction; any in-plane axis keeps the basis
     * finite, and a UV-less primitive has no authored orientation to preserve anyway. */
    float fallback[3];
    ortho_v3_v3(fallback, r_n_m);
    r_t_m = math::normalize(float3(fallback));
  }
  r_b_m = math::cross(r_n_m, r_t_m) * tri_bitangent_sign;
}

void build_normal_write_basis(const float3 &tri_tangent,
                              const float tri_bitangent_sign,
                              const Span<float3> tri_positions,
                              const float3 &view_right,
                              const ARegion *region,
                              const float4x4 &projection_mat,
                              float3 &r_t_screen,
                              float3 &r_b_screen,
                              float3 &r_n_m,
                              float3 &r_t_m,
                              float3 &r_b_m)
{
  const int2 win_size = region != nullptr ? int2(region->winx, region->winy) : int2(0);
  build_normal_write_basis_impl(tri_tangent,
                                tri_bitangent_sign,
                                tri_positions,
                                view_right,
                                win_size,
                                projection_mat,
                                r_t_screen,
                                r_b_screen,
                                r_n_m,
                                r_t_m,
                                r_b_m);
}

void build_normal_write_basis(const float3 &tri_tangent,
                              const float tri_bitangent_sign,
                              const Span<float3> tri_positions,
                              const float3 &view_right,
                              const int2 &win_size,
                              const float4x4 &projection_mat,
                              float3 &r_t_screen,
                              float3 &r_b_screen,
                              float3 &r_n_m,
                              float3 &r_t_m,
                              float3 &r_b_m)
{
  build_normal_write_basis_impl(tri_tangent,
                                tri_bitangent_sign,
                                tri_positions,
                                view_right,
                                win_size,
                                projection_mat,
                                r_t_screen,
                                r_b_screen,
                                r_n_m,
                                r_t_m,
                                r_b_m);
}

static float3 remap_decal_normal_to_packed_tangent(const float3 &n_d,
                                                   const float3 &t_screen,
                                                   const float3 &b_screen,
                                                   const float3 &n_m,
                                                   const float3 &t_m,
                                                   const float3 &b_m)
{
  const float3 n_t = remap_decal_normal_to_tangent(
      n_d, t_screen, b_screen, n_m, t_m, b_m);
  float packed[3];
  BKE_pbr_normal_pack(n_t, false, packed);
  return float3(packed[0], packed[1], packed[2]);
}

float3 ChannelSourceSampler::tangent_normal_packed(const eMaterialPaintChannel channel,
                                                   const TexelSampleContext &ctx,
                                                   const int thread,
                                                   const float3 &t_decal,
                                                   const float3 &b_decal,
                                                   const float3 &n_m,
                                                   const float3 &t_m,
                                                   const float3 &b_m) const
{
  BLI_assert(channel == PAINT_MATERIAL_CHANNEL_NORMAL);
  /* #color already returns the UNPACKED decal normal for this channel -- DirectX green flip and
   * the no-source fallback included -- so only the basis change is left to do here. */
  return remap_decal_normal_to_packed_tangent(
      this->color(channel, ctx, thread), t_decal, b_decal, n_m, t_m, b_m);
}

float3 ChannelUvSampler::tangent_normal_packed_at_uv(const eMaterialPaintChannel channel,
                                                     const float2 &uv,
                                                     const int thread,
                                                     const float3 &t_decal,
                                                     const float3 &b_decal,
                                                     const float3 &n_m,
                                                     const float3 &t_m,
                                                     const float3 &b_m) const
{
  BLI_assert(channel == PAINT_MATERIAL_CHANNEL_NORMAL);
  return remap_decal_normal_to_packed_tangent(
      this->color_at_uv(channel, uv, thread), t_decal, b_decal, n_m, t_m, b_m);
}

float3 ChannelSourceSampler::tangent_normal_packed_at_uv(const eMaterialPaintChannel channel,
                                                         const float2 &uv,
                                                         const int thread,
                                                         const float3 &t_decal,
                                                         const float3 &b_decal,
                                                         const float3 &n_m,
                                                         const float3 &t_m,
                                                         const float3 &b_m) const
{
  return uv_view(sources_, brush_paint_, settings_, this->paint(), brush_)
      .tangent_normal_packed_at_uv(channel, uv, thread, t_decal, b_decal, n_m, t_m, b_m);
}

void ChannelSourceSampler::gather_tangent_normals_packed(const eMaterialPaintChannel channel,
                                                         const Span<TexelSampleContext> contexts,
                                                         const Span<float> factors,
                                                         const int thread,
                                                         const float3 &t_screen,
                                                         const float3 &b_screen,
                                                         const float3 &n_m,
                                                         const float3 &t_m,
                                                         const float3 &b_m,
                                                         MutableSpan<float3> r_packed) const
{
  BLI_assert(channel == PAINT_MATERIAL_CHANNEL_NORMAL);
  BLI_assert(contexts.size() == factors.size());
  BLI_assert(r_packed.size() == contexts.size());
  PRF_scope_with_name("pbr_paint.source_sampling_normal", ProfileCategory::Editor);
  const PaintDabTimer sample_timer(PAINT_DAB_TIMER_SOURCE_SAMPLING, contexts.size());

  const float3 fallback = color_channel_fallback(channel, brush_paint_, this->paint(), brush_);
  const ChannelSource &source = sources_.source(channel);

  /* The sampled Normal is expressed in the decal's own tangent basis, which is the screen basis
   * only for screen-mapped sources. Under Area Plane mapping the source lies in the flat plane
   * #area_local_mat defines, so the decal's X/Y must be that frame's in-plane axes -- otherwise the
   * remapped normal turns with the camera relative to the surface. The rows of the object->area
   * matrix are the object-space gradients of the area-x/y coordinates; normalized, they are those
   * axes. Falls back to the screen basis when the source is not Area-mapped. */
  const float4x4 *area_local_mat = area_local_mat_for(channel, source);
  float3 t_decal = t_screen;
  float3 b_decal = b_screen;
  if (area_local_mat != nullptr) {
    t_decal = math::normalize(float3((*area_local_mat)[0][0],
                                     (*area_local_mat)[1][0],
                                     (*area_local_mat)[2][0]));
    b_decal = math::normalize(float3((*area_local_mat)[0][1],
                                     (*area_local_mat)[1][1],
                                     (*area_local_mat)[2][1]));
  }

  if (!source.usable) {
    for (const int i : contexts.index_range()) {
      if (factors[i] == 0.0f) {
        r_packed[i] = float3(0.0f);
        continue;
      }
      r_packed[i] = remap_decal_normal_to_packed_tangent(
          fallback, t_decal, b_decal, n_m, t_m, b_m);
    }
    return;
  }

  const DirectSampleLayout layout = make_direct_sample_layout_sculpt(
      source, ss_, brush_, area_local_mat);
  dab_timer_log_source(channel, source, layout);
  const PaintDabTimer texture_timer(dab_timer_source_stage(source.kind, source.effective_mtex),
                                    contexts.size());

  prefetch_direct_prime(layout, contexts, factors);
  for (const int i : contexts.index_range()) {
    prefetch_direct_ahead(layout, contexts, factors, i);
    if (factors[i] == 0.0f) {
      r_packed[i] = float3(0.0f);
      continue;
    }
    float4 rgba;
    sample_channel_source_with_layout(layout,
                                      sources_,
                                      source,
                                      ss_,
                                      brush_,
                                      contexts[i],
                                      thread,
                                      area_local_mat,
                                      nullptr,
                                      rgba);
    const float3 n_d = finish_color_sample(true,
                                           fallback,
                                           source.do_linear_conversion,
                                           source.colorspace,
                                           rgba,
                                           true,
                                           source.flip_green_channel,
                                           nullptr);
    r_packed[i] = remap_decal_normal_to_packed_tangent(
        n_d, t_decal, b_decal, n_m, t_m, b_m);
  }
}

}  // namespace blender::ed::sculpt_paint::material

namespace blender::ed::sculpt_paint::shape {

namespace {

/** #material::IdentityHasher extended with the shape mapping, whose placement is part of what a
 * Mask Source resolves to (see #mask_source_key). */
struct ShapeMaskHasher : public material::IdentityHasher {
  using material::IdentityHasher::mix;

  void mix(const ShapeMaskMapping &mapping)
  {
    this->mix(mapping.scale.x);
    this->mix(mapping.scale.y);
    this->mix(mapping.angle);
    this->mix(mapping.rotation_random);
    this->mix(mapping.scale_random);
    this->mix(mapping.aspect.x);
    this->mix(mapping.aspect.y);
    this->mix(mapping.seed);
  }
};

/**
 * Image Transform Settings. A Mask Source is placed in the shape's own frame, so only the size,
 * angle and their random terms are meaningful; Mapping mode is hidden for Shape tools. The
 * Preserve Aspect term (#ShapeMaskMapping.aspect) is filled in by the caller, which knows the
 * resolved source's image.
 */
ShapeMaskMapping mask_mapping_get(const BrushMaterialPaint &brush_paint, const Brush &brush)
{
  const MTex &shared = brush_paint.shared_source_mapping;
  ShapeMaskMapping mapping;
  mapping.scale = math::max(float2(shared.size[0], shared.size[1]), float2(1e-3f));
  mapping.angle = shared.rot;
  mapping.rotation_random = (shared.brush_angle_mode & MTEX_ANGLE_RANDOM) ? shared.random_angle :
                                                                           0.0f;
  mapping.scale_random = brush.size_random;
  /* Stable base for the per-shape sequence: the same brush always produces the same layout, so a
   * preview and its commit agree. It also ties a cached source to its brush (see
   * #mask_source_key). */
  mapping.seed = (uint32_t(reinterpret_cast<uintptr_t>(&brush) >> 4) ^ 0x9e3779b9u) | 1u;
  return mapping;
}

uint64_t mask_source_signature(const material::ChannelSourceSet &sources,
                               const BrushMaterialPaint &brush_paint,
                               const ShapeMaskMapping &mapping)
{
  const std::optional<eMaterialPaintChannel> channel = material::mask_source_channel_get(
      brush_paint);
  if (!channel) {
    return 1;
  }
  const material::ChannelSourceSet::ChannelSource &source = sources.source(*channel);
  ShapeMaskHasher hasher;
  /* The channel decides the coverage rule (alpha versus luminance) even over the same image, and
   * the Mask Source's invert mirrors the coverage for every channel it selects. */
  hasher.mix(int(*channel));
  hasher.mix(material::mask_source_invert_get(brush_paint));
  /* Corrections change the sampled value without touching the image, so their parameters are part
   * of the source's identity for anyone caching the sampled result. Asked through the same gate
   * the stroke uses, so a correction left in the brush while the source is a Material/Layer bake
   * cannot invalidate this signature. */
  if (const BrushMaterialPaintCorrection *correction =
          BKE_brush_material_paint_correction_for_channel(brush_paint, *channel))
  {
    hasher.mix(BKE_brush_material_paint_correction_hash(*correction));
  }
  hasher.mix(int(source.kind));
  hasher.mix(source.usable);
  hasher.mix(source.image);
  hasher.mix(source.ibuf);
  for (const int i : IndexRange(4)) {
    hasher.mix(source.constant_value[i]);
  }
  /* Size / Angle / Random decide the sampled UV, so a live preview must rebuild when they change
   * even though the source image stayed the same. */
  hasher.mix(mapping);
  return hasher.get();
}

}  // namespace

uint64_t mask_source_key(const BrushMaterialPaint &brush_paint,
                         const Brush &brush,
                         const PaintModeSettings &mode_settings,
                         const Paint &paint)
{
  const std::optional<eMaterialPaintChannel> channel = material::mask_source_channel_get(
      brush_paint);
  if (!channel || brush_paint.source_mode == BRUSH_MATERIAL_PAINT_SOURCE_MATERIAL) {
    return 0;
  }
  const BrushMaterialPaintChannel &source = brush_paint.channels[*channel];
  ShapeMaskHasher hasher;
  hasher.mix(int(*channel));
  hasher.mix(brush_paint.source_mode);
  hasher.mix(source.source_mtex.tex);
  hasher.mix(source.source_mtex.tex ? source.source_mtex.tex->ima : nullptr);
  /* The Mask Source's own invert, not the channel's: the shape coverage mirrors through
   * #mask_source_invert_get for every channel the Mask selects. */
  hasher.mix(material::mask_source_invert_get(brush_paint));
  /* Corrections change the sampled value without touching the image; hash their parameters so a
   * cached source reopens when they change (same reasoning as the invert above). Goes through
   * the same gate as #mask_source_signature, or a correction that never applies would keep
   * dropping this cache. */
  if (const BrushMaterialPaintCorrection *correction =
          BKE_brush_material_paint_correction_for_channel(brush_paint, *channel))
  {
    hasher.mix(BKE_brush_material_paint_correction_hash(*correction));
  }
  hasher.mix(mode_settings.layer_target_mode);
  hasher.mix(paint.visible_material_channels);
  /* Size / Angle / Random are baked into the resolved source's mapping, so a cached source must be
   * reopened when they change or the live preview would keep the old placement. The mapping's seed
   * carries the brush identity: another brush with identical settings must not reuse a source
   * that points at the first one. Preserve Aspect changes the sampled UV without moving Size or
   * Angle, and its resolved term is only known once the source exists, so the shared flag that
   * decides it is mixed here. */
  hasher.mix(brush_paint.shared_source_mapping.mapping_flags);
  hasher.mix(mask_mapping_get(brush_paint, brush));
  return hasher.get();
}

ShapeMaskSource::ShapeMaskSource(const BrushMaterialPaint &brush_paint,
                                 const PaintModeSettings &settings,
                                 const Paint &paint,
                                 const Brush &brush,
                                 const int visible_material_channels)
    : sources(brush_paint, settings, visible_material_channels, true),
      brush_paint(&brush_paint),
      sampler(sources, brush_paint, settings, paint, brush)
{
  /* The shape places the texture itself (#shape_mask_source_uv_matrix), so the sampler must read
   * its UV as a position over the whole image; the brush-local frame would only reach one
   * quarter of it and apply Size a second time. */
  sampler.set_unit_uv_space(true);
  mapping = mask_mapping_get(brush_paint, brush);
  /* Preserve Aspect follows the resolved source: only the selected channel's buffer knows the
   * image ratio the placement has to keep. The source resolved that ratio once when the set was
   * built; part of the mapping, so the identity hash below re-resolves a cached source when the
   * toggle or the image changes. */
  if (const std::optional<eMaterialPaintChannel> channel = material::mask_source_channel_get(
          brush_paint);
      channel && sampler.has_texture_source(*channel))
  {
    mapping.aspect = sources.source(*channel).aspect;
  }
  signature = mask_source_signature(sources, brush_paint, mapping);
}

}  // namespace blender::ed::sculpt_paint::shape
