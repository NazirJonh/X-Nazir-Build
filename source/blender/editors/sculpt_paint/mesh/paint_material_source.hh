/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/** \file
 * \ingroup edsculpt
 */

#include <array>
#include <cstdint>
#include <memory>
#include <optional>

#include "BLI_math_base.hh"
#include "BLI_math_matrix_types.hh"
#include "BLI_math_vector_types.hh"
#include "BLI_span.hh"

#include "BKE_brush.hh"
#include "BKE_brush_material_correction.hh"
#include "BKE_paint_layers_target.hh"

#include "DNA_brush_types.h"
#include "DNA_scene_types.h"
#include "DNA_texture_types.h"

#include "paint_identity_hash.hh"

namespace blender {
struct ARegion;
struct bContext;
struct Image;
struct Main;
struct Material;
struct MaterialPaintLayer;
struct PaintLayersTarget;
struct ReportList;
struct Brush;
struct BrushMaterialPaint;
struct ImagePool;
struct ImageUser;
struct ImBuf;
struct Object;
struct Paint;
struct PaintModeSettings;
struct SculptSession;
struct Tex;
}  // namespace blender

namespace blender::ocio {
class ColorSpace;
}

namespace blender::bke {
struct PaintRuntime;
}

namespace blender::ed::material_bake {
class MaterialSourceBake;
}

