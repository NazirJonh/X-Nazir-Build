/* SPDX-FileCopyrightText: 2009 by Nicholas Bishop. All rights reserved.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup edsculpt
 */
#include "paint_cursor.hh"

#include "BLI_vector.hh"
#include <algorithm>

#include "MEM_guardedalloc.h"

#include "BLI_listbase.h"
#include "BLI_math_axis_angle.hh"
#include "BLI_math_color.h"
#include "BLI_math_vector.h"
#include "BLI_math_rotation.h"
#include "BLI_math_vector.hh"
#include "BLI_offset_indices.hh"
#include "BLI_rect.h"
#include "BLI_task.h"
#include "BLI_time.h"
#include "BLI_timer.h"
#include "BLI_utildefines.h"

#include "DNA_brush_enums.h"
#include "DNA_brush_types.h"
#include "DNA_curve_types.h"
#include "DNA_curves_types.h"
#include "DNA_layer_types.h"
#include "DNA_mesh_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"
#include "DNA_screen_types.h"
#include "DNA_space_types.h"
#include "DNA_texture_types.h"
#include "DNA_userdef_types.h"
#include "DNA_view3d_types.h"
#include "DNA_workspace_types.h"

#include "BKE_brush.hh"
#include "BKE_brush_mask_correction.hh"
#include "BKE_brush_material_correction.hh"
#include "BKE_colortools.hh"
#include "BKE_context.hh"
#include "BKE_curve.hh"
#include "BKE_curve_legacy_convert.hh"
#include "BKE_curves.hh"
#include "BKE_image.hh"
#include "BKE_layer.hh"
#include "BKE_lib_id.hh"
#include "BKE_node_runtime.hh"
#include "BKE_object_types.hh"
#include "BKE_paint.hh"
#include "BKE_paint_types.hh"
#include "BKE_screen.hh"

#include "NOD_texture.h"

#include "WM_api.hh"
#include "WM_toolsystem.hh"
#include "wm_cursors.hh"

#include "IMB_colormanagement.hh"
#include "IMB_imbuf.hh"
#include "IMB_imbuf_types.hh"
#include "IMB_interp.hh"

#include "BLT_translation.hh"

#include "ED_image.hh"
#include "ED_image_paint_symmetry.hh"
#include "ED_brush_layer_source.hh"
#include "ED_material_bake.hh"
#include "ED_paint.hh"
#include "ED_paint_curve_draw.hh"
#include "ED_screen.hh"
#include "ED_view3d.hh"

#include "GPU_immediate.hh"
#include "GPU_immediate_util.hh"
#include "GPU_matrix.hh"
#include "GPU_state.hh"
#include "GPU_texture.hh"

#include "PRF_profile.hh"

#include "UI_resources.hh"

#include "UI_view2d.hh"

#include "mesh/paint_material_source.hh"
#include "mesh/sculpt_intern.hh"
#include "paint_clone.hh"
#include "paint_clone_2d.hh"
#include "paint_clone_cursor.hh"
#include "paint_clone_source.hh"
#include "paint_curve_intern.hh"
#include "paint_intern.hh"

namespace blender {

/* TODOs:
 *
 * Some of the cursor drawing code is doing non-draw stuff
 * (e.g. updating the brush rake angle). This should be cleaned up
 * still.
 *
 * There is also some ugliness with sculpt-specific code.
 */

using ed::sculpt_paint::OverlayTexelMode;

struct TexSnapshot {
  gpu::Texture *overlay_texture;
  int winx;
  int winy;
  int old_size;
  float old_zoom;
  float old_radius;
  bool old_col;
  /* The clip shape is baked into the snapshot's pixels, so it has to invalidate it when changed.
   */
  eBrushTextureClipShape old_texture_clip_shape;
  /* Pointer to detect when the brush changes. */
  const Brush *brush_ptr;
  /** Identity of the cached overlay. Do not store an #MTex pointer: Material Paint previews
   * pass a stack #MTex rebuilt each cursor draw (#PaintCursorContext.material_preview_mtex_storage),
   * so pointer equality would miss every frame and resample the source. */
  const Tex *old_tex;
  /** Image sampled from #old_tex. Assigning another image to a Material Paint channel reuses the
   * channel's #Tex wrapper (only #Tex.ima changes), so #old_tex alone cannot detect it. */
  const Image *old_tex_image;
  /** #MTex.brush_map_mode at the last build. The buffer layout differs per map mode (View
   * normalizes to the brush radius, Tiled/Stencil fill the whole 512x512 buffer differently), so
   * changing a channel's own Mapping dropdown must invalidate the cache even though #old_tex
   * stays the same. */
  int old_map_mode;
  float old_rot;
  /** Falloff curve baked into color overlays (View). Must rebuild when the preset or curve
   * mapping changes. */
  int old_curve_preset;
  /** Source Mode: Material identity. #old_tex is null in that mode, so without these a re-bake,
   * or a switch to another channel of the same material, would keep serving the cached overlay. */
  const ImBuf *old_material_ibuf;
  float4 old_material_constant;
  /** Texel conversion baked into the buffer: the same texel turns into different pixels under
   * another kind, Alpha vs Base Color or Source Invert, so any change must invalidate it. */
  OverlayTexelMode old_texel_mode;
  /** Mask layer (#Brush.mask_mtex) baked into a material preview: it cuts the overlay exactly like
   * it cuts the stroke, so its texture, image and placement must invalidate the cache. */
  const Tex *old_mask_tex;
  const Image *old_mask_tex_image;
  float old_mask_size[3];
  float old_mask_ofs[3];
  float old_mask_rot;
  /** Channel source corrections ("Correction Image") baked into the buffer: they change the
   * sampled value without touching #Tex/#Image, so a parameter edit must invalidate the cache
   * like a texture swap would. */
  uint64_t old_correction_stamp;
};

struct CursorSnapshot {
  gpu::Texture *overlay_texture;
  int size;
  int zoom;
  int curve_preset;
  eBrushTextureClipShape texture_clip_shape;
};

/** Cached GPU copy of the screen-space Correction preview: one full dab with the brush's active
 * channel-source corrections applied and the falloff already baked into the alpha by
 * #BKE_brush_gen_correction_preview_imbuf, drawn at a fixed 400 px diameter in the center of the
 * Area while the Correction preview window is open (#BKE_paint_correction_preview_active).
 *
 * Unlike the overlay snapshots above it never resamples the source per redraw and never resizes
 * with the viewport: the bake is a fixed 512x512 buffer and the GPU quad scales it to the fixed
 * HUD size, so identity only tracks *which corrections* were baked, not where it is sampled. */
struct CorrectionPreviewSnapshot {
  gpu::Texture *texture;
  /** Which correction system the bake was resolved for, see
   * #BKE_paint_correction_preview_touch. */
  bool prefer_material;
  /** The Material Paint channel the bake was resolved for, or -1 (see #touch). */
  int preferred_channel;
  /* Identity of the cached bake. #TexSnapshot tracks a dozen placement axes because its overlay is
   * resampled per redraw; the Correction preview bakes everything that shapes it -- falloff
   * included -- into the pixels once, so only the inputs of that bake invalidate it. */
  /** Pointer to detect when the brush changes. */
  Brush *brush_ptr;
  /** The Mask slot the bake reads differs per object mode, so the bake follows it. */
  int object_mode;
  /** Bumped by every correction edit; one rebuild per edit, none on plain mouse moves. */
  uint64_t old_generation;
  /** Primary/Mask texture identities. Pointer equality is safe here (unlike
   * #TexSnapshot.old_tex): the preview reads #Brush.mtex/#Brush.mask_mtex directly and never sees
   * the rebuilt stack #MTex of a Material Paint preview. */
  const Tex *old_primary_tex;
  const Tex *old_mask_tex;
  /** Sampled image identities, so swapping/editing the image behind a #Tex invalidates the bake
   * (the #Tex pointer itself does not move when only its image changes). */
  const Image *old_primary_image;
  const Image *old_mask_image;
  /** The bake applies the correction stacks themselves (Mask filters, material pointwise
   * corrections); an edit made outside RNA (a curve point, a preset applied in C) changes them
   * without bumping the generation, so hash them too. */
  uint64_t old_mask_correction_stamp;
  uint64_t old_material_correction_stamp;
  /** The Mask layer's application switch; off removes the cut from a channel preview. */
  bool old_mask_texture_active;
};

static TexSnapshot primary_snap = {nullptr};
static TexSnapshot secondary_snap = {nullptr};
static CursorSnapshot cursor_snap = {nullptr};
static CorrectionPreviewSnapshot preview_snap = {nullptr};

/* Exit-path alias for #ed::sculpt_paint::paint_cursor_delete_textures(): this fork already frees
 * the cursor overlay snapshots on mode exit via #ED_paint_cursor_delete_textures(); PBR's grid
 * refactor added a second, identically-bodied entry point that #WM_exit_ex() calls on quit. */
void ED_paint_cursor_free_textures()
{
  ed::sculpt_paint::paint_cursor_delete_textures();
}

namespace ed::sculpt_paint {

/* Forward declaration: defined below, after the shared overlay helpers it relies on. */
static bool paint_draw_tex_overlay_3d(
    PaintCursorContext &pcontext,
    bool primary,
    const MTex *mtex_override,
    const ed::material_bake::MaterialSourcePreview *material_source,
    int preview_channel_index = -1);

/* RAII guard for GPU blend and depth test state during paint cursor drawing. */
class PaintCursorGPUStateGuard {
 private:
  GPUBlend saved_blend_state_;
  GPUDepthTest saved_depth_test_state_;

 public:
  PaintCursorGPUStateGuard()
  {
    saved_blend_state_ = GPU_blend_get();
    saved_depth_test_state_ = GPU_depth_test_get();
  }

  ~PaintCursorGPUStateGuard()
  {
    GPU_blend(saved_blend_state_);
    GPU_depth_test(saved_depth_test_state_);
  }

