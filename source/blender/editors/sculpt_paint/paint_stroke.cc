/* SPDX-FileCopyrightText: 2009 by Nicholas Bishop. All rights reserved.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup edsculpt
 */

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <fmt/format.h>

#include "MEM_guardedalloc.h"

#include "BLI_math_matrix.h"
#include "BLI_math_matrix.hh"
#include "BLI_math_vector.h"
#include "BLI_math_vector.hh"
#include "BLI_rand.hh"
#include "BLI_utildefines.h"
#include "BLI_vector.hh"

#include "BLT_translation.hh"

#include "DNA_brush_enums.h"
#include "DNA_brush_types.h"
#include "DNA_curve_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"

#include "PRF_profile.hh"

#include "RNA_access.hh"

#include "BKE_attribute.hh"
#include "BKE_brush.hh"
#include "BKE_colortools.hh"
#include "BKE_context.hh"
#include "BKE_curve.hh"
#include "BKE_curves.hh"
#include "BKE_global.hh"
#include "BKE_image.hh"
#include "BKE_main.hh"
#include "BKE_object_types.hh"
#include "BKE_paint.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_generate.hh"
#include "BKE_paint_types.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "GPU_immediate.hh"
#include "GPU_state.hh"

#include "ED_paint_curve_draw.hh"
#include "ED_paint_layers_bake.hh"
#include "ED_screen.hh"
#include "ED_view3d.hh"

#include "UI_resources.hh"

#include "IMB_imbuf_types.hh"

#include "paint_curve_intern.hh"
#include "paint_intern.hh"

#include "mesh/sculpt_cloth.hh"
#include "mesh/sculpt_intern.hh"

namespace blender::ed::sculpt_paint {

/* Per-mode brush capabilities follow the `switch (mode)` convention of the other
 * `paint_brush_type_*` predicates in this file: supporting Shift+line in another paint mode is a
 * new `case` here, nothing else in #PaintStroke changes. */
bool paint_brush_uses_shift_line(const Brush &brush, const PaintMode mode)
{
  switch (mode) {
    case PaintMode::Sculpt:
      /* Only plain freehand methods: Anchored, Drag Dot, Curve, Curve Patch and Roll have their own
       * gesture, which a line cannot stand in for. Those brushes keep Shift as the Smooth toggle,
       * and no code outside the stroke ever has to tell them apart from a Line stroke. */
      if (!ELEM(brush.stroke_method,
                BRUSH_STROKE_DOTS,
                BRUSH_STROKE_AIRBRUSH,
                BRUSH_STROKE_SPACE,
                BRUSH_STROKE_LINE))
      {
        return false;
      }
      /* Clone is deliberately absent: Shift+click is its source picker. */
      return ELEM(brush.sculpt_brush_type,
                  SCULPT_BRUSH_TYPE_PAINT,
                  SCULPT_BRUSH_TYPE_ERASE,
                  SCULPT_BRUSH_TYPE_TEXTURE_FILL);
    default:
      break;
  }
  return false;
}

bool paint_brush_records_stroke_end(const Brush &brush, const PaintMode mode)
{
  switch (mode) {
    case PaintMode::Sculpt:
      /* Clone does not take part in Shift+line, but its strokes still move the anchor so that the
       * next Paint line does not start from a stale one. */
      return paint_brush_uses_shift_line(brush, mode) ||
             brush.sculpt_brush_type == SCULPT_BRUSH_TYPE_CLONE;
    default:
      break;
  }
  return false;
}

bool paint_stroke_line_start_get(const Paint &paint, const ViewContext &vc, float2 &r_mouse)
{
  if (paint.runtime == nullptr || vc.region == nullptr) {
    return false;
  }
  const bke::PaintRuntime::StrokeEndAnchor &anchor = paint.runtime->last_stroke_end;
  if (!anchor.valid) {
    return false;
  }

  if (anchor.world_valid && vc.rv3d != nullptr) {
    /* Blender's view space looks down -Z, so a perspective point at or behind the eye has no usable
     * projection. Orthographic views are exempt: their depth is not a distance from an eye, and
     * visible geometry can sit at any view-space Z. Falling back to the stored screen point would
     * silently draw the line start in the wrong place after a view change, so the caller starts a
     * normal stroke instead. */
    if (vc.rv3d->is_persp) {
      const float3 view_co = math::transform_point(float4x4(vc.rv3d->viewmat),
                                                   anchor.world);
      if (view_co.z >= 0.0f) {
        return false;
      }
    }
    float projected[2];
    if (ED_view3d_project_float_global(
            vc.region, &anchor.world.x, projected, V3D_PROJ_TEST_NOP) !=
        V3D_PROJ_RET_OK)
    {
      return false;
    }
    r_mouse = float2(projected);
    return true;
  }

  /* No 3D hit (image-editor style canvas, or a stroke that ended off the mesh). The screen point
   * is only meaningful in a region of the same size. */
  if (anchor.region_size.x == vc.region->winx &&
      anchor.region_size.y == vc.region->winy)
  {
    r_mouse = anchor.mouse;
    return true;
  }
  return false;
}

bool paint_stroke_line_start_painted(const Paint &paint)
{
  if (paint.runtime == nullptr) {
    return true;
  }
  return paint.runtime->last_stroke_end.painted;
}

void paint_stroke_line_end_set(Paint &paint,
                               const float2 &mouse,
                               const int2 &region_size,
                               const float world[3],
                               const PaintStrokeLineEndState state)
{
  if (paint.runtime == nullptr) {
    return;
  }
  bke::PaintRuntime::StrokeEndAnchor &anchor = paint.runtime->last_stroke_end;
  anchor.valid = true;
  anchor.mouse = mouse;
  anchor.region_size = region_size;
  anchor.world_valid = world != nullptr;
  anchor.painted = state == PaintStrokeLineEndState::Painted;
  if (world != nullptr) {
    anchor.world = float3(world);
  }
}

/*** Cursors ***/
static void paint_draw_smooth_cursor(bContext *C,
                                     const int2 &xy,
                                     const float2 & /*tilt*/,
                                     void *customdata)
{
  PaintStroke *data = static_cast<PaintStroke *>(customdata);

  const Paint *paint = BKE_paint_get_active_from_context(C);
  const Brush *brush = BKE_paint_brush_for_read(paint);
  const PaintMode mode = BKE_paintmode_get_active_from_context(C);
  ARegion *region = CTX_wm_region(C);

  if ((mode == PaintMode::GPencil) && (paint->flags & PAINT_SHOW_BRUSH) == 0) {
    return;
  }

  if (data && brush) {
    GPU_line_smooth(true);
    GPU_blend(GPU_BLEND_ALPHA);

    const uint pos = GPU_vertformat_attr_add(
        immVertexFormat(), "pos", gpu::VertAttrType::SFLOAT_32_32);
    immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);
    const uchar4 color = uchar4(255, 100, 100, 128);
    immUniformColor4ubv(color);

    immBegin(GPU_PRIM_LINES, 2);
    immVertex2fv(pos, float2(xy));
    immVertex2f(pos,
                data->last_mouse_position[0] + region->winrct.xmin,
                data->last_mouse_position[1] + region->winrct.ymin);

    immEnd();

    immUnbindProgram();

    GPU_blend(GPU_BLEND_NONE);
    GPU_line_smooth(false);
  }
}

static void paint_draw_line_cursor(bContext * /*C*/,
                                   const int2 &xy,
                                   const float2 & /*tilt*/,
                                   void *customdata)
{
  PaintStroke *stroke = static_cast<PaintStroke *>(customdata);

  GPU_line_smooth(true);

  const uint shdr_pos = GPU_vertformat_attr_add(
      immVertexFormat(), "pos", gpu::VertAttrType::SFLOAT_32_32);

  immBindBuiltinProgram(GPU_SHADER_3D_LINE_DASHED_UNIFORM_COLOR);

  float4 viewport_size;
  GPU_viewport_size_get_f(viewport_size);
  immUniform2f("viewport_size", viewport_size[2], viewport_size[3]);

  immUniform1i("colors_len", 2); /* "advanced" mode */
  immUniform4f("color", 0.0f, 0.0f, 0.0f, 0.5);
  immUniform4f("color2", 1.0f, 1.0f, 1.0f, 0.5);
  immUniform1f("dash_width", 6.0f);
  immUniform1f("udash_factor", 0.5f);

  immBegin(GPU_PRIM_LINES, 2);

  const ARegion *region = stroke->vc.region;

  if (stroke->constrain_line) {
    immVertex2f(shdr_pos,
                stroke->last_mouse_position[0] + region->winrct.xmin,
                stroke->last_mouse_position[1] + region->winrct.ymin);

    immVertex2f(shdr_pos,
                stroke->constrained_pos[0] + region->winrct.xmin,
                stroke->constrained_pos[1] + region->winrct.ymin);
  }
  else {
    immVertex2f(shdr_pos,
                stroke->last_mouse_position[0] + region->winrct.xmin,
                stroke->last_mouse_position[1] + region->winrct.ymin);

    immVertex2fv(shdr_pos, float2(xy));
  }

  immEnd();

  immUnbindProgram();

  GPU_line_smooth(false);
}

static bool paint_brush_type_require_location(const Brush &brush, const PaintMode mode)
{
  switch (mode) {
    case PaintMode::Sculpt:
      if (ELEM(brush.sculpt_brush_type,
               SCULPT_BRUSH_TYPE_GRAB,
               SCULPT_BRUSH_TYPE_ELASTIC_DEFORM,
               SCULPT_BRUSH_TYPE_POSE,
               SCULPT_BRUSH_TYPE_BOUNDARY,
               SCULPT_BRUSH_TYPE_ROTATE,
               SCULPT_BRUSH_TYPE_SNAKE_HOOK,
               SCULPT_BRUSH_TYPE_THUMB))
      {
        return false;
      }
      else if (cloth::is_cloth_deform_brush(brush)) {
        return false;
      }
      else {
        return true;
      }
    default:
      break;
  }

  return true;
}

static bool paint_stroke_use_scene_spacing(const Brush &brush, const PaintMode mode)
{
  switch (mode) {
    case PaintMode::Sculpt:
      return brush.flag & BRUSH_SCENE_SPACING;
    default:
      break;
  }
  return false;
}

static bool paint_brush_type_raycast_original(const Brush &brush, PaintMode /*mode*/)
{
  return ELEM(brush.stroke_method, BRUSH_STROKE_ANCHORED, BRUSH_STROKE_DRAG_DOT);
}

static bool paint_brush_type_require_inbetween_mouse_events(const Brush &brush,
                                                            const PaintMode mode)
{
  if (brush.stroke_method == BRUSH_STROKE_ANCHORED) {
    return false;
  }

  switch (mode) {
    case PaintMode::Sculpt:
      if (ELEM(brush.sculpt_brush_type,
               SCULPT_BRUSH_TYPE_GRAB,
               SCULPT_BRUSH_TYPE_ROTATE,
               SCULPT_BRUSH_TYPE_THUMB,
               SCULPT_BRUSH_TYPE_SNAKE_HOOK,
               SCULPT_BRUSH_TYPE_ELASTIC_DEFORM,
               SCULPT_BRUSH_TYPE_CLOTH,
               SCULPT_BRUSH_TYPE_BOUNDARY,
               SCULPT_BRUSH_TYPE_POSE))
      {
        return false;
      }
      else {
        return true;
      }
    default:
      break;
  }

  return true;
}

/**
 * Whether this stroke actually paints PBR material channels. #Brush.material_paint alone is not
 * enough: it persists once a brush was set up for PBR Paint, also while the mode or canvas paints
 * nothing through it, and its stroke randomness must not reach such strokes.
 */
static bool paint_stroke_material_paint_active(const Scene &scene,
                                               const Paint &paint,
                                               const Brush &brush,
                                               const PaintMode mode)
{
  if (brush.material_paint == nullptr || scene.toolsettings == nullptr) {
    return false;
  }
  const PaintModeSettings &mode_settings = scene.toolsettings->paint_mode;
  /* Same canvas and brush type conditions under which the strokes set up their channel painters:
   * #SculptPaintStroke::test_start for Sculpt, the Material canvas for Texture Paint. */
  switch (mode) {
    case PaintMode::Sculpt:
      if (mode_settings.canvas_source == PAINT_CANVAS_SOURCE_MATERIAL_PAINT) {
        if (!brush_type_is_paint(brush.sculpt_brush_type)) {
          return false;
        }
      }
      else if (mode_settings.canvas_source == PAINT_CANVAS_SOURCE_MATERIAL) {
        if (brush.sculpt_brush_type != SCULPT_BRUSH_TYPE_PAINT) {
          return false;
        }
      }
      else {
        return false;
      }
      break;
    case PaintMode::Texture2D:
    case PaintMode::Texture3D:
      if (mode_settings.canvas_source != PAINT_CANVAS_SOURCE_MATERIAL) {
        return false;
      }
      break;
    default:
      return false;
  }
  const BrushMaterialPaint &brush_paint = *brush.material_paint;
  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    if (BKE_paint_material_channel_writes_to_target(
            brush_paint, mode_settings, paint.visible_material_channels, info.channel))
    {
      return true;
    }
  }
  return false;
}