namespace blender::ed::sculpt_paint::material {

struct TexelSampleContext;
class ChannelUvSampler;
class MaskSourceCoverage;

/** Which #MTex::brush_map_mode a #DirectSampleLayout was built for. */
enum class DirectSampleKind : int8_t {
  /** The source cannot be sampled directly; callers must fall back to the texture engine. */
  Disabled = 0,
  Area,
  View,
  Tiled,
  Random,
  Stencil,
};

/** Where one channel's values come from during this stroke. */
enum class ChannelSourceKind : int8_t {
  /** No usable source; the channel's own slider value applies. */
  None = 0,
  /** Maps mode: an #MTex with its own #Tex / #Image. */
  Mtex,
  /**
   * Material mode, Principled input driven by a plain Image Texture: the node's own #Image,
   * placed through the brush's shared mapping. Sampled from the pinned #ImBuf only - there is no
   * #Tex to fall back to, so an unusable placement marks the channel unusable instead.
   */
  Image,
  /** Material mode, linked Principled input: a baked buffer. */
  Baked,
  /** Material mode, unlinked Principled input: a single value. */
  Constant,
};

/**
 * True when \a kind places its source through an #MTex, i.e. #ChannelSource::mtex is set.
 *
 * Callers must ask this rather than test for #ChannelSourceKind::Mtex: whether a source carries a
 * placement is a different question from where its pixels came from, and the two answers stopped
 * coinciding when #ChannelSourceKind::Image was added.
 */
inline bool channel_source_kind_has_placement(const ChannelSourceKind kind)
{
  return kind == ChannelSourceKind::Mtex || kind == ChannelSourceKind::Image ||
         kind == ChannelSourceKind::Baked;
}

/**
 * Everything needed to sample one image source without #RE_texture_evaluate, resolved once per
 * stroke (or per dab, where the mapping moves with the cursor) instead of per texel.
 *
 * Built by #make_direct_sample_layout, consumed by #sample_direct_layout. The Sculpt path and the
 * Image Editor 2D path share both, so the two cannot drift apart on where a brush texture lands.
 * #Disabled is the "not eligible" state; every consumer must keep a texture-engine fallback.
 */
struct DirectSampleLayout {
  DirectSampleKind kind = DirectSampleKind::Disabled;
  const float4x4 *local_mat = nullptr;
  float size_x = 1.0f;
  float size_y = 1.0f;
  float ofs_x = 0.0f;
  float ofs_y = 0.0f;
  /**
   * Preserve Aspect (see #BKE_brush_get_aspect_correction_from_ibuf): widens the raw sample
   * coordinates along the source image's longer axis before Size and Offset are applied, so the
   * image shrinks inside the square brush footprint instead of being stretched. Kept here rather
   * than folded into #size_x / #size_y so that Offset stays on the un-widened axis, matching
   * #BKE_brush_sample_tex_3d.
   */
  float aspect_x = 1.0f;
  float aspect_y = 1.0f;
  float rotation = 0.0f;
  float invradius = 1.0f;
  float tex_mouse_x = 0.0f;
  float tex_mouse_y = 0.0f;
  float stencil_pos_x = 0.0f;
  float stencil_pos_y = 0.0f;
  float stencil_dim_x = 1.0f;
  float stencil_dim_y = 1.0f;
  float sample_bias = 0.0f;
  bool rotate = false;
  /**
   * Mirror the sampled coordinates on X/Y, resolved for this dab from the shared source mapping
   * (static bits and, in a live stroke, the per-dab random draw). Applied after the placement math
   * in #sample_direct_layout, so it mirrors the same point the texture engine would.
   */
  bool flip_x = false;
  bool flip_y = false;
  /** Pinned source image, filled once per chunk when #kind is not Disabled. */
  const float *float_pixels = nullptr;
  const uchar *byte_pixels = nullptr;
  /**
   * Precomputed Mask Source coverage (one float per texel of the same grid #float_pixels /
   * #byte_pixels belong to), set by #attach_direct_sample_coverage in place of the image buffers.
   * When set, #sample_direct_layout returns this buffer's bilinear sample as the intensity and
   * leaves the colors grey - the caller reads the scalar only. The mapping fields above still
   * decide WHERE it is sampled, so the cache key carries no placement.
   */
  const float *coverage_pixels = nullptr;
  int ibuf_x = 0;
  int ibuf_y = 0;
  bool wrap = false;
  bool clip = false;
  /** Baked sources only: texel colors are weighted by alpha when sampled. */
  bool alpha_weighted = false;
  float eval_size_x = 1.0f;
  float eval_size_y = 1.0f;
  float eval_ofs_x = 0.0f;
  float eval_ofs_y = 0.0f;
};

/**
 * The one channel whose source texture may drive a Mask stroke, or nullopt when the Mask value is
 * a flat scalar (#BKE_paint_material_mask_value_get).
 *
 * Alpha applies only while #BKE_paint_material_mask_alpha_active (the channel is on, or the brush
 * is the default Mask brush), matching the constant's own fallback to coverage; Base Color has no
 * on/off of its own. Both engines pick the channel here, so Sculpt and Image 2D
 * cannot disagree. A Base Color pick is reduced to #BKE_paint_material_mask_luminance by the
 * caller after the sample is decoded to scene-linear.
 */
std::optional<eMaterialPaintChannel> mask_source_channel_get(const BrushMaterialPaint &brush_paint);

/**
 * Coverage of the brush's Mask Texture (#Brush.mask_mtex) at a stroke position.
 *
 * The Mask follows the same mapping as the main texture: #MTEX_MAP_MODE_AREA is read in the
 * brush's Area Plane (the PBR projection), every other mode through the stock region-space mask
 * sampler. In both cases the Mask slot's own #MTex values decide the placement - size, offset,
 * #MTex.rot and the rake/random angle the stroke already folded into
 * #bke::PaintRuntime::brush_rotation_sec - so a Mask can sit and rotate differently from the
 * primary texture while using the same projection.
 *
 * \param point: object-space stroke position, used by #MTEX_MAP_MODE_3D exactly as the main
 *                texture uses it.
 * \param area_point: the stroke position, already transformed by the brush's own area-plane matrix
 *                    (#StrokeCache::brush_local_mat, or the 2D stroke's object-to-brush matrix).
 * \param lut: stroke-lifetime Mask table, see #bke::BrushMaskLut; used by the Area mapping only.
 * \param view_point_2d: region-space position for the non-Area modes; a negative component means
 *                       "unavailable", and the Area mapping is used instead.
 * \param correction_sampler: Optional #BrushMaskCorrectionSampler resolved for this Mask slot and
 *                            brush. A per-texel loop (a dab, a Curve Patch chunk) resolves it
 *                            once so the correction's prepared stack and spatial map are not
 *                            rebuilt for every texel. Null resolves one locally.
 * \return coverage in [0, 1]; 1 when no Mask texture is assigned, so an absent Mask never clips.
 */
float paint_mask_texture_coverage(const Brush &brush,
                                  const Paint *paint,
                                  const float3 &point,
                                  const float3 &area_point,
                                  const float2 &view_point_2d,
                                  int thread,
                                  ImagePool *pool,
                                  const bke::BrushMaskLut *lut = nullptr,
                                  const BrushMaskCorrectionSampler *correction_sampler = nullptr);

/**
 * Whether \a channel's sampled texture can be inverted by #BrushMaterialPaintChannel.source_invert:
 * Alpha (a mask) and Height (a relief mirrored around its neutral).
 */
bool channel_source_invertible(eMaterialPaintChannel channel);

/**
 * Body of #scalar_source_finish for a caller that resolved the channel's correction once, such as
 * the correction cache's per-texel loop. \a prepared is null when the channel has none.
 */
float scalar_source_finish_prepared(
    const BrushMaterialPaint &brush_paint,
    eMaterialPaintChannel channel,
    const float2 &range,
    float sampled,
    const BrushMaterialPaintCorrectionPrepared *prepared);

/**
 * Whether the Mask Source texture's coverage is mirrored (`1 - c` after the 0..1 clamp) while the
 * brush paints the Mask: #BrushMaterialPaint.mask_source_invert.
 *
 * Mask paths only. Unlike the Alpha and Height channels' own #BrushMaterialPaintChannel
 * .source_invert, this flag is never read by an ordinary - non-Mask - stroke, so a Base Color
 * source keeps its colors everywhere else. Resolved once per stroke (or painter), never inside a
 * texel loop.
 */
inline bool mask_source_invert_get(const BrushMaterialPaint &brush_paint)
{
  return brush_paint.mask_source_invert != 0;
}

/**
 * The final coverage of a Mask Source read: clamped and optionally mirrored by
 * #BKE_brush_mask_coverage_finish, shared by every stroke-side read (sculpt sampler, Image Editor
 * 2D, UV sampler). The formula itself lives in BKE; this is only the module-local name.
 */
inline float mask_coverage_finish(const bool invert, const float raw)
{
  return BKE_brush_mask_coverage_finish(invert, raw);
}

/** The two flat values a Mask operation writes for a primary and an inverted stroke. */
struct MaskValuePair {
  float primary = 0.0f;
  float secondary = 0.0f;
};

/**
 * Resolve both Mask values through #BKE_paint_material_mask_value_get, so every tool applies the
 * same `mask_source` rule (Alpha pair, Base Color luminance, Coverage grey) as the Mask brush.
 */
MaskValuePair mask_value_pair_get(const BrushMaterialPaint &brush_paint,
                                  const Paint &paint,
                                  const Brush &brush);

/**
 * Coverage of the brush's Mask Source texture at \a uv. One is returned when the
 * selected source has no usable texture (Coverage, a missing image, or no source at all). A Base
 * Color sample is reduced to its scene-linear luminance, exactly as in the Mask stroke path, and
 * the Mask Source's own invert (#mask_source_invert_get) mirrors the result - applied here once,
 * in the one place this module's coverage rule ends.
 */
float mask_source_coverage_at_uv(const ChannelUvSampler &sampler,
                                 const BrushMaterialPaint &brush_paint,
                                 const float2 &uv,
                                 int thread);

/**
 * Swap the values the active Mask Source reads: the Alpha value pair for `Alpha`, otherwise the
 * brush primary/secondary colors. The single place a Mask-mode X keeps Fill, Gradient, Shapes and
 * the Mask brush consistent when the source is Base Color or Coverage.
 */
void mask_values_flip(Paint &paint, Brush &brush);

/**
 * Resolve the active layer's mask row on \a ob, the single resolution every Mask writer shares.
 * \return false when the object has no layered material, the row has no mask, or the row is hidden
 * on the object (object-masked), which a stroke must not paint.
 */
bool mask_target_get(Object &ob, PaintLayersTarget &r_target);

/** The mask map #mask_target_get resolves, or null. Never creates one (see #mask_target_image_ensure). */
Image *mask_target_image_get(Object &ob);

/**
 * The map a Mask-mode write (Fill, Gradient, Shape) paints into: the active layer's mask map,
 * created on the first call so the first gesture is not a silent no-op. The single resolution all
 * Mask writers share, so none of them can pick a different map or grow a content channel instead.
 * Runs on the main thread before the gesture opens its undo step. The created map is a persistent
 * side effect and is not part of that step, so cancelling or undoing the gesture keeps it.
 *
 * \return null when the object has no layered material, the mask row is hidden or switched off
 * (object-masked), or the mask has no writable record.
 */
Image *mask_target_image_ensure(Main *bmain, Object &ob, const PaintModeSettings &settings);

/**
 * Like #mask_target_image_ensure, for callers that only need the map to exist. Tags the file as
 * modified when this call created the map (see #layer_maps_created_tag).
 *
 * \return true when a map was created.
 */
bool mask_target_image_create_if_missing(Main *bmain, Object &ob, const PaintModeSettings &settings);

/**
 * The one place a resolve status becomes a message: report the active row as locked or hidden when
 * \a status says so, or that the stack is Frozen. The blocker is looked up the same way the status
 * was decided, so the message names what actually blocked. False for any other status.
 */
bool paint_layers_status_report(Material &ma,
                                PaintLayersTargetStatus status,
                                ReportList *reports);

/**
 * Report the channels #BKE_paint_material_images_ensure_writable left without a map because the
 * caller asked it not to grow one (#PaintMaterialImagesEnsureResult::missing_channels): the active
 * layer paints nothing for them until the user adds the map. Nothing for an empty mask, a null
 * \a reports or a mask naming no known channel.
 */
void paint_layers_missing_maps_report(uint32_t missing_channels, ReportList *reports);

/**
 * The Curve Patch half of #paint_layers_stroke_gate_report: decide what a stroke with \a brush
 * does on the active row when that row is a Curve Patch effect. Used by itself for callers whose
 * brush does not paint into the layer maps (a geometry brush: the lock/hidden half of the gate
 * would report a row the stroke would never write), but whose press must still not start a
 * free-standing patch outside the effect.
 *
 * Like the full gate, this is not report-only: an #Adopt or #Redirect answer enters the effect's
 * tool and reports what it did. A null \a brush (a session entry, a shape -- not a brush stroke)
 * is never refused here: the entry and the shapes carry their own checks.
 */
bool paint_layers_curve_patch_stroke_gate_report(bContext &C,
                                                 Object &ob,
                                                 const PaintModeSettings &settings,
                                                 ReportList *reports,
                                                 const Brush *brush);

/**
 * Whether a stroke in \a settings writes nothing into \a row because it is a Fill: its maps are
 * assigned (the constant, the texture its slots carry), not painted, so a stroke would overwrite
 * them. Content only: a Mask-mode stroke paints the row's base mask, which is paintable whatever
 * the row lays. A null row is not a Fill: the callers answer
 * #PaintLayersTargetStatus::NoActiveRow themselves. The rule lives here alone, so the stroke gate
 * and the fill paths that skip a Fill's faces cannot disagree about it.
 */
bool paint_layers_row_takes_no_fill_stroke(const MaterialPaintLayer *row,
                                           const PaintModeSettings &settings);

/**
 * The one gate a stroke start answers to: the paint target is locked or hidden, the active row is
 * a Fill (its maps are assigned, not painted), or it is a Curve Patch effect whose own brush is
 * not the one in hand. Locked, hidden and Curve Patch come from #BKE_paint_layers_target_resolve
 * alone, so the gate and the stroke cannot disagree; the Fill answer asks the row's kind, because
 * the resolve keeps answering Ok for the readers that show a Fill's maps (the slot list, the Image
 * Editor). The message appears once per stroke and not per dab. A Curve Patch refusal may enter the
 * effect's tool (see #curve_patch_layer_stroke_target_resolve), which is why the gate needs the
 * context.
 *
 * \param brush: the brush the stroke paints with, or null for a caller that is not a brush stroke
 * (a session entry, a shape). A null \a brush is never refused by the Curve Patch half (the entry
 * and the shapes carry their own checks), while the lock/hidden half still applies. A Curve Patch
 * effect is stamped only through its own snapshot: any other brush would write ordinary dabs into
 * the effect's channel maps, which the next bake overwrites, or start a free-standing patch whose
 * curve is not stored in the effect.
 * \return true when a refusal was reported and the caller should not start the stroke.
 */
bool paint_layers_stroke_gate_report(bContext &C,
                                     Object &ob,
                                     const PaintModeSettings &settings,
                                     ReportList *reports,
                                     const Brush *brush = nullptr);

/**
 * Map creation is deliberately not part of any stroke's undo step, so nothing else marks the file
 * dirty when the stroke is cancelled afterwards: callers that created layer maps call this once.
 */
void layer_maps_created_tag();

/**
 * Which #MTex each material paint channel samples from, and whether it is usable.
 *
 * Resolved once per stroke and read-only afterwards. Owns the #ImagePool used to probe image
 * sources, because that probe is part of deciding usability: keeping it here is what makes the
 * answer stable for the whole stroke, so the UI warning can never disagree with what actually gets
 * painted.
 *
 * Has no dependency on #SculptSession, so both the Sculpt path (through #ChannelSourceSampler) and
 * the Image Editor 2D path can use it.
 */
class ChannelSourceSet {
 public:
  struct ChannelSource {
    ChannelSourceKind kind = ChannelSourceKind::None;
    /** Scalar channels read x; color channels read xyz. Valid only for Constant. */
    float4 constant_value = float4(0.0f);
    /** #BKE_paint_material_channel_effective_mtex for this channel: its own #Tex combined with
     * the mapping shared by every channel. Owned here (not a pointer into the channel's DNA
     * #source_mtex) since it is a value the sampler builds, not the raw per-channel data. */
    MTex effective_mtex{};
    /** Null unless #kind has brush placement. */
    const MTex *mtex = nullptr;
    /**
     * The image this source samples: the #Tex's for #ChannelSourceKind::Mtex, the Image Texture
     * node's for #ChannelSourceKind::Image. Held only so the stroke can release #ibuf back to the
     * pool; the material keeps it alive.
     */
    blender::Image *image = nullptr;
    /**
     * The Image Texture node's own #ImageUser, for #ChannelSourceKind::Image. Points into the
     * material's node storage: acquisition copies it first, because acquiring writes to the
     * #ImageUser and the source material is not the stroke's to mutate.
     */
    const ImageUser *image_iuser = nullptr;
    /** False when the slot has a texture but it cannot be sampled (no image, or load failure). */
    bool usable = false;
    /**
     * Baked Layer source only: texel colors are weighted by their alpha when sampled, because a
     * layer's transparent texels hold black. The Default Material bake keeps plain bilinear
     * sampling, which is what it always had.
     */
    bool alpha_weighted = false;
    /**
     * True when the source is a byte image whose pixels are not already in scene-linear space
     * (e.g. an sRGB Base Color texture). #BKE_brush_sample_tex_3d only auto-decodes the brush's
     * single legacy `Brush.mtex` texture, not per-channel sources, so this sampler has to redo
     * that decode itself or every enabled channel with a byte source ends up double-encoded
     * (too bright) once its sampled color is written into the (correctly sRGB-tagged) target.
     */
    bool do_linear_conversion = false;
    const ocio::ColorSpace *colorspace = nullptr;
    /**
     * True for the Normal channel when its source is authored in the DirectX tangent-space
     * convention (green channel flipped relative to OpenGL). Resolved once here from
     * #BrushMaterialPaintChannel.normal_space so #color does not re-read the DNA flag on every
     * texel/vertex sample of a stroke.
     */
    bool flip_green_channel = false;
    /**
     * Pinned #ImBuf for a #TEX_IMAGE source, acquired from the stroke pool at construct.
     * Null when the source is not a loadable image. Read-only for the rest of the stroke.
     * Points at the correction cache's prepared copy instead when #correction_baked is set; the
     * pooled buffer then lives in #pooled_ibuf and is what goes back to the pool.
     */
    ImBuf *ibuf = nullptr;
    /**
     * The buffer #BKE_image_pool_acquire_ibuf handed out for this channel, or null when the channel
     * owns none. Kept apart from #ibuf so a swapped-in corrected copy still gives the acquired
     * buffer back to the pool.
     */
    ImBuf *pooled_ibuf = nullptr;
    /**
     * #colorspace / #do_linear_conversion of #pooled_ibuf, which describe the source image's own
     * encoding. Kept apart from the fields above because those describe #ibuf: after a correction
     * bake they are cleared (the cached copy is already scene-linear), while a consumer that reads
     * the pooled pixels - the shape texture - still needs the source's own encoding to decode them
     * correctly.
     */
    const ocio::ColorSpace *pooled_colorspace = nullptr;
    bool pooled_do_linear_conversion = false;
    /**
     * Preserve Aspect correction of this source (#BKE_brush_get_aspect_correction_from_ibuf), read
     * once at resolve time. The 2D canvas and the UV samplers run per texel, so they must not
     * acquire the image buffer again to ask for the ratio. (1, 1) for sources without a placement,
     * for 3D/stencil mapping, and for every source that did not opt into Preserve Aspect.
     */
    float2 aspect = float2(1.0f);
    /**
     * True when this source is a plain image texture that #sample_image_direct can sample
     * without #RE_texture_evaluate (no nodes, no UDIM, default crop/filter/color).
     */
    bool image_direct_sample = false;
    /** Baked channels normally use brush placement; this preserves explicit Target UV placement. */
    bool baked_target_uv = false;
    /**
     * #ed::material_bake::MaterialSourceBake::revision of the bake #ibuf belongs to, 0 for every
     * other kind. Baked buffers have no #Image and hence no #ImageRuntime::pixel_version, so a
     * derived cache keys on this to notice a replacement.
     */
    uint64_t baked_revision = 0;
    /**
     * True when the channel's "Correction Image" applies to this stroke: the correction exists,
     * is enabled and passes #BKE_brush_material_paint_correction_for_channel (Maps mode, not the
     * Normal channel). Resolved once at construction together with #prepared_correction, so a
     * hot sample path neither re-asks BKE nor re-prepares the constants.
     */
    bool has_correction = false;
    /**
     * The per-texel constants of the channel's correction, derived once for the whole stroke.
     * Valid only while #has_correction is set. The samplers, the 2D engine and the correction
     * cache all read this instead of preparing from the DNA again.
     */
    BrushMaterialPaintCorrectionPrepared prepared_correction{};
    /**
     * True when #ibuf is the correction cache's already corrected copy instead of the source image
     * itself, so every sample of this channel carries "Correction Image" and the sample paths must
     * not apply it a second time. Only ever set together with #image_direct_sample and
     * #has_correction: a source that would fall back to the texture engine reads the raw image and
     * keeps the correction on the fly.
     */
    bool correction_baked = false;
  };