  PaintCursorGPUStateGuard(const PaintCursorGPUStateGuard &) = delete;
  PaintCursorGPUStateGuard &operator=(const PaintCursorGPUStateGuard &) = delete;
};

/** Image a texture sample actually reads. Only an image texture's pixels depend on #Tex.ima; other
 * texture types sample their own data and leave it null. */
static const Image *paint_tex_sampled_image(const Tex *tex)
{
  return (tex != nullptr && tex->type == TEX_IMAGE) ? tex->ima : nullptr;
}

/** Identity of the channel source corrections ("Correction Image"), so the stamp does not depend
 * on which channel the preview currently samples. Delegated to BKE: one mixing implementation for
 * the cursor and for anything that caches a corrected result. */
static uint64_t paint_correction_stamp(const Brush *brush)
{
  return brush != nullptr && brush->material_paint != nullptr ?
             BKE_brush_material_paint_corrections_hash(*brush->material_paint) :
             0;
}

/** Address of this is the preview timer's uuid, shared with no other #BLI_timer user. */
static char paint_correction_preview_timer_tag = 0;

static uintptr_t paint_correction_preview_timer_uuid()
{
  return reinterpret_cast<uintptr_t>(&paint_correction_preview_timer_tag);
}

/** A timer is no event: without a notifier nothing redraws and the fade would stall. NC_BRUSH |
 * NA_EDITED lands in #ED_region_tag_redraw_cursor, so the paint cursor and the overlay redraw; the
 * returned interval keeps the animation going until #BKE_paint_correction_preview_redraw_interval
 * reports the fade is over. */
static double paint_correction_preview_timer_tick(uintptr_t /*uuid*/, void * /*user_data*/)
{
  WM_main_add_notifier(NC_BRUSH | NA_EDITED, nullptr);
  const double interval = BKE_paint_correction_preview_redraw_interval();
  return interval > 0.0 ? interval : -1.0;
}

/**
 * (Re)arm the animation redraw for the open preview window. Called from the draw path: the RNA
 * update that opens the window also redraws the cursor, so the last edit arms the countdown, and
 * each later draw only re-syncs the interval towards the same fade schedule (the stamp does not
 * move on plain mouse moves).
 */
static void paint_correction_preview_timer_arm()
{
  const uintptr_t uuid = paint_correction_preview_timer_uuid();
  const double interval = BKE_paint_correction_preview_redraw_interval();
  if (BLI_timer_is_registered(uuid)) {
    BLI_timer_unregister(uuid);
  }
  if (interval <= 0.0) {
    return;
  }
  BLI_timer_register(uuid, paint_correction_preview_timer_tick, nullptr, nullptr, interval, false);
}

/**
 * Refresh the cached Correction preview texture when the brush's bake identity changed.
 *
 * Only reached while the preview window is open (the draw path gates on
 * #BKE_paint_correction_preview_active first), so identity churn is bounded by the window's
 * lifetime and never paid on mouse moves that happen with the window closed -- that is why the
 * texture may stay cached after the window closes, exactly like the overlay snapshots above stay
 * cached after their toggle is switched off.
 *
 * A bake that reports "nothing to preview" clears the snapshot entirely, so the identity is only
 * stamped for builds that produced a texture. The null case is an early flag check in BKE (no
 * enabled correction with a usable texture), cheaper than hashing a known-empty identity would be.
 */
static void paint_correction_preview_snap_update(Brush &brush,
                                                 const eObjectMode object_mode,
                                                 const bool prefer_material,
                                                 const int preferred_channel)
{
  /* Any Material Paint / Mask correction property edit re-opens the window and bumps the
   * generation, which also covers the identity gaps (channel choice, shared mapping, mask invert)
   * without hashing every field. */
  const uint64_t generation = BKE_paint_correction_preview_generation();
  const uint64_t mask_correction_stamp = BKE_brush_mask_correction_hash_for_brush(brush);
  const uint64_t material_correction_stamp = paint_correction_stamp(&brush);
  const Image *primary_image = paint_tex_sampled_image(brush.mtex.tex);
  const Image *mask_image = paint_tex_sampled_image(brush.mask_mtex.tex);
  const bool mask_texture_active = BKE_brush_material_mask_texture_active(brush);

  if (preview_snap.texture != nullptr && preview_snap.brush_ptr == &brush &&
      preview_snap.object_mode == int(object_mode) &&
      preview_snap.prefer_material == prefer_material &&
      preview_snap.preferred_channel == preferred_channel &&
      preview_snap.old_generation == generation &&
      preview_snap.old_primary_tex == brush.mtex.tex &&
      preview_snap.old_mask_tex == brush.mask_mtex.tex &&
      preview_snap.old_primary_image == primary_image &&
      preview_snap.old_mask_image == mask_image &&
      preview_snap.old_mask_correction_stamp == mask_correction_stamp &&
      preview_snap.old_material_correction_stamp == material_correction_stamp &&
      preview_snap.old_mask_texture_active == mask_texture_active)
  {
    return;
  }

  /* New identity: drop the old texture before baking, so a failed bake below cannot leave a
   * texture from a previous identity behind (the draw gate only checks non-null). */
  GPU_TEXTURE_FREE_SAFE(preview_snap.texture);

  /* The preview draws untinted either way, so whether the bake stores RGB or an intensity ramp is
   * not part of its identity. */
  ImBuf *ibuf = BKE_brush_gen_correction_preview_imbuf(
      brush, object_mode, prefer_material, preferred_channel);
  if (ibuf == nullptr) {
    /* Nothing to preview: no enabled correction with a usable texture. */
    preview_snap = {};
    return;
  }

  /* UNORM_8_8_8_8 is not a float texture: uploading #ImBuf float pixels directly would hand raw
   * IEEE bytes to a byte format and render the preview solid black (same trap the radial control
   * documents in wm_operators.cc). Convert to uchar and upload with #GPU_DATA_UBYTE. */
  const int pixel_num = ibuf->x * ibuf->y;
  uchar *bytes = MEM_new_array_uninitialized<uchar>(size_t(pixel_num) * 4, __func__);
  const float *fp = ibuf->float_data();
  for (int i = 0; i < pixel_num; i++) {
    const float *src = &fp[i * 4];
    uchar *dst = &bytes[i * 4];
    dst[0] = unit_float_to_uchar_clamp(src[0]);
    dst[1] = unit_float_to_uchar_clamp(src[1]);
    dst[2] = unit_float_to_uchar_clamp(src[2]);
    dst[3] = unit_float_to_uchar_clamp(src[3]);
  }

  preview_snap.texture = GPU_texture_create_2d("paint_correction_preview",
                                               ibuf->x,
                                               ibuf->y,
                                               1,
                                               gpu::TextureFormat::UNORM_8_8_8_8,
                                               GPU_TEXTURE_USAGE_SHADER_READ,
                                               nullptr);
  GPU_texture_update(preview_snap.texture, GPU_DATA_UBYTE, bytes);
  MEM_delete(bytes);
  /* Linear filtering: the bake is fixed 512x512 while the preview quad is the fixed HUD size, so
   * the texture is always resampled; the falloff edge stays smooth like the radial control's. */
  GPU_texture_filter_mode(preview_snap.texture, true);

  preview_snap.prefer_material = prefer_material;
  preview_snap.preferred_channel = preferred_channel;
  preview_snap.brush_ptr = &brush;
  preview_snap.object_mode = int(object_mode);
  preview_snap.old_generation = generation;
  preview_snap.old_primary_tex = brush.mtex.tex;
  preview_snap.old_mask_tex = brush.mask_mtex.tex;
  preview_snap.old_primary_image = primary_image;
  preview_snap.old_mask_image = mask_image;
  preview_snap.old_mask_correction_stamp = mask_correction_stamp;
  preview_snap.old_material_correction_stamp = material_correction_stamp;
  preview_snap.old_mask_texture_active = mask_texture_active;

  IMB_freeImBuf(ibuf);
}

/**
 * A PBR brush previews its texture and its Mask as one layered stamp, so the Mask layer follows the
 * primary layer's visibility toggle and opacity. Other brushes keep the stock per-slot values.
 */
static bool paint_tex_overlay_follows_primary(const Brush &brush, const bool primary)
{
  return primary || brush.material_paint != nullptr;
}

static int paint_tex_overlay_alpha_get(const Brush &brush, const bool primary)
{
  return paint_tex_overlay_follows_primary(brush, primary) ? brush.texture_overlay_alpha :
                                                             brush.mask_overlay_alpha;
}

static bool paint_tex_overlay_flag_enabled(const Brush &brush, const bool primary)
{
  return (brush.overlay_flags & (paint_tex_overlay_follows_primary(brush, primary) ?
                                     BRUSH_OVERLAY_PRIMARY :
                                     BRUSH_OVERLAY_SECONDARY)) != 0;
}

static int same_tex_snap(TexSnapshot *snap,
                         const MTex *mtex,
                         const ViewContext *vc,
                         bool col,
                         float zoom,
                         Brush *brush,
                         float radius,
                         int curve_preset,
                         const MTex *mask_mtex,
                         const ed::material_bake::MaterialSourcePreview *material_source,
                         const OverlayTexelMode &texel_mode)
{
  if (snap->brush_ptr != brush) {
    return 0;
  }

  const Tex *mask_tex = mask_mtex != nullptr ? mask_mtex->tex : nullptr;
  const bool mask_placement_same =
      mask_mtex == nullptr || (equals_v3v3(snap->old_mask_size, mask_mtex->size) &&
                               equals_v3v3(snap->old_mask_ofs, mask_mtex->ofs) &&
                               snap->old_mask_rot == mask_mtex->rot);

  const ImBuf *material_ibuf = material_source != nullptr ? material_source->ibuf : nullptr;
  const float4 material_constant = material_source != nullptr ? material_source->constant :
                                                               float4(0.0f);

  return ((mtex->brush_map_mode != MTEX_MAP_MODE_TILED ||
           (vc->region->winx == snap->winx && vc->region->winy == snap->winy &&
            radius == snap->old_radius)) &&
          (mtex->brush_map_mode == MTEX_MAP_MODE_STENCIL || snap->old_zoom == zoom) &&
          snap->old_texture_clip_shape == brush->texture_clip_shape &&
          snap->old_col == col && snap->old_tex == mtex->tex &&
          snap->old_tex_image == paint_tex_sampled_image(mtex->tex) &&
          snap->old_map_mode == mtex->brush_map_mode && snap->old_rot == mtex->rot &&
          (!col || snap->old_curve_preset == curve_preset) && snap->old_mask_tex == mask_tex &&
          snap->old_mask_tex_image == paint_tex_sampled_image(mask_tex) && mask_placement_same &&
          snap->old_material_ibuf == material_ibuf &&
          snap->old_material_constant == material_constant &&
          snap->old_correction_stamp == paint_correction_stamp(brush) &&
          snap->old_texel_mode == texel_mode);
}

static void make_tex_snap(TexSnapshot *snap,
                          const ViewContext *vc,
                          float zoom,
                          Brush *brush,
                          float radius,
                          const MTex *mtex,
                          int curve_preset,
                          const MTex *mask_mtex,
                          const ed::material_bake::MaterialSourcePreview *material_source,
                          const OverlayTexelMode &texel_mode)
{
  snap->old_zoom = zoom;
  snap->old_radius = radius;
  snap->winx = vc->region->winx;
  snap->winy = vc->region->winy;
  snap->old_texture_clip_shape = brush->texture_clip_shape;
  snap->brush_ptr = brush;
  snap->old_tex = mtex->tex;
  snap->old_tex_image = paint_tex_sampled_image(mtex->tex);
  snap->old_map_mode = mtex->brush_map_mode;
  snap->old_rot = mtex->rot;
  snap->old_curve_preset = curve_preset;
  snap->old_mask_tex = mask_mtex != nullptr ? mask_mtex->tex : nullptr;
  snap->old_mask_tex_image = paint_tex_sampled_image(snap->old_mask_tex);
  if (mask_mtex != nullptr) {
    copy_v3_v3(snap->old_mask_size, mask_mtex->size);
    copy_v3_v3(snap->old_mask_ofs, mask_mtex->ofs);
    snap->old_mask_rot = mask_mtex->rot;
  }
  snap->old_material_ibuf = material_source != nullptr ? material_source->ibuf : nullptr;
  snap->old_material_constant = material_source != nullptr ? material_source->constant :
                                                             float4(0.0f);
  snap->old_correction_stamp = paint_correction_stamp(brush);
  snap->old_texel_mode = texel_mode;
}

struct LoadTexData {
  Brush *br;
  const ViewContext *vc;

  const MTex *mtex;
  uchar *buffer;
  bool col;
  float2 aspect_correction = float2(1.0f);