bool PaintStroke::update(bContext *C,
                         const Brush &brush,
                         const PaintMode mode,
                         const float mouse_init[2],
                         float mouse[2],
                         const float pressure,
                         float r_location[3],
                         bool *r_location_is_set)
{
  PRF_scope(ProfileCategory::Editor);
  Scene *scene = CTX_data_scene(C);
  Paint *paint = BKE_paint_get_active_from_paintmode(scene, mode);
  bke::PaintRuntime &paint_runtime = *paint->runtime;
  bool location_sampled = false;
  bool location_success = false;
  /* Use to perform all operations except applying the stroke,
   * needed for operations that require cursor motion (rake). */
  bool is_dry_run = false;
  bool do_random = false;
  bool do_random_mask = false;
  /* PBR Paint shared stroke randomness: one random angle for every channel's source texture, so
   * multi-channel patterns stay aligned. Anchored and grab-like strokes are excluded through the
   * same gate as the regular texture coordinate randomization below. */
  const BrushMaterialPaint *material_paint =
      paint_stroke_material_paint_active(*scene, *paint, brush, mode) ? brush.material_paint :
                                                                         nullptr;
  const bool do_pbr_random_angle = material_paint != nullptr &&
                                   paint_supports_dynamic_tex_coords(brush, mode) &&
                                   ELEM(material_paint->shared_source_mapping.brush_map_mode,
                                        MTEX_MAP_MODE_VIEW,
                                        MTEX_MAP_MODE_AREA,
                                        MTEX_MAP_MODE_RANDOM) &&
                                   (material_paint->shared_source_mapping.brush_angle_mode &
                                    MTEX_ANGLE_RANDOM);
  /* Effective per-dab amplitudes of the size and strength randomization. One pair of brush fields
   * serves every stroke kind: dab strokes, PBR paint (Mask strokes included) and Curve Patch
   * stamps, so a slider cannot be set one way for PBR and another for the rest. */
  const float size_random_amount = brush.size_random;
  const float strength_random_amount = brush.strength_random;
  /* Mask texture influence random: independent of PBR, it weakens the clip texture of any brush
   * that has one assigned. */
  const bool do_mask_influence_random = brush.mask_texture_strength_random > 0.0f &&
                                        BKE_brush_material_mask_texture_active(brush) &&
                                        paint_supports_dynamic_tex_coords(brush, mode);
  /* One gate for all three stroke randoms, so the dab-placing paths cannot drift apart on which
   * brushes randomize. Spacing excludes cloth as well, whose spacing is deliberately
   * radius-independent (#paint_supports_spacing_randomness); it only reshapes the distance
   * between dabs, which #paint_space_stroke_spacing consumes through the cached factor. */
  const bool do_size_random = size_random_amount > 0.0f &&
                              paint_supports_stroke_randomness(brush, mode);
  const bool do_strength_random = strength_random_amount > 0.0f &&
                                  paint_supports_stroke_randomness(brush, mode);
  const bool do_spacing_random = brush.spacing_random > 0.0f &&
                                 paint_supports_spacing_randomness(brush, mode);
  /* Random texture flips (#MTEX_MAPPING_FLIP_X_RANDOM / _Y_RANDOM): a 50/50 draw per enabled
   * axis, XOR-ed with the slot's static flip by the sampling helpers. Brush, Mask and the PBR
   * shared source mapping have their own fields in #bke::BrushTexFlipState.
   * #paint_supports_flip_randomness is the single gate shared by the RNG initialization below and
   * this draw. */
  const bool do_flip_random = paint_supports_flip_randomness(brush, mode);
  *r_location_is_set = false;
  /* XXX: Use pressure value from first brush step for brushes which don't
   *      support strokes (grab, thumb). They depends on initial state and
   *      brush coord/pressure/etc.
   *      It's more an events design issue, which doesn't split coordinate/pressure/angle
   *      changing events. We should avoid this after events system re-design */
  if (!input_init_) {
    copy_v2_v2(initial_mouse_, mouse);
    copy_v2_v2(paint_runtime.last_rake, mouse);
    copy_v2_v2(paint_runtime.tex_mouse, mouse);
    copy_v2_v2(paint_runtime.mask_tex_mouse, mouse);
    cached_size_pressure_ = pressure;

    input_init_ = true;
  }

  if (paint_supports_dynamic_size(brush, mode)) {
    copy_v2_v2(paint_runtime.tex_mouse, mouse);
    copy_v2_v2(paint_runtime.mask_tex_mouse, mouse);
  }

  /* Truly temporary data that isn't stored in properties */

  paint_runtime.stroke_active = true;
  const float pressure_to_evaluate = paint_supports_dynamic_size(brush, mode) ?
                                         pressure :
                                         cached_size_pressure_;
  paint_runtime.size_pressure_value = BKE_brush_size_pressure_evaluate(brush,
                                                                       pressure_to_evaluate);
  if (brush.paint_flags & BRUSH_PAINT_USE_FLOW_2D) {
    /* The sculpt color engine evaluates Flow through the same helper: static Flow first, then its
     * pressure and invert options (#BRUSH_PAINT_FLOW_PRESSURE / _INVERT). The 2D canvas reads this
     * in #paint_2d_dab_strength_get(), so its Flow pressure matches a sculpt color stroke. */
    paint_runtime.flow_pressure_value = BKE_brush_flow_pressure_evaluate(brush, pressure);
  }
  else {
    paint_runtime.flow_pressure_value = 1.0f;
  }

  paint_runtime.pixel_radius = BKE_brush_radius_get(paint, &brush) *
                               paint_runtime.size_pressure_value;
  paint_runtime.initial_pixel_radius = BKE_brush_radius_get(paint, &brush);

  if (paint_supports_dynamic_tex_coords(brush, mode)) {
    /* Face-set color map shares mask/alpha stroke coordinates (#Brush.mtex in sculpt). */
    const MTex *coord_mtex = &brush.mtex;
    if (brush.texture_data_mode == BRUSH_TEXTURE_DATA_MODE_FACE_SETS_COLOR_FROM_TEXTURE &&
        mode == PaintMode::Sculpt)
    {
      coord_mtex = BKE_brush_mask_texture_get(&brush, OB_MODE_SCULPT);
    }

    if (ELEM(coord_mtex->brush_map_mode,
             MTEX_MAP_MODE_VIEW,
             MTEX_MAP_MODE_AREA,
             MTEX_MAP_MODE_RANDOM))
    {
      do_random = true;
    }

    if (coord_mtex->brush_map_mode == MTEX_MAP_MODE_RANDOM) {
      BKE_brush_randomize_texture_coords(paint, false);
    }
    else {
      copy_v2_v2(paint_runtime.tex_mouse, mouse);
    }

    /* take care of mask texture, if any */
    if (BKE_brush_material_mask_texture_active(brush)) {

      if (ELEM(brush.mask_mtex.brush_map_mode,
               MTEX_MAP_MODE_VIEW,
               MTEX_MAP_MODE_AREA,
               MTEX_MAP_MODE_RANDOM))
      {
        do_random_mask = true;
      }

      if (brush.mask_mtex.brush_map_mode == MTEX_MAP_MODE_RANDOM) {
        BKE_brush_randomize_texture_coords(paint, true);
      }
      else {
        copy_v2_v2(paint_runtime.mask_tex_mouse, mouse);
      }
    }
  }

  if (brush.stroke_method == BRUSH_STROKE_ANCHORED) {
    if (anchored_repositioning_) {
      /* Repositioning mode: anchor follows the mouse with a fixed offset while size and rotation
       * stay locked at the values saved when Space was pressed. On release the anchor remains
       * in place, so the effective radius equals the original radius — no size collapse. */
      copy_v2_v2(initial_mouse_, float2(mouse) + anchored_visual_offset_);

      paint_runtime.anchored_size = anchored_saved_radius_;
      paint_runtime.pixel_radius = anchored_saved_radius_ / zoom_2d_;
      paint_runtime.brush_rotation = paint_runtime.brush_rotation_sec = anchored_saved_rotation_;

      copy_v2_v2(paint_runtime.anchored_initial_mouse, initial_mouse_);
      copy_v2_v2(paint_runtime.tex_mouse, initial_mouse_);
      copy_v2_v2(paint_runtime.mask_tex_mouse, initial_mouse_);
      copy_v2_v2(mouse, initial_mouse_);

      stroke_distance_ = paint_runtime.pixel_radius;
      paint_runtime.draw_anchored = true;

      if (this->get_location(r_location, initial_mouse_, original_)) {
        location_sampled = true;
        location_success = true;
        *r_location_is_set = true;
      }
      else if (!paint_brush_type_require_location(brush, mode)) {
        location_sampled = true;
        location_success = true;
      }
    }
    else {
      bool hit = false;
      float2 halfway;

      const float dx = mouse[0] - initial_mouse_[0];
      const float dy = mouse[1] - initial_mouse_[1];

      paint_runtime.anchored_size = paint_runtime.pixel_radius = sqrtf(dx * dx + dy * dy);

      paint_runtime.brush_rotation = paint_runtime.brush_rotation_sec = atan2f(dy, dx) +
                                                                        float(0.5f * M_PI);

      if (brush.flag & BRUSH_EDGE_TO_EDGE) {
        halfway[0] = dx * 0.5f + initial_mouse_[0];
        halfway[1] = dy * 0.5f + initial_mouse_[1];

        if (mode != PaintMode::Texture2D) {
          if (this->get_location(r_location, halfway, original_)) {
            hit = true;
            location_sampled = true;
            location_success = true;
            *r_location_is_set = true;
          }
          else if (!paint_brush_type_require_location(brush, mode)) {
            hit = true;
          }
        }
        else {
          hit = true;
        }
      }
      if (hit) {
        copy_v2_v2(paint_runtime.anchored_initial_mouse, halfway);
        copy_v2_v2(paint_runtime.tex_mouse, halfway);
        copy_v2_v2(paint_runtime.mask_tex_mouse, halfway);
        copy_v2_v2(mouse, halfway);
        paint_runtime.anchored_size /= 2.0f;
        paint_runtime.pixel_radius /= 2.0f;
        stroke_distance_ = paint_runtime.pixel_radius;
      }
      else {
        copy_v2_v2(paint_runtime.anchored_initial_mouse, initial_mouse_);
        copy_v2_v2(mouse, initial_mouse_);
        stroke_distance_ = paint_runtime.pixel_radius;
      }
      paint_runtime.pixel_radius /= zoom_2d_;
      paint_runtime.draw_anchored = true;
    }
  }
  else {
    /* curve strokes do their own rake calculation */
    if (brush.stroke_method != BRUSH_STROKE_CURVE) {
      if (!paint_calculate_rake_rotation(*paint, brush, mouse_init, mode, rake_started_)) {
        /* Not enough motion to define an angle. */
        if (!rake_started_) {
          is_dry_run = true;
        }
      }
      else {
        rake_started_ = true;
      }
    }
  }

  if ((do_random || do_random_mask || do_pbr_random_angle || do_mask_influence_random ||
       do_size_random || do_strength_random || do_spacing_random || do_flip_random) &&
      !rng_)
  {
    /* Lazy initialization. MANUAL mode fixes the whole stroke to #Brush.random_seed; the other
     * modes start from a fresh random seed. */
    rng_ = (brush.random_seed_mode == BRUSH_RANDOM_SEED_MANUAL) ?
               RandomNumberGenerator(uint32_t(brush.random_seed)) :
               RandomNumberGenerator::from_random_seed();
  }

  if (rng_ && brush.random_seed_mode == BRUSH_RANDOM_SEED_PER_STAMP) {
    /* Reseed per stamp from #Brush.random_seed + the stamp index: the random pattern (angles,
     * sizes, strengths, flips) is reproducible across strokes and each stamp gets its own
     * variation. */
    rng_->seed(uint32_t(brush.random_seed) + uint32_t(tot_samples_));
  }

  /* Both angles land in the shared #PaintRuntime::brush_rotation, so with PBR Random Angle active
   * the brush texture's own random angle is skipped: a dab gets exactly one random angle instead
   * of the sum of two. */
  if (do_random && !do_pbr_random_angle) {
    if (brush.mtex.brush_angle_mode & MTEX_ANGLE_RANDOM) {
      paint_runtime.brush_rotation += -brush.mtex.random_angle / 2.0f +
                                      brush.mtex.random_angle * rng_->get_float();
    }
  }

  if (do_pbr_random_angle) {
    /* Same symmetric distribution as the regular texture angle above: a range of
     * +-random_angle / 2, shared by every PBR channel of this dab. RNG order is stable: brush
     * angle or PBR shared angle, mask angle, size. */
    paint_runtime.brush_rotation +=
        -material_paint->shared_source_mapping.random_angle / 2.0f +
        material_paint->shared_source_mapping.random_angle * rng_->get_float();
  }

  if (do_random_mask) {
    if (brush.mask_mtex.brush_angle_mode & MTEX_ANGLE_RANDOM) {
      paint_runtime.brush_rotation_sec += -brush.mask_mtex.random_angle / 2.0f +
                                          brush.mask_mtex.random_angle * rng_->get_float();
    }
  }

  if (do_size_random) {
    /* Symmetric range of +-size_random / 2 around the base size, applied to this dab's radius
     * only (the initial/start radii stay untouched). Everything downstream — the sculpt stroke
     * cache, the recorded stroke point size and the 2D dab diameter — reads the multiplied
     * #PaintRuntime::pixel_radius, so no path applies the factor twice. */
    paint_runtime.size_random_value = bke::random_size_factor(size_random_amount,
                                                              rng_->get_float());
    paint_runtime.pixel_radius *= paint_runtime.size_random_value;
  }
  else {
    paint_runtime.size_random_value = 1.0f;
  }

  if (do_strength_random) {
    /* Randomly lower this dab's strength: the factor lands in [1 - amount, 1], so a dab never
     * exceeds the user Strength. One factor is shared by every channel of this dab, and each
     * engine multiplies its strength input by it exactly once (#StrokeCache::bstrength for the
     * sculpt engine, the 2D dab alpha read in paint_image_2d.cc). The draw comes after the size
     * draw, so enabling this cannot shift the Angle/Size sequences. */
    paint_runtime.strength_random_value = bke::random_reduction_factor(strength_random_amount,
                                                                       rng_->get_float());
  }
  else {
    paint_runtime.strength_random_value = 1.0f;
  }

  if (do_mask_influence_random) {
    /* Drawn after the strength draw so enabling it cannot shift the other random sequences. */
    paint_runtime.mask_influence_random_value = bke::random_reduction_factor(
        brush.mask_texture_strength_random, rng_->get_float());
  }
  else {
    paint_runtime.mask_influence_random_value = 1.0f;
  }

  if (do_spacing_random) {
    /* Drawn after the mask-influence draw so enabling it cannot shift the other random
     * sequences. The factor lands in [1 - amount, 1], so the spacing only shrinks.
     * #paint_space_stroke_spacing computes the distance to the next dab from this cached factor,
     * so every interval is randomized by the draw of the dab it starts from; a spacing computed
     * before the first dab has landed uses the untouched 1.0. */
    paint_runtime.spacing_random_value = bke::random_reduction_factor(brush.spacing_random,
                                                                      rng_->get_float());
  }
  else {
    paint_runtime.spacing_random_value = 1.0f;
  }

  if (do_flip_random) {
    /* Drawn last so enabling flips cannot shift the other random sequences. Each enabled axis is
     * a separate 50/50 draw; axes without the random bit keep their previous value, which the
     * sampling helpers ignore (they only read the runtime state when the random bit is set).
     * The eligibility predicates are the same ones #paint_supports_flip_randomness uses, so a slot
     * that cannot flip (no texture, or #MTEX_MAP_MODE_3D) never gets here. */
    if (BKE_brush_mtex_flip_random_eligible(brush.mtex) &&
        (brush.mtex.mapping_flags & MTEX_MAPPING_FLIP_X_RANDOM))
    {
      paint_runtime.tex_flip.brush_x = rng_->get_float() < 0.5f;
    }
    if (BKE_brush_mtex_flip_random_eligible(brush.mtex) &&
        (brush.mtex.mapping_flags & MTEX_MAPPING_FLIP_Y_RANDOM))
    {
      paint_runtime.tex_flip.brush_y = rng_->get_float() < 0.5f;
    }
    if (BKE_brush_mtex_flip_random_eligible(brush.mask_mtex) &&
        (brush.mask_mtex.mapping_flags & MTEX_MAPPING_FLIP_X_RANDOM))
    {
      paint_runtime.tex_flip.mask_x = rng_->get_float() < 0.5f;
    }
    if (BKE_brush_mtex_flip_random_eligible(brush.mask_mtex) &&
        (brush.mask_mtex.mapping_flags & MTEX_MAPPING_FLIP_Y_RANDOM))
    {
      paint_runtime.tex_flip.mask_y = rng_->get_float() < 0.5f;
    }
    /* PBR channels share one mapping, so one pair of draws serves every channel of the dab. The
     * predicate is shared with #paint_supports_flip_randomness: this branch can also be reached
     * because a brush or Mask texture asked for random flips, while the PBR mapping itself is
     * object-space. Such a mapping takes no flip (see #BKE_brush_mtex_flip_x), so it must not
     * spend an RNG draw or change the runtime flip state here either. */
    if (BKE_brush_material_source_flip_random_eligible(material_paint)) {
      const int channel_flags = int(material_paint->shared_source_mapping.mapping_flags);
      if (channel_flags & MTEX_MAPPING_FLIP_X_RANDOM) {
        paint_runtime.tex_flip.channel_x = rng_->get_float() < 0.5f;
      }
      if (channel_flags & MTEX_MAPPING_FLIP_Y_RANDOM) {
        paint_runtime.tex_flip.channel_y = rng_->get_float() < 0.5f;
      }
    }
  }

  if (!location_sampled) {
    if (mode != PaintMode::Texture2D) {
      if (this->get_location(r_location, mouse, original_)) {
        location_success = true;
        *r_location_is_set = true;
      }
      else if (!paint_brush_type_require_location(brush, mode)) {
        location_success = true;
      }
    }
    else {
      zero_v3(r_location);
      location_success = true;
      /* don't set 'r_location_is_set', since we don't want to use the value. */
    }
  }

  return location_success && !is_dry_run;
}

