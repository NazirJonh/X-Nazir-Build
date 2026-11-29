/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup edsculpt
 *
 * Paint-mode Curve Patch Apply (`PAINT_OT_curve_patch_apply`): stamp a Curve Patch into the 2D
 * image canvas in one shot -- the Paint-mode counterpart of #SCULPT_OT_curve_patch_apply
 * (`paint_curve_patch_apply.cc`). Runs through the Image Editor Curve Patch session
 * (`paint_image_curve_patch.hh`): all splines handed to #image_curve_patch_session_begin_multi at
 * once, re-stamped at final quality, one image undo history entry for the whole apply.
 *
 * Coordinate contract: a 2D-space paint curve (`use_3d_space == false`) stores Image Editor
 * REGION PIXELS; the canonical curve is UV, so every point and handle is converted through the
 * editor's CURRENT view (the mapping #ED_image_mouse_pos uses) -- what the user sees is where the
 * patch lands.
 */

#include <utility>

#include "paint_image_curve_patch.hh"

#include "DNA_brush_types.h"
#include "DNA_mesh_types.h"
#include "DNA_object_types.h"
#include "DNA_screen_types.h"
#include "DNA_space_types.h"
#include "DNA_windowmanager_types.h"

#include "BKE_context.hh"
#include "BKE_customdata.hh"
#include "BKE_curves.hh"
#include "BKE_lib_id.hh"
#include "BKE_paint.hh"
#include "BKE_report.hh"

#include "BLI_index_range.hh"
#include "BLI_math_vector_types.hh"
#include "BLI_span.hh"
#include "BLI_vector.hh"

#include "RNA_access.hh"
#include "RNA_define.hh"

#include "ED_image.hh"
#include "ED_paint.hh"

#include "WM_types.hh"

#include "paint_curve_intern.hh"
#include "paint_curve_patch_apply.hh"