  ImagePool *pool;
  int size;
  float rotation;
  float radius;
  /**
   * The brush's Mask layer (#Brush.mask_mtex) as the stroke applies it: it cuts the previewed
   * texels the same way it cuts the painted ones. Null for the secondary overlay, which previews
   * the Mask itself.
   */
  const MTex *mask_mtex = nullptr;
  /** Rotation of the Mask slot's own rake/random angle (#bke::PaintRuntime::brush_rotation_sec). */
  float mask_rotation = 0.0f;
  float2 mask_aspect_correction = float2(1.0f);
  /** Provides the Mask's pressure curve; null when no paint is available. */
  const Paint *paint = nullptr;
  /** Source Mode: Material pixels. Null in Source Mode: Maps, where #mtex carries a #Tex. */
  const ed::material_bake::MaterialSourcePreview *material_source = nullptr;
  /** How texels become pixels; only meaningful when `col` is set. */
  OverlayTexelMode texel_mode;
  /**
   * Index of the brush channel whose source slot this overlay samples (Source Mode: Maps, or the
   * Mask source preview), -1 when the preview does not come from a channel slot. Resolved by the
   * preview provider; see #PaintCursorContext::material_preview_channel_index.
   */
  int channel_index = -1;
  /**
   * "Correction Image" this overlay has to apply to the sampled texels, resolved once through
   * #BKE_brush_material_paint_correction_for_channel so the cursor shows the texture the stroke
   * will paint. Null when the previewed channel has none.
   */
  const BrushMaterialPaintCorrection *correction = nullptr;
};

/**
 * Sample \a source at brush-local (\a x, \a y), the same coordinates #paint_get_tex_pixel is given
 * for a #Tex source.
 *
 * Placement matches #ChannelSourceSet::sample_image_direct so the overlay lands where the stroke
 * will: #MTex size/ofs, then the [-1, 1] to [0, 1] remap, then a wrapped bilinear fetch. A baked
 * buffer has no #Tex and therefore no extension mode of its own, so it always repeats.
 */
static void paint_sample_material_source(const ed::material_bake::MaterialSourcePreview &source,
                                         const MTex &mtex,
                                         const float x,
                                         const float y,
                                         float &r_value,
                                         float r_rgba[4])
{
  float4 rgba = source.constant;
  if (source.ibuf != nullptr) {
    const float vx = mtex.size[0] * (x + mtex.ofs[0]);
    const float vy = mtex.size[1] * (y + mtex.ofs[1]);
    const float px = (vx + 1.0f) * 0.5f * float(source.ibuf->x);
    const float py = (vy + 1.0f) * 0.5f * float(source.ibuf->y);
    rgba = imbuf::interpolate_bilinear_wrap_fl(source.ibuf, px, py);
  }
  copy_v4_v4(r_rgba, rgba);
  r_value = IMB_colormanagement_get_luminance(rgba);
}

/**
 * Whether the overlay clips \a mtex to the brush rectangle. Tiled and Stencil coordinates are not
 * brush-relative, so the rectangle bounds do not apply there (same as #BKE_brush_sample_tex_3d).
 * The clipped square is baked unrotated and turned as a whole by the overlay transform.
 */
static bool paint_tex_overlay_rect_clip(const Brush &brush, const MTex &mtex)
{
  return brush.texture_clip_shape == BRUSH_TEXTURE_CLIP_RECTANGLE &&
         !ELEM(mtex.brush_map_mode, MTEX_MAP_MODE_TILED, MTEX_MAP_MODE_STENCIL);
}

/**
 * Mask layer coverage at brush-local (\a x, \a y), the space the preview texels are built in.
 * Goes through #BKE_brush_mask_tex_area_coverage, the sampler the stroke uses, so the cursor shows
 * the texels the stroke will skip instead of a full stamp.
 */
static float load_tex_mask_coverage(const LoadTexData &data,
                                    const float x,
                                    const float y,
                                    ImagePool *pool,
                                    const int thread_id)
{
  /* Preview the configured mask, not this dab's random weakening. */
  return BKE_brush_mask_tex_area_coverage(*data.br,
                                          data.paint,
                                          float2(x, y),
                                          data.mask_rotation,
                                          data.mask_aspect_correction,
                                          thread_id,
                                          pool,
                                          nullptr,
                                          false);
}

static void load_tex_task_cb_ex(void *__restrict userdata,
                                const int j,
                                const TaskParallelTLS *__restrict tls)
{
  LoadTexData *data = static_cast<LoadTexData *>(userdata);
  Brush *br = data->br;
  const ViewContext *vc = data->vc;

  const MTex *mtex = data->mtex;
  /* Which brush texture slot the previewed #MTex stands in: the brush texture preview is the
   * #Brush slot (its flip plus the brush texture's invert), the Mask preview is the #Mask slot
   * (its own flip only), and a material or channel source is a #ChannelSource -- neither, since
   * #paint_sample_material_source draws it as-is. */
  const eBrushTextureSlot preview_slot = (mtex == &br->mask_mtex) ? eBrushTextureSlot::Mask :
                                         (mtex == &br->mtex)     ? eBrushTextureSlot::Brush :
                                                                  eBrushTextureSlot::ChannelSource;
  uchar *buffer = data->buffer;
  const bool col = data->col;

  ImagePool *pool = data->pool;
  const int size = data->size;
  const float rotation = data->rotation;
  const float radius = data->radius;

  bool convert_to_linear = false;
  const ColorSpace *colorspace = nullptr;

  const int thread_id = BLI_task_parallel_thread_id(tls);

  if (mtex->tex && mtex->tex->type == TEX_IMAGE && mtex->tex->ima) {
    ImBuf *tex_ibuf = BKE_image_pool_acquire_ibuf(mtex->tex->ima, &mtex->tex->iuser, pool);
    /* For consistency, sampling always returns color in linear space. */
    if (tex_ibuf && tex_ibuf->float_data() == nullptr) {
      convert_to_linear = true;
      colorspace = tex_ibuf->byte_buffer.colorspace;
    }
    BKE_image_pool_release_ibuf(mtex->tex->ima, tex_ibuf, pool);
  }

  for (int i = 0; i < size; i++) {
    /* Largely duplicated from tex_strength. */

    int index = j * size + i;

    float x = float(i) / size;
    float y = float(j) / size;
    float len;

    /* The Mask is placed from the brush's own frame, whatever map mode the preview texture uses:
     * normalized [-1, 1] brush-local coordinates, before the preview's own rotation. */
    const float mask_x = (x - 0.5f) * 2.0f;
    const float mask_y = (y - 0.5f) * 2.0f;

    if (mtex->brush_map_mode == MTEX_MAP_MODE_TILED) {
      x *= vc->region->winx / radius;
      y *= vc->region->winy / radius;
    }
    else {
      x = (x - 0.5f) * 2.0f;
      y = (y - 0.5f) * 2.0f;
    }

    /* Use the clip shape for the falloff as well as for the bounds check, otherwise the rectangle
     * accepts its corners but the circular distance still fades them out. */
    len = paint_tex_overlay_rect_clip(*br, *mtex) ? std::max(std::fabs(x), std::fabs(y)) :
                                                     sqrtf(x * x + y * y);

    const bool inside_bounds = ELEM(mtex->brush_map_mode,
                                    MTEX_MAP_MODE_TILED,
                                    MTEX_MAP_MODE_STENCIL) ||
                               len <= 1.0f;

    if (inside_bounds) {
      /* A Material source has no #Tex but is still placed by the #MTex, rotation included. */
      if ((mtex->tex || data->material_source != nullptr) &&
          (rotation > 0.001f || rotation < -0.001f))
      {
        const float angle = atan2f(y, x) + rotation;

        x = len * cosf(angle);
        y = len * sinf(angle);
      }

      x *= data->aspect_correction[0];
      y *= data->aspect_correction[1];

      /* The slot's static flip only: the per-dab random flip is stroke state that a preview must
       * not show, so the helpers are called without a #Paint (the random draw reads as off). A
       * #ChannelSource preview reads the shared PBR source mapping instead of a brush slot; a
       * #MTEX_MAP_MODE_3D source takes no flip at all, which the slot helpers already know but the
       * shared mapping does not. */
      bool flip_x = false;
      bool flip_y = false;
      if (preview_slot == eBrushTextureSlot::ChannelSource) {
        if (br->material_paint != nullptr &&
            br->material_paint->shared_source_mapping.brush_map_mode != MTEX_MAP_MODE_3D)
        {
          const material::SourceFlip flip = material::material_source_flip(*br, nullptr);
          flip_x = flip.x;
          flip_y = flip.y;
        }
      }
      else {
        flip_x = BKE_brush_mtex_flip_x(nullptr, *mtex, preview_slot);
        flip_y = BKE_brush_mtex_flip_y(nullptr, *mtex, preview_slot);
      }
      if (flip_x) {
        x = -x;
      }
      if (flip_y) {
        y = -y;
      }

      float avg;
      float rgba[4];
      if (data->material_source != nullptr) {
        paint_sample_material_source(*data->material_source, *mtex, x, y, avg, rgba);
      }
      else {
        const bool has_rgb = paint_get_tex_pixel(mtex, x, y, pool, thread_id, &avg, rgba);
        /* The slot gate keeps the invert to the brush texture preview: a Mask or material-source
         * preview never takes it. It runs before the bias-like steps below, the same order the
         * stroke keeps. */
        BKE_brush_texture_invert_apply(preview_slot, *br, has_rgb, &avg, rgba);
      }

      if (data->texel_mode.kind == OverlayTexelMode::Kind::MaskCoverage) {
        /* The overlay shows the scalar a Mask stroke writes, not the source's colors. The sample
         * above is slot-aware: for a texture-as-alpha source the alpha already carries the brush
         * texture's invert, like the stroke reads it; for a luminance source rgb is untouched by
         * that invert, matching the stroke's PBR paths. */
        float4 linear_rgba(rgba[0], rgba[1], rgba[2], rgba[3]);
        const bool is_data = colorspace != nullptr &&
                             IMB_colormanagement_space_is_data(colorspace);
        if (convert_to_linear && !is_data) {
          /* Match the stroke's decoder, so luminance is taken from the same linear color. */
          IMB_colormanagement_colorspace_to_scene_linear_v3(linear_rgba, colorspace);
        }
        /* Match the Mask stroke: a Base Color source is corrected as a color before its
         * luminance; an Alpha source is corrected as a scalar before the Mask Source's invert. */
        const BrushMaterialPaintCorrection *correction = data->correction;
        if (correction != nullptr && !data->texel_mode.use_alpha) {
          float rgb[3] = {linear_rgba[0], linear_rgba[1], linear_rgba[2]};
          BKE_brush_material_paint_correction_apply_rgb(*correction, rgb);
          linear_rgba = float4(rgb[0], rgb[1], rgb[2], linear_rgba[3]);
        }
        float coverage = BKE_paint_material_mask_texel_coverage(
            linear_rgba, data->texel_mode.use_alpha, /*invert=*/false);
        if (correction != nullptr && data->texel_mode.use_alpha) {
          coverage = BKE_brush_material_paint_correction_apply_value(
              *correction, 0.0f, 1.0f, coverage);
        }
        /* The Mask Source's invert comes last, like #mask_source_coverage_at_uv. */
        coverage = BKE_brush_mask_coverage_finish(data->texel_mode.invert, coverage);
        /* Tiled and Stencil cover the region/stencil rect, not the dab; every other mode shows
         * the brush falloff so the overlay matches the dab's actual strength. */
        if (!ELEM(mtex->brush_map_mode, MTEX_MAP_MODE_TILED, MTEX_MAP_MODE_STENCIL)) {
          coverage *= BKE_brush_curve_strength_clamped(br, len, 1.0f);
        }
        const uchar value = uchar(coverage * 255.0f + 0.5f);
        buffer[index * 4] = value;
        buffer[index * 4 + 1] = value;
        buffer[index * 4 + 2] = value;
        buffer[index * 4 + 3] = value;
      }
      else if (col && data->texel_mode.kind == OverlayTexelMode::Kind::EraseStrength) {
        /* The erase texture is a strength mask: white shows opaque white, black is invisible,
         * grey is proportional. Premultiplied, so rgb carries the same factor as alpha. `avg`
         * already carries the brush texture's flip and invert, the same the 2D erase-strength
         * sampler (#paint_2d_area_sample_erase_strength) applies before its bias. */
        const float mask = clamp_f(avg - br->texture_sample_bias, 0.0f, 1.0f) *
                           (data->mask_mtex != nullptr ?
                                load_tex_mask_coverage(*data, mask_x, mask_y, pool, thread_id) :
                                1.0f) *
                           (ELEM(mtex->brush_map_mode, MTEX_MAP_MODE_TILED, MTEX_MAP_MODE_STENCIL) ?
                                1.0f :
                                BKE_brush_curve_strength_clamped(br, len, 1.0f));
        const uchar value = uchar(mask * 255.0f);
        buffer[index * 4] = value;
        buffer[index * 4 + 1] = value;
        buffer[index * 4 + 2] = value;
        buffer[index * 4 + 3] = value;
      }
      else if (col) {
        /* The invert above leaves rgb untouched and flips alpha only: the same the 2D stamp
         * shows, where the texture's alpha is the mask. */
        const bool is_data = colorspace != nullptr &&
                             IMB_colormanagement_space_is_data(colorspace);
        if (convert_to_linear && !is_data) {
          IMB_colormanagement_colorspace_to_scene_linear_v3(rgba, colorspace);
        }
        /* "Correction Image" of the previewed channel, applied in the same linear state the
         * stroke's #finish_color_sample corrects, so the cursor shows the corrected texture. */
        if (data->correction != nullptr) {
          BKE_brush_material_paint_correction_apply_rgb(*data->correction, rgba);
        }
        /* Data/"Non-Color" byte values are already the stored encoding. Encoding them as sRGB
         * a second time makes the overlay paler than the source image. */
        if (!is_data) {
          linearrgb_to_srgb_v3_v3(rgba, rgba);
        }

        clamp_v4(rgba, 0.0f, 1.0f);

        /* View mapping used to hard-clip at the brush radius. Bake the distance falloff into
         * premultiplied alpha so the overlay matches F-key preview (soft contour, not a disc).
         * Tiled/Stencil cover the region/stencil rect, not the dab, so they stay unmasked. */
        if (!ELEM(mtex->brush_map_mode, MTEX_MAP_MODE_TILED, MTEX_MAP_MODE_STENCIL)) {
          const float falloff = BKE_brush_curve_strength_clamped(br, len, 1.0f);
          rgba[0] *= falloff;
          rgba[1] *= falloff;
          rgba[2] *= falloff;
          rgba[3] *= falloff;
        }

        /* The Mask layer cuts the preview exactly like it cuts the stroke, so the pixels the
         * stroke will skip are transparent in the cursor as well. */
        if (data->mask_mtex != nullptr &&
            data->texel_mode.kind == OverlayTexelMode::Kind::Color)
        {
          const float mask_coverage = load_tex_mask_coverage(
              *data, mask_x, mask_y, pool, thread_id);
          rgba[0] *= mask_coverage;
          rgba[1] *= mask_coverage;
          rgba[2] *= mask_coverage;
          rgba[3] *= mask_coverage;
        }

        buffer[index * 4] = rgba[0] * 255;
        buffer[index * 4 + 1] = rgba[1] * 255;
        buffer[index * 4 + 2] = rgba[2] * 255;
        buffer[index * 4 + 3] = rgba[3] * 255;
      }
      else {
        avg += br->texture_sample_bias;

        /* The secondary overlay previews the Mask slot itself, so it follows the slot's invert as
         * well as its clamp; the primary texture keeps the plain clamp. */
        if (mtex == &br->mask_mtex) {
          avg = BKE_brush_mask_tex_coverage_finish(*br, avg);
        }
        else {
          /* "Correction Image" of the previewed channel, through the channel's own stored range
           * like the stroke's #scalar_source_finish, so the strength overlay matches what a
           * stroke writes. */
          if (data->correction != nullptr) {
            const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
                eMaterialPaintChannel(data->channel_index));
            const eMaterialPaintChannel channel = eMaterialPaintChannel(data->channel_index);
            avg = BKE_brush_material_paint_correction_apply_value(
                *data->correction,
                BKE_paint_material_channel_value_encode(channel, info.value_min),
                BKE_paint_material_channel_value_encode(channel, info.value_max),
                avg);
          }

          /* Clamp to avoid precision overflow. */
          CLAMP(avg, 0.0f, 1.0f);
        }

        /* Store as premultiplied RGBA: RGB = avg (intensity), A = avg.
         * This is compatible with GPU_BLEND_ALPHA_PREMULT used in 2D overlay,
         * and with GPU_BLEND_ALPHA in 3D overlay when uniform_color provides
         * the actual overlay color and alpha scale. */
        const int rgba_index = index * 4;
        buffer[rgba_index] = uchar(255 * avg);     /* R */
        buffer[rgba_index + 1] = uchar(255 * avg); /* G */
        buffer[rgba_index + 2] = uchar(255 * avg); /* B */
        buffer[rgba_index + 3] = uchar(255 * avg); /* A */
      }
    }
    else {
      const int rgba_index = index * 4;
      buffer[rgba_index] = 0;
      buffer[rgba_index + 1] = 0;
      buffer[rgba_index + 2] = 0;
      buffer[rgba_index + 3] = 0;
    }
  }
}

static int load_tex(Paint *paint,
                    Brush *br,
                    const ViewContext *vc,
                    float zoom,
                    bool col,
                    bool primary,
                    const MTex *mtex_override = nullptr,
                    const ed::material_bake::MaterialSourcePreview *material_source = nullptr,
                    const OverlayTexelMode &requested_texel_mode = OverlayTexelMode(),
                    const int preview_channel_index = -1)
{
  /* Only the colored (material preview) overlay converts texels; the secondary mask texture of the
   * same cursor draw must stay a plain strength overlay. */
  const OverlayTexelMode texel_mode = col ? requested_texel_mode : OverlayTexelMode();
  bool init;
  TexSnapshot *target;

  const MTex *mtex = mtex_override ? mtex_override : (primary) ? &br->mtex : &br->mask_mtex;
  const float radius = BKE_brush_radius_get(paint, br) * zoom;
  ePaintOverlayControlFlags overlay_flags = BKE_paint_get_overlay_flags();
  uchar *buffer = nullptr;

  int size;
  bool refresh;
  ePaintOverlayControlFlags invalid =
      ((primary) ? (overlay_flags & PAINT_OVERLAY_INVALID_TEXTURE_PRIMARY) :
                   (overlay_flags & PAINT_OVERLAY_INVALID_TEXTURE_SECONDARY));
  target = (primary) ? &primary_snap : &secondary_snap;

  const int curve_preset = br->curve_distance_falloff_preset;
  /* The Mask layer cuts a material preview exactly like it cuts the stroke. The secondary overlay
   * previews the Mask itself, so it must not be masked again. */
  const bool mask_applies = primary && mtex_override != nullptr &&
                            br->material_paint != nullptr &&
                            BKE_brush_material_mask_texture_active(*br) &&
                            br->mask_mtex.tex != mtex->tex;
  const MTex *mask_mtex = mask_applies ? &br->mask_mtex : nullptr;
  const Tex *mask_tex = mask_mtex != nullptr ? mask_mtex->tex : nullptr;
  refresh = !target->overlay_texture || (invalid != 0) ||
            !same_tex_snap(target,
                           mtex,
                           vc,
                           col,
                           zoom,
                           br,
                           radius,
                           curve_preset,
                           mask_mtex,
                           material_source,
                           texel_mode) ||
            (col && (overlay_flags & PAINT_OVERLAY_INVALID_CURVE));

  init = (target->overlay_texture != nullptr);

  if (refresh) {
    ImagePool *pool = nullptr;
    /* Stencil, Area and a rectangle clip apply the rotation later via the GPU matrix, so the clip
     * turns together with the texture. Otherwise pre-rotate the sample coordinates here. */
    const float rotation = (ELEM(mtex->brush_map_mode, MTEX_MAP_MODE_STENCIL, MTEX_MAP_MODE_AREA) ||
                            paint_tex_overlay_rect_clip(*br, *mtex)) ?
                               0.0f :
                               -mtex->rot;

    make_tex_snap(target,
                  vc,
                  zoom,
                  br,
                  radius,
                  mtex,
                  curve_preset,
                  mask_mtex,
                  material_source,
                  texel_mode);

    if (col) {
      BKE_curvemapping_init(br->curve_distance_falloff);
    }

    if (mtex->brush_map_mode == MTEX_MAP_MODE_VIEW) {
      int s = BKE_brush_radius_get(paint, br);
      int r = 1;

      for (s >>= 1; s > 0; s >>= 1) {
        r++;
      }

      size = (1 << r);

      size = std::max(size, 256);
      size = std::max(size, target->old_size);
    }
    else {
      size = 512;
    }

    if (target->old_size != size || target->old_col != col) {
      if (target->overlay_texture) {
        GPU_texture_free(target->overlay_texture);
        target->overlay_texture = nullptr;
      }
      init = false;

      target->old_size = size;
      target->old_col = col;
    }
    /* Always allocate RGBA so the same snapshot serves both the colored primary texture and the
     * 3D overlay, which relies on the alpha channel for transparency. This is a deliberate
     * trade-off: grayscale (mask) overlays use 4x the memory they strictly need, in exchange for a
     * single texture format and code path shared by the 2D and 3D overlays. The overlay textures
     * are small (a few hundred pixels square), so the extra memory is negligible. */
    buffer = MEM_new_array_uninitialized<uchar>(size * size * 4, "load_tex");

    pool = BKE_image_pool_new();

    if (mtex->tex && mtex->tex->nodetree) {
      /* Has internal flag to detect it only does it once. */
      ntreeTexBeginExecTree(mtex->tex->nodetree);
    }
    /* `mask_tex` differs from `mtex->tex` by construction, see `mask_applies`. */
    if (mask_tex != nullptr && mask_tex->nodetree) {
      ntreeTexBeginExecTree(mask_tex->nodetree);
    }

    LoadTexData data{};
    data.br = br;
    data.vc = vc;
    data.mtex = mtex;
    data.buffer = buffer;
    data.col = col;
    /* Computed once here rather than per texel, acquiring the image buffer is expensive. */
    data.aspect_correction = BKE_brush_get_aspect_correction(mtex, pool);
    if (mtex->tex == nullptr && material_source != nullptr) {
      /* Image and Baked Material Paint channel sources have no #Tex: their pixels are pinned in
       * the preview source, which #BKE_brush_get_aspect_correction cannot see. */
      data.aspect_correction = BKE_brush_get_aspect_correction_from_ibuf(mtex,
                                                                        material_source->ibuf);
    }
    data.pool = pool;
    data.size = size;
    data.rotation = rotation;
    data.radius = radius;
    data.material_source = material_source;
    data.texel_mode = texel_mode;
    /* The channel comes from the preview provider, which resolved it by index: finding it back
     * from the #Tex would answer wrong when two channels share one texture. Only a channel preview
     * (an #mtex_override) may carry a correction; the legacy strength overlays stay untouched. */
    data.channel_index = mtex_override != nullptr ? preview_channel_index : -1;
    if (data.channel_index != -1 && br->material_paint != nullptr) {
      data.correction = BKE_brush_material_paint_correction_for_channel(
          *br->material_paint, eMaterialPaintChannel(data.channel_index));
    }
    if (mask_mtex != nullptr) {
      data.mask_mtex = mask_mtex;
      data.mask_rotation = paint->runtime != nullptr ? paint->runtime->brush_rotation_sec : 0.0f;
      data.mask_aspect_correction = BKE_brush_get_aspect_correction(mask_mtex, pool);
      data.paint = paint;
    }

    TaskParallelSettings settings;
    BLI_parallel_range_settings_defaults(&settings);
    BLI_task_parallel_range(0, size, &data, load_tex_task_cb_ex, &settings);

    if (mtex->tex && mtex->tex->nodetree) {
      ntreeTexEndExecTree(mtex->tex->nodetree->runtime->execdata);
    }
    if (mask_tex != nullptr && mask_tex->nodetree) {
      ntreeTexEndExecTree(mask_tex->nodetree->runtime->execdata);
    }

    if (pool) {
      BKE_image_pool_free(pool);
    }

    if (!target->overlay_texture) {
      /* Always RGBA so the 3D overlay can use the alpha channel for transparency. */
      eGPUTextureUsage usage = GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_ATTACHMENT;
      target->overlay_texture = GPU_texture_create_2d("paint_cursor_overlay",
                                                      size,
                                                      size,
                                                      1,
                                                      gpu::TextureFormat::UNORM_8_8_8_8,
                                                      usage,
                                                      nullptr);
      GPU_texture_update(target->overlay_texture, GPU_DATA_UBYTE, buffer);
    }

    if (init) {
      GPU_texture_update(target->overlay_texture, GPU_DATA_UBYTE, buffer);
    }

    if (buffer) {
      MEM_delete(buffer);
    }
  }
  else {
    size = target->old_size;
  }

  BKE_paint_reset_overlay_invalid(invalid);

  return 1;
}

static void load_tex_cursor_task_cb(void *__restrict userdata,
                                    const int j,
                                    const TaskParallelTLS *__restrict /*tls*/)
{
  LoadTexData *data = static_cast<LoadTexData *>(userdata);
  Brush *br = data->br;

  uchar *buffer = data->buffer;

  const int size = data->size;

  for (int i = 0; i < size; i++) {
    /* Largely duplicated from tex_strength. */

    const int index = j * size + i;
    const float x = ((float(i) / size) - 0.5f) * 2.0f;
    const float y = ((float(j) / size) - 0.5f) * 2.0f;
    const float len = (br->texture_clip_shape == BRUSH_TEXTURE_CLIP_RECTANGLE) ?
                          std::max(std::abs(x), std::abs(y)) :
                          sqrtf(x * x + y * y);

    if (len <= 1.0f) {

      /* Falloff curve. */
      float avg = BKE_brush_curve_strength_clamped(br, len, 1.0f);

      buffer[index] = uchar(255 * avg);
    }
    else {
      buffer[index] = 0;
    }
  }
}

static int load_tex_cursor(Paint *paint, Brush *br, float zoom)
{
  bool init;

  ePaintOverlayControlFlags overlay_flags = BKE_paint_get_overlay_flags();
  uchar *buffer = nullptr;

  int size;
  const bool refresh = !cursor_snap.overlay_texture ||
                       (overlay_flags & PAINT_OVERLAY_INVALID_CURVE) || cursor_snap.zoom != zoom ||
                       cursor_snap.curve_preset != br->curve_distance_falloff_preset ||
                       cursor_snap.texture_clip_shape != br->texture_clip_shape;

  init = (cursor_snap.overlay_texture != nullptr);

  if (refresh) {
    int s, r;

    cursor_snap.zoom = zoom;

    s = BKE_brush_radius_get(paint, br);
    r = 1;

    for (s >>= 1; s > 0; s >>= 1) {
      r++;
    }

    size = (1 << r);

    size = std::max(size, 256);
    size = std::max(size, cursor_snap.size);

    if (cursor_snap.size != size) {
      if (cursor_snap.overlay_texture) {
        GPU_texture_free(cursor_snap.overlay_texture);
        cursor_snap.overlay_texture = nullptr;
      }

      init = false;

      cursor_snap.size = size;
    }
    buffer = MEM_new_array_uninitialized<uchar>(size * size, "load_tex");

    BKE_curvemapping_init(br->curve_distance_falloff);

    LoadTexData data{};
    data.br = br;
    data.buffer = buffer;
    data.size = size;

    TaskParallelSettings settings;
    BLI_parallel_range_settings_defaults(&settings);
    BLI_task_parallel_range(0, size, &data, load_tex_cursor_task_cb, &settings);

    if (!cursor_snap.overlay_texture) {
      eGPUTextureUsage usage = GPU_TEXTURE_USAGE_SHADER_READ | GPU_TEXTURE_USAGE_ATTACHMENT;
      cursor_snap.overlay_texture = GPU_texture_create_2d(
          "cursor_snap_overaly", size, size, 1, gpu::TextureFormat::UNORM_8, usage, nullptr);
      GPU_texture_update(cursor_snap.overlay_texture, GPU_DATA_UBYTE, buffer);

      GPU_texture_swizzle_set(cursor_snap.overlay_texture, "rrrr");
    }

    if (init) {
      GPU_texture_update(cursor_snap.overlay_texture, GPU_DATA_UBYTE, buffer);
    }

    if (buffer) {
      MEM_delete(buffer);
    }
  }
  else {
    size = cursor_snap.size;
  }

  cursor_snap.curve_preset = br->curve_distance_falloff_preset;
  cursor_snap.texture_clip_shape = br->texture_clip_shape;
  BKE_paint_reset_overlay_invalid(PAINT_OVERLAY_INVALID_CURVE);

  return 1;
}

/* Shared helpers for the 2D and 3D texture overlay drawing paths. Keeping these in one place
 * ensures both paths agree on which slots are drawable, how the overlay is tinted, and how the
 * texture is sampled. */

/**
 * Whether the texture overlay for the given slot should be drawn at all.
 * \param allow_area: selects which drawing path is asking. #MTEX_MAP_MODE_AREA is surface-aligned
 * and only ever drawn by the 3D path; View/Tiled/Stencil project in screen space and are only ever
 * drawn by the 2D path. Each map mode belongs to exactly one path so the overlay is never drawn
 * twice for the same slot.
 */
static bool paint_tex_overlay_should_draw(const Brush *brush,
                                          const MTex *mtex,
                                          const PaintMode mode,
                                          bool primary,
                                          bool allow_area,
                                          bool ignore_overlay_toggle = false,
                                          bool has_material_source = false)
{
  /* Non-draw image tools (clone, smear, soften...) don't use the primary texture. */
  if (mode == PaintMode::Texture3D && primary &&
      brush->image_brush_type != IMAGE_PAINT_BRUSH_TYPE_DRAW)
  {
    return false;
  }
  if (!mtex->tex && !has_material_source) {
    return false;
  }
  if (mtex->brush_map_mode == MTEX_MAP_MODE_STENCIL) {
    return !allow_area;
  }
  const bool valid = ignore_overlay_toggle || paint_tex_overlay_flag_enabled(*brush, primary);
  if (!valid) {
    return false;
  }
  if (ELEM(mtex->brush_map_mode, MTEX_MAP_MODE_VIEW, MTEX_MAP_MODE_TILED)) {
    return !allow_area;
  }
  return allow_area && mtex->brush_map_mode == MTEX_MAP_MODE_AREA;
}

/** Whether the stroke places its texture with the Material Paint shared source mapping. */
static bool paint_cursor_is_material_paint(const PaintCursorContext &pcontext)
{
  const Brush &brush = *pcontext.brush;
  if (brush.material_paint == nullptr || pcontext.scene == nullptr ||
      pcontext.scene->toolsettings == nullptr)
  {
    return false;
  }
  const PaintModeSettings &paint_mode_settings = pcontext.scene->toolsettings->paint_mode;
  if (pcontext.mode == PaintMode::Texture2D) {
    /* The Image Editor paints channel sources on the Material canvas alone
     * (#paint_2d_new_stroke). */
    return paint_mode_settings.canvas_source == PAINT_CANVAS_SOURCE_MATERIAL;
  }
  return pcontext.mode == PaintMode::Sculpt &&
         ELEM(brush.sculpt_brush_type,
              SCULPT_BRUSH_TYPE_PAINT,
              SCULPT_BRUSH_TYPE_ERASE) &&
         ELEM(paint_mode_settings.canvas_source,
              PAINT_CANVAS_SOURCE_MATERIAL_PAINT,
              PAINT_CANVAS_SOURCE_MATERIAL);
}

const MTex &paint_cursor_placement_mtex(const PaintCursorContext &pcontext)
{
  if (pcontext.material_preview_mtex) {
    return *pcontext.material_preview_mtex;
  }
  /* The preview can be hidden (e.g. idle View mapping in Sculpt) while the stroke still places
   * the texture with the shared mapping. */
  if (paint_cursor_is_material_paint(pcontext)) {
    return pcontext.brush->material_paint->shared_source_mapping;
  }
  return pcontext.brush->mtex;
}

/** Whether a surface-aligned (Area) texture overlay has to be drawn by the 3D cursor path. */
static bool paint_cursor_has_area_tex_overlay(const PaintCursorContext &pcontext)
{
  const Brush *brush = pcontext.brush;
  if (pcontext.material_preview_mtex) {
    /* The preview owns the primary slot; its mapping alone decides whether the primary needs the
     * 3D path, but the Mask is a separate layer and may still be Area-mapped. */
    return pcontext.material_preview_mtex->brush_map_mode == MTEX_MAP_MODE_AREA ||
           paint_tex_overlay_should_draw(brush, &brush->mask_mtex, pcontext.mode, false, true);
  }
  return paint_tex_overlay_should_draw(brush, &brush->mtex, pcontext.mode, true, true) ||
         paint_tex_overlay_should_draw(brush, &brush->mask_mtex, pcontext.mode, false, true);
}

/**
 * Tint applied to the overlay quad. Grayscale (mask) overlays use the user's overlay color; the
 * colored primary texture stays white. Alpha encodes the configured overlay opacity.
 */
static void paint_tex_overlay_resolve_color(bool col, int overlay_alpha, float r_color[4])
{
  copy_v4_fl(r_color, 1.0f);
  if (!col) {
    copy_v3_v3(r_color, U.sculpt_paint_overlay_col);
  }
  mul_v4_fl(r_color, overlay_alpha * 0.01f);
}

/** View/Area modes clamp to a transparent border; tiled/stencil repeat. */
static GPUSamplerExtendMode paint_tex_overlay_extend_mode(int brush_map_mode)
{
  return ELEM(brush_map_mode, MTEX_MAP_MODE_VIEW, MTEX_MAP_MODE_AREA) ?
             GPU_SAMPLER_EXTEND_MODE_CLAMP_TO_BORDER :
             GPU_SAMPLER_EXTEND_MODE_REPEAT;
}

/* Draw an overlay that shows what effect the brush's texture will
 * have on brush strength. */
static bool paint_draw_tex_overlay(Paint *paint,
                                   Brush *brush,
                                   ViewContext *vc,
                                   int x,
                                   int y,
                                   float zoom,
                                   const PaintMode mode,
                                   bool col,
                                   bool primary,
                                   const MTex *mtex_override = nullptr,
                                   const ed::material_bake::MaterialSourcePreview *material_source = nullptr,
                                   const OverlayTexelMode &texel_mode = OverlayTexelMode(),
                                   const int preview_channel_index = -1)
{
  rctf quad;
  /* Check for overlay mode. */

  const MTex *mtex = mtex_override ? mtex_override :
                     (primary)     ? &brush->mtex :
                                     &brush->mask_mtex;
  int overlay_alpha = paint_tex_overlay_alpha_get(*brush, primary);

  /* A material paint channel preview must not be gated by the brush's own texture-overlay toggle:
   * the user needs to see it to position the pattern, the same way Stencil mode itself already
   * ignores this toggle below. The 2D path does not handle surface-aligned Area mode -- that is the
   * 3D path's job (see #paint_draw_tex_overlay_3d / #paint_tex_overlay_should_draw). */
  const bool valid = mtex_override ? true : paint_tex_overlay_flag_enabled(*brush, primary);

  if (mode == PaintMode::Texture3D) {
    if (primary && brush->image_brush_type != IMAGE_PAINT_BRUSH_TYPE_DRAW) {
      /* All non-draw tools don't use the primary texture (clone, smear, soften.. etc). */
      return false;
    }
  }

  /* A Material source stands in for the #Tex: in Source Mode: Material the channel has none, and
   * its pixels come from the bake instead. */
  const bool has_pixels = mtex->tex != nullptr ||
                          (material_source != nullptr && material_source->usable);
  const bool map_mode_drawable = (mtex->brush_map_mode == MTEX_MAP_MODE_STENCIL) ||
                                 (valid &&
                                  ELEM(mtex->brush_map_mode,
                                       MTEX_MAP_MODE_VIEW,
                                       MTEX_MAP_MODE_TILED));
  if (mtex_override != nullptr) {
  }
  if (!has_pixels || !map_mode_drawable) {
    return false;
  }

  bke::PaintRuntime *paint_runtime = paint->runtime;
  if (load_tex(paint,
               brush,
               vc,
               zoom,
               col,
               primary,
               mtex_override,
               material_source,
               texel_mode,
               preview_channel_index))
  {
    GPU_color_mask(true, true, true, true);
    GPU_depth_test(GPU_DEPTH_NONE);

    if (mtex->brush_map_mode == MTEX_MAP_MODE_VIEW) {
      GPU_matrix_push();

      float center[2] = {
          paint_runtime->draw_anchored ? paint_runtime->anchored_initial_mouse[0] : x,
          paint_runtime->draw_anchored ? paint_runtime->anchored_initial_mouse[1] : y,
      };

      /* Brush rotation. */
      GPU_matrix_translate_2fv(center);
      float rotation = primary ? paint_runtime->brush_rotation : paint_runtime->brush_rotation_sec;
      if (paint_tex_overlay_rect_clip(*brush, *mtex)) {
        rotation += mtex->rot;
      }
      GPU_matrix_rotate_2d(RAD2DEGF(rotation));
      GPU_matrix_translate_2f(-center[0], -center[1]);

      /* Scale based on tablet pressure. */
      if (primary && paint_runtime->stroke_active && BKE_brush_use_size_pressure(brush)) {
        const float scale = paint_runtime->size_pressure_value;
        GPU_matrix_translate_2fv(center);
        GPU_matrix_scale_2f(scale, scale);
        GPU_matrix_translate_2f(-center[0], -center[1]);
      }

      if (paint_runtime->draw_anchored) {
        quad.xmin = center[0] - paint_runtime->anchored_size;
        quad.ymin = center[1] - paint_runtime->anchored_size;
        quad.xmax = center[0] + paint_runtime->anchored_size;
        quad.ymax = center[1] + paint_runtime->anchored_size;
      }
      else {
        const int radius = BKE_brush_radius_get(paint, brush) * zoom;
        quad.xmin = center[0] - radius;
        quad.ymin = center[1] - radius;
        quad.xmax = center[0] + radius;
        quad.ymax = center[1] + radius;
      }
    }
    else if (mtex->brush_map_mode == MTEX_MAP_MODE_TILED) {
      quad.xmin = 0;
      quad.ymin = 0;
      quad.xmax = BLI_rcti_size_x(&vc->region->winrct);
      quad.ymax = BLI_rcti_size_y(&vc->region->winrct);
    }
    /* Stencil code goes here. */
    else {
      if (primary) {
        quad.xmin = -brush->stencil_dimension[0];
        quad.ymin = -brush->stencil_dimension[1];
        quad.xmax = brush->stencil_dimension[0];
        quad.ymax = brush->stencil_dimension[1];
      }
      else {
        quad.xmin = -brush->mask_stencil_dimension[0];
        quad.ymin = -brush->mask_stencil_dimension[1];
        quad.xmax = brush->mask_stencil_dimension[0];
        quad.ymax = brush->mask_stencil_dimension[1];
      }
      GPU_matrix_push();
      if (primary) {
        GPU_matrix_translate_2fv(brush->stencil_pos);
      }
      else {
        GPU_matrix_translate_2fv(brush->mask_stencil_pos);
      }
      GPU_matrix_rotate_2d(RAD2DEGF(mtex->rot));
    }

    /* Set quad color. Colored overlay does not get blending. */
    GPUVertFormat *format = immVertexFormat();
    uint pos = GPU_vertformat_attr_add(format, "pos", gpu::VertAttrType::SFLOAT_32_32);
    uint texCoord = GPU_vertformat_attr_add(format, "texCoord", gpu::VertAttrType::SFLOAT_32_32);

    /* Premultiplied alpha blending. */
    GPU_blend(GPU_BLEND_ALPHA_PREMULT);

    immBindBuiltinProgram(GPU_SHADER_3D_IMAGE_COLOR);

    float final_color[4];
    paint_tex_overlay_resolve_color(col, overlay_alpha, final_color);
    if (primary && col && brush->sculpt_brush_type == SCULPT_BRUSH_TYPE_ERASE) {
      /* The erase mask is cached without the Strength so changing it does not rebuild the
       * texture; the Strength caps the erase per stroke, so show it as overlay intensity. The
       * texture is premultiplied, so scaling the whole color scales coverage and rgb alike. */
      mul_v4_fl(final_color, clamp_f(BKE_brush_alpha_get(paint, brush), 0.0f, 1.0f));
    }
    immUniformColor4fv(final_color);

    gpu::Texture *texture = (primary) ? primary_snap.overlay_texture :
                                        secondary_snap.overlay_texture;

    const GPUSamplerExtendMode extend_mode = paint_tex_overlay_extend_mode(mtex->brush_map_mode);
    immBindTextureSampler(
        "image", texture, {GPU_SAMPLER_FILTERING_LINEAR, extend_mode, extend_mode});

    /* Draw textured quad. */
    immBegin(GPU_PRIM_TRI_FAN, 4);
    immAttr2f(texCoord, 0.0f, 0.0f);
    immVertex2f(pos, quad.xmin, quad.ymin);
    immAttr2f(texCoord, 1.0f, 0.0f);
    immVertex2f(pos, quad.xmax, quad.ymin);
    immAttr2f(texCoord, 1.0f, 1.0f);
    immVertex2f(pos, quad.xmax, quad.ymax);
    immAttr2f(texCoord, 0.0f, 1.0f);
    immVertex2f(pos, quad.xmin, quad.ymax);
    immEnd();

    immUnbindProgram();

    GPU_texture_unbind(texture);

    if (ELEM(mtex->brush_map_mode, MTEX_MAP_MODE_STENCIL, MTEX_MAP_MODE_VIEW)) {
      GPU_matrix_pop();
    }
  }
  return true;
}

/* Draw an overlay that shows what effect the brush's texture will
 * have on brush strength. */
static bool paint_draw_cursor_overlay(
    Paint *paint, Brush *brush, const MTex &placement_mtex, int x, int y, float zoom)
{
  rctf quad;
  /* Check for overlay mode. */

  if (!(brush->overlay_flags & BRUSH_OVERLAY_CURSOR)) {
    return false;
  }

  if (load_tex_cursor(paint, brush, zoom)) {
    bool do_pop = false;
    float center[2];

    GPU_color_mask(true, true, true, true);
    GPU_depth_test(GPU_DEPTH_NONE);

    bke::PaintRuntime *paint_runtime = paint->runtime;
    if (paint_runtime->draw_anchored) {
      copy_v2_v2(center, paint_runtime->anchored_initial_mouse);
      quad.xmin = paint_runtime->anchored_initial_mouse[0] - paint_runtime->anchored_size;
      quad.ymin = paint_runtime->anchored_initial_mouse[1] - paint_runtime->anchored_size;
      quad.xmax = paint_runtime->anchored_initial_mouse[0] + paint_runtime->anchored_size;
      quad.ymax = paint_runtime->anchored_initial_mouse[1] + paint_runtime->anchored_size;
    }
    else {
      const int radius = BKE_brush_radius_get(paint, brush) * zoom;
      center[0] = x;
      center[1] = y;

      quad.xmin = x - radius;
      quad.ymin = y - radius;
      quad.xmax = x + radius;
      quad.ymax = y + radius;
    }

    /* Scale based on tablet pressure. A rectangular falloff also follows the texture placement
     * angle, so the shape stays aligned with the rotated texture overlay. The falloff buffer stays
     * axis-aligned (#load_tex_cursor_task_cb); the rotation is applied to the quad. */
    const bool use_pressure = paint_runtime->stroke_active && BKE_brush_use_size_pressure(brush);
    const bool rotate_rect = brush->texture_clip_shape == BRUSH_TEXTURE_CLIP_RECTANGLE;
    if (use_pressure || rotate_rect) {
      do_pop = true;
      GPU_matrix_push();
      GPU_matrix_translate_2fv(center);
      if (use_pressure) {
        GPU_matrix_scale_1f(paint_runtime->size_pressure_value);
      }
      if (rotate_rect) {
        GPU_matrix_rotate_2d(RAD2DEGF(paint_runtime->brush_rotation + placement_mtex.rot));
      }
      GPU_matrix_translate_2f(-center[0], -center[1]);
    }

    GPUVertFormat *format = immVertexFormat();
    uint pos = GPU_vertformat_attr_add(format, "pos", gpu::VertAttrType::SFLOAT_32_32);
    uint texCoord = GPU_vertformat_attr_add(format, "texCoord", gpu::VertAttrType::SFLOAT_32_32);

    GPU_blend(GPU_BLEND_ALPHA_PREMULT);

    immBindBuiltinProgram(GPU_SHADER_3D_IMAGE_COLOR);

    float final_color[4] = {UNPACK3(U.sculpt_paint_overlay_col), 1.0f};
    mul_v4_fl(final_color, brush->cursor_overlay_alpha * 0.01f);
    immUniformColor4fv(final_color);

    /* Draw textured quad. */
    immBindTextureSampler("image",
                          cursor_snap.overlay_texture,
                          {GPU_SAMPLER_FILTERING_LINEAR,
                           GPU_SAMPLER_EXTEND_MODE_CLAMP_TO_BORDER,
                           GPU_SAMPLER_EXTEND_MODE_CLAMP_TO_BORDER});

    immBegin(GPU_PRIM_TRI_FAN, 4);
    immAttr2f(texCoord, 0.0f, 0.0f);
    immVertex2f(pos, quad.xmin, quad.ymin);
    immAttr2f(texCoord, 1.0f, 0.0f);
    immVertex2f(pos, quad.xmax, quad.ymin);
    immAttr2f(texCoord, 1.0f, 1.0f);
    immVertex2f(pos, quad.xmax, quad.ymax);
    immAttr2f(texCoord, 0.0f, 1.0f);
    immVertex2f(pos, quad.xmin, quad.ymax);
    immEnd();

    GPU_texture_unbind(cursor_snap.overlay_texture);

    immUnbindProgram();

    if (do_pop) {
      GPU_matrix_pop();
    }
  }
  return true;
}

static bool paint_draw_alpha_overlay(Paint *paint,
                                     Brush *brush,
                                     ViewContext *vc,
                                     int x,
                                     int y,
                                     float zoom,
                                     PaintMode mode,
                                     const MTex &placement_mtex,
                                     const MTex *material_preview_mtex = nullptr,
                                     const ed::material_bake::MaterialSourcePreview *material_source = nullptr,
                                     const OverlayTexelMode &texel_mode = OverlayTexelMode(),
                                     const int preview_channel_index = -1)
{
  /* Color means that primary brush texture is colored and secondary is used for alpha/mask
   * control. A material paint channel preview is always colored: it previews the actual pattern
   * the user is about to paint, not a strength falloff. A Mask source preview also takes this
   * path, but #load_tex_task_cb_ex turns its texels into grayscale coverage. */
  bool col = material_preview_mtex != nullptr ||
             ELEM(mode, PaintMode::Texture3D, PaintMode::Texture2D, PaintMode::Vertex);

  bool alpha_overlay_active = false;

  ePaintOverlayControlFlags flags = BKE_paint_get_overlay_flags();
  GPUBlend blend_state = GPU_blend_get();
  GPUDepthTest depth_test = GPU_depth_test_get();

  /* Translate to region. */
  GPU_matrix_push();
  GPU_matrix_translate_2f(vc->region->winrct.xmin, vc->region->winrct.ymin);
  x -= vc->region->winrct.xmin;
  y -= vc->region->winrct.ymin;

  /* Colored overlay should be drawn separately. */
  if (col) {
    if (!(flags & PAINT_OVERLAY_OVERRIDE_PRIMARY)) {
      alpha_overlay_active = paint_draw_tex_overlay(paint,
                                                    brush,
                                                    vc,
                                                    x,
                                                    y,
                                                    zoom,
                                                    mode,
                                                    true,
                                                    true,
                                                    material_preview_mtex,
                                                    material_source,
                                                    texel_mode,
                                                    /* The index names the channel of the material
                                                     * preview only; #load_tex ignores it for any
                                                     * other overlay. */
                                                    material_preview_mtex != nullptr ?
                                                        preview_channel_index :
                                                        -1);
    }
    /* A material preview replaces the primary texture, not the secondary Mask texture: both layers
     * must be shown when a Mask is assigned. */
    if (!(flags & PAINT_OVERLAY_OVERRIDE_SECONDARY)) {
      alpha_overlay_active = paint_draw_tex_overlay(
                                 paint, brush, vc, x, y, zoom, mode, false, false) ||
                             alpha_overlay_active;
    }
    if (!(flags & PAINT_OVERLAY_OVERRIDE_CURSOR)) {
      alpha_overlay_active = paint_draw_cursor_overlay(paint, brush, placement_mtex, x, y, zoom);
    }
  }
  else {
    if (!(flags & PAINT_OVERLAY_OVERRIDE_PRIMARY) && (mode != PaintMode::Weight)) {
      alpha_overlay_active = paint_draw_tex_overlay(
          paint, brush, vc, x, y, zoom, mode, false, true);
    }
    /* PBR Sculpt/Erase may have only the Mask assigned (the primary texture is optional), so the
     * secondary layer has to be drawn here as well. Plain Sculpt is excluded: there `mask_mtex` is
     * the legacy color texture, not a stroke mask, and the stock cursor never drew it in this
     * branch. The helper still gates on the brush's overlay switch and on a texture being present. */
    if (brush->material_paint != nullptr &&
        !(flags & PAINT_OVERLAY_OVERRIDE_SECONDARY))
    {
      alpha_overlay_active = paint_draw_tex_overlay(
                                 paint, brush, vc, x, y, zoom, mode, false, false) ||
                             alpha_overlay_active;
    }
    if (!(flags & PAINT_OVERLAY_OVERRIDE_CURSOR)) {
      alpha_overlay_active = paint_draw_cursor_overlay(paint, brush, placement_mtex, x, y, zoom);
    }
  }

  GPU_matrix_pop();
  GPU_blend(blend_state);
  GPU_depth_test(depth_test);

  /* #load_tex may refresh on this flag, but only #load_tex_cursor used to clear it. If the
   * cursor-curve overlay is off, the bit stuck and the color overlay resampled every frame. */
  BKE_paint_reset_overlay_invalid(PAINT_OVERLAY_INVALID_CURVE);

  return alpha_overlay_active;
}

/* paint_draw_curve_cursor and its helpers (paintcurve_theme_handle_color,
 * draw_handle_endpoint, draw_control_point, should_show_radius_handle,
 * draw_radius_handle, draw_bezier_handle_lines) were removed.
 * Replaced by the Overlay engine PaintCurveCursor (overlay_paint_curve_cursor.hh). */

static bool paint_use_2d_cursor(PaintMode mode)
{
  switch (mode) {
    case PaintMode::Sculpt:
    case PaintMode::Vertex:
    case PaintMode::Weight:
      return false;
    case PaintMode::Texture3D:
    case PaintMode::Texture2D:
    case PaintMode::VertexGPencil:
    case PaintMode::SculptGPencil:
    case PaintMode::WeightGPencil:
    case PaintMode::SculptCurves:
    case PaintMode::GPencil:
      return true;
    case PaintMode::Invalid:
      BLI_assert_unreachable();
  }
  return true;
}

static bool paint_cursor_context_init(bContext *C,
                                      const int2 &xy,
                                      const float2 &tilt,
                                      PaintCursorContext &pcontext)
{
  PRF_scope(ProfileCategory::Editor);
  ARegion *region = CTX_wm_region(C);
  if (region && region->regiontype != RGN_TYPE_WINDOW) {
    return false;
  }

  pcontext.region = region;
  pcontext.wm = CTX_wm_manager(C);
  pcontext.win = CTX_wm_window(C);
  pcontext.screen = CTX_wm_screen(C);
  pcontext.depsgraph = CTX_data_depsgraph_pointer(C);
  pcontext.scene = CTX_data_scene(C);
  pcontext.sima = CTX_wm_space_image(C);
  pcontext.object = CTX_data_active_object(C);
  pcontext.paint = BKE_paint_get_active_from_context(C);
  if (pcontext.paint == nullptr) {
    return false;
  }
  pcontext.ups = &pcontext.paint->unified_paint_settings;
  pcontext.brush = BKE_paint_brush(pcontext.paint);
  if (pcontext.brush == nullptr) {
    return false;
  }
  pcontext.mode = BKE_paintmode_get_active_from_context(C);
  if (pcontext.mode == PaintMode::Sculpt) {
    pcontext.sd = CTX_data_tool_settings(C)->sculpt;
  }

  /* The texture the brush overlay previews (PBR channel, Material bake, Mask Source, Erase
   * strength) is chosen by the providers in paint_cursor_preview.cc. */
  paint_cursor_material_preview_init(CTX_data_tool_settings(C)->paint_mode, pcontext);

  if (ELEM(pcontext.mode,
           PaintMode::Sculpt,
           PaintMode::Vertex,
           PaintMode::Weight,
           PaintMode::Texture3D))
  {
    pcontext.base = CTX_data_active_base(C);
  }

  pcontext.vc = ED_view3d_viewcontext_init(C, pcontext.depsgraph);

  const bke::PaintRuntime &paint_runtime = *pcontext.paint->runtime;
  pcontext.is_stroke_active = paint_runtime.stroke_active;

  /* If in sculpt mode, find the object under the cursor to display the cursor correctly.
   * Skipped while navigating: #paint_draw_cursor early-returns before any cursor geometry is
   * used, so raycasting every sculpt-mode object here would be pure per-redraw waste. */
  const bool is_navigating = pcontext.vc.rv3d && (pcontext.vc.rv3d->rflag & RV3D_NAVIGATING);
  if (pcontext.mode == PaintMode::Sculpt && !pcontext.is_stroke_active && !is_navigating) {
    float out[3];
    Object *hit_ob = nullptr;
    const float mval_fl[2] = {float(xy[0] - region->winrct.xmin),
                              float(xy[1] - region->winrct.ymin)};
    if (stroke_get_location_bvh(*pcontext.depsgraph,
                                pcontext.vc,
                                pcontext.sd,
                                pcontext.brush,
                                out,
                                mval_fl,
                                false,
                                &hit_ob))
    {
      if (hit_ob && hit_ob->runtime->sculpt_session) {
        pcontext.vc.obact = hit_ob;
        pcontext.object = hit_ob;
        pcontext.base = BKE_view_layer_base_find(pcontext.vc.view_layer, hit_ob);
      }
    }
  }

  /* Curve drawing is now handled by the PaintCurveCursor overlay. */
  if (paint_use_2d_cursor(pcontext.mode)) {
    pcontext.cursor_type = PaintCursorDrawingType::Cursor2D;
  }
  else {
    pcontext.cursor_type = PaintCursorDrawingType::Cursor3D;
  }

  pcontext.mval = xy;
  pcontext.translation = {float(xy[0]), float(xy[1])};
  pcontext.tilt = tilt;

  float zoomx, zoomy;
  get_imapaint_zoom(C, &zoomx, &zoomy);
  pcontext.zoomx = max_ff(zoomx, zoomy);
  pcontext.final_radius = (BKE_brush_radius_get(pcontext.paint, pcontext.brush) * zoomx);

  /* There is currently no way to check if the direction is inverted before starting the stroke,
   * so this does not reflect the state of the brush in the UI. */
  if (((!paint_runtime.draw_inverted) ^ ((pcontext.brush->flag & BRUSH_DIR_IN) == 0)) &&
      bke::brush::supports_secondary_cursor_color(*pcontext.brush))
  {
    pcontext.outline_col = float3(pcontext.brush->sub_col);
  }
  else {
    pcontext.outline_col = float3(pcontext.brush->add_col);
  }
  pcontext.outline_alpha = pcontext.brush->add_col[3];

  Object *active_object = pcontext.vc.obact;
  pcontext.ss = active_object ? active_object->runtime->sculpt_session : nullptr;

  if (pcontext.ss && pcontext.ss->draw_faded_cursor) {
    pcontext.outline_alpha = 0.3f;
    pcontext.outline_col = float3(0.8f);
  }

  const ScrArea *area = CTX_wm_area(C);
  pcontext.is_brush_active = paint_brush_tool_poll(area, region, pcontext.paint, pcontext.object);
  if (!pcontext.is_brush_active) {
    /* Use a default color for tools that are not brushes. */
    pcontext.outline_alpha = 0.8f;
    pcontext.outline_col = float3(0.8f);
  }

  return true;
}

static void paint_update_mouse_cursor(PaintCursorContext &pcontext)
{
  if (pcontext.win->grabcursor != 0 || pcontext.win->modalcursor != 0) {
    /* Don't set the cursor while it's grabbed, since this will show the cursor when interacting
     * with the UI (dragging a number button for example), see: #102792.
     * And don't overwrite a modal cursor, allowing modal operators to set a cursor temporarily. */
    return;
  }

  /* Don't set the cursor when a temporary popup is opened (e.g. a context menu, pie menu or
   * dialog), see: #137386. */
  if (!pcontext.screen->regionbase.is_empty() &&
      (BKE_screen_find_region_type(pcontext.screen, RGN_TYPE_TEMPORARY) != nullptr))
  {
    return;
  }

  /* Don't override eyedropper cursor for face sets color sampling. */
  if (pcontext.mode == PaintMode::Sculpt && pcontext.brush != nullptr &&
      pcontext.brush->sculpt_brush_type == SCULPT_BRUSH_TYPE_DRAW_FACE_SETS)
  {
    const wmEvent *event_state = pcontext.win->runtime->eventstate;
    if (event_state && (event_state->modifier & KM_CTRL)) {
      return;
    }
  }

  if (ELEM(pcontext.mode, PaintMode::GPencil, PaintMode::VertexGPencil)) {
    WM_cursor_set(pcontext.win, WM_CURSOR_DOT);
  }
  else {
    /* Don't use paint cursor when overlapping with the size circle. */
    const int brush_size = BKE_brush_size_get(pcontext.paint, pcontext.brush);
    const bool small = brush_size < 28 && brush_size > 12;
    WM_cursor_set(pcontext.win, small ? WM_CURSOR_DOT : WM_CURSOR_PAINT);
  }
}

static void paint_draw_2D_view_brush_cursor_outline(const PaintCursorContext &pcontext,
                                                    const float radius,
                                                    const float alpha)
{
  immUniformColor3fvAlpha(pcontext.outline_col, alpha);

  if (pcontext.brush->texture_clip_shape != BRUSH_TEXTURE_CLIP_RECTANGLE) {
    imm_draw_circle_wire_2d(pcontext.pos,
                            pcontext.translation[0],
                            pcontext.translation[1],
                            radius,
                            40);
    return;
  }

  const bke::PaintRuntime &paint_runtime = *pcontext.paint->runtime;
  GPU_matrix_push();
  GPU_matrix_translate_2fv(pcontext.translation);
  GPU_matrix_rotate_2d(
      RAD2DEGF(paint_runtime.brush_rotation + paint_cursor_placement_mtex(pcontext).rot));

  immBegin(GPU_PRIM_LINE_LOOP, 4);
  immVertex2f(pcontext.pos, -radius, -radius);
  immVertex2f(pcontext.pos, radius, -radius);
  immVertex2f(pcontext.pos, radius, radius);
  immVertex2f(pcontext.pos, -radius, radius);
  immEnd();

  GPU_matrix_pop();
}

static void paint_draw_2D_view_brush_cursor_default(PaintCursorContext &pcontext)
{
  const bke::PaintRuntime *paint_runtime = pcontext.paint->runtime;

  /* Draw brush outline. */
  if (paint_runtime->stroke_active && BKE_brush_use_size_pressure(pcontext.brush)) {
    paint_draw_2D_view_brush_cursor_outline(
        pcontext, pcontext.final_radius * paint_runtime->size_pressure_value, pcontext.outline_alpha);
    /* Outer at half alpha. */
    paint_draw_2D_view_brush_cursor_outline(
        pcontext, pcontext.final_radius, pcontext.outline_alpha * 0.5f);
  }
  else {
    paint_draw_2D_view_brush_cursor_outline(
        pcontext, pcontext.final_radius, pcontext.outline_alpha);
  }

  GPU_line_width(1.0f);

  /* Clone Stamp source marker (Image Editor): the dashed outline at the spot the stamp reads
   * from, for a CLONE brush with a set 2D source. Same unbind/restore pattern as the Texture3D
   * marker path above. */
  if (pcontext.mode == PaintMode::Texture2D && pcontext.region != nullptr &&
      pcontext.brush != nullptr && pcontext.brush->image_brush_type == IMAGE_PAINT_BRUSH_TYPE_CLONE &&
      pcontext.scene != nullptr &&
      ed::sculpt_paint::clone::clone_2d_source_get(pcontext.scene->toolsettings->imapaint)
          .has_value())
  {
    /* #pcontext.translation is window-absolute; the view2d conversion takes region pixels. */
    const float region_x = pcontext.translation[0] - float(pcontext.region->winrct.xmin);
    const float region_y = pcontext.translation[1] - float(pcontext.region->winrct.ymin);
    float cursor_uv[2];
    ui::view2d_region_to_view(
        &pcontext.region->v2d, region_x, region_y, &cursor_uv[0], &cursor_uv[1]);
    int2 canvas_size(0);
    if (pcontext.sima != nullptr && pcontext.sima->image != nullptr) {
      BKE_image_get_size(pcontext.sima->image, nullptr, &canvas_size[0], &canvas_size[1]);
    }
    immUnbindProgram();
    ed::sculpt_paint::clone::clone_2d_draw_source_cursor(pcontext.scene->toolsettings->imapaint,
                                                         *pcontext.paint,
                                                         *pcontext.brush,
                                                         *pcontext.region,
                                                         canvas_size,
                                                         float2(cursor_uv[0], cursor_uv[1]),
                                                         pcontext.final_radius);
    /* Restore what the caller's teardown expects to still be bound. */
    pcontext.pos = GPU_vertformat_attr_add(
        immVertexFormat(), "pos", gpu::VertAttrType::SFLOAT_32_32);
    immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);
  }
}