static bool paint_stroke_use_dash(const eBrushStrokeType method)
{
  /* Only these stroke modes support dash lines */
  return ELEM(method, BRUSH_STROKE_SPACE, BRUSH_STROKE_LINE, BRUSH_STROKE_CURVE);
}

static bool paint_stroke_use_jitter(const PaintMode mode, const Brush &brush, const bool invert)
{
  bool use_jitter = brush.flag & BRUSH_ABSOLUTE_JITTER ? brush.jitter_absolute != 0 :
                                                         brush.jitter != 0;

  /* jitter-ed brush gives weird and unpredictable result for this
   * kinds of stroke, so manually disable jitter usage (sergey)
   *
   * `BRUSH_STROKE_CURVE_PATCH` belongs here for a stronger reason than the other two: its stroke
   * paints nothing at all (`ImageStrokeMethodHook::suppresses_dabs`). It RECORDS the gesture that
   * becomes the patch's control curve, and Curve Patch reads this very same `jitter` setting as
   * the per-stamp scatter it lays out along that curve. Left in, raising Jitter for the stamps
   * also scattered the anchor's recorded positions, and the curve built from them came out as a
   * wandering cloud of control points instead of the two-point line the gesture drew. */
  use_jitter &= (ELEM(brush.stroke_method,
                      BRUSH_STROKE_DRAG_DOT,
                      BRUSH_STROKE_ANCHORED,
                      BRUSH_STROKE_CURVE_PATCH)) == 0;
  use_jitter &= !ELEM(mode, PaintMode::Texture2D, PaintMode::Texture3D) ||
                !(invert && brush.image_brush_type == IMAGE_PAINT_BRUSH_TYPE_CLONE);

  return use_jitter;
}

float2 paint_stroke_jitter_pos(Paint *paint,
                               PaintMode mode,
                               const Brush &brush,
                               float pressure,
                               BrushStrokeMode stroke_mode,
                               float zoom_2d,
                               const float2 &mval)
{
  if (paint_stroke_use_jitter(mode, brush, stroke_mode == BrushStrokeMode::Invert)) {
    float factor = zoom_2d;

    if (brush.flag & BRUSH_JITTER_PRESSURE) {
      factor *= BKE_curvemapping_evaluateF(brush.curve_jitter, 0, pressure);
    }

    float2 jittered_position = BKE_brush_jitter_pos(*paint, brush, mval);

    /* XXX: meh, this is round about because
     * BKE_brush_jitter_pos isn't written in the best way to
     * be reused here */
    if (factor != 1.0f) {
      const float2 delta = (jittered_position - mval) * factor;
      return mval + delta;
    }
    return jittered_position;
  }

  return mval;
}

/* Put the location of the next stroke dot into the stroke RNA and apply it to the mesh */
void PaintStroke::add_step(bContext *C,
                           wmOperator *op,
                           const float2 mval,
                           const float pressure,
                           const std::optional<float> curve_point_radius)
{
  PRF_scope(ProfileCategory::Editor);
  const PaintMode mode = BKE_paintmode_get_active_from_context(C);
  const Brush &brush = *BKE_paint_brush_for_read(this->paint);
  bke::PaintRuntime *paint_runtime = this->paint->runtime;

/* the following code is adapted from texture paint. It may not be needed but leaving here
 * just in case for reference (code in texpaint removed as part of refactoring).
 * It's strange that only texpaint had these guards. */
#if 0
  /* special exception here for too high pressure values on first touch in
   * windows for some tablets, then we just skip first touch. */
  if (tablet && (pressure >= 0.99f) &&
      ((pop->s.brush.flag & BRUSH_SPACING_PRESSURE) ||
       BKE_brush_use_alpha_pressure(pop->s.brush) || BKE_brush_use_size_pressure(pop->s.brush)))
  {
    return;
  }

  /* This can be removed once fixed properly in
   * BKE_brush_painter_paint(
   *     BrushPainter *painter, BrushFunc func,
   *     float *pos, double time, float pressure, void *user);
   * at zero pressure we should do nothing 1/2^12 is 0.0002
   * which is the sensitivity of the most sensitive pen tablet available */
  if (tablet && (pressure < 0.0002f) &&
      ((pop->s.brush.flag & BRUSH_SPACING_PRESSURE) ||
       BKE_brush_use_alpha_pressure(pop->s.brush) || BKE_brush_use_size_pressure(pop->s.brush)))
  {
    return;
  }
#endif

  /* copy last position -before- jittering, or space fill code
   * will create too many dabs */
  this->last_mouse_position = mval;
  last_pressure_ = pressure;

  if (paint_stroke_use_scene_spacing(brush, mode)) {
    BLI_assert(mode != PaintMode::Texture2D);
    float3 world_space_position;

    if (this->get_location(world_space_position, this->last_mouse_position, original_)) {
      last_world_space_position_ = math::transform_point(this->vc.obact->object_to_world(),
                                                         world_space_position);
    }
    else {
      last_world_space_position_ += last_scene_spacing_delta_;
    }
  }

  /* Get jitter position (same as mval if no jitter is used). */
  float2 mouse_out = paint_stroke_jitter_pos(
      this->paint, mode, brush, pressure, stroke_mode_, zoom_2d_, mval);

  float3 location;
  bool is_location_is_set;
  paint_runtime->last_hit = update(
      C, brush, mode, mval, mouse_out, pressure, location, &is_location_is_set);
  if (is_location_is_set) {
    copy_v3_v3(paint_runtime->last_location, location);
  }
  if (!paint_runtime->last_hit) {
    /* For roll mapping, record the press position even during a "dry run" (e.g. rake angle not yet
     * established). update() sets is_location_is_set when the mesh was actually hit, so the 3D
     * location is valid. Without this, the first recorded roll point ends up one spacing step away
     * from the real mouse-down position. */
    if (need_roll_mapping() && is_location_is_set) {
      const float3 sn = (vc.obact && vc.obact->runtime->sculpt_session &&
                         vc.obact->runtime->sculpt_session->cache) ?
                            vc.obact->runtime->sculpt_session->cache->sculpt_normal :
                            float3(0);
      add_roll_point(mval,
                     mouse_out,
                     location,
                     sn,
                     paint_runtime->pixel_radius,
                     pressure,
                     pen_flip_,
                     tilt_.x,
                     tilt_.y);
    }
    return;
  }

  if (curve_point_radius) {
    paint_runtime->pixel_radius = paintcurve_radius_to_pixel_radius(
        this->paint, &brush, *curve_point_radius);
    /* Curve points replace the base radius after #update(). Apply the same per-dab factor here so
     * 2D and 3D curve strokes stay consistent; #stroke_cache_update skips its usual factor for
     * Curve because this radius is already randomized. */
    paint_runtime->pixel_radius *= paint_runtime->size_random_value;
  }

  {
    const float3 sn = (vc.obact && vc.obact->runtime->sculpt_session &&
                       vc.obact->runtime->sculpt_session->cache) ?
                          vc.obact->runtime->sculpt_session->cache->sculpt_normal :
                          float3(0);
    add_roll_point(mval,
                   mouse_out,
                   location,
                   sn,
                   paint_runtime->pixel_radius,
                   pressure,
                   pen_flip_,
                   tilt_.x,
                   tilt_.y);
  }

  if (need_roll_mapping()) {
    make_roll_spline(C);
  }

  /* Dash */
  bool add_step = true;
  if (paint_stroke_use_dash(this->stroke_method())) {
    const int dash_samples = tot_samples_ % brush.dash_samples;
    const float dash = float(dash_samples) / float(brush.dash_samples);
    if (dash > brush.dash_ratio) {
      add_step = false;
    }
  }

  if (!add_step) {
    ARegion *region = CTX_wm_region(C);
    if (region) {
      ED_region_tag_redraw(region);
    }
    tot_samples_++;
    return;
  }

  /* Select which recorded point becomes this dab. Roll mapping defers dabs behind the cursor by
   * `roll_half_points()` so the spline has forward context for smooth UV mapping; other strokes
   * simply use the point just recorded. */
  PaintStrokePoint *point;

  if (need_roll_mapping()) {
    constexpr int buf_cap = PAINT_MAX_INPUT_SAMPLES;
    const int half = roll_half_points();

    /* Wait until there are enough real spline segments ahead of the dab position to cover the full
     * brush footprint (~1 brush radius forward). This also handles the num_points_ < 4 case
     * (before any real segment exists), since half >= 5 for all spacing values. */
    if (num_points_ < half) {
      ARegion *region = CTX_wm_region(C);
      if (region) {
        ED_region_tag_redraw(region);
      }
      tot_samples_++;
      return;
    }

    /* Look back half the rolling window to keep the current position centered in the spline. When
     * there is not enough history, fall back to the oldest available point so painting begins
     * immediately. */
    const int oldest_idx = (cur_point_ - num_points_ + buf_cap) % buf_cap;
    int look_back;
    if (num_points_ <= half) {
      look_back = oldest_idx;
    }
    else {
      look_back = (cur_point_ - half + buf_cap) % buf_cap;
    }

    roll_->last_painted_roll_idx = look_back;
    point = &points_[look_back];
  }
  else {
    constexpr int cap = PAINT_MAX_INPUT_SAMPLES;
    point = &points_[(cur_point_ - 1 + cap) % cap];
  }

  /* Add to stroke */
  {
    PointerRNA itemptr;
    RNA_collection_add(op->ptr, "stroke", &itemptr);
    RNA_float_set(&itemptr, "size", point->size);
    RNA_float_set_array(&itemptr, "location", point->location);
    /* Mouse coordinates modified by the stroke type options. */
    RNA_float_set_array(&itemptr, "mouse", point->mouse_out);
    /* Original mouse coordinates. */
    RNA_float_set_array(&itemptr, "mouse_event", point->mouse_in);
    RNA_float_set(&itemptr, "pressure", point->pressure);
    RNA_float_set(&itemptr, "x_tilt", point->x_tilt);
    RNA_float_set(&itemptr, "y_tilt", point->y_tilt);

    this->dab_placed_ = true;
    this->update_step(op, &itemptr);

    /* don't record this for now, it takes up a lot of memory when doing long
     * strokes with small brush size, and operators have register disabled */
    RNA_collection_clear(op->ptr, "stroke");
  }

  tot_samples_++;
}

/* Returns zero if no sculpt changes should be made, non-zero otherwise */
static bool paint_smooth_stroke(const Brush &brush,
                                const PaintSample *sample,
                                const PaintMode mode,
                                const BrushSwitchMode brush_switch_mode,
                                const eBrushStrokeType method,
                                float zoom_2d,
                                float2 last_mouse_position,
                                float last_pressure,
                                float2 &r_mouse,
                                float &r_pressure)
{
  if (paint_supports_smooth_stroke(brush, mode, brush_switch_mode, method)) {
    const float radius = brush.smooth_stroke_radius * zoom_2d;
    const float u = brush.smooth_stroke_factor;

    if (brush.smooth_stroke_mode == BRUSH_SMOOTH_STROKE_CATCH_UP) {
      /* Catch-up smoothing: no dead zone, the painted point always chases the raw cursor with
       * the same per-event strength LAG mode steers with (1 - factor), and never lags more than
       * the radius behind — past that the step grows just enough to keep the distance. */
      const float2 delta = sample->mouse - last_mouse_position;
      const float dist = math::length(delta);
      float step = 1.0f - u;
      if (dist > radius && dist > 0.0f) {
        step = std::max(step, 1.0f - radius / dist);
      }
      r_mouse = last_mouse_position + delta * step;
      r_pressure = math::interpolate(sample->pressure, last_pressure, u);
    }
    else {
      /* If the mouse is moving within the radius of the last move,
       * don't update the mouse position. This allows sharp turns. */
      if (math::distance_squared(last_mouse_position, sample->mouse) < square_f(radius)) {
        return false;
      }

      r_mouse = math::interpolate(sample->mouse, last_mouse_position, u);
      r_pressure = math::interpolate(sample->pressure, last_pressure, u);
    }
  }
  else {
    r_mouse = sample->mouse;
    r_pressure = sample->pressure;
  }

  return true;
}

static float paint_space_stroke_spacing(const ViewContext &vc,
                                        const eBrushStrokeType method,
                                        const Paint *paint,
                                        const Brush *brush,
                                        float3 last_world_space_position,
                                        float zoom_2d,
                                        const float size_factor,
                                        const float pressure)
{
  const PaintMode mode = paint->runtime->paint_mode;

  float size_clamp = 0.0f;
  if (paint_stroke_use_scene_spacing(*brush, mode)) {
    const float3 last_object_space_position = math::transform_point(vc.obact->world_to_object(),
                                                                    last_world_space_position);
    size_clamp = object_space_radius_get(
        vc, *paint, *brush, last_object_space_position, size_factor);
  }
  else {
    /* brushes can have a minimum size of 1.0 but with pressure it can be smaller than a pixel
     * causing very high step sizes, hanging blender #32381. */
    size_clamp = max_ff(1.0f, BKE_brush_radius_get(paint, brush) * size_factor);
  }

  float spacing = brush->spacing;

  /* apply spacing pressure */
  if (method == BRUSH_STROKE_SPACE && brush->flag & BRUSH_SPACING_PRESSURE) {
    spacing = spacing * (1.5f - pressure);
  }

  /* Apply the per-dab spacing randomization drawn in #PaintStroke::update
   * (#Brush::spacing_random). The factor lands in [1 - amount, 1], so the spacing only shrinks.
   * Cloth brushes never reach this with a factor other than 1: their spacing below is
   * deliberately radius-independent, so #paint_supports_spacing_randomness excludes them. */
  spacing *= paint->runtime->spacing_random_value;

  if (cloth::is_cloth_deform_brush(*brush)) {
    /* The spacing in tools that use the cloth solver should not be affected by the brush radius to
     * avoid affecting the simulation update rate when changing the radius of the brush.
     * With a value of 100 and the brush default of 10 for spacing, a simulation step runs every 2
     * pixels movement of the cursor. */
    size_clamp = 100.0f;
  }

  /* stroke system is used for 2d paint too, so we need to account for
   * the fact that brush can be scaled there. */
  spacing *= zoom_2d;

  if (paint_stroke_use_scene_spacing(*brush, mode)) {
    /* Low pressure on size (with tablets) can cause infinite recursion in paint_space_stroke(),
     * see #129853. */
    return max_ff(FLT_EPSILON, size_clamp * spacing / 50.0f);
  }
  return max_ff(zoom_2d, size_clamp * spacing / 50.0f);
}

