/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup edsculpt
 *
 * Modal operator for editing a live Curve Patch control curve. Started automatically right after
 * a `BRUSH_STROKE_CURVE_PATCH` anchor stroke finishes.
 *
 * A single, persistent modal operator (`SCULPT_OT_curve_patch_edit`) owns every event for the
 * whole live-edit session -- point/handle/segment/radius drag, insert, delete, texture-axis
 * toggle, and Enter/Esc commit/cancel. Mouse interaction stays as `switch (event->type)` because
 * hit-tests depend on cursor position. Keyboard actions go through a `WM_modalkeymap` attached to
 * this operator (`paint_curve_patch_edit_keymap.cc`), the same pattern as `PAINTCURVE_OT_slide`.
 * Session-local undo lives in `paint_curve_patch_edit_undo.cc`; multi-viewport context sync in
 * `paint_curve_patch_edit_sync.cc`.
 *
 * That is NOT a tool `wmKeyMap` of small operators. An earlier version split each action into its
 * own short-lived operator bound via a procedural C++ keymap; that left the installed keymap with
 * zero items at dispatch time (`WM_keymap_poll()` warning "empty keymap 'Curve Patch Edit'").
 * Blender's key-config merge is built around keymaps a Python preset knows about. A modal keymap
 * assigned to the operator type does not go through that path; bindings live in
 * `blender_default.py` so merge cannot empty the map, and so the user can rebind them.
 *
 * Entire-point drag uses the shared 3D cores (`paintcurve_apply_point_surface_snap`,
 * `paintcurve_object_delta_from_screen_drag`). Radius drag uses
 * `paintcurve_radius_from_handle_screen_pos`. Handle drag stays local: Paint Curve slide also
 * rotates the opposite handle and rewrites Free/Align; this editor only promotes computed
 * Auto/Vector to Align so a user-chosen Free stays free. Segment hit-tests and insert are the
 * `_from_geometry` cores in `paint_curve_sync.cc`. Overlay handles come from
 * `ED_paint_curve_screen_handles_build_from_geometry` (`paint_curve_draw.cc`).
 */

#include <algorithm>
#include <cfloat>
#include <climits>
#include <cmath>
#include <optional>
#include <utility>

#include "MEM_guardedalloc.h"

#include "BLI_bit_span_ops.hh"
#include "BLI_index_mask.hh"
#include "BLI_listbase.h"
#include "BLI_listbase_iterator.hh"
#include "BLI_math_base.h"
#include "BLI_math_matrix.h"
#include "BLI_math_matrix.hh"
#include "BLI_math_matrix_types.hh"
#include "BLI_math_vector.h"
#include "BLI_math_vector.hh"
#include "BLI_rand.hh"
#include "BLI_string.h"
#include "BLI_time.h"
#include "BLI_utildefines.h"
#include "BLI_vector.hh"

#include "BKE_brush.hh"
#include "BKE_context.hh"
#include "BKE_curves.hh"
#include "BKE_global.hh"
#include "BKE_layer.hh"
#include "BKE_lib_id.hh"
#include "BKE_main.hh"
#include "BKE_object_types.hh"
#include "BKE_paint.hh"
#include "BKE_paint_layers.hh"
#include "BKE_report.hh"
#include "BKE_screen.hh"
#include "BKE_texture.h"

#include "DNA_ID.h"
#include "DNA_brush_types.h"
#include "DNA_color_types.h"
#include "DNA_curves_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"
#include "DNA_screen_types.h"
#include "DNA_texture_types.h"
#include "DNA_theme_types.h"
#include "DNA_workspace_types.h"

#include "BLT_translation.hh"

#include "ED_brush_layer_source.hh"
#include "ED_curves.hh"
#include "ED_material_bake.hh"
#include "ED_object.hh"
#include "ED_paint.hh"
#include "ED_paint_curve_draw.hh"
#include "ED_screen.hh"
#include "ED_util_modal_multiwin.hh"
#include "ED_view3d.hh"

#include "RNA_access.hh"
#include "RNA_define.hh"
#include "RNA_enum_types.hh"
#include "RNA_prototypes.hh"

#include "UI_interface.hh"
#include "UI_interface_c.hh"
#include "UI_interface_icons.hh"
#include "UI_interface_layout.hh"

#include "WM_api.hh"
#include "WM_toolsystem.hh"
#include "WM_types.hh"

#include "mesh/sculpt_intern.hh"
#include "paint_curve_intern.hh"
#include "paint_curve_patch_actions.hh"
#include "paint_curve_patch_edit_intern.hh"
#include "paint_curve_patch_editor.hh"
#include "paint_curve_patch_host.hh"
#include "paint_curve_patch_live.hh"
#include "paint_curve_patch_session.hh"
#include "paint_curve_patch_targets.hh"
#include "paint_curve_patch_layer.hh"
#include "paint_session_confirm.hh"
#include "paint_image_curve_patch.hh"