static void paint_draw_2D_view_brush_cursor(PaintCursorContext &pcontext)
{
  PRF_scope(ProfileCategory::Draw);
  switch (pcontext.mode) {
    case PaintMode::GPencil:
    case PaintMode::VertexGPencil:
      grease_pencil_cursor_draw(pcontext);
      break;
    default:
      paint_draw_2D_view_brush_cursor_default(pcontext);
  }
}

static void paint_draw_legacy_3D_view_brush_cursor(PaintCursorContext &pcontext)
{
  PRF_scope(ProfileCategory::Draw);
  GPU_line_width(1.0f);
  immUniformColor3fvAlpha(pcontext.outline_col, pcontext.outline_alpha);
  imm_draw_circle_wire_3d(
      pcontext.pos, pcontext.translation[0], pcontext.translation[1], pcontext.final_radius, 40);
}

static void paint_cursor_draw_3D_view_brush_cursor(PaintCursorContext &pcontext)
{
  BLI_assert(ELEM(pcontext.mode,
                  PaintMode::Sculpt,
                  PaintMode::Vertex,
                  PaintMode::Weight,
                  PaintMode::Texture3D));
  /* These paint tools are not using the SculptSession, so they need to use the default 2D brush
   * cursor in the 3D view. */
  if (pcontext.mode == PaintMode::Texture3D) {
    paint_draw_legacy_3D_view_brush_cursor(pcontext);
    /* PBR Clone source marker: no-op unless CLONE brush + source set + shown. Unlike the sculpt
     * cursor, this path never sets up a 3D view stage, so the marker has to bring its own: it is
     * drawn on the surface in object space, which needs the view projection and the object matrix
     * on the stack, plus a 3-component position attribute the legacy 2D cursor above does not
     * bind. */
    if (pcontext.brush != nullptr &&
        pcontext.brush->image_brush_type == IMAGE_PAINT_BRUSH_TYPE_CLONE &&
        pcontext.paint != nullptr && pcontext.object != nullptr && pcontext.region != nullptr &&
        pcontext.vc.v3d != nullptr)
    {
      const ed::sculpt_paint::clone::CloneSourcePoint *source =
          ed::sculpt_paint::clone::clone_source_point_get(pcontext.object);
      if (source != nullptr) {
        immUnbindProgram();
        GPU_matrix_push_projection();
        ED_view3d_draw_setup_view(pcontext.wm,
                                  pcontext.win,
                                  pcontext.depsgraph,
                                  pcontext.scene,
                                  pcontext.region,
                                  pcontext.vc.v3d,
                                  nullptr,
                                  nullptr,
                                  nullptr);
        GPU_matrix_push();
        GPU_matrix_mul(pcontext.object->object_to_world().ptr());

        const uint pos = GPU_vertformat_attr_add(
            immVertexFormat(), "pos", gpu::VertAttrType::SFLOAT_32_32_32);
        ed::sculpt_paint::clone::clone_dashed_program_bind();
        /* This path has no surface hit under the cursor, so Relative cannot slide the marker
         * here; it stays at the picked point until the sculpt cursor draws it. */
        ed::sculpt_paint::clone::clone_draw_source_cursor(
            source, pos, nullptr, pcontext.vc, *pcontext.paint, *pcontext.brush);
        immUnbindProgram();

        GPU_matrix_pop();
        GPU_matrix_pop_projection();

        /* Restore what #paint_cursor_setup_2D_drawing left bound, since the caller's teardown
         * unbinds a program it expects to still be there. */
        pcontext.pos = GPU_vertformat_attr_add(
            immVertexFormat(), "pos", gpu::VertAttrType::SFLOAT_32_32);
        immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);
      }
    }
    return;
  }

  if (!pcontext.ss) {
    return;
  }

  mesh_cursor_update_and_init(pcontext);

  /* Before the branch, so the clone source markers are drawn whichever cursor path follows --
   * it matters most DURING a stroke, which is exactly when the inactive path does not run. */
  mesh_cursor_clone_source_draw(pcontext);
  mesh_cursor_clone_mesh_source_draw(pcontext);

  if (pcontext.is_stroke_active) {
    mesh_cursor_active_draw(pcontext);
  }
  else {
    const Brush &brush = *pcontext.brush;
    /* 2D falloff (tube) is better represented with the default 2D cursor,
     * there is no need to draw anything else.
     * Rectangle clip shape uses the 3D surface-aligned cursor path so that
     * the rectangular outline is drawn in the brush-local XY plane (matching
     * the brush_local_mat used for texture sampling and bounds testing). */
    if (brush.falloff_shape == PAINT_FALLOFF_SHAPE_TUBE) {
      paint_draw_legacy_3D_view_brush_cursor(pcontext);
      return;
    }
    /* A 2D overlay already shows the brush size, so the legacy circle is enough, unless a
     * surface-aligned (Area) texture overlay still has to be drawn by the 3D path below. */
    if (pcontext.alpha_overlay_drawn && brush.texture_clip_shape != BRUSH_TEXTURE_CLIP_RECTANGLE &&
        !paint_cursor_has_area_tex_overlay(pcontext))
    {
      paint_draw_legacy_3D_view_brush_cursor(pcontext);
      return;
    }

    mesh_cursor_inactive_draw(pcontext);
  }
}