float paint_stroke_screen_spacing(const Paint &paint, const Brush &brush)
{
  /* The screen-space branch of #paint_space_stroke_spacing at the no-pressure input and without 2D
   * zoom, for callers that walk a line themselves and have no stroke to ask. */
  const float size_clamp = max_ff(1.0f, BKE_brush_radius_get(&paint, &brush));
  return max_ff(1.0f, size_clamp * brush.spacing / 50.0f);
}

static float paint_space_stroke_spacing_no_pressure(const ViewContext &vc,
                                                    const eBrushStrokeType method,
                                                    const Paint *paint,
                                                    const Brush *brush,
                                                    float3 last_world_space_position,
                                                    float zoom_2d)
{
  /* Unlike many paint pressure curves, spacing assumes that a stroke without pressure (e.g. with
   * the mouse, or with the setting turned off) represents an input of 0.5, not 1.0. */
  return paint_space_stroke_spacing(
      vc, method, paint, brush, last_world_space_position, zoom_2d, 1.0f, 0.5f);
}

static float paint_stroke_overlapped_curve(const Brush &br, const float x, const float spacing)
{
  /* Avoid division by small numbers, can happen
   * on some pen setups. See #105341.
   */

  const float clamped_spacing = max_ff(spacing, 0.1f);

  const int n = 100 / clamped_spacing;
  const float h = clamped_spacing / 50.0f;
  const float x0 = x - 1;

  float sum = 0;
  for (int i = 0; i < n; i++) {
    float xx = fabsf(x0 + i * h);

    if (xx < 1.0f) {
      sum += BKE_brush_curve_strength(&br, xx, 1);
    }
  }

  return sum;
}

float paint_stroke_integrate_overlap(const Brush &br, const float factor)
{
  const float spacing = br.spacing * factor;

  if (!(br.flag & BRUSH_SPACE_ATTEN && (br.spacing < 100))) {
    return 1.0;
  }

  constexpr int m = 10;
  float g = 1.0f / m;
  float max = 0;
  for (int i = 0; i < m; i++) {
    const float overlap = fabs(paint_stroke_overlapped_curve(br, i * g, spacing));

    max = std::max(overlap, max);
  }

  if (max == 0.0f) {
    return 1.0f;
  }
  return 1.0f / max;
}

static float paint_space_stroke_spacing_variable(ViewContext &vc,
                                                 const eBrushStrokeType method,
                                                 const Paint *paint,
                                                 const Brush *brush,
                                                 float3 last_world_space_position,
                                                 float zoom_2d,
                                                 const float last_pressure,
                                                 const float pressure,
                                                 const float pressure_delta,
                                                 const float length)
{
  if (BKE_brush_use_size_pressure(brush)) {
    /* Use the same floored pressure response as the dab radius: spacing computed from the raw
     * curve would pack dabs for a much smaller stamp than the one actually painted once
     * #Brush::size_min raises the low end of the curve. */
    const float max_size_factor = BKE_brush_size_pressure_evaluate(*brush, 1.0f);
    /* use pressure to modify size. set spacing so that at 100%, the circles
     * are aligned nicely with no overlap. for this the spacing needs to be
     * the average of the previous and next size. */
    const float s = paint_space_stroke_spacing(
        vc, method, paint, brush, last_world_space_position, zoom_2d, max_size_factor, pressure);
    const float q = s * pressure_delta / (2.0f * length);
    const float pressure_fac = (1.0f + q) / (1.0f - q);

    const float last_size_factor = BKE_brush_size_pressure_evaluate(*brush, last_pressure);
    const float new_size_factor = BKE_brush_size_pressure_evaluate(
        *brush, last_pressure * pressure_fac);

    /* average spacing */
    const float last_spacing = paint_space_stroke_spacing(
        vc, method, paint, brush, last_world_space_position, zoom_2d, last_size_factor, pressure);
    const float new_spacing = paint_space_stroke_spacing(
        vc, method, paint, brush, last_world_space_position, zoom_2d, new_size_factor, pressure);

    return 0.5f * (last_spacing + new_spacing);
  }

  /* no size pressure */
  return paint_space_stroke_spacing(
      vc, method, paint, brush, last_world_space_position, zoom_2d, 1.0f, pressure);
}

/*
 * For brushes with stroke spacing enabled, moves mouse in steps towards the final mouse location.
 *
 * TODO(perf): every iteration below runs the whole brush dispatch. Measured on 4K PBR strokes
 * (`DEBUG_PAINT_DAB_TIMING` in sculpt_paint_image.cc), a mouse event emits only ~1.2-2 dabs
 * (3.5-4.4 on a fast flick, 26 after a long jump), not the 10-20 this note used to assume, so
 * merging the dabs of an event into one application would save little. Not done.
 */
int PaintStroke::space_stroke(bContext *C,
                              wmOperator *op,
                              const float2 final_mouse,
                              const float final_pressure,
                              const std::optional<float3> pre_hit_world)
{
  PRF_scope(ProfileCategory::Editor);
  const ARegion *region = CTX_wm_region(C);
  bke::PaintRuntime *paint_runtime = this->paint->runtime;
  const Paint &paint = *BKE_paint_get_active_from_context(C);
  const PaintMode mode = BKE_paintmode_get_active_from_context(C);
  const Brush &brush = *BKE_paint_brush_for_read(&paint);

  float2 mouse_delta = final_mouse - this->last_mouse_position;
  float length = normalize_v2(mouse_delta);

  float3 world_space_position_delta;
  const bool use_scene_spacing = paint_stroke_use_scene_spacing(brush, mode);
  if (use_scene_spacing) {
    BLI_assert(mode != PaintMode::Texture2D);
    float3 world_space_position;
    bool hit;
    if (pre_hit_world) {
      /* #line_stroke_step ray-cast this exact mouse position already; reusing its hit keeps the
       * line step at one raycast per mousemove event. */
      hit = true;
      world_space_position = *pre_hit_world;
    }
    else {
      hit = this->get_location(world_space_position, final_mouse, original_);
      world_space_position = math::transform_point(this->vc.obact->object_to_world(),
                                                   world_space_position);
    }
    if (hit && stroke_over_mesh_) {
      world_space_position_delta = world_space_position - last_world_space_position_;
      length = math::length(world_space_position_delta);
      stroke_over_mesh_ = true;
    }
    else {
      length = 0.0f;
      world_space_position_delta = {0.0f, 0.0f, 0.0f};
      stroke_over_mesh_ = hit;
      if (stroke_over_mesh_) {
        last_world_space_position_ = world_space_position;
      }
    }
  }

  spacing_raw_ = brush.spacing * 0.01f;

  float pressure = last_pressure_;
  float pressure_delta = final_pressure - last_pressure_;
  const float no_pressure_spacing = paint_space_stroke_spacing_no_pressure(
      this->vc, this->stroke_method(), &paint, &brush, last_world_space_position_, zoom_2d_);
  int count = 0;
  /* Safety cap on iterations. paint_space_stroke_spacing() floors at FLT_EPSILON to avoid division
   * by zero (#129853), but that's not enough to prevent a multi-second hang when pen-lift pressure
   * -> 0 with size_pressure on. Cap at a large but finite number -- for any realistic brush this
   * is well above the dab count of a normal stroke. */
  constexpr int max_dabs_per_event = 10000;
  while (length > 0.0f && count < max_dabs_per_event) {
    const float spacing = paint_space_stroke_spacing_variable(this->vc,
                                                              this->stroke_method(),
                                                              &paint,
                                                              &brush,
                                                              last_world_space_position_,
                                                              zoom_2d_,
                                                              last_pressure_,
                                                              pressure,
                                                              pressure_delta,
                                                              length);
    BLI_assert(spacing >= 0.0f);

    if (length >= spacing) {
      float2 mouse;
      if (use_scene_spacing) {
        float3 final_world_space_position;
        world_space_position_delta = math::normalize(world_space_position_delta);
        final_world_space_position = world_space_position_delta * spacing +
                                     last_world_space_position_;
        ED_view3d_project_v2(region, final_world_space_position, mouse);

        last_scene_spacing_delta_ = world_space_position_delta * spacing;
      }
      else {
        mouse = this->last_mouse_position + mouse_delta * spacing;
      }
      pressure = last_pressure_ + (spacing / length) * pressure_delta;

      paint_runtime->overlap_factor = paint_stroke_integrate_overlap(
          brush, spacing / no_pressure_spacing);

      stroke_distance_ += spacing / zoom_2d_;
      this->add_step(C, op, mouse, pressure);

      length -= spacing;
      pressure = last_pressure_;
      pressure_delta = final_pressure - last_pressure_;

      count++;
    }
    else {
      break;
    }
  }

  return count;
}

static bool print_pressure_status_enabled()
{
  return U.tablet_flag & USER_TABLET_SHOW_DEBUG_VALUES;
}

/**** Public API ****/

static bool paint_stroke_uses_roll_texture_mapping(const Brush &brush)
{
  if (brush.mtex.tex != nullptr && brush.mtex.brush_map_mode == MTEX_MAP_MODE_ROLL) {
    return true;
  }
  if (BKE_brush_material_mask_texture_active(brush) &&
      brush.mask_mtex.brush_map_mode == MTEX_MAP_MODE_ROLL)
  {
    return true;
  }
  return false;
}

PaintStroke::PaintStroke(bContext *C, wmOperator *op, int event_type) : event_type_(event_type)
{
  this->depsgraph = CTX_data_ensure_evaluated_depsgraph(C);
  this->paint = BKE_paint_get_active_from_context(C);
  this->ups = &paint->unified_paint_settings;
  bke::PaintRuntime *paint_runtime = this->paint->runtime;
  this->brush = BKE_paint_brush(this->paint);
  RegionView3D *rv3d = CTX_wm_region_view3d(C);

  this->evil_C = C;
  this->vc = ED_view3d_viewcontext_init(C, this->depsgraph);
  this->object = CTX_data_active_object(C);
  this->scene = CTX_data_scene(C);

  stroke_mode_ = BrushStrokeMode(RNA_enum_get(op->ptr, "mode"));
  brush_switch_mode_ = BrushSwitchMode(RNA_enum_get(op->ptr, "brush_toggle"));

  const PaintMode mode = BKE_paintmode_get_active_from_context(C);
  if (PropertyRNA *line_prop = RNA_struct_find_property(op->ptr, "line_from_last")) {
    line_from_last_ = RNA_property_boolean_get(op->ptr, line_prop);
  }
  if (line_from_last_) {
    if (paint_brush_uses_shift_line(*this->brush, mode) &&
        paint_stroke_line_start_get(*this->paint, this->vc, line_anchor_.mouse))
    {
      /* The stroke runs as a Line stroke (see #stroke_method). The brush is shared, saved data and
       * is deliberately left alone. */
      line_anchor_.valid = true;
      line_anchor_.painted = paint_stroke_line_start_painted(*this->paint);
    }
    else {
      line_from_last_ = false;
    }
  }

  original_ = paint_brush_type_raycast_original(*this->brush, mode);

  float zoomx;
  float zoomy;
  get_imapaint_zoom(C, &zoomx, &zoomy);
  zoom_2d_ = std::max(zoomx, zoomy);

  /* Check here if color sampling the main brush should do color conversion. This is done here
   * to avoid locking up to get the image buffer during sampling. */
  paint_runtime->do_linear_conversion = false;
  paint_runtime->colorspace = nullptr;

  if (this->brush->mtex.tex && this->brush->mtex.tex->type == TEX_IMAGE &&
      this->brush->mtex.tex->ima)
  {
    ImBuf *tex_ibuf = BKE_image_acquire_ibuf(
        this->brush->mtex.tex->ima, &this->brush->mtex.tex->iuser, nullptr);
    if (tex_ibuf && tex_ibuf->float_data() == nullptr) {
      paint_runtime->do_linear_conversion = true;
      paint_runtime->colorspace = tex_ibuf->byte_buffer.colorspace;
    }
    BKE_image_release_ibuf(this->brush->mtex.tex->ima, tex_ibuf, nullptr);
  }

  /* Same reasoning as above: acquiring the image buffer during sampling would lock up. */
  BKE_brush_tex_aspect_correction_update(*this->paint, *this->brush);

  if (stroke_mode_ == BrushStrokeMode::Invert) {
    if (this->brush->stroke_method == BRUSH_STROKE_CURVE) {
      RNA_enum_set(op->ptr, "mode", int(BrushStrokeMode::Normal));
    }
  }
  /* initialize here */
  paint_runtime->overlap_factor = 1.0;
  paint_runtime->stroke_active = true;
  /* The bake planner defers the re-bake of rows with a CPU-computed effect while a stroke edits
   * their pixels. It works from a material alone and cannot read #Paint::runtime, so hand the
   * stroke state over. The flag is common to every stroke kind -- a sculpt stroke sets it too --
   * and to all windows and materials at once: only the deferral of CPU-effect rows reads it, so a
   * stroke that edits no pixel map changes nothing. #done and the destructor clear it. */
  BKE_paint_layers_bake_stroke_active_set(true);

  if (rv3d) {
    rv3d->rflag |= RV3D_PAINTING;
  }

  /* Preserve location from last stroke while applying and resetting
   * ups->average_stroke_counter to 1.
   */
  if (paint_runtime->average_stroke_counter) {
    mul_v3_fl(paint_runtime->average_stroke_accum,
              1.0f / float(paint_runtime->average_stroke_counter));
    paint_runtime->average_stroke_counter = 1;
  }

  /* initialize here to avoid initialization conflict with threaded strokes */
  bke::brush::common_pressure_curves_init(*this->brush);
  if (this->paint->flags & PAINT_USE_CAVITY_MASK) {
    BKE_curvemapping_init(this->paint->cavity_curve);
  }

  BKE_paint_set_overlay_override(eOverlayFlags(this->brush->overlay_flags));

  paint_runtime->start_pixel_radius = BKE_brush_radius_get(this->paint, this->brush);

  /* 3D Roll record path is built around SculptSession::cache->sculpt_normal and an object-space
   * `float3` location. The 2D Image Paint stroke has neither: its dab data comes from the
   * `mouse` property of the stroke RNA, and Roll mapping there is computed in
   * `ImagePaintStroke::update_step` against a UV trajectory built locally. Leaving the 3D path
   * enabled in Texture2D mode would either rely on null #StrokeCache (so the poly_3d / normal /
   * 3D-point knot stay (0,0,0) and nonsense tangent comes out) or trigger painter paths that
   * `Mesh::Runtime::sculpt_session` does not exist on, neither of which is correct.
   * ImagePaint-mode Roll is wired separately and never creates the state here. */
  const PaintMode roll_paint_mode = BKE_paintmode_get_active_from_context(C);
  const bool roll_is_3d_only = roll_paint_mode != PaintMode::Texture2D;
  if (roll_is_3d_only && (ELEM(this->brush->stroke_method, BRUSH_STROKE_ROLL) ||
                          (this->brush->stroke_method == BRUSH_STROKE_CURVE &&
                           paint_stroke_uses_roll_texture_mapping(*this->brush))))
  {
    /* The only place this is created; its existence is what #need_roll_mapping reports from here
     * on, so no separate flag can drift away from the state it describes. */
    roll_ = std::make_unique<RollStrokeState>();
    init_roll_cursors();
  }
}