namespace blender {

namespace ed::sculpt_paint::image::curve_patch::apply {

/* -------------------------------------------------------------------- */
/** \name Paint Curve Resolution
 * \{ */

/* The paint curve this apply reads, named by the operator's `paint_curve` property or, when that
 * is empty, the active image-paint brush's own. Null with a report when neither resolves to
 * something usable. Mirrors #curve_patch_apply_resolve_paint_curve in
 * `paint_curve_patch_apply.cc`, with the space check INVERTED: the sculpt apply wants a 3D-space
 * curve, this one wants the flat canvas's region-pixel space. */
static const PaintCurve *curve_patch_apply_image_resolve_paint_curve(bContext *C,
                                                                     wmOperator *op,
                                                                     const Brush &brush)
{
  const PaintCurve *paint_curve = brush.paint_curve;

  char name[MAX_ID_NAME - 2];
  RNA_string_get(op->ptr, "paint_curve", name);
  if (name[0] != '\0') {
    paint_curve = reinterpret_cast<const PaintCurve *>(
        BKE_libblock_find_name(CTX_data_main(C), ID_PC, name));
    if (paint_curve == nullptr) {
      BKE_reportf(op->reports, RPT_ERROR, "Paint curve '%s' not found", name);
      return nullptr;
    }
  }

  if (paint_curve == nullptr || !paintcurve_geometry_is_valid(paint_curve->geometry.wrap()) ||
      paint_curve->geometry.wrap().points_num() < 2)
  {
    BKE_report(op->reports, RPT_ERROR, "Curve Patch: no paint curve with at least two points");
    return nullptr;
  }
  /* A 3D-space curve stores object-space positions, which the flat canvas would read as region
   * pixels -- same rule as the sculpt apply, just mirrored: there the 2D curve is refused, here
   * the 3D one is. */
  if (paint_curve->use_3d_space) {
    BKE_report(op->reports, RPT_ERROR, "Curve Patch: the paint curve is not in 2D space");
    return nullptr;
  }
  /* Nothing here about the spline COUNT: a Curve Patch is one strip along one spline (see
   * #CurvePatchItem::control_curve), and which spline that is comes from the operator's
   * `spline_index` or the curve's own active one -- see #ED_paintcurve_control_curve_for_patch.
   * The point count of the chosen spline can only be checked once it has been sliced out. */
  return paint_curve;
}

/* \} */

/* -------------------------------------------------------------------- */
/** \name Region Pixels to UV
 * \{ */

/* Region pixels (what a 2D-space paint curve stores) -> canonical UV, through the editor's
 * CURRENT view. #ED_image_point_pos rather than a plain #ui::view2d_region_to_view for the same
 * reason the live 2D editor's cursor uses #ED_image_mouse_pos: the View2D's own `cur`/`tot` stay
 * axis-aligned even when the canvas is rotated, and this helper applies the rotation the axis
 * conversion would miss. */
static bke::CurvesGeometry curve_patch_apply_image_curve_to_uv(const bke::CurvesGeometry &curve,
                                                               SpaceImage &sima,
                                                               ARegion &region)
{
  bke::CurvesGeometry out = curve;
  /* `ED_image_point_pos` answers normalized coordinates inside the DISPLAYED tile; the session's
   * curves are global UV, so the tile's origin is added back -- the same conversion the live 2D
   * editor applies to its cursor (`paint_image_curve_patch_edit.cc`). Without it a patch stamped
   * on a UDIM tile other than 1001 would land on the wrong tile. */
  const float2 uv_origin = image_curve_patch_editor_uv_origin(&sima);
  auto project = [&](MutableSpan<float3> coords) {
    for (float3 &co : coords) {
      float uv_x = 0.0f, uv_y = 0.0f;
      ED_image_point_pos(&sima, &region, co.x, co.y, &uv_x, &uv_y);
      /* The flat canvas carries no depth: the z the conversion cannot produce stays 0, like every
       * UV curve the 2D session holds. */
      co = float3(uv_x + uv_origin.x, uv_y + uv_origin.y, 0.0f);
    }
  };
  project(out.positions_for_write());
  if (out.handle_positions_left().has_value()) {
    project(out.handle_positions_left_for_write());
  }
  if (out.handle_positions_right().has_value()) {
    project(out.handle_positions_right_for_write());
  }
  out.tag_positions_changed();
  return out;
}

/* \} */

/* -------------------------------------------------------------------- */
/** \name Operator
 * \{ */

static bool curve_patch_apply_image_poll(bContext *C)
{
  /* Texture Paint context: an Image Editor in paint mode with an editable image and an active
   * brush -- exactly the conditions #image_curve_patch_session_begin_multi reports on when they
   * fail. Deliberately silent: the deeper checks (brush type, 4 channels, stroke gate) report in
   * the exec, where they can name the reason. */
  if (!ED_image_tools_paint_poll(C)) {
    return false;
  }
  const SpaceImage *sima = CTX_wm_space_image(C);
  if (sima == nullptr || sima->image == nullptr) {
    return false;
  }
  /* A live 2D patch edit owns the session slot AND the canvas: a begin under it would roll the
   * user's in-progress edit back (#image_curve_patch_session_discard_stale), so this apply stands
   * down until the modal is done. */
  if (image_curve_patch_session_active()) {
    return false;
  }
  /* The canvas this stamp writes is reached through the active object's UVs: without a mesh that
   * carries a UV layer, the stamped pixels would never surface anywhere. Same contract the
   * paint-layer stroke gate enforces for a real stroke. */
  const Object *ob = CTX_data_active_object(C);
  if (ob == nullptr || ob->type != OB_MESH || ob->data == nullptr) {
    return false;
  }
  const Mesh &mesh = *id_cast<const Mesh *>(ob->data);
  if (CustomData_number_of_layers(&mesh.corner_data, CD_PROP_FLOAT2) == 0) {
    return false;
  }
  return true;
}

static wmOperatorStatus curve_patch_apply_image_exec(bContext *C, wmOperator *op)
{
  SpaceImage *sima = CTX_wm_space_image(C);
  ARegion *region = CTX_wm_region(C);
  if (sima == nullptr || sima->image == nullptr || region == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "Curve Patch: requires an Image Editor with an open image");
    return OPERATOR_CANCELLED;
  }

  Paint *paint = BKE_paint_get_active_from_context(C);
  Brush *brush = paint ? BKE_paint_brush(paint) : nullptr;
  if (brush == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "Curve Patch: no active brush");
    return OPERATOR_CANCELLED;
  }

  const PaintCurve *paint_curve = curve_patch_apply_image_resolve_paint_curve(C, op, *brush);
  if (paint_curve == nullptr) {
    return OPERATOR_CANCELLED;
  }