 private:
  std::array<ChannelSource, PAINT_MATERIAL_CHANNEL_NUM> sources_;
  /** Keeps baked ImBufs alive for the complete stroke. */
  std::shared_ptr<const ed::material_bake::MaterialSourceBake> bake_;
  /**
   * Keeps the correction cache entries this stroke pinned alive, one per channel. Owned here so the
   * cache may evict or replace them mid-stroke without the texels changing under the sampler.
   */
  std::array<std::shared_ptr<const ImBuf>, PAINT_MATERIAL_CHANNEL_NUM> correction_buffers_;
  ImagePool *pool_ = nullptr;
  bool active_ = false;

 public:
  /**
   * \param resolve_mask_source: Only meaningful while #PaintModeSettings::layer_target_mode is
   * #PAINT_LAYER_TARGET_MASK. Resolves exactly the one channel #mask_source_channel_get names, so
   * a Mask stroke can sample its value per pixel. Without it a Mask stroke resolves nothing and
   * #is_active stays false, which is what every other consumer of a Mask target relies on.
   */
  ChannelSourceSet(const BrushMaterialPaint &brush_paint,
                   const PaintModeSettings &settings,
                   int visible_material_channels,
                   bool resolve_mask_source = false);
  ~ChannelSourceSet();

  bool is_active() const;
  bool channel_source_failed(eMaterialPaintChannel channel) const;
  const ChannelSource &source(int channel) const;
  ImagePool *pool() const;