PaintStroke::~PaintStroke()
{
  /* The stroke flag must not outlive the stroke object even on a path that never reached #done,
   * or the rows with a CPU-computed effect would stay deferred for good. Clearing is idempotent
   * after #done, which every regular ending runs first. */
  BKE_paint_layers_bake_stroke_active_set(false);
}

void PaintStroke::done(bContext *C, const bool is_cancel)
{
  PRF_scope(ProfileCategory::Editor);
  if (print_pressure_status_enabled()) {
    ED_workspace_status_text(C, nullptr);
  }
  bke::PaintRuntime *paint_runtime = this->paint->runtime;

  /* reset rotation here to avoid doing so in cursor display */
  if (this->brush) {
    if (!(this->brush->mtex.brush_angle_mode & MTEX_ANGLE_RAKE)) {
      paint_runtime->brush_rotation = 0.0f;
    }

    if (!(this->brush->mask_mtex.brush_angle_mode & MTEX_ANGLE_RAKE)) {
      paint_runtime->brush_rotation_sec = 0.0f;
    }
  }

  /* The per-dab size and strength random factors must not leak into the next stroke or the
   * cursor. */
  paint_runtime->size_random_value = 1.0f;
  paint_runtime->strength_random_value = 1.0f;
  paint_runtime->mask_influence_random_value = 1.0f;
  paint_runtime->spacing_random_value = 1.0f;
  paint_runtime->tex_flip = bke::BrushTexFlipState{};

  /* Still has the live stroke caches/undo data needed to raycast the end point. */
  if (!is_cancel) {
    this->record_last_stroke_end(C);
  }

  /* TODO: Is this stroke_started_ guard necessary? */
  if (stroke_started_) {
    this->redraw(true);
  }

  ed::sculpt_paint::ED_paint_curve_overlay_tag_redraw_all(C);

  this->done(is_cancel, stroke_started_);
  this->post_done(C, is_cancel, stroke_started_);

  if (RegionView3D *rv3d = CTX_wm_region_view3d(C)) {
    rv3d->rflag &= ~RV3D_PAINTING;
  }

  BKE_paint_set_overlay_override(eOverlayFlags(0));

  paint_runtime->draw_anchored = false;
  paint_runtime->stroke_active = false;
  /* The deferral of the CPU-effect rows ends with the stroke, whether it finished or was cancelled:
   * both paths run through #PaintStroke::done. */
  BKE_paint_layers_bake_stroke_active_set(false);

  /* The pixel edits of the stroke tag the images, but the last of those updates can have run while
   * the stroke was still active: the heavy planner's job start is skipped then. Run the same
   * backstop a scene update uses once the stroke is over, so a row left stale by the last dab does
   * not wait for an unrelated edit to start its bake. */
  if (!is_cancel && stroke_started_) {
    Main *bmain = CTX_data_main(C);
    wmWindowManager *wm = CTX_wm_manager(C);
    wmWindow *win = CTX_wm_window(C);
    if (bmain != nullptr && wm != nullptr && win != nullptr) {
      /* The stroke kept the rows that carry a CPU-computed effect live instead of recomputing the
       * effect at every dab. Now that it is over, the planner bakes them once, even while the
       * active marker stays inside their subtree; the heavy pass below is the same backstop a
       * scene update runs. */
      BKE_paint_layers_regenerate_tagged(*bmain);
      ed::material_bake::paint_layers_bake_jobs_ensure(*wm, win, *bmain);
      /* The inline bakes above (a row's synchronous content effect, every mask effect's grey) run
       * after the last redraw of the stroke, and a bake writes no event of its own: without a
       * notifier the preview keeps showing the pre-bake pixels until the user's next input --
       * switching the active row was the one that made it show up. The heavy rows are a job and
       * notify from their end callback; this covers the sync half. */
      WM_main_add_notifier(NC_MATERIAL | ND_SHADING, nullptr);
    }
  }

  /* Restore the default cursor if repositioning mode was still active when the stroke ended.
   * If Space (or the remapped hold-key) is still down, lock it until release so leftover
   * key-repeat / click events cannot invoke keymap items such as the asset shelf popover. */
  if (anchored_repositioning_) {
    if (anchored_reposition_event_type_ != EVENT_NONE) {
      WM_event_type_lock_until_release(CTX_wm_window(C), anchored_reposition_event_type_);
    }
    WM_cursor_set(CTX_wm_window(C), WM_CURSOR_DEFAULT);
    anchored_repositioning_ = false;
  }

  if (timer_) {
    WM_event_timer_remove(CTX_wm_manager(C), CTX_wm_window(C), timer_);
  }

  if (stroke_cursor_) {
    WM_paint_cursor_end(static_cast<wmPaintCursor *>(stroke_cursor_));
  }
  if (roll_) {
    if (roll_->roll_cursor) {
      WM_paint_cursor_end(static_cast<wmPaintCursor *>(roll_->roll_cursor));
    }
    if (roll_->debug_cursor) {
      WM_paint_cursor_end(static_cast<wmPaintCursor *>(roll_->debug_cursor));
    }
  }
}

eBrushStrokeType PaintStroke::stroke_method() const
{
  return line_from_last_ ? BRUSH_STROKE_LINE : eBrushStrokeType(this->brush->stroke_method);
}

void PaintStroke::record_last_stroke_end(bContext *C)
{
  if (!stroke_started_) {
    return;
  }
  if (this->brush == nullptr || this->paint == nullptr || this->paint->runtime == nullptr) {
    return;
  }
  if (!paint_brush_records_stroke_end(*this->brush, BKE_paintmode_get_active_from_context(C))) {
    return;
  }
  const ARegion *region = this->vc.region;
  if (region == nullptr) {
    return;
  }

  bke::PaintRuntime &runtime = *this->paint->runtime;
  /* The last *dab*, not the release position: the dab is where the paint visibly ends, so the next
   * line continues from there instead of overlapping the tail this stroke already covered (a
   * release point can sit up to one spacing past the last dab, or off the mesh entirely). */
  const float2 end_mouse = this->last_mouse_position;
  /* get_location() can promote the stroke to the object under the cursor; the endpoint record
   * must not change what the rest of stroke teardown sees. */
  Object *saved_object = this->object;
  Object *saved_obact = this->vc.obact;

  float3 world;
  bool world_valid = false;
  if (this->object != nullptr) {
    float3 location;
    if (this->get_location(location, end_mouse, false)) {
      Object *hit_object = this->object;
      if (hit_object != nullptr) {
        world = math::transform_point(hit_object->object_to_world(), location);
        world_valid = true;
      }
    }
  }
  /* The end can be off the mesh (e.g. a dab the raycast missed). Fall back to the last dab that did
   * hit, which is the visual stroke end. */
  if (!world_valid && runtime.last_hit && saved_object != nullptr) {
    world = math::transform_point(saved_object->object_to_world(), runtime.last_location);
    world_valid = true;
  }

  this->object = saved_object;
  this->vc.obact = saved_obact;

  /* Whether the recorded point has paint on it: any dab of this stroke covers it. A line stroke
   * that placed none re-records the previous anchor (#last_mouse_position stays at the line start
   * in that case), so its painted state carries over instead of turning a painted anchor bare. */
  const bool painted = this->dab_placed_ ||
                       (this->line_from_last_ && this->line_anchor_.valid &&
                        this->line_anchor_.painted);
  const PaintStrokeLineEndState end_state = painted ? PaintStrokeLineEndState::Painted :
                                                      PaintStrokeLineEndState::Marked;

  paint_stroke_line_end_set(*this->paint,
                            end_mouse,
                            int2(region->winx, region->winy),
                            world_valid ? &world.x : nullptr,
                            end_state);
}

static bool curves_sculpt_brush_uses_spacing(const eBrushCurvesSculptType tool)
{
  return ELEM(tool, CURVES_SCULPT_BRUSH_TYPE_ADD, CURVES_SCULPT_BRUSH_TYPE_DENSITY);
}

bool paint_space_stroke_enabled(const Brush &br, const PaintMode mode)
{
  return paint_space_stroke_enabled(br, mode, eBrushStrokeType(br.stroke_method));
}

bool paint_space_stroke_enabled(const Brush &br,
                                const PaintMode mode,
                                const eBrushStrokeType method)
{
  /* Roll is a spaced stroke: dabs are placed along the freehand path by spacing, same as Space.
   * It rides the same #space_stroke() -> #add_step() path, which records the roll polyline. */
  if (!ELEM(method, BRUSH_STROKE_SPACE, BRUSH_STROKE_ROLL)) {
    return false;
  }

  if (br.sculpt_brush_type == SCULPT_BRUSH_TYPE_CLOTH || cloth::is_cloth_deform_brush(br)) {
    /* The Cloth Brush is a special case for stroke spacing. Even if it has grab modes which do
     * not support dynamic size, stroke spacing needs to be enabled so it is possible to control
     * whether the simulation runs constantly or only when the brush moves when using the cloth
     * grab brushes. */
    return true;
  }

  if (mode == PaintMode::SculptCurves &&
      !curves_sculpt_brush_uses_spacing(eBrushCurvesSculptType(br.curves_sculpt_brush_type)))
  {
    return false;
  }

  if (ELEM(mode, PaintMode::GPencil, PaintMode::SculptGPencil)) {
    /* No spacing needed for now. */
    return false;
  }

  return paint_supports_dynamic_size(br, mode);
}

static bool sculpt_is_grab_tool(const Brush &br)
{
  if (br.sculpt_brush_type == SCULPT_BRUSH_TYPE_CLOTH &&
      br.cloth_deform_type == BRUSH_CLOTH_DEFORM_GRAB)
  {
    return true;
  }
  return ELEM(br.sculpt_brush_type,
              SCULPT_BRUSH_TYPE_GRAB,
              SCULPT_BRUSH_TYPE_ELASTIC_DEFORM,
              SCULPT_BRUSH_TYPE_POSE,
              SCULPT_BRUSH_TYPE_BOUNDARY,
              SCULPT_BRUSH_TYPE_THUMB,
              SCULPT_BRUSH_TYPE_ROTATE,
              SCULPT_BRUSH_TYPE_SNAKE_HOOK);
}

bool paint_supports_dynamic_size(const Brush &br, const PaintMode mode)
{
  if (br.stroke_method == BRUSH_STROKE_ANCHORED) {
    return false;
  }

  switch (mode) {
    case PaintMode::Sculpt:
      return bke::brush::supports_size_pressure(br);
      break;

    case PaintMode::Texture2D: /* fall through */
    case PaintMode::Texture3D:
      if ((br.image_brush_type == IMAGE_PAINT_BRUSH_TYPE_FILL) && (br.flag & BRUSH_USE_GRADIENT)) {
        return false;
      }
      break;

    default:
      break;
  }
  return true;
}

bool paint_supports_smooth_stroke(const Brush &brush,
                                  const PaintMode mode,
                                  const BrushSwitchMode brush_switch_mode)
{
  return paint_supports_smooth_stroke(
      brush, mode, brush_switch_mode, eBrushStrokeType(brush.stroke_method));
}

bool paint_supports_smooth_stroke(const Brush &brush,
                                  const PaintMode mode,
                                  const BrushSwitchMode brush_switch_mode,
                                  const eBrushStrokeType method)
{
  /* The grease pencil draw tool needs to enable this when the `stroke_mode` is set to
   * `BrushSwitchMode::Smooth`. */
  if (mode == PaintMode::GPencil &&
      eBrushGPaintType(brush.gpencil_brush_type) == GPAINT_BRUSH_TYPE_DRAW &&
      brush_switch_mode == BrushSwitchMode::Smooth)
  {
    return true;
  }
  if (!(brush.flag & BRUSH_SMOOTH_STROKE) ||
      ELEM(method, BRUSH_STROKE_ANCHORED, BRUSH_STROKE_DRAG_DOT, BRUSH_STROKE_LINE))
  {
    return false;
  }

  switch (mode) {
    case PaintMode::Sculpt:
      if (sculpt_is_grab_tool(brush)) {
        return false;
      }
      break;
    default:
      break;
  }
  return true;
}

bool paint_supports_texture(const PaintMode mode)
{
  /* omit: PAINT_WEIGHT, PAINT_SCULPT_UV, PAINT_INVALID */
  return ELEM(
      mode, PaintMode::Sculpt, PaintMode::Vertex, PaintMode::Texture3D, PaintMode::Texture2D);
}

bool paint_supports_dynamic_tex_coords(const Brush &br, const PaintMode mode)
{
  if (br.stroke_method == BRUSH_STROKE_ANCHORED) {
    return false;
  }

  switch (mode) {
    case PaintMode::Sculpt:
      if (sculpt_is_grab_tool(br)) {
        return false;
      }
      break;
    default:
      break;
  }
  return true;
}

bool paint_supports_stroke_randomness(const Brush &br, const PaintMode mode)
{
  /* Same gate as the texture coordinate randomization, plus Drag Dot: it places a single dab, and
   * the UI hides the randoms for it through the brush "has_jitter" capability. Curve Patch is
   * excluded too: its stroke only records the gesture that becomes the control curve, and the
   * stamps laid out along that curve apply these same fields themselves, so randomizing the
   * recorded gesture would apply them twice. */
  return paint_supports_dynamic_tex_coords(br, mode) &&
         !ELEM(br.stroke_method, BRUSH_STROKE_DRAG_DOT, BRUSH_STROKE_CURVE_PATCH);
}

