/* SPDX-FileCopyrightText: 2025 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include "BLI_math_vector_types.hh"
#include "BLI_utildefines.h"
#include "BLI_utility_mixins.hh"

namespace blender {

/** \file
 * \ingroup bke
 */

namespace ocio {
class ColorSpace;
}
struct AssetWeakReference;
enum class PaintMode : int8_t {
  Sculpt = 0,
  /** Vertex color. */
  Vertex = 1,
  Weight = 2,
  /** 3D view (projection painting). */
  Texture3D = 3,
  /** Image space (2D painting). */
  Texture2D = 4,
  GPencil = 6,
  /* Grease Pencil Vertex Paint */
  VertexGPencil = 7,
  SculptGPencil = 8,
  WeightGPencil = 9,
  /** Curves. */
  SculptCurves = 10,

  /** Keep last. */
  /* TODO: Shift the ordering so that invalid is first so that zero-initialization makes sense. */
  Invalid = 11,
};

namespace bke {

/**
 * The per-dab random reduction factor shared by the strength-like stroke randomness
 * (#Brush::strength_random, #Brush::spacing_random and #Brush::mask_texture_strength_random):
 * with \a random in [0, 1) the result lies in `[1 - amount, 1]`, so randomness only ever lowers
 * the value and an \a amount of 0 keeps it untouched. Pure so the stroke code and tests share one
 * definition.
 */
inline float random_reduction_factor(const float amount, const float random)
{
  return 1.0f - amount * random;
}

/**
 * The per-dab random size factor of the stroke randomness (#Brush::size_random): with \a random
 * in [0, 1) the result lies in
 * `[1 - amount / 2, 1 + amount / 2]`, so the spread is symmetric around 1 — the size both grows
 * and shrinks — and an \a amount of 0 keeps it untouched. Pure so the stroke code and tests share
 * one definition.
 */
inline float random_size_factor(const float amount, const float random)
{
  return 1.0f + amount * (random - 0.5f);
}

/**
 * Per-dab random flips of the brush's texture slots, drawn as 50/50 coin tosses by the stroke
 * step (#MTEX_MAPPING_FLIP_X_RANDOM / #MTEX_MAPPING_FLIP_Y_RANDOM) and XOR-ed with the slot's
 * static flip bits by the sampling helpers (#BKE_brush_mtex_flip_x/_y). The `mask_*` variant is
 * drawn separately so enabling one cannot shift the other's sequence. Grouped in one struct so a
 * future slot kind (PBR channel sources, Curve Patch stamps) adds a field here instead of a new
 * PaintRuntime member and its own draw/reset lines. Cleared in #PaintStroke::done — the single
 * reset point, run for finished and cancelled strokes alike.
 */
struct BrushTexFlipState {
  /** Random flip of the brush texture slot (#Brush.mtex) on X. */
  bool brush_x = false;
  /** Random flip of the brush texture slot (#Brush.mtex) on Y. */
  bool brush_y = false;
  /** Random flip of the mask texture slot (#Brush.mask_mtex) on X. */
  bool mask_x = false;
  /** Random flip of the mask texture slot (#Brush.mask_mtex) on Y. */
  bool mask_y = false;
  /** Random flip of the PBR channel sources (#BrushMaterialPaint::shared_source_mapping) on X. */
  bool channel_x = false;
  /** Random flip of the PBR channel sources (#BrushMaterialPaint::shared_source_mapping) on Y. */
  bool channel_y = false;
};

struct PaintRuntime : NonCopyable, NonMovable {
  bool initialized = false;
  uint16_t ob_mode = 0;
  PaintMode paint_mode = PaintMode::Invalid;
  AssetWeakReference *previous_active_brush_reference = nullptr;

  /**
   * Sticky "Use Texture Overlay" state for this session (not saved to file). Set whenever the
   * user toggles #BRUSH_OVERLAY_PRIMARY or edits #Brush::texture_overlay_alpha on the active
   * brush, then reapplied to whichever brush becomes active next in #BKE_paint_brush_set.
   */
  bool session_use_texture_overlay = false;
  int session_texture_overlay_alpha = 100;

  /**
   * Session-only "record" toggles for brush setting groups (not saved to file). While a group is
   * enabled, its settings are carried over from the brush that was active before a brush switch
   * onto the brush that becomes active, see #BKE_paint_brush_group_overrides_apply.
   */
  bool override_face_sets = false;
  bool override_stroke = false;
  bool override_falloff = false;

  float2 last_rake = float2(0.0f, 0.0f);
  float last_rake_angle = 0.0f;

  /**
   * End of the last Sculpt paint stroke, used by Shift+click line continuation.
   *
   * `mouse` and `region_size` are region-relative and only a fallback for a viewport without a
   * usable 3D projection. `world` is the surface hit under the stroke's end, so the line start
   * can be reprojected if the view changed between the two strokes. Runtime-only, like the rest
   * of #PaintRuntime: a new file never inherits an endpoint from a previous scene.
   *
   * `painted` tells whether anything was actually painted at the anchor. A Shift+click that only
   * marks the line start records an unpainted anchor, so the line that continues from it has to
   * cover the anchor itself: skipping a dab there (the rule for an anchor that is the end of a
   * painted stroke) would leave the start of the line blank, and painting a dab at the anchor in
   * a separate stroke would double the brush where the two overlap.
   */
  struct StrokeEndAnchor {
    bool valid = false;
    float2 mouse = float2(0.0f, 0.0f);
    int2 region_size = int2(0, 0);
    float3 world = float3(0.0f);
    bool world_valid = false;
    bool painted = false;
  };
  StrokeEndAnchor last_stroke_end;