  /**
   * Sample \a source at the same (\a tex_x, \a tex_y) that #paint_get_tex_pixel would receive
   * after Area Plane #local_mat * size/ofs. Matches #RE_texture_evaluate placement and
   * #MTEX_FLAT mapping, then bilinear-samples the pinned #ImBuf.
   *
   * \param r_value: Optional. Intensity is only computed when non-null (scalar channels).
   * \return false when this source is not eligible; the caller must use the texture engine.
   */
  bool sample_image_direct(const ChannelSource &source,
                           float tex_x,
                           float tex_y,
                           float *r_value,
                           float4 &r_rgba) const;

  /**
   * Sample the precomputed #MaskSourceCoverage of \a source at the same (\a tex_x, \a tex_y)
   * #sample_image_direct takes, through the same placement (#MTEX_FLAT, Size / Offset, clip
   * bounds, repeat wrap) - the one placement both the colors and the precomputed grey are read
   * through, so the 2D engine's coverage path cannot drift from this sampler.
   *
   * \return false when this source has no placement, no buffer, or a coverage that was not built
   * for its grid; the caller samples the image itself. A sample inside the placement but outside
   * #TEX_CLIP reports the empty grey and true, like #sample_image_direct does.
   */
  bool sample_image_direct_coverage(const ChannelSource &source,
                                    const MaskSourceCoverage &coverage,
                                    float tex_x,
                                    float tex_y,
                                    float *r_value,
                                    float4 &r_rgba) const;

  /**
   * Sample a plain image source at \a u, \a v in [0, 1] over the whole image, ignoring the
   * channel's Size / Offset (see #ChannelUvSampler::set_unit_uv_space). Edges clamp.
   * \return false when this source is not a directly sampleable image.
   */
  bool sample_image_unit(const ChannelSource &source,
                         float u,
                         float v,
                         float *r_value,
                         float4 &r_rgba) const;

  /** Sample a baked UV image without applying brush mapping or color management. */
  bool sample_baked(const ChannelSource &source,
                    float u,
                    float v,
                    float *r_value,
                    float4 &r_rgba) const;
};

/**
 * The prepared "Correction Image" a sampled texel of \a source still owes, or null when it does
 * not: the texels already carry the correction (#ChannelSource::correction_baked), or the channel
 * has none this stroke. The one place that gate lives, so a new consumer can neither apply the
 * correction twice nor skip it - callers pass this to #scalar_source_finish /
 * #finish_color_sample-style tails instead of a boolean.
 */
inline const BrushMaterialPaintCorrectionPrepared *channel_sample_correction(
    const ChannelSourceSet::ChannelSource &source)
{
  return source.has_correction && !source.correction_baked ? &source.prepared_correction : nullptr;
}

/**
 * Final value of a sampled scalar \a channel: clamped to \a range, and mirrored inside it first
 * when \a channel is invertible (#channel_source_invertible) with
 * #BrushMaterialPaintChannel.source_invert set. \a range is in storage, so for Height the mirror
 * is around the stored neutral. The single place the texture inversion happens, shared by every
 * Sculpt and Image 2D scalar read.
 *
 * \param source: The channel's resolved source, which carries the stroke's correction state. When
 * its texels come from the correction cache the sample is returned as-is (the cache holds this
 * function's answer); when null - a caller without a #ChannelSourceSet, such as the tests - the
 * correction is resolved and prepared on the fly.
 */
float scalar_source_finish(const BrushMaterialPaint &brush_paint,
                           const ChannelSourceSet::ChannelSource *source,
                           eMaterialPaintChannel channel,
                           const float2 &range,
                           float sampled);

/**
 * "Correction Image" of a raw Mask Source coverage: clamps to [0, 1] and applies the channel's
 * prepared correction over that domain. The one place a raw coverage picks up the correction -
 * #ChannelUvSampler::scalar_coverage_at_uv, the Alpha branch of #mask_source_coverage_at_uv and
 * the correction cache's Mask-mode build all call it, so the Mask paths cannot drift. No channel
 * #source_invert here: a Mask coverage read mirrors only through the Mask Source's own invert
 * (#mask_coverage_finish).
 */
float mask_coverage_correct_raw(const BrushMaterialPaintCorrectionPrepared *prepared,
                                float raw_coverage);

/**
 * The channel's scalar value range in storage: the descriptor (or custom) range crossed through
 * the channel's encode seam, so a Height relief mirrors around its stored neutral. The scalar
 * samplers hand stroke writers values in this domain.
 */
float2 stored_scalar_range(const PaintModeSettings &settings, eMaterialPaintChannel channel);

/**
 * Replace a directly sampleable channel's buffer with the correction cache's prepared copy.
 *
 * Only the direct path can be served from the cache: the texture-engine fallback evaluates the
 * channel's own #Tex and would read the untouched image, so such a channel keeps correcting on the
 * fly (see #ChannelSource::correction_baked).
 *
 * \param for_mask: True for a Mask-mode stroke: the cached texels then hold the raw coverage
 * clamp-plus-correction WITHOUT the channel's own #source_invert, which a Mask coverage read must
 * not see (its only mirror is the Mask Source's own invert). A Maps-mode read of the same channel
 * folds the invert, so the flag is part of the cache key.
 * \param iuser: The #ImageUser the buffer was acquired with; its frame/layer select the pixels the
 * cache stores.
 * \param r_entry: Keeps the returned buffer alive for the whole stroke; the caller stores it on the
 * #ChannelSourceSet.
 * \return true when #source now samples a corrected copy.
 */
bool channel_source_bake_correction(const BrushMaterialPaint &brush_paint,
                                    const PaintModeSettings &settings,
                                    const Image &image,
                                    const ImageUser &iuser,
                                    const ImBuf &source_ibuf,
                                    ChannelSourceSet::ChannelSource &source,
                                    eMaterialPaintChannel channel,
                                    std::shared_ptr<const ImBuf> &r_entry,
                                    bool for_mask);

/**
 * Per-stroke source texture sampling for material paint channels.
 *
 * Owns the image pool shared by every channel, so a stroke acquires each source ImBuf once
 * instead of once per dab per channel. Callers never branch on whether a channel has a usable
 * source: the sampler falls back to the channel's own value.
 *
 * Only channels that are enabled at construction time are registered, so a disabled channel can
 * never make the sampler active or cause an image to be acquired.
 */
class ChannelSourceSampler {
  const SculptSession &ss_;
  const Brush &brush_;
  const PaintModeSettings &settings_;
  const BrushMaterialPaint &brush_paint_;
  ChannelSourceSet sources_;
  /** Per-channel #MTEX_MAP_MODE_AREA local matrix; only valid for channels whose source uses
   * Area Plane mapping (see #update_area_local_mats). Unlike #sources_, recomputed every dab.
   *
   * Seeded with identity because #area_local_mat_for hands out an entry's address without knowing
   * whether this dab computed it, and #update_area_local_mats fills only the channels that are
   * both usable and Area. Reading an entry it skipped is then a defined (if wrong) placement
   * rather than uninitialized memory. */
  std::array<float4x4, PAINT_MATERIAL_CHANNEL_NUM> area_local_mats_ = []() {
    std::array<float4x4, PAINT_MATERIAL_CHANNEL_NUM> mats;
    mats.fill(float4x4::identity());
    return mats;
  }();