bool paint_supports_spacing_randomness(const Brush &br, const PaintMode mode)
{
  return paint_supports_stroke_randomness(br, mode) && !cloth::is_cloth_deform_brush(br);
}

bool paint_supports_flip_randomness(const Brush &br, const PaintMode mode)
{
  /* The same gate as the other stroke randoms, minus the kinds that never re-sample a texture: an
   * anchored or grab-like stroke keeps its texture coordinates fixed, Drag Dot places a single dab,
   * Curve Patch paints its stamps from its own sampler, and cloth does not read the brush texture
   * at all. A slot without a texture draws nothing, so it must not consume RNG either. */
  if (!paint_supports_stroke_randomness(br, mode) || cloth::is_cloth_deform_brush(br)) {
    return false;
  }
  /* The per-slot rules live in BKE next to the sampling helpers, so this gate and the draws in
   * #PaintStroke::update cannot drift apart: an ineligible slot (no texture, or a #MTEX_MAP_MODE_3D
   * mapping that takes no flip) must not enable the RNG, and the draws skip it for the same
   * reason. PBR channel sources are placed by the shared mapping, not by a slot texture. */
  return BKE_brush_mtex_flip_random_eligible(br.mtex) ||
         BKE_brush_mtex_flip_random_eligible(br.mask_mtex) ||
         BKE_brush_material_source_flip_random_eligible(br.material_paint);
}

enum {
  PAINT_STROKE_MODAL_CANCEL = 1,
  PAINT_STROKE_MODAL_ANCHOR_REPOSITION,
};

static bool paint_stroke_modal_item_poll(const wmOperator *op, const int value)
{
  if (value != PAINT_STROKE_MODAL_ANCHOR_REPOSITION) {
    return true;
  }
  const PaintStroke *stroke = static_cast<const PaintStroke *>(op->customdata);
  if (stroke == nullptr || stroke->brush == nullptr) {
    return false;
  }
  return stroke->brush->stroke_method == BRUSH_STROKE_ANCHORED;
}

wmKeyMap *paint_stroke_modal_keymap(wmKeyConfig *keyconf)
{
  static const EnumPropertyItem modal_items[] = {
      {PAINT_STROKE_MODAL_CANCEL, "CANCEL", 0, "Cancel", "Cancel and undo a stroke in progress"},
      {PAINT_STROKE_MODAL_ANCHOR_REPOSITION,
       "ANCHOR_REPOSITION",
       0,
       "Reposition Anchor",
       "Hold to move the anchored brush without changing size or rotation"},
      {0, nullptr, 0, nullptr, nullptr},
  };

  wmKeyMap *keymap = WM_modalkeymap_ensure(keyconf, "Paint Stroke Modal", modal_items);
  keymap->poll_modal_item = paint_stroke_modal_item_poll;

  if (WM_modalkeymap_find_propvalue(keymap, PAINT_STROKE_MODAL_ANCHOR_REPOSITION) == nullptr) {
    KeyMapItem_Params params{};
    params.type = EVT_SPACEKEY;
    params.value = KM_ANY;
    params.modifier = KM_ANY;
    params.direction = KM_ANY;
    WM_modalkeymap_add_item(keymap, &params, PAINT_STROKE_MODAL_ANCHOR_REPOSITION);
  }

  return keymap;
}

void PaintStroke::add_sample(const int input_samples,
                             const float x,
                             const float y,
                             const float pressure)
{
  PRF_scope(ProfileCategory::Editor);
  PaintSample *sample = &samples_[cur_sample_];
  const int max_samples = std::clamp(input_samples, 1, PAINT_MAX_INPUT_SAMPLES);

  sample->mouse[0] = x;
  sample->mouse[1] = y;
  sample->pressure = pressure;

  cur_sample_++;
  if (cur_sample_ >= max_samples) {
    cur_sample_ = 0;
  }
  if (num_samples_ < max_samples) {
    num_samples_++;
  }
}

void PaintStroke::calc_average_sample(PaintSample *average)
{
  BLI_assert(num_samples_ > 0);

  for (int i = 0; i < num_samples_; i++) {
    average->mouse += samples_[i].mouse;
    average->pressure += samples_[i].pressure;
  }

  average->mouse /= num_samples_;
  average->pressure /= num_samples_;

  // printf("avg=(%f, %f), num=%d\n", average->mouse[0], average->mouse[1], stroke->num_samples);
}

/**
 * Slightly different version of spacing for line/curve strokes,
 * makes sure the dabs stay on the line path.
 */
void PaintStroke::lines_spacing(bContext *C,
                                wmOperator *op,
                                const float spacing,
                                float *length_residue,
                                const float2 old_pos,
                                const float2 new_pos,
                                const std::optional<float> old_curve_radius,
                                const std::optional<float> new_curve_radius)
{
  PRF_scope(ProfileCategory::Editor);
  Paint *paint = BKE_paint_get_active_from_context(C);
  bke::PaintRuntime *paint_runtime = paint->runtime;
  const Brush &brush = *BKE_paint_brush(paint);
  const PaintMode mode = BKE_paintmode_get_active_from_context(C);
  const ARegion *region = CTX_wm_region(C);

  const bool use_scene_spacing = paint_stroke_use_scene_spacing(brush, mode);
  const bool use_curve_radius = old_curve_radius && new_curve_radius;

  float2 mouse_delta;
  float length;
  float segment_length = 0.0f;
  float3 world_space_position_delta;
  float3 world_space_position_old;

  this->last_mouse_position = old_pos;

  if (use_scene_spacing) {
    BLI_assert(mode != PaintMode::Texture2D);
    const bool hit_old = this->get_location(world_space_position_old, old_pos, original_);

    float3 world_space_position_new;
    const bool hit_new = this->get_location(world_space_position_new, new_pos, original_);

    world_space_position_old = math::transform_point(this->vc.obact->object_to_world(),
                                                     world_space_position_old);
    world_space_position_new = math::transform_point(this->vc.obact->object_to_world(),
                                                     world_space_position_new);
    if (hit_old && hit_new && stroke_over_mesh_) {
      world_space_position_delta = world_space_position_new - world_space_position_old;
      length = math::length(world_space_position_delta);
      stroke_over_mesh_ = true;
    }
    else {
      length = 0.0f;
      world_space_position_delta = {0.0f, 0.0f, 0.0f};
      stroke_over_mesh_ = hit_new;
      if (stroke_over_mesh_) {
        last_world_space_position_ = world_space_position_old;
      }
    }
  }
  else {
    mouse_delta = new_pos - old_pos;
    mouse_delta = math::normalize_and_get_length(mouse_delta, length);
  }

  BLI_assert(length >= 0.0f);

  if (length == 0.0f) {
    return;
  }

  segment_length = length;

  float2 mouse;
  while (length > 0.0f) {
    float dab_spacing = spacing;
    if (use_curve_radius) {
      const float t = segment_length > 0.0f ?
                          clamp_f((segment_length - length) / segment_length, 0.0f, 1.0f) :
                          0.0f;
      const float curve_radius = math::interpolate(*old_curve_radius, *new_curve_radius, t);
      const float size_factor = paintcurve_radius_to_size_factor(paint, &brush, curve_radius);
      dab_spacing = paint_space_stroke_spacing(this->vc,
                                               this->stroke_method(),
                                               paint,
                                               &brush,
                                               last_world_space_position_,
                                               zoom_2d_,
                                               size_factor,
                                               0.5f);
    }

    float spacing_final = dab_spacing - *length_residue;
    length += *length_residue;
    *length_residue = 0.0;

    if (length >= dab_spacing) {
      if (use_scene_spacing) {
        world_space_position_delta = math::normalize(world_space_position_delta);
        const float3 final_world_space_position = world_space_position_delta * spacing_final +
                                                  world_space_position_old;
        ED_view3d_project_v2(region, final_world_space_position, mouse);
      }
      else {
        mouse = this->last_mouse_position + mouse_delta * spacing_final;
      }

      paint_runtime->overlap_factor = paint_stroke_integrate_overlap(brush, 1.0);

      stroke_distance_ += dab_spacing / zoom_2d_;

      std::optional<float> dab_curve_radius;
      if (use_curve_radius) {
        const float t = segment_length > 0.0f ?
                            clamp_f((segment_length - length + spacing_final) / segment_length,
                                    0.0f,
                                    1.0f) :
                            0.0f;
        dab_curve_radius = math::interpolate(*old_curve_radius, *new_curve_radius, t);
      }
      this->add_step(C, op, mouse, 1.0, dab_curve_radius);

      length -= dab_spacing;
      spacing_final = dab_spacing;
    }
    else {
      break;
    }
  }

  *length_residue = length;
}

bool PaintStroke::get_world_location(float3 &r_world, const float2 &mouse)
{
  /* #get_location can promote the stroke to the object under the cursor, so the transform has to
   * read #vc.obact after the call, never before. */
  float3 location;
  if (!this->get_location(location, mouse, original_)) {
    return false;
  }
  r_world = math::transform_point(this->vc.obact->object_to_world(), location);
  return true;
}

bool PaintStroke::line_progress_project(bContext *C,
                                        const float2 &mouse,
                                        std::optional<float3> &r_world_cursor)
{
  r_world_cursor = std::nullopt;

  const PaintMode mode = BKE_paintmode_get_active_from_context(C);
  const Brush &brush = *BKE_paint_brush_for_read(this->paint);
  /* Scene spacing marches its dabs between world-space positions, so when the anchor raycast
   * succeeded at stroke start, both the back-toward-anchor guard and the projection have to run
   * on the 3D line through the anchor: a screen-space metric there would judge "ahead of the
   * progress" in a space the dabs are not measured in. */
  if (paint_stroke_use_scene_spacing(brush, mode) && this->line_anchor_.world_valid) {
    float3 world_cursor;
    if (!this->get_world_location(world_cursor, mouse)) {
      /* No world point for the cursor: projecting one of the two states but not the other would
       * leave them describing different points, so a miss moves neither. */
      return false;
    }
    const float3 world_delta = world_cursor - this->line_anchor_.world;
    const float world_dist = math::length(world_delta);
    const float world_progress = math::length(this->last_world_space_position_ -
                                              this->line_anchor_.world);
    /* At or behind the progress means the cursor moved back toward the anchor, whose part of the
     * line is painted already; it also keeps the division below away from a zero length. */
    if (world_dist <= world_progress) {
      return false;
    }
    this->last_world_space_position_ = this->line_anchor_.world +
                                       world_delta * (world_progress / world_dist);
    r_world_cursor = world_cursor;
    return true;
  }

  const float2 line_delta = mouse - this->line_anchor_.mouse;
  const float line_dist = math::length(line_delta);
  const float progress = math::length(this->last_mouse_position - this->line_anchor_.mouse);
  /* At or behind the progress means the cursor moved back toward the anchor, whose part of the
   * line is painted already; it also keeps the division below away from a zero length. */
  if (line_dist <= progress) {
    return false;
  }
  this->last_mouse_position = this->line_anchor_.mouse + line_delta * (progress / line_dist);
  return true;
}

bool PaintStroke::line_switch_from_freehand(const Brush &brush, const PaintMode mode)
{
  /* Texture Fill paints at stroke end, so there is no placed dab to continue a line from. A Line
   * method brush already has its own press-to-release gesture. */
  if (this->line_from_last_ || !this->stroke_started_ ||
      brush.stroke_method == BRUSH_STROKE_LINE ||
      brush.sculpt_brush_type == SCULPT_BRUSH_TYPE_TEXTURE_FILL ||
      !paint_brush_uses_shift_line(brush, mode))
  {
    return false;
  }

  /* The anchor stays in place when Shift is released again: flipping back would leave a kink. */
  this->line_from_last_ = true;
  this->line_anchor_.world_valid = false;

  float2 previous_end;
  if (this->last_mouse_position == this->press_mouse_ &&
      paint_stroke_line_start_get(*this->paint, this->vc, previous_end))
  {
    /* Shift came in right after the press, before the cursor moved: the user meant a Shift+click,
     * so continue the previous stroke's end like one instead of starting a detached line here. */
    this->line_anchor_.mouse = previous_end;
    this->line_anchor_.painted = paint_stroke_line_start_painted(*this->paint);
    this->last_mouse_position = previous_end;
    float3 world_anchor;
    if (paint_stroke_use_scene_spacing(brush, mode) &&
        this->get_world_location(world_anchor, previous_end))
    {
      last_world_space_position_ = world_anchor;
      this->line_anchor_.world = world_anchor;
      this->line_anchor_.world_valid = true;
      stroke_over_mesh_ = true;
    }
  }
  else {
    /* Shift after the stroke has been drawn: the point it is at becomes the anchor, so the rest of
     * the stroke is a straight line instead of a hybrid of freehand and line. */
    this->line_anchor_.mouse = this->last_mouse_position;
    this->line_anchor_.painted = this->dab_placed_;
    if (paint_stroke_use_scene_spacing(brush, mode) && stroke_over_mesh_) {
      this->line_anchor_.world = last_world_space_position_;
      this->line_anchor_.world_valid = true;
    }
  }
  this->line_anchor_.valid = true;
  return true;
}

int PaintStroke::line_stroke_step(bContext *C,
                                  wmOperator *op,
                                  const float2 &mouse,
                                  const float pressure)
{
  /* #space_stroke aims each event's dabs from the last placed dab straight at the cursor: with the
   * cursor of a held Shift+line swinging sideways, they would trace the hand path like a freehand
   * stroke. Projecting the progress point onto the current anchor->cursor line keeps the dabs on
   * the line (a sideways move rotates it around the anchor) and preserves its distance from the
   * anchor, so the back-toward-anchor guard in #line_progress_project keeps its meaning. */
  std::optional<float3> world_cursor;
  if (!this->line_progress_project(C, mouse, world_cursor)) {
    return 0;
  }
  return this->space_stroke(C, op, mouse, pressure, world_cursor);
}

void PaintStroke::line_end(bContext *C, wmOperator *op, const float2 mouse)
{
  PRF_scope(ProfileCategory::Editor);
  Brush *br = this->brush;
  bke::PaintRuntime *paint_runtime = this->paint->runtime;
  if (stroke_started_ && this->stroke_method() == BRUSH_STROKE_LINE) {
    paint_runtime->overlap_factor = paint_stroke_integrate_overlap(*br, 1.0);

    if (this->line_from_last_) {
      /* A Shift+line has been painting since the anchor; only its last, sub-spacing residue is
       * left to place here. */
      this->line_stroke_step(C, op, mouse, 1.0f);
      return;
    }

    this->add_step(C, op, this->last_mouse_position, 1.0);
    this->space_stroke(C, op, mouse, 1.0);
  }
}