  int last_stroke_valid = false;
  float3 average_stroke_accum = float3(0.0f, 0.0f, 0.0f);
  int average_stroke_counter = 0;

  /**
   * How much brush should be rotated in the view plane, 0 means x points right, y points up.
   * The convention is that the brush's _negative_ Y axis points in the tangent direction (of the
   * mouse curve, Bezier curve, etc.)
   */
  float brush_rotation = 0.0f;
  float brush_rotation_sec = 0.0f;

  /*******************************************************************************
   * All data below are used to communicate with cursor drawing and tex sampling *
   *******************************************************************************/

  bool draw_anchored = false;
  int anchored_size = 0;

  /**
   * Normalization factor due to accumulated value of curve along spacing.
   * Calculated when brush spacing changes to dampen strength of stroke
   * if space attenuation is used.
   */
  float overlap_factor = 0.0f;
  bool draw_inverted = false;
  /** Check is there an ongoing stroke right now. */
  bool stroke_active = false;

  /**
   * Store last location of stroke or whether the mesh was hit.
   * Valid only while stroke is active.
   */
  float3 last_location = float3(0.0f, 0.0f, 0.0f);
  bool last_hit = false;

  float2 anchored_initial_mouse = float2(0.0f, 0.0f);

  /**
   * Radius of brush, pre-multiplied with pressure.
   * In case of anchored brushes contains the anchored radius.
   */
  float pixel_radius = 0.0f;
  float initial_pixel_radius = 0.0f;
  float start_pixel_radius = 0.0f;

  /** Evaluated size pressure value */
  float size_pressure_value = 0.0f;
  /**
   * Evaluated #Brush::flow for the 2D canvas: the brush Flow with its pressure and invert options
   * applied, or 1.0 when #BRUSH_PAINT_USE_FLOW_2D is off.
   */
  float flow_pressure_value = 1.0f;

  /**
   * Transient per-dab #Brush::size_random factor the brush radius is multiplied by.
   * Recomputed on every stroke step; 1.0 means no size randomization (feature off, or a stroke
   * method that excludes it, e.g. anchored).
   */
  float size_random_value = 1.0f;

  /**
   * Transient per-dab #Brush::strength_random factor the stroke strength is multiplied by.
   * Recomputed on every stroke step; 1.0 means no strength randomization (feature off, or a
   * stroke method that excludes it, e.g. anchored). Cleared in #PaintStroke::done
   * - cancelled strokes included, the reset runs before the cancel branch - so a stroke's draw
   * never leaks into the cursor or the next stroke, whichever way the stroke ends.
   */
  float strength_random_value = 1.0f;

  /**
   * Transient per-dab #Brush::spacing_random factor the spacing between dabs is multiplied by,
   * 1.0 meaning no randomization. Recomputed on every stroke step: the draw lands in
   * #PaintStroke::update when a dab is placed, the consumption in #paint_space_stroke_spacing
   * computes the distance to the next dab, so every interval is randomized by the draw of the dab
   * it starts from, and only a spacing computed before the first dab has landed (e.g. the
   * smooth-stroke first dab) uses the untouched 1.0. Cleared in #PaintStroke::done alongside the
   * other per-dab randoms — the single reset point, run for finished and cancelled strokes alike.
   */
  float spacing_random_value = 1.0f;

  /**
   * Transient per-dab random flips of the brush texture slots, see #BrushTexFlipState.
   */
  BrushTexFlipState tex_flip;

  /**
   * Transient per-dab factor of #Brush::mask_texture_strength_random: the Mask texture's coverage
   * is blended toward 1 by `1 - factor`, so 1.0 leaves the mask untouched. Recomputed on every
   * stroke step and reset when the stroke ends.
   */
  float mask_influence_random_value = 1.0f;

  /** Position of mouse, used to sample the texture. */
  float2 tex_mouse = float2(0.0f, 0.0f);

  /** Position of mouse, used to sample the mask texture. */
  float2 mask_tex_mouse = float2(0.0f, 0.0f);

  /**
   * Scale applied to the texture sampling coordinates so that a non-square image texture keeps its
   * aspect ratio instead of being stretched to fill the square brush footprint. Only meaningful
   * when #MTEX_MAPPING_PRESERVE_ASPECT is enabled, and is `1` otherwise. Cached because computing
   * it requires acquiring the image buffer, which is far too expensive to do per sample.
   */
  float2 tex_aspect_correction = float2(1.0f);
  float2 mask_tex_aspect_correction = float2(1.0f);

  /** ColorSpace cache to avoid locking up during sampling. */
  bool do_linear_conversion = false;
  const ocio::ColorSpace *colorspace = nullptr;

  /** WM Paint cursor. */
  void *paint_cursor = nullptr;

  PaintRuntime();
  ~PaintRuntime();
};
};  // namespace bke

}  // namespace blender