static bool paint_cursor_is_3d_view_navigating(const PaintCursorContext &pcontext)
{
  const ViewContext *vc = &pcontext.vc;
  return vc->rv3d && (vc->rv3d->rflag & RV3D_NAVIGATING);
}

static bool paint_cursor_is_brush_cursor_enabled(const PaintCursorContext &pcontext)
{
  if (pcontext.paint->flags & PAINT_SHOW_BRUSH) {
    if (ELEM(pcontext.mode, PaintMode::Texture2D, PaintMode::Texture3D) &&
        pcontext.brush->image_brush_type == IMAGE_PAINT_BRUSH_TYPE_FILL)
    {
      return false;
    }
    return true;
  }
  return false;
}

static void paint_cursor_update_rake_rotation(PaintCursorContext &pcontext)
{
  PRF_scope(ProfileCategory::Editor);
  /* Don't calculate rake angles while a stroke is active because the rake variables are global
   * and we may get interference with the stroke itself.
   * For line strokes, such interference is visible. */
  const bke::PaintRuntime *paint_runtime = pcontext.paint->runtime;
  if (!paint_runtime->stroke_active) {
    paint_calculate_rake_rotation(
        *pcontext.paint, *pcontext.brush, pcontext.translation, pcontext.mode, true);
  }
}