bool PaintStroke::curve_end(bContext *C, wmOperator *op)
{
  PRF_scope(ProfileCategory::Editor);
  const Brush &br = *this->brush;
  if (br.stroke_method != BRUSH_STROKE_CURVE) {
    return false;
  }

  Paint *paint = BKE_paint_get_active_from_context(C);
  bke::PaintRuntime *paint_runtime = paint->runtime;
  const PaintMode mode = paint_runtime->paint_mode;
  const float no_pressure_spacing = paint_space_stroke_spacing_no_pressure(
      this->vc, this->stroke_method(), paint, this->brush, last_world_space_position_, zoom_2d_);
  const PaintCurve *pc = br.paint_curve;

  if (!pc) {
    return true;
  }

  /* Object-space paint curves cannot be evaluated in an Image Editor, which has no 3D projection
   * context. A new curve created there is converted to screen space by the add-point operator. */
  if (paintcurve_uses_3d_geometry(pc) && this->vc.rv3d == nullptr) {
    return true;
  }

  if (need_roll_mapping()) {
    spacing_raw_ = br.spacing * 0.01f;
  }

  auto finish_curve_roll_stroke = [&]() {
    if (need_roll_mapping() && stroke_started_) {
      const float2 finish_mouse(this->last_mouse_position[0], this->last_mouse_position[1]);
      this->finish_roll_stroke(C, op, finish_mouse, 1.0f);
    }
  };

  /* 3D stroke path — view-independent curve shape. */
  if (paintcurve_uses_3d_geometry(pc)) {
    Object *ob = this->vc.obact;
    const float (*ob_to_world)[4] = ob->object_to_world().ptr();

    const bke::CurvesGeometry &geom = pc->geometry.wrap();
    const Span<float3> eval = geom.evaluated_positions();
    const OffsetIndices<int> evaluated_points_by_curve = geom.evaluated_points_by_curve();

    Vector<float> eval_radii(eval.size());
    geom.ensure_can_interpolate_to_evaluated();
    const VArray<float> radii = *geom.attributes().lookup_or_default<float>(
        "radius", bke::AttrDomain::Point, PAINT_CURVE_RADIUS_DEFAULT);
    geom.interpolate_to_evaluated(VArraySpan(radii), eval_radii.as_mutable_span());

    paint_runtime->overlap_factor = paint_stroke_integrate_overlap(br, 1.0);
    float length_residue = 0.0f;

    Vector<float2> screen(eval.size());
    for (const int k : eval.index_range()) {
      float world_pos[3];
      mul_v3_m4v3(world_pos, ob_to_world, eval[k]);
      ED_view3d_project_v2(this->vc.region, world_pos, screen[k]);
    }

    for (const int curve_i : geom.curves_range()) {
      const IndexRange eval_range = evaluated_points_by_curve[curve_i];
      for (int j = eval_range.start(); j + 1 < eval_range.one_after_last(); j++) {
        float *cur = &screen[j].x;
        float *next = &screen[j + 1].x;
        const float radius_cur = eval_radii[j];
        const float radius_next = eval_radii[j + 1];
        if (!stroke_started_) {
          last_pressure_ = 1.0;
          copy_v2_v2(this->last_mouse_position, cur);

          if (paint_stroke_use_scene_spacing(br, mode)) {
            BLI_assert(mode != PaintMode::Texture2D);
            stroke_over_mesh_ = this->get_location(last_world_space_position_, cur, original_);
            mul_m4_v3(this->vc.obact->object_to_world().ptr(), last_world_space_position_);
          }

          stroke_started_ = this->test_start(op, this->last_mouse_position);

          if (stroke_started_) {
            this->add_step(C, op, cur, 1.0, radius_cur);
            this->lines_spacing(
                C, op, no_pressure_spacing, &length_residue, cur, next, radius_cur, radius_next);
          }
        }
        else {
          this->lines_spacing(
              C, op, no_pressure_spacing, &length_residue, cur, next, radius_cur, radius_next);
        }
      }
    }

    finish_curve_roll_stroke();
    this->done(C, false);
    return true;
  }

  paint_runtime->overlap_factor = paint_stroke_integrate_overlap(br, 1.0);

  float length_residue = 0.0f;

  Vector<PaintCurvePoint> stroke_screen_points;
  paintcurve_build_screen_points(pc, &this->vc, stroke_screen_points);

  const bool do_roll_texture = need_roll_mapping();

  paintcurve_foreach_bezier_segment(pc, [&](const int point_a, const int point_b) {
    const PaintCurvePoint *pcp = &stroke_screen_points[point_a];
    const PaintCurvePoint *pcp_next = &stroke_screen_points[point_b];
    const float radius_a = paintcurve_get_point_radius(pc, point_a);
    const float radius_b = paintcurve_get_point_radius(pc, point_b);
    float data[(PAINT_CURVE_NUM_SEGMENTS + 1) * 2];
    float tangents[(PAINT_CURVE_NUM_SEGMENTS + 1) * 2];
    bool do_rake = false;

    for (int j = 0; j < 2; j++) {
      BKE_curve_forward_diff_bezier(pcp->bez.vec[1][j],
                                    pcp->bez.vec[2][j],
                                    pcp_next->bez.vec[0][j],
                                    pcp_next->bez.vec[1][j],
                                    data + j,
                                    PAINT_CURVE_NUM_SEGMENTS,
                                    sizeof(float[2]));
    }

    if (!do_roll_texture && ((br.mtex.brush_angle_mode & MTEX_ANGLE_RAKE) ||
                             (br.mask_mtex.brush_angle_mode & MTEX_ANGLE_RAKE)))
    {
      do_rake = true;
      for (int j = 0; j < 2; j++) {
        BKE_curve_forward_diff_tangent_bezier(pcp->bez.vec[1][j],
                                              pcp->bez.vec[2][j],
                                              pcp_next->bez.vec[0][j],
                                              pcp_next->bez.vec[1][j],
                                              tangents + j,
                                              PAINT_CURVE_NUM_SEGMENTS,
                                              sizeof(float[2]));
      }
    }

    for (int j = 0; j < PAINT_CURVE_NUM_SEGMENTS; j++) {
      const float t = float(j) / float(PAINT_CURVE_NUM_SEGMENTS);
      const float t_next = float(j + 1) / float(PAINT_CURVE_NUM_SEGMENTS);
      const float radius_j = math::interpolate(radius_a, radius_b, t);
      const float radius_j_next = math::interpolate(radius_a, radius_b, t_next);

      if (do_rake) {
        const float rotation = atan2f(tangents[2 * j + 1], tangents[2 * j]) + float(0.5f * M_PI);
        paint_update_brush_rake_rotation(*paint, br, rotation);
      }

      if (!stroke_started_) {
        last_pressure_ = 1.0;
        copy_v2_v2(this->last_mouse_position, data + 2 * j);

        if (paint_stroke_use_scene_spacing(br, mode)) {
          BLI_assert(mode != PaintMode::Texture2D);
          stroke_over_mesh_ = this->get_location(
              last_world_space_position_, data + 2 * j, original_);
          mul_m4_v3(this->vc.obact->object_to_world().ptr(), last_world_space_position_);
        }

        stroke_started_ = this->test_start(op, this->last_mouse_position);

        if (stroke_started_) {
          this->add_step(C, op, data + 2 * j, 1.0, radius_j);
          this->lines_spacing(C,
                              op,
                              no_pressure_spacing,
                              &length_residue,
                              data + 2 * j,
                              data + 2 * (j + 1),
                              radius_j,
                              radius_j_next);
        }
      }
      else {
        this->lines_spacing(C,
                            op,
                            no_pressure_spacing,
                            &length_residue,
                            data + 2 * j,
                            data + 2 * (j + 1),
                            radius_j,
                            radius_j_next);
      }
    }
  });

  finish_curve_roll_stroke();
  this->done(C, false);

  return true;
}

static void paint_stroke_line_constrain(float2 last_mouse_position,
                                        float2 &constrained_pos,
                                        float2 &mouse)
{
  float2 line = mouse - last_mouse_position;
  float angle = atan2f(line[1], line[0]);
  const float len = math::length(line);

  /* divide angle by PI/4 */
  angle = 4.0f * angle / float(M_PI);

  /* now take residue */
  const float res = angle - floorf(angle);

  /* residue decides how close we are at a certain angle */
  if (res <= 0.5f) {
    angle = floorf(angle) * float(M_PI_4);
  }
  else {
    angle = (floorf(angle) + 1.0f) * float(M_PI_4);
  }

  mouse[0] = constrained_pos[0] = len * cosf(angle) + last_mouse_position[0];
  mouse[1] = constrained_pos[1] = len * sinf(angle) + last_mouse_position[1];
}

void PaintStroke::anchored_reposition_begin(bContext *C, const float2 &mouse, const short event_type)
{
  Paint *paint = BKE_paint_get_active_from_context(C);
  bke::PaintRuntime &paint_runtime = *paint->runtime;

  anchored_repositioning_ = true;
  anchored_reposition_event_type_ = event_type;
  anchored_saved_radius_ = paint_runtime.anchored_size;
  anchored_saved_rotation_ = paint_runtime.brush_rotation;
  anchored_visual_offset_ = initial_mouse_ - mouse;

  WM_cursor_set(CTX_wm_window(C), WM_CURSOR_NSEW_SCROLL);
  {
    WorkspaceStatus status(C);
    status.item(IFACE_("Release Space to confirm position"), ICON_EVENT_SPACEKEY);
  }
}

void PaintStroke::anchored_reposition_end(bContext *C)
{
  /* initial_mouse_ is already at the correct new anchor position, so the radius equals the
   * length of anchored_visual_offset_ (= original radius). */
  anchored_repositioning_ = false;

  WM_cursor_set(CTX_wm_window(C), WM_CURSOR_DEFAULT);
  {
    WorkspaceStatus status(C);
    status.item(IFACE_("Hold Space to reposition"), ICON_EVENT_SPACEKEY);
  }
}