namespace blender::ed::sculpt_paint {

/* Keeps the bake of the brush's Material source running while the session is open.
 *
 * The properties that pick the source start a bake from their RNA update, but that bake can be
 * superseded, fail or never start (a source set through a path without an update). The only other
 * trigger is the paint cursor, which does not draw during this modal, so without this the live
 * digest keeps seeing "no bake" and the patch keeps the placeholder indefinitely. Idempotent:
 * #material_source_bake_ensure returns at once for a cached or already running bake. Rate limited
 * because building the bake key walks the material's node trees. */
static void curve_patch_edit_material_source_bake_ensure(const bContext &C, const Brush &brush)
{
  /* The Material slots of the texture list bake the same way the brush source does; the shared
   * helper rate limits itself. */
  ED_paint_curve_patch_slot_bakes_ensure(C, brush);

  if (brush.material_paint == nullptr ||
      brush.material_paint->source_mode != BRUSH_MATERIAL_PAINT_SOURCE_MATERIAL)
  {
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

  const BrushMaterialPaint &brush_paint = *brush.material_paint;
  if (BKE_paint_material_source_is_layer(brush_paint)) {
    if (brush_paint.source_layer_owner != nullptr) {
      brush_layer_source::brush_layer_source_bake_ensure(C, brush);
    }
    return;
  }
  if (brush_paint.source_material != nullptr) {
    material_bake::material_source_bake_ensure(
        C, *brush_paint.source_material, brush_paint.source_bake_size);
  }
}

/* #curve_patch_live_inputs_capture plus the one live input only a mesh target has. The shared
 * capture deliberately leaves `symm` at its sentinel -- see its doc-string. */
static CurvePatchLiveInputs curve_patch_live_inputs_capture_sculpt(const Paint &paint,
                                                                   const Brush &brush,
                                                                   const Object &ob)
{
  CurvePatchLiveInputs in = curve_patch_live_inputs_capture(paint, brush, OB_MODE_SCULPT);
  in.symm = mesh_symmetry_xyz_get(ob);
  return in;
}

/* NOTE: the active point index lives on `CurvePatchSession`, not here -- the context menu's
 * operators cannot reach a running modal's `op->customdata`. See
 * `CurvePatchDocument::active_point`. */
struct CurvePatchEditOpData {
  /* Drag state and the mouse editing state machine, shared with the flat-canvas editor. The host
   * and the screen adapter are NOT stored alongside it: both are built on the stack per event
   * because the object and the session are re-resolved from the context every time. */
  CurvePatchCurveEditor editor;
  /* True while a radius drag started from the modal keymap (Alt+S) rather than from a click. Such
   * a drag has no button held down, so no RELEASE will arrive to end it -- the next click does,
   * the way G/R/S transform modals confirm. */
  bool radius_drag_from_key = false;
  /* Last `BrushCurvePatchSettings::swap_axis` this modal saw ON THE BRUSH -- the one watchdog
   * that is not merely a re-stamp trigger. `CurvePatchParams::swap_axis` is owned by the session
   * as much as by the brush: the Y hotkey and the session undo stack both write it without
   * touching the brush, so the poll may only push the brush's value across when the BRUSH itself
   * changed. That question cannot be answered from the two current values alone. Seeded at invoke.
   */
  bool last_synced_swap_axis = false;
  /* Steady-cadence timer (see `curve_patch_edit_invoke`). The live-sync poll at the top of
   * `curve_patch_edit_modal` only runs on window events, so a discrete brush change made in a
   * panel with no follow-up event -- e.g. picking a texture or image from a browse menu -- would
   * not re-project until the next stray event reached this modal. This timer makes the poll tick
   * regardless, so such changes update the relief promptly. */
  wmTimer *sync_timer = nullptr;
  /* The brush datablock this patch was built from, captured at invoke. Compared against the live
   * `Sculpt::paint.brush` on every modal tick to notice that the user reached for another tool or
   * brush -- see the check at the top of `curve_patch_edit_modal()` for why that has to end the
   * session, and why the commit it performs has to put this pointer back first. Compared for
   * IDENTITY only; never dereferenced while stale. */
  Brush *brush_at_invoke = nullptr;
  /* `Brush::stroke_method` at invoke. Switching the Stroke Method dropdown in the brush panel
   * changes neither the brush pointer nor the tool idname, so neither check above sees it; compared
   * directly here so any switch (including Curve Patch <-> Roll) ends the session and asks the user
   * what to do with the patch. */
  int stroke_method_at_invoke = 0;
  /* `bToolRef::idname` of the tool active in this patch's viewport at invoke, watched alongside
   * `brush_at_invoke` for the same reason. Needed on its own because the tools that carry no brush
   * -- Move/Rotate/Scale/Transform, the filters, Trim, Line Project -- leave `Paint::brush`
   * untouched, so the brush comparison alone cannot see a switch to one of them.
   *
   * Compared as a STRING, not by `bToolRef` identity: #WM_toolsystem_ref_set_from_runtime reuses
   * the same `bToolRef` and overwrites `idname` in place (`wm_toolsystem.cc`), so the pointer is
   * unchanged across a switch. Empty when no tool was active at invoke, which disables the check.
   */
  char tool_idname_at_invoke[64] = "";
  /* `Object::id.session_uid` of the mesh that owns this patch, captured at invoke (Change B has
   * already made it the active object by then). If the user changes the active object while the
   * patch is live, the modal's liveness guard uses this to find the real owner and hand it to
   * #SCULPT_OT_curve_patch_edit_confirm, whose poll / commit would otherwise look at the new
   * active object. Zero only if invoke somehow ran with no active object. */
  int object_session_uid_at_invoke = 0;
  /* #CurvePatchSession::serial of the session this modal was started for. */
  uint64_t session_serial_at_invoke = 0;
  /* A per-curve look edit in the list waits to be recorded as an undo step. */
  bool look_undo_pending = false;
  /* Snap context reused for the duration of a point drag, mirroring `PointSlideData::snap_ctx`
   * (paint_curve.cc). Only the scene-snap-element level of #paintcurve_surface_place needs it, so
   * it is created lazily on the first MOUSEMOVE that reaches that level and freed when the drag
   * ends -- creating one per mouse move would rebuild the snap BVH on every event. */
  PaintCurveSnapContext *snap_ctx = nullptr;
  /* Objects the current Shift+drag already tried and refused. Keeps the compatibility warning to
   * one per object per drag instead of one per MOUSEMOVE. Cleared when a new drag starts. */
  Vector<const Object *> add_target_refused;
};

/** Release the drag-scoped snap context, if one was created. Safe to call repeatedly. */
static void curve_patch_edit_snap_ctx_free(CurvePatchEditOpData &data)
{
  paintcurve_snap_marker_clear();
  if (data.snap_ctx != nullptr) {
    ED_paintcurve_snap_context_destroy(data.snap_ctx);
    data.snap_ctx = nullptr;
  }
}

static CurvePatchSession &patch_cache_of(bContext *C)
{
  /* Deliberately the ACTIVE object: the session is published on every target, so whichever
   * participant is active resolves the same shared session -- the callers want the session, not a
   * specific object. */
  Object &ob = *CTX_data_active_object(C);
  return *ob.runtime->sculpt_session->curve_patch_session;
}

/** The object the session's DOCUMENT lives on. Editing always projects through the owner, even
 * when a secondary target is the active object: the curve positions are the owner's local space,
 * and a secondary's mirror is the same world curve. */
static Object &curve_patch_edit_object(bContext *C, CurvePatchSession &patch)
{
  return patch.owner != nullptr ? *patch.owner : *CTX_data_active_object(C);
}

/* `sculpt_mode_poll()` alone only confirms Sculpt Mode is active -- it says nothing about whether
 * a live Curve Patch exists. Without this extra check, this operator is directly invocable (F3
 * search, a stray keymap entry, `bpy.ops.sculpt.curve_patch_edit()`) any time the user is in
 * Sculpt Mode, independent of whether the anchor-stroke flow has ever started one --
 * `patch_cache_of()` would then dereference a null `curve_patch_session` on the very first event.
 */
static bool curve_patch_edit_poll(bContext *C)
{
  if (!sculpt_mode_poll(C)) {
    return false;
  }
  /* Deliberately the ACTIVE object: the operator is invoked onto whatever participant the user is
   * looking at, and the session is published on every target. */
  const Object *ob = CTX_data_active_object(C);
  return ob && ob->runtime->sculpt_session && ob->runtime->sculpt_session->curve_patch_session;
}

/* -------------------------------------------------------------------- */
/** \name Geometry-Only Hit Tests
 *
 * Wrappers around the shared `_from_geometry` pick cores (`paint_curve_sync.cc`).
 * \{ */

/** Control point under `pos` for X-to-delete, mirroring the combined hit tests in the modal's
 * `LEFTMOUSE` press handler (radius widget, pivot/handles, then segment wire). Returns -1 when
 * nothing is hovered -- in that case X must reach `PAINT_OT_brush_colors_flip` (and, during an
 * active stencil RMB-drag, `BRUSH_OT_stencil_control`'s axis constraints). */
static int patch_find_point_index_at_pos_for_delete(const bke::CurvesGeometry &geom,
                                                    const ViewContext *vc,
                                                    const float pos[2])
{
  if (!paintcurve_geometry_is_valid(geom)) {
    return -1;
  }

  Vector<PaintCurvePoint> screen_points;
  paintcurve_build_screen_points_from_geometry(geom, true, vc, screen_points);

  const int radius_hit = paintcurve_find_radius_handle_at_pos_from_geometry(
      geom, screen_points.as_span(), pos, PAINT_CURVE_RADIUS_HANDLE_CIRCLE_RADIUS);
  if (radius_hit >= 0) {
    return radius_hit;
  }

  char selflag = 0;
  const int hit = paintcurve_find_in_screen_points(screen_points.as_span(),
                                                   pos,
                                                   /*ignore_pivot=*/false,
                                                   PAINT_CURVE_POINT_SELECT_THRESHOLD,
                                                   &selflag);
  if (hit >= 0) {
    return hit;
  }

  int segment_index = -1;
  int segment_index_next = -1;
  float edge_t = 0.0f;
  if (paintcurve_find_closest_segment_from_geometry(geom,
                                                    true,
                                                    vc,
                                                    {},
                                                    pos,
                                                    PAINT_CURVE_POINT_SELECT_THRESHOLD,
                                                    &segment_index,
                                                    &segment_index_next,
                                                    &edge_t))
  {
    return edge_t < 0.5f ? segment_index : segment_index_next;
  }

  return -1;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Shared Active-Point Actions
 *
 * Bodies shared by the modal's own hotkeys and by the context-menu operators further down, so the
 * two entry points cannot drift apart.
 * \{ */

/** Refresh the paint-curve overlay in every 3D View / Image editor (cheap; per MOUSEMOVE frame).
 */
void curve_patch_tag_overlay_redraw_all(bContext *C)
{
  ED_paint_curve_overlay_tag_redraw_all(C);
}

/** Overlay plus the finished-stroke redraw handshake after a discrete edit (drag release, undo,
 * delete, etc.). Always issues the shared #UpdateType::Position flush; Image/Color effects also
 * need their own type so #flush_update_done reaches the #SPACE_IMAGE loop and the paint-done
 * handshake -- the same reason #curve_patch_finish_commit issues a second effect-typed flush.
 * Without that second call, Texture Paint (Draw brush / image canvas) keeps a stale GPU preview
 * after moving points or segments even though the ImBuf was already re-stamped. */
void curve_patch_tag_viewports_redraw_after_edit(bContext &C, const CurvePatchSession &patch)
{
  ED_paint_curve_overlay_tag_redraw_all(&C);
  /* Every stamped target, not just the active object: a modal event can arrive with a secondary
   * as the active object, and a commit/cancel ended the WHOLE session. */
  for (const CurvePatchObjectTarget &target : patch.targets) {
    if (target.ob != nullptr) {
      flush_update_done(&C, *target.ob, UpdateType::Position);
    }
  }
  if (!patch.has_primary_effect()) {
    return;
  }
  /* Redraw, not commit: an invalidated target still needs its effect-typed flush even though it
   * cannot be restored or committed. */
  for (const CurvePatchObjectTarget &target : patch.targets) {
    if (target.ob == nullptr || target.effect == nullptr) {
      continue;
    }
    const UpdateType update_type = target.effect->update_type();
    if (update_type != UpdateType::Position &&
        bits::any_bit_set(target.apply.all_touched_nodes))
    {
      flush_update_done(&C, *target.ob, update_type);
    }
  }
}

/* Defined below; the host reaches them from inside the shared editing core. */
static void curve_patch_edit_context_menu_open(bContext *C);
static bool curve_patch_edit_session_finish(bContext *C, bool is_cancel, Object *target = nullptr);

/**
 * 3D Sculpt Mode's target, both for the shared action bodies (`paint_curve_patch_actions.hh`) and
 * for the shared modal editor (`paint_curve_patch_editor.hh`).
 *
 * Owns nothing and is built on the stack per event: the object and the session are re-resolved
 * from the context every time, so a host stored across events could outlive either.
 */
class SculptCurvePatchHost : public CurvePatchEditorHost {
  Object &ob_;
  CurvePatchSession &patch_;
  ReportList *reports_;

 public:
  SculptCurvePatchHost(Object &ob, CurvePatchSession &patch, ReportList *reports)
      : ob_(ob), patch_(patch), reports_(reports)
  {
  }

  CurvePatchDocument &document() override
  {
    return patch_.doc;
  }

  bke::CurvesGeometry &curve() override
  {
    return patch_.active_item().control_curve;
  }

  /** Every patch of the session, so a click picks the closest point across all of them and makes
   * the patch it belongs to active. */
  void pickable_curves(Vector<bke::CurvesGeometry *> &r_curves) override
  {
    r_curves.clear();
    if (curve_patch_layer_solo(patch_)) {
      /* Solo: only the active curve can be picked, so a click never lands on a hidden one. The
       * Tab key and the curve list are what switch curves. */
      r_curves.append(&patch_.active_item().control_curve);
      return;
    }
    r_curves.reserve(patch_.doc.patches.size());
    for (CurvePatchItem &item : patch_.doc.patches) {
      r_curves.append(&item.control_curve);
    }
  }

  void pickable_curve_activate(const int index) override
  {
    /* An index into #pickable_curves: in Solo that list holds the active curve alone. */
    if (!curve_patch_layer_solo(patch_)) {
      patch_.doc.active_patch = index;
      curve_patch_layer_active_item_sync(patch_);
    }
  }

  /**
   * Drives the overlay's selected-point highlight as well as the index.
   *
   * `hd.selected_center` is read from the geometry's own selection attribute (see
   * #paintcurve_geom_get_selection), not from `active_point`, so without this a click would move
   * the point every drag and hotkey acts on while the diamond never visibly changed color. Matches
   * the classic paint-curve click (`paintcurve.select`, `paint_curve.cc`).
   */
  void active_point_set(const int point_index, const uint8_t sel_bits) override
  {
    patch_.doc.active_point = point_index;
    bke::CurvesGeometry &geom = this->curve();
    paintcurve_geom_set_all_selection(geom, 0);
    if (point_index >= 0) {
      paintcurve_geom_set_selection(geom, point_index, sel_bits);
    }
  }

  /* Overlay tag only, NOT #curve_patch_tag_viewports_redraw_after_edit: this runs once per
   * MOUSEMOVE of a drag, and that helper's `flush_update_done()` would clear the `RV3D_PAINTING`
   * that the `flush_update_step()` at the end of the re-stamp just set -- killing the live
   * preview. The full flush belongs to #interaction_end. */
  void restamp(bContext &C) override
  {
    curve_patch_restore_and_restamp(C, patch_);
    curve_patch_tag_overlay_redraw_all(&C);
  }

  void interaction_end(bContext &C) override
  {
    curve_patch_tag_viewports_redraw_after_edit(C, patch_);
  }

  void redraw(bContext &C) override
  {
    /* Hover and the Ctrl+RMB insert preview are drawn by the overlay engine, which only rebuilds
     * on a tagged viewport redraw. This modal consumes events the paint-cursor poll would
     * otherwise deliver, so the tag has to be issued explicitly. */
    curve_patch_tag_overlay_redraw_all(&C);
  }

  void undo_push() override
  {
    curve_patch_undo_push(patch_);
  }

  /* No `undo_step_back` / `undo_step_forward` here: stepping the session history is bound to this
   * mode's own modal keymap (#CURVE_PATCH_MODAL_UNDO / #CURVE_PATCH_MODAL_REDO), which the
   * operator handles before anything reaches the shared editor. */

  void status_refresh(bContext &C) override
  {
    curve_patch_edit_status_set(&C, patch_);
  }

  void commit(bContext &C) override
  {
    curve_patch_edit_session_finish(&C, /*is_cancel=*/false);
  }

  void cancel(bContext &C) override
  {
    curve_patch_edit_session_finish(&C, /*is_cancel=*/true);
  }

  /** The live-brush watchdog runs in the modal itself, above its own pass-through gate, so that a
   * slider dragged in the N-panel is caught even when the event never reaches the editing core.
   * Reporting `false` here keeps the core from polling it a second time. */
  bool sync_live_brush(bContext & /*C*/) override
  {
    return false;
  }

  bool is_alive(bContext & /*C*/) override
  {
    const SculptSession *ss = ob_.runtime->sculpt_session;
    return ss != nullptr && ss->curve_patch_session == &patch_;
  }

  void context_menu_open(bContext &C) override
  {
    curve_patch_edit_context_menu_open(&C);
  }

  /** The live brush decides which per-point handles are on screen; the editing core hit-tests
   * exactly those. */
  CurvePatchHandleVisibility handle_visibility(bContext &C) const override
  {
    const ToolSettings *tool_settings = CTX_data_tool_settings(&C);
    const Sculpt *sd = tool_settings ? tool_settings->sculpt : nullptr;
    const Brush *brush = sd ? BKE_paint_brush_for_read(&sd->paint) : nullptr;
    return ED_curve_patch_handle_visibility_get(brush);
  }

  ReportList *reports() override
  {
    return reports_;
  }
};

/**
 * The 3D viewport the patch is edited in: everything projects through a #ViewContext, and a whole
 * point stays on the surface while it is dragged.
 *
 * Built on the stack per event -- the object and the session are re-resolved from the context
 * every time -- so the one piece of state that must outlive an event, the snap context, is
 * BORROWED from the operator data rather than owned here. Rebuilding it per mouse move would
 * re-walk the object's snap BVH.
 */
class SculptScreenAdapter : public CurvePatchScreenAdapter {
  Object &ob_;
  CurvePatchSession &patch_;
  /* Refreshed from the context on every use: a window-level modal's region moves between split
   * viewports, and `pick_space_get` hands out a pointer to this. */
  mutable ViewContext vc_ = {};
  PaintCurveSnapContext *&snap_ctx_;
  Vector<const Object *> &add_target_refused_;

 public:
  SculptScreenAdapter(Object &ob,
                      CurvePatchSession &patch,
                      PaintCurveSnapContext *&snap_ctx,
                      Vector<const Object *> &add_target_refused)
      : ob_(ob), patch_(patch), snap_ctx_(snap_ctx), add_target_refused_(add_target_refused)
  {
  }

  /** The pickers project object-space positions themselves, so the curve is handed over as-is with
   * a live #ViewContext and no projected copy. */
  bool pick_space_get(bContext &C,
                      const bke::CurvesGeometry &source,
                      bke::CurvesGeometry & /*r_projected_storage*/,
                      CurvePatchPickSpace &r_space) const override
  {
    vc_ = this->view_context_get(C);
    if (vc_.region == nullptr) {
      return false;
    }
    r_space.geom = &source;
    r_space.use_3d_space = true;
    r_space.vc = &vc_;
    return true;
  }

  /**
   * Same placement chain #paintcurve_point_add uses, so a new point lands on the surface here too.
   * The patch's own projection plane normal only stands in when no real surface was hit.
   */
  void place_new_point(bContext &C,
                       const int mval[2],
                       float3 &r_position,
                       float3 &r_normal) const override
  {
    const ViewContext vc = this->view_context_get(C);
    const float loc_fl[2] = {float(mval[0]), float(mval[1])};
    float obj_co[3];
    float obj_no[3];
    const bool placed = paintcurve_surface_place(
        &C, nullptr, vc, loc_fl, nullptr, /*use_depth_fallback=*/true, obj_co, obj_no);
    r_position = float3(obj_co);
    r_normal = placed ? float3(obj_no) : patch_.active_item().params.plane_normal;
  }

  /**
   * Always true: the modal's own pass-through gate (#ed::ModalViewportTracker) has already decided
   * whether the event belongs here, and it does so BEFORE the editing core is reached because it
   * also repoints `CTX_wm_area`/`CTX_wm_region` at the viewport under the cursor. A second, weaker
   * test here could only disagree with it.
   */
  bool event_in_region(bContext & /*C*/, const wmEvent & /*event*/) const override
  {
    return true;
  }

  void drag_point_apply(bContext &C,
                        bke::CurvesGeometry &curve,
                        const int point_index,
                        const float3 initial[3],
                        const float2 &mval_start,
                        const float2 &mval_now,
                        const bool add_target_modifier) const override
  {
    const ViewContext vc = this->view_context_get(C);
    float ob_to_world[4][4];
    float world_to_ob[4][4];
    copy_m4_m4(ob_to_world, ob_.object_to_world().ptr());
    copy_m4_m4(world_to_ob, ob_.world_to_object().ptr());

    /* Re-derive the pivot's current world position every move so the unprojection plane tracks
     * depth, but apply the delta to the ORIGINAL handle positions so drift does not accumulate. */
    const float3 &pivot = curve.positions()[point_index];
    float pivot_world[3];
    mul_v3_m4v3(pivot_world, ob_to_world, pivot);

    const float mval_init[2] = {mval_start.x, mval_start.y};
    const float mval_curr[2] = {mval_now.x, mval_now.y};

    /* Shift+drag targets the object under the cursor. The document (and therefore this point)
     * stays in the owner's space, so the multi-object half of the gesture reports the hit back in
     * that space; all that is left here is to apply it like any other surface snap. */
    float3 snap_co;
    float3 snap_no;
    if (add_target_modifier &&
        curve_patch_drag_point_onto_other_object(C,
                                                 patch_,
                                                 ob_,
                                                 vc,
                                                 mval_now,
                                                 float3(pivot_world),
                                                 snap_ctx_,
                                                 add_target_refused_,
                                                 snap_co,
                                                 snap_no))
    {
      paintcurve_apply_point_surface_snap(curve, point_index, initial, snap_co, snap_no);
      paintcurve_snap_marker_update(&C, ob_to_world, snap_co);
      curve.tag_positions_changed();
      return;
    }

    /* Keep the point on the surface while it is dragged, same as #paintcurve_point_slide_modal.
     * `use_depth_fallback` is off: the depth-buffer level needs a viewport redraw, which would run
     * on every mouse move. On a miss this falls through to the screen-delta path below. */
    float hit_obj[3];
    float hit_no_obj[3];
    if (snap_ctx_ == nullptr) {
      snap_ctx_ = ED_paintcurve_snap_context_create();
    }
    if (paintcurve_surface_place(&C,
                                 snap_ctx_,
                                 vc,
                                 mval_curr,
                                 pivot_world,
                                 /*use_depth_fallback=*/false,
                                 hit_obj,
                                 hit_no_obj))
    {
      paintcurve_apply_point_surface_snap(
          curve, point_index, initial, float3(hit_obj), float3(hit_no_obj));
      paintcurve_snap_marker_update(&C, ob_to_world, hit_obj);
    }
    else {
      paintcurve_snap_marker_clear();
      float obj_delta[3];
      paintcurve_object_delta_from_screen_drag(
          &vc, world_to_ob, pivot_world, mval_init, mval_curr, obj_delta);
      paintcurve_apply_point_translate_3d(curve, point_index, initial, float3(obj_delta));
      curve.calculate_bezier_auto_handles();
      curve.calculate_bezier_aligned_handles();
    }
    curve.tag_positions_changed();
  }

  void drag_handle_apply(bContext &C,
                         bke::CurvesGeometry &curve,
                         const int point_index,
                         const bool handle_is_left,
                         const float2 &mval) const override
  {
    const ViewContext vc = this->view_context_get(C);
    float ob_to_world[4][4];
    float world_to_ob[4][4];
    copy_m4_m4(ob_to_world, ob_.object_to_world().ptr());
    copy_m4_m4(world_to_ob, ob_.world_to_object().ptr());

    /* Project the cursor onto the pivot plane (#paintcurve_screen_to_object). Not
     * #paintcurve_apply_handle_move_3d -- that path also rotates the opposite handle and rewrites
     * Free/Align types, while the editing core has already settled the types. */
    const float3 &pivot = curve.positions()[point_index];
    float pivot_world[3];
    mul_v3_m4v3(pivot_world, ob_to_world, pivot);

    const float mval_curr[2] = {mval.x, mval.y};
    paintcurve_screen_to_object(&vc,
                                pivot_world,
                                world_to_ob,
                                mval_curr,
                                paintcurve_geom_co(curve, point_index, handle_is_left ? 0 : 2));

    /* Re-aligns the OTHER handle's direction while preserving its length, so the curve stays
     * tangent-continuous through an Align point. */
    curve.calculate_bezier_auto_handles();
    curve.calculate_bezier_aligned_handles();
    curve.tag_positions_changed();
  }

  void drag_segment_apply(bContext &C,
                          bke::CurvesGeometry &curve,
                          const int point_a,
                          const int point_b,
                          const float segment_t,
                          const float2 &mval) const override
  {
    const ViewContext vc = this->view_context_get(C);
    float ob_to_world[4][4];
    float world_to_ob[4][4];
    copy_m4_m4(ob_to_world, ob_.object_to_world().ptr());
    copy_m4_m4(world_to_ob, ob_.world_to_object().ptr());

    /* Matches #paintcurve_apply_segment_move_3d's own modal caller (paint_curve.cc): the
     * unprojection plane is anchored at the segment's first endpoint, not re-derived per move from
     * anything else -- the segment's own two endpoints do not move, only their shared handles
     * do. */
    float depth_world[3];
    mul_v3_m4v3(depth_world, ob_to_world, curve.positions()[point_a]);

    const float mval_curr[2] = {mval.x, mval.y};
    paintcurve_apply_segment_move_3d(
        curve, point_a, point_b, segment_t, &vc, world_to_ob, mval_curr, depth_world);
    curve.tag_positions_changed();
  }

  float3 space_delta_from_screen(bContext &C,
                                 const float3 &reference,
                                 const float2 &mval_start,
                                 const float2 &mval_now) const override
  {
    const ViewContext vc = this->view_context_get(C);
    float world_to_ob[4][4];
    copy_m4_m4(world_to_ob, ob_.world_to_object().ptr());

    /* The same unprojection plane the point drag falls back on when surface snap misses: anchored
     * at the reference point's depth, so a screen delta means a comparable object-space one. */
    float reference_world[3];
    mul_v3_m4v3(reference_world, ob_.object_to_world().ptr(), reference);

    const float start[2] = {mval_start.x, mval_start.y};
    const float now[2] = {mval_now.x, mval_now.y};
    float obj_delta[3];
    paintcurve_object_delta_from_screen_drag(
        &vc, world_to_ob, reference_world, start, now, obj_delta);
    return float3(obj_delta);
  }

  bool project_to_screen(bContext &C, const float3 &co, float2 &r_mval) const override
  {
    const ViewContext vc = this->view_context_get(C);
    if (vc.region == nullptr || vc.rv3d == nullptr) {
      return false;
    }
    float screen[2];
    paintcurve_object_to_screen(&vc, ob_.object_to_world().ptr(), co, screen);
    if (!isfinite(screen[0]) || !isfinite(screen[1])) {
      return false;
    }
    r_mval = float2(screen[0], screen[1]);
    return true;
  }

  /** World X/Y/Z carried into the object's space, matching what the Transform hand-off constrained
   * to: it built its axes from `t->spacemtx`, which for this converter is the world basis. */
  void constraint_axes_get(bContext &C, float3 r_axes[3], float3 &r_view_axis) const override
  {
    const float4x4 world_to_ob = ob_.world_to_object();
    for (const int axis : IndexRange(3)) {
      float3 world_dir(0.0f);
      world_dir[axis] = 1.0f;
      r_axes[axis] = math::normalize(math::transform_direction(world_to_ob, world_dir));
    }
    /* The view direction, so an unconstrained rotation turns in the plane of the screen. */
    const ViewContext vc = this->view_context_get(C);
    float3 view_world(0.0f, 0.0f, 1.0f);
    if (vc.rv3d != nullptr) {
      view_world = float3(vc.rv3d->viewinv[2]);
    }
    r_view_axis = math::normalize(math::transform_direction(world_to_ob, view_world));
  }

 private:
  ViewContext view_context_get(bContext &C) const
  {
    Depsgraph *depsgraph = CTX_data_depsgraph_pointer(&C);
    ViewContext vc = ED_view3d_viewcontext_init(&C, depsgraph);
    /* The document lives in the owner's object space. If a secondary is the active object, the
     * context's obact would raycast/snap the wrong mesh -- the curve is still the owner's. */
    vc.obact = &ob_;
    return vc;
  }
};

static bool curve_patch_active_point_is_valid(const CurvePatchSession &patch)
{
  const bke::CurvesGeometry &geom = patch.active_item().control_curve;
  return patch.doc.active_point >= 0 && paintcurve_geometry_is_valid(geom) &&
         patch.doc.active_point < geom.points_num();
}

/* The five actions below are thin per-mode wrappers: they resolve this mode's host and call the
 * shared body in `paint_curve_patch_actions.hh`, which both the 3D and the flat-canvas editor run.
 * The wrappers exist so the modal's own call sites keep their current signatures. */

/* Returns false (having reported why) when the point cannot be removed. */
static bool curve_patch_delete_active_point(bContext &C,
                                            Object &ob,
                                            CurvePatchSession &patch,
                                            ReportList *reports)
{
  SculptCurvePatchHost host(ob, patch, reports);
  return curve_patch_action_delete_point(C, host, patch.doc.active_point);
}

static void curve_patch_set_active_handle_type(bContext &C,
                                               Object &ob,
                                               CurvePatchSession &patch,
                                               const ed::curves::SetHandleType dst_type)
{
  SculptCurvePatchHost host(ob, patch, nullptr);
  curve_patch_action_set_handle_type(C, host, patch.doc.active_point, dst_type);
}

static bool curve_patch_toggle_cyclic(bContext &C, Object &ob, CurvePatchSession &patch)
{
  SculptCurvePatchHost host(ob, patch, nullptr);
  return curve_patch_action_toggle_cyclic(C, host);
}

static bool curve_patch_reseed_stamps(bContext &C, Object &ob, CurvePatchSession &patch)
{
  SculptCurvePatchHost host(ob, patch, nullptr);
  return curve_patch_action_reseed_stamps(C, host);
}

static bool curve_patch_switch_direction(bContext &C, Object &ob, CurvePatchSession &patch)
{
  SculptCurvePatchHost host(ob, patch, nullptr);
  return curve_patch_action_switch_direction(C, host);
}

static bool curve_patch_is_cyclic(const CurvePatchSession &patch)
{
  const bke::CurvesGeometry &geom = patch.active_item().control_curve;
  return paintcurve_geometry_is_valid(geom) && geom.curves_num() > 0 && geom.cyclic()[0];
}

/* Right-click menu over a control point. The two point actions go through real operators (declared
 * below) because a popup can only invoke operators, never call back into the running modal; the
 * remaining entries are plain brush properties, which need no operator at all -- the modal's
 * live-sync poll notices the changed `mtex` values and re-stamps on its next tick. */
static void curve_patch_edit_context_menu_open(bContext *C)
{
  ui::PopupMenu *pup = ui::popup_menu_begin(C, IFACE_("Curve Patch"), ICON_NONE);
  ui::Layout &layout = *ui::popup_menu_layout(pup);
  layout.operator_context_set(wm::OpCallContext::InvokeDefault);
  layout.op_menu_enum(
      C, "SCULPT_OT_curve_patch_handle_type_set", "type", IFACE_("Handle Type"), ICON_NONE);

  CurvePatchSession &patch = patch_cache_of(C);
  const bool is_cyclic = curve_patch_is_cyclic(patch);
  const ToolSettings *tool_settings = CTX_data_tool_settings(C);
  Brush *brush = (tool_settings && tool_settings->sculpt) ?
                     BKE_paint_brush(&tool_settings->sculpt->paint) :
                     nullptr;

  /* The active point is set by the right-click hit test just before the menu opens. Both look
   * values are edited through the session RNA: a popup can only invoke operators or edit plain
   * properties, and the custom setters/update callbacks do the restamp. */
  if (curve_patch_active_point_is_valid(patch)) {
    Object &ob = curve_patch_edit_object(C, patch);
    PointerRNA session_ptr = RNA_pointer_create_discrete(
        &ob.id, RNA_CurvePatchSession, static_cast<void *>(&patch));
    layout.separator();
    layout.prop(&session_ptr,
                "active_point_opacity",
                UI_ITEM_NONE,
                IFACE_("Point Opacity"),
                ICON_NONE);
    layout.prop(&session_ptr,
                "active_point_opacity_falloff",
                UI_ITEM_NONE,
                IFACE_("Opacity Falloff"),
                ICON_NONE);
  }

  layout.separator();
  layout.op("SCULPT_OT_curve_patch_toggle_cyclic",
            is_cyclic ? IFACE_("Open Curve") : IFACE_("Close Curve"),
            ICON_NONE);
  layout.op("SCULPT_OT_curve_patch_switch_direction", IFACE_("Switch Direction"), ICON_NONE);

  /* Ribbon mode has no randomization, so the entry would poll false and only ever show greyed
   * out -- leave it out entirely there. */
  if (patch.active_item().params.stamp_mode == CurvePatchStampMode::Stamps) {
    layout.op("SCULPT_OT_curve_patch_stamp_reseed", std::nullopt, ICON_NONE);

    /* POINTS layout: the per-point texture assignment, only meaningful when the stamps actually
     * draw from the texture list. The active point was set by the right-click hit test just
     * before the menu opened. */
    if (patch.active_item().params.stamp_layout == bke::CurvePatchStampLayout::Points && brush &&
        brush->curve_patch.stamp_texture_source == BRUSH_CURVE_PATCH_TEX_MULTI &&
        curve_patch_active_point_is_valid(patch))
    {
      layout.separator();
      layout.label(IFACE_("Point Texture"), ICON_NONE);
      layout.op_menu_enum(
          C, "SCULPT_OT_curve_patch_point_texture_set", "slot", IFACE_("Texture"), ICON_NONE);
      layout.op("SCULPT_OT_curve_patch_point_texture_browse",
                IFACE_("Browse Image..."),
                ICON_IMAGE_DATA);
    }
  }

  if (brush != nullptr) {
    /* These identifiers are strings the compiler cannot check: they must track
     * #rna_def_brush_curve_patch_settings, and the pointer must be the settings block itself. */
    PointerRNA settings_ptr = RNA_pointer_create_discrete(
        &brush->id, RNA_BrushCurvePatchSettings, &brush->curve_patch);
    layout.separator();
    /* A closed curve has no ends to fade, and the relief ignores the setting there -- so do not
     * offer it. The brush panel still shows it: it has no access to the live patch, and the
     * setting remains meaningful for every open one. */
    if (!is_cyclic) {
      /* Enum props in popup menus must use #Layout::prop_menu_enum, not #Layout::prop: the
       * string overload passes #RNA_NO_INDEX, which routes enums through #item_with_label and
       * leaves later items in the value column (see the Curve Patch context menu layout). */
      PropertyRNA *end_falloff_prop = RNA_struct_find_property(&settings_ptr, "end_falloff");
      layout.prop_menu_enum(&settings_ptr, end_falloff_prop, IFACE_("End Falloff"), ICON_NONE);
      if (brush->curve_patch.end_falloff == BRUSH_CURVE_PATCH_END_SMOOTH) {
        layout.prop(&settings_ptr,
                    "end_falloff_percent",
                    UI_ITEM_NONE,
                    IFACE_("Falloff Length"),
                    ICON_NONE);
      }
      PropertyRNA *start_point_shape_prop = RNA_struct_find_property(&settings_ptr,
                                                                     "start_point_shape");
      layout.prop_menu_enum(
          &settings_ptr, start_point_shape_prop, IFACE_("Falloff Start Point"), ICON_NONE);
      PropertyRNA *end_point_shape_prop = RNA_struct_find_property(&settings_ptr,
                                                                   "end_point_shape");
      layout.prop_menu_enum(
          &settings_ptr, end_point_shape_prop, IFACE_("Falloff End Point"), ICON_NONE);
    }
    layout.prop(
        &settings_ptr, "use_swap_axis", UI_ITEM_NONE, IFACE_("Swap Texture Axis"), ICON_NONE);
  }

  layout.separator();
  layout.op("SCULPT_OT_curve_patch_delete_point", std::nullopt, ICON_NONE);
  ui::popup_menu_end(C, pup);
}

/** \} */

/* Status-bar hint, refreshed on invoke and every axis toggle. Doubles as a visible signal that
 * an event actually reached this modal handler -- if the text never appears/updates, the
 * event isn't getting here at all (as opposed to it arriving but the texture effect being hard
 * to see for a given brush/texture setup). The keys are read from this operator's modal keymap,
 * so #WorkspaceStatus::opmodal can show whatever the user rebound them to. */
void curve_patch_edit_status_set(bContext *C, const CurvePatchSession &patch)
{
  WorkspaceStatus status(C);
  const wmOperatorType *ot = WM_operatortype_find("SCULPT_OT_curve_patch_edit", true);
  if (ot && ot->modalkeymap) {
    /* A Stack Layers effect has no Cancel: both keys end the session and keep its curves, so Esc
     * reads as Finish rather than as a discard. */
    status.opmodal(IFACE_("Commit"), ot, CURVE_PATCH_MODAL_CONFIRM);
    status.opmodal(patch.is_layer_effect() ? IFACE_("Finish") : IFACE_("Cancel"),
                   ot,
                   CURVE_PATCH_MODAL_CANCEL);
    status.opmodal(IFACE_("Undo"), ot, CURVE_PATCH_MODAL_UNDO);
    status.opmodal(patch.active_item().params.swap_axis ? IFACE_("Swap Texture Axis (now U)") :
                                                          IFACE_("Swap Texture Axis (now V)"),
                   ot,
                   CURVE_PATCH_MODAL_SWAP_AXIS);
    status.opmodal(curve_patch_is_cyclic(patch) ? IFACE_("Open Curve") : IFACE_("Close Curve"),
                   ot,
                   CURVE_PATCH_MODAL_TOGGLE_CYCLIC);
    /* The three keyboard transforms are handled by the shared editing core now, but they still
     * arrive through this modal keymap, so `opmodal()` still resolves their real bindings. */
    status.opmodal(IFACE_("Move"), ot, CURVE_PATCH_MODAL_TRANSLATE);
    status.opmodal(IFACE_("Rotate"), ot, CURVE_PATCH_MODAL_ROTATE);
    status.opmodal(IFACE_("Resize"), ot, CURVE_PATCH_MODAL_SCALE);
    status.opmodal(IFACE_("Radius"), ot, CURVE_PATCH_MODAL_RADIUS);
    status.opmodal(IFACE_("Delete Point"), ot, CURVE_PATCH_MODAL_DELETE);
  }
  else {
    status.item(IFACE_("Commit"), ICON_EVENT_RETURN);
    status.item(IFACE_("Cancel"), ICON_EVENT_ESC);
    status.item(IFACE_("Undo"), ICON_EVENT_CTRL, ICON_EVENT_Z);
    status.item(patch.active_item().params.swap_axis ? IFACE_("Swap Texture Axis (now U)") :
                                                       IFACE_("Swap Texture Axis (now V)"),
                ICON_EVENT_Y);
    status.item(curve_patch_is_cyclic(patch) ? IFACE_("Open Curve") : IFACE_("Close Curve"),
                ICON_EVENT_C);
  }
  /* Reseed has no shortcut -- this modal has no free key left -- so advertise the route that does
   * reach it. Meaningless in Ribbon mode, which has nothing random to re-roll. */
  if (patch.active_item().params.stamp_mode == CurvePatchStampMode::Stamps) {
    status.item(IFACE_("Reseed Stamps"), ICON_MOUSE_RMB);
    /* In POINTS layout the per-point handles exist only while the brush's toggles ask for them;
     * the hint says where the rest of the point actions live. */
    if (patch.active_item().params.stamp_layout == bke::CurvePatchStampLayout::Points) {
      status.item(IFACE_("Point Texture"), ICON_MOUSE_RMB);
    }
  }
}

static wmOperatorStatus curve_patch_edit_invoke(bContext *C,
                                                wmOperator *op,
                                                const wmEvent * /*event*/)
{
  CurvePatchEditOpData *data = MEM_new<CurvePatchEditOpData>(__func__);
  op->customdata = data;
  /* Seed the swap-axis watchdog; the live-input watchdog is seeded on the document below, once
   * the session is resolved (see #CurvePatchLiveInputs). */
  ToolSettings *tool_settings = CTX_data_tool_settings(C);
  if (tool_settings && tool_settings->sculpt) {
    Sculpt &sd = *tool_settings->sculpt;
    /* Non-const so `brush_at_invoke` can be handed straight back to `Paint::brush` when the modal
     * commits after a tool switch (see `curve_patch_edit_modal()`). */
    if (Brush *brush = BKE_paint_brush(&sd.paint)) {
      data->brush_at_invoke = brush;
      data->stroke_method_at_invoke = brush->stroke_method;
      data->last_synced_swap_axis = brush->curve_patch.swap_axis != 0;
    }
  }
  /* Snapshot the active tool of the viewport this patch belongs to (see
   * `CurvePatchEditOpData::tool_idname_at_invoke`). `CTX_wm_area()` is that viewport both here and
   * in the modal, which reads the frozen area captured at this moment. */
  if (const ScrArea *area = CTX_wm_area(C)) {
    if (const bToolRef *tref = area->runtime.tool) {
      STRNCPY(data->tool_idname_at_invoke, tref->idname);
    }
  }
  if (const Object *ob = CTX_data_active_object(C)) {
    data->object_session_uid_at_invoke = int(ob->id.session_uid);
    if (ob->runtime->sculpt_session && ob->runtime->sculpt_session->curve_patch_session) {
      data->session_serial_at_invoke = ob->runtime->sculpt_session->curve_patch_session->serial;
    }
  }
  WM_event_add_modal_handler_all_windows(C, op, SPACE_VIEW3D, RGN_TYPE_WINDOW);
  /* Drive the live-sync poll at a steady cadence (see `CurvePatchEditOpData::sync_timer`). 20 Hz:
   * fast enough that a panel change feels immediate, light enough that idle ticks -- which only
   * compare scalars and re-stamp on an actual change -- cost nothing. */
  const double sync_timer_step = 0.05;
  data->sync_timer = WM_event_timer_add(
      CTX_wm_manager(C), CTX_wm_window(C), TIMER, sync_timer_step);
  CurvePatchSession &patch = patch_cache_of(C);
  /* Seed the live-input watchdog on the document so the first poll does not re-stamp against
   * defaults (see #CurvePatchLiveInputs). Captured through the OWNER, which is what the modal's
   * own poll compares against -- the active object can differ from it the moment a secondary
   * target is active. */
  if (tool_settings && tool_settings->sculpt) {
    const Sculpt &sd = *tool_settings->sculpt;
    if (const Brush *brush = BKE_paint_brush_for_read(&sd.paint)) {
      const Object &ob = curve_patch_edit_object(C, patch);
      patch.doc.last_synced = curve_patch_live_inputs_capture_sculpt(sd.paint, *brush, ob);
    }
  }
  /* Seed the session undo stack with the state the anchor stroke produced. Ctrl+Z walks back to
   * this entry and, once there, cancels the patch instead of stepping further. Seeded only when
   * empty: a "Continue Editing" answer re-invokes this modal on a session that already has one, and
   * wiping it would throw away the user's in-session edit history. */
  if (patch.doc.undo_steps.is_empty()) {
    patch.doc.undo_step_current = -1;
    curve_patch_undo_push(patch);
  }
  curve_patch_edit_status_set(C, patch);
  return OPERATOR_RUNNING_MODAL;
}

/* Returns true when the patch was actually committed. A commit request can still end up writing
 * nothing -- see the `CurvePatchApplyState::invalidated` branch inside -- and the modal reports
 * that as `OPERATOR_CANCELLED`. */
static bool curve_patch_edit_finish(bContext *C, wmOperator *op, const bool is_cancel);

/* The operator-state half of #curve_patch_edit_finish, for the paths where the session has already
 * been ended through #CurvePatchEditorHost by the shared editing core. */
static void curve_patch_edit_teardown(bContext *C, wmOperator *op);

/**
 * True once the tool or the brush this patch was started with is no longer the active one, which
 * means the session has been superseded and must end (see the caller for why it commits).
 *
 * Two independent axes, because neither subsumes the other:
 *
 * - The BRUSH. Switching to another brush-based tool, the asset shelf, `brush.asset_activate` (V)
 *   and Python all reassign `Sculpt::paint.brush`
 *   (`toolsystem_brush_activate_from_toolref_for_object_paint()` -> #BKE_paint_brush_set,
 *   `wm_toolsystem.cc`). Catching this matters beyond ending the session: the incoming brush has
 *   never been through a paint stroke, so its pressure CurveMappings are still uninitialized
 *   (#bke::brush::common_pressure_curves_init runs from `PaintStroke`'s constructor only), and the
 *   next re-stamp dereferenced a null `CurveMap::table` inside #BKE_curvemapping_evaluateF
 *   (`mesh/sculpt.cc`'s `brush_strength()`).
 *
 * - The TOOL. Sculpt Mode's non-brush tools -- Move/Rotate/Scale/Transform, the Mesh/Cloth/Color
 *   filters, Trim, Line Project -- carry no brush at all, so switching to one leaves
 *   `Paint::brush` exactly as it was and the brush axis above stays blind to it.
 *
 * Both are polled rather than observed: the tool system publishes no notifier, only an RNA
 * message-bus message, and modal handlers receive neither.
 */
static bool curve_patch_edit_session_superseded(const bContext *C,
                                                const CurvePatchEditOpData &data)
{
  const ToolSettings *tool_settings = CTX_data_tool_settings(C);
  if (tool_settings && tool_settings->sculpt && data.brush_at_invoke &&
      BKE_paint_brush_for_read(&tool_settings->sculpt->paint) != data.brush_at_invoke)
  {
    return true;
  }
  if (data.tool_idname_at_invoke[0] != '\0') {
    const ScrArea *area = CTX_wm_area(C);
    const bToolRef *tref = area ? area->runtime.tool : nullptr;
    /* A null `tref` is not treated as a change: it only appears while
     * `toolsystem_refresh_screen_from_active_tool()` is mid-rebuild, which dispatches no events.
     */
    if (tref && !STREQ(tref->idname, data.tool_idname_at_invoke)) {
      return true;
    }
  }
  /* The Stroke Method can be switched in the brush panel while this modal runs in its own region;
   * that changes neither the active brush nor the active tool, so neither axis above sees it. */
  if (data.brush_at_invoke && data.brush_at_invoke->stroke_method != data.stroke_method_at_invoke) {
    return true;
  }
  return false;
}

/* Tear down this modal's operator state and hand the still-live session to the blocking
 * Apply/Cancel dialog #SCULPT_OT_curve_patch_edit_confirm. Used from two places in
 * `curve_patch_edit_modal()`: the supersede branch (brush / tool switch) and the liveness guard
 * (the active object was changed out from under a live patch). The dialog is told which brush the
 * patch was built with and which object owns it, both by `session_uid` so they survive the wait.
 */
static wmOperatorStatus curve_patch_edit_hand_to_confirm(bContext *C,
                                                         wmOperator *op,
                                                         CurvePatchEditOpData &data)
{
  const int brush_session_uid = data.brush_at_invoke ? int(data.brush_at_invoke->id.session_uid) :
                                                       0;
  const int object_session_uid = data.object_session_uid_at_invoke;

  curve_patch_edit_teardown(C, op);
  /* The session outlives the modal here, so the status bar is not cleared by the usual
   * #curve_patch_edit_session_finish yet -- and its Enter/Esc hints stop being true the moment
   * this modal stops listening. */
  ED_workspace_status_text(C, nullptr);

  PointerRNA props = WM_operator_properties_create("SCULPT_OT_curve_patch_edit_confirm");
  RNA_int_set(&props, "brush_session_uid", brush_session_uid);
  RNA_int_set(&props, "object_session_uid", object_session_uid);
  RNA_int_set(&props, "stroke_method_at_invoke", data.stroke_method_at_invoke);
  RNA_string_set(&props, "tool_idname_at_invoke", data.tool_idname_at_invoke);
  RNA_boolean_set(&props, "reopen_editor", true);
  const wmOperatorStatus status = WM_operator_name_call(
      C, "SCULPT_OT_curve_patch_edit_confirm", wm::OpCallContext::InvokeDefault, &props, nullptr);
  WM_operator_properties_free(&props);

  /* The dialog owns the session from here. If it never opened -- its poll refused, or the popup
   * could not be built -- nothing else would ever end the session, so discard it on its real
   * owner rather than leave a patch with no owner. */
  if ((status & OPERATOR_RUNNING_MODAL) == 0) {
    Object *owner = (object_session_uid != 0) ?
                        id_cast<Object *>(BKE_libblock_find_session_uid(
                            CTX_data_main(C), ID_OB, uint32_t(object_session_uid))) :
                        CTX_data_active_object(C);
    if (owner && owner->runtime->sculpt_session &&
        owner->runtime->sculpt_session->curve_patch_session)
    {
      curve_patch_edit_session_finish(C, /*is_cancel=*/true, owner);
    }
  }
  return OPERATOR_CANCELLED;
}

/**
 * End a superseded session without asking when the takeover is lossless and the commit would
 * still re-stamp with the brush the patch was built from.
 *
 * Switching to the Curve Edit tool is that case: the tool carries no brush, so the session's
 * snapshot is still the active one and the commit reads the brush the patch was built from -- the
 * reason the generic path must ask. An effect of the Stack Layers keeps its curves in its
 * container, so the commit is lossless and undoable. The brush identity check is what makes the
 * commit safe: the final re-stamp reads the live brush, and an incoming one has never been through
 * a paint stroke, so its pressure CurveMappings are uninitialized.
 *
 * Returns true when it committed and tore the operator down; the caller then ends the modal.
 */
static bool curve_patch_edit_try_safe_supersede(bContext *C,
                                                 wmOperator *op,
                                                 const CurvePatchEditOpData &data)
{
  const ScrArea *area = CTX_wm_area(C);
  const bToolRef *tool = area ? area->runtime.tool : nullptr;
  const ToolSettings *tool_settings = CTX_data_tool_settings(C);
  if (tool == nullptr || !ED_paint_curve_is_curves_edit_tool(tool->idname) ||
      (data.brush_at_invoke &&
       (tool_settings == nullptr || tool_settings->sculpt == nullptr ||
        BKE_paint_brush_for_read(&tool_settings->sculpt->paint) != data.brush_at_invoke)))
  {
    return false;
  }

  Object *ob = CTX_data_active_object(C);
  if (ob == nullptr || ob->runtime == nullptr || ob->runtime->sculpt_session == nullptr) {
    return false;
  }
  const CurvePatchSession *live = ob->runtime->sculpt_session->curve_patch_session;
  if (live == nullptr || !live->is_layer_effect()) {
    return false;
  }

  /* Commit through the session's OWNER: the session-ending commit refuses any object but the
   * owner, and the active object can be a secondary target while this modal runs. */
  curve_patch_commit_on_session_end(*C, live->owner != nullptr ? *live->owner : *ob);
  curve_patch_edit_teardown(C, op);
  /* Entering this session activated the effect's brush, whose tool is exclusive to the Sculpt
   * display group, so the toolbar has been reading 'SCULPT' since. Switching to the Curve Edit
   * tool is the selection mode's own door: put the group back to 'PAINT' so the overlay lands in
   * it, and let the toolbar re-render the switch. */
  ED_paint_curve_sculpt_tool_display_set(C, true);
  WM_event_add_notifier(C, NC_SPACE | ND_SPACE_VIEW3D, nullptr);
  ED_workspace_status_text(C, nullptr);
  return true;
}

static wmOperatorStatus curve_patch_edit_modal(bContext *C, wmOperator *op, const wmEvent *event)
{
  CurvePatchEditOpData &data = *static_cast<CurvePatchEditOpData *>(op->customdata);

  /* A session entered from a stack row activation starts while the toolsystem is still rebuilding
   * after the effect's brush was picked, so the area has no tool ref at invoke and the snapshot
   * stays empty -- which disables the tool-switch check in #curve_patch_edit_session_superseded
   * and leaves this modal swallowing every click. Take the snapshot at the first event instead. */
  if (data.tool_idname_at_invoke[0] == '\0') {
    if (const ScrArea *area = CTX_wm_area(C)) {
      if (const bToolRef *tref = area->runtime.tool) {
        STRNCPY(data.tool_idname_at_invoke, tref->idname);
      }
    }
  }

  /* The live patch's backing data can vanish out from under this modal operator without an
   * explicit Enter/Esc: unhandled keys (see the `default:` case below) deliberately pass through
   * to the ordinary View3D keymap. A session teardown that never calls #curve_patch_edit_finish
   * (object free, a committed undo from another operator) would otherwise leave the next event
   * dereferencing a dangling `SculptSession`/`curve_patch_session` in #patch_cache_of.
   * `curve_patch_edit_poll()` only guards the initial invoke. */
  const Object *ob_check = CTX_data_active_object(C);
  /* A session of the same object that replaced this modal's own (an effect switch commits the old
   * one and starts the next) is not the one this modal was started for. */
  if (!ob_check || !ob_check->runtime->sculpt_session ||
      !ob_check->runtime->sculpt_session->curve_patch_session ||
      ob_check->runtime->sculpt_session->curve_patch_session->serial !=
          data.session_serial_at_invoke)
  {
    /* The active object has no live patch. If the *invoke-time owner* still does, the user
     * switched the active object away from a live edit -- hand that patch to the Apply/Cancel
     * dialog, targeted at its real owner, instead of silently stranding it (its preview would
     * stay on screen with no way to commit, and the exclusivity guards -- which only check the
     * active object -- would then let a second session start). */
    const Object *owner =
        (data.object_session_uid_at_invoke != 0) ?
            id_cast<Object *>(BKE_libblock_find_session_uid(
                CTX_data_main(C), ID_OB, uint32_t(data.object_session_uid_at_invoke))) :
            nullptr;
    if (owner && owner->runtime->sculpt_session &&
        owner->runtime->sculpt_session->curve_patch_session &&
        owner->runtime->sculpt_session->curve_patch_session->serial ==
            data.session_serial_at_invoke)
    {
      return curve_patch_edit_hand_to_confirm(C, op, data);
    }

    /* A successor session of the same object has its own status text; leave it alone. */
    if (!(ob_check && ob_check->runtime->sculpt_session &&
          ob_check->runtime->sculpt_session->curve_patch_session))
    {
      ED_workspace_status_text(C, nullptr);
    }
    if (data.sync_timer) {
      WM_event_timer_remove(CTX_wm_manager(C), CTX_wm_window(C), data.sync_timer);
    }
    curve_patch_edit_snap_ctx_free(data);
    MEM_delete(&data);
    op->customdata = nullptr;
    WM_event_remove_modal_handler_other_windows(C, op);
    return OPERATOR_CANCELLED;
  }

  /* Windows opened after invoke only get a handler once this runs (also polled from the overlay
   * redraw cursor on MOUSEMOVE in any viewport). Without it, #sculpt_mode_and_brush_poll blocks
   * strokes globally but nothing in that window consumes curve-edit events. */
  WM_event_add_modal_handler_all_windows(C, op, SPACE_VIEW3D, RGN_TYPE_WINDOW);

  /* End this modal once another tool, brush or workspace has taken over (see
   * #curve_patch_edit_session_superseded for how that is detected and why it has to be polled),
   * and ask the user what to do with the patch.
   *
   * Deliberately ABOVE the live-sync block below, which would otherwise read an incoming brush's
   * parameters and re-stamp with them before the switch is ever noticed. */
  if (curve_patch_edit_session_superseded(C, data)) {
    if (curve_patch_edit_try_safe_supersede(C, op, data)) {
      return OPERATOR_CANCELLED;
    }
    /* The decision is the USER's, not this modal's. A supersede is not an instruction to keep the
     * patch: switching workspace is the clearest case -- the patch would be stamped into the image
     * (or the mesh) by the mere act of looking at another tab, with the interactive session that
     * could still undo it already gone. So hand the session to
     * #SCULPT_OT_curve_patch_edit_confirm, which puts up a blocking Apply/Cancel dialog and only
     * then commits or restores.
     *
     * Only the OPERATOR state is torn down here; the session deliberately stays alive, so its
     * preview remains on screen while the dialog is up and either answer still has a patch to act
     * on. #curve_patch_edit_teardown is the half of #curve_patch_edit_finish that owns no session,
     * which is exactly the split needed. Returning #OPERATOR_CANCELLED does not reach
     * #curve_patch_edit_cancel: the window manager only calls `wmOperatorType::cancel` when it
     * removes a handler whose operator is still live (`wm_event_free_handler()`), never for a
     * modal that ended by returning (`wm_handler_operator_call()`).
     *
     * The brush is handed over by `session_uid` rather than restored around the call the way this
     * branch used to, because the commit now happens later, from the dialog. It still has to run
     * with the brush the patch was built from: the final re-stamp reads the live brush, and an
     * incoming one has never been through a paint stroke, so its pressure CurveMappings are
     * uninitialized (see #curve_patch_edit_session_superseded). A `session_uid` also survives the
     * wait, which a raw pointer parked across an unbounded dialog would not. */
    return curve_patch_edit_hand_to_confirm(C, op, data);
  }

  CurvePatchSession &patch = patch_cache_of(C);
  /* The DOCUMENT lives on the owner. A modal event can arrive while a secondary target is the
   * active object, and every projection/hit-test/snap below is defined in the document's (owner's)
   * object space; using the secondary's matrix here would draw its mirror but edit the document
   * through the wrong basis. The overlay still shows the secondary's mirror, whose world-space
   * curve is the same one, so the hit positions coincide on screen. */
  Object &ob = curve_patch_edit_object(C, patch);

  /* A pick in the Active Tool curve list only writes `PaintVector::active_item`; the session
   * follows it here, like a Tab press, so the switch needs no exit from the session. */
  bool look_changed = false;
  if (curve_patch_layer_active_item_follow(patch, &look_changed)) {
    curve_patch_edit_status_set(C, patch);
    curve_patch_restore_and_restamp(*C, patch);
    curve_patch_tag_viewports_redraw_after_edit(*C, patch);
  }
  /* A per-point opacity or opacity-falloff edit restamps from its own RNA update callback (the
   * panel is not the viewport), so all the modal has to do is fold it into the same
   * gesture-deferred undo step. */
  const bool rna_look_changed = patch.rna_look_changed;
  patch.rna_look_changed = false;
  /* One undo step per gesture on a slider: it is recorded once the values stop moving. */
  if (look_changed || rna_look_changed) {
    data.look_undo_pending = true;
  }
  else if (data.look_undo_pending) {
    data.look_undo_pending = false;
    curve_patch_undo_push(patch);
  }

  /* Live brush sync. Frozen per-patch fields stay on `item.params`; everything else is overlaid
   * from the live brush by #curve_patch_params_live_overlay, plus #CurvePatchLiveInputs for
   * strength/color/textures/falloff/symmetry which are not in params. Only re-stamp on an actual
   * change. Deliberately ABOVE the pass-through gate so a panel edit outside the viewport is
   * still caught. */
  const ToolSettings *tool_settings = CTX_data_tool_settings(C);
  if (tool_settings && tool_settings->sculpt) {
    const Sculpt &sd = *tool_settings->sculpt;
    if (const Brush *brush = BKE_paint_brush_for_read(&sd.paint)) {
      curve_patch_edit_material_source_bake_ensure(*C, *brush);
      const CurvePatchLiveInputs live_inputs = curve_patch_live_inputs_capture_sculpt(
          sd.paint, *brush, ob);
      /* The one watchdog that arbitrates rather than merely triggers -- see
       * `CurvePatchEditOpData::last_synced_swap_axis`. Recorded unconditionally: it tracks the
       * BRUSH's value, and the Y hotkey may well have already made the session agree with the new
       * one, in which case the parameter compare below finds nothing to do and must not leave this
       * reporting a change forever. */
      const bool swap_axis = brush->curve_patch.swap_axis != 0;
      const bool brush_swap_axis_changed = swap_axis != data.last_synced_swap_axis;
      data.last_synced_swap_axis = swap_axis;

      const int brush_size = BKE_brush_size_get(&sd.paint, brush);
      CurvePatchItem &active_item = patch.active_item();
      const bool radius_is_per_curve = patch.is_layer_effect();
      const bke::CurvePatchParams live = curve_patch_params_live_overlay(
          *brush, active_item.params, brush_size, brush_swap_axis_changed, radius_is_per_curve);

      /* The per-point texture browse writes its attribute from an RNA setter with no context (see
       * #CurvePatchDocument::pending_point_texture_restamp): that write is invisible to the
       * live-input digest, so the flag forces a re-stamp here and owns the undo push the hook
       * cannot make. */
      const bool pending_texture_restamp = patch.doc.pending_point_texture_restamp;
      if (live != active_item.params || live_inputs != patch.doc.last_synced ||
          pending_texture_restamp)
      {
        /* Brush-driven fields onto every patch; frozen fields stay per-item. */
        for (CurvePatchItem &item : patch.doc.patches) {
          item.params = curve_patch_params_live_overlay(
              *brush, item.params, brush_size, brush_swap_axis_changed, radius_is_per_curve);
        }
        const bool rebuild_tex_pool = live_inputs.needs_texture_pool_rebuild(
            patch.doc.last_synced);
        patch.doc.last_synced = live_inputs;
        /* The relief samples through the session's `ImagePool`. Rebuild only when the set of
         * sampled images or their mapping changed -- a cap-length or slot-weight edit re-stamps
         * but keeps the same images, so it must not free/reallocate the pool on every slider tick.
         * Only dropped here; the re-stamp below creates the pool through
         * `SculptSession::tex_pool_ensure()`. */
        if (rebuild_tex_pool) {
          ob.runtime->sculpt_session->tex_pool_invalidate();
        }
        curve_patch_edit_status_set(C, patch);
        curve_patch_restore_and_restamp(*C, patch);
        curve_patch_tag_viewports_redraw_after_edit(*C, patch);
        if (pending_texture_restamp) {
          /* One history step for the assignment, like every other completed edit. */
          patch.doc.pending_point_texture_restamp = false;
          curve_patch_undo_push(patch);
        }
      }
    }
  }

  /* A foreign operator changed the mesh's element count (see `CurvePatchApplyState::element_num`).
   * The patch cannot be committed or even restored, so end the modal as soon as the flag is seen.
   *
   * Deliberately ABOVE the pass-through gate below rather than after the event switch. The
   * live-sync block just above is one of the places that raises the flag, and it runs on events
   * whose cursor sits outside this patch's viewport -- exactly where the cursor is while the user
   * drags a brush slider in the N-panel, the interaction that block exists for. The gate returns
   * early for those events, so a check placed after the switch would never see them.
   *
   * This is not the only place the flag can be raised: the commit key bypasses the gate, and its
   * re-stamp runs inside `curve_patch_edit_finish()`, which reports back whether a commit actually
   * happened so that path can answer `OPERATOR_CANCELLED` on its own.
   *
   * `curve_patch_restore_only()` is a no-op for a target in this state, so the cancel path leaves
   * that mesh exactly as the foreign operator left it. The modal only ends when NO target is still
   * usable: one broken secondary is skipped by the restamp on its own guard and does not end the
   * whole edit. */
  if (!patch.has_valid_target()) {
    curve_patch_edit_finish(C, op, true);
    return OPERATOR_CANCELLED;
  }

  /* #WM_event_add_modal_handler_all_windows() (called from `curve_patch_edit_invoke()`)
   * registers this operator as a WINDOW-level modal handler (`win->runtime->modalhandlers`), not
   * an area/region one -- so it receives every mouse/keyboard event in the entire window, for
   * whichever area happens to be under the cursor, before that area's own handlers ever run.
   * Without this guard, a click on a Properties panel button, an Outliner entry, the N-panel, or
   * a header -- anywhere outside the 3D view this patch was started in -- was consumed by the
   * `LEFTMOUSE`/`RIGHTMOUSE` cases below (after missing the curve hit-test), so the click never
   * reached the editor it was actually meant for and all other UI interaction appeared frozen for
   * the whole session.
   *
   * The event belongs to this modal when the cursor sits over ANY 3D viewport WINDOW region in the
   * window (split views included), not only the one frozen at invoke time --
   * #ModalViewportTracker resolves that the same way the window manager itself routes events to
   * regions (#ED_area_find_region_xy_visual).
   *
   * Modal-keymap actions (Enter/Esc, undo, G/R/S, ...) are exempt so they work with the cursor
   * off the viewport. An active drag is exempt too, so dragging a point over the N-panel or past
   * the viewport edge does not orphan the drag or eat the `LEFTMOUSE` release that ends it. */
  const bool is_dragging = data.editor.is_dragging();
  /* Keyboard actions arrive as #EVT_MODAL_MAP once the modal keymap is assigned. Undo/confirm/
   * cancel must reach this operator even with the cursor over a panel: global undo would pop a
   * previously committed step out from under `orig_positions`, and Enter/Esc are the only way to
   * leave the session from outside the viewport. Other modal-map items are exempt too -- once WM
   * has converted the original key, passing the map event through would deliver nothing useful to
   * the panel underneath. Plain Z is not in the map, so it still reaches Sculpt Mode's shading
   * pie. */
  const bool is_modal_map = event->type == EVT_MODAL_MAP;
  /* The raw chord must clear the gate too: with an empty modal map it is not #EVT_MODAL_MAP,
   * and off-viewport it would pass through to global undo before the `EVT_ZKEY` case can
   * swallow it. */
  const bool is_raw_undo_chord = event->type == EVT_ZKEY && event->val == KM_PRESS &&
                                 (event->modifier & (KM_CTRL | KM_OSKEY)) != 0;

  /* Constructed before the pass-through decision (not after, as the two locals it replaces used
   * to be computed): a "not found" construction never touches `CTX_wm_area()`/`CTX_wm_region()`,
   * so returning #OPERATOR_PASS_THROUGH immediately below is exactly as safe as it was when the
   * lookup was a plain read-only query -- the tracker's destructor restores the frozen context on
   * that path too, as a no-op. */
  ed::ModalViewportTracker tracker(*C, *event, SPACE_VIEW3D, RGN_TYPE_WINDOW);
  const bool over_viewport = tracker.found();
  const bool should_pass_through = !is_dragging && !over_viewport && !is_modal_map &&
                                   !is_raw_undo_chord;
  if (should_pass_through) {
    return OPERATOR_PASS_THROUGH;
  }

  /* Window-level modals freeze `CTX_wm_area()`/`CTX_wm_region()` at invoke time; the tracker above
   * already repointed them at the viewport actually under the cursor. Refresh the session's owned
   * `ViewContext` so hit-tests, screen projection and sculpt flushes all target the right region.
   * Drag over an N-panel, and modal-map keys with the cursor off the viewport (G/R/S, Alt+S),
   * fall back to the last synced region -- otherwise transform starts against the invoke-frozen
   * viewport after the user has been working in a split view. */
  if (!tracker.found() && (is_dragging || is_modal_map) && patch.view_context.region) {
    tracker.use_fallback_region(patch.view_context.region);
  }
  if (tracker.found()) {
    curve_patch_sync_view_context(C, tracker.area(), tracker.region(), patch);
  }
  const int event_mval[2] = {tracker.mval().x, tracker.mval().y};

  /* Built here, per event, rather than stored on the operator: the object and the session are
   * re-resolved from the context above every time, and the snap context -- the one piece of drag
   * state the adapter needs to keep -- lives on the operator data and is borrowed. */
  SculptCurvePatchHost host(ob, patch, op->reports);
  SculptScreenAdapter adapter(ob, patch, data.snap_ctx, data.add_target_refused);

  /* A running G/R/S owns the modal until it confirms or aborts, so every event goes straight to
   * the core -- ahead of the dispatch below, where Esc would end the whole patch and X would
   * delete a point.
   *
   * The modal keymap is undone on the way in rather than translated item by item: this map binds
   * Esc/Enter (confirm and cancel, which the transform wants for itself) and Y (Swap Texture Axis,
   * which during a transform is the Y axis), so the core would otherwise never see them as keys at
   * all. #wm_event_modalkeymap_begin leaves the physical key that matched in
   * `prev_type`/`prev_val` precisely so a handler can recover it. */
  if (data.editor.is_xform_active()) {
    wmEvent event_local = *event;
    event_local.mval[0] = event_mval[0];
    event_local.mval[1] = event_mval[1];
    if (event_local.type == EVT_MODAL_MAP) {
      event_local.type = event_local.prev_type;
      event_local.val = event_local.prev_val;
    }
    data.editor.handle_event(*C, event_local, host, adapter);
    /* Always consumed: a transform is modal, exactly as the `OPTYPE_BLOCKING` hand-off was. The
     * core reports nothing but `Running` while one is in flight. */
    return OPERATOR_RUNNING_MODAL;
  }

  if (event->type == EVT_MODAL_MAP) {
    switch (event->val) {
      case CURVE_PATCH_MODAL_CONFIRM:
        /* An effect of the Stack Layers commits into its container, like a switch of the active
         * row does: switching rows is refused while the session runs, so Enter is how it ends. */
        return curve_patch_edit_finish(C, op, false) ? OPERATOR_FINISHED : OPERATOR_CANCELLED;
      case CURVE_PATCH_MODAL_CANCEL:
        /* Esc during a point, handle, radius, strength, angle or segment drag abandons that drag
         * only, in every mode. The explicit reset and snap-context free are needed HERE because
         * this path bypasses the drag-end check below, which frees the snap context when a drag
         * ends inside the core; an Alt+S radius drag is the case that actually carries the flag.
         * (The 2D canvas host has neither a snap context nor a key-started radius drag, and its
         * raw Esc hits #CurvePatchCurveEditor::handle_event directly.) */
        if (data.editor.drag_cancel(*C, host)) {
          data.radius_drag_from_key = false;
          curve_patch_edit_snap_ctx_free(data);
          return OPERATOR_RUNNING_MODAL;
        }
        /* A layer effect has no Cancel (see #curve_patch_edit_session_finish): Esc ends the
         * session and keeps the curves, which the container already holds. */
        curve_patch_edit_finish(C, op, true);
        return OPERATOR_CANCELLED;
      case CURVE_PATCH_MODAL_UNDO:
        if (!curve_patch_undo_step_back(*C, ob, patch)) {
          curve_patch_edit_finish(C, op, true);
          return OPERATOR_CANCELLED;
        }
        break;
      case CURVE_PATCH_MODAL_REDO:
        curve_patch_undo_step_forward(*C, ob, patch);
        break;
      case CURVE_PATCH_MODAL_TOGGLE_CYCLIC:
        curve_patch_toggle_cyclic(*C, ob, patch);
        break;
      case CURVE_PATCH_MODAL_SWAP_AXIS: {
        bke::CurvePatchParams &params = patch.active_item().params;
        params.swap_axis = !params.swap_axis;
        curve_patch_undo_push(patch);
        curve_patch_edit_status_set(C, patch);
        curve_patch_restore_and_restamp(*C, patch);
        curve_patch_tag_viewports_redraw_after_edit(*C, patch);
        break;
      }
      case CURVE_PATCH_MODAL_NEXT_CURVE: {
        if (patch.doc.patches.size() < 2) {
          break;
        }
        const int next = (patch.doc.active_patch + 1) % int(patch.doc.patches.size());
        curve_patch_document_active_patch_set(patch.doc, next);
        /* A Stack Layers row keeps its container's active item in step, so the passive overlay and
         * the Active Tool list follow the Tab presses. */
        curve_patch_layer_active_item_sync(patch);
        curve_patch_edit_status_set(C, patch);
        curve_patch_restore_and_restamp(*C, patch);
        curve_patch_tag_viewports_redraw_after_edit(*C, patch);
        break;
      }
      /* Handled by the shared editing core rather than by `transform.translate` and friends. Those
       * carry `OPTYPE_UNDO` and finish on a later event, so every G/R/S press used to add a global
       * undo step and the finished patch could no longer be undone in one go -- see
       * #CurvePatchXform. Guard miss consumes the event: this is already #EVT_MODAL_MAP, so
       * PASS_THROUGH would not re-deliver G/R/S to the View3D keymap the way a raw key used to. */
      case CURVE_PATCH_MODAL_TRANSLATE:
      case CURVE_PATCH_MODAL_ROTATE:
      case CURVE_PATCH_MODAL_SCALE: {
        const CurvePatchXform mode = (event->val == CURVE_PATCH_MODAL_TRANSLATE) ?
                                         CurvePatchXform::Translate :
                                     (event->val == CURVE_PATCH_MODAL_ROTATE) ?
                                         CurvePatchXform::Rotate :
                                         CurvePatchXform::Scale;
        if (!is_dragging && curve_patch_active_point_is_valid(patch)) {
          /* The core reads `wmEvent::mval`, which this window-level modal leaves relative to the
           * region frozen at invoke -- the same correction the mouse branch below makes. */
          wmEvent event_local = *event;
          event_local.mval[0] = event_mval[0];
          event_local.mval[1] = event_mval[1];
          data.editor.xform_begin(*C, mode, event_local, host, adapter);
        }
        break;
      }
      case CURVE_PATCH_MODAL_RADIUS:
        if (!is_dragging && curve_patch_active_point_is_valid(patch)) {
          data.radius_drag_from_key = data.editor.radius_drag_begin(*C, host, adapter);
        }
        break;
      case CURVE_PATCH_MODAL_DELETE:
        if (curve_patch_delete_active_point(*C, ob, patch, op->reports)) {
          data.editor.drag_end();
          curve_patch_edit_snap_ctx_free(data);
        }
        break;
      default:
        break;
    }
    return OPERATOR_RUNNING_MODAL;
  }

  /* Below this point the modal only ever ends via an explicit Enter (commit) or Esc (cancel) -- no
   * click and no mouse-leaving-the-viewport implicitly ends it. Events that don't match anything
   * below are simply consumed like any other event while the patch is live; the user must press
   * Enter/Esc first. A tool or brush switch is the one exception, and it is handled by the poll at
   * the top of this function rather than here: it arrives as a click on the toolbar, which the
   * pass-through gate above hands to the toolbar before any case here could see it. */

  switch (event->type) {
    /* Mouse editing is the shared editing core's job: the press hit-test across every patch, the
     * four drags, Ctrl+RMB insert-or-append and the right-click menu are the same wherever a patch
     * is stamped. What stays here is everything the core has no opinion on -- the modal keymap,
     * the Transform hand-off, surface snapping (which reaches the core through
     * #SculptScreenAdapter) and X delete, whose 3D hit-test mixes radius, point and wire hits. */
    case LEFTMOUSE:
    case MOUSEMOVE:
    case RIGHTMOUSE: {
      if (event->type == LEFTMOUSE && event->val == KM_PRESS) {
        /* Every press starts a fresh gesture: a refused target may be retried next time. */
        data.add_target_refused.clear();
      }
      if (event->type == LEFTMOUSE && event->val == KM_PRESS && data.radius_drag_from_key) {
        /* A radius drag started by Alt+S (`CURVE_PATCH_MODAL_RADIUS`) has no mouse button held
         * down the way a click-started drag does, so there is no RELEASE to end it on -- the next
         * click confirms it instead, mirroring how G/R/S transform modals confirm on click. */
        data.radius_drag_from_key = false;
        data.editor.drag_end();
        curve_patch_edit_snap_ctx_free(data);
        host.after_curve_change(*C);
        break;
      }

      /* The core reads `wmEvent::mval`, which a window-level modal leaves relative to the region
       * frozen at invoke. `tracker.mval()` is the same position relative to the viewport actually
       * under the cursor, which is what every hit test here has always used. */
      wmEvent event_local = *event;
      event_local.mval[0] = event_mval[0];
      event_local.mval[1] = event_mval[1];

      const bool was_dragging = data.editor.is_dragging();
      const CurvePatchCurveEditor::Status status = data.editor.handle_event(
          *C, event_local, host, adapter);
      if (was_dragging && !data.editor.is_dragging()) {
        /* The drag ended inside the core, which knows nothing about snapping: drop the
         * drag-scoped snap context and its viewport marker. */
        curve_patch_edit_snap_ctx_free(data);
      }

      switch (status) {
        case CurvePatchCurveEditor::Status::Finished:
          curve_patch_edit_teardown(C, op);
          return OPERATOR_FINISHED;
        case CurvePatchCurveEditor::Status::Cancelled:
          curve_patch_edit_teardown(C, op);
          return OPERATOR_CANCELLED;
        case CurvePatchCurveEditor::Status::PassThrough:
          return OPERATOR_PASS_THROUGH;
        case CurvePatchCurveEditor::Status::Running:
        case CurvePatchCurveEditor::Status::Unhandled:
          break;
      }
      break;
    }
    case EVT_LEFTCTRLKEY:
    case EVT_RIGHTCTRLKEY:
      curve_patch_tag_overlay_redraw_all(C);
      break;
    case EVT_XKEY:
      if (event->val == KM_PRESS) {
        Depsgraph *depsgraph = CTX_data_depsgraph_pointer(C);
        ViewContext vc = ED_view3d_viewcontext_init(C, depsgraph);
        const float loc_fl[2] = {float(event_mval[0]), float(event_mval[1])};

        /* Unlike the hit tests above, this stops at the first patch with any hit (radius, point,
         * or wire) rather than the globally closest one --
         * `patch_find_point_index_at_pos_for_delete` mixes those three hit kinds internally and
         * does not report a comparable distance. Given the small selection threshold this rarely
         * matters in practice for a delete action. */
        int best_patch = -1;
        int hit_point = -1;
        const bool solo = curve_patch_layer_solo(patch);
        for (const int i : patch.doc.patches.index_range()) {
          if (solo && i != patch.doc.active_patch) {
            continue;
          }
          bke::CurvesGeometry &geom = patch.doc.patches[i].control_curve;
          hit_point = patch_find_point_index_at_pos_for_delete(geom, &vc, loc_fl);
          if (hit_point >= 0) {
            best_patch = i;
            break;
          }
        }

        if (best_patch < 0) {
          /* Away from the control curve, X belongs to Sculpt/Texture Paint's primary/secondary
           * color swap (`PAINT_OT_brush_colors_flip`). During an active stencil RMB-drag it also
           * reaches `BRUSH_OT_stencil_control` for axis constraints. */
          return OPERATOR_PASS_THROUGH;
        }

        patch.doc.active_patch = best_patch;
        curve_patch_layer_active_item_sync(patch);
        patch.doc.active_point = hit_point;
        if (curve_patch_delete_active_point(*C, ob, patch, op->reports)) {
          /* The removed point may have been the one under an in-flight drag; drop the drag state
           * so the next MOUSEMOVE does not index into geometry that no longer has it. */
          data.editor.drag_end();
          curve_patch_edit_snap_ctx_free(data);
        }
      }
      break;
    case EVT_ZKEY:
      /* Undo/redo live on the modal map. A raw Z with Ctrl/Cmd means the map did not convert
       * the event: unbound, or a key-config (Industry Compatible) that never listed this map
       * and so #WM_keymap_active falls back to the empty defaultconf map. Passing through
       * would reach global undo and pop a committed step out from under `orig_positions` --
       * already burned once when this modal let Ctrl+Z leak. Swallow the chord so the
       * invariant holds in C regardless of whether the map has items. Plain Z still reaches
       * Sculpt Mode's shading pie. Shift is included so Ctrl+Shift+Z cannot global-redo either. */
      if (event->val == KM_PRESS && (event->modifier & (KM_CTRL | KM_OSKEY))) {
        return OPERATOR_RUNNING_MODAL;
      }
      return OPERATOR_PASS_THROUGH;
    case EVT_RETKEY:
    case EVT_PADENTER:
    case EVT_ESCKEY:
    case EVT_CKEY:
    case EVT_YKEY:
    case EVT_GKEY:
    case EVT_RKEY:
    case EVT_SKEY:
    case EVT_DELKEY:
      /* Bound through #curve_patch_edit_modal_keymap; WM converts a match to #EVT_MODAL_MAP
       * before this function runs. Reaching here means the map did not claim the event (unbound,
       * or a modifier combination the map does not own -- plain Z is handled above, Ctrl+S,
       * Ctrl+C, Ctrl+Y). C/Y/G/R/S on the map are clean keys only; modified chords pass through
       * so they can reach the rest of the keymap. */
      return OPERATOR_PASS_THROUGH;
    default:
      /* Anything we don't explicitly recognise here -- middle-mouse orbit, wheel/trackpad zoom,
       * NDOF motion, numpad view keys, etc. -- is not something Curve Patch editing cares about,
       * so let it fall through to the ordinary View3D navigation keymap underneath instead of
       * blocking it.
       *
       * Deliberately a BARE `OPERATOR_PASS_THROUGH`, NOT combined with `OPERATOR_RUNNING_MODAL`:
       * for an operator whose modal() is already running (as opposed to a fresh keymap-triggered
       * invoke), `wm_handler_operator_call()` (wm_event_system.cc) translates the combination
       * `OPERATOR_RUNNING_MODAL | OPERATOR_PASS_THROUGH` to `WM_HANDLER_BREAK | WM_HANDLER_MODAL`
       * -- the BREAK bit still stops `wm_event_do_handlers()` from ever reaching area/region
       * handling for this event (verified: navigation stayed blocked with that combination). A
       * BARE `OPERATOR_PASS_THROUGH` translates to plain `WM_HANDLER_CONTINUE` (no BREAK) instead,
       * which does let area/region handling proceed, while the handler stays registered/alive
       * regardless (removal is gated on `OPERATOR_CANCELLED | OPERATOR_FINISHED`, neither of which
       * this sets). This exactly matches the reference idiom for "long-lived modal that must not
       * block view navigation" -- see `editmesh_knife.cc`'s `WHEELUPMOUSE`/`WHEELDOWNMOUSE`/
       * `MOUSEPAN`/`MOUSEZOOM`/`MOUSEROTATE`/`NDOF_MOTION` cases, which return bare
       * `OPERATOR_PASS_THROUGH` for exactly this reason (knife tool famously still lets you orbit
       * mid-cut). LEFTMOUSE, RIGHTMOUSE and MOUSEMOVE are still fully consumed even on a miss
       * (see the case bodies, all ending in a plain `break;`), so a stray click still cannot leak
       * through to start a brush stroke on the mesh. Keyboard actions go through the modal keymap;
       * an unbound leftover (plain Z, Ctrl+S) falls through here. */
      return OPERATOR_PASS_THROUGH;
  }

  return OPERATOR_RUNNING_MODAL;
}

/**
 * End the session itself -- the half of #curve_patch_edit_finish that owns no operator state.
 *
 * Split out because the shared editor reaches commit and cancel through #CurvePatchEditorHost
 * while its own object lives in `op->customdata`: a session end that also freed the operator state
 * would destroy the editor from inside one of its own calls. The operator tears its state down
 * afterwards, once #CurvePatchCurveEditor::handle_event has returned.
 */
static bool curve_patch_edit_session_finish(bContext *C, const bool is_cancel, Object *target)
{
  ED_workspace_status_text(C, nullptr);
  /* A drag still in flight releases the source re-stamp gate when the operator drops its editor
   * (#CurvePatchCurveEditor::~CurvePatchCurveEditor), a few lines after this returns. */

  Object &ob = *(target ? target : CTX_data_active_object(C));
  SculptSession &ss = *ob.runtime->sculpt_session;
  CurvePatchSession *patch = ss.curve_patch_session;

  /* The row must be captured before the session is freed below; the pixels written by the final
   * re-stamp are captured after the commit re-stamp has run, just before that free, and the crop
   * itself runs after the free because the image effect's destructor closes the session's undo
   * step and has to see the cropped storage. */
  Material *layer_material = patch != nullptr ? patch->layer_material : nullptr;
  bUUID layer_row_marker = patch != nullptr ? patch->layer_row_marker : bUUID{};
  /* The entry layout a cancel restores, and the trailing written patch rectangles a commit
   * stores: both are read from the session before it is freed below. */
  PaintLayerContentRegions layer_entry_regions = {};
  bool layer_entry_regions_known = false;
  if (patch != nullptr && patch->layer_entry_regions_known) {
    layer_entry_regions = patch->layer_entry_regions;
    layer_entry_regions_known = true;
  }
  Vector<rcti> patch_px;

  bool committed = false;
  if (patch) {
    /* An effect of the Stack Layers has no Cancel: its curves are chosen and edited in place, and
     * the container already holds the structural changes (Add, Delete, Duplicate), so discarding
     * only the maps would leave the two disagreeing. Esc therefore applies. */
    const bool cancel_patch = curve_patch_session_cancel_applies(*patch, is_cancel);
    if (cancel_patch) {
      /* No undo bookkeeping HERE: the modal never opened a transaction (the one the anchor stroke
       * opened is discarded the moment the editor starts, see `SculptPaintStroke::done()` in
       * `mesh/sculpt.cc`) and never pushed a node. The restore is what puts the mesh back.
       *
       * A cancelled patch still leaves the undo history exactly as it found it, but for the relief
       * and vertex-color targets only that is because nothing was ever opened. A target whose data
       * has its own undo system does open one -- the image canvas holds an `ImageUndoStep` for the
       * whole session, because that is the only way its per-tile "before" data can be captured as
       * it is painted -- and it is that effect's own destructor, reached through
       * `MEM_delete(patch)` below, that discards the step instead of committing it once this
       * restore has put the pixels back. See #ImageColorEffect's destructor. */
      curve_patch_restore_only(*patch);
      /* Same full redraw handshake as commit: restore only updates mesh data in memory; without
       * tagging every viewport the relief in other areas/windows stays stale until the cursor
       * happens to move there. */
      curve_patch_tag_viewports_redraw_after_edit(*C, *patch);
    }
    else {
      /* Re-stamp once at final quality BEFORE the undo step is built, so the mesh (and with it the
       * undo history) keeps the smoothed profile rather than the harder interactive preview. The
       * order also decides which nodes the step covers, since this pass is the last one to widen
       * `CurvePatchApplyState::all_touched_nodes`. See
       * `docs/superpowers/specs/2026-07-18-curve-patch-final-quality-design.md`. */
      curve_patch_set_final_quality(patch->doc, true);
      curve_patch_restore_and_restamp(*C, *patch);
      curve_patch_set_final_quality(patch->doc, false);

      /* That re-stamp is the last chance to notice that a foreign operator changed the mesh's
       * element count (see `CurvePatchApplyState::element_num`), and the commit key reaches this
       * function without passing the modal's own check for it. A patch in that state writes
       * nothing: the commit below and the restore above are both no-ops, so report it as
       * canceled rather than finished. */
      if (patch->has_valid_target()) {
        /* Builds and closes the patch's single position undo step, then optionally writes the face
         * set as a second one -- see `curve_patch_finish_commit()`. */
        curve_patch_finish_commit(*C, *patch);
        /* A session entered from a Stack Layers row writes its document back into the row's
         * PaintVector and invalidates the row bake, in one memfile step of its own. */
        curve_patch_layer_commit_document(*C, *patch);

        /* The re-stamp ends in `flush_update_step()`, which only arms the fast paint-redraw path;
         * that is torn down the instant this operator finishes. Issue the full finished-stroke
         * redraw so the committed positions actually reach the screen -- same reasoning as the
         * initial preview stamp in `curve_patch_begin_editing()`. `curve_patch_finish_commit()`
         * above also issues the effect-specific flush for non-position targets, per target. */
        for (const CurvePatchObjectTarget &target : patch->targets) {
          if (target.ob != nullptr) {
            flush_update_done(C, *target.ob, UpdateType::Position);
          }
        }
        committed = true;
      }
      else {
        /* The curves do not depend on the mesh, so an effect of the Stack Layers keeps them. */
        curve_patch_layer_commit_document(*C, *patch);
      }
    }
    /* Read after the final-quality re-stamp above: that restamp reset the accumulator, so these
     * are exactly the patch rectangles the committed pixels occupy. */
    patch_px = curve_patch_layer_session_patch_rects(*patch);
    curve_patch_session_free(ob);

    /* The undo step is closed by the effect destructor reached through the free above. Storing
     * the row layout before that would leave the resized maps outside the step; here the step
     * already covers the painted full-size map and this shrinks it to the pixels that restamp
     * wrote. A cancel instead re-applies the exact entry layout -- for an ATLAS row that is the
     * entry atlas, which one union rectangle could not describe. A session that ended without a
     * commit or a cancel (the invalid-target branch) leaves the maps full and the layout FULL. */
    Main *const bmain = C != nullptr ? CTX_data_main(C) : nullptr;
    if (committed && layer_material != nullptr) {
      curve_patch_layer_content_crop_after_session_patches(
          layer_material, layer_row_marker, patch_px, nullptr, C, bmain);
    }
    else if (cancel_patch && layer_material != nullptr && layer_entry_regions_known) {
      curve_patch_layer_content_crop_after_session_patches(
          layer_material, layer_row_marker, {}, &layer_entry_regions, C, bmain);
    }
  }
  return committed;
}

/** Drop everything the modal operator owns. Safe to call twice. */
static void curve_patch_edit_teardown(bContext *C, wmOperator *op)
{
  CurvePatchEditOpData *op_data = static_cast<CurvePatchEditOpData *>(op->customdata);
  if (op_data) {
    if (op_data->sync_timer) {
      WM_event_timer_remove(CTX_wm_manager(C), CTX_wm_window(C), op_data->sync_timer);
    }
    curve_patch_edit_snap_ctx_free(*op_data);
  }
  MEM_delete(op_data);
  op->customdata = nullptr;
  WM_event_remove_modal_handler_other_windows(C, op);
}

static bool curve_patch_edit_finish(bContext *C, wmOperator *op, const bool is_cancel)
{
  const bool committed = curve_patch_edit_session_finish(C, is_cancel);
  curve_patch_edit_teardown(C, op);
  return committed;
}

static void curve_patch_edit_cancel(bContext *C, wmOperator *op)
{
  curve_patch_edit_finish(C, op, true);
}

void SCULPT_OT_curve_patch_edit(wmOperatorType *ot)
{
  ot->name = "Curve Patch Edit";
  ot->idname = "SCULPT_OT_curve_patch_edit";
  ot->description = "Edit the live control curve of a Curve Patch stroke";

  ot->invoke = curve_patch_edit_invoke;
  ot->modal = curve_patch_edit_modal;
  ot->cancel = curve_patch_edit_cancel;
  ot->poll = curve_patch_edit_poll;

  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;
}

/* -------------------------------------------------------------------- */
/** \name Interrupted-Session Confirmation
 *
 * What an interrupted live session does with its patch. Three callers, each of which hands the
 * still-standing session over rather than deciding for the user:
 * - #curve_patch_defer_workspace_change, before a workspace change swaps the screen;
 * - `sculpt_mode_toggle_exec()` (`mesh/sculpt_ops.cc`), before leaving Sculpt Mode;
 * - the supersede branch of #curve_patch_edit_modal, when a tool or brush takes over.
 *
 * The first two REFUSE the change they intercepted and let Apply/Discard re-issue it once the
 * patch is resolved (`workspace_session_uid` / `resume_mode_toggle`); Continue drops it and keeps
 * editing. That ordering is not cosmetic: a restore is silently skipped once the target has moved
 * underneath the session (see `curve_patch_restore_only()`), so the answer has to arrive while the
 * context the patch was built against is still intact.
 *
 * A real `wmOperatorType` rather than a popup raised inline, because the answer arrives long after
 * the modal that asked has ended. Its `invoke` opens a custom three-button popup (Apply / Discard /
 * Continue Editing); each button runs one answer through this operator's `exec`, and closing the
 * popup any other way (Esc, clicking away) is Continue -- the only non-destructive default.
 * \{ */

/**
 * True between #curve_patch_defer_workspace_change refusing a workspace change and the dialog
 * answering it.
 *
 * #WM_window_set_active_workspace calls #ED_workspace_change once per window (the active one, then
 * every child window), and the session is still live for all of them -- so without this the same
 * patch would raise one dialog per window. Only the first refusal takes the decision; the rest
 * fall through and are re-issued by the answer, which switches every window as usual.
 *
 * Cleared by whichever answer runs, and one of them always does: the popup's cancel callback fires
 * even when the block is destroyed without a choice. A flag left stuck would only restore the old,
 * silent behavior -- it holds no state to dangle.
 */
static bool g_curve_patch_confirm_pending = false;

/* Defined below; the shared dialog calls it back with the answer. */
static void curve_patch_confirm_answer(bContext &C, int action, wmOperator &prompt_op);

static wmOperatorStatus curve_patch_edit_confirm_invoke(bContext *C,
                                                        wmOperator *op,
                                                        const wmEvent * /*event*/)
{
  /* A custom popup rather than #WM_operator_confirm_ex: that one offers exactly two buttons
   * (confirm + cancel), and "Continue Editing" is a third answer -- keep the session, revert the
   * switch that interrupted it, and resume the modal. */
  return paint_session_confirm_popup_open(
      C,
      *op,
      N_("Apply Curve Patch?"),
      N_("The Curve Patch edit session is ending. Apply writes the patch into the mesh or "
         "texture, Discard drops it, Continue Editing returns to the curve."),
      curve_patch_confirm_answer);
}

/** The deferred work Apply and Discard owe their caller, in the order the deferred paths would have
 * run it: the mode change first, then the workspace change (which performs a mode change of its
 * own). At most one of the two is ever armed. Continue deliberately skips both -- it means "stay".
 */
static void curve_patch_confirm_resume_deferred(bContext *C,
                                                const bool resume_mode_toggle,
                                                const int workspace_session_uid)
{
  g_curve_patch_confirm_pending = false;
  paint_session_confirm_resume_mode_toggle(C, resume_mode_toggle);
  paint_session_confirm_resume_workspace_change(C, workspace_session_uid);
}

/* The object an answer acts on. 0 means the active object; the active-object-changed route passes
 * the real owner so the patch is committed / restored there. Null once it has been deleted. */
static Object *curve_patch_confirm_target(bContext *C, const int object_session_uid)
{
  if (object_session_uid == 0) {
    return CTX_data_active_object(C);
  }
  return id_cast<Object *>(
      BKE_libblock_find_session_uid(CTX_data_main(C), ID_OB, uint32_t(object_session_uid)));
}

/* -------------------------------------------------------------------- */
/** \name Interrupted-session dialog (Apply / Discard / Continue Editing)
 * \{ */

/** Continue Editing: keep the session, revert the switch that interrupted it, resume the modal. */
static void curve_patch_confirm_continue(bContext *C, wmOperator *op)
{
  Main *bmain = CTX_data_main(C);
  ToolSettings *ts = CTX_data_tool_settings(C);
  Paint *paint = (ts && ts->sculpt) ? &ts->sculpt->paint : nullptr;
  const uint32_t brush_uid = uint32_t(RNA_int_get(op->ptr, "brush_session_uid"));

  /* Deliberately do NOT re-issue a deferred workspace/mode change: Continue means "stay". */
  g_curve_patch_confirm_pending = false;

  /* The modal is torn down only by the hand-off route (supersede / active-object change); the
   * deferred callers keep it running and must not get a second instance. */
  if (!RNA_boolean_get(op->ptr, "reopen_editor")) {
    return;
  }

  Object *target = curve_patch_confirm_target(C, RNA_int_get(op->ptr, "object_session_uid"));
  /* The session may have ended while the popup was up (e.g. the popup is being torn down with
   * its window); there is nothing to resume then, and the user's switch must stand. */
  if (target == nullptr || target->runtime->sculpt_session == nullptr ||
      target->runtime->sculpt_session->curve_patch_session == nullptr)
  {
    return;
  }
  if (CTX_data_active_object(C) != target) {
    ViewLayer *view_layer = CTX_data_view_layer(C);
    BKE_view_layer_synced_ensure(*bmain, CTX_data_scene(C), view_layer);
    if (Base *base = BKE_view_layer_base_find(view_layer, target)) {
      object::base_activate(C, base);
    }
  }

  /* Reactivate the tool first: activating a tool may pick that tool's brush, which would
   * otherwise overwrite the brush restored below. */
  char tool_idname[256];
  RNA_string_get(op->ptr, "tool_idname_at_invoke", tool_idname);
  if (tool_idname[0] != '\0') {
    WM_toolsystem_ref_set_by_id(C, tool_idname);
  }

  /* Put the brush and its Stroke Method back: the supersede branch already applied the switch
   * (that is what ended the modal), and without reverting it the resumed modal would be superseded
   * again on its next tick. Unlike the temporary swap in Apply this is permanent, so it goes
   * through #BKE_paint_brush_set to keep `Paint::brush_asset_reference` in sync. */
  if (paint != nullptr && brush_uid != 0) {
    Brush *brush_at_invoke = id_cast<Brush *>(
        BKE_libblock_find_session_uid(bmain, ID_BR, brush_uid));
    if (brush_at_invoke != nullptr) {
      BKE_paint_brush_set(paint, brush_at_invoke);
      const int stroke_method = RNA_int_get(op->ptr, "stroke_method_at_invoke");
      if (stroke_method >= 0 && brush_at_invoke->stroke_method != stroke_method) {
        brush_at_invoke->stroke_method = eBrushStrokeType(stroke_method);
        BKE_brush_tag_unsaved_changes(brush_at_invoke);
      }
      WM_event_add_notifier(C, NC_BRUSH | NA_EDITED, brush_at_invoke);
    }
  }

  /* Re-open the modal editor on the still-live session. */
  PointerRNA props = WM_operator_properties_create("SCULPT_OT_curve_patch_edit");
  WM_operator_name_call(
      C, "SCULPT_OT_curve_patch_edit", wm::OpCallContext::InvokeDefault, &props, nullptr);
  WM_operator_properties_free(&props);
}

static wmOperatorStatus curve_patch_edit_confirm_exec(bContext *C, wmOperator *op)
{
  const int action = RNA_enum_get(op->ptr, "action");
  if (action == PAINT_SESSION_CONFIRM_CONTINUE) {
    curve_patch_confirm_continue(C, op);
    /* Nothing was decided, so there is nothing for #OPTYPE_UNDO to record. */
    return OPERATOR_CANCELLED;
  }

  Object *target = curve_patch_confirm_target(C, RNA_int_get(op->ptr, "object_session_uid"));
  const bool live = target && target->runtime->sculpt_session &&
                    target->runtime->sculpt_session->curve_patch_session;
  if (!live) {
    /* Nothing left to decide, but a deferred mode or workspace change must not be dropped with
     * it. */
    curve_patch_confirm_resume_deferred(C,
                                        RNA_boolean_get(op->ptr, "resume_mode_toggle"),
                                        RNA_int_get(op->ptr, "workspace_session_uid"));
    return OPERATOR_CANCELLED;
  }

  if (action == PAINT_SESSION_CONFIRM_DISCARD) {
    /* Restore the mesh; the image effect's destructor discards its `ImageUndoStep`, so a declined
     * patch leaves the canvas untouched. No brush restore is needed: this path re-stamps nothing.
     */
    curve_patch_edit_session_finish(C, /*is_cancel=*/true, target);
  }
  else {
    /* Apply. Restore the brush the patch was built from for the duration of the commit -- the
     * final re-stamp reads the ACTIVE brush. A direct assignment rather than #BKE_paint_brush_set:
     * this is a temporary, exactly-symmetric restore that must not touch
     * `Paint::brush_asset_reference`, which still describes the brush the user switched to. */
    ToolSettings *ts = CTX_data_tool_settings(C);
    Paint *paint = (ts && ts->sculpt) ? &ts->sculpt->paint : nullptr;
    Brush *brush_at_invoke = nullptr;
    const uint32_t session_uid = uint32_t(RNA_int_get(op->ptr, "brush_session_uid"));
    if (paint != nullptr && session_uid != 0) {
      brush_at_invoke = id_cast<Brush *>(
          BKE_libblock_find_session_uid(CTX_data_main(C), ID_BR, session_uid));
    }
    const bool swap_brush = brush_at_invoke && BKE_paint_brush(paint) != brush_at_invoke;
    Brush *brush_incoming = swap_brush ? BKE_paint_brush(paint) : nullptr;
    if (swap_brush) {
      paint->brush = brush_at_invoke;
    }
    curve_patch_edit_session_finish(C, /*is_cancel=*/false, target);
    if (swap_brush) {
      paint->brush = brush_incoming;
    }
  }

  curve_patch_confirm_resume_deferred(C,
                                      RNA_boolean_get(op->ptr, "resume_mode_toggle"),
                                      RNA_int_get(op->ptr, "workspace_session_uid"));
  return OPERATOR_FINISHED;
}

static void curve_patch_edit_confirm_cancel(bContext *C, wmOperator *op)
{
  /* A stray cancel is a non-destructive "keep editing" rather than a silent discard. */
  curve_patch_confirm_continue(C, op);
}

/** Run one of the three answers. Going through the action operator (rather than acting inline)
 * keeps #OPTYPE_UNDO's transaction on a real operator, exactly as the two-button dialog did. */
static void curve_patch_confirm_answer(bContext &C, const int action, wmOperator &prompt_op)
{
  PointerRNA props = WM_operator_properties_create("SCULPT_OT_curve_patch_edit_confirm");
  RNA_enum_set(&props, "action", action);
  RNA_int_set(&props, "brush_session_uid", RNA_int_get(prompt_op.ptr, "brush_session_uid"));
  RNA_int_set(&props, "object_session_uid", RNA_int_get(prompt_op.ptr, "object_session_uid"));
  RNA_int_set(&props,
              "stroke_method_at_invoke",
              RNA_int_get(prompt_op.ptr, "stroke_method_at_invoke"));
  RNA_int_set(&props, "workspace_session_uid", RNA_int_get(prompt_op.ptr, "workspace_session_uid"));
  RNA_boolean_set(&props,
                  "resume_mode_toggle",
                  RNA_boolean_get(prompt_op.ptr, "resume_mode_toggle"));
  RNA_boolean_set(&props, "reopen_editor", RNA_boolean_get(prompt_op.ptr, "reopen_editor"));
  char tool_idname[256];
  RNA_string_get(prompt_op.ptr, "tool_idname_at_invoke", tool_idname);
  RNA_string_set(&props, "tool_idname_at_invoke", tool_idname);
  WM_operator_name_call(
      &C, "SCULPT_OT_curve_patch_edit_confirm", wm::OpCallContext::ExecDefault, &props, nullptr);
  WM_operator_properties_free(&props);
}

/** \} */

void SCULPT_OT_curve_patch_edit_confirm(wmOperatorType *ot)
{
  ot->name = "Confirm Curve Patch";
  ot->idname = "SCULPT_OT_curve_patch_edit_confirm";
  ot->description =
      "Apply, discard or continue editing a Curve Patch whose edit session was interrupted";

  ot->invoke = curve_patch_edit_confirm_invoke;
  ot->exec = curve_patch_edit_confirm_exec;
  ot->cancel = curve_patch_edit_confirm_cancel;
  /* The dialog outlives the modal that raised it, so the session can be gone by the time it is
   * answered: a mode exit discards it through #curve_patch_discard_on_session_end, object deletion
   * through #BKE_sculptsession_free. `exec` and `cancel` therefore re-resolve and re-check the
   * target's liveness themselves (via #curve_patch_confirm_target) rather than relying on this
   * poll -- which only gates that we are in Sculpt Mode at all. The operator is #OPTYPE_INTERNAL
   * (invoked programmatically, never from a menu), so a lenient poll is safe. */
  ot->poll = sculpt_mode_poll;

  /* #OPTYPE_UNDO for the same reason #SCULPT_OT_curve_patch_edit carries it: this operator now
   * owns the commit, and `curve_patch_finish_commit()` parks its position step for the calling
   * operator's own undo transaction rather than pushing one itself. */
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO | OPTYPE_INTERNAL;

  static const EnumPropertyItem action_items[] = {
      {PAINT_SESSION_CONFIRM_APPLY,
       "APPLY",
       0,
       "Apply",
       "Write the patch into the mesh or texture"},
      {PAINT_SESSION_CONFIRM_DISCARD, "DISCARD", 0, "Discard", "Drop the patch"},
      {PAINT_SESSION_CONFIRM_CONTINUE,
       "CONTINUE",
       0,
       "Continue",
       "Keep the session and return to editing the curve"},
      {0, nullptr, 0, nullptr, nullptr},
  };
  PropertyRNA *prop = RNA_def_enum(ot->srna,
                                   "action",
                                   action_items,
                                   PAINT_SESSION_CONFIRM_APPLY,
                                   "Action",
                                   "What to do with the patch");
  RNA_def_property_flag(prop, PropertyFlag(PROP_HIDDEN | PROP_SKIP_SAVE));

  prop = RNA_def_int(ot->srna,
                     "stroke_method_at_invoke",
                     -1,
                     INT_MIN,
                     INT_MAX,
                     "Stroke Method",
                     "Brush Stroke Method the patch was built with; -1 when unknown",
                     INT_MIN,
                     INT_MAX);
  RNA_def_property_flag(prop, PropertyFlag(PROP_HIDDEN | PROP_SKIP_SAVE));

  prop = RNA_def_boolean(ot->srna,
                         "reopen_editor",
                         false,
                         "Reopen Editor",
                         "Continue re-invokes the edit modal, which the interrupting route ended");
  RNA_def_property_flag(prop, PropertyFlag(PROP_HIDDEN | PROP_SKIP_SAVE));

  prop = RNA_def_string(ot->srna,
                        "tool_idname_at_invoke",
                        nullptr,
                        64,
                        "Tool",
                        "Tool that was active when the patch started");
  RNA_def_property_flag(prop, PropertyFlag(PROP_HIDDEN | PROP_SKIP_SAVE));

  prop = RNA_def_int(ot->srna,
                     "brush_session_uid",
                     0,
                     INT_MIN,
                     INT_MAX,
                     "Brush Session UID",
                     "Session UID of the brush the patch was built with",
                     INT_MIN,
                     INT_MAX);
  RNA_def_property_flag(prop, PropertyFlag(PROP_HIDDEN | PROP_SKIP_SAVE));

  prop = RNA_def_boolean(ot->srna,
                         "resume_mode_toggle",
                         false,
                         "Resume Mode Toggle",
                         "Leave sculpt mode once the patch has been applied or discarded");
  RNA_def_property_flag(prop, PropertyFlag(PROP_HIDDEN | PROP_SKIP_SAVE));

  prop = RNA_def_int(ot->srna,
                     "workspace_session_uid",
                     0,
                     INT_MIN,
                     INT_MAX,
                     "Workspace Session UID",
                     "Session UID of the workspace to activate once the patch has been applied or "
                     "discarded",
                     INT_MIN,
                     INT_MAX);
  RNA_def_property_flag(prop, PropertyFlag(PROP_HIDDEN | PROP_SKIP_SAVE));

  prop = RNA_def_int(ot->srna,
                     "object_session_uid",
                     0,
                     INT_MIN,
                     INT_MAX,
                     "Object Session UID",
                     "Session UID of the object that owns the patch; 0 means the active object",
                     INT_MIN,
                     INT_MAX);
  RNA_def_property_flag(prop, PropertyFlag(PROP_HIDDEN | PROP_SKIP_SAVE));
}

bool curve_patch_defer_workspace_change(bContext *C, WorkSpace *workspace_new)
{
  if (!C || !workspace_new || g_curve_patch_confirm_pending) {
    return false;
  }
  const Object *ob = CTX_data_active_object(C);
  if (!ob || !ob->runtime->sculpt_session || !ob->runtime->sculpt_session->curve_patch_session) {
    return false;
  }
  const CurvePatchSession *live = ob->runtime->sculpt_session->curve_patch_session;

  PointerRNA props = WM_operator_properties_create("SCULPT_OT_curve_patch_edit_confirm");
  RNA_int_set(&props, "workspace_session_uid", int(workspace_new->id.session_uid));
  /* The dialog resolves its target by session UID; left at 0 it would take the ACTIVE object,
   * which can be a secondary target while the modal runs -- pass the OWNER so the commit lands
   * where the document lives. */
  RNA_int_set(&props,
              "object_session_uid",
              live->owner != nullptr ? int(live->owner->id.session_uid) : 0);
  const wmOperatorStatus status = WM_operator_name_call(
      C, "SCULPT_OT_curve_patch_edit_confirm", wm::OpCallContext::InvokeDefault, &props, nullptr);
  WM_operator_properties_free(&props);

  /* Only refuse the change once the dialog is actually up to carry it out. If the popup could not
   * be built, going ahead with the silent old behavior is still better than swallowing the user's
   * workspace change entirely. */
  g_curve_patch_confirm_pending = (status & OPERATOR_RUNNING_MODAL) != 0;
  return g_curve_patch_confirm_pending;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Context-Menu Operators
 *
 * The Curve Patch actions that exist as real `wmOperatorType`s (see this file's header comment for
 * why everything else is a plain call inside the modal): a popup menu can invoke operators and
 * nothing else. The two point actions act on `CurvePatchDocument::active_point`, which the modal
 * sets from the right-click hit test just before opening the menu; the rest act on the whole
 * patch.
 *
 * None carries `OPTYPE_UNDO`: like the modal's own hotkeys they only mutate the live patch and its
 * session-local history (`CurvePatchDocument::undo_steps`), which is not Blender's undo stack.
 * The modal touches that stack at no point in its life -- the patch's single step is built when it
 * commits, in `curve_patch_finish_commit()`. An `OPTYPE_UNDO` here would push a step for an edit
 * that is not part of the mesh yet.
 * \{ */

static bool curve_patch_active_point_poll(bContext *C)
{
  if (!curve_patch_edit_poll(C)) {
    return false;
  }
  return curve_patch_active_point_is_valid(patch_cache_of(C));
}

static wmOperatorStatus curve_patch_handle_type_set_exec(bContext *C, wmOperator *op)
{
  CurvePatchSession &patch = patch_cache_of(C);
  Object &ob = curve_patch_edit_object(C, patch);
  curve_patch_set_active_handle_type(
      *C, ob, patch, ed::curves::SetHandleType(RNA_enum_get(op->ptr, "type")));
  return OPERATOR_FINISHED;
}

void SCULPT_OT_curve_patch_handle_type_set(wmOperatorType *ot)
{
  ot->name = "Set Curve Patch Handle Type";
  ot->description = "Set the handle type of the active Curve Patch control point";
  ot->idname = "SCULPT_OT_curve_patch_handle_type_set";

  ot->invoke = WM_menu_invoke;
  ot->exec = curve_patch_handle_type_set_exec;
  ot->poll = curve_patch_active_point_poll;

  ot->flag = OPTYPE_REGISTER | OPTYPE_INTERNAL;

  ot->prop = RNA_def_enum(ot->srna,
                          "type",
                          ed::curves::rna_enum_set_handle_type_items,
                          int(ed::curves::SetHandleType::Auto),
                          "Type",
                          nullptr);
}

static wmOperatorStatus curve_patch_delete_point_exec(bContext *C, wmOperator *op)
{
  CurvePatchSession &patch = patch_cache_of(C);
  Object &ob = curve_patch_edit_object(C, patch);
  if (!curve_patch_delete_active_point(*C, ob, patch, op->reports)) {
    return OPERATOR_CANCELLED;
  }
  return OPERATOR_FINISHED;
}

void SCULPT_OT_curve_patch_delete_point(wmOperatorType *ot)
{
  ot->name = "Delete Curve Patch Point";
  ot->description = "Delete the active Curve Patch control point";
  ot->idname = "SCULPT_OT_curve_patch_delete_point";

  ot->exec = curve_patch_delete_point_exec;
  ot->poll = curve_patch_active_point_poll;

  ot->flag = OPTYPE_REGISTER | OPTYPE_INTERNAL;
}

static wmOperatorStatus curve_patch_toggle_cyclic_exec(bContext *C, wmOperator * /*op*/)
{
  CurvePatchSession &patch = patch_cache_of(C);
  Object &ob = curve_patch_edit_object(C, patch);
  if (!curve_patch_toggle_cyclic(*C, ob, patch)) {
    return OPERATOR_CANCELLED;
  }
  return OPERATOR_FINISHED;
}

void SCULPT_OT_curve_patch_toggle_cyclic(wmOperatorType *ot)
{
  ot->name = "Toggle Curve Patch Cyclic";
  ot->description = "Close or re-open the Curve Patch control curve";
  ot->idname = "SCULPT_OT_curve_patch_toggle_cyclic";

  ot->exec = curve_patch_toggle_cyclic_exec;
  /* Unlike the two point operators this one acts on the whole curve, so it needs no active point.
   */
  ot->poll = curve_patch_edit_poll;

  ot->flag = OPTYPE_REGISTER | OPTYPE_INTERNAL;
}

static wmOperatorStatus curve_patch_switch_direction_exec(bContext *C, wmOperator * /*op*/)
{
  CurvePatchSession &patch = patch_cache_of(C);
  Object &ob = curve_patch_edit_object(C, patch);
  if (!curve_patch_switch_direction(*C, ob, patch)) {
    return OPERATOR_CANCELLED;
  }
  return OPERATOR_FINISHED;
}

void SCULPT_OT_curve_patch_switch_direction(wmOperatorType *ot)
{
  ot->name = "Switch Curve Patch Direction";
  ot->description = "Reverse the active Curve Patch control curve's direction";
  ot->idname = "SCULPT_OT_curve_patch_switch_direction";

  ot->exec = curve_patch_switch_direction_exec;
  /* Acts on the whole curve rather than a point, like #SCULPT_OT_curve_patch_toggle_cyclic. */
  ot->poll = curve_patch_edit_poll;

  ot->flag = OPTYPE_REGISTER | OPTYPE_INTERNAL;
}

static wmOperatorStatus curve_patch_stamp_reseed_exec(bContext *C, wmOperator * /*op*/)
{
  CurvePatchSession &patch = patch_cache_of(C);
  Object &ob = curve_patch_edit_object(C, patch);
  if (!curve_patch_reseed_stamps(*C, ob, patch)) {
    return OPERATOR_CANCELLED;
  }
  return OPERATOR_FINISHED;
}

void SCULPT_OT_curve_patch_stamp_reseed(wmOperatorType *ot)
{
  ot->name = "Reseed Curve Patch Stamps";
  ot->description = "Roll a new random layout for the Curve Patch stamps";
  ot->idname = "SCULPT_OT_curve_patch_stamp_reseed";

  ot->exec = curve_patch_stamp_reseed_exec;
  /* Acts on the whole patch rather than a point, like #SCULPT_OT_curve_patch_toggle_cyclic. The
   * Ribbon-mode refusal lives in the exec, not here: a poll that fails would grey the menu entry
   * out, and the entry is simply omitted in that mode instead. */
  ot->poll = curve_patch_edit_poll;

  ot->flag = OPTYPE_REGISTER | OPTYPE_INTERNAL;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Per-Point Texture Assignment
 *
 * The RNA `point_image` virtual property and the two context-menu operators behind the POINTS
 * layout's "Point Texture" menu. The property is consumed exclusively by the Images Browser
 * popover: the browse operator publishes which session/point is being browsed for (the PICK
 * registry below), the popover assigns through `RNA_property_pointer_set`, and the hook resolves
 * that into "find or create a slot holding this texture, then point the target point at it".
 *
 * The registry exists because the hook receives only the #Brush -- an RNA property getter has no
 * context, and neither the sculpt session nor the 2D singleton can be found from a brush alone.
 * It is validated on every use against the live sessions, so a popover outliving its patch
 * reads as "nothing assigned" rather than writing into freed data.
 * \{ */

/** The browse target published by #curve_patch_point_texture_browse_invoke. */
struct CurvePatchPointTexturePick {
  /** The brush the RNA property was read from. The registry only answers when this matches. */
  const Brush *brush = nullptr;
  /** 3D target: the session and the object (by session UID) that must still own it. */
  CurvePatchSession *session_3d = nullptr;
  uint32_t object_session_uid = 0;
  /** 2D target: the module-singleton session. */
  ImageCurvePatchSession *session_2d = nullptr;
  /** Point count of the picked curve, so a topology edit (insert/delete/reverse) that made the
   * stored #CurvePatchDocument::texture_pick_point stale reads as "nothing targeted" instead of
   * assigning to an index that now means a different point. */
  int points_num_at_pick = -1;
};

static CurvePatchPointTexturePick g_curve_patch_point_texture_pick;

/** Everything the assignment needs about the currently browsed point, or nothing. */
struct CurvePatchPointTextureTarget {
  CurvePatchDocument *doc = nullptr;
  bke::CurvesGeometry *curve = nullptr;
  int point = -1;
};

static std::optional<CurvePatchPointTextureTarget> curve_patch_point_texture_target_get(
    const Brush &brush)
{
  const CurvePatchPointTexturePick &pick = g_curve_patch_point_texture_pick;
  if (pick.brush != &brush) {
    return std::nullopt;
  }

  CurvePatchPointTextureTarget target;
  if (pick.session_3d != nullptr) {
    /* The session must still be published on the object it was captured from: a freed session
     * can have its address reused by a new allocation, and a pointer match alone would not
     * catch that. */
    const Object *ob = (pick.object_session_uid != 0) ?
                           id_cast<Object *>(BKE_libblock_find_session_uid(
                               G_MAIN, ID_OB, pick.object_session_uid)) :
                           nullptr;
    const SculptSession *ss = ob ? ob->runtime->sculpt_session : nullptr;
    if (ss == nullptr || ss->curve_patch_session != pick.session_3d) {
      return std::nullopt;
    }
    target.doc = &pick.session_3d->doc;
    if (!target.doc->has_active_item()) {
      return std::nullopt;
    }
    target.curve = &target.doc->active_item().control_curve;
  }
  else if (pick.session_2d != nullptr) {
    if (image_curve_patch_session_active_get() != pick.session_2d) {
      return std::nullopt;
    }
    target.doc = &pick.session_2d->doc;
    /* The 2D editor acts on the active patch's canonical UV curve, not the pixel-space copy on
     * the item. */
    target.curve = &pick.session_2d->curve();
  }
  else {
    return std::nullopt;
  }

  target.point = target.doc->texture_pick_point;
  if (target.curve == nullptr || !paintcurve_geometry_is_valid(*target.curve) ||
      target.point < 0 || target.point >= target.curve->points_num() ||
      target.curve->points_num() != pick.points_num_at_pick)
  {
    return std::nullopt;
  }
  return target;
}

static Image *curve_patch_point_texture_hooks_get(const Brush &brush)
{
  const std::optional<CurvePatchPointTextureTarget> target = curve_patch_point_texture_target_get(
      brush);
  if (!target) {
    return nullptr;
  }
  const int slot_index = paintcurve_geom_stamp_texture_get(*target->curve, target->point);
  if (slot_index < 0) {
    return nullptr;
  }
  const BrushCurvePatchTextureSlot *slot = static_cast<const BrushCurvePatchTextureSlot *>(
      BLI_findlink(&brush.curve_patch.texture_slots, slot_index));
  if (slot == nullptr || slot->tex == nullptr || slot->tex->type != TEX_IMAGE) {
    return nullptr;
  }
  return slot->tex->ima;
}

static bool curve_patch_point_texture_hooks_set(Main &bmain, Brush &brush, Image &image)
{
  std::optional<CurvePatchPointTextureTarget> target = curve_patch_point_texture_target_get(brush);
  if (!target) {
    return false;
  }

  /* Reuse the slot that already holds this image; append a new slot wrapping it when none does.
   * Existing slots are NEVER retargeted: the point's current slot is shared with every other point
   * naming it and is visible in the Texture List, so rewriting it (which the old
   * `BKE_texture_image_wrap_for_slot` flow did) changed the texture of every such point and of the
   * list entry itself. The new slot's texture is what the slot owns its single user on -- same
   * contract #BKE_brush_curve_patch_texture_slot_remove releases. */
  int slot_index = -1;
  int index = 0;
  for (const BrushCurvePatchTextureSlot &slot : brush.curve_patch.texture_slots) {
    if (slot.tex != nullptr && slot.tex->type == TEX_IMAGE && slot.tex->ima == &image) {
      slot_index = index;
      break;
    }
    index++;
  }
  if (slot_index < 0) {
    /* `BKE_texture_add` returns the texture with one user already; the new slot is that user, so
     * no extra `id_us_plus` on `tex` (only on the image it now references). */
    Tex *tex = BKE_texture_add(&bmain, image.id.name + 2);
    BKE_texture_type_set(tex, TEX_IMAGE);
    tex->ima = &image;
    id_us_plus(&image.id);
    BrushCurvePatchTextureSlot *slot = BKE_brush_curve_patch_texture_slot_add(brush);
    slot->tex = tex;
    slot_index = brush.curve_patch.texture_slots.count() - 1;
  }

  paintcurve_geom_stamp_texture_set(*target->curve, target->point, slot_index);
  /* The assignment came from the popover: one browse, one assign. The attribute write is invisible
   * to the live-input digest (that one watches the slot list, not the per-point index), so flag the
   * session to force a re-stamp and an undo push on its next poll. */
  target->doc->pending_point_texture_restamp = true;
  target->doc->texture_pick_point = -1;
  g_curve_patch_point_texture_pick = {};

  BKE_brush_tag_unsaved_changes(&brush);
  WM_main_add_notifier(NC_BRUSH | NA_EDITED, &brush);
  return true;
}

/* Rewrite #CURVE_PATCH_ATTR_STAMP_TEXTURE on every live curve of this brush's sessions after
 * `texture_slots` changed: `old_to_new[old_index]` is the slot's new index, or -1 when the slot
 * was removed (affected points fall back to Auto).
 *
 * Exported rather than hidden behind the hook table: the slot remove / move operators have the
 * brush in hand already, and a live session can only belong to the brush being edited anyway --
 * a brush or tool switch ends the session (see #curve_patch_edit_session_superseded), so by the
 * time the list changed under an operator's hands, whatever session is up was stamped from it. */
void curve_patch_point_texture_remap_live(Brush &brush, const Span<int> old_to_new)
{
  bool any = false;
  auto remap_curve = [&](bke::CurvesGeometry &curve) {
    if (!paintcurve_geometry_is_valid(curve)) {
      return;
    }
    bke::MutableAttributeAccessor attrs = curve.attributes_for_write();
    if (!attrs.contains(bke::CURVE_PATCH_ATTR_STAMP_TEXTURE)) {
      return;
    }
    bke::SpanAttributeWriter<int> attribute = attrs.lookup_for_write_span<int>(
        bke::CURVE_PATCH_ATTR_STAMP_TEXTURE);
    if (!attribute) {
      return;
    }
    for (const int i : attribute.span.index_range()) {
      const int old_index = attribute.span[i];
      attribute.span[i] = (old_index >= 0 && old_index < old_to_new.size()) ?
                              old_to_new[old_index] :
                              -1;
    }
    attribute.finish();
    any = true;
  };

  if (G_MAIN != nullptr) {
    for (Object &ob : G_MAIN->objects) {
      const SculptSession *ss = ob.runtime->sculpt_session;
      if (ss == nullptr || ss->curve_patch_session == nullptr) {
        continue;
      }
      for (CurvePatchItem &item : ss->curve_patch_session->doc.patches) {
        remap_curve(item.control_curve);
      }
    }
  }
  if (ImageCurvePatchSession *session_2d = image_curve_patch_session_active_get()) {
    /* The 2D editor acts on the active patch's canonical UV curve, not the pixel-space copy on
     * the item. */
    remap_curve(session_2d->curve());
  }

  if (any) {
    /* The relief picks a stamp's texture by the stored index, so the remap changes what is
     * sampled without any parameter moving: push it the way a slider edit would. */
    WM_main_add_notifier(NC_BRUSH | NA_EDITED, &brush);
  }
}

void curve_patch_point_texture_hooks_register()
{
  static bke::CurvePatchPointTextureHooks hooks = {};
  if (hooks.get == nullptr) {
    hooks.get = curve_patch_point_texture_hooks_get;
    hooks.set = curve_patch_point_texture_hooks_set;
  }
  bke::BKE_curve_patch_point_texture_hooks = &hooks;
}

void curve_patch_point_texture_pick_reset()
{
  g_curve_patch_point_texture_pick = {};
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Point Texture Operators
 *
 * The "Point Texture" entries of the POINTS layout's right-click menu. Like every other
 * context-menu action they act on #CurvePatchDocument::active_point, set by the modal's right
 * click just before the menu opened; the browse variant additionally parks the index in
 * #CurvePatchDocument::texture_pick_point, which the RNA `point_image` setter consumes when the
 * Images Browser popover assigns.
 * \{ */

/**
 * The Curve Patch point a context-menu operator acts on: either the active object's 3D Sculpt
 * session or the Image Editor's 2D singleton. Which one is decided by the editor the menu was
 * opened from, not by "whichever session happens to exist": the 3D session wins only in the 3D
 * View, and the 2D singleton only in the Image Editor -- otherwise a 3D session on the active
 * object would shadow the 2D canvas the user is actually looking at. `session_3d` / `session_2d`
 * say which owner resolved, and exactly one is set.
 */
struct CurvePatchPointTarget {
  CurvePatchDocument *doc = nullptr;
  bke::CurvesGeometry *curve = nullptr;
  /* Null in 2D. */
  Object *ob = nullptr;
  CurvePatchSession *session_3d = nullptr;
  ImageCurvePatchSession *session_2d = nullptr;
  int point = -1;
};

static std::optional<CurvePatchPointTarget> curve_patch_point_target_from_context(bContext *C)
{
  if (C == nullptr) {
    return std::nullopt;
  }
  const bool image_editor = CTX_wm_space_image(C) != nullptr;

  Object *ob = CTX_data_active_object(C);
  CurvePatchSession *session_3d = nullptr;
  if (ob != nullptr && ob->runtime != nullptr) {
    const SculptSession *ss = ob->runtime->sculpt_session;
    session_3d = ss ? ss->curve_patch_session : nullptr;
  }
  ImageCurvePatchSession *session_2d = image_curve_patch_session_active_get();

  CurvePatchPointTarget target;
  if (image_editor && session_2d != nullptr) {
    target.session_2d = session_2d;
    target.doc = &session_2d->doc;
    /* The 2D editor acts on the active patch's canonical UV curve, not the pixel-space copy on
     * the item. */
    target.curve = &session_2d->curve();
    target.point = session_2d->doc.active_point;
  }
  else if (session_3d != nullptr && session_3d->doc.has_active_item()) {
    target.session_3d = session_3d;
    target.ob = ob;
    target.doc = &session_3d->doc;
    target.curve = &session_3d->doc.active_item().control_curve;
    target.point = session_3d->doc.active_point;
  }
  else if (session_2d != nullptr) {
    target.session_2d = session_2d;
    target.doc = &session_2d->doc;
    target.curve = &session_2d->curve();
    target.point = session_2d->doc.active_point;
  }
  else {
    return std::nullopt;
  }

  if (target.curve == nullptr || !paintcurve_geometry_is_valid(*target.curve)) {
    return std::nullopt;
  }
  return target;
}

static bool curve_patch_point_texture_poll(bContext *C)
{
  const std::optional<CurvePatchPointTarget> target = curve_patch_point_target_from_context(C);
  return target && target->point >= 0 && target->point < target->curve->points_num();
}

/* Enum items for the slot menu: Auto plus one entry per texture slot, with the slot's own name.
 * `r_free` items are built fresh on every open, so the menu tracks the list live. */
static const EnumPropertyItem *curve_patch_point_texture_slot_itemf(bContext *C,
                                                                    PointerRNA * /*ptr*/,
                                                                    PropertyRNA * /*prop*/,
                                                                    bool *r_free)
{
  /* First pass: collect the slot entries, so Auto can go first only when a list exists at all. */
  Vector<EnumPropertyItem> slots;
  if (C != nullptr) {
    const Paint *paint = BKE_paint_get_active_from_context(C);
    const Brush *brush = paint ? BKE_paint_brush_for_read(paint) : nullptr;
    if (brush != nullptr) {
      int index = 0;
      for (const BrushCurvePatchTextureSlot &slot : brush->curve_patch.texture_slots) {
        const StringRefNull slot_name = BKE_brush_curve_patch_slot_display_name(slot);
        const char *name = slot_name.is_empty() ? IFACE_("Empty") : slot_name.c_str();
        slots.append({index, "SLOT", 0, name, nullptr});
        index++;
      }
    }
  }

  EnumPropertyItem *items = nullptr;
  int items_num = 0;
  if (!slots.is_empty()) {
    const EnumPropertyItem auto_item = {-1, "AUTO", 0, IFACE_("Auto (Random)"), nullptr};
    RNA_enum_item_add(&items, &items_num, &auto_item);
    for (const EnumPropertyItem &slot : slots) {
      RNA_enum_item_add(&items, &items_num, &slot);
    }
  }
  RNA_enum_item_end(&items, &items_num);
  *r_free = true;
  return items;
}

static wmOperatorStatus curve_patch_point_texture_set_exec(bContext *C, wmOperator *op)
{
  const std::optional<CurvePatchPointTarget> target = curve_patch_point_target_from_context(C);
  if (!target || target->point < 0 || target->point >= target->curve->points_num()) {
    return OPERATOR_CANCELLED;
  }

  const int slot = RNA_enum_get(op->ptr, "slot");
  paintcurve_geom_stamp_texture_set(*target->curve, target->point, slot);
  curve_patch_tag_overlay_redraw_all(C);

  if (target->session_3d != nullptr && target->ob != nullptr) {
    CurvePatchSession &patch = *target->session_3d;
    curve_patch_restore_and_restamp(*C, patch);
    curve_patch_tag_viewports_redraw_after_edit(*C, patch);
    curve_patch_undo_push(patch);
  }
  else if (target->session_2d != nullptr) {
    /* 2D keeps one live transaction for the whole session, so the assignment only needs a re-stamp
     * and a redraw -- it is committed with the rest of the session's edits, not pushed separately.
     */
    image_curve_patch_session_restore_and_restamp(C, target->session_2d);
    ED_region_tag_redraw(CTX_wm_region(C));
  }
  return OPERATOR_FINISHED;
}

void SCULPT_OT_curve_patch_point_texture_set(wmOperatorType *ot)
{
  ot->name = "Set Point Texture";
  ot->description =
      "Choose which Curve Patch texture the active point's stamp draws, or leave it Auto";
  ot->idname = "SCULPT_OT_curve_patch_point_texture_set";

  ot->exec = curve_patch_point_texture_set_exec;
  ot->poll = curve_patch_point_texture_poll;

  ot->flag = OPTYPE_REGISTER | OPTYPE_INTERNAL;

  PropertyRNA *prop = RNA_def_enum(
      ot->srna, "slot", rna_enum_dummy_NULL_items, -1, "Texture", nullptr);
  RNA_def_enum_funcs(prop, curve_patch_point_texture_slot_itemf);
  RNA_def_property_flag(prop, PROP_HIDDEN);
}

static wmOperatorStatus curve_patch_point_texture_browse_invoke(bContext *C,
                                                                wmOperator * /*op*/,
                                                                const wmEvent * /*event*/)
{
  Paint *paint = BKE_paint_get_active_from_context(C);
  Brush *brush = paint ? BKE_paint_brush(paint) : nullptr;
  const std::optional<CurvePatchPointTarget> target = curve_patch_point_target_from_context(C);
  if (brush == nullptr || !target || target->point < 0 ||
      target->point >= target->curve->points_num())
  {
    return OPERATOR_CANCELLED;
  }

  target->doc->texture_pick_point = target->point;
  g_curve_patch_point_texture_pick = {};
  g_curve_patch_point_texture_pick.brush = brush;
  g_curve_patch_point_texture_pick.points_num_at_pick = target->curve->points_num();
  if (target->session_3d != nullptr && target->ob != nullptr) {
    g_curve_patch_point_texture_pick.session_3d = target->session_3d;
    g_curve_patch_point_texture_pick.object_session_uid = target->ob->id.session_uid;
  }
  else if (target->session_2d != nullptr) {
    g_curve_patch_point_texture_pick.session_2d = target->session_2d;
  }
  else {
    return OPERATOR_CANCELLED;
  }

  PointerRNA settings_ptr = RNA_pointer_create_discrete(
      &brush->id, RNA_BrushCurvePatchSettings, &brush->curve_patch);
  /* The target is an Image property, so the popover must not wrap the pick in a Texture. */
  ui::id_browser_popover_invoke(C, settings_ptr, "point_image", false);
  return OPERATOR_FINISHED;
}

void SCULPT_OT_curve_patch_point_texture_browse(wmOperatorType *ot)
{
  ot->name = "Browse Point Texture";
  ot->description = "Pick an image for the active point's stamp from the Images Browser";
  ot->idname = "SCULPT_OT_curve_patch_point_texture_browse";

  ot->invoke = curve_patch_point_texture_browse_invoke;
  ot->poll = curve_patch_point_texture_poll;

  ot->flag = OPTYPE_REGISTER | OPTYPE_INTERNAL;
}

/** \} */

}  // namespace blender::ed::sculpt_paint