static void paint_cursor_check_and_draw_alpha_overlays(PaintCursorContext &pcontext)
{
  PRF_scope(ProfileCategory::Draw);
  pcontext.alpha_overlay_drawn =
      pcontext.is_brush_active &&
      paint_draw_alpha_overlay(
          pcontext.paint,
          pcontext.brush,
          &pcontext.vc,
          pcontext.mval.x,
          pcontext.mval.y,
          pcontext.zoomx,
          pcontext.mode,
          paint_cursor_placement_mtex(pcontext),
          pcontext.material_preview_mtex,
          pcontext.material_preview_source.usable ? &pcontext.material_preview_source : nullptr,
          pcontext.material_preview_texel,
          pcontext.material_preview_channel_index);
}

static void paint_cursor_update_anchored_location(PaintCursorContext &pcontext)
{
  bke::PaintRuntime *paint_runtime = pcontext.paint->runtime;
  if (paint_runtime->draw_anchored) {
    pcontext.final_radius = paint_runtime->anchored_size;
    pcontext.translation = {
        paint_runtime->anchored_initial_mouse[0] + pcontext.region->winrct.xmin,
        paint_runtime->anchored_initial_mouse[1] + pcontext.region->winrct.ymin};
  }
}

static void paint_cursor_setup_2D_drawing(PaintCursorContext &pcontext)
{
  GPU_line_width(2.0f);
  GPU_blend(GPU_BLEND_ALPHA);
  GPU_line_smooth(true);
  pcontext.pos = GPU_vertformat_attr_add(
      immVertexFormat(), "pos", gpu::VertAttrType::SFLOAT_32_32);
  immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);
}

