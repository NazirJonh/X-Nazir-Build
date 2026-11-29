/* SPDX-FileCopyrightText: 2001-2002 NaN Holding BV. All rights reserved.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <utility>

#include "MEM_guardedalloc.h"

#include "DNA_brush_types.h"
#include "DNA_layer_types.h"
#include "DNA_material_types.h"
#include "DNA_mesh_types.h"
#include "DNA_object_enums.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"
#include "DNA_screen_types.h"
#include "DNA_space_types.h"
#include "DNA_texture_types.h"
#include "DNA_view3d_types.h"

#include "BLI_array.hh"
#include "BLI_bitmap.h"
#include "BLI_kdopbvh.hh"
#include "BLI_listbase.h"
#include "BLI_map.hh"
#include "BLI_math_bits.h"
#include "BLI_math_color.h"
#include "BLI_math_color_blend.h"
#include "BLI_math_geom.h"
#include "BLI_math_matrix.h"
#include "BLI_math_matrix.hh"
#include "BLI_math_matrix_types.hh"
#include "BLI_math_vector.h"
#include "BLI_math_vector.hh"
#include "BLI_math_vector_types.hh"
#include "BLI_mutex.hh"
#include "BLI_rect.h"
#include "BLI_set.hh"
#include "BLI_span.hh"
#include "BLI_stack.h"
#include "BLI_task.h"
#include "BLI_task.hh"
#include "BLI_time.h"
#include "BLI_utildefines.h"
#include "BLI_vector.hh"
#include "BLI_vector_set.hh"

#include "BKE_attribute.hh"
#include "BKE_brush.hh"
#include "BKE_brush_mask_correction.hh"
#include "BKE_brush_material_correction.hh"
#include "BKE_bvhutils.hh"
#include "BKE_colorband.hh"
#include "BKE_customdata.hh"
#include "BKE_editmesh.hh"
#include "BKE_editmesh_bvh.hh"
#include "BKE_image.hh"
#include "BKE_image_paint_selection.hh"
#include "BKE_layer.hh"
#include "BKE_material.hh"
#include "BKE_mesh.hh"
#include "BKE_object.hh"
#include "BKE_paint.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_target.hh"
#include "BKE_paint_types.hh"
#include "BKE_report.hh"
#include "BKE_screen.hh"

#include "BLT_translation.hh"
#include "bmesh.hh"

#include "DEG_depsgraph.hh"

#include "GPU_immediate.hh"
#include "GPU_state.hh"

#include "../paint_intern.hh"
#include "../paint_clone.hh"
#include "../paint_clone_2d.hh"
#include "../paint_clone_stroke.hh"
#include "paint_area_plane_2d.hh"
#include "paint_material_blend.hh"
#include "paint_image_2d_mask_coverage.hh"
#include "paint_material_source.hh"
#include "paint_mask_coverage_cache.hh"

#include "ED_brush_layer_source.hh"
#include "ED_image.hh"
#include "ED_image_paint_symmetry.hh"
#include "ED_paint.hh"
#include "ED_screen.hh"
#include "ED_space_api.hh"
#include "ED_uvedit.hh"
#include "ED_view3d.hh"

#include "IMB_colormanagement.hh"
#include "IMB_imbuf.hh"
#include "IMB_imbuf_types.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "UI_resources.hh"
#include "UI_view2d.hh"

#include "../paint_intern.hh"
#include "mesh_brush_common.hh"
#include "../selection/paint_image_select_gradient.hh"
#include "../selection/paint_image_select_gesture.hh"
#include "../selection/paint_image_select_intern.hh"
#include "paint_image_uv_geom.hh"
#include "paint_image_uv_symmetry.hh"
#include "paint_dab_timing.hh"
#include "sculpt_intern.hh"

namespace blender {

/* Opt-in stdout timing of the PBR paint dab (see paint_dab_timing.hh). */
using ed::sculpt_paint::paint_dab_timer_count_dab;
using ed::sculpt_paint::paint_dab_timer_count_event;
using ed::sculpt_paint::paint_dab_timer_first_report;
using ed::sculpt_paint::paint_dab_timer_stroke_end;
using ed::sculpt_paint::PaintDabTimer;
using ed::sculpt_paint::PAINT_DAB_TIMER_DAB_TOTAL;
using ed::sculpt_paint::PAINT_DAB_TIMER_2D_AP_PREPARE;
using ed::sculpt_paint::PAINT_DAB_TIMER_2D_AP_COVERAGE;
using ed::sculpt_paint::PAINT_DAB_TIMER_2D_AP_FILL;
using ed::sculpt_paint::PAINT_DAB_TIMER_2D_AP_BLEND;
using ed::sculpt_paint::PAINT_DAB_TIMER_2D_DIRTY;
using ed::sculpt_paint::PAINT_DAB_TIMER_2D_BRUSH_BUILD;
using ed::sculpt_paint::PAINT_DAB_TIMER_2D_BRUSH_BLEND;
using ed::sculpt_paint::PAINT_DAB_TIMER_2D_IMAGE_UPDATE;
using ed::sculpt_paint::PAINT_DAB_TIMER_2D_REDRAW_NOTIFY;

static float paint_2d_selection_mask_sample(
    const Scene * /*scene*/, const Image *image, int tile_number, int x, int y)
{
  /* Combines the user-authored mask with the derived face-selection masks; returns 1.0 when
   * neither constrains the pixel. */
  return BKE_image_paint_selection_blend_sample(image, tile_number, x, y);
}

static float paint_2d_selection_blend_sample_bilinear(
    const Scene * /*scene*/, const Image *image, int tile_number, const float fx, const float fy)
{
  /* Combines the user-authored mask with the derived face-selection masks; returns 1.0 when
   * neither constrains the pixel. */
  return BKE_image_paint_selection_blend_sample_bilinear(image, tile_number, fx, fy);
}

/* Brush constraint: binary inside-test (hard edge, no feather weighting). */
static bool paint_2d_selection_mask_is_inside(const Image *image, int tile_number, int x, int y)
{
  /* User-authored part: unchanged hard binary test, applied only when an actual user selection
   * exists. */
  if (BKE_image_paint_selection_mask_has_any(image) &&
      BKE_image_paint_selection_mask_sample(image, tile_number, x, y) <=
          IMAGE_PAINT_SELECTION_MASK_THRESHOLD)
  {
    return false;
  }
  /* Derived face-selection part: blocks pixels outside the selected faces while the derived state
   * is active, and is a no-op otherwise. */
  return BKE_image_paint_selection_face_mask_sample(image, tile_number, x, y) >
         IMAGE_PAINT_SELECTION_MASK_THRESHOLD;
}

/* Brush Painting for 2D image editor */

/* Defines and Structs */

struct BrushPainterCache {
  bool is_float; /* need float imbuf? */
  bool is_data;  /* is non-color data? */
  bool is_srgb;  /* is the byte colorspace sRGB? */
  const ColorSpace *byte_colorspace;
  bool invert;

  bool is_texbrush;
  bool is_maskbrush;

  int lastdiameter;
  float last_tex_rotation;
  float last_mask_rotation;
  float last_pressure;

  ImBuf *ibuf;
  ImBuf *texibuf;
  ushort *tex_mask;
  ushort *tex_mask_old;
  uint tex_mask_old_w;
  uint tex_mask_old_h;

  CurveMaskCache curve_mask_cache;

  // int image_size[2]; /* UNUSED. */
};

/**
 * Affine mapping from a brush image-buffer pixel `(x, y)` to a texture sample coordinate:
 * `texco = origin + x * basis_x + y * basis_y`.
 *
 * A full 2D basis rather than an axis-aligned `rctf` (translation + per-axis scale), because two
 * features need an oriented frame: canvas rotation, which keeps the painted texture locked to the
 * view, and Roll, which orients the brush buffer along the stroke trajectory. The `rctf` case is
 * the special case `basis_x = {xmax, 0}`, `basis_y = {0, ymax}`, `origin = {xmin, ymin}`.
 */
struct BrushImbufMapping {
  float2 origin = float2(0.0f, 0.0f);
  float2 basis_x = float2(1.0f, 0.0f);
  float2 basis_y = float2(0.0f, 1.0f);
};

struct BrushPainter {
  Scene *scene;
  const Paint *paint;
  Brush *brush;

  /* Store initial starting points for perlin noise on the beginning of each stroke when using
   * color jitter. */
  std::optional<float3> initial_hsv_jitter;

  bool firsttouch; /* first paint op */

  ImagePool *pool; /* image pool */
  /* Affine mapping from a brush image-buffer pixel to a texture sample coordinate; a full 2D
   * basis so canvas rotation and Roll frames can both be represented. See #brush_imbuf_tex_co. */
  BrushImbufMapping tex_mapping;  /* texture coordinate mapping */
  BrushImbufMapping mask_mapping; /* mask texture coordinate mapping */

  bool cache_invert;

  /**
   * When set, Mode=`Material` overrides draw color with a channel color:
   * RGB for Base Color / Normal, or grayscale `(v, v, v)` for scalar channels.
   */
  bool use_material_channel_color = false;
  /**
   * The #IMB_BlendMode this material channel paints with, or -1 outside material channel strokes,
   * where #Brush.blend applies. Resolved by #BKE_paint_material_channel_blend_mode so that the
   * Image Editor and the Sculpt viewport cannot drift apart on what a channel blends like.
   */
  short material_channel_blend = -1;
  /**
   * An Erase brush stroke without invert. It paints one constant color per target (the mask fill,
   * or nothing that ERASE_ALPHA reads), so a brush texture only scales the strength: its color is
   * never used.
   */
  bool material_erase = false;
  float material_channel_color[3] = {};

  /**
   * Shared across the root Image Editor stroke and every extra material-map painter. Null when
   * this is not a Mode=`Material` stroke, or when invert/erase must not read sources.
   */
  std::shared_ptr<ed::sculpt_paint::material::ChannelSourceSet> channel_sources;
  /** Lookup table of the brush's Mask texture for this stroke. Null without a Mask texture. */
  std::shared_ptr<bke::BrushMaskLut> mask_lut;
  /** Resolved spatial Mask correction for this stroke. Like #mask_lut it assumes the Mask settings
   * stay fixed for the stroke; it keeps `prepare()`, the image acquire and the map lookup out of
   * the per-texel loop. Resolved by the Area Plane coverage builder before its parallel loop, never
   * lazily from a worker thread. */
  mutable std::optional<BrushMaskCorrectionSampler> mask_correction_sampler;
  /**
   * Evaluated-mesh triangles for #MTEX_MAP_MODE_AREA in the Image Editor. Shared by extra
   * material-map painters. Null when this stroke does not use Area Plane, or when the mesh/UV
   * could not be copied (then AREA falls back to View Plane).
   */
  std::shared_ptr<ed::sculpt_paint::AreaPlaneMesh> area_plane_mesh;
  /**
   * Multi-object (shared material) stroke: Area Plane meshes of the OTHER objects participating
   * in this Image Editor stroke (objects in sculpt/texture-paint mode sharing the active object's
   * active material). The channel images are shared by all of them, so pixel writes already land
   * on every surface; each secondary mesh exists to place the mirrored dab at ITS OWN island's UV
   * (see #paint_2d_secondary_mesh_symmetry_dabs). Empty for single-object strokes.
   */
  Vector<std::shared_ptr<ed::sculpt_paint::AreaPlaneMesh>> secondary_area_plane_meshes;
  /** Which material paint channel this painter writes. Only meaningful when
   * #use_material_channel_color is set. */
  eMaterialPaintChannel material_channel = PAINT_MATERIAL_CHANNEL_BASE_COLOR;
  /**
   * Randomize Color transform for the current dab, as
   * #BKE_paint_stroke_color_jitter_factors_get returns it: (additive hue offset, saturation
   * scale, value scale). Resolved once per dab where the stroke color is resolved, and applied to
   * the sampled source texels so a texture-driven Base Color stroke randomizes exactly like a
   * value-driven one. Identity when the jitter is inactive.
   */
  float3 dab_color_jitter = float3(0.0f, 1.0f, 1.0f);
  /** True when Alpha is set to mask the stroke; other channels' dab coverage is scaled by the
   * Alpha source (or its slider fallback). The Alpha channel itself is never clipped this way. */
  /**
   * True when this painter writes a Mask target and #material_channel is the one channel whose
   * source texture drives the mask value (#material::mask_source_channel_get), not a channel of
   * its own. A Base Color source is then reduced to its luminance, and an Alpha source is a plain
   * scalar rather than the Alpha destination.
   */
  bool material_mask_source = false;
  /**
   * The Mask Source's invert (#material::mask_source_invert_get), resolved once when the painter
   * picked up its source. Applied where the coverage is consumed, never inside the per-texel
   * sampler (which keeps returning the raw, un-mirrored grey).
   */
  bool mask_source_invert = false;
  /**
   * The Mask Source's precomputed coverage, shared across strokes by the module's registry, or
   * null when the source is not cacheable (procedural texture, layer bake, oversized image) and
   * the per-texel path stays in charge.
   */
  std::shared_ptr<const ed::sculpt_paint::material::MaskSourceCoverage> mask_source_coverage;
  /**
   * Dab-pixel → sample-coordinate mapping for the shared source #MTex, built per dab in
   * #brush_painter_2d_refresh_cache and consumed by #paint_2d_sample_channel_source.
   *
   * View / Random / Stencil are produced by #brush_painter_2d_tex_mapping and carry region
   * coordinates. Tiled is built separately: its origin holds the screen-space phase `region / zoom`
   * while `du`/`dv` stay at one dab pixel, because #BKE_brush_sample_tex_3d divides by
   * #PaintRuntime.start_pixel_radius rather than by a zoomed radius.
  */
  BrushImbufMapping source_mapping = {};
  /** Dab-pixel to target-canvas UV mapping, used only by Baked Target UV sources. */
  BrushImbufMapping source_target_uv_mapping = {};
  /**
   * Per-dab copies of the sampled source #MTex, remapped to the 2D mapping mode and indexed by
   * #eMaterialPaintChannel. #BKE_brush_sample_tex_3d has no Area Plane branch (AREA would sample
   * (0, 0) on every pixel), so the mode has to be rewritten before sampling; caching the rewrite
   * per dab keeps a ~220 byte struct copy and the mapping-mode lookup out of the per-pixel loop.
   *
   * Refreshed by #paint_2d_source_mtex_2d_update alongside #source_mapping. Only the channels
   * #paint_2d_apply_material_sources actually reads are filled; the rest stay default.
   */
  std::array<MTex, PAINT_MATERIAL_CHANNEL_NUM> source_mtex_2d;
  /**
   * Per-dab direct-sampling plan for each channel in #source_mtex_2d, shared with the Sculpt path
   * so both agree on where a source lands. #DirectSampleKind::Disabled means this channel must go
   * through #BKE_brush_sample_tex_3d instead.
   */
  std::array<ed::sculpt_paint::material::DirectSampleLayout, PAINT_MATERIAL_CHANNEL_NUM>
      source_layouts;
};

struct ImagePaintRegion {
  int destx, desty;
  int srcx, srcy;
  int width, height;
};

enum ImagePaintTileState {
  PAINT2D_TILE_UNINITIALIZED = 0,
  PAINT2D_TILE_MISSING,
  PAINT2D_TILE_READY,
};

struct ImagePaintTile {
  ImageUser iuser;
  ImBuf *canvas = nullptr;
  float radius_fac = 0.0f;
  int size[2] = {};
  float uv_origin[2] = {}; /* Stores the position of this tile in UV space. */
  bool need_redraw = false;
  BrushPainterCache cache = {};

  ImagePaintTileState state = PAINT2D_TILE_UNINITIALIZED;

  float last_paintpos[2] = {};  /* position of last paint op */
  float start_paintpos[2] = {}; /* position of first paint */
};

struct ImagePaintState {
  BrushPainter *painter;
  SpaceImage *sima;
  ARegion *region;
  View2D *v2d;
  Scene *scene;
  const Paint *paint;

  Brush *brush;
  short brush_type, blend;
  Image *image;
  ImBuf *clonecanvas;

  bool do_masking;

  int symmetry;

  ImagePaintTile *tiles;
  int num_tiles;

  BlurKernel *blurkernel;

  /**
   * Owned secondary stroke states for Mode=MATERIAL multi-map write.
   * Primary target is this state; extras are additional Principled maps.
   * Only the root stroke handle owns extras (extras themselves have none).
   */
  ImagePaintState **material_extra_states;
  int material_extra_states_num;

  /**
   * Whether any redraw of this state's image wrote pixels during the stroke. The stroke-end
   * full-update mark reads it: the paint-layer bake subscriptions treat a full-update mark as
   * "everything changed", so a state whose image the stroke never touched must not leave one
   * behind, or every effect row reading that image re-bakes its whole canvas for nothing.
   *
   * No default initializer: #ImagePaintState is created with #MEM_new_zeroed, which requires a
   * trivially default-constructible type.
   */
  bool stroke_had_redraw;

  /**
   * Clone Stamp: layer/channel targets and their ImBuf locks for this stroke, built on the first
   * dab. Owned here -- the 2D path must release its own locks rather than relying on another
   * module's stroke-done hook to notice them.
   *
   * No default initializer: #ImagePaintState is created with #MEM_new_zeroed, which requires a
   * trivially default-constructible type.
   */
  ed::sculpt_paint::clone::CloneStrokeRuntime *clone_runtime;

  /**
   * The stroke belongs to the 2D Clone Stamp, plus what its dab path needs to build targets.
   * Dabs stamp through the PBR clone core instead of the tile pipeline below, which would
   * otherwise paint the brush color on top of the stamp.
   *
   * No default initializer: #ImagePaintState is created with #MEM_new_zeroed, which requires a
   * trivially default-constructible type.
   */
  ed::sculpt_paint::clone::Clone2DStrokeContext clone_context;
};

static BrushPainter *brush_painter_2d_new(Scene *scene,
                                          const Paint *paint,
                                          Brush *brush,
                                          bool invert)
{
  BrushPainter *painter = MEM_new<BrushPainter>(__func__);

  painter->brush = brush;
  painter->scene = scene;
  painter->paint = paint;
  if (BKE_brush_color_jitter_get_settings(paint, brush)) {
    painter->initial_hsv_jitter = seed_hsv_jitter();
  }
  painter->firsttouch = true;
  painter->cache_invert = invert;

  return painter;
}

static void brush_painter_2d_require_imbuf(Brush *brush,
                                           ImagePaintTile *tile,
                                           bool is_float,
                                           bool is_data,
                                           bool is_srgb,
                                           const ColorSpace *byte_colorspace,
                                           bool invert)
{
  BrushPainterCache *cache = &tile->cache;

  if (cache->is_float != is_float) {
    if (cache->ibuf) {
      IMB_freeImBuf(cache->ibuf);
    }
    if (cache->tex_mask) {
      MEM_delete(cache->tex_mask);
    }
    if (cache->tex_mask_old) {
      MEM_delete(cache->tex_mask_old);
    }
    cache->ibuf = nullptr;
    cache->tex_mask = nullptr;
    cache->lastdiameter = -1; /* force ibuf create in refresh */
  }

  cache->is_float = is_float;
  cache->is_data = is_data;
  cache->is_srgb = is_srgb;
  cache->byte_colorspace = byte_colorspace;
  cache->invert = invert;
  cache->is_texbrush = (brush->mtex.tex &&
                        brush->image_brush_type == IMAGE_PAINT_BRUSH_TYPE_DRAW) ?
                           true :
                           false;
  cache->is_maskbrush = BKE_brush_material_mask_texture_active(*brush);
}

static void brush_painter_cache_2d_free(BrushPainterCache *cache)
{
  if (cache->ibuf) {
    IMB_freeImBuf(cache->ibuf);
  }
  if (cache->texibuf) {
    IMB_freeImBuf(cache->texibuf);
  }
  paint_curve_mask_cache_free_data(&cache->curve_mask_cache);
  if (cache->tex_mask) {
    MEM_delete(cache->tex_mask);
  }
  if (cache->tex_mask_old) {
    MEM_delete(cache->tex_mask_old);
  }
}

static void brush_imbuf_tex_co(const BrushImbufMapping &mapping, int x, int y, float texco[3])
{
  texco[0] = mapping.origin[0] + x * mapping.basis_x[0] + y * mapping.basis_y[0];
  texco[1] = mapping.origin[1] + x * mapping.basis_x[1] + y * mapping.basis_y[1];
  texco[2] = 0.0f;
}

/**
 * Image Editor 3D mapping has no view ray. Area Plane is handled by the surface→UV rasterizer
 * when #BrushPainter.area_plane_mesh is valid; this remap is only the fallback (no mesh/UV, or
 * 3D mapping which is out of scope for this path). Shared mapping defaults to Area Plane, so
 * skipping the fallback would silently paint the slider instead of the assigned source image.
 */
static short paint_2d_source_map_mode_for_2d(const short map_mode)
{
  if (ELEM(map_mode, MTEX_MAP_MODE_AREA, MTEX_MAP_MODE_3D)) {
    return MTEX_MAP_MODE_VIEW;
  }
  return map_mode;
}

static short paint_2d_source_map_mode_for(const BrushPainter *painter, const int channel)
{
  const auto &source = painter->channel_sources->source(channel);
  if (!ed::sculpt_paint::material::channel_source_kind_has_placement(source.kind)) {
    return MTEX_MAP_MODE_TILED;
  }
  return source.mtex->brush_map_mode;
}

static bool paint_2d_channel_source_usable_2d(const BrushPainter *painter,
                                              const eMaterialPaintChannel channel)
{
  if (painter->channel_sources == nullptr) {
    return false;
  }
  const ed::sculpt_paint::material::ChannelSourceSet::ChannelSource &source =
      painter->channel_sources->source(channel);
  return source.usable;
}

/**
 * True when a channel's texel is a whole colour rather than one scalar replicated across the
 * channels: every #MaterialPaintChannelInfo::is_color channel, and Normal besides, whose three
 * components are stored as a colour even though they are a direction.
 */
static bool paint_2d_channel_writes_rgb(const int channel)
{
  return BKE_paint_material_channel_info(eMaterialPaintChannel(channel)).is_color ||
         channel == PAINT_MATERIAL_CHANNEL_NORMAL;
}

/**
 * True when #paint_2d_apply_material_sources will actually overwrite \a rgba's RGB for the
 * painter's active channel, so the brush-texture colorspace encode and Color tint below it
 * must be skipped to avoid being clobbered (or, when this is false, must still run).
 */
static bool paint_2d_material_channel_replaces_rgb(const BrushPainter *painter)
{
  /* A Mask source texture scales the dab's coverage instead (see #BrushPainter.material_mask_source),
   * so the brush color stays the written value. */
  return painter->use_material_channel_color && !painter->material_mask_source &&
         paint_2d_channel_source_usable_2d(painter, painter->material_channel);
}

/**
 * True when a byte source is already stored in the canvas encoding, so decode-to-linear then
 * encode-to-canvas is an identity. Shared by the View Plane dab batch fill and Area Plane raster.
 */
static bool paint_2d_area_source_matches_canvas_encoding(
    const ed::sculpt_paint::material::ChannelSourceSet::ChannelSource &source,
    const BrushPainterCache *cache)
{
  if (cache->is_data) {
    return false;
  }
  if (cache->is_srgb) {
    return source.colorspace == nullptr ||
           IMB_colormanagement_space_is_srgb(source.colorspace);
  }
  if (cache->byte_colorspace != nullptr) {
    return source.colorspace == cache->byte_colorspace;
  }
  return false;
}

/**
 * Shared PBR source mapping (not per-channel #source_mtex). Falls back to the sampled channel's
 * effective #MTex when the brush pointer is missing.
 */
static short paint_2d_shared_source_map_mode(const BrushPainter *painter)
{
  if (painter->brush != nullptr && painter->brush->material_paint != nullptr) {
    return painter->brush->material_paint->shared_source_mapping.brush_map_mode;
  }
  if (paint_2d_channel_source_usable_2d(painter, painter->material_channel)) {
    return paint_2d_source_map_mode_for(painter, painter->material_channel);
  }
  if (paint_2d_channel_source_usable_2d(painter, PAINT_MATERIAL_CHANNEL_ALPHA)) {
    return paint_2d_source_map_mode_for(painter, PAINT_MATERIAL_CHANNEL_ALPHA);
  }
  return MTEX_MAP_MODE_VIEW;
}

/**
 * Refresh #BrushPainter.source_mtex_2d for the channels the next dab will sample.
 *
 * The shared mapping mode is a per-stroke property, and each source #MTex only differs from its
 * stored form by that one field, so the rewrite is hoisted here out of the per-pixel sampler.
 * Call sites must keep this in step with #BrushPainter.source_mapping.
 */
static void paint_2d_source_mtex_2d_update(BrushPainter *painter)
{
  const eMTex_BrushMapMode map_mode = eMTex_BrushMapMode(
      paint_2d_source_map_mode_for_2d(paint_2d_shared_source_map_mode(painter)));
  /* Fill every usable channel so extra material painters can copy the plan instead of rebuilding
   * it. The per-pixel sampler still only reads this painter's own channel and Alpha. */
  for (int i = 0; i < PAINT_MATERIAL_CHANNEL_NUM; i++) {
    const eMaterialPaintChannel channel = eMaterialPaintChannel(i);
    if (!paint_2d_channel_source_usable_2d(painter, channel)) {
      continue;
    }
    if (!ed::sculpt_paint::material::channel_source_kind_has_placement(
            painter->channel_sources->source(channel).kind))
    {
      painter->source_layouts[channel] = ed::sculpt_paint::material::DirectSampleLayout{};
      continue;
    }
    MTex &mtex_2d = painter->source_mtex_2d[channel];
    mtex_2d = dna::shallow_copy(*painter->channel_sources->source(channel).mtex);
    mtex_2d.brush_map_mode = map_mode;
    /* The shared mapping owns the channel flip; the texture-engine fallback samples this copy and
     * must see the same static bits the direct layout resolves. */
    ed::sculpt_paint::material::material_source_mtex_apply_flip(*painter->brush, mtex_2d);

    /* Plan the direct sample against the remapped #MTex, not the stored one, so the layout uses
     * the 2D mapping mode. Area Plane never reaches this sampler, hence the null local matrix. */
    painter->source_layouts[channel] = ed::sculpt_paint::material::make_direct_sample_layout(
        painter->channel_sources->source(channel),
        mtex_2d,
        painter->paint->runtime,
        *painter->brush,
        nullptr);
    if (painter->material_mask_source && painter->mask_source_coverage != nullptr &&
        channel == painter->material_channel)
    {
      /* The Mask Source reads its precomputed coverage through the same placement; a no-op when
       * the buffer was not built for this source's grid. */
      ed::sculpt_paint::material::attach_direct_sample_coverage(
          painter->source_layouts[channel], *painter->mask_source_coverage);
    }
  }
}

static void paint_2d_painter_copy_shared_source(BrushPainter *dst, const BrushPainter *src)
{
  dst->source_mapping = src->source_mapping;
  dst->source_target_uv_mapping = src->source_target_uv_mapping;
  dst->tex_mapping = src->tex_mapping;
  dst->mask_mapping = src->mask_mapping;
  for (int i = 0; i < PAINT_MATERIAL_CHANNEL_NUM; i++) {
    dst->source_mtex_2d[i] = dna::shallow_copy(src->source_mtex_2d[i]);
    dst->source_layouts[i] = src->source_layouts[i];
    /* The Mask Source coverage belongs to the painter that resolved it: this painter samples its
     * own channel as a value, which must read the image, not the Mask's grey. */
    dst->source_layouts[i].coverage_pixels = nullptr;
  }
}

/**
 * Rotation of the rectangle clip in the dab, matching the texture sample in
 * #BKE_brush_sample_tex_3d. Material channel sources are placed by the shared source mapping, not
 * by #Brush.mtex, so the rectangle follows whichever texture actually lands on the canvas.
 */
static float paint_2d_curve_mask_rotation(const BrushPainter *painter)
{
  const Brush *brush = painter->brush;
  const float placement_rotation = (painter->channel_sources != nullptr &&
                                    painter->use_material_channel_color &&
                                    brush->material_paint != nullptr) ?
                                       brush->material_paint->shared_source_mapping.rot :
                                       brush->mtex.rot;
  return -placement_rotation - painter->paint->runtime->brush_rotation;
}

static const CurveMaskCache *paint_2d_matching_curve_mask(const ImagePaintState *shared_state,
                                                          const ImagePaintTile *tile,
                                                          const int diameter,
                                                          const float rotation)
{
  if (shared_state == nullptr || shared_state->tiles == nullptr ||
      shared_state->painter == nullptr || shared_state->painter->brush == nullptr)
  {
    return nullptr;
  }
  /* A rectangle mask is rasterized with its painter's placement rotation, which differs when only
   * one of the painters samples material channel sources. */
  if (shared_state->painter->brush->texture_clip_shape == BRUSH_TEXTURE_CLIP_RECTANGLE &&
      paint_2d_curve_mask_rotation(shared_state->painter) != rotation)
  {
    return nullptr;
  }
  const size_t expected = size_t(diameter) * size_t(diameter) * sizeof(ushort);
  for (int i = 0; i < shared_state->num_tiles; i++) {
    const ImagePaintTile *src_tile = &shared_state->tiles[i];
    if (src_tile->size[0] == tile->size[0] && src_tile->size[1] == tile->size[1] &&
        src_tile->cache.curve_mask_cache.curve_mask != nullptr &&
        src_tile->cache.curve_mask_cache.curve_mask_size == expected)
    {
      return &src_tile->cache.curve_mask_cache;
    }
  }
  return nullptr;
}

/**
 * The prepared "Correction Image" a raw texel sample of \a channel still owes, or null when it
 * does not: the channel has none this stroke, or its texels already came out of the correction
 * cache carrying one. The gate itself is the stroke's own (#channel_sample_correction); only the
 * painter's channel set is added here.
 */
static const BrushMaterialPaintCorrectionPrepared *paint_2d_channel_correction_get(
    const BrushPainter *painter, const eMaterialPaintChannel channel)
{
  if (painter->channel_sources == nullptr) {
    return nullptr;
  }
  return ed::sculpt_paint::material::channel_sample_correction(
      painter->channel_sources->source(channel));
}

/** Applies the channel correction to an already decoded RGB sample. Scalar channels and Normal
 * stay untouched: their sampling tail owns the scalar path. */
static void paint_2d_apply_channel_rgb_correction(const BrushPainter *painter,
                                                   const eMaterialPaintChannel channel,
                                                   float4 &rgba)
{
  /* Normal is not a color channel, so this also skips it. */
  if (!BKE_paint_material_channel_info(channel).is_color) {
    return;
  }
  const BrushMaterialPaintCorrectionPrepared *prepared = paint_2d_channel_correction_get(painter,
                                                                                         channel);
  if (prepared == nullptr) {
    return;
  }
  float rgb[3] = {rgba[0], rgba[1], rgba[2]};
  BKE_brush_material_paint_correction_apply_prepared_rgb(*prepared, rgb);
  rgba = float4(rgb[0], rgb[1], rgb[2], rgba[3]);
}

/**
 * Finish a sampled scalar of \a channel: Source Invert and "Correction Image" (and, for a channel
 * whose texels already came out of the correction cache, nothing at all - the cached texels hold
 * this function's whole answer). The old name spoke of the Alpha invert alone; the finish has long
 * covered every invertible scalar and the correction, so it now says so.
 */
static float paint_2d_scalar_source_finish(
    const BrushPainter *painter,
    const ed::sculpt_paint::material::ChannelSourceSet::ChannelSource &source,
    const eMaterialPaintChannel channel,
    const float sampled)
{
  const BrushMaterialPaint *brush_paint = painter->brush != nullptr ?
                                              painter->brush->material_paint :
                                              nullptr;
  const bool inverted = brush_paint != nullptr &&
                        ed::sculpt_paint::material::channel_source_invertible(channel) &&
                        brush_paint->channels[channel].source_invert != 0;
  /* Only an active correction may reroute the raw intensity through the clamp; an allocated but
   * disabled one used to change this engine's long-standing "untouched" behaviour. */
  if (!inverted && !source.has_correction) {
    /* Untouched, not clamped: this engine has always used the raw intensity. */
    return sampled;
  }
  BLI_assert(brush_paint != nullptr);
  /* The invertible channels' ranges are fixed, so no #PaintModeSettings is needed; the Sculpt
   * engine reaches the same result through #ed::sculpt_paint::material::scalar_source_finish. The
   * texture is a storage level, so the range is the stored one (Height mirrors around 0.5). */
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(channel);
  return ed::sculpt_paint::material::scalar_source_finish(
      *brush_paint,
      &source,
      channel,
      float2(BKE_paint_material_channel_value_encode(channel, info.value_min),
             BKE_paint_material_channel_value_encode(channel, info.value_max)),
      sampled);
}

/**
 * Sample one channel source at a dab-buffer pixel using Image Editor 2D mapping
 * (View / Tiled / Stencil / Random; Area Plane and 3D are remapped to View).
 *
 * Reads the pre-remapped #BrushPainter.source_mtex_2d, so
 * #paint_2d_source_mtex_2d_update must have run for \a channel this dab.
 *
 * \return Texture intensity (mask/factor). RGB is written to \a r_rgba in scene-linear for color
 * sources; Normal skips colorspace decode.
 */
static float paint_2d_sample_channel_source(const BrushPainter *painter,
                                             const eMaterialPaintChannel channel,
                                             const int x,
                                             const int y,
                                             const int thread,
                                             float4 &r_rgba,
                                             const bool decode_linear = true)
{
  const ed::sculpt_paint::material::ChannelSourceSet::ChannelSource &source =
      painter->channel_sources->source(channel);
  if (source.kind == ed::sculpt_paint::material::ChannelSourceKind::Constant) {
    r_rgba = source.constant_value;
    return source.constant_value.x;
  }
  if (source.kind == ed::sculpt_paint::material::ChannelSourceKind::Baked &&
      source.baked_target_uv)
  {
    float3 texco;
    brush_imbuf_tex_co(painter->source_target_uv_mapping, x, y, texco);
    float value;
    if (!painter->channel_sources->sample_baked(source, texco.x, texco.y, &value, r_rgba)) {
      r_rgba = float4(0.0f);
      return 0.0f;
    }
    /* Target-UV bakes of color channels are scene-linear, the state corrections expect. */
    paint_2d_apply_channel_rgb_correction(painter, channel, r_rgba);
    return paint_2d_scalar_source_finish(painter, source, channel, value);
  }
  float3 texco;
  brush_imbuf_tex_co(painter->source_mapping, x, y, texco);
  ImagePool *pool = painter->channel_sources->pool() != nullptr ?
                        painter->channel_sources->pool() :
                        painter->pool;
  const bke::PaintRuntime *paint_runtime = painter->paint->runtime;
  float intensity;
  /* True when #BKE_brush_sample_tex_3d already ran its own decode below, which rules out the
   * source-level decode that follows. The direct sampler never decodes. The fallback samples with
   * the #eBrushTextureSlot::ChannelSource contract, so like the direct path (#sample_direct_layout)
   * it applies the shared source flip but never #Brush.mtex's own flip or invert: one PBR channel
   * reads the same on both paths. */
  bool decoded_by_engine = false;

  const ed::sculpt_paint::material::DirectSampleLayout &layout = painter->source_layouts[channel];
  const bool sampled_direct = ed::sculpt_paint::material::sample_direct_layout(
      layout, float3(0.0f), float2(texco.x, texco.y), &intensity, r_rgba);
  if (!sampled_direct)
  {
    if (ELEM(source.kind,
             ed::sculpt_paint::material::ChannelSourceKind::Image,
             ed::sculpt_paint::material::ChannelSourceKind::Baked))
    {
      /* Image and brush-mapped Baked sources have no #Tex for the texture engine to evaluate;
       * see the same guard in #sample_channel_source_with_layout. */
      r_rgba = float4(0.0f);
      return 0.0f;
    }
    const MTex &mtex_2d = painter->source_mtex_2d[channel];
    intensity = BKE_brush_sample_tex_3d(painter->paint,
                                        painter->brush,
                                        &mtex_2d,
                                        eBrushTextureSlot::ChannelSource,
                                        texco,
                                        r_rgba,
                                        thread,
                                        pool);
    decoded_by_engine = paint_runtime != nullptr && paint_runtime->do_linear_conversion;
  }

  const bool is_normal = channel == PAINT_MATERIAL_CHANNEL_NORMAL;
  /* #BKE_brush_sample_tex_3d decodes with the brush texture's colorspace when that flag is set,
   * which is the wrong space for a per-channel source. Only apply the source's own decode when
   * that brush-level conversion did not already run. */
  if (decode_linear && !is_normal && source.do_linear_conversion && !decoded_by_engine) {
    IMB_colormanagement_colorspace_to_scene_linear_v3(r_rgba, source.colorspace);
  }
  if (source.flip_green_channel) {
    r_rgba[1] = 1.0f - r_rgba[1];
  }
  /* "Correction Image": only when this call produced the decoded color. The batched view-dab path
   * passes decode_linear=false and applies the correction after its own batch decode, so the two
   * engines and both 2D paths all correct the same scene-linear state. */
  if (decode_linear) {
    paint_2d_apply_channel_rgb_correction(painter, channel, r_rgba);
  }
  return paint_2d_scalar_source_finish(painter, source, channel, intensity);
}

/**
 * The 0..1 clamp plus the Mask Source's invert, resolved once per stroke on the painter. See
 * #BKE_brush_mask_coverage_finish for the rule itself.
 */
static float paint_2d_mask_coverage_finish(const BrushPainter *painter, const float raw)
{
  return ed::sculpt_paint::material::mask_coverage_finish_2d(painter->mask_source_invert, raw);
}

/** The source coordinate of a dab-buffer texel for \a source's placement. */
static float3 paint_2d_source_texco(const BrushPainter *painter,
                                    const ed::sculpt_paint::material::ChannelSourceSet::ChannelSource
                                        &source,
                                    const int x,
                                    const int y)
{
  float3 texco;
  const BrushImbufMapping &mapping =
      (source.kind == ed::sculpt_paint::material::ChannelSourceKind::Baked &&
       source.baked_target_uv) ?
          painter->source_target_uv_mapping :
          painter->source_mapping;
  brush_imbuf_tex_co(mapping, x, y, texco);
  return texco;
}

/**
 * Mask Source coverage at a dab-buffer texel: cache or per-texel sample, decided in the dedicated
 * module, and returned already clamped and inverted. Callers only apply it.
 */
static float paint_2d_mask_source_coverage(const BrushPainter *painter,
                                           const int x,
                                           const int y,
                                           const int thread)
{
  const ed::sculpt_paint::material::ChannelSourceSet::ChannelSource &source =
      painter->channel_sources->source(painter->material_channel);
  ed::sculpt_paint::material::MaskCoverageSample2D params;
  params.channel = painter->material_channel;
  params.sources = painter->channel_sources.get();
  params.source = &source;
  params.layout = &painter->source_layouts[painter->material_channel];
  params.coverage = painter->mask_source_coverage.get();
  params.mtex = &painter->source_mtex_2d[painter->material_channel];
  params.paint = painter->paint;
  params.brush = painter->brush;
  params.pool = painter->channel_sources->pool() != nullptr ? painter->channel_sources->pool() :
                                                              painter->pool;
  return paint_2d_mask_coverage_finish(
      painter,
      ed::sculpt_paint::material::mask_coverage_sample_2d(
          params, paint_2d_source_texco(painter, source, x, y), thread));
}

static bool paint_2d_view_dab_material_batch_enabled(const BrushPainter *painter)
{
  if (!painter->use_material_channel_color || painter->channel_sources == nullptr) {
    return false;
  }
  return paint_2d_channel_source_usable_2d(painter, painter->material_channel);
}

static bool paint_2d_color_jitter_active(const BrushPainter *painter)
{
  const float3 &jitter = painter->dab_color_jitter;
  return jitter[0] != 0.0f || jitter[1] != 1.0f || jitter[2] != 1.0f;
}

/**
 * Brush dab coverage for the View Plane path. When a material channel source supplies RGB, the
 * brush texture is still sampled for alpha but its RGB and any post-sample colorspace conversion
 * are unused.
 */
static float paint_2d_view_dab_brush_coverage(const BrushPainter *painter,
                                              const BrushImbufMapping *tex_mapping,
                                              const MTex *mtex,
                                              const bool is_texbrush,
                                              const int x,
                                              const int y,
                                              const int thread,
                                              ImagePool *pool,
                                              float4 &r_brush_rgba)
{
  if (!is_texbrush) {
    return 1.0f;
  }
  float3 texco;
  brush_imbuf_tex_co(*tex_mapping, x, y, texco);
  /* The caller hands in #Brush.mtex: the brush texture slot, whose alpha is the dab coverage. */
  BKE_brush_sample_tex_3d(painter->paint,
                          painter->brush,
                          mtex,
                          eBrushTextureSlot::Brush,
                          texco,
                          r_brush_rgba,
                          thread,
                          pool);
  return r_brush_rgba[3];
}

/**
 * Batch fill for View Plane dabs driven by PBR channel sources.
 *
 * Mirrors the Area Plane strategy: sample raw texels in parallel, #decode_linear_batch once, then
 * encode and write. Skips per-pixel OCIO and brush RGB work when the channel source replaces color.
 */
static void paint_2d_view_dab_fill_material_batch(BrushPainter *painter,
                                                  ImagePaintTile *tile,
                                                  const BrushImbufMapping *tex_mapping,
                                                  const float brush_rgb[3],
                                                  const bool is_texbrush,
                                                  const int x0,
                                                  const int y0,
                                                  const int w,
                                                  const int h,
                                                  ImBuf *ibuf,
                                                  ImBuf *texibuf)
{
  const Brush *brush = painter->brush;
  const MTex *brush_mtex = &brush->mtex;
  BrushPainterCache *cache = &tile->cache;
  ImagePool *pool = painter->pool;
  const bool is_float = cache->is_float;
  const int ibuf_stride = ibuf->x;
  const int64_t pixel_num = int64_t(w) * int64_t(h);
  if (pixel_num <= 0) {
    return;
  }

  const eMaterialPaintChannel channel = painter->material_channel;
  const bool channel_usable = paint_2d_channel_source_usable_2d(painter, channel);
  /* A Mask source texture is the dab's coverage and leaves the written value to the brush, so
   * earlier strokes survive where the texture is black. */
  const bool mask_coverage = channel_usable && painter->material_mask_source;
  const bool color_override = channel_usable && !mask_coverage;
  const bool is_normal = channel == PAINT_MATERIAL_CHANNEL_NORMAL;
  const bool is_color = paint_2d_channel_writes_rgb(channel);

  Array<float3> colors(pixel_num);
  Array<float> coverages(pixel_num);

  threading::parallel_for(IndexRange(h), 8, [&](const IndexRange y_range) {
    const int thread = BLI_task_parallel_thread_id(nullptr);
    float4 brush_rgba;
    for (const int64_t y_index : y_range) {
      const int y = y0 + int(y_index);
      for (int x = x0; x < x0 + w; x++) {
        const int64_t i = y_index * w + (x - x0);
        float coverage = paint_2d_view_dab_brush_coverage(
            painter, tex_mapping, brush_mtex, is_texbrush, x, y, thread, pool, brush_rgba);

        if (mask_coverage) {
          coverage *= paint_2d_mask_source_coverage(painter, x, y, thread);
          colors[i] = float3(brush_rgb[0], brush_rgb[1], brush_rgb[2]);
        }
        else if (channel_usable) {
          float4 sampled;
          const float intensity = paint_2d_sample_channel_source(
              painter, channel, x, y, thread, sampled, is_color);
          if (is_color) {
            colors[i] = float3(sampled[0], sampled[1], sampled[2]);
          }
          else {
            colors[i] = float3(intensity, intensity, intensity);
          }
        }
        else {
          colors[i] = float3(brush_rgb[0], brush_rgb[1], brush_rgb[2]);
        }

        coverages[i] = coverage;
      }
    }
  });

  if (color_override) {
    const ed::sculpt_paint::material::ChannelSourceSet::ChannelSource &source =
        painter->channel_sources->source(channel);
    const bke::PaintRuntime *paint_runtime = painter->paint->runtime;
    /* Scalar channels carry a value, not a color: decoding it as sRGB would bend it. */
    const bool batch_decode = is_color && !is_normal && source.do_linear_conversion &&
                              (paint_runtime == nullptr || !paint_runtime->do_linear_conversion);
    /* The batch decode runs after sampling, so this is where a color channel's correction belongs.
     * Forcing the decode keeps Levels/HSV/Invert in scene-linear space even when the source
     * happens to match the canvas encoding. */
    const bool correct_colors = is_color &&
                                paint_2d_channel_correction_get(painter, channel) != nullptr;
    const bool skip_colorspace = batch_decode && !correct_colors &&
                                 paint_2d_area_source_matches_canvas_encoding(source, cache);
    const bool apply_color_jitter = channel == PAINT_MATERIAL_CHANNEL_BASE_COLOR &&
                                    paint_2d_color_jitter_active(painter);
    /* A source that already matches the canvas encoding can skip the round-trip normally. Base
     * Color jitter is defined in scene-linear space, so that optimization is not valid while it
     * is active. */
    if (batch_decode && (!skip_colorspace || apply_color_jitter)) {
      ed::sculpt_paint::material::ChannelSourceSampler::decode_linear_batch(colors,
                                                                            source.colorspace);
    }
    if (correct_colors) {
      ed::sculpt_paint::material::ChannelSourceSampler::apply_correction_batch(colors, source);
    }
    /* Randomize Color on sampled Base Color texels while the array is scene-linear. */
    if (apply_color_jitter) {
      BKE_paint_stroke_color_jitter_apply(painter->dab_color_jitter, colors);
    }
    /* #paint_2d_sample_channel_source already flips green per-texel above; flipping the whole
     * array again here would cancel it back out. */
    if ((!skip_colorspace || apply_color_jitter) && !is_normal && !cache->is_data && !is_float &&
        cache->byte_colorspace != nullptr)
    {
      IMB_colormanagement_scene_linear_to_colorspace(reinterpret_cast<float *>(colors.data()),
                                                     w,
                                                     h,
                                                     3,
                                                     cache->byte_colorspace);
    }
  }

  uchar *ibuf_byte_data = ibuf->byte_data_for_write();
  float *ibuf_float_data = ibuf->float_data_for_write();
  uchar *texibuf_byte_data = texibuf != nullptr ? texibuf->byte_data_for_write() : nullptr;
  float *texibuf_float_data = texibuf != nullptr ? texibuf->float_data_for_write() : nullptr;

  threading::parallel_for(IndexRange(pixel_num), 4096, [&](const IndexRange range) {
    for (const int64_t i : range) {
      const int local_x = int(i % w);
      const int local_y = int(i / w);
      const int x = x0 + local_x;
      const int y = y0 + local_y;
      const int buf_idx = y * ibuf_stride + x;

      float4 rgba(colors[i].x, colors[i].y, colors[i].z, coverages[i]);

      if (is_float) {
        float *bf = ibuf_float_data + buf_idx * 4;
        mul_v3_v3fl(bf, rgba, rgba[3]);
        bf[3] = rgba[3];
        if (texibuf_float_data != nullptr) {
          copy_v4_v4(texibuf_float_data + buf_idx * 4, rgba);
        }
      }
      else {
        uchar crgba[4];
        rgb_float_to_uchar(crgba, rgba);
        crgba[3] = unit_float_to_uchar_clamp(rgba[3]);

        ibuf_byte_data[buf_idx * 4 + 0] = crgba[0];
        ibuf_byte_data[buf_idx * 4 + 1] = crgba[1];
        ibuf_byte_data[buf_idx * 4 + 2] = crgba[2];
        ibuf_byte_data[buf_idx * 4 + 3] = crgba[3];
        if (texibuf_byte_data != nullptr) {
          texibuf_byte_data[buf_idx * 4 + 0] = crgba[0];
          texibuf_byte_data[buf_idx * 4 + 1] = crgba[1];
          texibuf_byte_data[buf_idx * 4 + 2] = crgba[2];
          texibuf_byte_data[buf_idx * 4 + 3] = crgba[3];
        }
      }
    }
  });
}

/** Replace slider RGB with the channel source (canvas colorspace). */
static void paint_2d_apply_material_sources(const BrushPainter *painter,
                                            const BrushPainterCache *cache,
                                            const int x,
                                            const int y,
                                            const int thread,
                                            float4 &rgba)
{
  if (!painter->use_material_channel_color || painter->channel_sources == nullptr) {
    return;
  }

  if (paint_2d_channel_source_usable_2d(painter, painter->material_channel)) {
    const float coverage = rgba[3];
    if (painter->material_mask_source) {
      /* Coverage, not value: the brush color already in rgba is what gets written. */
      rgba[3] = coverage * paint_2d_mask_source_coverage(painter, x, y, thread);
      return;
    }
    float4 sampled;
    const bool is_normal = painter->material_channel == PAINT_MATERIAL_CHANNEL_NORMAL;
    const bool is_color = paint_2d_channel_writes_rgb(painter->material_channel);
    /* Scalar channels read only `intensity`, so the color decode would be wasted. */
    const float intensity = paint_2d_sample_channel_source(
        painter, painter->material_channel, x, y, thread, sampled, is_color);
    if (is_color) {
      /* Randomize Color on the sampled texels - Base Color only, applied while the sample is
       * still scene-linear (the same space the channel-value path jitters in). */
      if (painter->material_channel == PAINT_MATERIAL_CHANNEL_BASE_COLOR) {
        sampled = float4(BKE_paint_stroke_color_jitter_apply_color(painter->dab_color_jitter,
                                                                   float3(sampled)),
                         sampled.w);
      }
      rgba[0] = sampled[0];
      rgba[1] = sampled[1];
      rgba[2] = sampled[2];
    }
    else {
      rgba[0] = intensity;
      rgba[1] = intensity;
      rgba[2] = intensity;
    }
    if (!is_normal && !cache->is_data) {
      if (cache->is_srgb) {
        IMB_colormanagement_scene_linear_to_srgb_v3(rgba, rgba);
      }
      else if (cache->byte_colorspace) {
        IMB_colormanagement_scene_linear_to_colorspace_v3(rgba, cache->byte_colorspace);
      }
    }
    rgba[3] = coverage;
  }

}

/* create a mask with the mask texture */
static ushort *brush_painter_mask_ibuf_new(BrushPainter *painter, const int size)
{
  Brush *brush = painter->brush;
  BrushImbufMapping mask_mapping = painter->mask_mapping;
  ImagePool *pool = painter->pool;

  /* One resolve per mask buffer: the texel loop must not rebuild the sampler per element. */
  BrushMaskCorrectionSampler correction_sampler;
  if (BKE_brush_mask_correction_active(*brush)) {
    correction_sampler = BrushMaskCorrectionSampler::resolve(*brush, brush->mask_mtex, pool);
  }
  const BrushMaskCorrectionSampler *correction_sampler_ptr =
      correction_sampler.enabled() ? &correction_sampler : nullptr;

  float texco[3];
  ushort *mask, *m;
  int x, y, thread = 0;

  mask = MEM_new_array_uninitialized<ushort>(size * size, __func__);
  m = mask;

  for (y = 0; y < size; y++) {
    for (x = 0; x < size; x++, m++) {
      float res;
      brush_imbuf_tex_co(mask_mapping, x, y, texco);
      res = BKE_brush_sample_masktex(
          painter->paint, brush, texco, thread, pool, correction_sampler_ptr);
      *m = ushort(65535.0f * res);
    }
  }

  return mask;
}

/* update rectangular section of the brush image */
static void brush_painter_mask_imbuf_update(BrushPainter *painter,
                                            ImagePaintTile *tile,
                                            const ushort *tex_mask_old,
                                            int origx,
                                            int origy,
                                            int w,
                                            int h,
                                            int xt,
                                            int yt,
                                            const int diameter)
{
  Brush *brush = painter->brush;
  BrushPainterCache *cache = &tile->cache;
  BrushImbufMapping tex_mapping = painter->mask_mapping;
  ImagePool *pool = painter->pool;
  ushort res;

  /* One resolve per mask update: see #brush_painter_mask_ibuf_new. */
  BrushMaskCorrectionSampler correction_sampler;
  if (BKE_brush_mask_correction_active(*brush)) {
    correction_sampler = BrushMaskCorrectionSampler::resolve(*brush, brush->mask_mtex, pool);
  }
  const BrushMaskCorrectionSampler *correction_sampler_ptr =
      correction_sampler.enabled() ? &correction_sampler : nullptr;

  bool use_texture_old = (tex_mask_old != nullptr);

  int x, y, thread = 0;

  ushort *tex_mask = cache->tex_mask;
  ushort *tex_mask_cur = cache->tex_mask_old;

  /* fill pixels */
  for (y = origy; y < h; y++) {
    for (x = origx; x < w; x++) {
      /* sample texture */
      float texco[3];

      /* handle byte pixel */
      ushort *b = tex_mask + (y * diameter + x);
      ushort *t = tex_mask_cur + (y * diameter + x);

      if (!use_texture_old) {
        brush_imbuf_tex_co(tex_mapping, x, y, texco);
        res = ushort(65535.0f *
                     BKE_brush_sample_masktex(
                         painter->paint, brush, texco, thread, pool, correction_sampler_ptr));
      }

      /* read from old texture buffer */
      if (use_texture_old) {
        res = *(tex_mask_old + ((y - origy + yt) * cache->tex_mask_old_w + (x - origx + xt)));
      }

      /* write to new texture mask */
      *t = res;
      /* write to mask image buffer */
      *b = res;
    }
  }
}

/**
 * Update the brush mask image by trying to reuse the cached texture result.
 * This can be considerably faster for brushes that change size due to pressure or
 * textures that stick to the surface where only part of the pixels are new
 */
static void brush_painter_mask_imbuf_partial_update(BrushPainter *painter,
                                                    ImagePaintTile *tile,
                                                    const float pos[2],
                                                    const int diameter)
{
  BrushPainterCache *cache = &tile->cache;
  ushort *tex_mask_old;
  int destx, desty, srcx, srcy, w, h, x1, y1, x2, y2;

  /* create brush image buffer if it didn't exist yet */
  if (!cache->tex_mask) {
    cache->tex_mask = MEM_new_array_uninitialized<ushort>(diameter * diameter, __func__);
  }

  /* create new texture image buffer with coordinates relative to old */
  tex_mask_old = cache->tex_mask_old;
  cache->tex_mask_old = MEM_new_array_uninitialized<ushort>(diameter * diameter, __func__);

  if (tex_mask_old) {
    ImBuf maskibuf;
    ImBuf maskibuf_old;
    maskibuf.x = diameter;
    maskibuf.y = diameter;
    maskibuf_old.x = cache->tex_mask_old_w;
    maskibuf_old.y = cache->tex_mask_old_h;

    srcx = srcy = 0;
    w = cache->tex_mask_old_w;
    h = cache->tex_mask_old_h;
    destx = int(floorf(tile->last_paintpos[0])) - int(floorf(pos[0])) + (diameter / 2 - w / 2);
    desty = int(floorf(tile->last_paintpos[1])) - int(floorf(pos[1])) + (diameter / 2 - h / 2);

    /* hack, use temporary rects so that clipping works */
    IMB_rectclip(&maskibuf, &maskibuf_old, &destx, &desty, &srcx, &srcy, &w, &h);
  }
  else {
    srcx = srcy = 0;
    destx = desty = 0;
    w = h = 0;
  }

  x1 = min_ii(destx, diameter);
  y1 = min_ii(desty, diameter);
  x2 = min_ii(destx + w, diameter);
  y2 = min_ii(desty + h, diameter);

  /* blend existing texture in new position */
  if ((x1 < x2) && (y1 < y2)) {
    brush_painter_mask_imbuf_update(
        painter, tile, tex_mask_old, x1, y1, x2, y2, srcx, srcy, diameter);
  }

  if (tex_mask_old) {
    MEM_delete(tex_mask_old);
  }

  /* sample texture in new areas */
  if ((0 < x1) && (0 < diameter)) {
    brush_painter_mask_imbuf_update(painter, tile, nullptr, 0, 0, x1, diameter, 0, 0, diameter);
  }
  if ((x2 < diameter) && (0 < diameter)) {
    brush_painter_mask_imbuf_update(
        painter, tile, nullptr, x2, 0, diameter, diameter, 0, 0, diameter);
  }
  if ((x1 < x2) && (0 < y1)) {
    brush_painter_mask_imbuf_update(painter, tile, nullptr, x1, 0, x2, y1, 0, 0, diameter);
  }
  if ((x1 < x2) && (y2 < diameter)) {
    brush_painter_mask_imbuf_update(painter, tile, nullptr, x1, y2, x2, diameter, 0, 0, diameter);
  }

  /* through with sampling, now update sizes */
  cache->tex_mask_old_w = diameter;
  cache->tex_mask_old_h = diameter;
}

/* create imbuf with brush color */



static void brush_painter_imbuf_fill(BrushPainter *painter,
                                     ImagePaintTile *tile,
                                     ImBuf *ibuf,
                                     float pressure,
                                     float distance)
{
  const Paint *paint = painter->paint;
  Brush *brush = painter->brush;
  BrushPainterCache *cache = &tile->cache;

  BrushImbufMapping tex_mapping = painter->tex_mapping;
  ImagePool *pool = painter->pool;

  const bool is_float = cache->is_float;
  const bool is_texbrush = cache->is_texbrush;
  const int size = ibuf->x;

  float brush_rgb[3];

  /* get brush color */
  if (brush->image_brush_type == IMAGE_PAINT_BRUSH_TYPE_DRAW) {
    if (painter->use_material_channel_color) {
      float3 channel_rgb(painter->material_channel_color);
      /* The stored channel color is resolved once at stroke init; only Base Color paints a real
       * color, so only it gets the Randomize Color jitter - the same rule the Sculpt engines
       * apply through #BKE_paint_material_channel_stroke_color_get. */
      if (painter->material_channel == PAINT_MATERIAL_CHANNEL_BASE_COLOR) {
        channel_rgb = BKE_paint_stroke_color_jitter_apply_color(painter->dab_color_jitter,
                                                                channel_rgb);
      }
      copy_v3_v3(brush_rgb, channel_rgb);
    }
    else {
      paint_brush_color_get(
          paint, brush, painter->initial_hsv_jitter, cache->invert, distance, pressure, brush_rgb);
    }

    if (cache->is_srgb) {
      IMB_colormanagement_scene_linear_to_srgb_v3(brush_rgb, brush_rgb);
    }
    else if (cache->byte_colorspace) {
      IMB_colormanagement_scene_linear_to_colorspace_v3(brush_rgb, cache->byte_colorspace);
    }
  }
  else {
    brush_rgb[0] = 1.0f;
    brush_rgb[1] = 1.0f;
    brush_rgb[2] = 1.0f;
  }

  /* fill image buffer */
  uchar *byte_data = ibuf->byte_data_for_write();
  float *float_data = ibuf->float_data_for_write();
  if (paint_2d_view_dab_material_batch_enabled(painter)) {
    paint_2d_view_dab_fill_material_batch(painter,
                                          tile,
                                          &tex_mapping,
                                          brush_rgb,
                                          is_texbrush,
                                          0,
                                          0,
                                          size,
                                          size,
                                          ibuf,
                                          nullptr);
    return;
  }
  /* Rows are independent: each writes its own slice of `ibuf`, and the shared #ImagePool guards
   * its own lookups. Sampling dominates the cost, so the grain stays small. */
  threading::parallel_for(IndexRange(size), 8, [&](const IndexRange y_range) {
    const int thread = BLI_task_parallel_thread_id(nullptr);
    for (const int64_t y_index : y_range) {
      const int y = int(y_index);
      for (int x = 0; x < size; x++) {
        /* sample texture and multiply with brush color */
        float3 texco;
        float4 rgba;

        if (is_texbrush) {
          brush_imbuf_tex_co(tex_mapping, x, y, texco);
          const MTex *mtex = &brush->mtex;
          BKE_brush_sample_tex_3d(
              painter->paint, brush, mtex, eBrushTextureSlot::Brush, texco, rgba, thread, pool);
          if (!paint_2d_material_channel_replaces_rgb(painter)) {
            if (cache->is_srgb) {
              IMB_colormanagement_scene_linear_to_srgb_v3(rgba, rgba);
            }
            else if (cache->byte_colorspace) {
              IMB_colormanagement_scene_linear_to_colorspace_v3(rgba, cache->byte_colorspace);
            }

            /* Classic Image Paint tints the brush texture with Color. PBR Paint matches Sculpt:
             * a source (or the texture itself) is the color, the Color slider does not multiply. */
            mul_v3_v3(rgba, brush_rgb);
          }
          if (painter->material_erase) {
            /* The texture only scales the erase strength through its alpha. */
            copy_v3_v3(rgba, brush_rgb);
          }
        }
        else {
          copy_v3_v3(rgba, brush_rgb);
          rgba[3] = 1.0f;
        }

        paint_2d_apply_material_sources(painter, cache, x, y, thread, rgba);

        if (is_float) {
          /* write to float pixel */
          float *dstf = float_data + (y * size + x) * 4;
          mul_v3_v3fl(dstf, rgba, rgba[3]); /* premultiply */
          dstf[3] = rgba[3];
        }
        else {
          /* write to byte pixel */
          uchar *dst = byte_data + (y * size + x) * 4;

          rgb_float_to_uchar(dst, rgba);
          dst[3] = unit_float_to_uchar_clamp(rgba[3]);
        }
      }
    }
  });
}

static ImBuf *brush_painter_imbuf_new(
    BrushPainter *painter, ImagePaintTile *tile, const int size, float pressure, float distance)
{
  const bool is_float = tile->cache.is_float;
  ImBuf *ibuf = IMB_allocImBuf(
      size, size, (is_float) ? ImBufFlags::FloatData : ImBufFlags::ByteData);
  brush_painter_imbuf_fill(painter, tile, ibuf, pressure, distance);
  return ibuf;
}

/* update rectangular section of the brush image */
static void brush_painter_imbuf_update(BrushPainter *painter,
                                       ImagePaintTile *tile,
                                       ImBuf *oldtexibuf,
                                       int origx,
                                       int origy,
                                       int w,
                                       int h,
                                       int xt,
                                       int yt)
{
  const Paint *paint = painter->paint;
  Brush *brush = painter->brush;
  const MTex *mtex = &brush->mtex;
  BrushPainterCache *cache = &tile->cache;

  BrushImbufMapping tex_mapping = painter->tex_mapping;
  ImagePool *pool = painter->pool;

  const bool is_float = cache->is_float;
  const bool is_texbrush = cache->is_texbrush;
  const bool use_texture_old = (oldtexibuf != nullptr);

  float brush_rgb[3];

  ImBuf *ibuf = cache->ibuf;
  ImBuf *texibuf = cache->texibuf;

  /* get brush color */
  if (brush->image_brush_type == IMAGE_PAINT_BRUSH_TYPE_DRAW) {
    if (painter->use_material_channel_color) {
      float3 channel_rgb(painter->material_channel_color);
      /* Same Randomize Color rule as #brush_painter_imbuf_fill, with the same frozen distance and
       * pressure the classic path below uses on this update path. */
      if (painter->material_channel == PAINT_MATERIAL_CHANNEL_BASE_COLOR) {
        channel_rgb = BKE_paint_stroke_color_jitter_apply_color(painter->dab_color_jitter,
                                                                channel_rgb);
      }
      copy_v3_v3(brush_rgb, channel_rgb);
    }
    else {
      paint_brush_color_get(
          paint, brush, painter->initial_hsv_jitter, cache->invert, 0.0f, 1.0f, brush_rgb);
    }

    if (cache->is_srgb) {
      IMB_colormanagement_scene_linear_to_srgb_v3(brush_rgb, brush_rgb);
    }
    else if (cache->byte_colorspace) {
      IMB_colormanagement_scene_linear_to_colorspace_v3(brush_rgb, cache->byte_colorspace);
    }
  }
  else {
    brush_rgb[0] = 1.0f;
    brush_rgb[1] = 1.0f;
    brush_rgb[2] = 1.0f;
  }

  /* fill pixels */
  uchar *ibuf_byte_data = ibuf->byte_data_for_write();
  float *ibuf_float_data = ibuf->float_data_for_write();
  uchar *texibuf_byte_data = texibuf->byte_data_for_write();
  float *texibuf_float_data = texibuf->float_data_for_write();
  /* `oldtexibuf` is null when sampling brand-new areas (see callers); these pointers are only read
   * under `use_texture_old`, so guard the access to avoid dereferencing null. */
  const uchar *oldtexibuf_byte_data = use_texture_old ? oldtexibuf->byte_data() : nullptr;
  const float *oldtexibuf_float_data = use_texture_old ? oldtexibuf->float_data() : nullptr;
  const int fill_w = std::max(0, w - origx);
  const int fill_h = std::max(0, h - origy);
  if (!use_texture_old && paint_2d_view_dab_material_batch_enabled(painter)) {
    paint_2d_view_dab_fill_material_batch(painter,
                                          tile,
                                          &tex_mapping,
                                          brush_rgb,
                                          is_texbrush,
                                          origx,
                                          origy,
                                          fill_w,
                                          fill_h,
                                          ibuf,
                                          texibuf);
    return;
  }
  /* Rows are independent: each writes its own slice of `ibuf` / `texibuf`, and the shared
   * #ImagePool guards its own lookups. Sampling dominates the cost, so the grain stays
   * small. The empty-range case matches the original loop, which simply did not run. */
  threading::parallel_for(
      IndexRange(origy, fill_h), 8, [&](const IndexRange y_range) {
        const int thread = BLI_task_parallel_thread_id(nullptr);
        for (const int64_t y_index : y_range) {
          const int y = int(y_index);
          for (int x = origx; x < w; x++) {
            /* sample texture and multiply with brush color */
            float3 texco;
            float4 rgba;

            if (!use_texture_old) {
              if (is_texbrush) {
                brush_imbuf_tex_co(tex_mapping, x, y, texco);
                BKE_brush_sample_tex_3d(painter->paint,
                                        brush,
                                        mtex,
                                        eBrushTextureSlot::Brush,
                                        texco,
                                        rgba,
                                        thread,
                                        pool);
                if (!paint_2d_material_channel_replaces_rgb(painter)) {
                  if (cache->is_srgb) {
                    IMB_colormanagement_scene_linear_to_srgb_v3(rgba, rgba);
                  }
                  else if (cache->byte_colorspace) {
                    IMB_colormanagement_scene_linear_to_colorspace_v3(rgba, cache->byte_colorspace);
                  }

                  /* Classic Image Paint tints the brush texture with Color. PBR Paint matches Sculpt:
                   * a source (or the texture itself) is the color, the Color slider does not multiply. */
                  mul_v3_v3(rgba, brush_rgb);
                }
                if (painter->material_erase) {
                  /* The texture only scales the erase strength through its alpha. */
                  copy_v3_v3(rgba, brush_rgb);
                }
              }
              else {
                copy_v3_v3(rgba, brush_rgb);
                rgba[3] = 1.0f;
              }

              paint_2d_apply_material_sources(painter, cache, x, y, thread, rgba);
            }

            if (is_float) {
              /* handle float pixel */
              float *bf = ibuf_float_data + (y * ibuf->x + x) * 4;
              float *tf = texibuf_float_data + (y * texibuf->x + x) * 4;

              /* read from old texture buffer */
              if (use_texture_old) {
                const float *otf = oldtexibuf_float_data +
                                   ((y - origy + yt) * oldtexibuf->x + (x - origx + xt)) * 4;
                copy_v4_v4(rgba, otf);
                /* Brush coverage/falloff is reused; channel sources are dab-dependent. */
                paint_2d_apply_material_sources(painter, cache, x, y, thread, rgba);
              }

              /* write to new texture buffer */
              copy_v4_v4(tf, rgba);

              /* output premultiplied float image, mf was already premultiplied */
              mul_v3_v3fl(bf, rgba, rgba[3]);
              bf[3] = rgba[3];
            }
            else {
              uchar crgba[4];

              /* handle byte pixel */
              uchar *b = ibuf_byte_data + (y * ibuf->x + x) * 4;
              uchar *t = texibuf_byte_data + (y * texibuf->x + x) * 4;

              /* read from old texture buffer */
              if (use_texture_old) {
                const uchar *ot = oldtexibuf_byte_data +
                                  ((y - origy + yt) * oldtexibuf->x + (x - origx + xt)) * 4;
                crgba[0] = ot[0];
                crgba[1] = ot[1];
                crgba[2] = ot[2];
                crgba[3] = ot[3];
                rgba_uchar_to_float(rgba, crgba);
                paint_2d_apply_material_sources(painter, cache, x, y, thread, rgba);
                rgba_float_to_uchar(crgba, rgba);
              }
              else {
                rgba_float_to_uchar(crgba, rgba);
              }

              /* write to new texture buffer */
              t[0] = crgba[0];
              t[1] = crgba[1];
              t[2] = crgba[2];
              t[3] = crgba[3];

              /* write to brush image buffer */
              b[0] = crgba[0];
              b[1] = crgba[1];
              b[2] = crgba[2];
              b[3] = crgba[3];
            }
          }
        }
      });
}

/* update the brush image by trying to reuse the cached texture result. this
 * can be considerably faster for brushes that change size due to pressure or
 * textures that stick to the surface where only part of the pixels are new */
static void brush_painter_imbuf_partial_update(BrushPainter *painter,
                                               ImagePaintTile *tile,
                                               const float pos[2],
                                               const int diameter)
{
  BrushPainterCache *cache = &tile->cache;
  ImBuf *oldtexibuf, *ibuf;
  int destx, desty, srcx, srcy, w, h, x1, y1, x2, y2;

  /* create brush image buffer if it didn't exist yet */
  ImBufFlags imbflag = (cache->is_float) ? ImBufFlags::FloatData : ImBufFlags::ByteData;
  if (!cache->ibuf) {
    cache->ibuf = IMB_allocImBuf(diameter, diameter, imbflag);
  }
  ibuf = cache->ibuf;

  /* create new texture image buffer with coordinates relative to old */
  oldtexibuf = cache->texibuf;
  cache->texibuf = IMB_allocImBuf(diameter, diameter, imbflag);

  if (oldtexibuf) {
    srcx = srcy = 0;
    w = oldtexibuf->x;
    h = oldtexibuf->y;
    destx = int(floorf(tile->last_paintpos[0])) - int(floorf(pos[0])) + (diameter / 2 - w / 2);
    desty = int(floorf(tile->last_paintpos[1])) - int(floorf(pos[1])) + (diameter / 2 - h / 2);

    IMB_rectclip(cache->texibuf, oldtexibuf, &destx, &desty, &srcx, &srcy, &w, &h);
  }
  else {
    srcx = srcy = 0;
    destx = desty = 0;
    w = h = 0;
  }

  x1 = min_ii(destx, ibuf->x);
  y1 = min_ii(desty, ibuf->y);
  x2 = min_ii(destx + w, ibuf->x);
  y2 = min_ii(desty + h, ibuf->y);

  /* blend existing texture in new position */
  if ((x1 < x2) && (y1 < y2)) {
    brush_painter_imbuf_update(painter, tile, oldtexibuf, x1, y1, x2, y2, srcx, srcy);
  }

  if (oldtexibuf) {
    IMB_freeImBuf(oldtexibuf);
  }

  /* sample texture in new areas */
  if ((0 < x1) && (0 < ibuf->y)) {
    brush_painter_imbuf_update(painter, tile, nullptr, 0, 0, x1, ibuf->y, 0, 0);
  }
  if ((x2 < ibuf->x) && (0 < ibuf->y)) {
    brush_painter_imbuf_update(painter, tile, nullptr, x2, 0, ibuf->x, ibuf->y, 0, 0);
  }
  if ((x1 < x2) && (0 < y1)) {
    brush_painter_imbuf_update(painter, tile, nullptr, x1, 0, x2, y1, 0, 0);
  }
  if ((x1 < x2) && (y2 < ibuf->y)) {
    brush_painter_imbuf_update(painter, tile, nullptr, x1, y2, x2, ibuf->y, 0, 0);
  }
}

/**
 * Map a dab's canvas-pixel origin to Image Editor region coordinates.
 *
 * The Stencil overlay is drawn in region pixels (`stencil_pos`, the region rect) and
 * #BKE_brush_sample_tex_3d expects that same space, so the Stencil basis is derived from
 * #ED_image_point_pos__reverse: sampling it at the dab origin and at one canvas pixel along each
 * axis makes `du`/`dv` follow the displayed image, canvas rotation included.
 *
 * The Tiled branch below serves the classic brush texture and stays in canvas pixels. The PBR
 * shared source needs the screen-space phase of the overlay instead, so it builds its own Tiled
 * mapping in #brush_painter_2d_refresh_cache and never reaches this function.
 *
 * \param r_mapping: Affine map from dab-buffer pixel (x, y) to sample coordinates.
 */
static void brush_painter_2d_tex_mapping(ImagePaintState *s,
                                         ImagePaintTile *tile,
                                         const int diameter,
                                         const float pos[2],
                                         const float mouse[2],
                                         int mapmode,
                                         const ed::sculpt_paint::ImagePaintRollDab *roll_dab,
                                         BrushImbufMapping *r_mapping)
{
  const float invw = 1.0f / float(tile->canvas->x);
  const float invh = 1.0f / float(tile->canvas->y);
  const float center = diameter * 0.5f;
  float start[2];

  /* find start coordinate of brush in canvas */
  start[0] = pos[0] - diameter / 2.0f;
  start[1] = pos[1] - diameter / 2.0f;

  if (mapmode == MTEX_MAP_MODE_ROLL) {
    /* Roll mapping: orient the brush buffer along the current trajectory. The Roll frame's
     * tangent is the texture x-axis and the perpendicular is the y-axis; the frame is centered
     * on the dab, so the texture repeats once per brush diameter along the path. Sampling
     * normalizes the coordinates by `start_pixel_radius` later (`BKE_brush_sample_tex_3d()`),
     * hence the `* start_pixel_radius` here. A dab without a valid frame (e.g. the very first
     * dab of the stroke) falls back to a stable axis-aligned frame. */
    /* No canvas-rotation term belongs here: the trajectory this tangent comes from is recorded
     * through `view2d_region_to_view()`, which already undoes the display rotation, so the frame
     * is in canvas space like the rest of this function's output. Roll is path-locked rather than
     * view-locked (unlike VIEW/TILED below), so the painted texture follows the stroke drawn on
     * the canvas whatever angle the canvas is displayed at.
     *
     * The tangent IS a unit vector in image UV space, though, while the basis below steps in
     * canvas pixels -- on a non-square canvas that is a different direction. Convert first. */
    float2 tangent(1.0f, 0.0f);
    if (roll_dab != nullptr && roll_dab->frame_valid) {
      const float2 tangent_px = float2(roll_dab->tangent.x * float(tile->canvas->x),
                                       roll_dab->tangent.y * float(tile->canvas->y));
      const float tangent_len = math::length(tangent_px);
      if (tangent_len > 1e-6f) {
        tangent = tangent_px / tangent_len;
      }
    }
    const float2 perp = float2(-tangent.y, tangent.x);
    const float scale = 2.0f * s->paint->runtime->start_pixel_radius / float(diameter);
    const float2 half_extent = (tangent + perp) * (0.5f * float(diameter) * scale);
    r_mapping->origin = -half_extent;
    r_mapping->basis_x = tangent * scale;
    r_mapping->basis_y = perp * scale;
    return;
  }

  if (mapmode == MTEX_MAP_MODE_STENCIL) {
    /* The stencil texture is pinned to a fixed region position (`stencil_pos`) with region-space
     * dimensions, so each brush pixel must sample at its true region coordinate (region pixels,
     * zoom included). Deriving the basis from #ED_image_point_pos__reverse makes the mapping
     * rotation- and zoom-aware exactly like the displayed image (a rotated canvas yields a rotated
     * `du`/`dv`). */
    auto uv_to_region = [&](const float cx, const float cy, float r_out[2]) {
      const float uv[2] = {cx * invw, cy * invh};
      ED_image_point_pos__reverse(s->sima, s->region, uv, r_out);
    };
    float origin[2], step_x[2], step_y[2];
    uv_to_region(start[0], start[1], origin);
    uv_to_region(start[0] + 1.0f, start[1], step_x);
    uv_to_region(start[0], start[1] + 1.0f, step_y);

    r_mapping->basis_x[0] = step_x[0] - origin[0];
    r_mapping->basis_x[1] = step_x[1] - origin[1];
    r_mapping->basis_y[0] = step_y[0] - origin[0];
    r_mapping->basis_y[1] = step_y[1] - origin[1];
    /* Offset for the tile origin (UDIM), expressed along the mapping basis. */
    const float off_u = tile->uv_origin[0] * tile->size[0];
    const float off_v = tile->uv_origin[1] * tile->size[1];
    r_mapping->origin[0] = origin[0] + off_u * r_mapping->basis_x[0] + off_v * r_mapping->basis_y[0];
    r_mapping->origin[1] = origin[1] + off_u * r_mapping->basis_x[1] + off_v * r_mapping->basis_y[1];
    return;
  }

  /* Canvas rotation is applied to the sample lattice as `Rot(-canvas_rotation)` (the image is
   * displayed as `Rot(-rotation)`), so the painted texture stays locked to the view. */
  const float canvas_rotation = (s->sima) ? s->sima->rotation : 0.0f;
  float cos_a = 1.0f, sin_a = 0.0f;
  if (canvas_rotation != 0.0f) {
    cos_a = cosf(canvas_rotation);
    sin_a = -sinf(canvas_rotation);
  }

  if (mapmode == MTEX_MAP_MODE_TILED) {
    /* Tiled repeats across the view (matching the overlay). Keep the canvas-pixel scale (as the
     * unrotated code does) but rotate the unit lattice into view space and anchor it globally to
     * the stroke start, so the mapping is a single consistent function of the canvas pixel. A
     * per-dab (`pos`-dependent) anchor would otherwise shift the tile phase between dabs and shear
     * the pattern. Composed with the display rotation this yields a screen-locked tiling. */
    r_mapping->basis_x[0] = cos_a;
    r_mapping->basis_x[1] = sin_a;
    r_mapping->basis_y[0] = -sin_a;
    r_mapping->basis_y[1] = cos_a;
    /* `texco = Rot(-a) * (P - floor(start_paintpos))`, with `P = start + (x, y)`. */
    const float anchor[2] = {start[0] - floorf(tile->start_paintpos[0]),
                             start[1] - floorf(tile->start_paintpos[1])};
    r_mapping->origin[0] = r_mapping->basis_x[0] * anchor[0] + r_mapping->basis_y[0] * anchor[1];
    r_mapping->origin[1] = r_mapping->basis_x[1] * anchor[0] + r_mapping->basis_y[1] * anchor[1];
    return;
  }

  /* VIEW/RANDOM re-anchor to the mouse each dab; 3D is canvas-space (no overlay). Both use an
   * axis-aligned linear mapping `texco = {xmin, ymin} + (x, y) * {xmax, ymax}`, with the lattice
   * rotated about the brush center for the view-locked modes. */
  float xmin, ymin, xmax, ymax;
  if (mapmode == MTEX_MAP_MODE_3D) {
    /* 3D mapping, just mapping to canvas 0..1. Canvas-space, so no rotation. */
    xmin = 2.0f * (start[0] * invw - 0.5f);
    ymin = 2.0f * (start[1] * invh - 0.5f);
    xmax = 2.0f * invw;
    ymax = 2.0f * invh;
    cos_a = 1.0f;
    sin_a = 0.0f;
  }
  else /* MTEX_MAP_MODE_VIEW, MTEX_MAP_MODE_RANDOM */ {
    xmin = mouse[0] - diameter * 0.5f + 0.5f;
    ymin = mouse[1] - diameter * 0.5f + 0.5f;
    xmax = 1.0f;
    ymax = 1.0f;
  }

  r_mapping->basis_x[0] = cos_a * xmax;
  r_mapping->basis_x[1] = sin_a * xmax;
  r_mapping->basis_y[0] = -sin_a * ymax;
  r_mapping->basis_y[1] = cos_a * ymax;

  /* Rotate the lattice about the brush center: `texco = center_texco + (p - center) * basis`. */
  const float center_texco[2] = {xmin + center * xmax, ymin + center * ymax};
  r_mapping->origin[0] = center_texco[0] - center * (r_mapping->basis_x[0] + r_mapping->basis_y[0]);
  r_mapping->origin[1] = center_texco[1] - center * (r_mapping->basis_x[1] + r_mapping->basis_y[1]);
}

static void brush_painter_2d_refresh_cache(ImagePaintState *s,
                                           BrushPainter *painter,
                                           ImagePaintTile *tile,
                                           const float pos[2],
                                           const float mouse[2],
                                           float pressure,
                                           float distance,
                                           float size,
                                           const ImagePaintState *shared_state,
                                           const ed::sculpt_paint::ImagePaintRollDab *roll_dab)
{
  const bke::PaintRuntime *paint_runtime = painter->paint->runtime;
  Brush *brush = painter->brush;
  BrushPainterCache *cache = &tile->cache;
  const float clip_rotation = paint_2d_curve_mask_rotation(painter);
  /* A rotated rectangle reaches further than `size` along the dab axes, so the axis-aligned dab
   * must cover its half-extent or the corners are cut off. */
  const float extent = (brush->texture_clip_shape == BRUSH_TEXTURE_CLIP_RECTANGLE) ?
                           size * (std::abs(cosf(clip_rotation)) + std::abs(sinf(clip_rotation))) :
                           size;
  /* Adding 4 pixels of padding for brush anti-aliasing. */
  const int diameter = std::max(1, int(ceilf(extent * 2.0f))) + 4;

  bool do_random = false;
  bool do_partial_update = false;
  bool update_color = ((brush->flag & BRUSH_USE_GRADIENT) &&
                       (ELEM(brush->gradient_stroke_mode,
                             BRUSH_GRADIENT_SPACING_REPEAT,
                             BRUSH_GRADIENT_SPACING_CLAMP) ||
                        (cache->last_pressure != pressure))) ||
                      BKE_brush_color_jitter_get_settings(painter->paint, brush);
  float tex_rotation = -brush->mtex.rot;
  float mask_rotation = -brush->mask_mtex.rot;
  /* Roll frames change with every dab: the affine mapping is rebuilt per dab, so the brush
   * buffer must be regenerated instead of reusing cached pixels (the partial-update shift only
   * understands translation-only mappings). */
  const bool roll_mode = (brush->mtex.brush_map_mode == MTEX_MAP_MODE_ROLL);
  const bool mask_roll_mode = BKE_brush_material_mask_texture_active(*brush) &&
                              (brush->mask_mtex.brush_map_mode == MTEX_MAP_MODE_ROLL);

  painter->pool = painter->pool ? painter->pool : BKE_image_pool_new();

  const bool use_2d_channel_source =
      paint_2d_channel_source_usable_2d(painter, painter->material_channel);
  const bool copy_shared_source = !roll_mode && shared_state != nullptr &&
                                  shared_state->painter != nullptr &&
                                  painter->channel_sources != nullptr &&
                                  painter->use_material_channel_color &&
                                  paint_2d_matching_curve_mask(
                                      shared_state, tile, diameter, clip_rotation) != nullptr;
  if (copy_shared_source) {
    paint_2d_painter_copy_shared_source(painter, shared_state->painter);
  }
  else if (painter->channel_sources != nullptr && painter->use_material_channel_color &&
           (use_2d_channel_source ||
            paint_2d_channel_source_usable_2d(painter, PAINT_MATERIAL_CHANNEL_ALPHA)))
  {
    const short source_map_mode = paint_2d_source_map_mode_for_2d(
        paint_2d_shared_source_map_mode(painter));
    if (source_map_mode == MTEX_MAP_MODE_TILED) {
      /* The Tiled overlay evaluates `region / (brush_radius * zoom)`, while
       * #BKE_brush_sample_tex_3d evaluates `texco / start_pixel_radius`. The dab center needs
       * the screen-space phase `region / zoom`, but neighboring dab pixels are one canvas pixel
       * apart, so their texco step is one (not `1 / zoom`). Tiled is locked to the screen-space
       * overlay, not the rotated image canvas.
       *
       * The dab is sized in this tile's texels (`diameter` already carries #radius_fac) while the
       * phase term is in tile-zero texels, so the step is divided by #radius_fac to keep both in
       * the same units on UDIM sets that mix resolutions. */
      float zoomx = 1.0f;
      float zoomy = 1.0f;
      ED_space_image_get_zoom(s->sima, s->region, &zoomx, &zoomy);
      const float inv_zoom = 1.0f / max_ff(zoomx, zoomy);
      const float inv_radius_fac = (tile->radius_fac > 0.0f) ? 1.0f / tile->radius_fac : 1.0f;
      const float start = diameter * 0.5f;
      painter->source_mapping.origin[0] = mouse[0] * inv_zoom - (start - 0.5f) * inv_radius_fac;
      painter->source_mapping.origin[1] = mouse[1] * inv_zoom - (start - 0.5f) * inv_radius_fac;
      painter->source_mapping.basis_x[0] = inv_radius_fac;
      painter->source_mapping.basis_x[1] = 0.0f;
      painter->source_mapping.basis_y[0] = 0.0f;
      painter->source_mapping.basis_y[1] = inv_radius_fac;
    }
    else {
      brush_painter_2d_tex_mapping(
          s, tile, diameter, pos, mouse, source_map_mode, nullptr, &painter->source_mapping);
    }
    const float start_x = pos[0] - diameter * 0.5f;
    const float start_y = pos[1] - diameter * 0.5f;
    painter->source_target_uv_mapping.origin = float2(
        tile->uv_origin[0] + (start_x + 0.5f) / float(tile->canvas->x),
        tile->uv_origin[1] + (start_y + 0.5f) / float(tile->canvas->y));
    painter->source_target_uv_mapping.basis_x = float2(1.0f / float(tile->canvas->x), 0.0f);
    painter->source_target_uv_mapping.basis_y = float2(0.0f, 1.0f / float(tile->canvas->y));
    paint_2d_source_mtex_2d_update(painter);
  }
  /* Source samples change with the dab; never reuse a previous buffer. */
  const bool do_source_rebuild = painter->channel_sources != nullptr &&
                                 painter->use_material_channel_color &&
                                 use_2d_channel_source;

  /* determine how can update based on textures used */
  if (cache->is_texbrush) {
    if (brush->mtex.brush_map_mode == MTEX_MAP_MODE_VIEW) {
      tex_rotation += paint_runtime->brush_rotation;
    }
    else if (brush->mtex.brush_map_mode == MTEX_MAP_MODE_RANDOM) {
      do_random = true;
    }
    else if (!((brush->stroke_method == BRUSH_STROKE_ANCHORED) || update_color || roll_mode)) {
      do_partial_update = true;
    }

    if (!copy_shared_source) {
      brush_painter_2d_tex_mapping(s,
                                   tile,
                                   diameter,
                                   pos,
                                   mouse,
                                   brush->mtex.brush_map_mode,
                                   roll_dab,
                                   &painter->tex_mapping);
    }
  }

  if (cache->is_maskbrush) {
    bool renew_maxmask = false;
    bool do_partial_update_mask = false;
    /* invalidate case for all mapping modes */
    if (brush->mask_mtex.brush_map_mode == MTEX_MAP_MODE_VIEW) {
      mask_rotation += paint_runtime->brush_rotation_sec;
    }
    else if (brush->mask_mtex.brush_map_mode == MTEX_MAP_MODE_RANDOM) {
      renew_maxmask = true;
    }
    else if (!(brush->stroke_method == BRUSH_STROKE_ANCHORED) && !mask_roll_mode) {
      do_partial_update_mask = true;
      renew_maxmask = true;
    }
    /* explicitly disable partial update even if it has been enabled above */
    /* The per-dab influence factor changes the sampled mask like pressure does. */
    if (brush->mask_pressure || BKE_brush_mask_texture_invert_get(*brush) ||
        brush->mask_texture_strength_random > 0.0f)
    {
      do_partial_update_mask = false;
      renew_maxmask = true;
    }

    if (diameter != cache->lastdiameter || (mask_rotation != cache->last_mask_rotation) ||
        renew_maxmask || mask_roll_mode)
    {
      MEM_SAFE_DELETE(cache->tex_mask);

      brush_painter_2d_tex_mapping(s,
                                   tile,
                                   diameter,
                                   pos,
                                   mouse,
                                   brush->mask_mtex.brush_map_mode,
                                   roll_dab,
                                   &painter->mask_mapping);

      if (do_partial_update_mask) {
        brush_painter_mask_imbuf_partial_update(painter, tile, pos, diameter);
      }
      else {
        cache->tex_mask = brush_painter_mask_ibuf_new(painter, diameter);
      }
      cache->last_mask_rotation = mask_rotation;
    }
  }

  /* Re-initialize the curve mask. Mask is always recreated due to the change of position.
   * Extra material painters share the primary's rasterized mask when the dab diameter matches. */
  const bool has_selection_mask = BKE_image_paint_selection_is_active(s->image);
    const CurveMaskCache *shared_mask = paint_2d_matching_curve_mask(
        shared_state, tile, diameter, clip_rotation);
    const bool shared_mask_has_selection = shared_state != nullptr &&
                                           BKE_image_paint_selection_is_active(
                                               shared_state->image);
    if (shared_mask != nullptr && !has_selection_mask && !shared_mask_has_selection) {
      paint_curve_mask_cache_copy(&cache->curve_mask_cache, shared_mask);
    }
    else {
      paint_curve_mask_cache_update(
          &cache->curve_mask_cache, brush, diameter, size, pos, clip_rotation);
    }

  /* Apply selection mask to the curve mask in-place after it has been recreated. The curve mask
   * must not be shared after this step: every material target may use a different image selection. */
  if (has_selection_mask) {
    const int tile_number = tile->iuser.tile;
    const ImBuf *sel_mask = BKE_image_paint_selection_mask_lookup(
        const_cast<const Image *>(s->image), tile_number);
    if (!sel_mask) {
      memset(cache->curve_mask_cache.curve_mask, 0, size_t(diameter) * diameter * sizeof(ushort));
    }
    else {
      const int brush_origin_xi = int(floorf(pos[0] - float(diameter / 2)));
      const int brush_origin_yi = int(floorf(pos[1] - float(diameter / 2)));
      ushort *curve_mask = cache->curve_mask_cache.curve_mask;
      /* One lock-free view per dab: the per-pixel API re-resolves the masks every call. */
      const ImagePaintSelectionTileSampler selection_sampler =
          BKE_image_paint_selection_tile_sampler_get(s->image, tile_number);
      for (int y = 0; y < diameter; y++) {
        const int my = brush_origin_yi + y;
        for (int x = 0; x < diameter; x++, curve_mask++) {
          if (*curve_mask == 0) {
            continue;
          }
          const int mx = brush_origin_xi + x;
          *curve_mask = ushort(float(*curve_mask) *
                               selection_sampler.sample_bilinear(float(mx) + 0.5f,
                                                                 float(my) + 0.5f));
        }
      }
    }
  }

  /* detect if we need to recreate image brush buffer */
  const bool stamp_shape_changed = diameter != cache->lastdiameter ||
                                   (tex_rotation != cache->last_tex_rotation) || do_random ||
                                   update_color || roll_mode;
  if (stamp_shape_changed || do_source_rebuild)
  {
    if (do_partial_update) {
      if (stamp_shape_changed && cache->ibuf) {
        IMB_freeImBuf(cache->ibuf);
        cache->ibuf = nullptr;
      }
      /* do partial update of texture; material sources are resampled on the reused overlap */
      brush_painter_imbuf_partial_update(painter, tile, pos, diameter);
    }
    else if (cache->ibuf != nullptr && cache->ibuf->x == diameter && cache->ibuf->y == diameter) {
      /* View Plane PBR sources change with the cursor, so pixels must be resampled every dab.
       * The stamp size itself usually does not: reuse the existing #ImBuf instead of allocating
       * a new one (the previous path required #texibuf, which #brush_painter_imbuf_new never
       * creates, so every dab leaked the old buffer and paid a full alloc). */
      brush_painter_imbuf_fill(painter, tile, cache->ibuf, pressure, distance);
    }
    else {
      if (cache->ibuf) {
        IMB_freeImBuf(cache->ibuf);
        cache->ibuf = nullptr;
      }
      /* create brush from scratch */
      cache->ibuf = brush_painter_imbuf_new(painter, tile, diameter, pressure, distance);
    }

    cache->lastdiameter = diameter;
    cache->last_tex_rotation = tex_rotation;
    cache->last_pressure = pressure;
  }
  else if (do_partial_update) {
    /* do only partial update of texture */
    int dx = int(floorf(tile->last_paintpos[0])) - int(floorf(pos[0]));
    int dy = int(floorf(tile->last_paintpos[1])) - int(floorf(pos[1]));

    if ((dx != 0) || (dy != 0)) {
      brush_painter_imbuf_partial_update(painter, tile, pos, diameter);
    }
  }
}

static bool paint_2d_ensure_tile_canvas(ImagePaintState *s, int i)
{
  if (i == 0) {
    return true;
  }
  if (i >= s->num_tiles) {
    return false;
  }

  if (s->tiles[i].state == PAINT2D_TILE_READY) {
    return true;
  }
  if (s->tiles[i].state == PAINT2D_TILE_MISSING) {
    return false;
  }

  s->tiles[i].cache.lastdiameter = -1;

  ImBuf *ibuf = BKE_image_acquire_ibuf(s->image, &s->tiles[i].iuser, nullptr);
  if (ibuf != nullptr) {
    if (ibuf->channels != 4) {
      s->tiles[i].state = PAINT2D_TILE_MISSING;
    }
    else if ((s->tiles[0].canvas->byte_data() && !ibuf->byte_data()) ||
             (s->tiles[0].canvas->float_data() && !ibuf->float_data()))
    {
      s->tiles[i].state = PAINT2D_TILE_MISSING;
    }
    else {
      s->tiles[i].size[0] = ibuf->x;
      s->tiles[i].size[1] = ibuf->y;
      s->tiles[i].radius_fac = sqrtf((float(ibuf->x) * float(ibuf->y)) /
                                     (s->tiles[0].size[0] * s->tiles[0].size[1]));
      s->tiles[i].state = PAINT2D_TILE_READY;
    }
  }
  else {
    s->tiles[i].state = PAINT2D_TILE_MISSING;
  }

  if (s->tiles[i].state == PAINT2D_TILE_MISSING) {
    BKE_image_release_ibuf(s->image, ibuf, nullptr);
    return false;
  }

  s->tiles[i].canvas = ibuf;
  return true;
}

/* keep these functions in sync */
static void paint_2d_ibuf_rgb_get(ImBuf *ibuf, int x, int y, float r_rgb[4])
{
  if (ibuf->float_data()) {
    const float *rrgbf = ibuf->float_data() + (ibuf->x * y + x) * 4;
    copy_v4_v4(r_rgb, rrgbf);
  }
  else {
    const uchar *rrgb = ibuf->byte_data() + (ibuf->x * y + x) * 4;
    straight_uchar_to_premul_float(r_rgb, rrgb);
  }
}
static void paint_2d_ibuf_rgb_set(
    ImBuf *ibuf, int x, int y, const bool is_torus, const float rgb[4])
{
  if (is_torus) {
    x %= ibuf->x;
    if (x < 0) {
      x += ibuf->x;
    }
    y %= ibuf->y;
    if (y < 0) {
      y += ibuf->y;
    }
  }

  if (float *float_data = ibuf->float_data_for_write()) {
    float *rrgbf = float_data + (ibuf->x * y + x) * 4;
    float map_alpha = (rgb[3] == 0.0f) ? rrgbf[3] : rrgbf[3] / rgb[3];

    mul_v3_v3fl(rrgbf, rgb, map_alpha);
    rrgbf[3] = rgb[3];
  }
  else {
    uchar straight[4];
    uchar *rrgb = ibuf->byte_data_for_write() + (ibuf->x * y + x) * 4;

    premul_float_to_straight_uchar(straight, rgb);
    rrgb[0] = straight[0];
    rrgb[1] = straight[1];
    rrgb[2] = straight[2];
    rrgb[3] = straight[3];
  }
}

static void paint_2d_ibuf_tile_convert(ImBuf *ibuf, int *x, int *y, short paint_tile)
{
  if (paint_tile & PAINT_TILE_X) {
    *x %= ibuf->x;
    if (*x < 0) {
      *x += ibuf->x;
    }
  }
  if (paint_tile & PAINT_TILE_Y) {
    *y %= ibuf->y;
    if (*y < 0) {
      *y += ibuf->y;
    }
  }
}

static float paint_2d_ibuf_add_if(
    ImBuf *ibuf, int x, int y, float *outrgb, short paint_tile, float w)
{
  float inrgb[4];

  if (paint_tile) {
    paint_2d_ibuf_tile_convert(ibuf, &x, &y, paint_tile);
  }
  /* need to also do clipping here always since tiled coordinates
   * are not always within bounds */
  if (x < ibuf->x && x >= 0 && y < ibuf->y && y >= 0) {
    paint_2d_ibuf_rgb_get(ibuf, x, y, inrgb);
  }
  else {
    return 0.0f;
  }

  mul_v4_fl(inrgb, w);
  add_v4_v4(outrgb, inrgb);

  return w;
}

/**
 * The strength this dab paints with: the brush/unified Strength — already folded with pressure
 * and overlap by the stroke system — times the per-dab strength-random factor
 * (#Brush::strength_random through #bke::PaintRuntime::strength_random_value). The stroke step
 * draws the factor once and every
 * reader of this helper within the same dab shares it; outside a PBR stroke the factor is 1.0, so
 * the value reduces to #BKE_brush_alpha_get. Every place that derives a dab strength from the
 * brush alpha must go through this, exactly like the sculpt engine's #StrokeCache::bstrength.
 */
static float paint_2d_dab_strength_get(const Paint &paint, const Brush &brush)
{
  const float random = paint.runtime != nullptr ? paint.runtime->strength_random_value : 1.0f;
  float strength = BKE_brush_alpha_get(&paint, &brush) * random;
  /* Flow for the 2D canvas (#BRUSH_PAINT_USE_FLOW_2D): the sculpt color engine multiplies every
   * dab by #Brush::flow unconditionally; this flag opts the 2D path into the same per-stamp
   * buildup, so a low Flow lays the paint down gradually over overlapping stamps instead of at
   * full Strength right away. The runtime value also carries Flow Pressure and its invert, matching
   * the sculpt color path; off by default, because plain Image Paint treats the Strength as the
   * whole dab alpha and existing brushes carry flow = 0. */
  if (brush.paint_flags & BRUSH_PAINT_USE_FLOW_2D) {
    strength *= paint.runtime != nullptr ? paint.runtime->flow_pressure_value : brush.flow;
  }
  return strength;
}

static void paint_2d_lift_soften(ImagePaintState *s,
                                 ImagePaintTile *tile,
                                 ImBuf *ibuf,
                                 ImBuf *ibufb,
                                 const int *pos,
                                 const short paint_tile)
{
  bool sharpen = (tile->cache.invert ^ ((s->brush->flag & BRUSH_DIR_IN) != 0));
  float threshold = s->brush->sharp_threshold;
  int x, y, xi, yi, xo, yo, xk, yk;
  float count;
  int out_off[2], in_off[2], dim[2];
  int diff_pos[2];
  float outrgb[4];
  float rgba[4];
  BlurKernel *kernel = s->blurkernel;

  dim[0] = ibufb->x;
  dim[1] = ibufb->y;
  in_off[0] = pos[0];
  in_off[1] = pos[1];
  out_off[0] = out_off[1] = 0;

  if (!paint_tile) {
    IMB_rectclip(ibuf, ibufb, &in_off[0], &in_off[1], &out_off[0], &out_off[1], &dim[0], &dim[1]);

    if ((dim[0] == 0) || (dim[1] == 0)) {
      return;
    }
  }

  /* find offset inside mask buffers to sample them */
  sub_v2_v2v2_int(diff_pos, out_off, in_off);

  for (y = 0; y < dim[1]; y++) {
    for (x = 0; x < dim[0]; x++) {
      /* get input pixel */
      xi = in_off[0] + x;
      yi = in_off[1] + y;

      count = 0.0;
      if (paint_tile) {
        paint_2d_ibuf_tile_convert(ibuf, &xi, &yi, paint_tile);
        if (xi < ibuf->x && xi >= 0 && yi < ibuf->y && yi >= 0) {
          paint_2d_ibuf_rgb_get(ibuf, xi, yi, rgba);
        }
        else {
          zero_v4(rgba);
        }
      }
      else {
        /* coordinates have been clipped properly here, it should be safe to do this */
        paint_2d_ibuf_rgb_get(ibuf, xi, yi, rgba);
      }
      zero_v4(outrgb);

      for (yk = 0; yk < kernel->side; yk++) {
        for (xk = 0; xk < kernel->side; xk++) {
          count += paint_2d_ibuf_add_if(ibuf,
                                        xi + xk - kernel->pixel_len,
                                        yi + yk - kernel->pixel_len,
                                        outrgb,
                                        paint_tile,
                                        kernel->wdata[xk + yk * kernel->side]);
        }
      }

      if (count > 0.0f) {
        mul_v4_fl(outrgb, 1.0f / count);

        if (sharpen) {
          /* subtract blurred image from normal image gives high pass filter */
          sub_v3_v3v3(outrgb, rgba, outrgb);

          /* Now rgba_ub contains the edge result, but this should be converted to luminance to
           * avoid colored speckles appearing in final image, and also to check for threshold. */
          outrgb[0] = outrgb[1] = outrgb[2] = IMB_colormanagement_get_luminance(outrgb);
          if (fabsf(outrgb[0]) > threshold) {
            float mask = paint_2d_dab_strength_get(*s->paint, *s->brush);
            float alpha = rgba[3];
            rgba[3] = outrgb[3] = mask;

            /* add to enhance edges */
            blend_color_add_float(outrgb, rgba, outrgb);
            outrgb[3] = alpha;
          }
          else {
            copy_v4_v4(outrgb, rgba);
          }
        }
      }
      else {
        copy_v4_v4(outrgb, rgba);
      }
      /* write into brush buffer */
      xo = out_off[0] + x;
      yo = out_off[1] + y;
      paint_2d_ibuf_rgb_set(ibufb, xo, yo, false, outrgb);
    }
  }
}

static void paint_2d_set_region(
    ImagePaintRegion *region, int destx, int desty, int srcx, int srcy, int width, int height)
{
  region->destx = destx;
  region->desty = desty;
  region->srcx = srcx;
  region->srcy = srcy;
  region->width = width;
  region->height = height;
}

static int paint_2d_torus_split_region(ImagePaintRegion region[4],
                                       ImBuf *dbuf,
                                       const ImBuf *sbuf,
                                       short paint_tile)
{
  int destx = region->destx;
  int desty = region->desty;
  int srcx = region->srcx;
  int srcy = region->srcy;
  int width = region->width;
  int height = region->height;
  int origw, origh, w, h, tot = 0;

  /* convert destination and source coordinates to be within image */
  if (paint_tile & PAINT_TILE_X) {
    destx = destx % dbuf->x;
    if (destx < 0) {
      destx += dbuf->x;
    }
    srcx = srcx % sbuf->x;
    if (srcx < 0) {
      srcx += sbuf->x;
    }
  }
  if (paint_tile & PAINT_TILE_Y) {
    desty = desty % dbuf->y;
    if (desty < 0) {
      desty += dbuf->y;
    }
    srcy = srcy % sbuf->y;
    if (srcy < 0) {
      srcy += sbuf->y;
    }
  }
  /* clip width of blending area to destination imbuf, to avoid writing the
   * same pixel twice */
  origw = w = (width > dbuf->x) ? dbuf->x : width;
  origh = h = (height > dbuf->y) ? dbuf->y : height;

  /* clip within image */
  IMB_rectclip(dbuf, sbuf, &destx, &desty, &srcx, &srcy, &w, &h);
  paint_2d_set_region(&region[tot++], destx, desty, srcx, srcy, w, h);

  /* do 3 other rects if needed */
  if ((paint_tile & PAINT_TILE_X) && w < origw) {
    paint_2d_set_region(
        &region[tot++], (destx + w) % dbuf->x, desty, (srcx + w) % sbuf->x, srcy, origw - w, h);
  }
  if ((paint_tile & PAINT_TILE_Y) && h < origh) {
    paint_2d_set_region(
        &region[tot++], destx, (desty + h) % dbuf->y, srcx, (srcy + h) % sbuf->y, w, origh - h);
  }
  if ((paint_tile & PAINT_TILE_X) && (paint_tile & PAINT_TILE_Y) && (w < origw) && (h < origh)) {
    paint_2d_set_region(&region[tot++],
                        (destx + w) % dbuf->x,
                        (desty + h) % dbuf->y,
                        (srcx + w) % sbuf->x,
                        (srcy + h) % sbuf->y,
                        origw - w,
                        origh - h);
  }

  return tot;
}

static void paint_2d_lift_smear(const ImBuf *ibuf, ImBuf *ibufb, int *pos, short paint_tile)
{
  ImagePaintRegion region[4];
  int a, tot;

  paint_2d_set_region(region, 0, 0, pos[0], pos[1], ibufb->x, ibufb->y);
  tot = paint_2d_torus_split_region(region, ibufb, ibuf, paint_tile);

  for (a = 0; a < tot; a++) {
    IMB_copy_rect(ibufb,
                  ibuf,
                  int2(region[a].srcx, region[a].srcy),
                  int2(region[a].destx, region[a].desty),
                  int2(region[a].width, region[a].height));
  }
}

static ImBuf *paint_2d_lift_clone(ImBuf *ibuf, ImBuf *ibufb, const int *pos)
{
  /* NOTE: #allocImbuf returns zeroed memory, so regions outside image will
   * have zero alpha, and hence not be blended onto the image */
  int w = ibufb->x, h = ibufb->y, destx = 0, desty = 0, srcx = pos[0], srcy = pos[1];
  ImBufFlags ibflags = ibufb->flags;
  if (ibufb->byte_data()) {
    ibflags |= ImBufFlags::ByteData;
  }
  if (ibufb->float_data()) {
    ibflags |= ImBufFlags::FloatData;
  }
  ImBuf *clonebuf = IMB_allocImBuf(w, h, ibflags);
  clonebuf->color_mode = ibufb->color_mode;

  IMB_rectclip(clonebuf, ibuf, &destx, &desty, &srcx, &srcy, &w, &h);
  IMB_rectblend(clonebuf,
                clonebuf,
                ibufb,
                nullptr,
                nullptr,
                nullptr,
                0,
                destx,
                desty,
                destx,
                desty,
                destx,
                desty,
                w,
                h,
                IMB_BLEND_COPY_ALPHA,
                false);
  IMB_rectblend(clonebuf,
                clonebuf,
                ibuf,
                nullptr,
                nullptr,
                nullptr,
                0,
                destx,
                desty,
                destx,
                desty,
                srcx,
                srcy,
                w,
                h,
                IMB_BLEND_COPY_RGB,
                false);

  return clonebuf;
}

static void paint_2d_convert_brushco(ImBuf *ibufb, const float pos[2], int ipos[2])
{
  ipos[0] = int(floorf(pos[0] - ibufb->x / 2));
  ipos[1] = int(floorf(pos[1] - ibufb->y / 2));
}

static void paint_2d_do_making_brush(ImagePaintState *s,
                                     ImagePaintTile *tile,
                                     ImagePaintRegion *region,
                                     ImBuf *frombuf,
                                     float mask_max,
                                     short blend,
                                     int tilex,
                                     int tiley,
                                     int tilew,
                                     int tileh)
{
  ImBuf tmpbuf;
  IMB_initImBuf(&tmpbuf, ED_IMAGE_UNDO_TILE_SIZE, ED_IMAGE_UNDO_TILE_SIZE, ImBufFlags::Zero);

  PaintTileMap *undo_tiles = ED_image_paint_tile_map_get();

  for (int ty = tiley; ty <= tileh; ty++) {
    for (int tx = tilex; tx <= tilew; tx++) {
      /* retrieve original pixels + mask from undo buffer */
      ushort *mask;
      int origx = region->destx - tx * ED_IMAGE_UNDO_TILE_SIZE;
      int origy = region->desty - ty * ED_IMAGE_UNDO_TILE_SIZE;

      if (const ImBuf *data = ED_image_paint_tile_find(
              undo_tiles, s->image, tile->canvas, &tile->iuser, tx, ty, &mask, false))
      {
        if (tile->canvas->float_data()) {
          tmpbuf.float_buffer = data->float_buffer;
        }
        else {
          tmpbuf.byte_buffer = data->byte_buffer;
        }
      }

      /* Threaded by rows. A dab reaches one or two rows of undo tiles, so the parallel loop over
       * tile rows in the callers leaves most of the cores idle, and this serial blend was about
       * half of an Area Plane dab (measured with `DEBUG_PAINT_DAB_TIMING`). The rows are
       * independent, so the result is the same. */
      IMB_rectblend_threaded(
          tile->canvas,
          &tmpbuf,
          frombuf,
          mask,
          tile->cache.curve_mask_cache.curve_mask,
          tile->cache.tex_mask,
          mask_max,
          region->destx,
          region->desty,
          origx,
          origy,
          region->srcx,
          region->srcy,
          region->width,
          region->height,
          IMB_BlendMode(blend),
          ((s->brush->flag & BRUSH_ACCUMULATE) != 0 && !s->painter->material_erase));
    }
  }
}

struct Paint2DForeachData {
  ImagePaintState *s;
  ImagePaintTile *tile;
  ImagePaintRegion *region;
  ImBuf *frombuf;
  float mask_max;
  short blend;
  int tilex;
  int tilew;
};

static void paint_2d_op_foreach_do(void *__restrict data_v,
                                   const int iter,
                                   const TaskParallelTLS *__restrict /*tls*/)
{
  Paint2DForeachData *data = static_cast<Paint2DForeachData *>(data_v);
  paint_2d_do_making_brush(data->s,
                           data->tile,
                           data->region,
                           data->frombuf,
                           data->mask_max,
                           data->blend,
                           data->tilex,
                           iter,
                           data->tilew,
                           iter);
}

static int paint_2d_op(void *state,
                       ImagePaintTile *tile,
                       const float lastpos[2],
                       const float pos[2])
{
  ImagePaintState *s = (static_cast<ImagePaintState *>(state));
  const ImagePaintSettings &image_paint_settings = s->scene->toolsettings->imapaint;
  ImBuf *clonebuf = nullptr, *frombuf;
  ImBuf *canvas = tile->canvas;
  ImBuf *ibufb = tile->cache.ibuf;
  ImagePaintRegion region[4];
  short paint_tile = s->symmetry & (PAINT_TILE_X | PAINT_TILE_Y);
  short blend = s->blend;
  const float *offset = image_paint_settings.clone_offset;
  float liftpos[2];
  float mask_max = paint_2d_dab_strength_get(*s->paint, *s->brush);
  int bpos[2], blastpos[2], bliftpos[2];
  int a, tot;

  paint_2d_convert_brushco(ibufb, pos, bpos);

  /* lift from canvas */
  if (s->brush_type == IMAGE_PAINT_BRUSH_TYPE_SOFTEN) {
    paint_2d_lift_soften(s, tile, canvas, ibufb, bpos, paint_tile);
    blend = IMB_BLEND_INTERPOLATE;
  }
  else if (s->brush_type == IMAGE_PAINT_BRUSH_TYPE_SMEAR) {
    if (lastpos[0] == pos[0] && lastpos[1] == pos[1]) {
      return 0;
    }

    paint_2d_convert_brushco(ibufb, lastpos, blastpos);
    paint_2d_lift_smear(canvas, ibufb, blastpos, paint_tile);
    blend = IMB_BLEND_INTERPOLATE;
  }
  else if (s->brush_type == IMAGE_PAINT_BRUSH_TYPE_CLONE && s->clonecanvas) {
    liftpos[0] = pos[0] - offset[0] * canvas->x;
    liftpos[1] = pos[1] - offset[1] * canvas->y;

    paint_2d_convert_brushco(ibufb, liftpos, bliftpos);
    clonebuf = paint_2d_lift_clone(s->clonecanvas, ibufb, bliftpos);
  }

  frombuf = (clonebuf) ? clonebuf : ibufb;

  if (paint_tile) {
    paint_2d_set_region(region, bpos[0], bpos[1], 0, 0, frombuf->x, frombuf->y);
    tot = paint_2d_torus_split_region(region, canvas, frombuf, paint_tile);
  }
  else {
    paint_2d_set_region(region, bpos[0], bpos[1], 0, 0, frombuf->x, frombuf->y);
    tot = 1;
  }


  /* blend into canvas */
  for (a = 0; a < tot; a++) {
    {
      const PaintDabTimer dirty_timer(PAINT_DAB_TIMER_2D_DIRTY,
                                      int64_t(region[a].width) * int64_t(region[a].height));
      ED_imapaint_dirty_region(s->image,
                               canvas,
                               &tile->iuser,
                               region[a].destx,
                               region[a].desty,
                               region[a].width,
                               region[a].height,
                               true);
    }

    if (s->do_masking) {
      /* masking, find original pixels tiles from undo buffer to composite over */
      int tilex, tiley, tilew, tileh;

      imapaint_region_tiles(canvas,
                            region[a].destx,
                            region[a].desty,
                            region[a].width,
                            region[a].height,
                            &tilex,
                            &tiley,
                            &tilew,
                            &tileh);

      if (tiley == tileh) {
        paint_2d_do_making_brush(
            s, tile, &region[a], frombuf, mask_max, blend, tilex, tiley, tilew, tileh);
      }
      else {
        Paint2DForeachData data;
        data.s = s;
        data.tile = tile;
        data.region = &region[a];
        data.frombuf = frombuf;
        data.mask_max = mask_max;
        data.blend = blend;
        data.tilex = tilex;
        data.tilew = tilew;

        TaskParallelSettings settings;
        BLI_parallel_range_settings_defaults(&settings);
        BLI_task_parallel_range(tiley, tileh + 1, &data, paint_2d_op_foreach_do, &settings);
      }
    }
    else {
      /* no masking, composite brush directly onto canvas */
      IMB_rectblend_threaded(canvas,
                             canvas,
                             frombuf,
                             nullptr,
                             tile->cache.curve_mask_cache.curve_mask,
                             tile->cache.tex_mask,
                             mask_max,
                             region[a].destx,
                             region[a].desty,
                             region[a].destx,
                             region[a].desty,
                             region[a].srcx,
                             region[a].srcy,
                             region[a].width,
                             region[a].height,
                             IMB_BlendMode(blend),
                             false);
    }
  }

  if (clonebuf) {
    IMB_freeImBuf(clonebuf);
  }

  return 1;
}

static int paint_2d_canvas_set(ImagePaintState *s, const Paint *paint, bool use_pbr_clone_stamp)
{
  /* The legacy Clone brush lifts from #ImagePaintSettings.clone and requires it. The 2D Clone
   * Stamp reads from its own picked source instead, so the legacy canvas is neither needed nor
   * required -- demanding it here would abort every Clone Stamp stroke before its first dab. */
  if (s->brush_type == IMAGE_PAINT_BRUSH_TYPE_CLONE && !use_pbr_clone_stamp) {
    const ImagePaintSettings &image_paint_settings = s->scene->toolsettings->imapaint;
    Image *ima = image_paint_settings.clone;
    ImBuf *ibuf = BKE_image_acquire_ibuf(ima, nullptr, nullptr);

    if (!ima || !ibuf || !(ibuf->byte_data() || ibuf->float_data())) {
      BKE_image_release_ibuf(ima, ibuf, nullptr);
      return 0;
    }

    s->clonecanvas = ibuf;

    /* temporarily add float rect for cloning */
    if (s->tiles[0].canvas->float_data() && !s->clonecanvas->float_data()) {
      IMB_float_from_byte(s->clonecanvas);
    }
    else if (!s->tiles[0].canvas->float_data() && !s->clonecanvas->byte_data()) {
      IMB_byte_from_float(s->clonecanvas);
    }
  }

  /* set masking */
  s->do_masking = paint_use_opacity_masking(paint, s->brush);

  return 1;
}

static void paint_2d_canvas_free(ImagePaintState *s)
{
  for (int i = 0; i < s->num_tiles; i++) {
    BKE_image_release_ibuf(s->image, s->tiles[i].canvas, nullptr);
  }
  const ImagePaintSettings &image_paint_settings = s->scene->toolsettings->imapaint;
  BKE_image_release_ibuf(image_paint_settings.clone, s->clonecanvas, nullptr);

  if (s->blurkernel) {
    paint_delete_blur_kernel(s->blurkernel);
    MEM_delete(s->blurkernel);
  }
}

static bool is_inside_tile(const int size[2], const float pos[2], const float brush[2])
{
  return (pos[0] >= -brush[0]) && (pos[0] < size[0] + brush[0]) && (pos[1] >= -brush[1]) &&
         (pos[1] < size[1] + brush[1]);
}

static void paint_2d_uv_to_coord(ImagePaintTile *tile, const float uv[2], float coord[2])
{
  coord[0] = (uv[0] - tile->uv_origin[0]) * tile->size[0];
  coord[1] = (uv[1] - tile->uv_origin[1]) * tile->size[1];
}

static bool paint_2d_use_area_plane_mesh(const BrushPainter *painter)
{
  return painter->area_plane_mesh != nullptr && painter->area_plane_mesh->is_valid();
}

static bool paint_2d_use_area_plane(const BrushPainter *painter)
{
  if (!painter->use_material_channel_color || !paint_2d_use_area_plane_mesh(painter)) {
    return false;
  }

  if (painter->brush == nullptr) {
    return false;
  }

  /* The mesh can also exist solely for symmetry. It must not redirect a screen-space PBR source
   * (View, Tiled, Stencil, or Random) through the Area Plane rasterizer: those sources are sampled
   * by the regular 2D dab path so their coordinates match the cursor overlay. */
  if (painter->channel_sources != nullptr || painter->brush->material_paint != nullptr) {
    return paint_2d_shared_source_map_mode(painter) == MTEX_MAP_MODE_AREA;
  }

  /* A stroke with neither channel sources nor material settings is driven by the classic brush
   * texture alone. Without such a texture there is no screen-space mapping to preserve, so keep
   * the Area Plane path it used before. */
  return painter->brush->mtex.tex == nullptr ||
         painter->brush->mtex.brush_map_mode == MTEX_MAP_MODE_AREA;
}

/**
 * Sample one channel of a brush-mapped Image / Baked / Mtex source on the Area Plane raster.
 * Mask coverage no longer comes through here: #mask_coverage_sample_area_2d owns the cache decision
 * and returns a grey, so this function only reads values and colors.
 */
static void paint_2d_sample_area_mtex(
    const BrushPainter *painter,
    const ed::sculpt_paint::material::ChannelSourceSet::ChannelSource &source,
    const float4x4 &local_mat,
    const float3 &position,
    const float2 &uv,
    const int thread,
    ImagePool *pool,
    float *r_value,
    float4 &r_rgba)
{
  if (source.kind == ed::sculpt_paint::material::ChannelSourceKind::Constant) {
    r_rgba = source.constant_value;
    if (r_value != nullptr) {
      *r_value = source.constant_value.x;
    }
    return;
  }
  if (source.kind == ed::sculpt_paint::material::ChannelSourceKind::Baked &&
      source.baked_target_uv)
  {
    if (!painter->channel_sources->sample_baked(source, uv.x, uv.y, r_value, r_rgba)) {
      r_rgba = float4(0.0f);
      if (r_value != nullptr) {
        *r_value = 0.0f;
      }
    }
    return;
  }
  /* The shared source mapping mirrors every channel's source the same way, so the flip resolves
   * once for both branches below and is applied to the placement before either sampler reads it. */
  const ed::sculpt_paint::material::SourceFlip source_flip =
      ed::sculpt_paint::material::material_source_flip(
          *painter->brush, painter->paint ? painter->paint->runtime : nullptr);
  if (source.kind == ed::sculpt_paint::material::ChannelSourceKind::Baked) {
    float3 point = position;
    mul_m4_v3(local_mat.ptr(), point);
    /* Preserve Aspect widens the raw coordinates before Size, the same placement the stroke
     * samplers apply (#sample_direct_layout). The correction was resolved once with the source. */
    float tex_x = point.x * source.aspect.x * source.mtex->size[0] + source.mtex->ofs[0];
    float tex_y = point.y * source.aspect.y * source.mtex->size[1] + source.mtex->ofs[1];
    ed::sculpt_paint::material::material_source_flip_coords(source_flip, tex_x, tex_y);
    const bool ok = painter->channel_sources->sample_image_direct(
        source, tex_x, tex_y, r_value, r_rgba);
    if (!ok) {
      r_rgba = float4(0.0f);
      if (r_value != nullptr) {
        *r_value = 0.0f;
      }
    }
    return;
  }
  float3 point = position;
  mul_m4_v3(local_mat.ptr(), point);
  const MTex *mtex = source.mtex;
  float tex_x = point.x * source.aspect.x * mtex->size[0] + mtex->ofs[0];
  float tex_y = point.y * source.aspect.y * mtex->size[1] + mtex->ofs[1];
  ed::sculpt_paint::material::material_source_flip_coords(source_flip, tex_x, tex_y);
  if (!painter->channel_sources->sample_image_direct(source, tex_x, tex_y, r_value, r_rgba)) {
    if (source.kind == ed::sculpt_paint::material::ChannelSourceKind::Image) {
      /* No #Tex to hand to the texture engine; see #sample_channel_source_with_layout. */
      r_rgba = float4(0.0f);
      if (r_value != nullptr) {
        *r_value = 0.0f;
      }
      return;
    }
    float value_unused;
    /* The coordinates already carry the shared flip, and a #eBrushTextureSlot::ChannelSource
     * sample has neither a flip nor an invert of its own, so the bare sampler reads the same
     * point instead of mirroring it a second time. */
    paint_get_tex_pixel(
        mtex, tex_x, tex_y, pool, thread, r_value != nullptr ? r_value : &value_unused, r_rgba);
  }
  add_v3_fl(r_rgba, painter->brush->texture_sample_bias);
  if (r_value != nullptr) {
    *r_value -= painter->brush->texture_sample_bias;
  }
}

static bool paint_2d_area_plane_falloff(const Brush *brush,
                                        const float4x4 &object_to_brush,
                                        const float3 &position,
                                        float *r_strength)
{
  float3 local = position;
  mul_m4_v3(object_to_brush.ptr(), local);
  /* Area Plane uses the same brush-local footprint as the regular 2D dab path. */
  const float distance = (brush->texture_clip_shape == BRUSH_TEXTURE_CLIP_RECTANGLE) ?
                             std::max(std::abs(local.x), std::abs(local.y)) :
                             math::length(local);
  if (distance > 1.0f) {
    return false;
  }
  *r_strength = BKE_brush_curve_strength_clamped(brush, distance, 1.0f);
  return *r_strength > 0.0f;
}

static void paint_2d_area_encode_canvas_rgb(const BrushPainterCache *cache,
                                            const bool is_normal,
                                            float rgb[3])
{
  if (is_normal) {
    return;
  }
  ed::sculpt_paint::material::encode_canvas_rgb(
      cache->is_data, cache->is_srgb, cache->byte_colorspace, rgb);
}

static ed::sculpt_paint::AreaPlaneFrame paint_2d_area_channel_frame(
    const BrushPainter *painter,
    const eMaterialPaintChannel channel,
    const ed::sculpt_paint::AreaPlaneTriangle &tri,
    const float3 &position,
    const float radius_object,
    const bool mirrored,
    const float canvas_rotation)
{
  float rotation = 0.0f;
  if (paint_2d_channel_source_usable_2d(painter, channel)) {
    /* A Constant source is usable but carries no placement, so it has no #MTex to rotate by. In
     * Material mode every channel resolves to Constant or Baked, which makes this the common case
     * rather than an edge one. */
    const ed::sculpt_paint::material::ChannelSourceSet::ChannelSource &source =
        painter->channel_sources->source(channel);
    if (ed::sculpt_paint::material::channel_source_kind_has_placement(source.kind)) {
      rotation = source.mtex->rot;
    }
  }
  /* Anchored strokes rotate the brush by the drag direction; the cursor overlay draws that as
   * `brush_rotation + mtex.rot` (see #paint_draw_2D_view_brush_cursor_outline) and the View/Tiled
   * samplers include it through #make_direct_sample_layout / #BKE_brush_sample_tex_3d. The Area
   * Plane raster must add the same term next to #MTex.rot, otherwise the final stamp keeps the
   * brush's static angle instead of the one the preview showed. Mirrors 3D sculpt, where
   * #material::calc_area_local_mat folds #StrokeCache.special_rotation in alongside the mtex angle. */
  rotation += painter->paint->runtime->brush_rotation;
  /* The Area Plane axes follow the triangle's UV (`dpdu`/`dpdv`), which the canvas rotation then
   * turns by `-canvas_rotation` on screen. Adding it back keeps the stamp locked to the view, so
   * what the brush cursor shows is what lands on the canvas: the same guarantee the View and Tiled
   * lattices get in #brush_painter_2d_tex_mapping. */
  rotation += canvas_rotation;
  return ed::sculpt_paint::area_plane_frame_from_triangle(
      tri, position, radius_object, rotation, mirrored);
}

/**
 * Placement angle the Area Plane footprint turns with. Unlike #paint_2d_area_channel_frame it does
 * not depend on the channel: a Constant source has no placement, but the rectangle must still
 * follow the shared mapping that the cursor shows, and every channel must share one footprint.
 */
static float paint_2d_area_footprint_rotation(const BrushPainter *painter)
{
  const Brush *brush = painter->brush;
  const float placement_rotation = (brush->material_paint != nullptr) ?
                                       brush->material_paint->shared_source_mapping.rot :
                                       brush->mtex.rot;
  /* Same anchored term as #paint_2d_area_channel_frame: the rectangle outline must turn with the
   * angle the cursor overlay shows, not the brush's static one. */
  return placement_rotation + painter->paint->runtime->brush_rotation;
}

static void paint_2d_area_sample_channel_color(const BrushPainter *painter,
                                                const BrushPainterCache *cache,
                                                const eMaterialPaintChannel channel,
                                                const float4x4 &local_mat,
                                                const float3 &position,
                                                const float2 &uv,
                                                const int thread,
                                                ImagePool *pool,
                                               const PaintModeSettings &paint_mode,
                                               const bool decode_linear,
                                               const bool encode_canvas,
                                               const bool apply_flip,
                                               float3 &r_rgb)
{
  if (!paint_2d_channel_source_usable_2d(painter, channel)) {
    r_rgb = float3(painter->material_channel_color[0],
                   painter->material_channel_color[1],
                   painter->material_channel_color[2]);
    if (encode_canvas) {
      paint_2d_area_encode_canvas_rgb(cache, channel == PAINT_MATERIAL_CHANNEL_NORMAL, r_rgb);
    }
    return;
  }

  const ed::sculpt_paint::material::ChannelSourceSet::ChannelSource &source =
      painter->channel_sources->source(channel);
  if (painter->material_mask_source && channel == painter->material_channel) {
    /* The Mask Source is a coverage, not a channel value: read it through the dedicated module so
     * the cache decision never reaches this color path, and apply its invert exactly once here. */
    ed::sculpt_paint::material::MaskCoverageSampleArea2D params;
    params.channel = channel;
    params.sources = painter->channel_sources.get();
    params.source = &source;
    params.coverage = painter->mask_source_coverage.get();
    /* The Area sampler uses the source's own placement, like the non-Mask Area path; the per-dab
     * 2D remap only matters to the View path's texture engine. */
    params.mtex = source.mtex;
    params.paint = painter->paint;
    params.brush = painter->brush;
    params.pool = pool;
    params.texture_sample_bias = painter->brush->texture_sample_bias;
    const float raw = ed::sculpt_paint::material::mask_coverage_sample_area_2d(
        params, local_mat, position, uv, thread);
    const float grey = ed::sculpt_paint::material::mask_coverage_finish_2d(
        painter->mask_source_invert, raw);
    r_rgb = float3(grey);
    if (encode_canvas) {
      /* Only the flat-source batch path asks for encoding; the per-texel Mask branch reads the
       * grey as coverage and never writes it as a color. */
      paint_2d_area_encode_canvas_rgb(cache, false, r_rgb);
    }
    return;
  }

  const bool is_normal = channel == PAINT_MATERIAL_CHANNEL_NORMAL;
  /* Scalar channels read `value` below, so the color conversion and flip are skipped for them. */
  const bool is_color = paint_2d_channel_writes_rgb(channel);
  float value = 0.0f;
  float4 sampled;
  /* The intensity is a luminance of the sampled color, which a color channel never reads. */
  paint_2d_sample_area_mtex(painter,
                            source,
                            local_mat,
                            position,
                            uv,
                            thread,
                            pool,
                            is_color ? nullptr : &value,
                            sampled);
  const bke::PaintRuntime *paint_runtime = painter->paint->runtime;
  if (is_color && decode_linear && !is_normal && source.do_linear_conversion &&
      (paint_runtime == nullptr || !paint_runtime->do_linear_conversion))
  {
    IMB_colormanagement_colorspace_to_scene_linear_v3(sampled, source.colorspace);
  }
  /* Same correction state and order as the stroke and view-dab paths; no-op for Normal/scalars. */
  if (decode_linear) {
    paint_2d_apply_channel_rgb_correction(painter, channel, sampled);
  }
  if (is_color && apply_flip && source.flip_green_channel) {
    sampled[1] = 1.0f - sampled[1];
  }
  if (is_color) {
    r_rgb = float3(sampled[0], sampled[1], sampled[2]);
  }
  else {
    const float2 range = BKE_paint_material_channel_range(paint_mode, channel);
    const float intensity = math::clamp(
        paint_2d_scalar_source_finish(painter, source, channel, value), range.x, range.y);
    r_rgb = float3(intensity, intensity, intensity);
  }
  if (encode_canvas) {
    paint_2d_area_encode_canvas_rgb(cache, is_normal, r_rgb);
  }
}

/** Texture Mask coverage at a surface position, in the same Area Plane frame the stroke uses. */
static float paint_2d_area_sample_mask_factor(const BrushPainter *painter,
                                              const float4x4 &mask_local_mat,
                                              const float3 &position,
                                              const int thread,
                                              ImagePool *pool)
{
  /* The sampler is resolved by the caller before its parallel loop: the per-texel path must not
   * write the shared optional from several worker threads. */
  return ed::sculpt_paint::material::paint_mask_texture_coverage(
      *painter->brush,
      painter->paint,
      position,
      math::transform_point(mask_local_mat, position),
      float2(-1.0f),
      thread,
      pool,
      painter->mask_lut.get(),
      painter->mask_correction_sampler.has_value() ? &*painter->mask_correction_sampler :
                                                     nullptr);
}

/**
 * Erase strength from the brush texture at \a position. An erase stroke has no channel sources, so
 * the texture itself scales the strength.
 */
static float paint_2d_area_sample_erase_strength(const BrushPainter *painter,
                                                 const float4x4 &erase_local_mat,
                                                 const float3 &position,
                                                 const int thread,
                                                 ImagePool *pool)
{
  const MTex *mtex = &painter->brush->mtex;
  const float3 point = math::transform_point(erase_local_mat, position);
  float value = 1.0f;
  float4 sampled;
  /* Erase strength samples the brush texture as a strength mask, so it takes the texture's flip
   * and invert (#paint_get_brush_tex_pixel). The invert runs before the bias threshold below, the
   * same order the cursor's erase-strength overlay uses. */
  paint_get_brush_tex_pixel(painter->paint,
                            *painter->brush,
                            mtex,
                            eBrushTextureSlot::Brush,
                            point.x * mtex->size[0] + mtex->ofs[0],
                            point.y * mtex->size[1] + mtex->ofs[1],
                            pool,
                            thread,
                            &value,
                            sampled);
  return math::clamp(value - painter->brush->texture_sample_bias, 0.0f, 1.0f);
}

static void paint_2d_blend_area_buffer(ImagePaintState *s,
                                       ImagePaintTile *tile,
                                       const int destx,
                                       const int desty,
                                       ImBuf *frombuf,
                                       ushort *mask,
                                       const short blend,
                                       const int width,
                                       const int height)
{
  ImagePaintRegion region;
  paint_2d_set_region(&region, destx, desty, 0, 0, width, height);
  {
    const PaintDabTimer dirty_timer(PAINT_DAB_TIMER_2D_DIRTY, int64_t(width) * int64_t(height));
    ED_imapaint_dirty_region(s->image,
                             tile->canvas,
                             &tile->iuser,
                             region.destx,
                             region.desty,
                             region.width,
                             region.height,
                             true);
  }

  const float mask_max = paint_2d_dab_strength_get(*s->paint, *s->brush);
  if (s->do_masking) {
    ushort *saved_curve_mask = tile->cache.curve_mask_cache.curve_mask;
    ushort *saved_tex_mask = tile->cache.tex_mask;
    tile->cache.curve_mask_cache.curve_mask = mask;
    tile->cache.tex_mask = nullptr;

    int tilex, tiley, tilew, tileh;
    imapaint_region_tiles(tile->canvas,
                          region.destx,
                          region.desty,
                          region.width,
                          region.height,
                          &tilex,
                          &tiley,
                          &tilew,
                          &tileh);
    if (tiley == tileh) {
      paint_2d_do_making_brush(
          s, tile, &region, frombuf, mask_max, blend, tilex, tiley, tilew, tileh);
    }
    else {
      /* One task per row of undo tiles, as the regular dab does: the tiles are disjoint, and this
       * serial loop was the whole cost of an Area Plane dab. */
      Paint2DForeachData data;
      data.s = s;
      data.tile = tile;
      data.region = &region;
      data.frombuf = frombuf;
      data.mask_max = mask_max;
      data.blend = blend;
      data.tilex = tilex;
      data.tilew = tilew;

      TaskParallelSettings settings;
      BLI_parallel_range_settings_defaults(&settings);
      BLI_task_parallel_range(tiley, tileh + 1, &data, paint_2d_op_foreach_do, &settings);
    }

    tile->cache.curve_mask_cache.curve_mask = saved_curve_mask;
    tile->cache.tex_mask = saved_tex_mask;
  }
  else {
    IMB_rectblend_threaded(tile->canvas,
                           tile->canvas,
                           frombuf,
                           nullptr,
                           mask,
                           nullptr,
                           mask_max,
                           region.destx,
                           region.desty,
                           region.destx,
                           region.desty,
                           region.srcx,
                           region.srcy,
                           region.width,
                           region.height,
                           IMB_BlendMode(blend),
                           false);
  }
  tile->need_redraw = true;
}

/** Largest rasterized triangle bbox along one axis, in texels. */
static constexpr int AREA_PLANE_TRIANGLE_MAX_SIZE = 8192;

/* The mirrored point misses the surface by however asymmetric the mesh is, so the tolerance
 * scales with the mesh, never with the brush or the destination image: one mirrored lookup is
 * shared by material channels that may paint into images of different sizes. */
static constexpr float AREA_PLANE_SYMMETRY_SNAP_FACTOR = 1.0f;
/* A mirror this close to the original writes the same texels twice, darkening the seam. */
static constexpr float AREA_PLANE_SYMMETRY_MERGE_FACTOR = 0.25f;
/* Beyond this ratio the mirrored stroke jumped UV islands; interpolating would drag a band
 * across empty UV space. */
static constexpr float AREA_PLANE_SYMMETRY_ISLAND_JUMP_FACTOR = 4.0f;

/**
 * One covered texel of an Area Plane dab. Falloff, alpha and the unfolded sample position are
 * independent of the destination channel, so extras reuse this list and only sample RGB.
 */
struct AreaPlaneCoveragePixel {
  float3 sample_position = {};
  float2 uv = {};
  uint16_t lx = 0;
  uint16_t ly = 0;
  uint16_t falloff = 0;
  uint16_t alpha = 65535;
  /** Texture Mask coverage (#Brush.mask_mtex), independent of the Alpha source factor. */
  uint16_t mask = 65535;
};

struct AreaPlaneTriCoverage {
  int x0 = 0;
  int y0 = 0;
  int w = 0;
  int h = 0;
  Vector<AreaPlaneCoveragePixel> pixels;
};

struct AreaPlaneTileCoverage {
  int size[2] = {0, 0};
  float uv_origin[2] = {0.0f, 0.0f};
  Vector<AreaPlaneTriCoverage> tris;
};

struct AreaPlaneImBufDeleter {
  void operator()(ImBuf *ibuf) const
  {
    if (ibuf) {
      IMB_freeImBuf(ibuf);
    }
  }
};

struct AreaPlaneDabGeom {
  bool valid = false;
  ed::sculpt_paint::AreaPlaneHit hit;
  float radius_object = 0.0f;
  /**
   * Object-space radius of the disc enclosing the whole footprint: larger than #radius_object for
   * the rectangle clip, whose corners reach `sqrt(2)` in brush-local units.
   */
  float footprint_radius_object = 0.0f;
  /** Brush-local frame the falloff and the rectangle bounds are measured in. */
  float4x4 object_to_brush = float4x4::identity();
  Vector<int> accepted;
  Vector<float4x4> unfold_mats;
  float3 dab_normal = {};
  ed::sculpt_paint::AreaPlaneTriangle dab_tri;
  /** Mirrored dab: the stamp is reflected, not just repositioned. */
  bool flipped = false;
  /** Built on the first destination; extra maps reuse it when the tile grid matches. */
  Vector<AreaPlaneTileCoverage> coverage_tiles;
  /**
   * Grown to the largest triangle AABB this dab has rasterized. Extra channels reuse it instead
   * of allocating a new ImBuf per triangle. #IMB_rectblend uses ImBuf.x as row stride, so writes
   * must use that stride even when the used sub-rect is smaller.
   */
  std::unique_ptr<ImBuf, AreaPlaneImBufDeleter> scratch_float;
  std::unique_ptr<ImBuf, AreaPlaneImBufDeleter> scratch_byte;
  Vector<ushort> scratch_mask;
};

/**
 * One entry of the symmetry fan, shared by every material channel of this stroke.
 * Index in the owning vector is the symmetry iteration (0 = the original dab).
 *
 * Holds only what depends on the mesh and the cursor, never anything sized by the destination
 * image: #AreaPlaneDabGeom is rebuilt per state because its radius comes from that state's
 * first tile.
 */
struct SymmetryDab {
  /** Evaluated already; channels after the first must not recompute it. */
  bool computed = false;
  /** The mirrored point landed on the surface within tolerance. */
  bool valid = false;
  /** This iteration mirrors an odd number of axes, so the stamp is flipped. */
  bool flipped = false;
  /** Mirrored dab center, Area Plane path. */
  ed::sculpt_paint::AreaPlaneHit hit;
  /** Mirrored dab center in UV, both paths. */
  float2 new_uv = float2(0.0f);
  /** Mirrored stroke origin in UV, View Plane path. */
  float2 old_uv = float2(0.0f);
  /** #old_uv is a real mirrored hit rather than a copy of #new_uv. */
  bool has_old_uv = false;
  /**
   * Local UV Jacobian of this mirror pass (see #symmetry_uv_jacobian): how this pass's UV
   * responds to a motion of the original dab's UV. A mirrored unwrap makes it a reflection, which
   * is what turns the Clone Stamp's mirrored dab into a mirror image of the original instead of a
   * translated copy. Filled only when the caller passes `need_uv_jacobian`; #has_symm_jacobian
   * says whether it was.
   */
  float2x2 symm_jacobian = float2x2::identity();
  bool has_symm_jacobian = false;
};

/** Symmetry iterations are the 3 axis bits, so 8 slots cover every combination. */
static constexpr int AREA_PLANE_SYMMETRY_SLOTS = 8;

/**
 * UV AABB of \a tri on \a tile, clipped to the dab's projection.
 * \return false when the triangle does not overlap this tile.
 */
static bool paint_2d_area_plane_triangle_aabb(const ImagePaintTile *tile,
                                              const ed::sculpt_paint::AreaPlaneTriangle &tri,
                                              const float3 &dab_origin,
                                              const float4x4 &unfold_mat,
                                              const float radius_object,
                                              int &r_x0,
                                              int &r_y0,
                                              int &r_w,
                                              int &r_h)
{
  float min_u = tri.uv[0].x;
  float max_u = tri.uv[0].x;
  float min_v = tri.uv[0].y;
  float max_v = tri.uv[0].y;
  for (int i = 1; i < 3; i++) {
    min_u = std::min(min_u, tri.uv[i].x);
    max_u = std::max(max_u, tri.uv[i].x);
    min_v = std::min(min_v, tri.uv[i].y);
    max_v = std::max(max_v, tri.uv[i].y);
  }
  if (max_u < tile->uv_origin[0] || min_u > tile->uv_origin[0] + 1.0f ||
      max_v < tile->uv_origin[1] || min_v > tile->uv_origin[1] + 1.0f)
  {
    return false;
  }

  /* Clip the UV AABB to the dab's projection onto this triangle. Neighbor islands sit far from
   * the cursor UV, so clipping to the cursor would drop them; the dab center mapped back to this
   * triangle's UV is the right center. The center must be folded back through #unfold_mat, the
   * same net the falloff is measured in — the raw 3D closest point is the foot of the
   * perpendicular onto a rotated face, which drifts away from the seam and would clip off the
   * far half of the disc. */
  float2 uv_c((min_u + max_u) * 0.5f, (min_v + max_v) * 0.5f);
  const float3 folded_origin = math::transform_point(math::invert(unfold_mat), dab_origin);
  float3 closest;
  closest_on_tri_to_point_v3(
      closest, folded_origin, tri.position[0], tri.position[1], tri.position[2]);
  float bary_p[3];
  interp_weights_tri_v3(bary_p, tri.position[0], tri.position[1], tri.position[2], closest);
  uv_c = tri.uv[0] * bary_p[0] + tri.uv[1] * bary_p[1] + tri.uv[2] * bary_p[2];
  const float r_uv = ed::sculpt_paint::area_plane_triangle_radius_uv(tri, radius_object);
  if (r_uv > 0.0f) {
    const float pad = r_uv * 1.05f;
    min_u = std::max(min_u, uv_c.x - pad);
    max_u = std::min(max_u, uv_c.x + pad);
    min_v = std::max(min_v, uv_c.y - pad);
    max_v = std::min(max_v, uv_c.y + pad);
  }

  int x0 = int(std::floor((min_u - tile->uv_origin[0]) * float(tile->size[0]))) - 1;
  int y0 = int(std::floor((min_v - tile->uv_origin[1]) * float(tile->size[1]))) - 1;
  int x1 = int(std::ceil((max_u - tile->uv_origin[0]) * float(tile->size[0]))) + 1;
  int y1 = int(std::ceil((max_v - tile->uv_origin[1]) * float(tile->size[1]))) + 1;
  x0 = std::max(x0, 0);
  y0 = std::max(y0, 0);
  x1 = std::min(x1, tile->size[0]);
  y1 = std::min(y1, tile->size[1]);
  int w = x1 - x0;
  int h = y1 - y0;
  if (w <= 0 || h <= 0) {
    return false;
  }
  /* Clamp to the max raster size around the dab UV instead of silently skipping the triangle. */
  if (w > AREA_PLANE_TRIANGLE_MAX_SIZE || h > AREA_PLANE_TRIANGLE_MAX_SIZE) {
    const int cx = int(std::floor((uv_c.x - tile->uv_origin[0]) * float(tile->size[0])));
    const int cy = int(std::floor((uv_c.y - tile->uv_origin[1]) * float(tile->size[1])));
    if (w > AREA_PLANE_TRIANGLE_MAX_SIZE) {
      x0 = std::max(x0, cx - AREA_PLANE_TRIANGLE_MAX_SIZE / 2);
      x1 = std::min(x1, x0 + AREA_PLANE_TRIANGLE_MAX_SIZE);
      x0 = std::max(0, x1 - AREA_PLANE_TRIANGLE_MAX_SIZE);
      x1 = std::min(x1, tile->size[0]);
    }
    if (h > AREA_PLANE_TRIANGLE_MAX_SIZE) {
      y0 = std::max(y0, cy - AREA_PLANE_TRIANGLE_MAX_SIZE / 2);
      y1 = std::min(y1, y0 + AREA_PLANE_TRIANGLE_MAX_SIZE);
      y0 = std::max(0, y1 - AREA_PLANE_TRIANGLE_MAX_SIZE);
      y1 = std::min(y1, tile->size[1]);
    }
    w = x1 - x0;
    h = y1 - y0;
    if (w <= 0 || h <= 0) {
      return false;
    }
  }
  r_x0 = x0;
  r_y0 = y0;
  r_w = w;
  r_h = h;
  return true;
}

static const AreaPlaneTileCoverage *paint_2d_area_plane_find_tile_coverage(
    const AreaPlaneDabGeom &geom, const ImagePaintTile *tile)
{
  for (const AreaPlaneTileCoverage &cov : geom.coverage_tiles) {
    if (cov.size[0] == tile->size[0] && cov.size[1] == tile->size[1] &&
        cov.uv_origin[0] == tile->uv_origin[0] && cov.uv_origin[1] == tile->uv_origin[1])
    {
      return &cov;
    }
  }
  return nullptr;
}

static ushort paint_2d_area_plane_pixel_strength(const AreaPlaneCoveragePixel &pixel,
                                                 const bool is_alpha_dest)
{
  const uint64_t alpha_mul = is_alpha_dest ? 65535u : uint64_t(pixel.alpha);
  return ushort((uint64_t(pixel.falloff) * alpha_mul * pixel.mask) /
                (65535ull * 65535ull));
}

static void paint_2d_area_plane_write_rgb(float *float_data,
                                          uchar *byte_data,
                                          const int idx,
                                          const float3 &rgb)
{
  if (float_data) {
    float *dst = float_data + idx * 4;
    dst[0] = rgb.x;
    dst[1] = rgb.y;
    dst[2] = rgb.z;
    dst[3] = 1.0f;
  }
  else {
    uchar *dst = byte_data + idx * 4;
    rgb_float_to_uchar(dst, rgb);
    dst[3] = 255;
  }
}

/** Shrink the raster AABB to the covered pixels so blend/alloc do not walk empty padding. */
static void paint_2d_area_plane_tighten_coverage(AreaPlaneTriCoverage &cov)
{
  if (cov.pixels.is_empty()) {
    cov.w = 0;
    cov.h = 0;
    return;
  }
  int min_lx = cov.w;
  int min_ly = cov.h;
  int max_lx = 0;
  int max_ly = 0;
  for (const AreaPlaneCoveragePixel &pixel : cov.pixels) {
    min_lx = std::min(min_lx, int(pixel.lx));
    min_ly = std::min(min_ly, int(pixel.ly));
    max_lx = std::max(max_lx, int(pixel.lx));
    max_ly = std::max(max_ly, int(pixel.ly));
  }
  if (min_lx == 0 && min_ly == 0 && max_lx == cov.w - 1 && max_ly == cov.h - 1) {
    return;
  }
  cov.x0 += min_lx;
  cov.y0 += min_ly;
  cov.w = max_lx - min_lx + 1;
  cov.h = max_ly - min_ly + 1;
  for (AreaPlaneCoveragePixel &pixel : cov.pixels) {
    pixel.lx = uint16_t(int(pixel.lx) - min_lx);
    pixel.ly = uint16_t(int(pixel.ly) - min_ly);
  }
}

static ImBuf *paint_2d_area_plane_ensure_scratch(AreaPlaneDabGeom &geom,
                                                 const bool is_float,
                                                 const int w,
                                                 const int h)
{
  std::unique_ptr<ImBuf, AreaPlaneImBufDeleter> &slot = is_float ? geom.scratch_float :
                                                                  geom.scratch_byte;
  if (!slot || slot->x < w || slot->y < h) {
    const int nw = slot ? std::max(w, slot->x) : w;
    const int nh = slot ? std::max(h, slot->y) : h;
    slot.reset(IMB_allocImBuf(
        nw, nh, is_float ? ImBufFlags::FloatData : ImBufFlags::ByteData));
  }
  if (!slot) {
    return nullptr;
  }
  const int stride = slot->x;
  const int64_t mask_len = int64_t(stride) * int64_t(slot->y);
  if (int64_t(geom.scratch_mask.size()) < mask_len) {
    geom.scratch_mask.resize(mask_len, ushort(0));
  }
  /* #IMB_rectblend reads mask with stride = frombuf->x. Only the used sub-rect is blended. */
  ushort *mask = geom.scratch_mask.data();
  for (int y = 0; y < h; y++) {
    memset(mask + y * stride, 0, size_t(w) * sizeof(ushort));
  }
  return slot.get();
}

/**
 * Walk the triangle AABB once: inside-test, barycentric, falloff, unfold, optional alpha.
 * Destination channels then only sample RGB at #AreaPlaneCoveragePixel.sample_position.
 */
static bool paint_2d_area_plane_build_tri_coverage(
    const ImagePaintTile *tile,
    const BrushPainter *painter,
    const ed::sculpt_paint::AreaPlaneTriangle &tri,
    const float4x4 &object_to_brush,
    const float4x4 &erase_local_mat,
    const float4x4 &unfold_mat,
    const float3 &dab_origin,
    const float3 &dab_normal,
    const float radius_object,
    const bool capture_erase_strength,
    ImagePool *pool,
    AreaPlaneTriCoverage &r_cov)
{
  r_cov = AreaPlaneTriCoverage{};
  const float3 face_normal = ed::sculpt_paint::area_plane_triangle_face_normal(tri);
  if (math::length_squared(face_normal) < 1e-12f) {
    return false;
  }
  if (!paint_2d_area_plane_triangle_aabb(tile,
                                         tri,
                                         dab_origin,
                                         unfold_mat,
                                         radius_object,
                                         r_cov.x0,
                                         r_cov.y0,
                                         r_cov.w,
                                         r_cov.h))
  {
    return false;
  }

  const int w = r_cov.w;
  const int h = r_cov.h;
  const int x0 = r_cov.x0;
  const int y0 = r_cov.y0;
  const float inv_sx = 1.0f / float(tile->size[0]);
  const float inv_sy = 1.0f / float(tile->size[1]);
  const float uv_origin_x = tile->uv_origin[0];
  const float uv_origin_y = tile->uv_origin[1];
  const Brush *brush = painter->brush;
  const bool mask_texture_active = BKE_brush_material_mask_texture_active(*brush);

  /* Resolve once before the parallel pixel loop: the sampler is shared by every worker, and a
   * lazy write from inside the loop would race on the optional. */
  if (mask_texture_active && !painter->mask_correction_sampler.has_value() &&
      BKE_brush_mask_correction_active(*brush))
  {
    painter->mask_correction_sampler = BrushMaskCorrectionSampler::resolve(
        *brush, brush->mask_mtex, pool);
  }

  /* One buffer per row, joined in order afterwards: no lock, and the result is the same on every
   * run. The bounding box usually covers far more than the triangle, so nothing is reserved up
   * front for the whole of it. */
  Array<Vector<AreaPlaneCoveragePixel, 0>> row_pixels(h);
  threading::parallel_for(IndexRange(h), 8, [&](const IndexRange y_range) {
    const int thread = BLI_task_parallel_thread_id(nullptr);
    for (const int64_t ly64 : y_range) {
      const int ly = int(ly64);
      Vector<AreaPlaneCoveragePixel, 0> &local = row_pixels[ly];
      const float uv_y = uv_origin_y + (float(y0 + ly) + 0.5f) * inv_sy;
      for (int lx = 0; lx < w; lx++) {
        const float2 uv(uv_origin_x + (float(x0 + lx) + 0.5f) * inv_sx, uv_y);
        float bary[3];
        if (!ed::sculpt_paint::area_plane_uv_pixel_inside_triangle(tri.uv, uv, bary)) {
          continue;
        }

        const float3 position = tri.position[0] * bary[0] + tri.position[1] * bary[1] +
                                tri.position[2] * bary[2];
        float3 sample_position = math::transform_point(unfold_mat, position);
        sample_position += dab_normal * (math::dot(dab_normal, dab_origin) -
                                         math::dot(dab_normal, sample_position));
        /* Measure the falloff in the unfolded net, the same space the source is sampled in.
         * Measuring the raw 3D distance instead gives every folded face its own disc centered on
         * its perpendicular foot, so the stamp splits into offset lobes across a crease. */
        float strength;
        if (!paint_2d_area_plane_falloff(brush, object_to_brush, sample_position, &strength)) {
          continue;
        }
        float alpha = 1.0f;
        if (capture_erase_strength) {
          alpha = paint_2d_area_sample_erase_strength(
              painter, erase_local_mat, sample_position, thread, pool);
        }
        const float mask = mask_texture_active ?
                               paint_2d_area_sample_mask_factor(
                                   painter, object_to_brush, sample_position, thread, pool) :
                               1.0f;

        AreaPlaneCoveragePixel pixel;
        pixel.sample_position = sample_position;
        pixel.uv = uv;
        pixel.lx = uint16_t(lx);
        pixel.ly = uint16_t(ly);
        pixel.falloff = ushort(65535.0f * strength);
        pixel.alpha = ushort(65535.0f * alpha);
        pixel.mask = ushort(65535.0f * mask);
        local.append(pixel);
      }
    }
  });
  int64_t pixels_num = 0;
  for (const Vector<AreaPlaneCoveragePixel, 0> &row : row_pixels) {
    pixels_num += row.size();
  }
  r_cov.pixels.reserve(pixels_num);
  for (const Vector<AreaPlaneCoveragePixel, 0> &row : row_pixels) {
    r_cov.pixels.extend(row);
  }
  paint_2d_area_plane_tighten_coverage(r_cov);
  return !r_cov.pixels.is_empty();
}

static bool paint_2d_area_plane_fill_and_blend(ImagePaintState *s,
                                               ImagePaintTile *tile,
                                               const AreaPlaneTriCoverage &cov,
                                               const float4x4 &channel_local_mat,
                                               ImagePool *pool,
                                               AreaPlaneDabGeom &geom)
{
  if (cov.w <= 0 || cov.h <= 0 || cov.pixels.is_empty()) {
    return false;
  }

  const BrushPainter *painter = s->painter;
  const BrushPainterCache *cache = &tile->cache;
  const PaintModeSettings &paint_mode = s->scene->toolsettings->paint_mode;
  const eMaterialPaintChannel channel = painter->material_channel;
  /* A mask painter only borrows the Alpha channel's source; it never writes the Alpha channel. */
  const bool is_alpha_dest = channel == PAINT_MATERIAL_CHANNEL_ALPHA &&
                             !painter->material_mask_source;
  const bool is_normal = channel == PAINT_MATERIAL_CHANNEL_NORMAL;
  /* A Mask painter takes its own branch below, so only channel colors reach the batch decode. */
  const bool is_color = paint_2d_channel_writes_rgb(channel);
  const bool apply_color_jitter = channel == PAINT_MATERIAL_CHANNEL_BASE_COLOR &&
                                  paint_2d_color_jitter_active(painter);
  const bool has_selection_mask = BKE_image_paint_selection_is_active(s->image);
  const int tile_number = tile->iuser.tile;
  /* Resolved once; the per-pixel API re-resolves the masks on every call. */
  ImagePaintSelectionTileSampler selection_sampler;
  if (has_selection_mask) {
    selection_sampler = BKE_image_paint_selection_tile_sampler_get(s->image, tile_number);
  }
  /* Coverage is shared between material channels, but selection masks belong to an Image. Keep
   * the filter here, where the destination image and its tile are known, rather than baking it
   * into #AreaPlaneTriCoverage for the first channel. */
  const auto pixel_strength = [&](const AreaPlaneCoveragePixel &pixel) {
    /* Erasing the Alpha target still follows the brush texture, which lives in the pixel alpha. */
    const ushort strength = paint_2d_area_plane_pixel_strength(
        pixel, is_alpha_dest && !painter->material_erase);
    if (!has_selection_mask) {
      return strength;
    }
    const int x = cov.x0 + int(pixel.lx);
    const int y = cov.y0 + int(pixel.ly);
    /* Combines the user-authored mask with the derived face-selection masks. */
    return ushort(float(strength) * selection_sampler.sample(x, y));
  };

  ImBuf *raster_buf = paint_2d_area_plane_ensure_scratch(
      geom, tile->cache.is_float, cov.w, cov.h);
  if (raster_buf == nullptr) {
    return false;
  }
  ushort *triangle_mask = geom.scratch_mask.data();
  uchar *byte_data = raster_buf->byte_data_for_write();
  float *float_data = raster_buf->float_data_for_write();
  const int stride = raster_buf->x;

  const bool usable = paint_2d_channel_source_usable_2d(painter, channel);
#ifdef DEBUG_PAINT_DAB_TIMING
  if (usable && paint_dab_timer_first_report(painter, 200 + int(channel))) {
    const ed::sculpt_paint::material::ChannelSourceSet::ChannelSource &logged_source =
        painter->channel_sources->source(channel);
    printf(
        "[pbr-dab-timing] 2d source: channel=%d kind=%d map_mode=%d image_direct_sample=%d "
        "%dx%d %s linear_conversion=%d\n",
        int(channel),
        int(logged_source.kind),
        int(logged_source.effective_mtex.brush_map_mode),
        int(logged_source.image_direct_sample),
        logged_source.ibuf != nullptr ? logged_source.ibuf->x : 0,
        logged_source.ibuf != nullptr ? logged_source.ibuf->y : 0,
        (logged_source.ibuf != nullptr && logged_source.ibuf->float_data()) ? "float" : "byte",
        int(logged_source.do_linear_conversion));
    fflush(stdout);
  }
#endif
  std::optional<PaintDabTimer> fill_timer;
  fill_timer.emplace(PAINT_DAB_TIMER_2D_AP_FILL, cov.pixels.size());
  /* A constant source has no placement: its colour is the same at every texel. A Mask painter is
   * excluded: its constant is a coverage, not a colour, so it takes the Mask branch below and the
   * brush colour is what gets written. */
  const bool is_constant_source = usable && !painter->material_mask_source &&
                                  painter->channel_sources->source(channel).kind ==
                                      ed::sculpt_paint::material::ChannelSourceKind::Constant;
  if (!usable || is_constant_source) {
    float3 rgb;
    if (is_constant_source) {
      /* Shaded once for the whole triangle with the steps the per-texel path below takes, instead of
       * once per texel: the canvas encode alone is a transfer function per texel. */
      paint_2d_area_sample_channel_color(painter,
                                         cache,
                                         channel,
                                         float4x4::identity(),
                                         float3(0.0f),
                                         float2(0.0f),
                                         0,
                                         pool,
                                         paint_mode,
                                         true,
                                         !apply_color_jitter,
                                         true,
                                         rgb);
      if (apply_color_jitter) {
        rgb = BKE_paint_stroke_color_jitter_apply_color(painter->dab_color_jitter, rgb);
        paint_2d_area_encode_canvas_rgb(cache, false, rgb);
      }
    }
    else {
      rgb = float3(painter->material_channel_color[0],
                   painter->material_channel_color[1],
                   painter->material_channel_color[2]);
      if (apply_color_jitter) {
        rgb = BKE_paint_stroke_color_jitter_apply_color(painter->dab_color_jitter, rgb);
      }
      paint_2d_area_encode_canvas_rgb(cache, is_normal, rgb);
    }
    threading::parallel_for(cov.pixels.index_range(), 4096, [&](const IndexRange range) {
      for (const int64_t i : range) {
        const AreaPlaneCoveragePixel &pixel = cov.pixels[i];
        const ushort strength = pixel_strength(pixel);
        if (strength == 0) {
          continue;
        }
        const int idx = int(pixel.ly) * stride + int(pixel.lx);
        paint_2d_area_plane_write_rgb(float_data, byte_data, idx, rgb);
        triangle_mask[idx] = strength;
      }
    });
  }
  else if (painter->material_mask_source) {
    /* The source texture is the coverage of a Mask dab; the written value stays the brush's. */
    float3 rgb(painter->material_channel_color[0],
               painter->material_channel_color[1],
               painter->material_channel_color[2]);
    paint_2d_area_encode_canvas_rgb(cache, false, rgb);
    threading::parallel_for(cov.pixels.index_range(), 1024, [&](const IndexRange range) {
      const int thread = BLI_task_parallel_thread_id(nullptr);
      for (const int64_t i : range) {
        const AreaPlaneCoveragePixel &pixel = cov.pixels[i];
        const ushort strength = pixel_strength(pixel);
        if (strength == 0) {
          continue;
        }
        float3 sampled;
        paint_2d_area_sample_channel_color(painter,
                                           cache,
                                           channel,
                                           channel_local_mat,
                                           pixel.sample_position,
                                           pixel.uv,
                                           thread,
                                           pool,
                                           paint_mode,
                                           true,
                                           false,
                                           true,
                                           sampled);
        const int idx = int(pixel.ly) * stride + int(pixel.lx);
        paint_2d_area_plane_write_rgb(float_data, byte_data, idx, rgb);
        /* #paint_2d_area_sample_channel_color already applied the one clamp and invert. */
        triangle_mask[idx] = ushort(float(strength) * sampled.x);
      }
    });
  }
  else {
    const ed::sculpt_paint::material::ChannelSourceSet::ChannelSource &source =
        painter->channel_sources->source(channel);
    const bke::PaintRuntime *paint_runtime = painter->paint->runtime;
    const bool batch_decode = is_color && !is_normal && source.do_linear_conversion &&
                              (paint_runtime == nullptr || !paint_runtime->do_linear_conversion);
    const bool skip_colorspace = batch_decode &&
                                 paint_2d_area_source_matches_canvas_encoding(source, cache);
    if (batch_decode && (!skip_colorspace || apply_color_jitter)) {
      Array<float3> raw(cov.pixels.size());
      Array<ushort> strengths(cov.pixels.size());
      threading::parallel_for(cov.pixels.index_range(), 1024, [&](const IndexRange range) {
        const int thread = BLI_task_parallel_thread_id(nullptr);
        for (const int64_t i : range) {
          const AreaPlaneCoveragePixel &pixel = cov.pixels[i];
          strengths[i] = pixel_strength(pixel);
          if (strengths[i] == 0) {
            raw[i] = float3(0.0f);
            continue;
          }
          paint_2d_area_sample_channel_color(painter,
                                             cache,
                                             channel,
                                              channel_local_mat,
                                              pixel.sample_position,
                                              pixel.uv,
                                              thread,
                                             pool,
                                             paint_mode,
                                             false,
                                             false,
                                             false,
                                             raw[i]);
        }
      });
      ed::sculpt_paint::material::ChannelSourceSampler::decode_linear_batch(raw, source.colorspace);
      /* The per-texel sampler skipped the correction because the decode was deferred; apply it
       * now, on the same scene-linear state the single-sample path corrects. */
      if (painter->brush != nullptr && painter->brush->material_paint != nullptr) {
        ed::sculpt_paint::material::ChannelSourceSampler::apply_correction_batch(raw, source);
      }
      threading::parallel_for(cov.pixels.index_range(), 4096, [&](const IndexRange range) {
        for (const int64_t i : range) {
          if (strengths[i] == 0) {
            continue;
          }
          float3 rgb = raw[i];
          if (source.flip_green_channel) {
            rgb.y = 1.0f - rgb.y;
          }
          if (apply_color_jitter) {
            rgb = BKE_paint_stroke_color_jitter_apply_color(painter->dab_color_jitter, rgb);
          }
          paint_2d_area_encode_canvas_rgb(cache, false, rgb);
          const int idx = int(cov.pixels[i].ly) * stride + int(cov.pixels[i].lx);
          paint_2d_area_plane_write_rgb(float_data, byte_data, idx, rgb);
          triangle_mask[idx] = strengths[i];
        }
      });
    }
    else {
      threading::parallel_for(cov.pixels.index_range(), 1024, [&](const IndexRange range) {
        const int thread = BLI_task_parallel_thread_id(nullptr);
        for (const int64_t i : range) {
          const AreaPlaneCoveragePixel &pixel = cov.pixels[i];
          const ushort strength = pixel_strength(pixel);
          if (strength == 0) {
            continue;
          }
          float3 rgb;
          paint_2d_area_sample_channel_color(painter,
                                             cache,
                                             channel,
                                              channel_local_mat,
                                              pixel.sample_position,
                                              pixel.uv,
                                              thread,
                                             pool,
                                              paint_mode,
                                              !skip_colorspace || apply_color_jitter,
                                              !skip_colorspace && !apply_color_jitter,
                                              true,
                                              rgb);
          if (apply_color_jitter) {
            rgb = BKE_paint_stroke_color_jitter_apply_color(painter->dab_color_jitter, rgb);
            paint_2d_area_encode_canvas_rgb(cache, false, rgb);
          }
          const int idx = int(pixel.ly) * stride + int(pixel.lx);
          paint_2d_area_plane_write_rgb(float_data, byte_data, idx, rgb);
          triangle_mask[idx] = strength;
        }
      });
    }
  }

  fill_timer.reset();
  const PaintDabTimer blend_timer(PAINT_DAB_TIMER_2D_AP_BLEND, int64_t(cov.w) * int64_t(cov.h));
  paint_2d_blend_area_buffer(
      s, tile, cov.x0, cov.y0, raster_buf, triangle_mask, s->blend, cov.w, cov.h);
  return true;
}

/**
 * UV of \a uv_in mirrored across the object symmetry planes of \a iteration_symm.
 *
 * Goes through 3D: the point is looked up on the surface, reflected in object space, then
 * landed back on the mesh with a nearest query. A reflected point sits exactly on the surface
 * only for a perfectly symmetric mesh, so a miss beyond the snap distance is normal and drops
 * that dab rather than painting somewhere wrong.
 *
 * Takes nothing from #ImagePaintState: the result is cached once and reused by every material
 * channel, which may paint into images of different sizes.
 *
 * \param iteration_symm: the axes of THIS iteration, not the full enabled set.
 */
static bool paint_2d_symmetry_uv(const ed::sculpt_paint::AreaPlaneMesh &mesh,
                                 const float2 &uv_in,
                                 const ePaintSymmetryFlags iteration_symm,
                                 ed::sculpt_paint::AreaPlaneHit &r_hit,
                                 float2 &r_uv,
                                 ed::sculpt_paint::AreaPlaneHit *r_source_hit = nullptr)
{
  ed::sculpt_paint::AreaPlaneHit source_hit;
  if (!mesh.hit_at_uv(uv_in, source_hit)) {
    return false;
  }
  if (r_source_hit != nullptr) {
    *r_source_hit = source_hit;
  }
  const float snap = AREA_PLANE_SYMMETRY_SNAP_FACTOR * mesh.edge_length_median();
  if (snap <= 0.0f) {
    return false;
  }
  const float3 mirrored = ed::sculpt_paint::symmetry_flip(source_hit.position, iteration_symm);
  return mesh.closest_hit(mirrored, snap, r_hit, r_uv);
}

/**
 * Fill \a dab for symmetry iteration \a index, once per stroke event.
 *
 * \param uv_new: the original dab center in UV.
 * \param uv_old: the original stroke origin in UV (the View Plane path interpolates to it).
 */
static void paint_2d_symmetry_dab_ensure(const ed::sculpt_paint::AreaPlaneMesh &mesh,
                                         const int index,
                                         const float2 &uv_new,
                                         const float2 &uv_old,
                                         SymmetryDab &dab,
                                         const bool need_uv_jacobian = false)
{
  if (dab.computed) {
    return;
  }
  dab.computed = true;

  /* The axes to flip are this iteration's own bits. Passing the full enabled set would mirror
   * every iteration identically and collapse a three-dab fan into one dab drawn three times. */
  const ePaintSymmetryFlags iteration_symm = ePaintSymmetryFlags(index);

  ed::sculpt_paint::AreaPlaneHit source_hit;
  if (!paint_2d_symmetry_uv(mesh, uv_new, iteration_symm, dab.hit, dab.new_uv, &source_hit)) {
    return;
  }
  dab.valid = true;
  dab.flipped = (count_bits_i(uint32_t(index) & 7u) & 1) != 0;

  /* UV Jacobian of the mirror, from the two hit triangles' own parametrizations: a motion of the
   * original dab's UV rides the source triangle's Jacobian into 3D, is reflected, and lands back
   * in UV through the mirrored triangle's. A mirrored unwrap makes it a reflection -- the matrix
   * the Clone Stamp composes into its sampling map so the mirrored stamp mirrors the detail too.
   * Only that caller asks for it; every other dab kind is orientation-blind, and this is two
   * Jacobians plus a 2x2 solve per dab per pass. */
  if (need_uv_jacobian) {
    float3 main_du, main_dv, mirror_du, mirror_dv;
    if (ed::sculpt_paint::area_plane_triangle_uv_jacobian(
            mesh.triangle(source_hit.tri_index), main_du, main_dv) &&
        ed::sculpt_paint::area_plane_triangle_uv_jacobian(
            mesh.triangle(dab.hit.tri_index), mirror_du, mirror_dv) &&
        ed::sculpt_paint::symmetry_uv_jacobian(
            main_du, main_dv, mirror_du, mirror_dv, iteration_symm, dab.symm_jacobian))
    {
      dab.has_symm_jacobian = true;
    }
  }

  ed::sculpt_paint::AreaPlaneHit old_hit;
  float2 old_uv;
  if (paint_2d_symmetry_uv(mesh, uv_old, iteration_symm, old_hit, old_uv)) {
    /* A mirrored stroke that crossed a UV seam lands its two ends on different islands; drawing
     * the segment between them would streak a band across empty UV space. Comparing against the
     * original segment's UV length is cheap, unlike walking the UV net per dab. */
    const float original_len = math::distance(uv_new, uv_old);
    const float mirrored_len = math::distance(dab.new_uv, old_uv);
    const bool island_jump = mirrored_len >
                             AREA_PLANE_SYMMETRY_ISLAND_JUMP_FACTOR * original_len;
    if (!island_jump) {
      dab.old_uv = old_uv;
      dab.has_old_uv = true;
    }
  }
}

/**
 * Shared tail of dab preparation: everything after the dab center is known.
 *
 * \param flipped: this is a mirrored dab, so its tangent frame is the reflected one.
 */
static bool paint_2d_area_plane_prepare_from_hit(ImagePaintState *s,
                                                 const ed::sculpt_paint::AreaPlaneMesh &mesh,
                                                 const ed::sculpt_paint::AreaPlaneHit &hit,
                                                 const float base_size,
                                                 const bool flipped,
                                                 AreaPlaneDabGeom &r_geom)
{
  r_geom = AreaPlaneDabGeom{};
  BrushPainter *painter = s->painter;

  r_geom.hit = hit;
  r_geom.flipped = flipped;
  if (s->tiles[0].size[0] <= 0) {
    return false;
  }

  const float radius_uv = base_size / float(s->tiles[0].size[0]);
  r_geom.radius_object = mesh.radius_object(r_geom.hit, radius_uv);
  if (r_geom.radius_object <= 1e-12f) {
    return false;
  }

  r_geom.dab_tri = mesh.triangle(r_geom.hit.tri_index);

  const bool use_rect_clip = painter->brush->texture_clip_shape == BRUSH_TEXTURE_CLIP_RECTANGLE;
  r_geom.footprint_radius_object = use_rect_clip ? r_geom.radius_object * float(M_SQRT2) :
                                                   r_geom.radius_object;
  if (use_rect_clip) {
    /* The rectangle bounds are only rotation invariant for a disc, so measure them in the same
     * UV-aligned, canvas-locked and mirror-aware frame the texture is sampled in, otherwise the
     * stamp keeps the unrotated outline while the texture and the cursor turn. */
    const float canvas_rotation = (s->v2d != nullptr) ? s->v2d->rotation : 0.0f;
    r_geom.object_to_brush = ed::sculpt_paint::area_plane_object_to_local(
        ed::sculpt_paint::area_plane_frame_from_triangle(
            r_geom.dab_tri,
            r_geom.hit.position,
            r_geom.radius_object,
            paint_2d_area_footprint_rotation(painter) + canvas_rotation,
            flipped));
  }
  else {
    r_geom.object_to_brush = ed::sculpt_paint::area_plane_local_mat(
        r_geom.hit.position, r_geom.hit.normal, r_geom.radius_object, 0.0f);
  }

  /* The coverage query is a unit sphere, so give it the disc enclosing the rectangle corners. */
  r_geom.accepted = mesh.triangles_in_sphere(
      use_rect_clip ? ed::sculpt_paint::area_plane_local_mat(r_geom.hit.position,
                                                             r_geom.hit.normal,
                                                             r_geom.footprint_radius_object,
                                                             0.0f) :
                      r_geom.object_to_brush);
  if (r_geom.accepted.is_empty()) {
    return false;
  }

  r_geom.unfold_mats = ed::sculpt_paint::area_plane_unfold_matrices(
      mesh.triangles(), r_geom.hit.tri_index, r_geom.accepted);
  r_geom.dab_normal = ed::sculpt_paint::area_plane_triangle_face_normal(r_geom.dab_tri);
  if (math::length_squared(r_geom.dab_normal) < 1e-12f) {
    r_geom.dab_normal = r_geom.hit.normal;
  }
  r_geom.valid = true;
  return true;
}

/** Original (iteration 0) dab: UV center → surface hit → shared tail. */
static bool paint_2d_area_plane_prepare(ImagePaintState *s,
                                        const ed::sculpt_paint::AreaPlaneMesh &mesh,
                                        const float uv_center[2],
                                        const float base_size,
                                        AreaPlaneDabGeom &r_geom)
{
  ed::sculpt_paint::AreaPlaneHit hit;
  if (!mesh.hit_at_uv(float2(uv_center[0], uv_center[1]), hit)) {
    r_geom = AreaPlaneDabGeom{};
    return false;
  }
  return paint_2d_area_plane_prepare_from_hit(s, mesh, hit, base_size, false, r_geom);
}

#ifdef DEBUG_PAINT_DAB_TIMING
/** Describe the canvas of a tile once per stroke, next to the `source:` lines of the 3D path. */
static void paint_2d_log_canvas(const ImagePaintTile *tile,
                                const bool is_float,
                                const bool is_data,
                                const bool is_srgb)
{
  if (!paint_dab_timer_first_report(tile, 100)) {
    return;
  }
  printf("[pbr-dab-timing] 2d canvas: %dx%d %s data=%d srgb=%d\n",
         tile->canvas->x,
         tile->canvas->y,
         is_float ? "float" : "byte",
         int(is_data),
         int(is_srgb));
  fflush(stdout);
}
#else
static void paint_2d_log_canvas(const ImagePaintTile * /*tile*/,
                                const bool /*is_float*/,
                                const bool /*is_data*/,
                                const bool /*is_srgb*/)
{
}
#endif

static void paint_2d_area_plane_apply(ImagePaintState *s,
                                      AreaPlaneDabGeom &geom,
                                      const ed::sculpt_paint::AreaPlaneMesh &mesh)
{
  BrushPainter *painter = s->painter;
  /* Read from the View2D rather than #SpaceImage: it is the value the display actually rotates by,
   * already gated to the modes that support a canvas rotation. */
  const float canvas_rotation = (s->v2d != nullptr) ? s->v2d->rotation : 0.0f;
  const ed::sculpt_paint::AreaPlaneFrame channel_frame = paint_2d_area_channel_frame(
      painter,
      painter->material_channel,
      geom.dab_tri,
      geom.hit.position,
      geom.radius_object,
      geom.flipped,
      canvas_rotation);
  const float4x4 channel_local_mat = ed::sculpt_paint::area_plane_object_to_local(channel_frame);
  /* Erase has no sources, but a brush texture still has to scale its strength. */
  const bool capture_erase_strength = painter->material_erase &&
                                      painter->brush->mtex.tex != nullptr;
  const float4x4 erase_local_mat =
      capture_erase_strength ?
          ed::sculpt_paint::area_plane_object_to_local(
              paint_2d_area_channel_frame(painter,
                                          PAINT_MATERIAL_CHANNEL_ALPHA,
                                          geom.dab_tri,
                                          geom.hit.position,
                                          geom.radius_object,
                                          geom.flipped,
                                          canvas_rotation)) :
          geom.object_to_brush;

  /* An erase stroke has no channel sources, so fall back to the stroke pool; without one every
   * brush-texture sample acquires and releases the ImBuf. The Area Plane path never runs the
   * brush image refresh that normally creates that pool, so create it here; the stroke end frees
   * it. */
  if (painter->pool == nullptr) {
    painter->pool = BKE_image_pool_new();
  }
  ImagePool *pool = (painter->channel_sources != nullptr &&
                     painter->channel_sources->pool() != nullptr) ?
                        painter->channel_sources->pool() :
                        painter->pool;


  for (int i = 0; i < s->num_tiles; i++) {
    if (!paint_2d_ensure_tile_canvas(s, i)) {
      continue;
    }
    ImagePaintTile *tile = &s->tiles[i];
    ImBuf *ibuf = tile->canvas;
    const bool is_data = ibuf->colorspace_is_data();
    const bool is_float = (ibuf->float_data() != nullptr);
    const ColorSpace *byte_colorspace = (is_float || is_data) ? nullptr :
                                                                ibuf->byte_buffer.colorspace;
    const bool is_srgb = (is_float || is_data) ?
                             false :
                             IMB_colormanagement_space_is_srgb(byte_colorspace);
    paint_2d_log_canvas(tile, is_float, is_data, is_srgb);
    brush_painter_2d_require_imbuf(painter->brush,
                                   tile,
                                   is_float,
                                   is_data,
                                   is_srgb,
                                   byte_colorspace,
                                   painter->cache_invert);

    const AreaPlaneTileCoverage *shared_cov = paint_2d_area_plane_find_tile_coverage(geom, tile);
    AreaPlaneTileCoverage local_cov;
    const AreaPlaneTileCoverage *tile_cov = shared_cov;
    if (tile_cov == nullptr) {
      local_cov.size[0] = tile->size[0];
      local_cov.size[1] = tile->size[1];
      local_cov.uv_origin[0] = tile->uv_origin[0];
      local_cov.uv_origin[1] = tile->uv_origin[1];
      local_cov.tris.resize(geom.accepted.size());
      tile_cov = &local_cov;
    }

    for (int tri_i = 0; tri_i < geom.accepted.size(); tri_i++) {
      const AreaPlaneTriCoverage *tri_cov = &tile_cov->tris[tri_i];
      if (shared_cov == nullptr) {
        const PaintDabTimer coverage_timer(PAINT_DAB_TIMER_2D_AP_COVERAGE);
        paint_2d_area_plane_build_tri_coverage(tile,
                                               painter,
                                               mesh.triangle(geom.accepted[tri_i]),
                                               geom.object_to_brush,
                                               erase_local_mat,
                                               geom.unfold_mats[tri_i],
                                               geom.hit.position,
                                               geom.dab_normal,
                                               geom.footprint_radius_object,
                                               capture_erase_strength,
                                               pool,
                                               local_cov.tris[tri_i]);
        tri_cov = &local_cov.tris[tri_i];
      }
      paint_2d_area_plane_fill_and_blend(s, tile, *tri_cov, channel_local_mat, pool, geom);
    }

    if (shared_cov == nullptr) {
      geom.coverage_tiles.append(std::move(local_cov));
    }
  }
}

/**
 * Draw the Area Plane dab for one symmetry iteration.
 *
 * \param dab: the shared mirrored-center cache; nullptr-equivalent for iteration 0, which uses
 * \a uv_center directly.
 * \param shared_geom: per-state geometry cache for this iteration, reused by later channels.
 */
static void paint_2d_area_plane_stroke(ImagePaintState *s,
                                       const float uv_center[2],
                                       const float base_size,
                                       const SymmetryDab *dab,
                                       const float3 &origin_position,
                                       const float2 &origin_uv,
                                       AreaPlaneDabGeom *shared_geom)
{
  BrushPainter *painter = s->painter;
  const ed::sculpt_paint::AreaPlaneMesh &mesh = *painter->area_plane_mesh;

  if (shared_geom != nullptr && shared_geom->valid) {
    paint_2d_area_plane_apply(s, *shared_geom, mesh);
    return;
  }

  AreaPlaneDabGeom local;
  bool prepared = false;
  std::optional<PaintDabTimer> prepare_timer;
  prepare_timer.emplace(PAINT_DAB_TIMER_2D_AP_PREPARE);
  if (dab == nullptr) {
    prepared = paint_2d_area_plane_prepare(s, mesh, uv_center, base_size, local);
  }
  else if (dab->valid) {
    prepared = paint_2d_area_plane_prepare_from_hit(
        s, mesh, dab->hit, base_size, dab->flipped, local);
  }
  prepare_timer.reset();
  if (!prepared) {
    return;
  }

  if (dab != nullptr) {
    /* On the symmetry plane the mirror lands on the original in 3D. */
    const float dist_3d = math::distance(local.hit.position, origin_position);
    if (dist_3d < AREA_PLANE_SYMMETRY_MERGE_FACTOR * local.radius_object) {
      return;
    }
    /* Overlapping UV islands (a mirror modifier sharing one unwrap) put two different surface
     * points on the same texels; 3D distance cannot see that. */
    const float radius_uv = ed::sculpt_paint::area_plane_triangle_radius_uv(
        local.dab_tri, local.radius_object);
    const float dist_uv = math::distance(dab->new_uv, origin_uv);
    if (radius_uv > 0.0f && dist_uv < AREA_PLANE_SYMMETRY_MERGE_FACTOR * radius_uv) {
      return;
    }
  }

  if (shared_geom != nullptr) {
    *shared_geom = std::move(local);
    paint_2d_area_plane_apply(s, *shared_geom, mesh);
  }
  else {
    paint_2d_area_plane_apply(s, local, mesh);
  }
}

/**
 * Multi-object (shared material) stroke: mirrored dabs placed through the OTHER participating
 * objects' Area Plane meshes (#BrushPainter.secondary_area_plane_meshes).
 *
 * The stroke's channel images are shared by every object with the same material, so the
 * un-mirrored dab's pixels are written exactly once by the primary pass above; what a secondary
 * mesh adds is the mirrored placement: each symmetry iteration lands the mirror on that object's
 * own surface at its own island's UV, which is generally a different pixel location than the
 * primary's mirror. A secondary mesh whose island is not under the cursor yields no hit in
 * #paint_2d_symmetry_dab_ensure and simply contributes nothing.
 *
 * Duplicate suppression is UV-only and crosses meshes: the primary pass's 3D merge test compares
 * positions in one object space, which does not translate between meshes. \a primary_placed_uvs
 * carries the UV centers the primary pass already painted this event (original dab + valid
 * mirrors); a secondary mirror landing on any of them, or on a mirror a previous secondary mesh
 * placed, would blend the same texels twice.
 *
 * View Plane and Clone Stamp strokes stay single-object: their mirrored placement is interleaved
 * with the primary mesh's segment interpolation / stamp mapping, and extending them needs the
 * same per-object treatment inside those paths.
 */
static void paint_2d_secondary_mesh_symmetry_dabs(ImagePaintState *s,
                                                  const float2 &uv_new,
                                                  const float2 &uv_old,
                                                  const float base_size,
                                                  const blender::Span<float2> primary_placed_uvs)
{
  BrushPainter *painter = s->painter;
  const char symm = char(s->symmetry & PAINT_SYMM_AXIS_ALL);
  if (symm == 0 || painter->secondary_area_plane_meshes.is_empty()) {
    return;
  }

  Vector<float2> placed_uvs(primary_placed_uvs);

  for (const std::shared_ptr<ed::sculpt_paint::AreaPlaneMesh> &mesh :
       painter->secondary_area_plane_meshes)
  {
    for (int i = 1; i <= int(symm); i++) {
      if (!ed::sculpt_paint::is_symmetry_iteration_valid(char(i), symm)) {
        continue;
      }
      SymmetryDab dab;
      paint_2d_symmetry_dab_ensure(*mesh, i, uv_new, uv_old, dab);
      if (!dab.valid) {
        continue;
      }
      AreaPlaneDabGeom local;
      if (!paint_2d_area_plane_prepare_from_hit(s, *mesh, dab.hit, base_size, dab.flipped, local))
      {
        continue;
      }
      const float radius_uv = ed::sculpt_paint::area_plane_triangle_radius_uv(
          local.dab_tri, local.radius_object);
      if (radius_uv > 0.0f) {
        bool duplicate = false;
        for (const float2 &placed : placed_uvs) {
          if (math::distance(dab.new_uv, placed) <
              AREA_PLANE_SYMMETRY_MERGE_FACTOR * radius_uv)
          {
            duplicate = true;
            break;
          }
        }
        if (duplicate) {
          continue;
        }
        placed_uvs.append(dab.new_uv);
      }
      paint_2d_area_plane_apply(s, local, *mesh);
    }
  }
}

static void paint_2d_stroke_single(ImagePaintState *s,
                                   const float prev_mval[2],
                                   const float mval[2],
                                   const bool eraser,
                                   float pressure,
                                   float distance,
                                   float base_size,
                                   MutableSpan<SymmetryDab> dabs,
                                   MutableSpan<AreaPlaneDabGeom> geoms,
                                   const ImagePaintState *shared_state,
                                   const ed::sculpt_paint::ImagePaintRollDab *roll_dab)
{
  float new_uv[2], old_uv[2];
  BrushPainter *painter = s->painter;
  const PaintDabTimer dab_total_timer(PAINT_DAB_TIMER_DAB_TOTAL);
  /* One dab per channel state; counted when the function leaves, by whichever path. */
  struct DabCounted {
    ~DabCounted()
    {
      paint_dab_timer_count_dab();
    }
  } dab_counted;

  /* Resolve the transform before selecting the View or Area Plane path. The latter paints
   * directly from its rasterizer and therefore does not pass through the brush ImBuf builder. */
  painter->dab_color_jitter = BKE_paint_stroke_color_jitter_factors_get(
      *painter->paint,
      *painter->brush,
      eraser || painter->cache_invert,
      painter->initial_hsv_jitter,
      distance,
      pressure);

  s->blend = s->brush->blend;
  if (eraser) {
    s->blend = IMB_BLEND_ERASE_ALPHA;
  }
  else if (painter->material_channel_blend >= 0) {
    /* Material channels carry their own mode, including the Normal and erase special cases. */
    s->blend = painter->material_channel_blend;
  }

  ui::view2d_region_to_view(s->v2d, mval[0], mval[1], &new_uv[0], &new_uv[1]);
  ui::view2d_region_to_view(s->v2d, prev_mval[0], prev_mval[1], &old_uv[0], &old_uv[1]);

  if (!eraser && paint_2d_use_area_plane(painter)) {
    const ed::sculpt_paint::AreaPlaneMesh &mesh = *painter->area_plane_mesh;
    const char symm = char(s->symmetry & PAINT_SYMM_AXIS_ALL);
    const float2 uv_new(new_uv[0], new_uv[1]);
    const float2 uv_old(old_uv[0], old_uv[1]);

    /* Iteration 0 is the original dab; its center anchors the duplicate-suppression tests. */
    paint_2d_area_plane_stroke(
        s, new_uv, base_size, nullptr, float3(0.0f), uv_new, &geoms[0]);
    const float3 origin_position = geoms[0].valid ? geoms[0].hit.position : float3(0.0f);

    if (symm != 0 && geoms[0].valid) {
      /* Upper bound is `symm`, not the slot count: #is_symmetry_iteration_valid only tests that
       * `i` shares a bit with `symm`, so iterating past it would accept supersets — with X alone
       * it would also run XY, XZ and XYZ and mirror the dab three extra times. Every other
       * symmetry loop in the codebase bounds the same way. */
      for (int i = 1; i <= int(symm); i++) {
        if (!ed::sculpt_paint::is_symmetry_iteration_valid(char(i), symm)) {
          continue;
        }
        paint_2d_symmetry_dab_ensure(mesh, i, uv_new, uv_old, dabs[i]);
        if (!dabs[i].valid) {
          continue;
        }
        paint_2d_area_plane_stroke(
            s, new_uv, base_size, &dabs[i], origin_position, uv_new, &geoms[i]);
      }
      /* Multi-object (shared material): mirrored dabs on the other participating objects'
       * surfaces, through their own Area Plane meshes. */
      if (!painter->secondary_area_plane_meshes.is_empty()) {
        Vector<float2> primary_placed;
        primary_placed.append(uv_new);
        for (const int i : IndexRange(1, int(symm))) {
          if (dabs[i].valid) {
            primary_placed.append(dabs[i].new_uv);
          }
        }
        paint_2d_secondary_mesh_symmetry_dabs(s, uv_new, uv_old, base_size, primary_placed);
      }
    }

    /* Canvas-space symmetry copies (2D Canvas mode): mapped in UV, then placed on the surface
     * point under the mapped UV like a mesh-symmetry dab. Computed per state since the copy
     * count is unbounded by #AREA_PLANE_SYMMETRY_SLOTS; one UV lookup per copy is cheap. */
    if (geoms[0].valid) {
      if (const std::optional<ed::image_paint_symmetry::CanvasSymmetry> canvas_symmetry =
              ed::image_paint_symmetry::from_settings(*s->scene->toolsettings,
                                                      IMAGE_PAINT_SYMMETRY_LINE_AFFECT_BRUSH))
      {
        const float size_scale = canvas_symmetry->dab_scale_at(uv_new);
        for (const int copy : IndexRange(canvas_symmetry->copies_num())) {
          SymmetryDab dab;
          dab.computed = true;
          dab.new_uv = canvas_symmetry->apply(copy, uv_new);
          if (!mesh.hit_at_uv(dab.new_uv, dab.hit)) {
            continue;
          }
          dab.valid = true;
          dab.flipped = canvas_symmetry->is_reflection();
          paint_2d_area_plane_stroke(
              s, new_uv, base_size * size_scale, &dab, origin_position, uv_new, nullptr);
        }
      }
    }
    painter->firsttouch = false;
    return;
  }


  float start_uv[2];
  ui::view2d_region_to_view(s->v2d, 0.0f, 0.0f, &start_uv[0], &start_uv[1]);

  const char symm = char(s->symmetry & PAINT_SYMM_AXIS_ALL);
  const bool use_symmetry = symm != 0 && paint_2d_use_area_plane_mesh(painter);
  const bool firsttouch_entry = painter->firsttouch;

  /* Canvas-space symmetry (line, circle inversion or parallel copies): extra passes mapping the
   * stroke in UV, independent of the mesh symmetry iterations. Gated by its own "affect brush"
   * toggle. */
  const std::optional<ed::image_paint_symmetry::CanvasSymmetry> canvas_symmetry =
      ed::image_paint_symmetry::from_settings(*s->scene->toolsettings,
                                              IMAGE_PAINT_SYMMETRY_LINE_AFFECT_BRUSH);
  /* Mesh passes only run while the mesh symmetry is usable; the canvas copies run on their own. */
  const int mesh_pass_count = (symm != 0 && use_symmetry) ? int(symm) + 1 : 1;
  const int pass_count = mesh_pass_count +
                         (canvas_symmetry ? canvas_symmetry->copies_num() : 0);

  /* Upper bound is `symm`, not the slot count: #is_symmetry_iteration_valid only tests that the
   * iteration shares a bit with `symm`, so iterating past it would accept supersets — with X
   * alone it would also run XY, XZ and XYZ. Every other symmetry loop in the codebase bounds the
   * same way. */
  for (int iter = 0; iter < pass_count; iter++) {
    const bool is_canvas_mirror = (iter >= mesh_pass_count);
    /* The circle inversion scales the dab with its local magnification `r^2 / d^2`, clamped so
     * a stroke near the center does not flood the canvas. */
    float iter_size_scale = 1.0f;

    float iter_new_uv[2];
    float iter_old_uv[2];
    float iter_mval[2] = {mval[0], mval[1]};
    if (is_canvas_mirror) {
      const int copy = iter - mesh_pass_count;
      const float2 mirrored_new = canvas_symmetry->apply(copy, float2(new_uv[0], new_uv[1]));
      const float2 mirrored_old = canvas_symmetry->apply(copy, float2(old_uv[0], old_uv[1]));
      iter_size_scale = canvas_symmetry->dab_scale_at(float2(new_uv[0], new_uv[1]));
      iter_new_uv[0] = mirrored_new.x;
      iter_new_uv[1] = mirrored_new.y;
      iter_old_uv[0] = mirrored_old.x;
      iter_old_uv[1] = mirrored_old.y;
      /* View mapping caches its source by cursor position, so every mirrored dab would sample
       * the same patch of texture if the region coordinates were not moved with it. */
      ui::view2d_view_to_region_fl(
          s->v2d, iter_new_uv[0], iter_new_uv[1], &iter_mval[0], &iter_mval[1]);
    }
    else if (iter == 0) {
      copy_v2_v2(iter_new_uv, new_uv);
      copy_v2_v2(iter_old_uv, old_uv);
    }
    else {
      const ed::sculpt_paint::AreaPlaneMesh &mesh = *painter->area_plane_mesh;
      paint_2d_symmetry_dab_ensure(mesh,
                                   iter,
                                   float2(new_uv[0], new_uv[1]),
                                   float2(old_uv[0], old_uv[1]),
                                   dabs[iter]);
      if (!dabs[iter].valid) {
        continue;
      }
      iter_new_uv[0] = dabs[iter].new_uv.x;
      iter_new_uv[1] = dabs[iter].new_uv.y;
      /* Without a mirrored origin this is a single dab, not a segment: interpolating from the
       * unmirrored origin would drag a stroke across the whole texture. */
      if (dabs[iter].has_old_uv) {
        iter_old_uv[0] = dabs[iter].old_uv.x;
        iter_old_uv[1] = dabs[iter].old_uv.y;
      }
      else {
        copy_v2_v2(iter_old_uv, iter_new_uv);
      }
      /* View mapping caches its source by cursor position, so every mirrored dab would sample
       * the same patch of texture if the region coordinates were not moved with it. */
      ui::view2d_view_to_region_fl(
          s->v2d, iter_new_uv[0], iter_new_uv[1], &iter_mval[0], &iter_mval[1]);
    }

    /* Each iteration starts a stroke of its own as far as first-touch bookkeeping goes. */
    painter->firsttouch = firsttouch_entry;

    float last_uv[2];
    if (painter->firsttouch) {
      /* paint exactly once on first touch */
      copy_v2_v2(last_uv, iter_new_uv);
    }
    else {
      copy_v2_v2(last_uv, iter_old_uv);
    }

    const float uv_brush_size[2] = {
        (s->symmetry & PAINT_TILE_X) ? FLT_MAX : base_size * iter_size_scale / s->tiles[0].size[0],
        (s->symmetry & PAINT_TILE_Y) ? FLT_MAX : base_size * iter_size_scale / s->tiles[0].size[1]};

    for (int i = 0; i < s->num_tiles; i++) {
      ImagePaintTile *tile = &s->tiles[i];

      /* First test: Project brush into UV space, clip against tile. */
      const int uv_size[2] = {1, 1};
      float local_new_uv[2], local_old_uv[2];
      sub_v2_v2v2(local_new_uv, iter_new_uv, tile->uv_origin);
      sub_v2_v2v2(local_old_uv, iter_old_uv, tile->uv_origin);
      if (!(is_inside_tile(uv_size, local_new_uv, uv_brush_size) ||
            is_inside_tile(uv_size, local_old_uv, uv_brush_size)))
      {
        continue;
      }

      /* Lazy tile loading to get size in pixels. */
      if (!paint_2d_ensure_tile_canvas(s, i)) {
        continue;
      }

      float size = base_size * iter_size_scale * tile->radius_fac;

      float new_coord[2], old_coord[2];
      paint_2d_uv_to_coord(tile, iter_new_uv, new_coord);
      paint_2d_uv_to_coord(tile, iter_old_uv, old_coord);
      if (iter > 0) {
        float origin_coord[2];
        paint_2d_uv_to_coord(tile, new_uv, origin_coord);
        /* Measured in this tile's texels: UV distance cannot tell whether two islands land on
         * the same pixels, and tiles may differ in resolution. */
        if (len_v2v2(new_coord, origin_coord) < AREA_PLANE_SYMMETRY_MERGE_FACTOR * size) {
          continue;
        }
      }
      if (painter->firsttouch) {
        paint_2d_uv_to_coord(tile, start_uv, tile->start_paintpos);
      }
      paint_2d_uv_to_coord(tile, last_uv, tile->last_paintpos);

      /* Second check in pixel coordinates. */
      const float pixel_brush_size[] = {(s->symmetry & PAINT_TILE_X) ? FLT_MAX : size,
                                        (s->symmetry & PAINT_TILE_Y) ? FLT_MAX : size};
      if (!(is_inside_tile(tile->size, new_coord, pixel_brush_size) ||
            is_inside_tile(tile->size, old_coord, pixel_brush_size)))
      {
        continue;
      }

      ImBuf *ibuf = tile->canvas;

      const bool is_data = ibuf->colorspace_is_data();
      const bool is_float = (ibuf->float_data() != nullptr);
      const ColorSpace *byte_colorspace = (is_float || is_data) ? nullptr :
                                                                  ibuf->byte_buffer.colorspace;
      const bool is_srgb = (is_float || is_data) ?
                               false :
                               IMB_colormanagement_space_is_srgb(byte_colorspace);

      /* OCIO_TODO: float buffers are now always linear, so always use color correction
       *            this should probably be changed when texture painting color space is supported
       */
      paint_2d_log_canvas(tile, is_float, is_data, is_srgb);
      brush_painter_2d_require_imbuf(painter->brush,
                                     tile,
                                     (ibuf->float_data() != nullptr),
                                     is_data,
                                     is_srgb,
                                     byte_colorspace,
                                     painter->cache_invert);

      {
        const int build_diameter = int(ceilf(size * 2.0f)) + 4;
        const PaintDabTimer build_timer(PAINT_DAB_TIMER_2D_BRUSH_BUILD,
                                        int64_t(build_diameter) * int64_t(build_diameter));
        brush_painter_2d_refresh_cache(s,
                                       painter,
                                       tile,
                                       new_coord,
                                       iter_mval,
                                       pressure,
                                       distance,
                                       size,
                                       shared_state,
                                       roll_dab);
      }

      {
        const PaintDabTimer blend_timer(PAINT_DAB_TIMER_2D_BRUSH_BLEND,
                                        tile->cache.ibuf != nullptr ?
                                            int64_t(tile->cache.ibuf->x) * tile->cache.ibuf->y :
                                            1);
        if (paint_2d_op(s, tile, old_coord, new_coord)) {
          tile->need_redraw = true;
        }
      }
    }
  }

  painter->firsttouch = false;
}

/**
 * Flag every tile of every state whose canvas image is a clone target, so the regular redraw
 * pass (#paint_2d_redraw) picks the stamp up: the clone dab publishes dirty regions itself and
 * never goes through #paint_2d_op, which is what normally sets #ImagePaintTile.need_redraw.
 */
static void paint_2d_clone_stamp_flag_redraw(ImagePaintState &s)
{
  const auto flag_state_tiles = [&](ImagePaintState &state) {
    if (!ed::sculpt_paint::clone::clone_2d_targets_contain_image(s.clone_runtime, state.image)) {
      return;
    }
    for (int i = 0; i < state.num_tiles; i++) {
      state.tiles[i].need_redraw = true;
    }
  };
  flag_state_tiles(s);
  for (int i = 0; i < s.material_extra_states_num; i++) {
    flag_state_tiles(*s.material_extra_states[i]);
  }
}

void paint_2d_stroke(void *ps,
                     const float prev_mval[2],
                     const float mval[2],
                     const bool eraser,
                     float pressure,
                     float distance,
                     float base_size,
                     const ed::sculpt_paint::ImagePaintRollDab *roll_dab)
{
  ImagePaintState *s = static_cast<ImagePaintState *>(ps);

  /* Clone Stamp: stamp through the PBR clone core and skip the tile pipeline entirely -- a
   * regular dab here would paint the brush color over the stamp. Undo is owned by the outer
   * image-paint stroke; eraser/invert has no clone semantic (same as the sculpt path). */
  if (s->clone_context.active) {
    if (!eraser) {
      float2 new_uv;
      ui::view2d_region_to_view(s->v2d, mval[0], mval[1], &new_uv[0], &new_uv[1]);
      /* The stroke system folds pressure and overlap into the brush alpha before this call, so
       * the alpha is the dab strength, same value the tile pipeline blends with. */
      const float strength = std::clamp(
          paint_2d_dab_strength_get(*s->paint, *s->brush), 0.0f, 1.0f);

      /* Symmetry mirrors the dab center through the mesh, the same bridge the regular brush
       * uses: the Area Plane mesh exists exactly when symmetry is on and an object with UVs is
       * active (see #paint_2d_new_stroke), so an Image canvas without a mesh simply paints the
       * main pass. Iteration 0 is the original dab; the stamp ignores the mirrored stroke
       * origin, it is a full disk per pass. */
      const char symm = char(s->symmetry & PAINT_SYMM_AXIS_ALL);
      const bool use_symmetry = symm != 0 && paint_2d_use_area_plane_mesh(s->painter);

      for (int iter = 0; iter <= int(symm); iter++) {
        if (iter > 0 && !use_symmetry) {
          break;
        }
        if (!ed::sculpt_paint::is_symmetry_iteration_valid(char(iter), symm)) {
          continue;
        }
        float2 dest_uv = new_uv;
        const float2x2 *symm_jacobian = nullptr;
        if (iter > 0) {
          SymmetryDab dab;
          paint_2d_symmetry_dab_ensure(
              *s->painter->area_plane_mesh, iter, new_uv, new_uv, dab, true);
          if (!dab.valid) {
            continue;
          }
          dest_uv = dab.new_uv;
          if (dab.has_symm_jacobian) {
            symm_jacobian = &dab.symm_jacobian;
          }
        }
        ed::sculpt_paint::clone::clone_2d_stroke_dab(s->clone_runtime,
                                                     s->clone_context,
                                                     *s->paint,
                                                     *s->brush,
                                                     dest_uv,
                                                     base_size,
                                                     strength,
                                                     iter == 0,
                                                     symm_jacobian);
      }

      /* Canvas-space symmetry copies: the mapping's Jacobian makes each stamp the mirror (or
       * translated) image of the main one, like the mesh symmetry passes above. */
      if (const std::optional<ed::image_paint_symmetry::CanvasSymmetry> canvas_symmetry =
              ed::image_paint_symmetry::from_settings(*s->scene->toolsettings,
                                                      IMAGE_PAINT_SYMMETRY_LINE_AFFECT_BRUSH))
      {
        /* The Jacobian also carries the circle inversion's magnification, so the radius stays.
         * Every copy shares it: the parallel copies are translations of each other. */
        const float2x2 jacobian = canvas_symmetry->jacobian(new_uv);
        for (const int copy : IndexRange(canvas_symmetry->copies_num())) {
          ed::sculpt_paint::clone::clone_2d_stroke_dab(s->clone_runtime,
                                                       s->clone_context,
                                                       *s->paint,
                                                       *s->brush,
                                                       canvas_symmetry->apply(copy, new_uv),
                                                       base_size,
                                                       strength,
                                                       false,
                                                       &jacobian);
        }
      }
      paint_2d_clone_stamp_flag_redraw(*s);
    }
    return;
  }

  /* Mirrored centers are mesh-only, so every material channel shares them; the geometry beside
   * them is sized by each state's own image and is not shared. */
  Array<SymmetryDab> dabs(AREA_PLANE_SYMMETRY_SLOTS);
  Array<AreaPlaneDabGeom> geoms(AREA_PLANE_SYMMETRY_SLOTS);
  paint_2d_stroke_single(
      s, prev_mval, mval, eraser, pressure, distance, base_size, dabs, geoms, nullptr, roll_dab);
  for (int i = 0; i < s->material_extra_states_num; i++) {
    paint_2d_stroke_single(s->material_extra_states[i],
                           prev_mval,
                           mval,
                           eraser,
                           pressure,
                           distance,
                           base_size,
                           dabs,
                           geoms,
                           s,
                           roll_dab);
  }
}

/**
 * Initialize a single 2D paint stroke state for \a image.
 * \param material_iuser: Optional ImageUser from Material target resolve (may be null).
 * \param material_channel_value: When >= 0 and \a material_channel_rgb is null,
 *   override brush RGB with (v,v,v).
 * \param material_channel_rgb: When non-null, override brush RGB with this color
 *   (Mode=`Material` Base Color or packed Normal). Takes precedence over \a material_channel_value.
 * \param material_channel_blend: The #IMB_BlendMode this material channel paints with, as resolved
 *   by #BKE_paint_material_channel_blend_mode, or -1 when this is not a material channel stroke and
 *   #Brush.blend applies.
 * \param material_erase: True for an Erase brush stroke without invert (see
 *   #BrushPainter.material_erase). The brush still behaves as a Draw brush for dab generation.
 * \param init_brush_tex: When true, begin brush texture nodetree exec (once per stroke root).
 * \return Stroke state or null on failure (caller owns success).
 */
static ImagePaintState *paint_2d_new_stroke_for_image(bContext *C,
                                                     wmOperator *op,
                                                     const BrushStrokeMode mode,
                                                     Image *image,
                                                     ImageUser *material_iuser,
                                                     const float material_channel_value,
                                                     const float *material_channel_rgb,
                                                     const short material_channel_blend,
                                                     const bool material_erase,
                                                     const bool init_brush_tex,
                                                     const bool use_pbr_clone_stamp)
{
  Scene *scene = CTX_data_scene(C);
  SpaceImage *sima = CTX_wm_space_image(C);
  ToolSettings *settings = scene->toolsettings;
  const Paint *paint = BKE_paint_get_active_from_context(C);
  Brush *brush = BKE_paint_brush(&settings->imapaint.paint);

  if (image == nullptr) {
    return nullptr;
  }

  /* Face selection masking: while enabled on any canvas object, this image's derived 2D selection
   * masks are rebuilt from the objects' face selections so Image Editor strokes match the 3D
   * viewport. No-op when the flag is off; a cache key keeps unchanged selections from rebuilding
   * anything. */
  image_paint_selection_mask_from_face_selection(C, scene, image);

  ImagePaintState *s = MEM_new_zeroed<ImagePaintState>(__func__);

  s->sima = sima;
  s->region = CTX_wm_region(C);
  s->v2d = &s->region->v2d;
  s->scene = scene;
  s->paint = paint;

  s->brush = brush;
  s->brush_type = brush->image_brush_type;
  s->blend = brush->blend;
  s->image = image;

  s->symmetry = settings->imapaint.paint.symmetry_flags;
  if (ed::image_paint_symmetry::canvas_mode_active(*settings)) {
    /* 2D Canvas mode: the canvas symmetry replaces the mesh axes; tiling is kept. */
    s->symmetry &= ~PAINT_SYMM_AXIS_ALL;
  }

  if (BKE_image_has_packedfile(s->image) && s->image->rr != nullptr) {
    BKE_report(op->reports, RPT_WARNING, "Packed MultiLayer files cannot be painted");
    MEM_delete(s);
    return nullptr;
  }

  s->num_tiles = s->image->tiles.count();
  s->tiles = MEM_new_array<ImagePaintTile>(s->num_tiles, __func__);
  for (int i = 0; i < s->num_tiles; i++) {
    s->tiles[i].iuser = material_iuser ? *material_iuser : sima->iuser;
  }

  zero_v2(s->tiles[0].uv_origin);

  ImBuf *ibuf = BKE_image_acquire_ibuf(s->image, &s->tiles[0].iuser, nullptr);
  if (ibuf == nullptr) {
    MEM_delete(s->tiles);
    MEM_delete(s);
    return nullptr;
  }

  if (ibuf->channels != 4) {
    BKE_image_release_ibuf(s->image, ibuf, nullptr);
    BKE_report(op->reports, RPT_WARNING, "Image requires 4 color channels to paint");
    MEM_delete(s->tiles);
    MEM_delete(s);
    return nullptr;
  }

  s->tiles[0].size[0] = ibuf->x;
  s->tiles[0].size[1] = ibuf->y;
  s->tiles[0].radius_fac = 1.0f;

  s->tiles[0].canvas = ibuf;
  s->tiles[0].state = PAINT2D_TILE_READY;

  /* Initialize offsets here, they're needed for the uv space clip test before lazy-loading the
   * tile properly. */
  int tile_idx = 0;
  for (ImageTile *tile = static_cast<ImageTile *>(s->image->tiles.first); tile;
       tile = tile->next, tile_idx++)
  {
    s->tiles[tile_idx].iuser.tile = tile->tile_number;
    s->tiles[tile_idx].uv_origin[0] = ((tile->tile_number - 1001) % 10);
    s->tiles[tile_idx].uv_origin[1] = ((tile->tile_number - 1001) / 10);
  }

  if (!paint_2d_canvas_set(s, paint, use_pbr_clone_stamp)) {
    /* Release acquired tile canvas before freeing the state. */
    BKE_image_release_ibuf(s->image, s->tiles[0].canvas, nullptr);
    s->tiles[0].canvas = nullptr;
    MEM_delete(s->tiles);

    MEM_delete(s);
    return nullptr;
  }

  if (brush->image_brush_type == IMAGE_PAINT_BRUSH_TYPE_SOFTEN) {
    s->blurkernel = paint_new_blur_kernel(brush, false);
  }

  if (init_brush_tex) {
    paint_brush_init_tex(s->brush);
  }

  /* create painter */
  s->painter = brush_painter_2d_new(
      scene, paint, s->brush, mode == BrushStrokeMode::Invert && !material_erase);
  s->painter->material_channel_blend = material_channel_blend;
  s->painter->material_erase = material_erase;
  if (material_erase) {
    /* Erase caps at Strength per stroke for every mapping and stroke method, like Sculpt. The
     * masked path blends each dab against the undo-tile originals with a max-accumulated mask, so
     * a per-dab changing texture or an airbrush cannot compound past the cap. */
    s->do_masking = true;
  }
  if (material_channel_rgb != nullptr) {
    s->painter->use_material_channel_color = true;
    copy_v3_v3(s->painter->material_channel_color, material_channel_rgb);
  }
  else if (material_channel_value >= 0.0f) {
    s->painter->use_material_channel_color = true;
    s->painter->material_channel_color[0] = material_channel_value;
    s->painter->material_channel_color[1] = material_channel_value;
    s->painter->material_channel_color[2] = material_channel_value;
  }

  return s;
}

static void paint_2d_stroke_done_single(ImagePaintState *s, const bool exit_brush_tex)
{
  paint_2d_canvas_free(s);
  for (int i = 0; i < s->num_tiles; i++) {
    brush_painter_cache_2d_free(&s->tiles[i].cache);
  }
  if (s->painter->pool) {
    BKE_image_pool_free(s->painter->pool);
    s->painter->pool = nullptr;
  }
  MEM_delete(s->painter);
  MEM_delete(s->tiles);
  if (exit_brush_tex) {
    paint_brush_exit_tex(s->brush);
  }

  ed::sculpt_paint::clone::clone_stroke_runtime_free(s->clone_runtime);
  MEM_delete(s);
}

/**
 * Multi-object (shared material) 2D paint: the other objects participating in this stroke.
 *
 * Objects in sculpt or texture-paint mode sharing the active object's ACTIVE material slot
 * (same Material pointer) join the Image Editor stroke: they share that material's channel
 * images, so a pixel write already lands on every participant's surface. Their remaining need is
 * per-object UV geometry for the mirrored dab (see #paint_2d_secondary_mesh_symmetry_dabs).
 * Objects with a different or no active material are skipped silently: 2D painting stays fully
 * usable without them and a per-stroke warning would be noise, unlike the Sculpt multi-object
 * filter (#paintable_mode_objects) which warns because there the object is silently NOT painted.
 */
static Vector<Object *> paint_2d_material_shared_objects(bContext *C, const Object &active_ob)
{
  Vector<Object *> result;
  Main *bmain = CTX_data_main(C);
  Scene *scene = CTX_data_scene(C);
  ViewLayer *view_layer = CTX_data_view_layer(C);
  if (view_layer == nullptr || active_ob.actcol <= 0) {
    return result;
  }
  const Material *reference = BKE_object_material_get(const_cast<Object *>(&active_ob),
                                                      active_ob.actcol);
  if (reference == nullptr) {
    return result;
  }
  BKE_view_layer_synced_ensure(*bmain, scene, view_layer);
  for (Base &base : *BKE_view_layer_object_bases_get(view_layer)) {
    Object *ob_iter = base.object;
    if (ob_iter == nullptr || ob_iter == &active_ob || ob_iter->type != OB_MESH) {
      continue;
    }
    if ((ob_iter->mode & (OB_MODE_SCULPT | OB_MODE_TEXTURE_PAINT)) == 0) {
      continue;
    }
    if (ob_iter->actcol <= 0 ||
        BKE_object_material_get(ob_iter, ob_iter->actcol) != reference)
    {
      continue;
    }
    result.append(ob_iter);
  }
  return result;
}

void *paint_2d_new_stroke(bContext *C, wmOperator *op, const BrushStrokeMode mode)
{
  Scene *scene = CTX_data_scene(C);
  SpaceImage *sima = CTX_wm_space_image(C);
  ToolSettings *settings = scene->toolsettings;
  PaintModeSettings &paint_mode = settings->paint_mode;
  Object *ob = CTX_data_active_object(C);

  /* Mesh-attribute modes are not Image Editor 2D canvases — never write sima->image. */
  if (paint_mode.canvas_source == PAINT_CANVAS_SOURCE_MATERIAL_PAINT ||
      paint_mode.canvas_source == PAINT_CANVAS_SOURCE_COLOR_ATTRIBUTE)
  {
    return nullptr;
  }

  /* One gate per stroke: active Clone Stamp tool + CLONE brush (+ a set source, warned about
   * here rather than per dab). Inactive keeps the legacy clone path untouched. */
  ed::sculpt_paint::clone::Clone2DStrokeContext clone_context;
  ed::sculpt_paint::clone::clone_2d_stroke_gate(C, op, clone_context);

  if (paint_mode.canvas_source == PAINT_CANVAS_SOURCE_MATERIAL) {
    if (ob == nullptr) {
      return nullptr;
    }

    Brush *brush = BKE_paint_brush(&settings->imapaint.paint);
    if (brush == nullptr) {
      return nullptr;
    }
    if (brush->material_paint == nullptr) {
      /* An ordinary brush the user has never opted into PBR Paint still has to work for mask
       * painting -- a mask target reads only the one channel #BrushMaterialPaint.mask_source
       * selects, so allocating it here costs nothing but the flag. */
      if (paint_mode.layer_target_mode == PAINT_LAYER_TARGET_MASK) {
        BKE_brush_material_paint_ensure(brush);
      }
      else {
        return nullptr;
      }
    }
    const BrushMaterialPaint &brush_paint = *brush->material_paint;

    /* One gate per stroke: a locked or hidden row takes no target and must not create maps
     * first. */
    if (ed::sculpt_paint::material::paint_layers_stroke_gate_report(
            *C, *ob, paint_mode, op->reports, brush))
    {
      return nullptr;
    }

    /* #Material.paint_channel_cache is only refreshed on writes made through this API (see its
     * doc comment); anything that changes the node tree from outside it (undo/redo swapping in a
     * different Main, manual node edits in the Shader Editor) leaves the cache pointing at a
     * still-valid but no-longer-wired Image, so painting would keep writing into a map the
     * material's Principled BSDF no longer reads from. A once-per-stroke invalidation is cheap
     * (a handful of socket/link lookups) compared to the per-dab sampling cost already spent
     * below, and removes that whole class of staleness. */
    BKE_paint_material_channel_cache_invalidate(BKE_object_material_get(ob, ob->actcol));

    Main *bmain = CTX_data_main(C);
    if (!ed::brush_layer_source::brush_layer_source_stroke_ready(*bmain, *brush, op->reports)) {
      return nullptr;
    }
    ed::brush_layer_source::brush_layer_source_bake_ensure(*bmain, *brush);
    BKE_paint_material_images_ensure_writable(
        *bmain, *ob, brush_paint, paint_mode, settings->imapaint.paint.visible_material_channels);
    ED_space_image_paint_auto_select_material_canvas(bmain, ob);

    /* A channel map created by the ensure above may not have existed when the selection was made.
     * Share the canvas-wide selection masks so every map the stroke can write is clipped. */
    image_paint_selection_masks_share(image_paint_selection_material_targets_get(
        *ob,
        paint_mode,
        &brush_paint,
        settings->imapaint.paint.visible_material_channels,
        sima != nullptr ? sima->iuser : ImageUser{}));

    /* A Mask stroke writes the mask map only, so the brush's PBR channel toggles (Normal and the
     * like) are no reason to warn about missing channel textures. */
    const bool mask_target_mode = paint_mode.layer_target_mode == PAINT_LAYER_TARGET_MASK;
    for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
      if (mask_target_mode) {
        break;
      }
      if (!info.supports_image_paint) {
        continue;
      }
      if (!BKE_paint_material_channel_writes_to_target(
              brush_paint,
              paint_mode,
              settings->imapaint.paint.visible_material_channels,
              info.channel))
      {
        continue;
      }
      /* A channel the material's set leaves out is not a missing map: the user switched it off. */
      if (!BKE_paint_material_channel_in_active_set(*ob, info.channel)) {
        continue;
      }
      Image *channel_image;
      ImageUser *channel_iuser;
      if (!BKE_paint_principled_channel_image_get(
              *ob, info.channel, &channel_image, &channel_iuser, &paint_mode))
      {
        BKE_reportf(op->reports,
                    RPT_WARNING,
                    TIP_("%s channel has no paintable image texture on the active material"),
                    IFACE_(info.ui_name));
      }
    }

    const Vector<PaintMaterialImageTarget> targets =
        mask_target_mode ?
            BKE_paint_material_mask_image_targets_get(*ob, paint_mode) :
            BKE_paint_material_image_targets_get(
                *ob,
                paint_mode,
                &brush_paint,
                settings->imapaint.paint.visible_material_channels);
    if (targets.is_empty()) {
      return nullptr;
    }

    const Paint *paint = BKE_paint_get_active_from_context(C);
    /* Same rule as Sculpt: the Erase brush uses no colors, so Ctrl does not switch it to painting
     * with the secondary color. */
    const bool material_erase = BKE_brush_is_material_erase(*brush);
    const bool invert = mode == BrushStrokeMode::Invert && !material_erase;

    std::shared_ptr<ed::sculpt_paint::material::ChannelSourceSet> channel_sources;
    /* Erase reads no color source: the brush texture only scales its strength. */
    if (!invert && !material_erase) {
      /* A Mask stroke asks for its one mask-source channel; every other target resolves its own. */
      channel_sources = std::make_shared<ed::sculpt_paint::material::ChannelSourceSet>(
          brush_paint,
          paint_mode,
          settings->imapaint.paint.visible_material_channels,
          /*resolve_mask_source=*/true);
      if (!channel_sources->is_active()) {
        channel_sources.reset();
      }
    }
    std::shared_ptr<ed::sculpt_paint::AreaPlaneMesh> area_plane_mesh;
    Vector<std::shared_ptr<ed::sculpt_paint::AreaPlaneMesh>> secondary_area_plane_meshes;
    {
      const bool symmetry_on = (settings->imapaint.paint.symmetry_flags &
                                PAINT_SYMM_AXIS_ALL) != 0 &&
                               !ed::image_paint_symmetry::canvas_mode_active(*settings);
      /* Symmetry mirrors a dab through the surface, so it needs the UV<->3D bridge even when no
       * channel has a source texture at all: #ChannelSourceSet is null for a flat-color stroke,
       * which still has to mirror. Area Plane's own need for the mesh is a separate condition. */
      /* Material channels can use a flat Property/Color value while the brush itself still has
       * an Area Plane texture. The mesh is needed for that regular brush texture as well; do not
       * make it depend only on PBR channel sources. */
      /* Area Plane is a projection mode, not a requirement for a brush texture. It must also
       * project a flat Property/Color value across UV islands when the brush has no texture. */
      bool use_area = symmetry_on || brush->mtex.brush_map_mode == MTEX_MAP_MODE_AREA;
      if (!use_area && channel_sources != nullptr) {
        for (int i = 0; i < PAINT_MATERIAL_CHANNEL_NUM; i++) {
          const ed::sculpt_paint::material::ChannelSourceSet::ChannelSource &source =
              channel_sources->source(i);
          if (!source.usable ||
              !ed::sculpt_paint::material::channel_source_kind_has_placement(source.kind))
          {
            continue;
          }
          if (source.mtex->brush_map_mode == MTEX_MAP_MODE_AREA) {
            use_area = true;
            break;
          }
        }
      }
      if (use_area && ob != nullptr && ob->type == OB_MESH) {
        Depsgraph *depsgraph = CTX_data_ensure_evaluated_depsgraph(C);
        if (depsgraph != nullptr) {
          area_plane_mesh = std::make_shared<ed::sculpt_paint::AreaPlaneMesh>(
              *depsgraph, *ob, "");
          if (!area_plane_mesh->is_valid()) {
            area_plane_mesh.reset();
          }
          else {
            /* Multi-object (shared material): build the other participants' meshes for their
             * mirrored dabs. Only meaningful alongside a valid primary mesh, and only for the
             * same use_area cases (symmetry is the sole consumer). */
            for (Object *sec_ob : paint_2d_material_shared_objects(C, *ob)) {
              auto sec_mesh = std::make_shared<ed::sculpt_paint::AreaPlaneMesh>(
                  *depsgraph, *sec_ob, "");
              if (sec_mesh->is_valid()) {
                secondary_area_plane_meshes.append(std::move(sec_mesh));
              }
            }
          }
        }
      }
    }

    const bool mask_stroke = BKE_paint_layers_target_is_mask(paint_mode);
    ImagePaintState *primary = nullptr;
    Vector<ImagePaintState *> extras;
    for (const PaintMaterialImageTarget &target : targets) {
      float rgb_storage[3];
      const float *rgb_ptr = nullptr;
      float value = -1.0f;
      /* Resolved once here so the 2D path and the Sculpt path agree on the mode per channel. */
      short channel_blend = BKE_paint_material_channel_blend_mode(
          brush_paint, target.channel, invert);
      float mask_fill[4];
      /* A Mask-mode stroke has one target: the mask map, resolved as Base Color. Same rule as
       * #ImagePaintTarget::is_mask_target in the Sculpt engine, resolved through the shared BKE
       * helper so the delete tools gate on the very same condition. */
      const bool is_mask_target = BKE_paint_is_mask_target(mask_stroke, target.channel);
      const bool mask_fill_erase = material_erase && is_mask_target &&
                                   BKE_paint_mask_erase_fill_get(target.image, mask_fill);
      if (material_erase) {
        /* Clearing alpha would show the mask stack's base over an opaque Black/White Mask, so
         * that one mixes toward the chosen mask value instead. */
        channel_blend = mask_fill_erase ? IMB_BLEND_MIX : IMB_BLEND_ERASE_ALPHA;
      }
      if (is_mask_target) {
        /* Every source goes through the helper, Coverage included, so this engine writes the same
         * grey as the Sculpt one and a Mask target never falls into the per-channel branches. The
         * Erase brush reads the same value pair (see #BKE_paint_material_mask_value_get). */
        value = BKE_paint_material_mask_value_get(brush_paint, *paint, *brush, invert);
      }
      else if (target.is_color_channel) {
        const float3 rgb = BKE_paint_material_channel_color_get(
            brush_paint, *paint, *brush, target.channel, invert);
        copy_v3_v3(rgb_storage, rgb);
        rgb_ptr = rgb_storage;
      }
      else if (target.is_normal_channel) {
        float tangent[3] = {0.0f, 0.0f, 1.0f};
        if (!invert) {
          copy_v3_v3(tangent, target.color);
        }
        BKE_pbr_normal_pack(tangent, false, rgb_storage);
        rgb_ptr = rgb_storage;
      }
      else {
        if (invert) {
          value = BKE_paint_material_channel_default_value(target.channel);
        }
        else {
          value = target.value;
        }
      }
      ImagePaintState *state = paint_2d_new_stroke_for_image(C,
                                                            op,
                                                            mode,
                                                            target.image,
                                                            target.iuser,
                                                            value,
                                                            rgb_ptr,
                                                            channel_blend,
                                                            material_erase,
                                                            primary == nullptr,
                                                            clone_context.active);
      if (state == nullptr) {
        /* Surfaced rather than silently dropped: a channel quietly not painting is exactly the
         * kind of no-op a user has no way to notice on their own. */
        BKE_reportf(op->reports,
                   RPT_WARNING,
                   "Material Texture: %s channel failed to start (missing/unloadable image)",
                   BKE_paint_material_channel_info(target.channel).ui_name);
        continue; /* Skip missing / unloadable maps. */
      }
      state->painter->material_channel = target.channel;
      if (is_mask_target && channel_sources != nullptr) {
        /* Same pick as the Sculpt engine. The painter keys every source lookup on
         * #material_channel, so it points at the mask-source channel when that has a usable
         * texture; otherwise the flat value computed above stays in charge. */
        const std::optional<eMaterialPaintChannel> mask_channel =
            ed::sculpt_paint::material::mask_source_channel_get(brush_paint);
        /* A constant source has no texels to scale the coverage by; the flat value stays in
         * charge for it. */
        const ed::sculpt_paint::material::ChannelSourceSet::ChannelSource *mask_source =
            mask_channel ? &channel_sources->source(*mask_channel) : nullptr;
        if (mask_source != nullptr && mask_source->usable &&
            mask_source->kind != ed::sculpt_paint::material::ChannelSourceKind::Constant)
        {
          state->painter->material_channel = *mask_channel;
          state->painter->material_mask_source = true;
          /* Resolved once per stroke: the invert mirrors where the coverage is consumed, and the
           * coverage buffer - when the source has one - replaces the per-texel reduction. */
          state->painter->mask_source_invert =
              ed::sculpt_paint::material::mask_source_invert_get(brush_paint);
          state->painter->mask_source_coverage =
              ed::sculpt_paint::material::mask_source_coverage_cache_get(
                  brush_paint, *channel_sources, paint_mode);
        }
      }
      state->painter->channel_sources = channel_sources;
      if (BKE_brush_material_mask_texture_active(*brush)) {
        state->painter->mask_lut = std::make_shared<bke::BrushMaskLut>();
      }
      state->painter->area_plane_mesh = area_plane_mesh;
      state->painter->secondary_area_plane_meshes = secondary_area_plane_meshes;
      if (primary == nullptr) {
        primary = state;
      }
      else {
        extras.append(state);
      }
    }
    if (primary == nullptr) {
      return nullptr;
    }
    if (!extras.is_empty()) {
      primary->material_extra_states_num = int(extras.size());
      primary->material_extra_states = MEM_new_array<ImagePaintState *>(extras.size(), __func__);
      for (const int i : extras.index_range()) {
        primary->material_extra_states[i] = extras[i];
      }
    }
    primary->clone_context = clone_context;
    return primary;
  }

  Image *image = sima->image;
  if (paint_mode.canvas_source == PAINT_CANVAS_SOURCE_IMAGE && paint_mode.canvas_image != nullptr) {
    image = paint_mode.canvas_image;
  }
  /* The composite stand-in is a lookup key, not a paint target: a stack with no map has nothing to
   * write, exactly as when its active row is a Gradient. */
  if (image != nullptr &&
      BKE_paint_material_composite_canvas_image_is(*CTX_data_main(C), *image))
  {
    return nullptr;
  }
  ImagePaintState *state = paint_2d_new_stroke_for_image(
      C, op, mode, image, nullptr, -1.0f, nullptr, -1, false, true, clone_context.active);
  if (state != nullptr) {
    state->clone_context = clone_context;
  }
  return state;
}

static void paint_2d_redraw_single(const bContext *C, ImagePaintState *s, bool final)
{
  bool had_redraw = false;
  int redraw_tiles = 0;
  for (int i = 0; i < s->num_tiles; i++) {
    if (s->tiles[i].need_redraw) {
      ImBuf *ibuf = BKE_image_acquire_ibuf(s->image, &s->tiles[i].iuser, nullptr);

      {
        const PaintDabTimer update_timer(PAINT_DAB_TIMER_2D_IMAGE_UPDATE);
        imapaint_image_update(s->sima, s->image, ibuf, &s->tiles[i].iuser, false);
      }

      BKE_image_release_ibuf(s->image, ibuf, nullptr);

      s->tiles[i].need_redraw = false;
      had_redraw = true;
      redraw_tiles++;
    }
  }

  std::optional<PaintDabTimer> notify_timer;
  if (had_redraw) {
    s->stroke_had_redraw = true;
    notify_timer.emplace(PAINT_DAB_TIMER_2D_REDRAW_NOTIFY);
    /* Notify every editor showing this image (not just the current region), so a channel
     * painted while a different image is displayed elsewhere still gets a live update signal. */
    WM_event_add_notifier(C, NC_IMAGE | NA_PAINTING, s->image);
    if (s->sima == nullptr || !s->sima->lock) {
      ED_region_tag_redraw(CTX_wm_region(C));
    }
    /* Explicit flags rather than the legacy `0` ("tag everything") — the shading/material
     * consumers of this image's pixels need to actually see a shading-relevant tag to rebuild
     * their GPU material, not just any tag on the ID. */
    DEG_id_tag_update(&s->image->id, ID_RECALC_SHADING | ID_RECALC_PARAMETERS);
  }

  if (final) {
    /* The per-event regions are already in the partial-update log (#imapaint_image_update
     * writes them); this end-of-stroke mark is the catch-all for anything a region mark could
     * miss. It is left for a stroke that actually wrote pixels of this image, and dropped when
     * none did: the mark reads as "everything changed" to the paint-layer bake subscriptions,
     * which would re-bake every effect row reading this image whole-canvas even when the stroke
     * only ran on faces of another material (or on a different channel's map). */
    if (s->image && !(s->sima && s->sima->lock) && s->stroke_had_redraw) {
      BKE_image_partial_update_mark_full_update(s->image);
    }

    /* compositor listener deals with updating */
    WM_event_add_notifier(C, NC_IMAGE | NA_EDITED, s->image);
    DEG_id_tag_update(&s->image->id, ID_RECALC_SHADING | ID_RECALC_PARAMETERS);

    /* Ideally, we shouldn't have to tag the object as needing to be recalculated if using this
     * paint mode, however, because the image isn't connected as part of the shader nodes, the draw
     * code is unaware of the corresponding image tag. See #150957 for more details.
     *
     * The Material Texture canvas (#PAINT_CANVAS_SOURCE_MATERIAL) hits the same symptom for a
     * different reason: the image *is* wired into the Principled BSDF, but only the image that
     * happens to be displayed in this Image Editor gets its GPU material/shading state refreshed
     * as a side effect of the region redraw. A channel that was never opened in this editor (e.g.
     * an "extra" channel painted alongside the primary one) would otherwise keep showing stale
     * shading in the 3D Viewport/Shader Editor until something else forces a full GPU material
     * rebuild (such as a file reload) even though the painted pixels were saved correctly. */
    const Scene *scene = CTX_data_scene(C);
    Object *object = CTX_data_active_object(C);
    if (object && object->type == OB_MESH && scene &&
        (scene->toolsettings->imapaint.mode == IMAGEPAINT_MODE_IMAGE ||
         scene->toolsettings->paint_mode.canvas_source == PAINT_CANVAS_SOURCE_MATERIAL))
    {
      DEG_id_tag_update(&object->id, ID_RECALC_SHADING);
    }
  }

}

void paint_2d_redraw(const bContext *C, void *ps, bool final)
{
  ImagePaintState *s = static_cast<ImagePaintState *>(ps);

  paint_2d_redraw_single(C, s, final);
  for (int i = 0; i < s->material_extra_states_num; i++) {
    paint_2d_redraw_single(C, s->material_extra_states[i], final);
  }
  /* The dirty region is shared by all material-channel states. Clear it only after every image
   * has consumed it; clearing it in paint_2d_redraw_single() makes extra channels miss their GPU
   * update after the primary channel is processed. */
  ED_imapaint_clear_partial_redraw();

  /* One call is one mouse event; the final one closes the stroke. */
  if (final) {
    paint_dab_timer_stroke_end();
  }
  else {
    paint_dab_timer_count_event();
  }
}

void paint_2d_stroke_done(void *ps)
{
  ImagePaintState *s = static_cast<ImagePaintState *>(ps);


  for (int i = 0; i < s->material_extra_states_num; i++) {
    paint_2d_stroke_done_single(s->material_extra_states[i], false);
  }
  MEM_delete(s->material_extra_states);
  s->material_extra_states = nullptr;
  s->material_extra_states_num = 0;

  paint_2d_stroke_done_single(s, true);


}

static void paint_2d_fill_add_pixel_byte(const Scene * /*scene*/,
                                         const Image *image,
                                         int tile_number,
                                         const int x_px,
                                         const int y_px,
                                         ImBuf *ibuf,
                                         BLI_Stack *stack,
                                         BLI_bitmap *touched,
                                         const float color[4],
                                         float threshold_sq)
{
  size_t coordinate;

  if (x_px >= ibuf->x || x_px < 0 || y_px >= ibuf->y || y_px < 0) {
    return;
  }

  coordinate = size_t(y_px) * ibuf->x + x_px;

  if (!BLI_BITMAP_TEST(touched, coordinate)) {
    if (BKE_image_paint_selection_is_active(image)) {
      if (!paint_2d_selection_mask_is_inside(image, tile_number, x_px, y_px)) {
        BLI_BITMAP_SET(touched, coordinate, true);
        return;
      }
    }
    float color_f[4];
    const uchar *color_b = ibuf->byte_data() + 4 * coordinate;
    rgba_uchar_to_float(color_f, color_b);
    straight_to_premul_v4(color_f);

    if (len_squared_v4v4(color_f, color) <= threshold_sq) {
      BLI_stack_push(stack, &coordinate);
    }
    BLI_BITMAP_SET(touched, coordinate, true);
  }
}

static void paint_2d_fill_add_pixel_float(const Scene * /*scene*/,
                                          const Image *image,
                                          int tile_number,
                                          const int x_px,
                                          const int y_px,
                                          ImBuf *ibuf,
                                          BLI_Stack *stack,
                                          BLI_bitmap *touched,
                                          const float color[4],
                                          float threshold_sq)
{
  size_t coordinate;

  if (x_px >= ibuf->x || x_px < 0 || y_px >= ibuf->y || y_px < 0) {
    return;
  }

  coordinate = size_t(y_px) * ibuf->x + x_px;

  if (!BLI_BITMAP_TEST(touched, coordinate)) {
    if (BKE_image_paint_selection_is_active(image)) {
      if (!paint_2d_selection_mask_is_inside(image, tile_number, x_px, y_px)) {
        BLI_BITMAP_SET(touched, coordinate, true);
        return;
      }
    }
    if (len_squared_v4v4(ibuf->float_data() + 4 * coordinate, color) <= threshold_sq) {
      BLI_stack_push(stack, &coordinate);
    }
    BLI_BITMAP_SET(touched, coordinate, true);
  }
}

static ImageUser *paint_2d_get_tile_iuser(ImagePaintState *s, int tile_number)
{
  ImageUser *iuser = &s->tiles[0].iuser;
  for (int i = 0; i < s->num_tiles; i++) {
    if (s->tiles[i].iuser.tile == tile_number) {
      if (!paint_2d_ensure_tile_canvas(s, i)) {
        return nullptr;
      }
      iuser = &s->tiles[i].iuser;
      break;
    }
  }

  return iuser;
}

struct ImagePaintGeometryFillSeedGroup {
  BMUVOffsets offsets{};
  Vector<int> faces;
};

struct ImagePaintGeometryFillTargetGroup {
  Image *image = nullptr;
  BMUVOffsets offsets{};
  Vector<int> faces;
};

static void paint_2d_geometry_fill_item_discard(ImagePaintUVObjectFaces &item)
{
  if (item.owns_bm && item.bm != nullptr) {
    BM_mesh_free(item.bm);
    item.bm = nullptr;
  }
  item.owns_bm = false;
}

static void paint_2d_geometry_fill_free_items(MutableSpan<ImagePaintUVObjectFaces> items)
{
  for (ImagePaintUVObjectFaces &item : items) {
    paint_2d_geometry_fill_item_discard(item);
  }
}

/** Canvas image and UV layer a material slot paints through, cached per fill call. */
struct FillMaterialTarget {
  Image *image = nullptr;
  BMUVOffsets offsets{};
};

/**
 * Per-stroke state of the Face/Island/Mesh fill.
 *
 * Everything here is proportional to the mesh (a BMesh copy with face and vertex normals) or to the
 * material set (canvas image and UV layer per slot), and none of it depends on where the dab lands,
 * so a Fill stroke - which runs one fill per dab - must keep it for the whole stroke instead of
 * rebuilding it 30-60 times. See #paint_image_geometry_fill_cache_new.
 */
struct ImagePaintGeometryFillStrokeCache {
  struct ObjectEntry {
    ImagePaintUVObjectFaces item;
    /** Canvas image and UV layer per material slot of this object. */
    Map<short, FillMaterialTarget> material_targets;
    bool item_ready = false;
  };

  /* Boxed so an entry keeps its address when the map grows: callers hold references into an entry
   * (its item and material targets) while a later lookup may add another object. */
  Map<Object *, std::unique_ptr<ObjectEntry>> objects;

  /**
   * Images whose GPU texture was invalidated this stroke. Dropping it is what makes the 3D view
   * show the new pixels, but it costs a full re-upload, so it happens once per stroke in
   * #paint_image_geometry_fill_cache_end rather than once per dab.
   */
  Set<Image *> gpu_invalidated;

  ObjectEntry &entry_for(Object *ob)
  {
    return *objects.lookup_or_add_cb(ob, [ob]() {
      auto entry = std::make_unique<ObjectEntry>();
      entry->item.object = ob;
      return entry;
    });
  }

  ~ImagePaintGeometryFillStrokeCache()
  {
    for (std::unique_ptr<ObjectEntry> &entry : objects.values()) {
      paint_2d_geometry_fill_item_discard(entry->item);
    }
  }
};

ImagePaintGeometryFillStrokeCache *paint_image_geometry_fill_cache_new()
{
  return MEM_new<ImagePaintGeometryFillStrokeCache>("ImagePaintGeometryFillStrokeCache");
}

void paint_image_geometry_fill_cache_end(ImagePaintGeometryFillStrokeCache *cache)
{
  if (cache == nullptr) {
    return;
  }
  for (Image *image : cache->gpu_invalidated) {
    BKE_image_free_gputextures(image);
  }
  cache->gpu_invalidated.clear();
}

void paint_image_geometry_fill_cache_free(ImagePaintGeometryFillStrokeCache *cache)
{
  if (cache == nullptr) {
    return;
  }
  MEM_delete(cache);
}

static bool paint_2d_geometry_fill_init_bm(Object *ob, ImagePaintUVObjectFaces &item)
{
  item.object = ob;

  if (ob->mode & OB_MODE_EDIT) {
    BMEditMesh *em = BKE_editmesh_from_object(ob);
    if (!em) {
      return false;
    }
    item.bm = em->bm;
    item.owns_bm = false;
    return item.bm != nullptr;
  }

  /* Original mesh, not evaluated: same source as selection expand. */
  const Mesh *mesh = id_cast<const Mesh *>(ob->data);
  if (!mesh) {
    return false;
  }
  const BMAllocTemplate allocsize = BMALLOC_TEMPLATE_FROM_ME(mesh);
  BMeshCreateParams create_params{};
  BMeshFromMeshParams convert_params{};
  convert_params.calc_face_normal = true;
  convert_params.calc_vert_normal = true;
  item.bm = BM_mesh_create(&allocsize, &create_params);
  BM_mesh_bm_from_me(item.bm, mesh, &convert_params);
  item.owns_bm = true;
  if (item.bm->totface != mesh->faces_num) {
    /* #BM_mesh_bm_from_me skips degenerate faces, which would misalign the Mesh face
     * indices used by the raycast/selection paths below with BMesh face indices. */
    paint_2d_geometry_fill_item_discard(item);
    return false;
  }
  return item.bm != nullptr;
}

static void paint_2d_geometry_fill_expand(ImagePaintUVObjectFaces &item,
                                          Scene *scene,
                                          const Brush *br,
                                          const Span<int> seed)
{
  if (br->fill_expand == IMAGE_PAINT_SELECT_EXPAND_ISLAND) {
    Array<bool> tags(item.bm->totface, false);
    ED_uvedit_uv_islands_tag_from_face_indices(scene, item.bm, item.offsets, seed, 0, tags);
    for (int i = 0; i < item.bm->totface; i++) {
      if (tags[i]) {
        item.faces.append(i);
      }
    }
  }
  else if (br->fill_expand == IMAGE_PAINT_SELECT_EXPAND_MESH) {
    Array<bool> tags(item.bm->totface, false);
    image_paint_tag_mesh_connected_faces(item.bm, seed, tags);
    for (int i = 0; i < item.bm->totface; i++) {
      if (tags[i]) {
        item.faces.append(i);
      }
    }
  }
  else {
    item.faces.extend(seed);
  }
}

static void paint_2d_geometry_fill_bucket_tiles(ImagePaintUVObjectFaces &item)
{
  BM_mesh_elem_table_ensure(item.bm, BM_FACE);
  for (const int face_index : item.faces) {
    BMFace *efa = BM_face_at_index(item.bm, face_index);
    if (efa == nullptr) {
      continue;
    }
    rctf face_uv_bounds;
    BLI_rctf_init_minmax(&face_uv_bounds);
    BMIter liter;
    BMLoop *l;
    BM_ITER_ELEM (l, &liter, efa, BM_LOOPS_OF_FACE) {
      const float *uv = BM_ELEM_CD_GET_FLOAT_P(l, item.offsets.uv);
      BLI_rctf_do_minmax_v(&face_uv_bounds, uv);
    }
    const auto [tile_min, tile_max] = image_select_udim_tile_range(face_uv_bounds);
    for (int ty = tile_min.y; ty <= tile_max.y; ty++) {
      for (int tx = tile_min.x; tx <= tile_max.x; tx++) {
        const int tile_number = 1001 + ty * 10 + tx;
        item.tile_faces.lookup_or_add_default(tile_number).append(face_index);
      }
    }
  }
}

/* Mirrored faces are appended to `seed` while it is being iterated, so the loop must run by
 * index over the pre-mirror length: a range-for over the vector would read freed memory as
 * soon as the first mirror appends reallocate it. */
static void paint_image_geometry_fill_seed_add_symmetry(Object *ob,
                                                        BMesh *bm,
                                                        const Mesh &mesh,
                                                        Vector<int> &seed)
{
  if (mesh.symmetry == 0) {
    return;
  }
  BM_mesh_elem_table_ensure(bm, BM_FACE);
  const int seed_num = seed.size();
  for (const int i : IndexRange(seed_num)) {
    BMFace *efa = BM_face_at_index(bm, seed[i]);
    float center[3];
    BM_face_calc_center_median(efa, center);
    image_paint_symmetry_mirror_faces(ob, bm, float3(center), mesh.symmetry, seed);
  }
}

/* UV-space counterpart for the Image Editor path: a 2D rectangle only yields UVs, so the
 * object-space mirror point is recovered from the face UV center before mirroring. */
static void paint_image_geometry_fill_seed_add_symmetry_uv(Object *ob,
                                                           BMesh *bm,
                                                           const Mesh &mesh,
                                                           const BMUVOffsets offsets,
                                                           Vector<int> &seed)
{
  if (mesh.symmetry == 0) {
    return;
  }
  BM_mesh_elem_table_ensure(bm, BM_FACE);
  const int seed_num = seed.size();
  for (const int i : IndexRange(seed_num)) {
    BMFace *efa = BM_face_at_index(bm, seed[i]);
    float center_uv[2];
    BM_face_uv_calc_center_median(efa, offsets.uv, center_uv);
    float3 hit_position;
    if (image_paint_uv_to_object_position(efa, offsets, center_uv, hit_position)) {
      image_paint_symmetry_mirror_faces(ob, bm, hit_position, mesh.symmetry, seed);
    }
  }
}

/** True when a fill operator is writing the active layer's mask instead of channel content. */
static bool paint_image_fill_mask_mode_get(const bContext *C)
{
  const Scene *scene = CTX_data_scene(C);
  return scene != nullptr && scene->toolsettings != nullptr &&
         scene->toolsettings->paint_mode.layer_target_mode == PAINT_LAYER_TARGET_MASK;
}

/**
 * Image a Mask-mode fill writes: the active layer's mask map.
 *
 * A fill must never fall back to the image the editor happens to display, or a mask stroke could
 * overwrite a color channel the user is looking at. Null means there is no mask target, and the
 * caller writes nothing.
 */
static Image *paint_image_fill_mask_image_get(const bContext *C)
{
  Scene *scene = CTX_data_scene(C);
  Object *ob = CTX_data_active_object(C);
  if (scene == nullptr || scene->toolsettings == nullptr || ob == nullptr) {
    return nullptr;
  }
  PaintModeSettings &paint_mode = scene->toolsettings->paint_mode;
  if (paint_mode.layer_target_mode != PAINT_LAYER_TARGET_MASK) {
    return nullptr;
  }
  return ed::sculpt_paint::material::mask_target_image_ensure(CTX_data_main(C), *ob, paint_mode);
}

/** The material channel the active texpaint slot writes, when it is known. */
static std::optional<eMaterialPaintChannel> paint_image_fill_channel_get(const bContext *C)
{
  const Scene *scene = CTX_data_scene(C);
  const Object *ob = CTX_data_active_object(C);
  if (scene == nullptr || scene->toolsettings == nullptr || ob == nullptr ||
      scene->toolsettings->paint_mode.canvas_source != PAINT_CANVAS_SOURCE_MATERIAL)
  {
    return std::nullopt;
  }
  Material *ma = BKE_object_material_get(const_cast<Object *>(ob), ob->actcol);
  if (ma == nullptr || ma->texpaintslot == nullptr || ma->paint_active_slot < 0 ||
      ma->paint_active_slot >= ma->tot_slots)
  {
    return std::nullopt;
  }
  const int channel = BKE_paint_layers_texpaint_slot_channel(ma->paint_active_slot);
  if (channel < 0 || channel >= PAINT_MATERIAL_CHANNEL_NUM) {
    return std::nullopt;
  }
  return eMaterialPaintChannel(channel);
}

/**
 * Scalar a non-color content fill writes: the mean of the fill color, mapped from 0..1 into the
 * target channel's value range. With no known channel (the Image Editor has no material slot to
 * read a slot from) the range stays 0..1.
 */
static float paint_image_fill_data_value_get(const bContext *C, const float color[3])
{
  const float mean = (color[0] + color[1] + color[2]) / 3.0f;
  float2 range(0.0f, 1.0f);
  const std::optional<eMaterialPaintChannel> channel = paint_image_fill_channel_get(C);
  if (channel) {
    range = BKE_paint_material_channel_range(CTX_data_scene(C)->toolsettings->paint_mode,
                                             *channel);
  }
  return range.x + mean * (range.y - range.x);
}

/**
 * The flat Mask value one fill invocation writes: the primary Mask value, or the secondary one
 * when the fill was invoked inverted. Empty when the fill does not target a mask or no value
 * can be resolved, in which case a Mask fill must write nothing.
 *
 * A fill is a solid coverage by Fill Mode only; a Mask Source texture deliberately does not
 * modulate it (that is the Gradient/Shape/brush behaviour).
 */
static std::optional<float> paint_image_fill_mask_value_get(const bContext *C,
                                                            Brush *br,
                                                            const bool invert)
{
  if (br == nullptr || !paint_image_fill_mask_mode_get(C)) {
    return std::nullopt;
  }
  if (br->material_paint == nullptr) {
    BKE_brush_material_paint_ensure(br);
  }
  Paint *paint = BKE_paint_get_active_from_context(C);
  if (br->material_paint == nullptr || paint == nullptr) {
    return std::nullopt;
  }
  const ed::sculpt_paint::material::MaskValuePair values =
      ed::sculpt_paint::material::mask_value_pair_get(*br->material_paint, *paint, *br);
  return invert ? values.secondary : values.primary;
}

static bool paint_2d_geometry_fill_commit(const bContext *C,
                                          const float color[3],
                                          Brush *br,
                                          Image *ima,
                                          SpaceImage *sima,
                                          MutableSpan<ImagePaintUVObjectFaces> items,
                                          const bool texpaint,
                                          const bool invert,
                                          ImagePaintGeometryFillStrokeCache *cache = nullptr)
{
  Paint *paint = BKE_paint_get_active_from_context(C);
  /* A fill is not a dab: the per-dab Strength Random does not apply to it. */
  const float strength = BKE_brush_alpha_get(paint, br);
  const bool mask_mode = paint_image_fill_mask_mode_get(C);
  const std::optional<float> mask_value = paint_image_fill_mask_value_get(C, br, invert);
  if (mask_mode && !mask_value) {
    /* A mask fill with no resolvable Mask value must not fall through to painting color into
     * whatever image the caller handed us. */
    paint_2d_geometry_fill_free_items(items);
    return false;
  }
  const float data_fill_value = mask_mode ? *mask_value :
                                            paint_image_fill_data_value_get(C, color);

  Set<int> tile_numbers;
  for (const ImagePaintUVObjectFaces &item : items) {
    for (const int tile_number : item.tile_faces.keys()) {
      tile_numbers.add(tile_number);
    }
  }

  Vector<int> tiles;
  tiles.reserve(tile_numbers.size());
  for (const int tile_number : tile_numbers) {
    tiles.append(tile_number);
  }
  std::sort(tiles.begin(), tiles.end());

  ImBuf *last_ibuf = nullptr;
  ImageUser last_iuser{};
  bool have_last = false;

  for (const int tile_number : tiles) {
    ImageUser iuser{};
    BKE_imageuser_default(&iuser);
    iuser.tile = tile_number;
    ImBuf *ibuf = BKE_image_acquire_ibuf(ima, &iuser, nullptr);
    if (!ibuf) {
      continue;
    }
    if (have_last) {
      BKE_image_release_ibuf(ima, last_ibuf, nullptr);
    }
    last_ibuf = ibuf;
    last_iuser = iuser;
    have_last = true;

    const float2 origin = image_select_udim_tile_uv_origin(tile_number);
    /*
     * Dirty region from the rasterized texels, not the whole map: this is what saves the undo tiles
     * and the GPU upload of a 4K canvas when a fill covers a few thousand texels. The rasterizer
     * knows the range it could have written (it already bounds its own work by it), so the union of
     * the items on this tile is the exact region to save and upload.
     */
    rcti raster_dirty;
    BLI_rcti_init_minmax(&raster_dirty);

    for (ImagePaintUVObjectFaces &item : items) {
      const Vector<int> *faces_on_tile = item.tile_faces.lookup_ptr(tile_number);
      if (faces_on_tile == nullptr || faces_on_tile->is_empty()) {
        continue;
      }
      rcti item_dirty;
      BLI_rcti_init_minmax(&item_dirty);
      image_paint_rasterize_faces_to_ibuf(item.bm,
                                          item.offsets,
                                          *faces_on_tile,
                                          origin,
                                          ima,
                                          tile_number,
                                          ibuf,
                                          color,
                                          strength,
                                          IMB_BlendMode(br->blend),
                                          data_fill_value,
                                          &item_dirty);
      if (!BLI_rcti_is_empty(&item_dirty)) {
        if (BLI_rcti_is_empty(&raster_dirty)) {
          raster_dirty = item_dirty;
        }
        else {
          BLI_rcti_union(&raster_dirty, &item_dirty);
        }
      }
    }

    if (!BLI_rcti_is_empty(&raster_dirty)) {
      ED_imapaint_dirty_region(ima,
                               ibuf,
                               &last_iuser,
                               raster_dirty.xmin,
                               raster_dirty.ymin,
                               BLI_rcti_size_x(&raster_dirty),
                               BLI_rcti_size_y(&raster_dirty),
                               false);
    }
  }

  if (have_last) {
    imapaint_image_update(sima, ima, last_ibuf, &last_iuser, texpaint);
    ED_imapaint_clear_partial_redraw();
    BKE_image_release_ibuf(ima, last_ibuf, nullptr);

    /* Geometry fill never runs `paint_proj_stroke`, so the 3D view is not tagged
     * via `need_redraw`. Force GPU texture rebuild and shading sync like
     * `paint_2d_redraw` / `PAINT_OT_project_image`.
     *
     * Deferred to #paint_image_geometry_fill_cache_end when a stroke owns the cache: dropping the
     * whole texture per dab of a Fill line forces a full re-upload of a 4K map 30-60 times, while
     * the partial upload #imapaint_image_update just queued is what shows the new texels. */
    if (!(sima && sima->lock)) {
      if (cache != nullptr) {
        cache->gpu_invalidated.add(ima);
      }
      else {
        BKE_image_free_gputextures(ima);
      }
    }
    DEG_id_tag_update(&ima->id, 0);
    WM_event_add_notifier(C, NC_IMAGE | NA_EDITED, ima);

    const Scene *scene = CTX_data_scene(C);
    Object *object = CTX_data_active_object(C);
    if (object && object->type == OB_MESH &&
        (texpaint || (scene && scene->toolsettings->imapaint.mode == IMAGEPAINT_MODE_IMAGE)))
    {
      DEG_id_tag_update(&object->id, ID_RECALC_SHADING);
    }
    if (texpaint) {
      if (ARegion *region = CTX_wm_region(C)) {
        ED_region_tag_redraw(region);
      }
    }
  }

  paint_2d_geometry_fill_free_items(items);
  return have_last;
}

static void paint_2d_geometry_fill(const bContext *C,
                                   const float color[3],
                                   Brush *br,
                                   Image *ima,
                                   SpaceImage *sima,
                                   Scene *scene,
                                   const float2 &uv_abs,
                                   const bool invert)
{
  Vector<ImagePaintUVObjectFaces> items;
  const Vector<Object *> objects = image_paint_selection_canvas_objects_get(
      C, ima, ImagePaintCanvasPurpose::Fill);

  for (Object *ob : objects) {
    ImagePaintUVObjectFaces item;
    if (!paint_2d_geometry_fill_init_bm(ob, item)) {
      continue;
    }

    item.offsets = image_paint_selection_uv_offsets_get(item.bm, ob, scene);
    if (item.offsets.uv < 0) {
      paint_2d_geometry_fill_item_discard(item);
      continue;
    }

    Vector<int> seed;
    image_paint_faces_at_uv(item.bm, item.offsets, uv_abs, seed);
    if (seed.is_empty()) {
      paint_2d_geometry_fill_item_discard(item);
      continue;
    }

    /* A 2D click only yields a UV. Recover the object-space point it maps to so mirroring
     * uses the same geometry the 3D viewport would. */
    const Mesh *mesh = id_cast<const Mesh *>(ob->data);
    if (mesh != nullptr && mesh->symmetry != 0) {
      BM_mesh_elem_table_ensure(item.bm, BM_FACE);
      BMFace *seed_face = BM_face_at_index(item.bm, seed[0]);
      float3 hit_position;
      if (seed_face != nullptr &&
          image_paint_uv_to_object_position(seed_face, item.offsets, uv_abs, hit_position))
      {
        image_paint_symmetry_mirror_faces(ob, item.bm, hit_position, mesh->symmetry, seed);
      }
    }

    paint_2d_geometry_fill_expand(item, scene, br, seed);
    if (item.faces.is_empty()) {
      paint_2d_geometry_fill_item_discard(item);
      continue;
    }

    paint_2d_geometry_fill_bucket_tiles(item);
    items.append(std::move(item));
  }

  if (items.is_empty()) {
    return;
  }

  paint_2d_geometry_fill_commit(C, color, br, ima, sima, items, false, invert);
}

/**
 * Hit the original mesh / Edit BMesh under the 3D cursor, not the evaluated mesh.
 * Face indices then match #BM_face_at_index used by 2D fill and selection expand.
 */
static bool paint_image_geometry_fill_raycast_orig_face(
    const bContext *C, Object *ob, const float mouse[2], int *r_face_index, float3 *r_hit_position)
{
  *r_face_index = -1;
  *r_hit_position = float3(0.0f);
  if (ob == nullptr || ob->type != OB_MESH) {
    return false;
  }

  const ARegion *region = CTX_wm_region(C);
  const View3D *v3d = CTX_wm_view3d(C);
  if (region == nullptr || v3d == nullptr) {
    return false;
  }

  Depsgraph *depsgraph = CTX_data_ensure_evaluated_depsgraph(C);
  float ray_start[3], ray_normal[3];
  if (!ED_view3d_win_to_ray_clipped(depsgraph, region, v3d, mouse, ray_start, ray_normal, true)) {
    return false;
  }

  float imat[4][4];
  if (!invert_m4_m4(imat, ob->object_to_world().ptr())) {
    return false;
  }
  float ray_start_ob[3], ray_normal_ob[3];
  mul_v3_m4v3(ray_start_ob, imat, ray_start);
  copy_v3_v3(ray_normal_ob, ray_normal);
  mul_mat3_m4_v3(imat, ray_normal_ob);
  if (normalize_v3(ray_normal_ob) == 0.0f) {
    return false;
  }

  if (ob->mode & OB_MODE_EDIT) {
    BMEditMesh *em = BKE_editmesh_from_object(ob);
    if (em == nullptr || em->bm == nullptr) {
      return false;
    }
    BM_mesh_elem_index_ensure(em->bm, BM_FACE);
    BMBVHTree *bmbvh = BKE_bmbvh_new_from_editmesh(em, BMBVH_RESPECT_HIDDEN, nullptr, false);
    if (bmbvh == nullptr) {
      return false;
    }
    float dist = BVH_RAYCAST_DIST_MAX;
    BMFace *f = BKE_bmbvh_ray_cast(
        bmbvh, ray_start_ob, ray_normal_ob, 0.0f, &dist, nullptr, nullptr);
    BKE_bmbvh_free(bmbvh);
    if (f == nullptr) {
      return false;
    }
    *r_face_index = BM_elem_index_get(f);
    /* `dist` holds the distance along the normalized ray at the hit. */
    *r_hit_position = float3(ray_start_ob) + float3(ray_normal_ob) * dist;
    return *r_face_index >= 0;
  }

  const Mesh *mesh = id_cast<const Mesh *>(ob->data);
  if (mesh == nullptr) {
    return false;
  }
  bke::BVHTreeFromMesh tree_data = mesh->bvh_corner_tris_no_hidden();
  if (tree_data.tree == nullptr) {
    return false;
  }

  BVHTreeRayHit hit{};
  hit.index = -1;
  hit.dist = BVH_RAYCAST_DIST_MAX;
  BLI_bvhtree_ray_cast(tree_data.tree,
                       ray_start_ob,
                       ray_normal_ob,
                       0.0f,
                       &hit,
                       tree_data.raycast_callback,
                       &tree_data);
  if (hit.index < 0) {
    return false;
  }
  const Span<int> tri_faces = mesh->corner_tri_faces();
  if (hit.index >= tri_faces.size()) {
    return false;
  }
  *r_face_index = tri_faces[hit.index];
  *r_hit_position = float3(hit.co);
  return *r_face_index >= 0;
}

/**
 * Objects Texture Fill should hit-test and fill against, given \a active_ob as the operator's
 * context object. In Sculpt Mode this mirrors #ed::sculpt_paint::sculpt_mode_objects -- every
 * mesh participating in the current multi-object edit scope, not just the active one, the same
 * object set brush strokes use (see #ed::sculpt_paint::paintable_mode_objects). Any other mode
 * keeps the historical single-object behavior: Texture/Image Paint has no equivalent
 * multi-object edit scope in this codebase.
 */
static Vector<Object *> texture_fill_target_objects(const bContext *C, Object *active_ob)
{
  if (active_ob == nullptr) {
    return {};
  }
  if (active_ob->type == OB_MESH && (active_ob->mode & OB_MODE_SCULPT)) {
    Depsgraph *depsgraph = CTX_data_depsgraph_pointer(C);
    ViewContext vc = ED_view3d_viewcontext_init(const_cast<bContext *>(C), depsgraph);
    Vector<Object *> objects = ed::sculpt_paint::sculpt_mode_objects(vc);
    objects.remove_if([](const Object *ob) { return ob->type != OB_MESH; });
    return objects;
  }
  return {active_ob};
}

/**
 * Multi-object variant of #paint_image_geometry_fill_raycast_orig_face: raycasts every object in
 * \a objects and keeps the closest hit by true world-space depth, so a click resolves to the
 * object actually under the cursor instead of always the active one (mirrors the world-depth
 * comparison #stroke_get_location_bvh_ex uses to pick the hit object across sculpt-mode objects).
 */
static bool paint_image_geometry_fill_raycast_orig_face_multi(const bContext *C,
                                                               const Span<Object *> objects,
                                                               const float mouse[2],
                                                               Object **r_hit_ob,
                                                               int *r_face_index,
                                                               float3 *r_hit_position)
{
  *r_hit_ob = nullptr;
  *r_face_index = -1;
  *r_hit_position = float3(0.0f);

  const ARegion *region = CTX_wm_region(C);
  const View3D *v3d = CTX_wm_view3d(C);
  Depsgraph *depsgraph = CTX_data_ensure_evaluated_depsgraph(C);
  float3 ray_start_world, ray_normal_world;
  if (region == nullptr || v3d == nullptr ||
      !ED_view3d_win_to_ray_clipped(
          depsgraph, region, v3d, mouse, ray_start_world, ray_normal_world, true))
  {
    return false;
  }

  float best_depth = std::numeric_limits<float>::max();
  for (Object *ob : objects) {
    int face_index;
    float3 hit_position;
    if (!paint_image_geometry_fill_raycast_orig_face(C, ob, mouse, &face_index, &hit_position)) {
      continue;
    }
    const float3 hit_world = math::transform_point(ob->object_to_world(), hit_position);
    const float depth = math::distance_squared(ray_start_world, hit_world);
    if (depth < best_depth) {
      best_depth = depth;
      *r_hit_ob = ob;
      *r_face_index = face_index;
      *r_hit_position = hit_position;
    }
  }
  return *r_hit_ob != nullptr;
}

static Image *paint_image_geometry_fill_canvas_image(const Scene *scene,
                                                     Object *ob,
                                                     const short mat_nr,
                                                     Main *bmain)
{
  PaintModeSettings &paint_mode = scene->toolsettings->paint_mode;
  if (paint_mode.layer_target_mode == PAINT_LAYER_TARGET_MASK) {
    /* The mask map belongs to the active layer, independent of the face's material slot. Only a
     * layered material has one; the Principled fallback would resolve the Base Color map. */
    if (!BKE_paint_material_face_matches_active_slot(*ob, mat_nr)) {
      return nullptr;
    }
    return ed::sculpt_paint::material::mask_target_image_ensure(bmain, *ob, paint_mode);
  }
  if (paint_mode.canvas_source == PAINT_CANVAS_SOURCE_IMAGE) {
    return paint_mode.canvas_image;
  }

  Material *ma = BKE_object_material_get(ob, short(mat_nr + 1));
  if (ma == nullptr) {
    ma = BKE_object_material_get(ob, ob->actcol);
  }
  if (ma != nullptr && BKE_paint_layers_is_layered(*ma)) {
    /* A Fill row takes no stroke: its slot carries the texture the user assigned, and the fill
     * must not write into it. A layered material with no active row has no stroke target either.
     * The Mask branch above served the row's base mask already, which is paintable whatever the
     * row lays. */
    const MaterialPaintLayer *row = BKE_paint_layers_active_layer_get(*ma);
    if (row == nullptr ||
        ed::sculpt_paint::material::paint_layers_row_takes_no_fill_stroke(row, paint_mode))
    {
      return nullptr;
    }
  }
  if (ma && ma->texpaintslot && ma->paint_active_slot < ma->tot_slots) {
    return ma->texpaintslot[ma->paint_active_slot].ima;
  }
  return nullptr;
}

static BMUVOffsets paint_image_geometry_fill_uv_offsets(BMesh *bm,
                                                        Object *ob,
                                                        const Scene *scene,
                                                        const short mat_nr)
{
  const PaintModeSettings &paint_mode = scene->toolsettings->paint_mode;
  if (paint_mode.canvas_source == PAINT_CANVAS_SOURCE_MATERIAL) {
    Material *ma = BKE_object_material_get(ob, short(mat_nr + 1));
    if (ma && ma->texpaintslot && ma->paint_active_slot < ma->tot_slots) {
      const char *uvname = ma->texpaintslot[ma->paint_active_slot].uvname;
      if (uvname && uvname[0]) {
        const int layer = CustomData_get_named_layer_index(&bm->ldata, CD_PROP_FLOAT2, uvname);
        if (layer != -1) {
          return BM_uv_map_offsets_from_layer(bm, layer);
        }
      }
    }
  }
  return image_paint_selection_uv_offsets_get(bm, ob, scene);
}

enum class FillSeedCulling {
  /** Do not cull seeds by facing (used by click and exact fills). */
  None,
  /** Cull seeds whose faces are turned away from the camera in world space (used by rect/gestures). */
  Rect,
};

enum class GeometryFillExpandMode {
  /** Follow `brush.fill_expand` (Face/Island/Mesh), the interactive fill behavior. */
  Brush,
  /** Fill exactly the supplied faces; used by the loop mode. */
  None,
};

/**
 * Expand \a seed against a caller-prepared \a item and rasterize the affected faces.
 * The item (and its BMesh) is owned by the caller: this function neither builds nor frees it,
 * so rect/seed entry points can build the BMesh once for seed collection and expansion.
 *
 * \a visible: optional occlusion filter from the box-selection entry points, applied to the
 * mirrored seed faces symmetry appends after the box was tested. The click entry point passes
 * null: its seed comes from a ray-cast that already hits the front-most face, and culling its
 * mirror by on-screen visibility would drop symmetry whenever the far side is turned away.
 *
 * \a cache, when given, supplies the per-stroke object entry: its BMesh, its material-target map
 * and the deferred GPU invalidation. Resolving a material's canvas image and UV layer walks the
 * material list and the BMesh's UV layers, which is wasted work when the same stroke fills the same
 * object again on the next dab.
 */
static bool paint_image_proj_geometry_fill_faces_impl(
    const bContext *C,
    const float color[3],
    Brush *br,
    Object *ob,
    ImagePaintUVObjectFaces &item,
    const Span<int> seed,
    const bool invert,
    const GeometryFillExpandMode expand_mode,
    const FillSeedCulling seed_culling = FillSeedCulling::None,
    const ImagePaintGeometryFillVisibleFaces *visible = nullptr,
    ImagePaintGeometryFillStrokeCache *cache = nullptr)
{
  if (br == nullptr || ob == nullptr || item.bm == nullptr || seed.is_empty()) {
    return false;
  }

  BM_mesh_elem_table_ensure(item.bm, BM_FACE);
  /* The item may live for the whole stroke (see #ImagePaintGeometryFillStrokeCache) and expansion
   * appends to it, so each fill starts from an empty face set rather than from the previous dab's. */
  item.faces.clear();
  item.tile_faces.clear();
  /* Back-face culling: only gesture/rect fills cull seeds by facing (#FillSeedCulling::Rect).
   * Clicks come from a ray-cast that already hit the visible surface; loop/exact fills are
   * topology-driven. Tested in world space so scaling cannot flip the result. */
  float3 view_pos_world, view_dir_world;
  bool is_ortho = false;
  bool have_view = false;
  if (seed_culling == FillSeedCulling::Rect && CTX_wm_region(C) != nullptr) {
    if (RegionView3D *rv3d = CTX_wm_region_view3d(C)) {
      paint_image_geometry_fill_view_vectors_world(
          *rv3d, view_pos_world, view_dir_world, is_ortho);
      have_view = true;
    }
  }

  VectorSet<int> valid_seed;
  valid_seed.reserve(seed.size());
  const float3x3 normalmatrix = paint_image_geometry_fill_normal_matrix(*ob);
  for (const int face_index : seed) {
    if (face_index < 0 || face_index >= item.bm->totface) {
      continue;
    }
    BMFace *efa = BM_face_at_index(item.bm, face_index);
    if (efa == nullptr || BM_elem_flag_test(efa, BM_ELEM_HIDDEN)) {
      continue;
    }
    if (seed_culling == FillSeedCulling::Rect && have_view &&
        !paint_image_geometry_fill_face_facing_view(
            *ob, normalmatrix, efa, view_pos_world, view_dir_world, is_ortho))
    {
      continue;
    }
    if (visible != nullptr && !visible->contains(ob, face_index)) {
      continue;
    }
    valid_seed.add(face_index);
  }
  if (valid_seed.is_empty()) {
    return false;
  }

  Scene *scene = CTX_data_scene(C);
  /* Both the canvas image and the UV layer follow the face's material slot, so one lookup per
   * material replaces the per-face calls that dominated large fills. */
  Map<short, FillMaterialTarget> local_material_targets;
  Map<short, FillMaterialTarget> &material_targets =
      cache != nullptr ? cache->entry_for(ob).material_targets : local_material_targets;
  const auto material_target_get = [&](const short mat_nr) -> const FillMaterialTarget & {
    return material_targets.lookup_or_add_cb(mat_nr, [&] {
      FillMaterialTarget target;
      target.image = paint_image_geometry_fill_canvas_image(
          scene, ob, mat_nr, CTX_data_main(C));
      target.offsets = paint_image_geometry_fill_uv_offsets(item.bm, ob, scene, mat_nr);
      return target;
    });
  };

  VectorSet<int> fill_faces;
  if (expand_mode == GeometryFillExpandMode::None) {
    fill_faces.add_multiple(valid_seed);
  }
  else if (br->fill_expand == IMAGE_PAINT_SELECT_EXPAND_ISLAND) {
    /* UV islands differ per material's UV layer, so expand runs once per material. */
    Vector<ImagePaintGeometryFillSeedGroup> seed_groups;
    Map<short, int> seed_group_by_mat;
    for (const int face_index : valid_seed) {
      BMFace *efa = BM_face_at_index(item.bm, face_index);
      const BMUVOffsets offsets = material_target_get(efa->mat_nr).offsets;
      if (offsets.uv < 0) {
        continue;
      }

      const int *group_index_ptr = seed_group_by_mat.lookup_ptr(efa->mat_nr);
      const int group_index = (group_index_ptr != nullptr) ?
                                  *group_index_ptr :
                                  int(seed_groups.append_and_get_index_as());
      if (group_index_ptr == nullptr) {
        seed_group_by_mat.add(efa->mat_nr, group_index);
        seed_groups[group_index].offsets = offsets;
      }
      seed_groups[group_index].faces.append(face_index);
    }

    for (const ImagePaintGeometryFillSeedGroup &group : seed_groups) {
      ImagePaintUVObjectFaces expanded_item;
      expanded_item.bm = item.bm;
      expanded_item.offsets = group.offsets;
      paint_2d_geometry_fill_expand(expanded_item, scene, br, group.faces);
      fill_faces.add_multiple(expanded_item.faces);
    }
  }
  else {
    paint_2d_geometry_fill_expand(item, scene, br, valid_seed);
    fill_faces.add_multiple(item.faces);
  }
  /* Face selection masking (#Mesh.editflag & #ME_EDIT_PAINT_FACE_SEL): only an active selection
   * restricts the fill -- including the UV-island / mesh-connected expansion and the symmetric
   * mirror seeds -- to the selected faces. Disabled or enabled-but-empty imposes no restriction. */
  const Mesh &fill_mesh = *id_cast<const Mesh *>(ob->data);
  VArraySpan<bool> face_select_poly;
  if (ed::sculpt_paint::face_selection_state(fill_mesh) ==
      ed::sculpt_paint::FaceSelectionState::Active)
  {
    face_select_poly = *fill_mesh.attributes().lookup<bool>(".select_poly",
                                                            bke::AttrDomain::Face);
  }
  if (!face_select_poly.is_empty()) {
    fill_faces.remove_if(
        [&](const int face_index) { return !face_select_poly[face_index]; });
  }
  if (fill_faces.is_empty()) {
    return false;
  }

  Vector<ImagePaintGeometryFillTargetGroup> target_groups;
  Map<short, int> target_group_by_mat;
  for (const int face_index : fill_faces) {
    BMFace *efa = BM_face_at_index(item.bm, face_index);
    const FillMaterialTarget &target = material_target_get(efa->mat_nr);
    if (target.image == nullptr || target.offsets.uv < 0) {
      continue;
    }

    const int *group_index_ptr = target_group_by_mat.lookup_ptr(efa->mat_nr);
    const int group_index = (group_index_ptr != nullptr) ?
                                *group_index_ptr :
                                int(target_groups.append_and_get_index_as());
    if (group_index_ptr == nullptr) {
      target_group_by_mat.add(efa->mat_nr, group_index);
      target_groups[group_index].image = target.image;
      target_groups[group_index].offsets = target.offsets;
    }
    target_groups[group_index].faces.append(face_index);
  }

  bool did_fill = false;
  for (ImagePaintGeometryFillTargetGroup &group : target_groups) {
    ImagePaintUVObjectFaces target_item;
    target_item.object = ob;
    target_item.bm = item.bm;
    target_item.offsets = group.offsets;
    target_item.faces = std::move(group.faces);
    paint_2d_geometry_fill_bucket_tiles(target_item);

    Vector<ImagePaintUVObjectFaces> target_items;
    target_items.append(std::move(target_item));
    did_fill |= paint_2d_geometry_fill_commit(
        C, color, br, group.image, nullptr, target_items, true, invert, cache);
  }

  return did_fill;
}

bool paint_image_proj_geometry_fill_faces(const bContext *C,
                                          const float color[3],
                                          Brush *br,
                                          Object *ob,
                                          const Span<int> seed,
                                          const bool invert)
{
  if (br == nullptr || ob == nullptr) {
    return false;
  }

  ImagePaintUVObjectFaces item;
  if (!paint_2d_geometry_fill_init_bm(ob, item)) {
    return false;
  }
  const bool did_fill = paint_image_proj_geometry_fill_faces_impl(
      C, color, br, ob, item, seed, invert, GeometryFillExpandMode::Brush);
  paint_2d_geometry_fill_item_discard(item);
  return did_fill;
}

bool paint_image_proj_geometry_fill_faces_exact(const bContext *C,
                                                const float color[3],
                                                Brush *br,
                                                Object *ob,
                                                const Span<int> faces,
                                                const bool invert)
{
  if (br == nullptr || ob == nullptr) {
    return false;
  }

  ImagePaintUVObjectFaces item;
  if (!paint_2d_geometry_fill_init_bm(ob, item)) {
    return false;
  }
  const bool did_fill = paint_image_proj_geometry_fill_faces_impl(
      C, color, br, ob, item, faces, invert, GeometryFillExpandMode::None);
  paint_2d_geometry_fill_item_discard(item);
  return did_fill;
}

static bool paint_image_geometry_fill_polygon_intersects_rect(const Span<float2> coords,
                                                              const rctf &rect)
{
  static_assert(sizeof(float2) == sizeof(float[2]),
                "The reinterpret_cast below assumes float2 lays out as float[2]");
  if (coords.is_empty()) {
    return false;
  }

  for (const float2 &co : coords) {
    if (BLI_rctf_isect_pt_v(&rect, co)) {
      return true;
    }
  }

  for (const int i : coords.index_range()) {
    if (BLI_rctf_isect_segment(&rect, coords[i], coords[(i + 1) % coords.size()])) {
      return true;
    }
  }

  const float rect_corners[4][2] = {{rect.xmin, rect.ymin},
                                    {rect.xmax, rect.ymin},
                                    {rect.xmax, rect.ymax},
                                    {rect.xmin, rect.ymax}};
  for (const float *corner : rect_corners) {
    if (isect_point_poly_v2(
            corner, reinterpret_cast<const float (*)[2]>(coords.data()), uint(coords.size())))
    {
      return true;
    }
  }
  return false;
}

static bool paint_image_geometry_fill_face_intersects_rect(BMFace *efa,
                                                           const ARegion *region,
                                                           const rctf &rect)
{
  Vector<float2> screen_coords;
  screen_coords.reserve(efa->len);
  BMIter iter;
  BMLoop *loop;
  BM_ITER_ELEM (loop, &iter, efa, BM_LOOPS_OF_FACE) {
    float screen_co[2];
    if (ED_view3d_project_float_object(
            region, loop->v->co, screen_co, V3D_PROJ_TEST_CLIP_DEFAULT) != V3D_PROJ_RET_OK)
    {
      return false;
    }
    screen_coords.append(float2(screen_co));
  }

  return paint_image_geometry_fill_polygon_intersects_rect(screen_coords, rect);
}


static bool paint_image_proj_geometry_fill_rect_object(
    const bContext *C,
    const float color[3],
    Brush *br,
    Object *ob,
    const ARegion &region,
    RegionView3D &rv3d,
    const rctf &rectf,
    const ImagePaintGeometryFillVisibleFaces &visible,
    const bool invert)
{
  if (ob == nullptr || ob->type != OB_MESH) {
    return false;
  }

  ImagePaintUVObjectFaces item;
  if (!paint_2d_geometry_fill_init_bm(ob, item)) {
    return false;
  }

  /* Screen projection deliberately uses original mesh coordinates. Evaluated mesh faces cannot
   * supply fill seeds because modifiers may have changed their indexing. */
  ED_view3d_init_mats_rv3d(ob, &rv3d);
  float3 view_pos_world, view_dir_world;
  bool is_ortho;
  paint_image_geometry_fill_view_vectors_world(rv3d, view_pos_world, view_dir_world, is_ortho);
  const float3x3 normalmatrix = paint_image_geometry_fill_normal_matrix(*ob);

  Vector<int> seed;
  BMIter fiter;
  BMFace *efa;
  int face_index;
  BM_ITER_MESH_INDEX (efa, &fiter, item.bm, BM_FACES_OF_MESH, face_index) {
    if (!BM_elem_flag_test(efa, BM_ELEM_HIDDEN) && visible.contains(ob, face_index) &&
        paint_image_geometry_fill_face_facing_view(
            *ob, normalmatrix, efa, view_pos_world, view_dir_world, is_ortho) &&
        paint_image_geometry_fill_face_intersects_rect(efa, &region, rectf))
    {
      seed.append(face_index);
    }
  }
  if (const Mesh *mesh = id_cast<const Mesh *>(ob->data)) {
    paint_image_geometry_fill_seed_add_symmetry(ob, item.bm, *mesh, seed);
  }
  const bool did_fill = paint_image_proj_geometry_fill_faces_impl(
      C, color, br, ob, item, seed, invert, GeometryFillExpandMode::Brush, FillSeedCulling::Rect, &visible);
  paint_2d_geometry_fill_item_discard(item);
  return did_fill;
}

static bool paint_image_proj_geometry_fill_rect_impl(const bContext *C,
                                                     const float color[3],
                                                     Brush *br,
                                                     Object *ob,
                                                     const rcti &rect,
                                                     const bool invert)
{
  if (br == nullptr || ob == nullptr || ob->type != OB_MESH) {
    return false;
  }
  const ARegion *region = CTX_wm_region(C);
  RegionView3D *rv3d = CTX_wm_region_view3d(C);
  if (region == nullptr || rv3d == nullptr) {
    return false;
  }

  rctf rectf;
  BLI_rctf_rcti_copy(&rectf, &rect);

  /* Multi-object Sculpt Mode: fill on every participating object whose faces intersect the box,
   * not just \a ob (the active object). See #texture_fill_target_objects. All targets share one
   * occlusion context (see #paint_image_geometry_fill_visible_faces_build) so a face hidden
   * behind ANOTHER participating object is excluded exactly like one hidden behind nearer
   * geometry of its own mesh. */
  const Vector<Object *> objects = texture_fill_target_objects(C, ob);
  ImagePaintGeometryFillVisibleFaces visible;
  paint_image_geometry_fill_visible_faces_build(C, objects, visible);

  bool did_fill = false;
  for (Object *target_ob : objects) {
    did_fill |= paint_image_proj_geometry_fill_rect_object(
        C, color, br, target_ob, *region, *rv3d, rectf, visible, invert);
  }
  return did_fill;
}

bool paint_image_proj_geometry_fill_rect(const bContext *C,
                                         const float color[3],
                                         Brush *br,
                                         Object *ob,
                                         const rcti &rect,
                                         const bool invert)
{
  return paint_image_proj_geometry_fill_rect_impl(C, color, br, ob, rect, invert);
}

bool paint_image_proj_geometry_fill(const bContext *C,
                                    const float color[3],
                                    Brush *br,
                                    Object *ob,
                                    const float mouse[2],
                                    const bool invert,
                                    ImagePaintGeometryFillStrokeCache *cache)
{
  if (br == nullptr || ob == nullptr) {
    return false;
  }

  /* Multi-object Sculpt Mode: resolve which participating object is actually under the cursor
   * instead of always filling on \a ob (the active object). See #texture_fill_target_objects. */
  const Vector<Object *> objects = texture_fill_target_objects(C, ob);
  int face_index = -1;
  float3 hit_position;
  if (!paint_image_geometry_fill_raycast_orig_face_multi(
          C, objects, mouse, &ob, &face_index, &hit_position))
  {
    return false;
  }

  /* Without a stroke cache the BMesh lives for this one call; with one it lives for the whole
   * stroke, so a line of dabs converts each object's mesh once (see
   * #ImagePaintGeometryFillStrokeCache). */
  ImagePaintUVObjectFaces local_item;
  ImagePaintUVObjectFaces *item = &local_item;
  if (cache != nullptr) {
    ImagePaintGeometryFillStrokeCache::ObjectEntry &entry = cache->entry_for(ob);
    if (!entry.item_ready) {
      if (!paint_2d_geometry_fill_init_bm(ob, entry.item)) {
        return false;
      }
      entry.item_ready = true;
    }
    item = &entry.item;
  }
  else if (!paint_2d_geometry_fill_init_bm(ob, local_item)) {
    return false;
  }

  Vector<int> seed;
  seed.append(face_index);
  /* Mirrored faces join the seed set, so expand and rasterization stay symmetry-agnostic. */
  if (const Mesh *mesh = id_cast<const Mesh *>(ob->data)) {
    BM_mesh_elem_table_ensure(item->bm, BM_FACE);
    image_paint_symmetry_mirror_faces(ob, item->bm, hit_position, mesh->symmetry, seed);
  }
  const bool did_fill = paint_image_proj_geometry_fill_faces_impl(C,
                                                                  color,
                                                                  br,
                                                                  ob,
                                                                  *item,
                                                                  seed,
                                                                  invert,
                                                                  GeometryFillExpandMode::Brush,
                                                                  FillSeedCulling::None,
                                                                  nullptr,
                                                                  cache);
  paint_2d_geometry_fill_item_discard(local_item);
  return did_fill;
}

static bool paint_image_2d_geometry_fill_rect_impl(const bContext *C,
                                                   const float color[3],
                                                   Brush *br,
                                                   const rcti &rect,
                                                   const bool invert)
{
  SpaceImage *sima = CTX_wm_space_image(C);
  ARegion *region = CTX_wm_region(C);
  Scene *scene = CTX_data_scene(C);
  /* The displayed image still identifies the participating canvas objects even when Mask mode
   * redirects the write to the layer's mask map. */
  if (sima == nullptr || sima->image == nullptr || region == nullptr || br == nullptr) {
    return false;
  }
  /* Mask mode writes the active layer's mask map, never the canvas image currently displayed. */
  const bool mask_mode = paint_image_fill_mask_mode_get(C);
  Image *target_image = mask_mode ? paint_image_fill_mask_image_get(C) : sima->image;
  if (target_image == nullptr) {
    return false;
  }
  if (!mask_mode &&
      BKE_paint_material_composite_canvas_image_is(*CTX_data_main(C), *target_image))
  {
    /* A material with no map has no target for this fill; the displayed stand-in is not one. */
    return false;
  }

  rctf uv_rect;
  const float region_points[2][2] = {{float(rect.xmin), float(rect.ymin)},
                                     {float(rect.xmax), float(rect.ymax)}};
  ui::view2d_region_to_view(
      &region->v2d, region_points[0][0], region_points[0][1], &uv_rect.xmin, &uv_rect.ymin);
  ui::view2d_region_to_view(
      &region->v2d, region_points[1][0], region_points[1][1], &uv_rect.xmax, &uv_rect.ymax);
  if (uv_rect.xmin > uv_rect.xmax) {
    std::swap(uv_rect.xmin, uv_rect.xmax);
  }
  if (uv_rect.ymin > uv_rect.ymax) {
    std::swap(uv_rect.ymin, uv_rect.ymax);
  }

  Vector<ImagePaintUVObjectFaces> items;
  for (Object *ob : image_paint_selection_canvas_objects_get(
           C, sima->image, ImagePaintCanvasPurpose::Fill))
  {
    ImagePaintUVObjectFaces item;
    if (!paint_2d_geometry_fill_init_bm(ob, item)) {
      continue;
    }
    item.offsets = image_paint_selection_uv_offsets_get(item.bm, ob, scene);
    if (item.offsets.uv < 0) {
      paint_2d_geometry_fill_item_discard(item);
      continue;
    }
    Vector<int> seed;
    BMIter fiter;
    BMFace *efa;
    int face_index;
    BM_ITER_MESH_INDEX (efa, &fiter, item.bm, BM_FACES_OF_MESH, face_index) {
      if (BM_elem_flag_test(efa, BM_ELEM_HIDDEN)) {
        continue;
      }
      if (mask_mode && !BKE_paint_material_face_matches_active_slot(*ob, efa->mat_nr)) {
        continue;
      }
      Vector<float2> uv_coords;
      uv_coords.reserve(efa->len);
      BMIter liter;
      BMLoop *loop;
      BM_ITER_ELEM (loop, &liter, efa, BM_LOOPS_OF_FACE) {
        uv_coords.append(float2(BM_ELEM_CD_GET_FLOAT_P(loop, item.offsets.uv)));
      }
      if (paint_image_geometry_fill_polygon_intersects_rect(uv_coords, uv_rect)) {
        seed.append(face_index);
      }
    }
    if (seed.is_empty()) {
      paint_2d_geometry_fill_item_discard(item);
      continue;
    }

    if (const Mesh *mesh = id_cast<const Mesh *>(ob->data)) {
      paint_image_geometry_fill_seed_add_symmetry_uv(ob, item.bm, *mesh, item.offsets, seed);
    }

    paint_2d_geometry_fill_expand(item, scene, br, seed);
    if (item.faces.is_empty()) {
      paint_2d_geometry_fill_item_discard(item);
      continue;
    }
    paint_2d_geometry_fill_bucket_tiles(item);
    items.append(std::move(item));
  }

  if (items.is_empty()) {
    return false;
  }
  const bool did_fill = paint_2d_geometry_fill_commit(
      C, color, br, target_image, sima, items, false, invert);
  /* Every item owns a BMesh built from the original mesh outside Edit Mode. */
  for (ImagePaintUVObjectFaces &item : items) {
    paint_2d_geometry_fill_item_discard(item);
  }
  return did_fill;
}

bool paint_image_2d_geometry_fill_rect(
    const bContext *C, const float color[3], Brush *br, const rcti &rect, const bool invert)
{
  return paint_image_2d_geometry_fill_rect_impl(C, color, br, rect, invert);
}

/* -------------------------------------------------------------------- */
/** \name Loop fill topology and exact-fill API
 * \{ */

bool paint_image_fill_topology_init(Object *ob, ImagePaintUVObjectFaces &r_item)
{
  return paint_2d_geometry_fill_init_bm(ob, r_item);
}

void paint_image_fill_topology_free(ImagePaintUVObjectFaces &item)
{
  paint_2d_geometry_fill_item_discard(item);
}

void paint_image_fill_topology_set_uv_layers(const bContext *C, ImagePaintUVObjectFaces &item)
{
  const Scene *scene = CTX_data_scene(C);
  if (item.bm == nullptr || item.object == nullptr || scene == nullptr) {
    return;
  }
  item.offsets = image_paint_selection_uv_offsets_get(item.bm, item.object, scene);
}

bool paint_image_2d_geometry_fill_faces_exact(const bContext *C,
                                              const float color[3],
                                              Brush *br,
                                              Object *ob,
                                              const Span<int> faces,
                                              const bool invert)
{
  SpaceImage *sima = CTX_wm_space_image(C);
  ARegion *region = CTX_wm_region(C);
  Scene *scene = CTX_data_scene(C);
  if (sima == nullptr || sima->image == nullptr || region == nullptr || br == nullptr ||
      ob == nullptr)
  {
    return false;
  }

  const bool mask_mode = paint_image_fill_mask_mode_get(C);
  Image *target_image = mask_mode ? paint_image_fill_mask_image_get(C) : sima->image;
  if (target_image == nullptr) {
    return false;
  }
  if (!mask_mode &&
      BKE_paint_material_composite_canvas_image_is(*CTX_data_main(C), *target_image))
  {
    /* A material with no map has no target for this fill; the displayed stand-in is not one. */
    return false;
  }

  ImagePaintUVObjectFaces item;
  if (!paint_2d_geometry_fill_init_bm(ob, item)) {
    return false;
  }
  item.offsets = image_paint_selection_uv_offsets_get(item.bm, ob, scene);
  if (item.offsets.uv < 0) {
    paint_2d_geometry_fill_item_discard(item);
    return false;
  }

  BM_mesh_elem_table_ensure(item.bm, BM_FACE);
  VectorSet<int> unique_faces;
  unique_faces.reserve(faces.size());
  item.faces.reserve(faces.size());
  for (const int face_index : faces) {
    if (face_index < 0 || face_index >= item.bm->totface) {
      continue;
    }
    BMFace *efa = BM_face_at_index(item.bm, face_index);
    if (efa == nullptr || BM_elem_flag_test(efa, BM_ELEM_HIDDEN)) {
      continue;
    }
    if (mask_mode && !BKE_paint_material_face_matches_active_slot(*ob, efa->mat_nr)) {
      continue;
    }
    if (unique_faces.add(face_index)) {
      item.faces.append(face_index);
    }
  }
  if (item.faces.is_empty()) {
    paint_2d_geometry_fill_item_discard(item);
    return false;
  }

  paint_2d_geometry_fill_bucket_tiles(item);
  Vector<ImagePaintUVObjectFaces> items;
  items.append(std::move(item));
  return paint_2d_geometry_fill_commit(
      C, color, br, target_image, sima, items, false, invert);
}

static BMWDelimitFlag paint_fill_walker_delimit(const PaintFillLoopKind kind,
                                                const PaintFillDelimit delimit)
{
  const uint8_t bits = uint8_t(delimit);
  BMWDelimitFlag flags = BMW_DELIMIT_NONE;
  if (bits & uint8_t(PaintFillDelimit::Seam)) {
    flags |= BMW_DELIMIT_EDGE_MARK_SEAM;
  }
  if (bits & uint8_t(PaintFillDelimit::Sharp)) {
    flags |= BMW_DELIMIT_EDGE_MARK_SHARP;
  }
  /* The edge-loop walker has no material delimiter; faces on both materials are still filled
   * into their own per-material canvas, so crossing a material boundary is harmless there. */
  if (kind != PaintFillLoopKind::EdgeLoop &&
      (bits & uint8_t(PaintFillDelimit::Material)))
  {
    flags |= BMW_DELIMIT_FACE_MARK_MATERIAL;
  }
  if (bits & uint8_t(PaintFillDelimit::Ngons)) {
    if (kind == PaintFillLoopKind::EdgeLoop) {
      flags |= BMW_DELIMIT_EDGE_LOOP_NGONS;
    }
    else if (kind == PaintFillLoopKind::EdgeRing) {
      flags |= BMW_DELIMIT_EDGE_RING_NGONS;
    }
  }
  if (kind == PaintFillLoopKind::EdgeLoop) {
    flags |= BMW_DELIMIT_EDGE_LOOP_OUTER_CORNERS;
  }
  return flags;
}

bool paint_image_fill_walk_loop(ImagePaintUVObjectFaces &item,
                                const int edge_index,
                                const PaintFillLoopKind kind,
                                const PaintFillDelimit delimit,
                                ImagePaintFillLoop &r_loop)
{
  r_loop.edge_indices.clear();
  r_loop.face_indices.clear();
  r_loop.closed = false;
  if (item.bm == nullptr || edge_index < 0 || edge_index >= item.bm->totedge) {
    return false;
  }

  BM_mesh_elem_table_ensure(item.bm, BM_EDGE | BM_FACE | BM_VERT);
  BM_mesh_elem_index_ensure(item.bm, BM_EDGE | BM_FACE | BM_VERT);
  BMEdge *seed = BM_edge_at_index(item.bm, edge_index);
  if (seed == nullptr || BM_elem_flag_test(seed, BM_ELEM_HIDDEN)) {
    return false;
  }

  int walker_type = BMW_EDGELOOP;
  BMWDelimitFlag walker_delimit = paint_fill_walker_delimit(kind, delimit);
  char element_type = BM_EDGE;

  switch (kind) {
    case PaintFillLoopKind::EdgeLoop:
      if (BM_edge_face_count_is_over(seed, 2)) {
        walker_type = BMW_EDGELOOP_NONMANIFOLD;
        walker_delimit = BMW_DELIMIT_NONE;
      }
      break;
    case PaintFillLoopKind::EdgeRing:
      walker_type = BMW_EDGERING;
      break;
    case PaintFillLoopKind::FaceLoop:
      walker_type = BMW_FACELOOP;
      element_type = BM_FACE;
      break;
    case PaintFillLoopKind::Boundary:
      walker_type = BMW_EDGEBOUNDARY;
      walker_delimit = BMW_DELIMIT_NONE;
      break;
  }

  BMWalker walker;
  BMW_init(&walker,
           item.bm,
           walker_type,
           BMW_MASK_NOP,
           BMW_MASK_NOP,
           BMW_MASK_NOP,
           BMW_FLAG_TEST_HIDDEN,
           BMW_NIL_LAY,
           walker_delimit);

  VectorSet<int> edge_set;
  VectorSet<int> face_set;
  Set<BMVert *> loop_verts;

  if (element_type == BM_EDGE) {
    for (BMEdge *e = static_cast<BMEdge *>(BMW_begin(&walker, seed)); e;
         e = static_cast<BMEdge *>(BMW_step(&walker)))
    {
      if (BM_elem_flag_test(e, BM_ELEM_HIDDEN)) {
        continue;
      }
      const int edge_i = BM_elem_index_get(e);
      if (edge_i >= 0 && edge_set.add(edge_i)) {
        r_loop.edge_indices.append(edge_i);
      }
      loop_verts.add(e->v1);
      loop_verts.add(e->v2);

      BMIter liter;
      BMLoop *l;
      BM_ITER_ELEM (l, &liter, e, BM_LOOPS_OF_EDGE) {
        BMFace *f = l->f;
        if (BM_elem_flag_test(f, BM_ELEM_HIDDEN)) {
          continue;
        }
        const int face_i = BM_elem_index_get(f);
        if (face_i >= 0) {
          face_set.add(face_i);
        }
      }
    }
  }
  else {
    for (BMFace *f = static_cast<BMFace *>(BMW_begin(&walker, seed)); f;
         f = static_cast<BMFace *>(BMW_step(&walker)))
    {
      if (BM_elem_flag_test(f, BM_ELEM_HIDDEN)) {
        continue;
      }
      const int face_i = BM_elem_index_get(f);
      if (face_i >= 0 && face_set.add(face_i)) {
        r_loop.face_indices.append(face_i);
      }
    }
  }
  BMW_end(&walker);

  if (!face_set.is_empty()) {
    for (const int face_i : face_set) {
      if (kind == PaintFillLoopKind::FaceLoop) {
        /* FaceLoop already appended the walked faces in order. */
        continue;
      }
      r_loop.face_indices.append(face_i);
    }
  }

  if (element_type == BM_EDGE && !r_loop.edge_indices.is_empty()) {
    r_loop.closed = loop_verts.size() == r_loop.edge_indices.size();
  }
  return !r_loop.edge_indices.is_empty() || !r_loop.face_indices.is_empty();
}

/** Normalized direction a -> b, false for a degenerate (zero-length) edge. */
static bool paint_fill_edge_dir_get(const float a[2], const float b[2], float2 &r_dir)
{
  const float2 delta(b[0] - a[0], b[1] - a[1]);
  const float len_sq = math::dot(delta, delta);
  if (len_sq <= 0.0f) {
    return false;
  }
  r_dir = delta / sqrtf(len_sq);
  return true;
}

bool paint_image_fill_pick_face(const bContext *C,
                                const float mouse[2],
                                const Span<Object *> objects,
                                ImagePaintFillPick &r_pick)
{
  r_pick = ImagePaintFillPick{};
  Object *hit_ob = nullptr;
  int hit_face = -1;
  float3 hit_location;
  if (!paint_image_geometry_fill_raycast_orig_face_multi(
          C, objects, mouse, &hit_ob, &hit_face, &hit_location))
  {
    return false;
  }
  r_pick.object = hit_ob;
  r_pick.face_index = hit_face;
  r_pick.location = hit_location;
  return true;
}

bool paint_image_fill_pick_edge_from_item(const bContext *C,
                                          ImagePaintUVObjectFaces &item,
                                          const int face_index,
                                          const float mouse[2],
                                          ImagePaintFillPick &r_pick,
                                          const float2 *parallel_to)
{
  r_pick = ImagePaintFillPick{};
  Object *ob = item.object;
  const ARegion *region = CTX_wm_region(C);
  RegionView3D *rv3d = CTX_wm_region_view3d(C);
  if (region == nullptr || rv3d == nullptr || item.bm == nullptr || ob == nullptr) {
    return false;
  }

  BM_mesh_elem_table_ensure(item.bm, BM_FACE | BM_EDGE);
  BM_mesh_elem_index_ensure(item.bm, BM_FACE | BM_EDGE);

  if (face_index < 0 || face_index >= item.bm->totface) {
    return false;
  }
  BMFace *seed_face = BM_face_at_index(item.bm, face_index);
  if (seed_face == nullptr) {
    return false;
  }

  ED_view3d_init_mats_rv3d(ob, rv3d);
  const float select_dist = ED_view3d_select_dist_px();
  bool found = false;
  float best_dist_sq = FLT_MAX;
  BMIter eiter;
  BMEdge *e;
  BM_ITER_ELEM (e, &eiter, seed_face, BM_EDGES_OF_FACE) {
    float a[2], b[2];
    if (ED_view3d_project_float_object(region, e->v1->co, a, V3D_PROJ_TEST_NOP) !=
            V3D_PROJ_RET_OK ||
        ED_view3d_project_float_object(region, e->v2->co, b, V3D_PROJ_TEST_NOP) !=
            V3D_PROJ_RET_OK)
    {
      continue;
    }
    float2 edge_dir;
    if (!paint_fill_edge_dir_get(a, b, edge_dir)) {
      continue;
    }
    if (parallel_to != nullptr &&
        fabsf(math::dot(*parallel_to, edge_dir)) < PAINT_FILL_PARALLEL_DOT_MIN)
    {
      continue;
    }
    const float dist_sq = dist_squared_to_line_segment_v2(mouse, a, b);
    if (!found || dist_sq < best_dist_sq) {
      found = true;
      best_dist_sq = dist_sq;
      r_pick.edge_dir = edge_dir;
      r_pick.object = ob;
      r_pick.edge_index = BM_elem_index_get(e);
      r_pick.face_index = face_index;
      r_pick.location = float3((e->v1->co[0] + e->v2->co[0]) * 0.5f,
                               (e->v1->co[1] + e->v2->co[1]) * 0.5f,
                               (e->v1->co[2] + e->v2->co[2]) * 0.5f);
    }
  }

  if (found) {
    if (best_dist_sq > (select_dist * 1.5f) * (select_dist * 1.5f)) {
      return false;
    }
    r_pick.distance_px = sqrtf(best_dist_sq);
  }
  return found;
}

bool paint_image_fill_pick_edge(const bContext *C,
                                const float mouse[2],
                                const Span<Object *> objects,
                                ImagePaintFillPick &r_pick)
{
  ImagePaintFillPick face_pick;
  if (!paint_image_fill_pick_face(C, mouse, objects, face_pick)) {
    return false;
  }

  ImagePaintUVObjectFaces item;
  if (!paint_2d_geometry_fill_init_bm(face_pick.object, item)) {
    return false;
  }
  const bool found = paint_image_fill_pick_edge_from_item(
      C, item, face_pick.face_index, mouse, r_pick);
  paint_2d_geometry_fill_item_discard(item);
  if (!found) {
    return false;
  }
  r_pick.location = face_pick.location;
  return r_pick.edge_index >= 0;
}

bool paint_image_fill_pick_edge_from_item_uv(const bContext *C,
                                             ImagePaintUVObjectFaces &item,
                                             const float mouse[2],
                                             ImagePaintFillPick &r_pick,
                                             const float2 *parallel_to)
{
  r_pick = ImagePaintFillPick{};
  ARegion *region = CTX_wm_region(C);
  if (region == nullptr || item.bm == nullptr || item.object == nullptr ||
      item.offsets.uv < 0)
  {
    return false;
  }

  float mouse_uv[2];
  ui::view2d_region_to_view(&region->v2d, mouse[0], mouse[1], &mouse_uv[0], &mouse_uv[1]);
  r_pick.uv = float2(mouse_uv);
  r_pick.object = item.object;

  BM_mesh_elem_table_ensure(item.bm, BM_FACE | BM_EDGE);
  BM_mesh_elem_index_ensure(item.bm, BM_FACE | BM_EDGE);

  Vector<int> hit_faces;
  image_paint_faces_at_uv(item.bm, item.offsets, float2(mouse_uv), hit_faces);
  if (hit_faces.is_empty()) {
    return false;
  }

  const float select_dist = ED_view3d_select_dist_px();
  bool found = false;
  float best_dist_sq = FLT_MAX;

  for (const int face_index : hit_faces) {
    BMFace *efa = BM_face_at_index(item.bm, face_index);
    if (efa == nullptr) {
      continue;
    }
    BMIter eiter;
    BMEdge *e;
    BM_ITER_ELEM (e, &eiter, efa, BM_EDGES_OF_FACE) {
      if (BM_elem_flag_test(e, BM_ELEM_HIDDEN) || e->l == nullptr) {
        continue;
      }
      const float *uv_a = BM_ELEM_CD_GET_FLOAT_P(e->l, item.offsets.uv);
      const float *uv_b = BM_ELEM_CD_GET_FLOAT_P(e->l->next, item.offsets.uv);
      float a[2], b[2];
      ui::view2d_view_to_region_fl(&region->v2d, uv_a[0], uv_a[1], &a[0], &a[1]);
      ui::view2d_view_to_region_fl(&region->v2d, uv_b[0], uv_b[1], &b[0], &b[1]);
      float2 edge_dir;
      if (!paint_fill_edge_dir_get(a, b, edge_dir)) {
        continue;
      }
      if (parallel_to != nullptr &&
          fabsf(math::dot(*parallel_to, edge_dir)) < PAINT_FILL_PARALLEL_DOT_MIN)
      {
        continue;
      }
      const float dist_sq = dist_squared_to_line_segment_v2(mouse, a, b);
      if (!found || dist_sq < best_dist_sq) {
        found = true;
        best_dist_sq = dist_sq;
        r_pick.edge_dir = edge_dir;
        r_pick.edge_index = BM_elem_index_get(e);
        r_pick.face_index = face_index;
        r_pick.uv = float2((uv_a[0] + uv_b[0]) * 0.5f, (uv_a[1] + uv_b[1]) * 0.5f);
      }
    }
  }

  if (found) {
    if (best_dist_sq > (select_dist * 1.5f) * (select_dist * 1.5f)) {
      return false;
    }
    r_pick.distance_px = sqrtf(best_dist_sq);
  }
  return found;
}

bool paint_image_fill_pick_edge_uv(const bContext *C,
                                   const float mouse[2],
                                   ImagePaintFillPick &r_pick)
{
  r_pick = ImagePaintFillPick{};
  SpaceImage *sima = CTX_wm_space_image(C);
  ARegion *region = CTX_wm_region(C);
  Scene *scene = CTX_data_scene(C);
  if (sima == nullptr || sima->image == nullptr || region == nullptr) {
    return false;
  }

  bool found = false;
  float best_dist_sq = FLT_MAX;
  for (Object *ob : image_paint_selection_canvas_objects_get(
           C, sima->image, ImagePaintCanvasPurpose::Fill))
  {
    ImagePaintUVObjectFaces item;
    if (!paint_2d_geometry_fill_init_bm(ob, item)) {
      continue;
    }
    item.offsets = image_paint_selection_uv_offsets_get(item.bm, ob, scene);
    if (item.offsets.uv < 0) {
      paint_2d_geometry_fill_item_discard(item);
      continue;
    }

    ImagePaintFillPick pick;
    if (paint_image_fill_pick_edge_from_item_uv(C, item, mouse, pick)) {
      if (!found || pick.distance_px < r_pick.distance_px) {
        found = true;
        best_dist_sq = pick.distance_px * pick.distance_px;
        r_pick = pick;
      }
    }
    paint_2d_geometry_fill_item_discard(item);
  }

  if (found) {
    r_pick.distance_px = sqrtf(best_dist_sq);
  }
  return found;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Loop fill preview overlay
 * \{ */

/** Declared up front: the destructor below has to redraw what it removes. */
static void paint_image_fill_preview_tag_redraw();

struct ImagePaintFillPreviewObject {
  Object *object = nullptr;
  ImagePaintUVObjectFaces topology;
  Vector<int> faces;
  Vector<int> edges;
  /** Edges the loops were seeded from; drawn apart from the walked loop edges. */
  Vector<int> source_edges;
};

struct ImagePaintFillPreviewDrawHandle {
  ARegionType *region_type = nullptr;
  void *handle = nullptr;
};

struct ImagePaintFillPreview {
  /**
   * The preview is registered on both the 3D Viewport and the Image Editor window regions, so a
   * selection made in one editor shows in the other. Which projection applies is decided per
   * region while drawing.
   */
  Vector<ImagePaintFillPreviewDrawHandle> draw_handles;
  /** Region that already draws this selection itself, so the preview leaves it alone. */
  ARegion *skip_region = nullptr;
  Scene *scene = nullptr;
  float color[3] = {1.0f, 0.55f, 0.15f};
  Vector<ImagePaintFillPreviewObject> objects;

  ~ImagePaintFillPreview()
  {
    for (const ImagePaintFillPreviewDrawHandle &draw_handle : draw_handles) {
      ED_region_draw_cb_exit(draw_handle.region_type, draw_handle.handle);
    }
    for (ImagePaintFillPreviewObject &entry : objects) {
      paint_2d_geometry_fill_item_discard(entry.topology);
    }
    /* Dropping the callbacks only takes effect on the next draw, and a cancelled stroke has no
     * other reason to redraw: without this tag the highlight would stay on screen until some
     * unrelated event repainted the region. */
    paint_image_fill_preview_tag_redraw();
  }
};

/** True when the edge has at least one adjacent face turned toward the viewer. */
static bool paint_image_fill_preview_edge_facing_view(const Object &ob,
                                                      const float3x3 &normalmatrix,
                                                      BMEdge *e,
                                                      const float3 &view_pos_world,
                                                      const float3 &view_dir_world,
                                                      const bool is_ortho)
{
  if (e->l == nullptr) {
    /* Wire edge: there is no face to cull it against. */
    return true;
  }
  BMIter liter;
  BMLoop *l;
  BM_ITER_ELEM (l, &liter, e, BM_LOOPS_OF_EDGE) {
    if (paint_image_geometry_fill_face_facing_view(
            ob, normalmatrix, l->f, view_pos_world, view_dir_world, is_ortho))
    {
      return true;
    }
  }
  return false;
}

static void paint_image_fill_preview_draw(const bContext *C, ARegion *region, void *arg)
{
  const ImagePaintFillPreview *preview = static_cast<const ImagePaintFillPreview *>(arg);
  if (region == preview->skip_region) {
    return;
  }
  /* The callback list is shared by every region of the type; only the editors that can show the
   * selection draw it: the 3D Viewport, and an Image Editor that is painting. */
  const SpaceImage *sima = CTX_wm_space_image(C);
  const bool is_image_editor = sima != nullptr;
  if (is_image_editor ? sima->mode != SI_MODE_PAINT : region->regiondata == nullptr) {
    return;
  }
  /* The 3D preview is projected into screen space and draws after the pixels, so it has no
   * depth test of its own. Cull faces and loop edges turned away from the viewer, otherwise the
   * fill reads as a ghost wire seen through the surface it is about to paint. In the Image
   * Editor the preview lives in UV space, where facing has no meaning. */
  const RegionView3D *rv3d = is_image_editor ? nullptr :
                                               static_cast<const RegionView3D *>(
                                                   region->regiondata);

  GPU_blend(GPU_BLEND_ALPHA);
  const uint pos = GPU_vertformat_attr_add(
      immVertexFormat(), "pos", gpu::VertAttrType::SFLOAT_32_32);
  immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);

  float4 source_edge_color;
  ui::theme::get_color_4fv(TH_BEVEL, source_edge_color);

  for (const ImagePaintFillPreviewObject &entry : preview->objects) {
    Object *ob = entry.object;
    BMesh *bm = entry.topology.bm;
    if (ob == nullptr || bm == nullptr) {
      continue;
    }
    BM_mesh_elem_table_ensure(bm, BM_FACE | BM_EDGE);

    float3 view_pos_world(0.0f);
    float3 view_dir_world(0.0f);
    bool is_ortho = false;
    if (rv3d != nullptr) {
      paint_image_geometry_fill_view_vectors_world(*rv3d, view_pos_world, view_dir_world, is_ortho);
    }
    const float3x3 normalmatrix = paint_image_geometry_fill_normal_matrix(*ob);

    for (const int face_index : entry.faces) {
      BMFace *efa = BM_face_at_index(bm, face_index);
      if (efa == nullptr || BM_elem_flag_test(efa, BM_ELEM_HIDDEN)) {
        continue;
      }
      if (rv3d != nullptr &&
          !paint_image_geometry_fill_face_facing_view(
              *ob, normalmatrix, efa, view_pos_world, view_dir_world, is_ortho))
      {
        continue;
      }
      Vector<float2> polygon;
      polygon.reserve(efa->len);
      bool clipped = false;
      BMIter liter;
      BMLoop *l;
      BM_ITER_ELEM (l, &liter, efa, BM_LOOPS_OF_FACE) {
        float2 co;
        if (is_image_editor) {
          if (entry.topology.offsets.uv < 0) {
            clipped = true;
            break;
          }
          const float *uv = BM_ELEM_CD_GET_FLOAT_P(l, entry.topology.offsets.uv);
          ui::view2d_view_to_region_fl(&region->v2d, uv[0], uv[1], &co.x, &co.y);
        }
        else {
          const float3 world = math::transform_point(ob->object_to_world(), float3(l->v->co));
          const float world_co[3] = {world.x, world.y, world.z};
          float screen_co[2];
          if (ED_view3d_project_float_global(region, world_co, screen_co, V3D_PROJ_TEST_NOP) !=
              V3D_PROJ_RET_OK)
          {
            clipped = true;
            break;
          }
          co = float2(screen_co);
        }
        polygon.append(co);
      }
      if (clipped || polygon.size() < 3) {
        continue;
      }

      immUniformColor4f(preview->color[0], preview->color[1], preview->color[2], 0.32f);
      immBegin(GPU_PRIM_TRI_FAN, polygon.size());
      for (const float2 &co : polygon) {
        immVertex2f(pos, co.x, co.y);
      }
      immEnd();

      immUniformColor4f(preview->color[0], preview->color[1], preview->color[2], 0.95f);
      immBegin(GPU_PRIM_LINE_LOOP, polygon.size());
      for (const float2 &co : polygon) {
        immVertex2f(pos, co.x, co.y);
      }
      immEnd();
    }

    const auto draw_edges = [&](const Span<int> edge_indices,
                                const float width,
                                const float4 &color) {
      GPU_line_width(width);
      immUniformColor4fv(color);
      for (const int edge_index : edge_indices) {
        BMEdge *e = BM_edge_at_index(bm, edge_index);
        if (e == nullptr || BM_elem_flag_test(e, BM_ELEM_HIDDEN)) {
          continue;
        }
        if (rv3d != nullptr &&
            !paint_image_fill_preview_edge_facing_view(
                *ob, normalmatrix, e, view_pos_world, view_dir_world, is_ortho))
        {
          continue;
        }
        float2 a, b;
        if (is_image_editor) {
          if (entry.topology.offsets.uv < 0 || e->l == nullptr) {
            continue;
          }
          const float *uv_a = BM_ELEM_CD_GET_FLOAT_P(e->l, entry.topology.offsets.uv);
          const float *uv_b = BM_ELEM_CD_GET_FLOAT_P(e->l->next, entry.topology.offsets.uv);
          ui::view2d_view_to_region_fl(&region->v2d, uv_a[0], uv_a[1], &a.x, &a.y);
          ui::view2d_view_to_region_fl(&region->v2d, uv_b[0], uv_b[1], &b.x, &b.y);
        }
        else {
          const float3 world_a = math::transform_point(ob->object_to_world(), float3(e->v1->co));
          const float3 world_b = math::transform_point(ob->object_to_world(), float3(e->v2->co));
          const float co_a[3] = {world_a.x, world_a.y, world_a.z};
          const float co_b[3] = {world_b.x, world_b.y, world_b.z};
          float screen_a[2], screen_b[2];
          if (ED_view3d_project_float_global(
                  region, co_a, screen_a, V3D_PROJ_TEST_NOP) != V3D_PROJ_RET_OK ||
              ED_view3d_project_float_global(
                  region, co_b, screen_b, V3D_PROJ_TEST_NOP) != V3D_PROJ_RET_OK)
          {
            continue;
          }
          a = float2(screen_a);
          b = float2(screen_b);
        }
        immBegin(GPU_PRIM_LINES, 2);
        immVertex2f(pos, a.x, a.y);
        immVertex2f(pos, b.x, b.y);
        immEnd();
      }
    };
    draw_edges(entry.edges,
               2.5f,
               float4(preview->color[0], preview->color[1], preview->color[2], 1.0f));
    /* The edges the loops were seeded from, drawn on top in the Bevel Weight color so they stay
     * readable against the highlighted strips. */
    draw_edges(entry.source_edges, 3.5f, source_edge_color);
    GPU_line_width(1.0f);
  }

  immUnbindProgram();
  GPU_blend(GPU_BLEND_NONE);
}

/** The preview shows in every editor, so a change must redraw all of them, not one region. */
static void paint_image_fill_preview_tag_redraw()
{
  WM_main_add_notifier(NC_SPACE | ND_SPACE_VIEW3D, nullptr);
  WM_main_add_notifier(NC_SPACE | ND_SPACE_IMAGE, nullptr);
}

ImagePaintFillPreview *paint_image_fill_preview_begin(const bContext *C,
                                                      const float color[3],
                                                      const bool skip_origin_region)
{
  ARegion *region = CTX_wm_region(C);
  if (region == nullptr || region->runtime->type == nullptr) {
    return nullptr;
  }
  const bool is_image_editor = CTX_wm_space_image(C) != nullptr;
  if (!is_image_editor && CTX_wm_region_view3d(C) == nullptr) {
    return nullptr;
  }

  ImagePaintFillPreview *preview = MEM_new<ImagePaintFillPreview>(__func__);
  copy_v3_v3(preview->color, color);
  preview->scene = CTX_data_scene(C);
  if (skip_origin_region) {
    preview->skip_region = region;
  }
  for (const int space_id : {SPACE_VIEW3D, SPACE_IMAGE}) {
    const SpaceType *space_type = BKE_spacetype_from_id(space_id);
    ARegionType *region_type = space_type ? BKE_regiontype_from_id(space_type, RGN_TYPE_WINDOW) :
                                            nullptr;
    if (region_type == nullptr) {
      continue;
    }
    preview->draw_handles.append(
        {region_type,
         ED_region_draw_cb_activate(
             region_type, paint_image_fill_preview_draw, preview, REGION_DRAW_POST_PIXEL)});
  }
  return preview;
}

void paint_image_fill_preview_set(ImagePaintFillPreview *preview,
                                  Object *ob,
                                  const Span<int> faces,
                                  const Span<int> edges,
                                  const Span<int> source_edges)
{
  if (preview == nullptr || ob == nullptr) {
    return;
  }

  ImagePaintFillPreviewObject *entry = nullptr;
  for (ImagePaintFillPreviewObject &candidate : preview->objects) {
    if (candidate.object == ob) {
      entry = &candidate;
      break;
    }
  }
  if (entry == nullptr) {
    ImagePaintFillPreviewObject new_entry;
    new_entry.object = ob;
    if (!paint_2d_geometry_fill_init_bm(ob, new_entry.topology)) {
      return;
    }
    if (preview->scene != nullptr) {
      new_entry.topology.offsets = image_paint_selection_uv_offsets_get(
          new_entry.topology.bm, ob, preview->scene);
    }
    preview->objects.append(std::move(new_entry));
    entry = &preview->objects.last();
  }

  BM_mesh_elem_table_ensure(entry->topology.bm, BM_FACE | BM_EDGE);
  entry->faces.clear();
  for (const int face_index : faces) {
    if (face_index >= 0 && face_index < entry->topology.bm->totface) {
      entry->faces.append(face_index);
    }
  }
  entry->edges.clear();
  for (const int edge_index : edges) {
    if (edge_index >= 0 && edge_index < entry->topology.bm->totedge) {
      entry->edges.append(edge_index);
    }
  }
  entry->source_edges.clear();
  for (const int edge_index : source_edges) {
    if (edge_index >= 0 && edge_index < entry->topology.bm->totedge) {
      entry->source_edges.append(edge_index);
    }
  }
  paint_image_fill_preview_tag_redraw();
}

void paint_image_fill_preview_clear(ImagePaintFillPreview *preview)
{
  if (preview == nullptr) {
    return;
  }
  for (ImagePaintFillPreviewObject &entry : preview->objects) {
    entry.faces.clear();
    entry.edges.clear();
    entry.source_edges.clear();
  }
  paint_image_fill_preview_tag_redraw();
}

void paint_image_fill_preview_end(ImagePaintFillPreview *preview)
{
  if (preview != nullptr) {
    MEM_delete(preview);
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Geometry fill box-gesture highlight overlay
 * \{ */

static void paint_image_geometry_fill_draw_highlight(const bContext * /*C*/,
                                                     ARegion *region,
                                                     void *arg)
{
  const ImagePaintGeometryFillGestureState *state = static_cast<
      const ImagePaintGeometryFillGestureState *>(arg);
  /* The callback list is shared by every region of this type; polygons projected for the
   * gesture's region are meaningless elsewhere. */
  if (region != state->gesture_region) {
    return;
  }

  GPU_blend(GPU_BLEND_ALPHA);
  const uint pos = GPU_vertformat_attr_add(
      immVertexFormat(), "pos", gpu::VertAttrType::SFLOAT_32_32);
  immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);

  for (const ImagePaintGeometryFillGestureItem &gesture_item : state->items) {
    for (const int polygon_index : gesture_item.highlight_faces) {
      const Vector<float2> &polygon =
          gesture_item.faces[polygon_index].polygon;
      if (polygon.size() < 3) {
        continue;
      }

      /* Same hue as the fill itself; translucent so the underlying paint stays readable. */
      immUniformColor4f(state->color[0], state->color[1], state->color[2], 0.35f);
      immBegin(GPU_PRIM_TRI_FAN, polygon.size());
      for (const float2 &co : polygon) {
        immVertex2f(pos, co.x, co.y);
      }
      immEnd();

      immUniformColor4f(state->color[0], state->color[1], state->color[2], 0.9f);
      immBegin(GPU_PRIM_LINE_LOOP, polygon.size());
      for (const float2 &co : polygon) {
        immVertex2f(pos, co.x, co.y);
      }
      immEnd();
    }
  }

  immUnbindProgram();
  GPU_blend(GPU_BLEND_NONE);
}

ImagePaintGeometryFillGestureState::~ImagePaintGeometryFillGestureState()
{
  if (draw_handle != nullptr && region_type != nullptr) {
    ED_region_draw_cb_exit(region_type, draw_handle);
    draw_handle = nullptr;
    region_type = nullptr;
  }
  if (mirror != nullptr) {
    paint_image_fill_preview_end(mirror);
    mirror = nullptr;
  }
  for (ImagePaintGeometryFillGestureItem &gesture_item : items) {
    paint_2d_geometry_fill_item_discard(gesture_item.item);
  }
}

bool paint_image_geometry_fill_gesture_begin(const bContext *C,
                                             const float color[3],
                                             ImagePaintGeometryFillGestureState **r_state)
{
  *r_state = nullptr;
  ARegion *region = CTX_wm_region(C);
  if (region == nullptr || region->runtime->type == nullptr) {
    return false;
  }

  ImagePaintGeometryFillGestureState *state = MEM_new<ImagePaintGeometryFillGestureState>(__func__);
  copy_v3_v3(state->color, color);

  if (CTX_wm_space_image(C) != nullptr) {
    SpaceImage *sima = CTX_wm_space_image(C);
    Scene *scene = CTX_data_scene(C);
    if (sima == nullptr || sima->image == nullptr) {
      MEM_delete(state);
      return false;
    }
    for (Object *ob : image_paint_selection_canvas_objects_get(
             C, sima->image, ImagePaintCanvasPurpose::Fill))
    {
      ImagePaintGeometryFillGestureItem gesture_item;
      gesture_item.object = ob;
      if (!paint_2d_geometry_fill_init_bm(ob, gesture_item.item)) {
        continue;
      }
      gesture_item.item.offsets = image_paint_selection_uv_offsets_get(
          gesture_item.item.bm, ob, scene);
      if (gesture_item.item.offsets.uv < 0) {
        paint_2d_geometry_fill_item_discard(gesture_item.item);
        continue;
      }

      /* The Image Editor rectangle lives in region pixel space, so pre-convert the loop UVs
       * once here instead of re-mapping on every resolve. */
      BMIter fiter;
      BMFace *efa;
      int face_index;
      BM_ITER_MESH_INDEX (efa, &fiter, gesture_item.item.bm, BM_FACES_OF_MESH, face_index) {
        if (BM_elem_flag_test(efa, BM_ELEM_HIDDEN)) {
          continue;
        }
        const int highlight_index = int(gesture_item.faces.append_and_get_index_as());
        ImagePaintGeometryFillHighlightFace &highlight_face = gesture_item.faces[highlight_index];
        highlight_face.face_index = face_index;
        BMIter liter;
        BMLoop *loop;
        BM_ITER_ELEM (loop, &liter, efa, BM_LOOPS_OF_FACE) {
          const float *luv = BM_ELEM_CD_GET_FLOAT_P(loop, gesture_item.item.offsets.uv);
          float sx, sy;
          ui::view2d_view_to_region_fl(&region->v2d, luv[0], luv[1], &sx, &sy);
          highlight_face.polygon.append(float2(sx, sy));
        }
      }
      state->items.append(std::move(gesture_item));
    }
  }
  else {
    Object *active_ob = CTX_data_active_object(C);
    if (active_ob == nullptr || active_ob->type != OB_MESH) {
      MEM_delete(state);
      return false;
    }
    const ARegion *region_3d = region;
    RegionView3D *rv3d = CTX_wm_region_view3d(C);
    if (rv3d == nullptr) {
      MEM_delete(state);
      return false;
    }

    /* Multi-object Sculpt Mode: preview the highlight on every participating object, not just
     * \a active_ob, so it matches what the eventual fill (see
     * #paint_image_proj_geometry_fill_rect_impl) actually covers. See
     * #texture_fill_target_objects. All targets share one occlusion context (see
     * #paint_image_geometry_fill_visible_faces_build), so the preview -- like the commit --
     * excludes a face hidden behind ANOTHER participating object, not just its own mesh. */
    const Vector<Object *> objects = texture_fill_target_objects(C, active_ob);
    ImagePaintGeometryFillVisibleFaces visible;
    paint_image_geometry_fill_visible_faces_build(C, objects, visible);

    for (Object *ob : objects) {
      ImagePaintGeometryFillGestureItem gesture_item;
      gesture_item.object = ob;
      if (!paint_2d_geometry_fill_init_bm(ob, gesture_item.item)) {
        continue;
      }
      gesture_item.item.offsets = image_paint_selection_uv_offsets_get(
          gesture_item.item.bm, ob, CTX_data_scene(C));

      /* Screen projection deliberately uses original mesh coordinates, like the fill itself. */
      ED_view3d_init_mats_rv3d(ob, rv3d);
      float3 view_pos_world, view_dir_world;
      bool is_ortho;
      paint_image_geometry_fill_view_vectors_world(*rv3d, view_pos_world, view_dir_world, is_ortho);
      const float3x3 normalmatrix = paint_image_geometry_fill_normal_matrix(*ob);

      BMIter fiter;
      BMFace *efa;
      int face_index;
      BM_ITER_MESH_INDEX (efa, &fiter, gesture_item.item.bm, BM_FACES_OF_MESH, face_index) {
        if (BM_elem_flag_test(efa, BM_ELEM_HIDDEN) || !visible.contains(ob, face_index) ||
            !paint_image_geometry_fill_face_facing_view(
                *ob, normalmatrix, efa, view_pos_world, view_dir_world, is_ortho))
        {
          continue;
        }
        Vector<float2> polygon;
        polygon.reserve(efa->len);
        bool clipped = false;
        BMIter liter;
        BMLoop *loop;
        BM_ITER_ELEM (loop, &liter, efa, BM_LOOPS_OF_FACE) {
          float screen_co[2];
          if (ED_view3d_project_float_object(
                  region_3d, loop->v->co, screen_co, V3D_PROJ_TEST_CLIP_DEFAULT) !=
              V3D_PROJ_RET_OK)
          {
            /* Clipped faces are skipped here and by the fill seed collection alike. */
            clipped = true;
            break;
          }
          polygon.append(float2(screen_co));
        }
        if (clipped) {
          continue;
        }
        const int highlight_index = int(gesture_item.faces.append_and_get_index_as());
        ImagePaintGeometryFillHighlightFace &highlight_face = gesture_item.faces[highlight_index];
        highlight_face.face_index = face_index;
        highlight_face.polygon = std::move(polygon);
      }
      state->items.append(std::move(gesture_item));
    }
  }

  if (state->items.is_empty()) {
    MEM_delete(state);
    return false;
  }

  state->gesture_region = region;
  state->region_type = region->runtime->type;
  state->draw_handle = ED_region_draw_cb_activate(
      state->region_type, paint_image_geometry_fill_draw_highlight, state, REGION_DRAW_POST_PIXEL);
  state->mirror = paint_image_fill_preview_begin(C, color, true);
  *r_state = state;
  return true;
}

void paint_image_geometry_fill_gesture_resolve(bContext *C,
                                               Brush *br,
                                               ImagePaintGeometryFillGestureState *state,
                                               const rcti &rect)
{
  if (state == nullptr || br == nullptr) {
    return;
  }
  if (!BLI_rcti_is_empty(&state->last_rect) && BLI_rcti_compare(&state->last_rect, &rect)) {
    return;
  }

  Scene *scene = CTX_data_scene(C);
  rctf rectf;
  BLI_rctf_rcti_copy(&rectf, &rect);

  const bool is_mesh_mode = br->fill_expand == IMAGE_PAINT_SELECT_EXPAND_MESH;
  for (ImagePaintGeometryFillGestureItem &gesture_item : state->items) {
    Vector<int> seed;
    for (const int face_i : gesture_item.faces.index_range()) {
      if (paint_image_geometry_fill_polygon_intersects_rect(
              gesture_item.faces[face_i].polygon.as_span(), rectf))
      {
        seed.append(gesture_item.faces[face_i].face_index);
      }
    }
    if (seed.is_empty()) {
      gesture_item.highlight_faces.clear();
      continue;
    }

    /* Mesh mode floods the whole vertex-connected component, so re-running it is pointless while
     * the box only picks up faces the previous flood already reached. It is NOT enough to cache
     * the first result outright: a mesh with several disconnected components must re-flood once
     * the box reaches another one, or the highlight would keep showing the first component while
     * the commit fills both. */
    if (is_mesh_mode && !gesture_item.expanded_faces.is_empty()) {
      bool seed_already_expanded = true;
      for (const int face_index : seed) {
        if (!gesture_item.expanded_faces.contains(face_index)) {
          seed_already_expanded = false;
          break;
        }
      }
      if (seed_already_expanded) {
        continue;
      }
    }

    gesture_item.highlight_faces.clear();
    if (Object *ob = gesture_item.object) {
      if (const Mesh *mesh = id_cast<const Mesh *>(ob->data)) {
        BM_mesh_elem_table_ensure(gesture_item.item.bm, BM_FACE);
        if (CTX_wm_space_image(C) != nullptr) {
          paint_image_geometry_fill_seed_add_symmetry_uv(
              ob, gesture_item.item.bm, *mesh, gesture_item.item.offsets, seed);
        }
        else {
          paint_image_geometry_fill_seed_add_symmetry(ob, gesture_item.item.bm, *mesh, seed);
        }
      }
    }

    /* Expand appends to the item's face list, so it must start empty on every resolve. */
    gesture_item.item.faces.clear();
    paint_2d_geometry_fill_expand(gesture_item.item, scene, br, seed);
    gesture_item.expanded_faces.clear();
    if (gesture_item.item.faces.is_empty()) {
      continue;
    }

    gesture_item.expanded_faces.add_multiple(gesture_item.item.faces);
    for (const int face_i : gesture_item.faces.index_range()) {
      if (gesture_item.expanded_faces.contains(gesture_item.faces[face_i].face_index)) {
        gesture_item.highlight_faces.append(face_i);
      }
    }
  }

  state->last_rect = rect;

  /* Mirror the whole expansion into the other editor: the box only sees what is visible from here,
   * but the fill reaches every expanded face. */
  if (state->mirror != nullptr) {
    paint_image_fill_preview_clear(state->mirror);
    for (const ImagePaintGeometryFillGestureItem &gesture_item : state->items) {
      if (gesture_item.highlight_faces.is_empty()) {
        continue;
      }
      Vector<int> faces;
      faces.reserve(gesture_item.expanded_faces.size());
      for (const int face_index : gesture_item.expanded_faces) {
        faces.append(face_index);
      }
      paint_image_fill_preview_set(state->mirror, gesture_item.object, faces, {}, {});
    }
  }

  if (ARegion *region = CTX_wm_region(C)) {
    ED_region_tag_redraw(region);
  }
}

/** \} */

void paint_2d_bucket_fill(const bContext *C,
                          const float color[3],
                          Brush *br,
                          const float mouse_init[2],
                          const float mouse_final[2],
                          void *ps,
                          const bool invert)
{
  SpaceImage *sima = CTX_wm_space_image(C);
  Paint *paint = BKE_paint_get_active_from_context(C);
  const bool mask_mode = paint_image_fill_mask_mode_get(C);
  /* Mask mode writes the active layer's mask map, never the image the editor displays. */
  Image *ima = mask_mode ? paint_image_fill_mask_image_get(C) : sima->image;

  ImagePaintState *s = static_cast<ImagePaintState *>(ps);
  Scene *scene = CTX_data_scene(C);

  ImBuf *ibuf;
  int x_px, y_px;
  uint color_b;
  float color_f[4];
  /* Bucket fill is not a dab: use the plain brush alpha, without the per-dab Strength Random. */
  float strength = (s && br) ? BKE_brush_alpha_get(paint, br) : 1.0f;

  bool do_float;

  if (!ima) {
    return;
  }
  /* A material with no map has no target for this fill; the displayed stand-in is not one. */
  if (!mask_mode && BKE_paint_material_composite_canvas_image_is(*CTX_data_main(C), *ima)) {
    return;
  }
  /* The legacy whole-image bucket operator passes no brush; a Mask fill still needs the active
   * one to resolve its Mask value. */
  Brush *mask_brush = br;
  if (mask_mode && mask_brush == nullptr && paint != nullptr) {
    mask_brush = BKE_paint_brush(paint);
  }
  const std::optional<float> mask_value = paint_image_fill_mask_value_get(C, mask_brush, invert);
  if (mask_mode && !mask_value) {
    return;
  }

  /* Face selection masking: while enabled on any canvas object, this image's derived 2D selection
   * masks are rebuilt from the objects' face selections so the fill matches the 3D viewport.
   * No-op when off. */
  image_paint_selection_mask_from_face_selection(C, scene, ima);

  View2D *v2d = s ? s->v2d : &CTX_wm_region(C)->v2d;
  float uv_abs[2];
  ui::view2d_region_to_view(v2d, mouse_init[0], mouse_init[1], &uv_abs[0], &uv_abs[1]);

  float image_uv[2];
  copy_v2_v2(image_uv, uv_abs);
  float uv_origin[2];
  int tile_number = BKE_image_get_tile_from_pos(ima, image_uv, image_uv, uv_origin);
  /* BKE_image_get_tile_from_pos returns 0 for non-UDIM images, but the selection mask
   * system stores masks under the actual tile number (1001 for non-UDIM). Normalize so
   * selection mask lookups use the same key as selection operators. */
  if (tile_number == 0) {
    const ImageTile *first_tile = static_cast<const ImageTile *>(ima->tiles.first);
    if (first_tile) {
      tile_number = first_tile->tile_number;
    }
  }

  if (br != nullptr && mouse_final != nullptr && (br->flag & BRUSH_USE_GRADIENT) == 0 &&
      ELEM(br->fill_expand,
           IMAGE_PAINT_SELECT_EXPAND_FACE,
           IMAGE_PAINT_SELECT_EXPAND_ISLAND,
           IMAGE_PAINT_SELECT_EXPAND_MESH))
  {
    paint_2d_geometry_fill(
        C, color, br, ima, sima, scene, float2(uv_abs[0], uv_abs[1]), invert);
    return;
  }

  ImageUser local_iuser, *iuser;
  /* A mask map is not part of the 2D stroke's tile records, so use a plain per-tile user. */
  if (s != nullptr && !mask_mode) {
    iuser = paint_2d_get_tile_iuser(s, tile_number);
    if (iuser == nullptr) {
      return;
    }
  }
  else {
    iuser = &local_iuser;
    BKE_imageuser_default(iuser);
    iuser->tile = tile_number;
  }

  ibuf = BKE_image_acquire_ibuf(ima, iuser, nullptr);
  if (!ibuf) {
    return;
  }

  do_float = (ibuf->float_data() != nullptr);
  /* A mask map is a scalar even when its image was not tagged Non-Color; writing the brush color
   * there would put an RGB value into it. */
  const bool is_data = mask_mode || ibuf->colorspace_is_data();
  /* A non-color target takes one grey value, not RGB: the Mask value in Mask mode, otherwise the
   * mean of the fill color mapped into the channel's own range. */
  const float data_fill_value = mask_mode ? *mask_value :
                                            paint_image_fill_data_value_get(C, color);

  /* First check if our image is float. If it is we should correct the color to be in linear space.
   */
  if (is_data) {
    if (!do_float) {
      rgb_float_to_uchar(reinterpret_cast<uchar *>(&color_b),
                         float3(data_fill_value, data_fill_value, data_fill_value));
      *((reinterpret_cast<char *>(&color_b)) + 3) = char(strength * 255);
    }
    else {
      color_f[0] = data_fill_value;
      color_f[1] = data_fill_value;
      color_f[2] = data_fill_value;
      color_f[3] = strength;
    }
  }
  else if (!do_float) {
    float3 ibuf_color = color;
    IMB_colormanagement_scene_linear_to_colorspace_v3(ibuf_color, ibuf->byte_buffer.colorspace);
    rgb_float_to_uchar(reinterpret_cast<uchar *>(&color_b), ibuf_color);
    *((reinterpret_cast<char *>(&color_b)) + 3) = char(strength * 255);
  }
  else {
    copy_v3_v3(color_f, color);
    color_f[3] = strength;
  }

  if (!mouse_final || !br) {
    /* first case, no image UV, fill the whole image */
    ED_imapaint_dirty_region(ima, ibuf, iuser, 0, 0, ibuf->x, ibuf->y, false);

    if (do_float) {
      float *float_data = ibuf->float_data_for_write();
      for (x_px = 0; x_px < ibuf->x; x_px++) {
        for (y_px = 0; y_px < ibuf->y; y_px++) {
          const float mask_val = paint_2d_selection_mask_sample(
              scene, ima, tile_number, x_px, y_px);
          if (mask_val <= 0.001f) {
            continue;
          }
          float color_f_masked[4];
          copy_v4_v4(color_f_masked, color_f);
          mul_v4_fl(color_f_masked, mask_val);
          blend_color_mix_float(float_data + 4 * (size_t(y_px) * ibuf->x + x_px),
                                float_data + 4 * (size_t(y_px) * ibuf->x + x_px),
                                color_f_masked);
        }
      }
    }
    else {
      uchar *byte_data = ibuf->byte_data_for_write();
      for (x_px = 0; x_px < ibuf->x; x_px++) {
        for (y_px = 0; y_px < ibuf->y; y_px++) {
          const float mask_val = paint_2d_selection_mask_sample(
              scene, ima, tile_number, x_px, y_px);
          if (mask_val <= 0.001f) {
            continue;
          }
          float color_f_masked[4];
          rgba_uchar_to_float(color_f_masked, reinterpret_cast<uchar *>(&color_b));
          mul_v4_fl(color_f_masked, mask_val);
          uchar color_b_masked[4];
          rgba_float_to_uchar(color_b_masked, color_f_masked);
          blend_color_mix_byte(byte_data + 4 * (size_t(y_px) * ibuf->x + x_px),
                               byte_data + 4 * (size_t(y_px) * ibuf->x + x_px),
                               color_b_masked);
        }
      }
    }
  }
  else {
    /* second case, start sweeping the neighboring pixels, looking for pixels whose
     * value is within the brush fill threshold from the fill color */
    BLI_Stack *stack;
    BLI_bitmap *touched;
    size_t coordinate;
    int width = ibuf->x;
    float pixel_color[4];
    /* We are comparing to sum of three squared values
     * (assumed in range [0,1]), so need to multiply... */
    float threshold_sq = br->fill_threshold * br->fill_threshold * 3;

    x_px = image_uv[0] * ibuf->x;
    y_px = image_uv[1] * ibuf->y;

    if (x_px >= ibuf->x || x_px < 0 || y_px >= ibuf->y || y_px < 0) {
      BKE_image_release_ibuf(ima, ibuf, nullptr);
      return;
    }

    /* change image invalidation method later */
    ED_imapaint_dirty_region(ima, ibuf, iuser, 0, 0, ibuf->x, ibuf->y, false);

    stack = BLI_stack_new(sizeof(size_t), __func__);
    touched = BLI_BITMAP_NEW(size_t(ibuf->x) * ibuf->y, "bucket_fill_bitmap");

    coordinate = (size_t(y_px) * ibuf->x + x_px);

    if (do_float) {
      copy_v4_v4(pixel_color, ibuf->float_data() + 4 * coordinate);
    }
    else {
      const uchar *pixel_color_b = ibuf->byte_data() + 4 * coordinate;
      rgba_uchar_to_float(pixel_color, pixel_color_b);
      straight_to_premul_v4(pixel_color);
    }

    BLI_stack_push(stack, &coordinate);
    BLI_BITMAP_SET(touched, coordinate, true);

    if (do_float) {
      while (!BLI_stack_is_empty(stack)) {
        BLI_stack_pop(stack, &coordinate);

        /* reconstruct the coordinates here */
        x_px = coordinate % width;
        y_px = coordinate / width;

        const float mask_val_f = paint_2d_selection_mask_sample(
            scene, ima, tile_number, x_px, y_px);
        if (mask_val_f > 0.001f) {
          float color_f_masked[4];
          copy_v4_v4(color_f_masked, color_f);
          mul_v4_fl(color_f_masked, mask_val_f);

          IMB_blend_color_float(ibuf->float_data_for_write() + 4 * coordinate,
                                ibuf->float_data_for_write() + 4 * coordinate,
                                color_f_masked,
                                IMB_BlendMode(br->blend));
        }

        paint_2d_fill_add_pixel_float(scene,
                                      ima,
                                      tile_number,
                                      x_px - 1,
                                      y_px - 1,
                                      ibuf,
                                      stack,
                                      touched,
                                      pixel_color,
                                      threshold_sq);
        paint_2d_fill_add_pixel_float(scene,
                                      ima,
                                      tile_number,
                                      x_px - 1,
                                      y_px,
                                      ibuf,
                                      stack,
                                      touched,
                                      pixel_color,
                                      threshold_sq);
        paint_2d_fill_add_pixel_float(scene,
                                      ima,
                                      tile_number,
                                      x_px - 1,
                                      y_px + 1,
                                      ibuf,
                                      stack,
                                      touched,
                                      pixel_color,
                                      threshold_sq);
        paint_2d_fill_add_pixel_float(scene,
                                      ima,
                                      tile_number,
                                      x_px,
                                      y_px + 1,
                                      ibuf,
                                      stack,
                                      touched,
                                      pixel_color,
                                      threshold_sq);
        paint_2d_fill_add_pixel_float(scene,
                                      ima,
                                      tile_number,
                                      x_px,
                                      y_px - 1,
                                      ibuf,
                                      stack,
                                      touched,
                                      pixel_color,
                                      threshold_sq);
        paint_2d_fill_add_pixel_float(scene,
                                      ima,
                                      tile_number,
                                      x_px + 1,
                                      y_px - 1,
                                      ibuf,
                                      stack,
                                      touched,
                                      pixel_color,
                                      threshold_sq);
        paint_2d_fill_add_pixel_float(scene,
                                      ima,
                                      tile_number,
                                      x_px + 1,
                                      y_px,
                                      ibuf,
                                      stack,
                                      touched,
                                      pixel_color,
                                      threshold_sq);
        paint_2d_fill_add_pixel_float(scene,
                                      ima,
                                      tile_number,
                                      x_px + 1,
                                      y_px + 1,
                                      ibuf,
                                      stack,
                                      touched,
                                      pixel_color,
                                      threshold_sq);
      }
    }
    else {
      while (!BLI_stack_is_empty(stack)) {
        BLI_stack_pop(stack, &coordinate);

        /* reconstruct the coordinates here */
        x_px = coordinate % width;
        y_px = coordinate / width;

        const float mask_val_b = paint_2d_selection_mask_sample(
            scene, ima, tile_number, x_px, y_px);
        if (mask_val_b > 0.001f) {
          float color_f_masked_b[4];
          rgba_uchar_to_float(color_f_masked_b, reinterpret_cast<uchar *>(&color_b));
          mul_v4_fl(color_f_masked_b, mask_val_b);
          uchar color_b_masked[4];
          rgba_float_to_uchar(color_b_masked, color_f_masked_b);

          IMB_blend_color_byte(ibuf->byte_data_for_write() + 4 * coordinate,
                               ibuf->byte_data_for_write() + 4 * coordinate,
                               color_b_masked,
                               IMB_BlendMode(br->blend));
        }

        paint_2d_fill_add_pixel_byte(scene,
                                     ima,
                                     tile_number,
                                     x_px - 1,
                                     y_px - 1,
                                     ibuf,
                                     stack,
                                     touched,
                                     pixel_color,
                                     threshold_sq);
        paint_2d_fill_add_pixel_byte(scene,
                                     ima,
                                     tile_number,
                                     x_px - 1,
                                     y_px,
                                     ibuf,
                                     stack,
                                     touched,
                                     pixel_color,
                                     threshold_sq);
        paint_2d_fill_add_pixel_byte(scene,
                                     ima,
                                     tile_number,
                                     x_px - 1,
                                     y_px + 1,
                                     ibuf,
                                     stack,
                                     touched,
                                     pixel_color,
                                     threshold_sq);
        paint_2d_fill_add_pixel_byte(scene,
                                     ima,
                                     tile_number,
                                     x_px,
                                     y_px + 1,
                                     ibuf,
                                     stack,
                                     touched,
                                     pixel_color,
                                     threshold_sq);
        paint_2d_fill_add_pixel_byte(scene,
                                     ima,
                                     tile_number,
                                     x_px,
                                     y_px - 1,
                                     ibuf,
                                     stack,
                                     touched,
                                     pixel_color,
                                     threshold_sq);
        paint_2d_fill_add_pixel_byte(scene,
                                     ima,
                                     tile_number,
                                     x_px + 1,
                                     y_px - 1,
                                     ibuf,
                                     stack,
                                     touched,
                                     pixel_color,
                                     threshold_sq);
        paint_2d_fill_add_pixel_byte(scene,
                                     ima,
                                     tile_number,
                                     x_px + 1,
                                     y_px,
                                     ibuf,
                                     stack,
                                     touched,
                                     pixel_color,
                                     threshold_sq);
        paint_2d_fill_add_pixel_byte(scene,
                                     ima,
                                     tile_number,
                                     x_px + 1,
                                     y_px + 1,
                                     ibuf,
                                     stack,
                                     touched,
                                     pixel_color,
                                     threshold_sq);
      }
    }

    MEM_delete(touched);
    BLI_stack_free(stack);
  }

  imapaint_image_update(sima, ima, ibuf, iuser, false);
  ED_imapaint_clear_partial_redraw();

  BKE_image_release_ibuf(ima, ibuf, nullptr);

  WM_event_add_notifier(C, NC_IMAGE | NA_EDITED, ima);
}

void paint_2d_gradient_fill(
    const bContext *C, Brush *br, const float mouse_init[2], const float mouse_final[2], void *ps)
{
  SpaceImage *sima = CTX_wm_space_image(C);
  Image *ima = sima->image;
  ImagePaintState *s = static_cast<ImagePaintState *>(ps);
  Scene *scene = CTX_data_scene(C);

  if (ima == nullptr || s == nullptr) {
    return;
  }
  if (BKE_paint_material_composite_canvas_image_is(*CTX_data_main(C), *ima)) {
    /* A material with no map has no target for this fill; the displayed stand-in is not one. */
    return;
  }

  float uv_origin[2];
  float image_init[2], image_final[2];
  ui::view2d_region_to_view(
      s->v2d, mouse_final[0], mouse_final[1], &image_final[0], &image_final[1]);
  ui::view2d_region_to_view(
      s->v2d, mouse_init[0], mouse_init[1], &image_init[0], &image_init[1]);
  int tile_number = BKE_image_get_tile_from_pos(ima, image_init, image_init, uv_origin);
  /* Normalize tile_number for non-UDIM images (same reason as in paint_2d_bucket_fill). */
  if (tile_number == 0) {
    const ImageTile *first_tile = static_cast<const ImageTile *>(ima->tiles.first);
    if (first_tile) {
      tile_number = first_tile->tile_number;
    }
  }
  ImageUser *iuser = paint_2d_get_tile_iuser(s, tile_number);
  if (!iuser) {
    return;
  }

  ImBuf *ibuf = BKE_image_acquire_ibuf(ima, iuser, nullptr);
  if (ibuf == nullptr) {
    return;
  }

  sub_v2_v2(image_init, uv_origin);
  sub_v2_v2(image_final, uv_origin);

  image_final[0] *= ibuf->x;
  image_final[1] *= ibuf->y;
  image_init[0] *= ibuf->x;
  image_init[1] *= ibuf->y;

  const ImagePaintGradientParams params = image_paint_gradient_params_from_brush(s->paint, br);
  const float2 start_px(image_init[0], image_init[1]);
  const float2 end_px(image_final[0], image_final[1]);

  rcti work_region;
  image_paint_gradient_calc_work_region(
      scene, ima, tile_number, ibuf->x, ibuf->y, nullptr, work_region);

  if (BLI_rcti_is_empty(&work_region)) {
    BKE_image_release_ibuf(ima, ibuf, nullptr);
    return;
  }

  ED_imapaint_dirty_region(ima,
                           ibuf,
                           iuser,
                           work_region.xmin,
                           work_region.ymin,
                           BLI_rcti_size_x(&work_region),
                           BLI_rcti_size_y(&work_region),
                           false);

  image_paint_gradient_apply_region(
      scene, ima, tile_number, ibuf, params, start_px, end_px, 0.5f, work_region);

  imapaint_image_update(sima, ima, ibuf, iuser, false);
  ED_imapaint_clear_partial_redraw();

  BKE_image_release_ibuf(ima, ibuf, nullptr);

  WM_event_add_notifier(C, NC_IMAGE | NA_EDITED, ima);
}

}  // namespace blender