wmOperatorStatus PaintStroke::modal(bContext *C, wmOperator *op, const wmEvent *event)
{
  PRF_scope(ProfileCategory::Editor);
  /* TODO: Temporary, used to facilitate removing bContext usage in subclasses */
  this->evil_C = C;

  Paint *paint = BKE_paint_get_active_from_context(C);
  const Brush *br = this->brush = BKE_paint_brush(paint);
  if (paint == nullptr || br == nullptr) {
    /* In some circumstances, the context may change during modal execution. In this case,
     * we need to cancel the operator. See #147544 and related issues for further information. */
    this->done(C, true);
    return OPERATOR_CANCELLED;
  }
  const PaintMode mode = BKE_paintmode_get_active_from_context(C);
  bke::PaintRuntime &paint_runtime = *paint->runtime;
  bool first_dab = false;
  bool first_modal = false;
  bool needs_redraw = false;

  if (event->type == INBETWEEN_MOUSEMOVE &&
      !paint_brush_type_require_inbetween_mouse_events(*br, mode))
  {
    return OPERATOR_RUNNING_MODAL;
  }

  /* see if tablet affects event. Line, anchored and drag dot strokes do not support pressure */
  const float tablet_pressure = WM_event_tablet_data(event, &pen_flip_, nullptr);
  float pressure =
      ELEM(this->stroke_method(), BRUSH_STROKE_LINE, BRUSH_STROKE_ANCHORED, BRUSH_STROKE_DRAG_DOT) ?
          1.0f :
          tablet_pressure;

  if (print_pressure_status_enabled() && WM_event_is_tablet(event)) {
    std::string msg = fmt::format("Tablet Pressure: {:.4f}", pressure);
    ED_workspace_status_text(C, msg.c_str());
  }

  /* When processing a timer event the pressure from the event is 0, so use the last valid
   * pressure. */
  if (event->type == TIMER) {
    pressure = last_tablet_event_pressure_;
  }
  else {
    last_tablet_event_pressure_ = pressure;
  }

  const int input_samples = BKE_brush_input_samples_get(paint, br);
  this->add_sample(input_samples, event->mval[0], event->mval[1], pressure);

  PaintSample sample_average;
  this->calc_average_sample(&sample_average);

  if (stroke_sample_index_ == 0) {
    this->last_mouse_position[0] = event->mval[0];
    this->last_mouse_position[1] = event->mval[1];
  }
  stroke_sample_index_++;

  /* Tilt. */
  if (WM_event_is_tablet(event)) {
    tilt_ = event->tablet.tilt;
  }

#ifdef WITH_INPUT_NDOF
  /* let NDOF motion pass through to the 3D view so we can paint and rotate simultaneously!
   * this isn't perfect... even when an extra MOUSEMOVE is spoofed, the stroke discards it
   * since the 2D deltas are zero -- code in this file needs to be updated to use the
   * post-NDOF_MOTION MOUSEMOVE */
  if (event->type == NDOF_MOTION) {
    return OPERATOR_PASS_THROUGH;
  }
#endif

  /* one time initialization */
  if (!stroke_init_) {
    if (this->curve_end(C, op)) {
      return OPERATOR_FINISHED;
    }

    stroke_init_ = true;
    first_modal = true;
  }

  /* one time stroke initialization */
  if (!stroke_started_) {
    RNA_boolean_set(op->ptr, "pen_flip", pen_flip_);

    last_pressure_ = sample_average.pressure;
    this->last_mouse_position = sample_average.mouse;
    this->press_mouse_ = sample_average.mouse;
    if (paint_stroke_use_scene_spacing(*br, mode)) {
      BLI_assert(mode != PaintMode::Texture2D);
      stroke_over_mesh_ = this->get_location(
          last_world_space_position_, sample_average.mouse, original_);
      last_world_space_position_ = math::transform_point(this->vc.obact->object_to_world(),
                                                         last_world_space_position_);
    }
    stroke_started_ = this->test_start(op, sample_average.mouse);

    if (stroke_started_) {
      /* StrokeTestStart often updates the currently active brush so we need to re-retrieve it
       * here. */
      br = BKE_paint_brush(paint);

      if (this->line_from_last_ && this->line_anchor_.valid) {
        /* The press confirms the stroke over the mesh; the dabs start where the previous stroke
         * ended. #line_progress_project measures the line progress from the point seeded here. */
        this->last_mouse_position = this->line_anchor_.mouse;
        if (paint_stroke_use_scene_spacing(*br, mode)) {
          float3 world_anchor;
          if (this->get_world_location(world_anchor, this->line_anchor_.mouse)) {
            /* Scene spacing measures between dabs, so the anchor has to seed it as well --
             * otherwise the first dab of the line would have no distance to advance over. */
            last_world_space_position_ = world_anchor;
            this->line_anchor_.world = world_anchor;
            this->line_anchor_.world_valid = true;
            stroke_over_mesh_ = true;
          }
        }
      }

      if (paint_supports_smooth_stroke(*br, mode, brush_switch_mode_, this->stroke_method())) {

        stroke_cursor_ = WM_paint_cursor_activate(
            SPACE_TYPE_ANY, RGN_TYPE_ANY, paint_brush_cursor_poll, paint_draw_smooth_cursor, this);
      }

      if (this->stroke_method() == BRUSH_STROKE_AIRBRUSH) {
        timer_ = WM_event_timer_add(CTX_wm_manager(C), CTX_wm_window(C), TIMER, this->brush->rate);
      }

      if (this->stroke_method() == BRUSH_STROKE_LINE && !this->line_from_last_) {
        stroke_cursor_ = WM_paint_cursor_activate(
            SPACE_TYPE_ANY, RGN_TYPE_ANY, paint_brush_cursor_poll, paint_draw_line_cursor, this);
      }

      first_dab = true;

      if (br->stroke_method == BRUSH_STROKE_ANCHORED) {
        WorkspaceStatus status(C);
        status.item(IFACE_("Hold Space to reposition"), ICON_EVENT_SPACEKEY);
      }
    }
  }

  /* Cancel */
  if (event->type == EVT_MODAL_MAP && event->val == PAINT_STROKE_MODAL_CANCEL) {
    if (op->type->cancel) {
      if (this->test_cancel()) {
        op->type->cancel(C, op);
        return OPERATOR_CANCELLED;
      }
    }
    BKE_report(op->reports, RPT_WARNING, "Cancelling this stroke is unsupported");
  }
  else if (event->type == EVT_MODAL_MAP && event->val == PAINT_STROKE_MODAL_ANCHOR_REPOSITION) {
    if (br->stroke_method == BRUSH_STROKE_ANCHORED && stroke_started_) {
      if (event->prev_val == KM_PRESS && !anchored_repositioning_) {
        this->anchored_reposition_begin(C, sample_average.mouse, event->prev_type);
      }
      else if (event->prev_val == KM_RELEASE && anchored_repositioning_) {
        this->anchored_reposition_end(C);
      }
    }
    /* Consume press, release, repeat and click so Space cannot leak to the window keymap. */
    return OPERATOR_RUNNING_MODAL;
  }

  /* Handles shift-key active smooth toggling during a grease pencil stroke. */
  if (mode == PaintMode::GPencil) {
    if (event->modifier & KM_SHIFT) {
      brush_switch_mode_ = BrushSwitchMode::Smooth;
      if (!stroke_cursor_) {
        stroke_cursor_ = WM_paint_cursor_activate(
            SPACE_TYPE_ANY, RGN_TYPE_ANY, paint_brush_cursor_poll, paint_draw_smooth_cursor, this);
      }
    }
    else {
      stroke_mode_ = BrushStrokeMode::Normal;
      if (stroke_cursor_ != nullptr) {
        WM_paint_cursor_end(static_cast<wmPaintCursor *>(stroke_cursor_));
        stroke_cursor_ = nullptr;
      }
    }
  }

  /* Any event qualifies, not only motion: a click whose Shift lands a moment after the press never
   * moves, and its release is the last chance to join the line. */
  if ((event->modifier & KM_SHIFT) && !first_modal) {
    this->line_switch_from_freehand(*br, mode);
  }

  float2 mouse;
  if (event->type == event_type_ && !first_modal) {
    if (event->val == KM_RELEASE) {
      mouse = {float(event->mval[0]), float(event->mval[1])};
      if (this->constrain_line) {
        /* A Shift+line is constrained against its anchor, not against the last dab, so the angle
         * stays fixed for the whole line. */
        paint_stroke_line_constrain(this->line_from_last_ ? this->line_anchor_.mouse :
                                                           this->last_mouse_position,
                                    this->constrained_pos,
                                    mouse);
      }
      this->line_end(C, op, mouse);
      /* For smooth stroke, finalize the roll spline at the last smoothed position rather than the
       * raw cursor position. */
      const float2 roll_mouse = paint_supports_smooth_stroke(*br, mode, brush_switch_mode_, this->stroke_method()) ?
                                    last_smoothed_mouse_ :
                                    mouse;
      this->finish_roll_stroke(C, op, roll_mouse, pressure);
      this->done(C, false);
      return OPERATOR_FINISHED;
    }
  }
  else if (event->type == EVT_RETKEY) {
    this->line_end(C, op, sample_average.mouse);
    this->done(C, false);
    return OPERATOR_FINISHED;
  }
  else if (event->type == EVT_SPACEKEY) {
    if (br->stroke_method == BRUSH_STROKE_ANCHORED && stroke_started_) {
      if (event->val == KM_PRESS && !anchored_repositioning_) {
        this->anchored_reposition_begin(C, sample_average.mouse, event->type);
      }
      else if (event->val == KM_RELEASE && anchored_repositioning_) {
        this->anchored_reposition_end(C);
      }
      /* Fallback when this operator has no modal keymap: eat every Space event. */
      return OPERATOR_RUNNING_MODAL;
    }
    /* Normal Space behavior: finish line strokes and other non-ANCHORED strokes. */
    this->line_end(C, op, sample_average.mouse);
    const float2 roll_mouse2 = paint_supports_smooth_stroke(*br, mode, brush_switch_mode_, this->stroke_method()) ?
                                   last_smoothed_mouse_ :
                                   sample_average.mouse;
    this->finish_roll_stroke(C, op, roll_mouse2, pressure);
    this->done(C, false);
    return OPERATOR_FINISHED;
  }
  else if (this->line_from_last_ && this->line_anchor_.valid) {
    /* Shift+click line: the dabs follow the straight line from the previous stroke's end and are
     * placed while the cursor moves, so the paint appears immediately instead of at release.
     * #line_stroke_step extends the line from the projection of the last dab onto the current
     * anchor->cursor line, which keeps the spacing of the stroke and makes moving back toward the
     * anchor a no-op. */
    this->constrain_line = (event->modifier & KM_ALT) != 0;

    mouse = {float(event->mval[0]), float(event->mval[1])};
    if (this->constrain_line) {
      paint_stroke_line_constrain(this->line_anchor_.mouse, this->constrained_pos, mouse);
    }
    if (stroke_started_ && (first_modal || ISMOUSE_MOTION(event->type))) {
      if (!this->line_anchor_.painted && !this->dab_placed_) {
        /* The anchor only marks the line start (a Shift+click that placed no dab), so the line is
         * the first thing to paint there and has to cover the anchor itself. Placed as the first
         * dab of this stroke, so it shares the stroke's coverage accumulator instead of stacking
         * a second application on the anchor. Retried until it lands or a line dab is placed, so a
         * press that missed the mesh does not leave the start unpainted. */
        paint_runtime.overlap_factor = paint_stroke_integrate_overlap(*br, 1.0);
        this->add_step(C, op, this->line_anchor_.mouse, 1.0f);
        /* #add_step can miss the mesh; only a landed dab makes the anchor painted. */
        this->line_anchor_.painted = this->dab_placed_;
        needs_redraw = true;
      }
      /* Deliberately no dab at #line_anchor_.mouse otherwise: that point is the previous stroke's
       * own end, so it is already painted - stamping a full dab there again doubled the brush
       * strength over the last stroke. The first dab lands one spacing along the line instead,
       * which is what the previous stroke's coverage already continues into. */
      if (this->line_stroke_step(C, op, mouse, pressure)) {
        needs_redraw = true;
      }
    }
  }
  else if (this->stroke_method() == BRUSH_STROKE_LINE) {
    if (event->modifier & KM_ALT) {
      this->constrain_line = true;
    }
    else {
      this->constrain_line = false;
    }

    mouse = {float(event->mval[0]), float(event->mval[1])};
    if (this->constrain_line) {
      paint_stroke_line_constrain(this->last_mouse_position, this->constrained_pos, mouse);
    }
    if (stroke_started_ && (first_modal || ISMOUSE_MOTION(event->type))) {
      if ((br->mtex.brush_angle_mode & MTEX_ANGLE_RAKE) ||
          (br->mask_mtex.brush_angle_mode & MTEX_ANGLE_RAKE))
      {
        copy_v2_v2(paint_runtime.last_rake, this->last_mouse_position);
      }
      paint_calculate_rake_rotation(*paint, *br, mouse, mode, true);
    }
  }
  else if (first_modal ||
           /* regular dabs */
           (!(this->stroke_method() == BRUSH_STROKE_AIRBRUSH) && ISMOUSE_MOTION(event->type)) ||
           /* airbrush */
           ((this->stroke_method() == BRUSH_STROKE_AIRBRUSH) && event->type == TIMER &&
            event->customdata == timer_))
  {
    if (paint_smooth_stroke(*this->brush,
                            &sample_average,
                            mode,
                            brush_switch_mode_,
                            this->stroke_method(),
                            zoom_2d_,
                            this->last_mouse_position,
                            last_pressure_,
                            mouse,
                            pressure))
    {
      last_smoothed_mouse_ = mouse;
      if (stroke_started_) {
        if (paint_space_stroke_enabled(*br, mode, this->stroke_method())) {
          if (this->space_stroke(C, op, mouse, pressure)) {
            needs_redraw = true;
          }
        }
        else {
          const float2 mouse_delta = mouse - this->last_mouse_position;
          stroke_distance_ += math::length(mouse_delta);
          this->add_step(C, op, mouse, pressure);
          needs_redraw = true;
        }
      }
    }
  }

  /* we want the stroke to have the first daub at the start location
   * instead of waiting till we have moved the space distance */
  /* Not for a Shift+line: its dabs are placed from the previous stroke's end by
   * #line_stroke_step, so a dab here would land between two spaced dabs and stack on top of the
   * paint the line already put down at the cursor. */
  if (first_dab && !this->line_from_last_ && paint_space_stroke_enabled(*br, mode, this->stroke_method()) &&
      !(br->flag & BRUSH_SMOOTH_STROKE))
  {
    paint_runtime.overlap_factor = paint_stroke_integrate_overlap(*br, 1.0);
    this->add_step(C, op, sample_average.mouse, sample_average.pressure);
    needs_redraw = true;
  }

  /* Don't update the paint cursor in #INBETWEEN_MOUSEMOVE events. */
  if (event->type != INBETWEEN_MOUSEMOVE) {
    wmWindow *window = CTX_wm_window(C);
    ARegion *region = CTX_wm_region(C);

    /* A Shift+line also needs the cursor redrawn when the brush outline is off: the dashed
     * line it paints towards is the only feedback that the stroke is being applied. */
    if (region && ((paint->flags & PAINT_SHOW_BRUSH) || this->line_from_last_)) {
      WM_paint_cursor_tag_redraw(window, region);
    }
  }

  /* Draw for all events (even in between) otherwise updating the brush
   * display is noticeably delayed.
   */
  if (needs_redraw) {
    this->redraw(false);
  }

  return OPERATOR_RUNNING_MODAL;
}

wmOperatorStatus PaintStroke::exec(bContext *C, wmOperator *op)
{
  PRF_scope(ProfileCategory::Editor);
  /* TODO: Temporary, used to facilitate removing bContext usage in subclasses */
  this->evil_C = C;

  const PaintMode mode = BKE_paintmode_get_active_from_context(C);
  PropertyRNA *prop = RNA_struct_find_property(op->ptr, "override_location");
  const bool override_location = prop && RNA_property_boolean_get(op->ptr, prop) &&
                                 mode != PaintMode::Texture2D;

  RNA_BEGIN (op->ptr, itemptr, "stroke") {
    float2 mval;
    RNA_float_get_array(&itemptr, "mouse_event", mval);

    if (!stroke_started_) {
      stroke_started_ = this->test_start(op, mval);
    }

    if (!stroke_started_) {
      continue;
    }

    /* This mimics `add_step` to update various properties on PaintRuntime. */
    const float pressure = RNA_float_get(&itemptr, "pressure");
    float2 mouse_out = paint_stroke_jitter_pos(
        this->paint, mode, *this->brush, pressure, stroke_mode_, zoom_2d_, mval);

    /* TODO: This process misses updating some values at the moment, see `add_step` */
    float3 dummy_location;
    bool dummy_is_set;
    this->update(C, *this->brush, mode, mval, mouse_out, pressure, dummy_location, &dummy_is_set);
    RNA_float_set_array(&itemptr, "mouse", mouse_out);

    this->dab_placed_ = true;
    if (override_location) {
      float3 location;
      if (this->get_location(location, mouse_out, false)) {
        RNA_float_set_array(&itemptr, "location", location);
        this->update_step(op, &itemptr);
      }
    }
    else {
      this->update_step(op, &itemptr);
    }
    /* Count the replayed dab like #add_step does for a live one, so #BRUSH_RANDOM_SEED_PER_STAMP
     * reseeds from seed + stamp index instead of replaying the first pattern on every dab. */
    tot_samples_++;
  }
  RNA_END;

  const bool ok = stroke_started_;

  this->done(C, !ok);

  return ok ? OPERATOR_FINISHED : OPERATOR_CANCELLED;
}

void PaintStroke::finish(bContext *C)
{
  PRF_scope(ProfileCategory::Editor);
  this->done(C, false);
}

void PaintStroke::cancel(bContext *C)
{
  PRF_scope(ProfileCategory::Editor);
  this->done(C, true);
}

static const bToolRef *brush_tool_get(const ScrArea *area, const ARegion *region)
{
  if ((area && ELEM(area->spacetype, SPACE_VIEW3D, SPACE_IMAGE)) &&
      (region && region->regiontype == RGN_TYPE_WINDOW))
  {
    if (area->runtime.tool && area->runtime.tool->runtime &&
        (area->runtime.tool->runtime->flag & TOOLREF_FLAG_USE_BRUSHES))
    {
      return area->runtime.tool;
    }
  }
  return nullptr;
}

bool paint_brush_tool_poll(bContext *C)
{
  const Paint *paint = BKE_paint_get_active_from_context(C);
  const Object *ob = CTX_data_active_object(C);
  const ScrArea *area = CTX_wm_area(C);
  const ARegion *region = CTX_wm_region(C);
  return paint_brush_tool_poll(area, region, paint, ob);
}

bool paint_brush_tool_poll(const ScrArea *area,
                           const ARegion *region,
                           const Paint *paint,
                           const Object *ob)
{
  if (!paint) {
    return false;
  }

  if (!BKE_paint_brush_for_read(paint)) {
    return false;
  }

  const bToolRef *tref = brush_tool_get(area, region);
  if (!tref) {
    return false;
  }

  if (ob) {
    return true;
  }

  /* Be permissive painting in the Image Editor without an active object. */
  return BKE_paintmode_get_from_tool(tref) == PaintMode::Texture2D;
}

bool paint_brush_cursor_poll(bContext *C)
{
  Paint *paint = BKE_paint_get_active_from_context(C);

  if (!paint) {
    return false;
  }

  if (!BKE_paint_brush_for_read(paint)) {
    return false;
  }

  const ScrArea *area = CTX_wm_area(C);
  const ARegion *region = CTX_wm_region(C);
  const bToolRef *tref = brush_tool_get(area, region);

  if (!tref) {
    return false;
  }

  /* Don't use brush cursor when the tool sets its own cursor. */
  if (tref->runtime->cursor != WM_CURSOR_DEFAULT) {
    return false;
  }

  if (CTX_data_active_object(C)) {
    return true;
  }

  /* Be permissive painting in the Image Editor without an active object. */
  return BKE_paintmode_get_from_tool(tref) == PaintMode::Texture2D;
}

}  // namespace blender::ed::sculpt_paint