static void paint_cursor_setup_3D_drawing(PaintCursorContext &pcontext)
{
  GPU_line_width(2.0f);
  GPU_blend(GPU_BLEND_ALPHA);
  GPU_line_smooth(true);
  pcontext.pos = GPU_vertformat_attr_add(
      immVertexFormat(), "pos", gpu::VertAttrType::SFLOAT_32_32_32);
  immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);
}

static void paint_cursor_restore_drawing_state()
{
  immUnbindProgram();
  GPU_blend(GPU_BLEND_NONE);
  GPU_line_smooth(false);
}

/**
 * Keep the bake of the brush's source material current.
 *
 * Driven from the cursor rather than from a notifier because the bake key is derived from the
 * material's node trees: comparing it is what makes an edit anywhere in that graph -- including
 * inside a nested node group, which propagates no notifier of its own -- pick itself up. The
 * properties that select which bake is wanted do kick one off directly, from RNA; this is the
 * backstop for everything that changes the material's content instead.
 *
 * Rate limited because that comparison is not free: building the key walks every node of every
 * group the material reaches and ensures their topology caches. A cursor redraws on every mouse
 * move, and a bake takes seconds, so noticing an edit a fraction of a second late costs nothing
 * while doing the walk hundreds of times a second on a heavy graph is a visible drag on the one
 * path that has to stay responsive.
 */
static void paint_cursor_ensure_material_source_bake(const bContext &C,
                                                     const PaintCursorContext &pcontext)
{
  if (pcontext.brush == nullptr || pcontext.brush->material_paint == nullptr) {
    return;
  }
  BrushMaterialPaint &brush_paint = *pcontext.brush->material_paint;
  if (brush_paint.source_mode != BRUSH_MATERIAL_PAINT_SOURCE_MATERIAL) {
    return;
  }
  const bool layer_source =
      brush_paint.material_source_kind == BRUSH_MATERIAL_PAINT_MATERIAL_SOURCE_LAYER;
  if (layer_source ? brush_paint.source_layer_owner == nullptr :
                     brush_paint.source_material == nullptr)
  {
    return;
  }
  /* Never mid-stroke. A bake is a full EEVEE render competing with the stroke for the GPU, and
   * when the source material samples the very image being painted -- which #image_changed marks
   * stale on every dab -- starting one per stroke would mean baking continuously while the user
   * paints. The stroke keeps the bake it was handed at its start regardless, so there is nothing
   * to gain from rebaking before it ends. */
  if (pcontext.paint != nullptr && pcontext.paint->runtime->stroke_active) {
    return;
  }

  /* Main thread only, so a plain static is enough. */
  constexpr double check_interval_seconds = 0.25;
  static double last_check_seconds = 0.0;
  const double now_seconds = BLI_time_now_seconds();
  if (now_seconds - last_check_seconds < check_interval_seconds) {
    return;
  }
  last_check_seconds = now_seconds;

  if (layer_source) {
    ed::brush_layer_source::brush_layer_source_bake_ensure(C, *pcontext.brush);
    return;
  }
  ed::material_bake::material_source_bake_ensure(
      C, *brush_paint.source_material, brush_paint.source_bake_size);
}

/**
 * Keep the bakes of the brush's Curve Patch Material slots current: the same backstop as
 * #paint_cursor_ensure_material_source_bake, for the materials the texture list stamps from. Never
 * mid-stroke, and rate limited for the same reasons; the properties that pick a slot's material
 * start a bake directly from RNA.
 */
static void paint_cursor_ensure_curve_patch_slot_bakes(const bContext &C,
                                                       const PaintCursorContext &pcontext)
{
  if (pcontext.brush == nullptr || pcontext.brush->curve_patch.stamp_texture_source !=
                                       BRUSH_CURVE_PATCH_TEX_MULTI)
  {
    return;
  }
  if (pcontext.paint != nullptr && pcontext.paint->runtime->stroke_active) {
    return;
  }
  ED_paint_curve_patch_slot_bakes_ensure(C, *pcontext.brush);
}

/**
 * Dashed line from the end of the previous stroke to the cursor while Shift is held.
 *
 * Shift+click continues the previous stroke as a line, and the line itself is painted while the
 * cursor moves, so this is the hint that the mode is armed -- it is visible before the click that
 * starts the stroke, not only while it runs. Drawn in window space, like #paint_draw_line_cursor in
 * paint_stroke.cc (the paint-cursor pass leaves the window projection active).
 */
static void paint_cursor_draw_shift_line(PaintCursorContext &pcontext, const int2 &xy)
{
  if (pcontext.mode != PaintMode::Sculpt || pcontext.region == nullptr ||
      pcontext.paint == nullptr || pcontext.brush == nullptr || pcontext.win == nullptr)
  {
    return;
  }
  /* The modifier state of the last event is what the user is holding right now; there is no
   * "modifiers changed" callback, so the line appears with the next cursor redraw. */
  const wmEvent *event_state = pcontext.win->runtime->eventstate;
  if (event_state == nullptr || (event_state->modifier & KM_SHIFT) == 0 ||
      !paint_brush_uses_shift_line(*pcontext.brush, pcontext.mode))
  {
    return;
  }

  float2 start = float2(0.0f);
  if (!paint_stroke_line_start_get(*pcontext.paint, pcontext.vc, start)) {
    return;
  }

  const ARegion *region = pcontext.region;

  GPU_line_smooth(true);
  GPU_blend(GPU_BLEND_ALPHA);

  const uint shdr_pos = GPU_vertformat_attr_add(
      immVertexFormat(), "pos", gpu::VertAttrType::SFLOAT_32_32);

  immBindBuiltinProgram(GPU_SHADER_3D_LINE_DASHED_UNIFORM_COLOR);

  float4 viewport_size;
  GPU_viewport_size_get_f(viewport_size);
  immUniform2f("viewport_size", viewport_size[2], viewport_size[3]);

  immUniform1i("colors_len", 2); /* "advanced" mode */
  immUniform4f("color", 0.0f, 0.0f, 0.0f, 0.5f);
  immUniform4f("color2", 1.0f, 1.0f, 1.0f, 0.5f);
  immUniform1f("dash_width", 6.0f);
  immUniform1f("udash_factor", 0.5f);

  immBegin(GPU_PRIM_LINES, 2);
  immVertex2f(shdr_pos, start.x + region->winrct.xmin, start.y + region->winrct.ymin);
  immVertex2fv(shdr_pos, float2(xy));
  immEnd();

  immUnbindProgram();

  GPU_blend(GPU_BLEND_NONE);
  GPU_line_smooth(false);
}

/**
 * Screen-space Correction preview: the corrected dab from #BKE_brush_gen_correction_preview_imbuf
 * drawn as a textured quad at a fixed 400 px diameter, centered on the Area.
 *
 * Drawn from the region overlay pass (#ARegionType::draw_overlay): unlike a paint cursor this runs
 * for every visible region, even when the mouse is over the N-panel, so the user can edit a
 * Correction parameter and watch the result. The overlay holds for three seconds after the last
 * edit, then fades out (and fades in when it appears); #BKE_paint_correction_preview_alpha drives
 * the blend and the timer re-arms the next animation frame.
 *
 * Modeled on the radial control's textured pass (radial_control_paint_tex in wm_operators.cc), but
 * in plain region-local space -- the overlay pass leaves a region-local ortho projection active,
 * like the other cursor-space overlays. Unlike the 3D texture overlay there is no rotation to
 * apply: the preview answers "what will this correction look like", not "where exactly will it
 * land".
 *
 * It belongs to the Correction preview window, not to the brush outline, so the user turning the
 * outline off must not hide it. That is also why the curve-overlay check -- which
 * #paint_draw_cursor only applies after its enabled gate -- is repeated here: while the
 * Curve/Curve Patch overlay engines own the cursor, the preview must stay hidden with the rest of
 * the brush feedback.
 */
static void paint_correction_preview_overlay_draw(const bContext *C, ARegion *region)
{
  const wmWindow *win = CTX_wm_window(C);
  if (win == nullptr || region == nullptr) {
    return;
  }
  Paint *paint = BKE_paint_get_active_from_context(C);
  if (paint == nullptr) {
    return;
  }
  Brush *brush = BKE_paint_brush(paint);
  if (brush == nullptr) {
    return;
  }
  /* The feature's own window: without it the preview would draw permanently, since the cache below
   * is deliberately kept alive outside the window (see #paint_correction_preview_snap_update). */
  if (!BKE_paint_correction_preview_active(*brush)) {
    return;
  }
  const float alpha = BKE_paint_correction_preview_alpha();
  if (alpha <= 0.0f) {
    return;
  }
  /* Re-arm the next animation frame for the window that is still open; the stamp itself does not
   * move on a plain mouse move, so this only re-syncs towards the same fade schedule. */
  paint_correction_preview_timer_arm();
  /* Hidden mid-stroke: the real dab is on the canvas, and an uncorrected-stale preview floating
   * under it would only compete with it. */
  const bke::PaintRuntime *paint_runtime = paint->runtime;
  if (paint_runtime != nullptr && paint_runtime->stroke_active) {
    return;
  }
  /* Same tool gate as #paint_draw_tex_overlay_3d: a non-brush tool with a live preview window has
   * no brush radius to show the bake at. */
  if (!WM_toolsystem_active_tool_is_brush(C)) {
    return;
  }
  /* The Curve overlay engines (Curve, Curve Patch, Roll, Curve Edit) suppress the whole brush
   * cursor in #paint_draw_cursor -- after the enabled gate this preview bypasses -- so gate their
   * state here directly instead of reordering #paint_draw_cursor. */
  const ScrArea *area = CTX_wm_area(C);
  const bool is_space_v3d = area && area->spacetype == SPACE_VIEW3D;
  const bool is_space_image = area && area->spacetype == SPACE_IMAGE;
  const bToolRef *tref = WM_toolsystem_ref_from_context(C);
  if (ED_paint_curve_overlay_is_relevant(
          brush, tref ? tref->idname : nullptr, is_space_v3d, is_space_image))
  {
    return;
  }

  paint_correction_preview_snap_update(
      *brush,
      BKE_paint_object_mode_from_paintmode(BKE_paintmode_get_active_from_context(C)),
      BKE_paint_correction_preview_material_preferred(),
      BKE_paint_correction_preview_material_channel());
  gpu::Texture *texture = preview_snap.texture;
  if (texture == nullptr) {
    return;
  }

  PaintCursorGPUStateGuard gpu_state_guard;

  GPU_color_mask(true, true, true, true);
  GPU_depth_test(GPU_DEPTH_NONE);
  /* Straight alpha, like the radial control: the bake keeps RGB and fades only alpha with the
   * falloff, so premultiplied blending would add the unattenuated RGB and wash the pattern out. */
  GPU_blend(GPU_BLEND_ALPHA);

  GPUVertFormat *format = immVertexFormat();
  const uint pos = GPU_vertformat_attr_add(format, "pos", gpu::VertAttrType::SFLOAT_32_32);
  const uint texCoord = GPU_vertformat_attr_add(
      format, "texCoord", gpu::VertAttrType::SFLOAT_32_32);

  immBindBuiltinProgram(GPU_SHADER_3D_IMAGE_COLOR);
  /* Clamp to border: the quad covers the whole texture, but border color (transparent black)
   * keeps a half-texel edge from bleeding when the radius is not an even multiple of the bake. */
  immBindTextureSampler("image",
                        texture,
                        {GPU_SAMPLER_FILTERING_LINEAR,
                         GPU_SAMPLER_EXTEND_MODE_CLAMP_TO_BORDER,
                         GPU_SAMPLER_EXTEND_MODE_CLAMP_TO_BORDER});
  /* Untinted white: the bake already carries the corrected colors (or the intensity ramp the user
   * edits), tinting it would misrepresent what the stroke applies. Faded by the window's alpha. */
  immUniformColor4f(1.0f, 1.0f, 1.0f, alpha);

  const float2 center = float2(float(region->winx) * 0.5f, float(region->winy) * 0.5f);
  /* Fixed screen-space size: the preview is a HUD, not the footprint. 400 px diameter. */
  const float radius = 200.0f * UI_SCALE_FAC;
  immBegin(GPU_PRIM_TRI_FAN, 4);
  immAttr2f(texCoord, 0.0f, 0.0f);
  immVertex2f(pos, center.x - radius, center.y - radius);
  immAttr2f(texCoord, 1.0f, 0.0f);
  immVertex2f(pos, center.x + radius, center.y - radius);
  immAttr2f(texCoord, 1.0f, 1.0f);
  immVertex2f(pos, center.x + radius, center.y + radius);
  immAttr2f(texCoord, 0.0f, 1.0f);
  immVertex2f(pos, center.x - radius, center.y + radius);
  immEnd();

  GPU_texture_unbind(texture);
  immUnbindProgram();
}

static void paint_draw_cursor(bContext *C, const int2 &xy, const float2 &tilt, void * /*unused*/)
{
  PRF_scope(ProfileCategory::Default);
  /* Editing the canvas symmetry uses the system cursor over its handles; the brush cursor (and
   * its texture preview) returns once the session ends. */
  if (ed::image_paint_symmetry::edit_session_active(CTX_wm_space_image(C))) {
    return;
  }
  PaintCursorContext pcontext;
  if (!paint_cursor_context_init(C, xy, tilt, pcontext)) {
    return;
  }

  /* Show eyedropper cursor when Ctrl is held over the Draw Face Sets brush for color sampling. */
  if (pcontext.mode == PaintMode::Sculpt && pcontext.brush != nullptr &&
      pcontext.brush->sculpt_brush_type == SCULPT_BRUSH_TYPE_DRAW_FACE_SETS &&
      pcontext.win->modalcursor == 0 && pcontext.win->grabcursor == 0)
  {
    const wmEvent *event_state = pcontext.win->runtime->eventstate;
    if (event_state && (event_state->modifier & KM_CTRL)) {
      WM_cursor_set(pcontext.win, WM_CURSOR_EYEDROPPER);
    }
  }

  /* Shift+click line-continuation hint. Drawn before the brush-cursor visibility checks: it
   * reports a mode, not the brush outline, so turning the outline off must not hide it.
   * Self-gated on mode, brush and the Shift modifier. */
  paint_cursor_draw_shift_line(pcontext, xy);

  /* Before the enabled check below: a brush whose cursor the user turned off still paints, so it
   * still needs its source material baked. */
  paint_cursor_ensure_material_source_bake(*C, pcontext);
  paint_cursor_ensure_curve_patch_slot_bakes(*C, pcontext);

  if (!paint_cursor_is_brush_cursor_enabled(pcontext)) {
    /* For Grease Pencil draw mode, we want to we only render a small mouse cursor (dot) if the
     * paint cursor is disabled so that the default mouse cursor doesn't get in the way of tablet
     * users. See #130089. But don't overwrite a modal cursor, allowing modal operators to set one
     * temporarily. */
    if (pcontext.mode == PaintMode::GPencil && pcontext.win->modalcursor == 0) {
      WM_cursor_set(pcontext.win, WM_CURSOR_DOT);
    }
    return;
  }

  /* Suppress the default brush cursor (size circle and texture/strength overlays) whenever the
   * paint-curve overlay engine is responsible for feedback -- Curve, Curve Patch, Roll, and the
   * standalone Curve Edit tool. Without this, switching from Curve to Curve Patch leaves both the
   * paint-curve handles and the brush overlays visible at once. */
  const ScrArea *area = CTX_wm_area(C);
  const bool is_space_v3d = area && area->spacetype == SPACE_VIEW3D;
  const bool is_space_image = area && area->spacetype == SPACE_IMAGE;
  const bToolRef *tref = WM_toolsystem_ref_from_context(C);
  if (ed::sculpt_paint::ED_paint_curve_overlay_is_relevant(
          pcontext.brush, tref ? tref->idname : nullptr, is_space_v3d, is_space_image))
  {
    return;
  }

  if (paint_cursor_is_3d_view_navigating(pcontext)) {
    /* Still draw stencil while navigating. */
    paint_cursor_check_and_draw_alpha_overlays(pcontext);
    return;
  }

  switch (pcontext.cursor_type) {
    case PaintCursorDrawingType::Cursor2D:
      paint_update_mouse_cursor(pcontext);

      paint_cursor_update_rake_rotation(pcontext);
      paint_cursor_check_and_draw_alpha_overlays(pcontext);
      paint_cursor_update_anchored_location(pcontext);

      paint_cursor_setup_2D_drawing(pcontext);
      paint_draw_2D_view_brush_cursor(pcontext);
      paint_cursor_restore_drawing_state();

      /* Sculpt Curves hover brush-zone preview; self-gated on mode, brush and overlay flags. */
      curves_sculpt_hover_preview_draw(pcontext);
      break;
    case PaintCursorDrawingType::Cursor3D:
      paint_update_mouse_cursor(pcontext);

      paint_cursor_update_rake_rotation(pcontext);
      paint_cursor_check_and_draw_alpha_overlays(pcontext);
      paint_cursor_update_anchored_location(pcontext);

      paint_cursor_setup_3D_drawing(pcontext);
      paint_cursor_draw_3D_view_brush_cursor(pcontext);
      paint_cursor_restore_drawing_state();

      sculpt_cursor_3d_overlay_draw(pcontext);
      break;
    default:
      BLI_assert_unreachable();
  }
}