 public:
  ChannelSourceSampler(const SculptSession &ss,
                       const Brush &brush,
                       const BrushMaterialPaint &brush_paint,
                       const PaintModeSettings &settings,
                       int visible_material_channels,
                       bool resolve_mask_source = false);
  ~ChannelSourceSampler() = default;

  /** Whether any enabled channel has a usable source, so callers can skip the sampling path. */
  bool is_active() const;

  /**
   * Recompute #area_local_mats_ for every channel whose source uses #MTEX_MAP_MODE_AREA, and
   * rebuild the Mask Source's coverage layout (#mask_coverage_layout_) with it. Must be called
   * once per dab (not per stroke), from the same place that rebuilds
   * #StrokeCache.brush_local_mat, since both depend on the current dab's location and motion
   * direction. A no-op when #is_active is false.
   */
  void update_area_local_mats(const Object &ob);

  /**
   * True when \a channel has a source assigned that cannot be sampled. The UI uses this to warn
   * instead of silently painting the slider value.
   */
  bool channel_source_failed(eMaterialPaintChannel channel) const;

  /** True when \a channel has a source that can be sampled this stroke. */
  bool has_usable_source(eMaterialPaintChannel channel) const;

  /** True when a Baked channel needs the target image's UV at each sampled texel. */
  bool uses_baked_target_uv() const;

  /**
   * Target scalar for \a channel at \a position (object space), clamped to the channel range.
   * Falls back to the channel's slider value when there is no usable source.
   */
  float scalar(eMaterialPaintChannel channel, const float3 &position, int thread) const;

  /**
   * Same as above, but reusing a #TexelSampleContext already built for this position instead of
   * recomputing it. Callers sampling more than one channel at the same texel/vertex (the normal
   * case for multi-channel PBR paint) should build the context once per position and use this
   * overload for every channel, instead of calling the \a position overload once per channel.
   */
  float scalar(eMaterialPaintChannel channel, const TexelSampleContext &ctx, int thread) const;

  /**
   * Mask Source coverage of \a channel (the one #mask_source_channel_get selects) at \a ctx, in
   * [0, 1]: the grey a Mask stroke scales its dab by. A Base Color sample is reduced to its
   * scene-linear luminance, an Alpha sample to the source's intensity, and the stroke's invert
   * (#mask_source_invert_get) mirrors the result - resolved once per stroke in the constructor,
   * so a texel loop never touches #BrushMaterialPaintChannel again.
   *
   * Directly sampleable sources read the precomputed #MaskSourceCoverage through their layout;
   * every other kind (constant, texture-engine fallback, alpha-weighted layer bake) samples and
   * reduces on the fly, exactly as #scalar does for the same source. One is returned for a source
   * without a usable texture, so an absent Mask never clips.
   */
  float mask_coverage(eMaterialPaintChannel channel, const TexelSampleContext &ctx, int thread)
      const;

  /**
   * Target RGB for \a channel at \a position (object space): the sampled color for Base Color,
   * and the unpacked unit tangent normal for Normal.
   *
   * \param decode_linear: When false, a Base Color sample whose source needs a colorspace
   * decode (see #needs_linear_conversion) is returned still encoded. Callers that gather many
   * samples into a contiguous buffer should do this and decode the whole buffer in one
   * #decode_linear_batch call afterward — #IMB_colormanagement_colorspace_to_scene_linear is
   * documented as "much higher performance" than converting pixels one by one, and at brush
   * scale (hundreds of thousands of samples per dab) that per-pixel call dominates the cost.
   * Ignored for Normal, which is tangent data and is never colorspace-decoded either way.
   */
  float3 color(eMaterialPaintChannel channel,
               const float3 &position,
               int thread,
               bool decode_linear = true) const;

  /** Same as above, but reusing a #TexelSampleContext already built for this position instead of
   * recomputing it; see the \a ctx overload of #scalar. */
  float3 color(eMaterialPaintChannel channel,
               const TexelSampleContext &ctx,
               int thread,
               bool decode_linear = true) const;

  /**
   * Target scalar for \a channel at explicit 2D coordinates in the CALLER's own
   * parametrization, instead of through the brush's view / area mapping.
   *
   * A Curve Patch ribbon has a frame of its own -- `u` across the ribbon, `v` along it -- and
   * its own zone textures have always been sampled in it. A channel source sampled through the
   * brush mapping instead would stay put while the curve turns, which is not what "paint along
   * this curve" means. The channel's Size / Offset still apply, so its mapping controls keep
   * working; what is replaced is only WHERE the coordinates come from.
   *
   * Falls back to the channel's slider value when there is no usable source, exactly as the
   * position-based overloads do.
   */
  float scalar_at_uv(eMaterialPaintChannel channel, const float2 &uv, int thread) const;