  /* The point count is only meaningful once the spline is chosen: a multi-spline curve can hold
   * plenty of points in total and a single one in the spline that was asked for. The two branches
   * and their reports are the sculpt apply's own (#curve_patch_apply_exec), so a script driving
   * both operators hears the same words for the same mistake. */
  Vector<bke::CurvesGeometry> control_curves;
  if (RNA_boolean_get(op->ptr, "use_all_splines")) {
    /* A short spline is skipped rather than fatal here: asking for every spline of a curve must
     * not fail because one of them is a stray single point. The single-spline branch below still
     * refuses, because there the caller named exactly which spline it wanted. */
    for (const int i : IndexRange(paint_curve->geometry.wrap().curves_num())) {
      bke::CurvesGeometry curve = ED_paintcurve_control_curve_for_patch(*paint_curve, i);
      if (curve.points_num() >= 2) {
        control_curves.append(std::move(curve));
      }
    }
    if (control_curves.is_empty()) {
      BKE_report(op->reports, RPT_ERROR, "Curve Patch: no spline has at least two points");
      return OPERATOR_CANCELLED;
    }
  }
  else {
    bke::CurvesGeometry curve = ED_paintcurve_control_curve_for_patch(
        *paint_curve, RNA_int_get(op->ptr, "spline_index"));
    if (curve.points_num() < 2) {
      BKE_report(
          op->reports, RPT_ERROR, "Curve Patch: the chosen spline needs at least two points");
      return OPERATOR_CANCELLED;
    }
    control_curves.append(std::move(curve));
  }

  /* Region pixels -> UV, through the editor's current view (see the file's coordinate contract).
   * A point outside the canvas maps outside the unit square on purpose -- the reference tile
   * resolution below handles UV past 1.0 the same way an anchor stroke onto a UDIM does. */
  Vector<bke::CurvesGeometry> uv_curves;
  uv_curves.reserve(control_curves.size());
  for (const bke::CurvesGeometry &curve : control_curves) {
    uv_curves.append(curve_patch_apply_image_curve_to_uv(curve, *sima, *region));
  }

  /* One session for the whole apply: the per-curve validation, the brush-type gate, the 4-channel
   * image check, the paint-layer stroke gate, the snapshot, the singleton registration and the
   * per-spline fill of the session's index-parallel vectors all happen inside the session module,
   * so their count invariant holds from the first observable moment. Reports when it refuses;
   * returns null then. */
  ImageCurvePatchSession *session = image_curve_patch_session_begin_multi(
      C, op->reports, uv_curves, brush, paint);
  if (session == nullptr) {
    return OPERATOR_CANCELLED;
  }

  /* The lazy brush tables a stroke start would have built (see
   * #curve_patch_prepare_brush_for_headless): the sampler reads the falloff curves directly, and
   * a brush never stroked in this session would otherwise hand it an unbuilt mapping. */
  curve_patch_prepare_brush_for_headless(*paint, *brush);

  /* Final-quality rebuild, rasterize, ONE image undo history entry named for this operator,
   * session dropped -- commit is the one exit, so the session cannot leak on any outcome. The
   * image notifiers (NC_IMAGE | NA_EDITED per written canvas) are issued by the raster draw
   * itself. A false return means nothing was stamped: the curve missed the canvas and every UDIM
   * tile, which the user hears about instead of a silent success. */
  if (!image_curve_patch_session_commit(C, session, "Paint Curve Patch Apply")) {
    BKE_report(op->reports,
               RPT_WARNING,
               "Curve Patch: the curve missed the canvas, nothing was painted");
    return OPERATOR_CANCELLED;
  }
  return OPERATOR_FINISHED;
}

void PAINT_OT_curve_patch_apply(wmOperatorType *ot)
{
  ot->name = "Apply Curve Patch (Image)";
  ot->description =
      "Stamp a Curve Patch along a paint curve into the 2D image canvas without entering the "
      "live editor";
  ot->idname = "PAINT_OT_curve_patch_apply";

  ot->exec = curve_patch_apply_image_exec;
  /* Deliberately no paint-curve check here: the operator's `paint_curve` property is invisible to
   * a poll, and a silent refusal would make the addon's "no paint curve" report unreachable. The
   * sculpt apply resolves the same thing in its exec for the same reason. */
  ot->poll = curve_patch_apply_image_poll;

  /* The image undo entry is pushed inside the exec (the session's tile map becomes one history
   * entry); the flag is what files the operator's own bookkeeping around it, the same split
   * `PAINT_OT_image_paint` uses. */
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;

  RNA_def_string(ot->srna,
                 "paint_curve",
                 nullptr,
                 MAX_ID_NAME - 2,
                 "Paint Curve",
                 "Name of the paint curve to stamp along; the active brush's own when empty");

  RNA_def_int(ot->srna,
              "spline_index",
              -1,
              -1,
              INT_MAX,
              "Spline",
              "Index of the spline to stamp along; the curve's active spline when negative",
              -1,
              INT_MAX);

  RNA_def_boolean(ot->srna,
                  "use_all_splines",
                  false,
                  "All Splines",
                  "Stamp a patch along every spline of the paint curve instead of a single one. "
                  "The patches are stamped in spline order, so a later one composites over an "
                  "earlier one");
}

/** \} */

}  // namespace ed::sculpt_paint::image::curve_patch::apply
}  // namespace blender