void paint_cursor_draw_texture_overlays(PaintCursorContext &pcontext)
{
  const Brush &brush = *pcontext.brush;
  const MTex *material_preview_mtex = pcontext.material_preview_mtex;
  const bool is_material_paint = paint_cursor_is_material_paint(pcontext);
  const ed::material_bake::MaterialSourcePreview *material_source =
      pcontext.material_preview_source.usable && pcontext.material_preview_source.ibuf != nullptr ?
          &pcontext.material_preview_source :
          nullptr;
  const bool has_material_preview = material_preview_mtex != nullptr &&
                                     (material_preview_mtex->tex != nullptr || material_source != nullptr);
  /* Material Paint has no fallback to #Brush.mtex: without a texture in an enabled PBR channel,
   * the cursor must not show an unrelated legacy overlay. */
  if (is_material_paint && !has_material_preview) {
    return;
  }
  if (!(brush.overlay_flags & (BRUSH_OVERLAY_PRIMARY | BRUSH_OVERLAY_SECONDARY)) &&
      !has_material_preview)
  {
    return;
  }

  /* The cursor drawing context keeps GPU_SHADER_3D_UNIFORM_COLOR bound across multiple draw calls
   * (stored as pcontext.pos). Temporarily release it so paint_draw_tex_overlay_3d can bind its own
   * image shader, then restore the cursor shader on exit. */
  const bool restore_cursor_shader = immIsShaderBound();
  if (restore_cursor_shader) {
    immUnbindProgram();
  }

  /* A Material Paint brush previews its selected PBR channel instead of #Brush.mtex, which is
   * normally empty for such brushes and would reject the overlay before the channel texture (or a
   * baked Material source) is sampled. Only a usable #material_source may be passed on. */
  if (has_material_preview) {
    paint_draw_tex_overlay_3d(pcontext,
                              /*primary*/ true,
                              material_preview_mtex,
                              material_source,
                              pcontext.material_preview_channel_index);
  }
  else if (brush.overlay_flags & BRUSH_OVERLAY_PRIMARY) {
    paint_draw_tex_overlay_3d(pcontext, /*primary*/ true, nullptr, nullptr);
  }
  /* The Mask is a separate coverage layer and remains drawable when a material preview owns the
   * primary slot. It is the mask the PBR stroke applies, including the Erase strength. */
  if (paint_tex_overlay_flag_enabled(brush, /*primary*/ false)) {
    paint_draw_tex_overlay_3d(pcontext, /*primary*/ false, nullptr, nullptr);
  }

  if (restore_cursor_shader) {
    pcontext.pos = GPU_vertformat_attr_add(
        immVertexFormat(), "pos", gpu::VertAttrType::SFLOAT_32_32_32);
    immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);
  }
}

/**
 * Map a screen-space brush rotation angle onto the cached cursor-space tangent basis so the
 * Area-mode overlay texture follows the surface orientation. `normal`, `cursor_x` and `cursor_y`
 * are the tilt-adjusted cursor-space axes (object space) cached by #cursor_space_drawing_setup,
 * which avoids rebuilding the rotation matrix here for every overlay layer and keeps the texture
 * aligned with the brush cursor when tilt is active.
 */
float brush_rotation_to_cursor_space(const ViewContext &vc,
                                     const float3 &location,
                                     const float3 &normal,
                                     const float3 &cursor_x,
                                     const float3 &cursor_y,
                                     float brush_rotation_screen)
{
  if (math::length_squared(normal) < 1e-6f) {
    return brush_rotation_screen;
  }

  /* Unproject the screen-space rotation angle to a world-space direction. ED_view3d_calc_zfac
   * gives the depth factor to scale 2D screen deltas into 3D world-space deltas at that point. */
  const float2 motion_normal_screen = {cosf(brush_rotation_screen), sinf(brush_rotation_screen)};
  const float zfac = ED_view3d_calc_zfac(vc.rv3d, location);
  float3 motion_normal_world;
  ED_view3d_win_to_delta(vc.region, motion_normal_screen, zfac, motion_normal_world);
  motion_normal_world = math::normalize(motion_normal_world);

  /* Project onto the surface tangent plane to get a motion direction that lies on the surface. */
  const float3 motion_dir = math::cross(normal, motion_normal_world);
  if (math::length(motion_dir) < 1e-6f) {
    return brush_rotation_screen;
  }

  /* Brush X axis: perpendicular to the motion direction within the tangent plane. */
  const float3 brush_x = math::normalize(math::cross(math::normalize(motion_dir), normal));

  return atan2f(math::dot(brush_x, cursor_y), math::dot(brush_x, cursor_x));
}

static bool paint_draw_tex_overlay_3d(
    PaintCursorContext &pcontext,
    bool primary,
    const MTex *mtex_override,
    const ed::material_bake::MaterialSourcePreview *material_source,
    const int preview_channel_index)
{
  Brush *brush = pcontext.brush;
  const MTex *mtex = mtex_override ? mtex_override :
                                     (primary ? &brush->mtex : &brush->mask_mtex);
  const int overlay_alpha = paint_tex_overlay_alpha_get(*brush, primary);

  /* The 3D path additionally handles the surface-aligned Area mode. */
  if (!paint_tex_overlay_should_draw(brush,
                                     mtex,
                                     pcontext.mode,
                                     primary,
                                     /*allow_area*/ true,
                                     /*ignore_overlay_toggle*/ mtex_override != nullptr,
                                     /*has_material_source*/ material_source != nullptr))
  {
    return false;
  }
  if (!WM_toolsystem_active_tool_is_brush(pcontext.vc.C)) {
    return false;
  }

  /* Material Paint previews the actual PBR channel pattern. Ordinary Sculpt overlays remain
   * grayscale masks tinted with the user's overlay color; a Mask Source preview is grayscale
   * coverage built by #load_tex_task_cb_ex. */
  const bool col = mtex_override != nullptr;
  if (!load_tex(pcontext.paint,
                brush,
                &pcontext.vc,
                pcontext.zoomx,
                col,
                primary,
                mtex_override,
                material_source,
                pcontext.material_preview_texel,
                preview_channel_index))
  {
    return false;
  }

  BLI_assert(pcontext.paint->runtime != nullptr);
  const bke::PaintRuntime &paint_runtime = *pcontext.paint->runtime;

  /* Resolve texture handle before touching the matrix stack to avoid a leak on null. */
  blender::gpu::Texture *texture = primary ? primary_snap.overlay_texture :
                                             secondary_snap.overlay_texture;
  if (!texture) {
    return false;
  }

  {
    PaintCursorGPUStateGuard gpu_state_guard;

    GPU_color_mask(true, true, true, true);
    GPU_depth_test(GPU_DEPTH_NONE);
    /* Premultiplied alpha: consistent with the RGBA buffer written in load_tex_task_cb_ex. */
    GPU_blend(GPU_BLEND_ALPHA_PREMULT);

    GPUVertFormat *format = immVertexFormat();
    const uint pos = GPU_vertformat_attr_add(
        format, "pos", blender::gpu::VertAttrType::SFLOAT_32_32_32);
    const uint texCoord = GPU_vertformat_attr_add(
        format, "texCoord", blender::gpu::VertAttrType::SFLOAT_32_32);

    const GPUSamplerExtendMode extend_mode = paint_tex_overlay_extend_mode(mtex->brush_map_mode);
    immBindBuiltinProgram(GPU_SHADER_3D_IMAGE_COLOR);
    immBindTextureSampler(
        "image", texture, {GPU_SAMPLER_FILTERING_LINEAR, extend_mode, extend_mode});

    float final_color[4];
    paint_tex_overlay_resolve_color(col, overlay_alpha, final_color);
    immUniformColor4fv(final_color);

    /* Combined rotation matches calc_brush_local_mat: total = mtex->rot + brush_rotation. */
    const float brush_rotation = primary ? paint_runtime.brush_rotation :
                                           paint_runtime.brush_rotation_sec;
    float total_rotation = brush_rotation + mtex->rot;
    if (mtex->brush_map_mode == MTEX_MAP_MODE_AREA) {
      total_rotation = brush_rotation_to_cursor_space(pcontext.vc,
                                                      pcontext.location,
                                                      pcontext.cursor_space_normal,
                                                      pcontext.cursor_space_x,
                                                      pcontext.cursor_space_y,
                                                      total_rotation);
    }

    /* One balanced push/pop covers both adjustments; scaling by 1 or rotating by 0 are no-ops. */
    const bool use_pressure = primary && paint_runtime.stroke_active &&
                              BKE_brush_use_size_pressure(brush);
    GPU_matrix_push();
    if (use_pressure) {
      GPU_matrix_scale_2f(paint_runtime.size_pressure_value, paint_runtime.size_pressure_value);
    }
    GPU_matrix_rotate_axis(RAD2DEGF(total_rotation), 'Z');

    const float radius = pcontext.radius;
    immBegin(GPU_PRIM_TRIS, 6);
    immAttr2f(texCoord, 0.0f, 0.0f);
    immVertex3f(pos, -radius, -radius, 0.0f);
    immAttr2f(texCoord, 1.0f, 0.0f);
    immVertex3f(pos, radius, -radius, 0.0f);
    immAttr2f(texCoord, 1.0f, 1.0f);
    immVertex3f(pos, radius, radius, 0.0f);
    immAttr2f(texCoord, 0.0f, 0.0f);
    immVertex3f(pos, -radius, -radius, 0.0f);
    immAttr2f(texCoord, 1.0f, 1.0f);
    immVertex3f(pos, radius, radius, 0.0f);
    immAttr2f(texCoord, 0.0f, 1.0f);
    immVertex3f(pos, -radius, radius, 0.0f);
    immEnd();

    GPU_texture_unbind(texture);
    immUnbindProgram();

    GPU_matrix_pop();
  }

  return true;
}

void paint_cursor_delete_textures()
{
  if (primary_snap.overlay_texture) {
    GPU_texture_free(primary_snap.overlay_texture);
  }
  if (secondary_snap.overlay_texture) {
    GPU_texture_free(secondary_snap.overlay_texture);
  }
  if (cursor_snap.overlay_texture) {
    GPU_texture_free(cursor_snap.overlay_texture);
  }
  if (preview_snap.texture) {
    GPU_texture_free(preview_snap.texture);
  }

  memset(&primary_snap, 0, sizeof(TexSnapshot));
  memset(&secondary_snap, 0, sizeof(TexSnapshot));
  memset(&cursor_snap, 0, sizeof(CursorSnapshot));
  memset(&preview_snap, 0, sizeof(CorrectionPreviewSnapshot));

  if (BLI_timer_is_registered(paint_correction_preview_timer_uuid())) {
    BLI_timer_unregister(paint_correction_preview_timer_uuid());
  }
  /* The overlay is being torn down with the cursor, so do not let its window resurrect on the
   * next paint-mode entry with the same brush. */
  BKE_paint_correction_preview_clear();

  BKE_paint_invalidate_overlay_all();
}

}  // namespace ed::sculpt_paint

/* Public API */

void ED_paint_cursor_delete_textures()
{
  ed::sculpt_paint::paint_cursor_delete_textures();
}

void ED_paint_correction_preview_overlay_draw(const bContext *C, ARegion *region)
{
  ed::sculpt_paint::paint_correction_preview_overlay_draw(C, region);
}

namespace {

/** Poll for the paint-curve overlay redraw cursor: tags the viewport for redraw on mouse move. */
static bool paint_curve_overlay_redraw_poll(bContext *C)
{
  ed::sculpt_paint::ED_paint_curve_patch_modal_handlers_ensure(C);
  if (!ed::sculpt_paint::ED_paint_curve_overlay_wants_redraw(C)) {
    return false;
  }
  ed::sculpt_paint::ED_paint_curve_overlay_tag_redraw_all(C);
  return true;
}

/** Empty draw callback — the actual drawing happens in the Overlay engine. */
static void paint_curve_overlay_redraw_draw(bContext * /*C*/,
                                            const int2 & /*xy*/,
                                            const float2 & /*tilt*/,
                                            void * /*customdata*/)
{
}

}  // anonymous namespace

void ED_paint_curve_overlay_redraw_register()
{
  static bool registered = false;
  if (registered) {
    return;
  }
  registered = true;
  WM_paint_cursor_activate(SPACE_TYPE_ANY,
                           RGN_TYPE_ANY,
                           paint_curve_overlay_redraw_poll,
                           paint_curve_overlay_redraw_draw,
                           nullptr);
}

void ED_paint_cursor_start(Paint *paint, bool (*poll)(bContext *C))
{
  if (paint && paint->runtime && !paint->runtime->paint_cursor) {
    paint->runtime->paint_cursor = WM_paint_cursor_activate(
        SPACE_TYPE_ANY, RGN_TYPE_ANY, poll, ed::sculpt_paint::paint_draw_cursor, nullptr);
  }

  /* Register the overlay-redraw cursor (once, guarded internally). */
  ED_paint_curve_overlay_redraw_register();
  /* Register the shape tools' stroke-width cursor (once, guarded internally). */
  ed::sculpt_paint::ED_paint_shape_cursor_register();

  /* Invalidate the paint cursors. */
  BKE_paint_invalidate_overlay_all();
}

/* ED_paint_draw_curve_view3d_overlay removed: drawing is now handled
 * by overlay_paint_curve_cursor.hh via the Overlay draw engine. */

}  // namespace blender