  /** #color counterpart of #scalar_at_uv; see there for why an explicit frame exists. */
  float3 color_at_uv(eMaterialPaintChannel channel,
                     const float2 &uv,
                     int thread,
                     bool decode_linear = true) const;

  /**
   * Single-sample counterpart of #gather_tangent_normals_packed: sample the Normal channel, remap
   * the unpacked decal normal into the destination surface's tangent basis and pack it to 0..1
   * RGB.
   *
   * \param t_decal, b_decal: World-space directions in which the decal's own x and y grow. For a
   * brush-mapped sample they are the screen right/up projected onto the surface, which is what
   * the batched overload derives from `t_screen`/`b_screen`; a caller with a frame of its own (a
   * Curve Patch ribbon) passes that frame's axes instead, and the decal then turns with it.
   * \param n_m, t_m, b_m: The destination surface's own tangent basis, as built per UV primitive.
   */
  float3 tangent_normal_packed(eMaterialPaintChannel channel,
                               const TexelSampleContext &ctx,
                               int thread,
                               const float3 &t_decal,
                               const float3 &b_decal,
                               const float3 &n_m,
                               const float3 &t_m,
                               const float3 &b_m) const;

  /** #tangent_normal_packed sampled at explicit 2D coordinates; see #scalar_at_uv for why an
   * explicit frame exists. */
  float3 tangent_normal_packed_at_uv(eMaterialPaintChannel channel,
                                     const float2 &uv,
                                     int thread,
                                     const float3 &t_decal,
                                     const float3 &b_decal,
                                     const float3 &n_m,
                                     const float3 &t_m,
                                     const float3 &b_m) const;

  /**
   * Same meaning as calling #color once per element of \a contexts. Zero-factor slots are
   * written as zero so callers can skip them the same way as the per-pixel path.
   * Mapping (Area/View/…) is resolved once for the chunk instead of once per texel.
   */
  void gather_colors(eMaterialPaintChannel channel,
                     Span<TexelSampleContext> contexts,
                     Span<float> factors,
                     int thread,
                     bool decode_linear,
                     MutableSpan<float3> r_colors) const;

  /**
   * Same meaning as calling #scalar once per element of \a contexts. Zero-factor slots are
   * written as zero.
   */
  void gather_scalars(eMaterialPaintChannel channel,
                      Span<TexelSampleContext> contexts,
                      Span<float> factors,
                      int thread,
                      MutableSpan<float> r_values) const;

  /**
   * Coverage of a Layer source's bake at each element of \a contexts: the content alpha its
   * channel maps carry, so a stroke leaves the canvas alone where the source layer is transparent
   * instead of painting the black those texels hold. Zero-factor slots are written as zero.
   * \return false, with \a r_coverage untouched, when the brush has no baked Layer source.
   */
  bool gather_source_coverage(Span<TexelSampleContext> contexts,
                              Span<float> factors,
                              int thread,
                              MutableSpan<float> r_coverage) const;

  /**
   * Sample the Normal channel and remap each unpacked decal normal into the destination
   * surface tangent basis, then pack to 0..1 RGB. Same math as gathering #color and applying the
   * row TBN in the caller, in one pass so bilinear stays in this translation unit.
   */
  void gather_tangent_normals_packed(eMaterialPaintChannel channel,
                                     Span<TexelSampleContext> contexts,
                                     Span<float> factors,
                                     int thread,
                                     const float3 &t_screen,
                                     const float3 &b_screen,
                                     const float3 &n_m,
                                     const float3 &t_m,
                                     const float3 &b_m,
                                     MutableSpan<float3> r_packed) const;

  /** Whether a Base Color sample from \a channel needs #decode_linear_batch applied afterward
   * when it was sampled with `decode_linear = false`. Always false for non-color channels. */
  bool needs_linear_conversion(eMaterialPaintChannel channel) const;

  /** Colorspace to decode with, valid whenever #needs_linear_conversion returns true. */
  const ocio::ColorSpace *colorspace(eMaterialPaintChannel channel) const;

  /** See #ChannelUvSampler::correction_baked. */
  bool correction_baked(eMaterialPaintChannel channel) const;

  /** Batched counterpart to the per-pixel decode #color skips when `decode_linear = false`. */
  static void decode_linear_batch(MutableSpan<float3> colors, const ocio::ColorSpace *colorspace);

  /**
   * Applies the channel's "Correction Image" to already decoded scene-linear colors, from the
   * prepared constants \a source resolved at stroke start. Callers that deferred the colorspace
   * conversion with `decode_linear = false` must call this after #decode_linear_batch; it is a
   * no-op for channels without a correction, and for a channel whose texels already came out
   * corrected (#ChannelSource::correction_baked).
   */
  static void apply_correction_batch(MutableSpan<float3> colors,
                                     const ChannelSourceSet::ChannelSource &source);
  void apply_correction_batch(MutableSpan<float3> colors, eMaterialPaintChannel channel) const;

 private:
  using ChannelSource = ChannelSourceSet::ChannelSource;

  /** The stroke's #Paint. The only thing the channel-value fallbacks need from the session, and
   * factoring it out here is what lets the UV path below be shared with the Image Editor, which
   * has a #Paint but no #SculptSession. */
  const Paint &paint() const;

  /** Null unless \a source uses Area Plane mapping, in which case it is the channel's own
   * #area_local_mats_ entry rather than the brush's shared local matrix. */
  const float4x4 *area_local_mat_for(int channel, const ChannelSource &source) const;

  /** The stroke's Mask Source invert (#mask_source_invert_get), resolved once. Only read by
   * #mask_coverage, and only meaningful when #mask_coverage_channel_ is set. */
  bool mask_invert_ = false;
  /** The one channel #mask_source_channel_get selected at construction, when a Mask stroke asked
   * for its source (resolve_mask_source); unset for every other stroke. */
  std::optional<eMaterialPaintChannel> mask_coverage_channel_;
  /** The stroke's precomputed Mask Source coverage, or null (no cacheable source). Fetched once
   * per stroke in the constructor; the registry it comes from keeps the buffer alive across
   * strokes, so this is a borrowed view, not the owner. */
  std::shared_ptr<const MaskSourceCoverage> mask_coverage_;
  /**
   * The mask channel's direct-sample layout with #mask_coverage_ attached, rebuilt once per dab
   * by #update_area_local_mats - the same hook that recomputes #area_local_mats_, because the
   * layout reads the same per-dab mapping state (the Area matrix, the view-relative brush
   * rotation and tex mouse). #mask_coverage then only samples through it, so a texel loop never
   * builds a layout. Left #DirectSampleKind::Disabled - the coverage unattached - whenever there
   * is no cacheable source or the placement cannot be built, which sends #mask_coverage down its
   * Target UV and on-the-fly branches exactly as a per-texel build did.
   */
  DirectSampleLayout mask_coverage_layout_;
};

/**
 * Channel sampling in a frame the CALLER supplies, with no dependency on a sculpt session.
 *
 * #ChannelSourceSampler is tied to a #SculptSession because its brush-mapped sampling needs the
 * stroke's view and symmetry state. Sampling at explicit 2D coordinates needs none of that -- the
 * caller has already decided where the texel sits -- so the Image Editor's flat canvas, which has
 * no session at all, can use exactly the same code as the Sculpt viewport. The Sculpt sampler's
 * own `*_at_uv` methods delegate here, so the two cannot drift.
 *
 * Holds references only; it is built per use, not stored.
 */
class ChannelUvSampler {
  const ChannelSourceSet &sources_;
  const BrushMaterialPaint &brush_paint_;
  const PaintModeSettings &settings_;
  const Paint &paint_;
  const Brush &brush_;
  bool unit_uv_space_ = false;

 public:
  /**
   * Read \a uv as a position over the whole source image, (0, 0) at its lower-left corner and
   * (1, 1) at the upper-right one, without the channel's own Size / Offset. The default is the
   * brush-local frame of #RE_texture_evaluate ([-1, 1] across the image, Size and Offset applied),
   * which is what the position-based paths feed; a canvas or a shape that already places the
   * texture itself must not use it, or only a quarter of the image would be sampled.
   */
  void set_unit_uv_space(const bool enable)
  {
    unit_uv_space_ = enable;
  }

  ChannelUvSampler(const ChannelSourceSet &sources,
                   const BrushMaterialPaint &brush_paint,
                   const PaintModeSettings &settings,
                   const Paint &paint,
                   const Brush &brush)
      : sources_(sources),
        brush_paint_(brush_paint),
        settings_(settings),
        paint_(paint),
        brush_(brush)
  {
  }

  /** True when \a channel has a source that can be sampled. */
  bool has_usable_source(eMaterialPaintChannel channel) const;

  /**
   * True when \a channel has a source with texels to sample. A constant source is usable but has
   * no coverage pattern, so Mask Source coverage must treat it as full coverage.
   */
  bool has_texture_source(eMaterialPaintChannel channel) const;

  /** True when a color sample of \a channel is converted to scene linear on every read, which a
   * caller can instead do in batches by passing `decode_linear = false` to #color_at_uv and
   * decoding the raw values itself with #colorspace. */
  bool needs_linear_conversion(eMaterialPaintChannel channel) const;

  /** The color space the raw samples of \a channel are stored in. */
  const ocio::ColorSpace *colorspace(eMaterialPaintChannel channel) const;

  /** Whether \a channel's samples already carry "Correction Image" (see
   * #ChannelSource::correction_baked), so a caller that batches its own decode must skip the
   * correction instead of applying it twice. */
  bool correction_baked(eMaterialPaintChannel channel) const;

  /** #ChannelSourceSampler::apply_correction_batch counterpart, for a deferred decode on this UV
   * view: applies the channel's prepared correction, or nothing when its texels already carry
   * one. */
  void apply_correction_batch(MutableSpan<float3> colors, eMaterialPaintChannel channel) const;

  /**
   * The prepared "Correction Image" of \a channel resolved at stroke start, or null when the
   * channel has none. Unlike #channel_sample_correction this ignores
   * #ChannelSource::correction_baked: it feeds a RAW read (an image's own alpha), which never
   * comes out of the correction cache and always owes the correction.
   */
  const BrushMaterialPaintCorrectionPrepared *channel_correction(eMaterialPaintChannel channel)
      const;

  /** See #ChannelSourceSampler::scalar_at_uv. */
  float scalar_at_uv(eMaterialPaintChannel channel, const float2 &uv, int thread) const;

  /**
   * Raw 0..1 scalar at \a uv, without the channel's own Source Invert finish. The Mask Source
   * path uses it for an Alpha texture that carries no usable alpha (an opaque image): its scalar
   * must reach #mask_source_coverage_at_uv un-inverted, because the Mask Source's own invert is
   * applied there - applying both would mirror twice.
   */
  float scalar_coverage_at_uv(eMaterialPaintChannel channel, const float2 &uv, int thread) const;

  /**
   * Alpha channel of the source texel at \a uv, or 1.0 when the source has no texels. Mask Source
   * coverage uses it for Alpha textures so a transparent alpha mask is not reduced to the
   * luminance of its (often black) RGB.
   */
  float alpha_at_uv(eMaterialPaintChannel channel, const float2 &uv, int thread) const;

  /** See #ChannelSourceSampler::color_at_uv. */
  float3 color_at_uv(eMaterialPaintChannel channel,
                     const float2 &uv,
                     int thread,
                     bool decode_linear = true) const;

  /** See #ChannelSourceSampler::tangent_normal_packed_at_uv. */
  float3 tangent_normal_packed_at_uv(eMaterialPaintChannel channel,
                                     const float2 &uv,
                                     int thread,
                                     const float3 &t_decal,
                                     const float3 &b_decal,
                                     const float3 &n_m,
                                     const float3 &t_m,
                                     const float3 &b_m) const;
};

/**
 * Resolve how \a source maps onto the brush for the current dab.
 *
 * \a paint_runtime supplies the view-relative mapping state (#tex_mouse, #pixel_radius,
 * #brush_rotation) that #BKE_brush_sample_tex_3d reads, so a layout is only valid for the dab it
 * was built from. \a area_local_mat is required by #MTEX_MAP_MODE_AREA and ignored otherwise.
 *
 * \param mtex: The mapping to plan for. Normally #ChannelSource.mtex, but the Image Editor 2D path
 * passes its own copy with #MTex.brush_map_mode rewritten, so the layout follows the mode that
 * will actually be sampled rather than the one stored on the brush.
 * \return a layout whose #DirectSampleLayout.kind is #DirectSampleKind::Disabled when \a source
 * is not eligible for direct sampling; the caller must then use the texture engine.
 */
DirectSampleLayout make_direct_sample_layout(const ChannelSourceSet::ChannelSource &source,
                                             const MTex &mtex,
                                             const bke::PaintRuntime *paint_runtime,
                                             const Brush &brush,
                                             const float4x4 *area_local_mat);

/**
 * Flip state of the PBR channel sources for the current dab: the shared source mapping's static
 * X/Y bits XOR-ed with the stroke's random draw (#bke::BrushTexFlipState::channel_x/_y). Pass a
 * null \a runtime outside a stroke to read the static bits only (previews).
 *
 * Applies to the 2D/UV sampling paths; object-space (3D) sampling takes no flip, exactly like the
 * brush texture slots (see #BKE_brush_mtex_flip_x), so a preview of a 3D-mapped source has to
 * skip it itself.
 *
 * The same state feeds every channel because #BrushMaterialPaint::shared_source_mapping is one
 * mapping, so a multi-channel pattern stays mirrored as a unit.
 */
struct SourceFlip {
  bool x = false;
  bool y = false;
};
SourceFlip material_source_flip(const Brush &brush, const bke::PaintRuntime *runtime);

/** Mirror \a x / \a y according to \a flip, in the coordinate space the sampler expects. */
void material_source_flip_coords(const SourceFlip &flip, float &x, float &y);

/**
 * OR the shared mapping's static flip bits into a channel #MTex, so the texture-engine sampler
 * (#BKE_brush_sample_tex_3d / #paint_get_brush_tex_pixel with #eBrushTextureSlot::ChannelSource)
 * applies the same static flip as the direct path. The random part comes from the stroke state,
 * which those samplers already read; invert is never taken by a channel source.
 */
void material_source_mtex_apply_flip(const Brush &brush, MTex &mtex);

/**
 * Sample \a layout at a point in the space its #DirectSampleLayout.kind expects: region
 * coordinates for View / Tiled / Random / Stencil, and object space for Area (which also needs
 * #DirectSampleLayout.local_mat).
 *
 * Applies #Brush.texture_sample_bias the same way #BKE_brush_sample_tex_3d and #sculpt_apply_texture
 * do for the respective mapping modes. Does not apply any colorspace decode: the caller owns that,
 * so color channels can batch it.
 *
 * \param r_value: Optional. Intensity (image luminance) is only computed when non-null.
 * \return false when \a layout is #DirectSampleKind::Disabled, i.e. nothing was written.
 */
bool sample_direct_layout(const DirectSampleLayout &layout,
                          const float3 &symm_point,
                          const float2 &view_point_2d,
                          float *r_value,
                          float4 &r_rgba);

/**
 * Build the two bases a Normal-channel write needs for one UV primitive.
 *
 * A normal map sample is a direction in the frame the DECAL is laid out in, while the destination
 * map stores directions in the frame the SURFACE's UV parametrization defines. Both have to be
 * known before one can be expressed in the other, and both are constant across a UV primitive --
 * so this is called once per pixel row, not once per texel.
 *
 * \param tri_tangent, tri_bitangent_sign: The primitive's UV tangent and handedness, from
 * #UVPrimitives.
 * \param tri_positions: The primitive's three object-space corners, in winding order.
 * \param view_right: Fallback in-plane direction for a primitive whose screen projection is
 * degenerate (edge-on), where the screen basis cannot be derived.
 * \param region, projection_mat: The view the decal is laid out in for a brush-mapped source.
 * \a region may be null, in which case the \a view_right fallback is used throughout; a caller
 * whose decal has a frame of its own does not need the screen basis at all.
 * \param r_t_screen, r_b_screen: Screen right/up projected onto the surface -- the decal frame a
 * brush-mapped normal source is authored in.
 * \param r_n_m, r_t_m, r_b_m: The surface's own tangent basis, the frame the map is written in.
 */
void build_normal_write_basis(const float3 &tri_tangent,
                              float tri_bitangent_sign,
                              Span<float3> tri_positions,
                              const float3 &view_right,
                              const ARegion *region,
                              const float4x4 &projection_mat,
                              float3 &r_t_screen,
                              float3 &r_b_screen,
                              float3 &r_n_m,
                              float3 &r_t_m,
                              float3 &r_b_m);

/**
 * Same, but the screen basis is derived from a saved region size instead of a live #ARegion: the
 * frozen-projector path (Paint Shape) carries no region. \a win_size is in pixels; a non-positive
 * size means "no view", so the \a view_right fallback is used throughout.
 */
void build_normal_write_basis(const float3 &tri_tangent,
                              float tri_bitangent_sign,
                              Span<float3> tri_positions,
                              const float3 &view_right,
                              const int2 &win_size,
                              const float4x4 &projection_mat,
                              float3 &r_t_screen,
                              float3 &r_b_screen,
                              float3 &r_n_m,
                              float3 &r_t_m,
                              float3 &r_b_m);

/* #remap_decal_normal_to_tangent now lives in paint_material_blend.hh (pure math, shared with
 * the shape blend core). */

/**
 * Bilinear sample of an RGBA float buffer that weights each texel's color by its alpha, so the
 * transparent (black) texels of a layer bake do not darken the edges. Shared with the Shape
 * texel sampler, which reads the same layer buffers.
 */
float4 interpolate_bilinear_alpha_weighted_fl(const float *pixels,
                                              int width,
                                              int height,
                                              float px,
                                              float py,
                                              bool wrap);

}  // namespace blender::ed::sculpt_paint::material

namespace blender::ed::sculpt_paint::shape {

/**
 * Placement of the Mask Source texture inside a shape's own frame.
 *
 * #scale is the texture size relative to the frame (1 = Fit/Stretch, the whole texture exactly
 * fills the frame), #angle is an extra rotation around the frame center on top of the shape's own
 * rotation, and the two random terms vary those per shape. \a seed is the fixed base of the
 * deterministic per-shape random sequence: preview and commit build it from the same inputs, so
 * they always agree.
 */
struct ShapeMaskMapping {
  float2 scale = float2(1.0f);
  /** Radians, on top of the shape's own rotation. */
  float angle = 0.0f;
  /** Maximum random extra rotation (radians), applied as +-rotation_random / 2. */
  float rotation_random = 0.0f;
  /** Random scale variation, applied as `1 + scale_random * (rand - 0.5)`. */
  float scale_random = 0.0f;
  /**
   * Preserve Aspect (Image Transform Settings): widens the sampled texture-coordinate range along
   * the source image's longer axis, so the image keeps its ratio inside the frame instead of being
   * stretched to fill it. (1, 1) unless the shared mapping opts in and the resolved Mask Source is
   * a non-square image, see #BKE_brush_get_aspect_correction_from_ibuf.
   */
  float2 aspect = float2(1.0f);
  uint32_t seed = 0x9e3779b9u;

  friend bool operator==(const ShapeMaskMapping &a, const ShapeMaskMapping &b)
  {
    return a.scale == b.scale && a.angle == b.angle &&
           a.rotation_random == b.rotation_random && a.scale_random == b.scale_random &&
           a.aspect == b.aspect && a.seed == b.seed;
  }
};

/**
 * Identity of everything that decides which images a Mask Source opens and how they are placed,
 * without opening them, the brush included. Zero for a material-backed source (its bake finishes
 * later and swaps the buffers, so a cached resolve would go stale) and when the brush selects no
 * source.
 */
uint64_t mask_source_key(const BrushMaterialPaint &brush_paint,
                         const Brush &brush,
                         const PaintModeSettings &mode_settings,
                         const Paint &paint);

/**
 * Resolved Mask Source texture for the shape tools: the one brush channel
 * #mask_source_channel_get selects, the sampler that reads it at a target UV, and the channel set
 * that pins its image buffer. Shared by every copy of a #ShapeStyle, so a live preview and its
 * commit sample exactly the same pixels.
 */
struct ShapeMaskSource {
  material::ChannelSourceSet sources;
  /** Borrowed from the brush the source was resolved for; #mask_source_key includes that brush, so
   * a cached source is never reused for another one. */
  const BrushMaterialPaint *brush_paint = nullptr;
  material::ChannelUvSampler sampler;
  /** How the texture is placed inside the shape's frame (Image Transform Settings). */
  ShapeMaskMapping mapping;
  /** Identity of the resolved source, for the live-preview equality check. */
  uint64_t signature = 0;

  ShapeMaskSource(const BrushMaterialPaint &brush_paint,
                  const PaintModeSettings &settings,
                  const Paint &paint,
                  const Brush &brush,
                  int visible_material_channels);

  float coverage_at_uv(const float2 &uv, const int thread) const
  {
    return material::mask_source_coverage_at_uv(sampler, *brush_paint, uv, thread);
  }

  /**
   * Whether the selected source is a texture. A flat value does not modulate the coverage, so the
   * shape backends skip the shape-space UV outputs for it.
   */
  bool has_texture() const
  {
    const std::optional<eMaterialPaintChannel> channel = material::mask_source_channel_get(
        *brush_paint);
    return channel && sampler.has_texture_source(*channel);
  }
};

}  // namespace blender::ed::sculpt_paint::shape
