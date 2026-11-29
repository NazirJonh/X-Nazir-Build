/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup edsculpt
 */

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <optional>

#include "paint_curve_patch_session.hh"

#include "DNA_brush_types.h"
#include "DNA_mesh_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"
#include "DNA_texture_types.h"

#include "BKE_brush.hh"
#include "BKE_context.hh"
#include "BKE_curves.hh"
#include "BKE_global.hh"
#include "BKE_main.hh"
#include "BKE_material.hh"
#include "BKE_mesh.hh"
#include "BKE_object.hh"
#include "BKE_object_types.hh"
#include "BKE_paint.hh"
#include "BKE_paint_bvh.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_curve_patch_object.hh"
#include "BKE_paint_types.hh"
#include "BKE_paint_vector.hh"
#include "BKE_report.hh"
#include "BKE_subdiv_ccg.hh"

#include "BLI_array.hh"
#include "BLI_assert.h"
#include "BLI_bit_span_ops.hh"
#include "BLI_bit_vector.hh"
#include "BLI_bounds_types.hh"
#include "BLI_index_mask.hh"
#include "BLI_index_range.hh"
#include "BLI_listbase.h"
#include "BLI_string_ref.hh"
#include "BLI_utildefines.h"
#include "BLI_virtual_array.hh"
#include "BLI_math_base.hh"
#include "BLI_math_vector.hh"
#include "BLI_rand.hh"
#include "BLI_time.h"
#include "BLI_uuid.h"

#include "MEM_guardedalloc.h"

#include "DEG_depsgraph.hh"
#include "DEG_depsgraph_query.hh"

#include "ED_curve_patch.hh"
#include "ED_paint.hh"
#include "ED_view3d.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "paint_curve_intern.hh"
#include "paint_curve_patch_apply.hh"
#include "paint_curve_patch_edit_intern.hh"
#include "paint_curve_patch_layer.hh"
#include "paint_curve_patch_sampler.hh"
#include "paint_image_curve_patch.hh"
#include "paint_intern.hh"

#include "mesh/sculpt_face_set.hh"
#include "mesh/sculpt_intern.hh"
#include "mesh/sculpt_undo.hh"

/* `CURVE_PATCH_PROFILING` (the `DEBUG-cpatch` timing below) is defined in
 * `paint_curve_patch_profile.hh`, pulled in via `paint_curve_patch_effect.hh` /
 * `paint_curve_patch_session.hh`, so one toggle also drives the Image-effect's
 * `DEBUG-cpatch-image` sub-phase breakdown. */

namespace blender::ed::sculpt_paint {

/* Per-target staleness guard, hoisted here from the effects' own copies: something retopologized
 * THIS target's object while the patch was live -- see `CurvePatchApplyState::element_num`. Bail
 * before touching positions: the snapshot's keys no longer name the elements they were taken from.
 * `faces_num` / `corners_num` catch edits that keep `verts_num` (Triangulate, Poke, some remesh).
 * Deliberately one predicate per TARGET (`CurvePatchObjectTarget::apply`), not per session: one
 * broken object must not stop the others from restoring, re-stamping and committing. */
bool curve_patch_apply_target_changed(Object &ob, const CurvePatchObjectTarget &target)
{
  if (target.effect->element_num(ob) != target.apply.element_num) {
    return true;
  }
  if (target.apply.faces_num < 0) {
    return false;
  }
  const Mesh *mesh = BKE_object_get_original_mesh(&ob);
  if (mesh == nullptr) {
    return true;
  }
  return int64_t(mesh->faces_num) != target.apply.faces_num ||
         int64_t(mesh->corners_num) != target.apply.corners_num;
}

void curve_patch_restore_only(CurvePatchSession &session)
{
  /* Hoisted here from the three effects' own copies. It has to live at this level, not in
   * `curve_patch_restore_and_restamp()`: mode exit (#curve_patch_discard_on_session_end) and the
   * modal's Esc branch both restore WITHOUT re-stamping first, so neither has raised
   * `CurvePatchApplyState::invalidated` even when the mesh changed underneath a target. Writing
   * the snapshot back in that state would put stale values into an unrelated mesh. */
  session.for_each_usable_target([&](CurvePatchObjectTarget &target) {
    if (curve_patch_apply_target_changed(*target.ob, target)) {
      return;
    }
    CurvePatchTargetState state = session.target_state(target);
    state.effect.restore(state);
    /* Deliberately paired with the restore rather than placed next to the re-stamp: an effect may
     * only change its destinations once the old ones hold their pristine content again. Both
     * callers of this function want that -- the re-stamp so it writes where the user is now
     * looking, and the restore-only paths (Esc, mode exit) so the next one starts consistent. */
    state.effect.sync_targets(*target.ob);
  });
}

bke::CurvesGeometry curve_patch_control_curve_from_points(const Span<float3> positions,
                                                          const Span<float> radii,
                                                          const bool cyclic)
{
  BLI_assert(positions.size() == radii.size());

  bke::CurvesGeometry curve;
  /* One shared batch builder for every "whole curve from points" path: it materializes the
   * paint-curve radius default (1.0, not the hair 0.01), the handle position attributes, and the
   * auto/aligned handles, so the evaluated Bezier is not left collapsed at the origin. The same
   * primitive backs RNA `points_set()`. */
  paintcurve_geometry_points_set(curve, positions, radii, cyclic);
  return curve;
}

/* -------------------------------------------------------------------- */
/** \name Restore and Re-Stamp
 * \{ */

/** Matches the raw `BrushActionFunc` signature `do_symmetrical_brush_actions()` expects
 * (`mesh/sculpt_intern.hh:855`) so it can be passed as its `action` callback. Called once per
 * enabled symmetry pass (mirror x radial x tile) with `StrokeCache::location_symm`/`radius`
 * already set (by `cache_calc_brushdata_symm()`, invoked internally by
 * `do_symmetrical_brush_actions()`) to the whole curve's encompassing sphere in that pass's
 * transformed space. Unlike a normal brush dab, this forwards straight to the session's effect --
 * no `sculpt_brush_type` dispatch, no `do_brush_action()` call. */
/* Whether a patch describes a strip at all: the build can leave the spline empty on a degenerate
 * curve, and the structure the sampler reads -- the window set on the surface path, the
 * whole-curve LUT otherwise -- can fail to rasterize even when it does not. Both were separate
 * early returns in `curve_patch_restore_and_restamp()`; with N patches they become a per-patch
 * predicate, because one unbuildable curve must not silence the others. */
static bool session_item_is_buildable(const CurvePatchItem &item)
{
  if (item.geometry.spline.is_empty()) {
    return false;
  }
  /* `curve_patch_geometry_build()` populates exactly one of the two -- windowed frames whenever
   * the spline carries per-point normals (Mesh AND Grids/CCG alike now), the whole-curve ribbon
   * LUT otherwise -- so checking either covers both without having to mirror that internal choice
   * here. */
  return item.geometry.frames.ready || item.geometry.ribbon.ready;
}

static void curve_patch_apply_effect_action(const Depsgraph &depsgraph,
                                            const Scene & /*scene*/,
                                            Sculpt & /*sd*/,
                                            Object &ob,
                                            const Brush &brush,
                                            PaintModeSettings & /*paint_mode_settings*/)
{
  /* The session is published on EVERY target's `SculptSession` (one pointer, one owner), so this
   * callback -- invoked by `do_symmetrical_brush_actions()` with the object of the CURRENT pass --
   * resolves the shared session through `ob` and then looks up the target that object maps to.
   * Nothing here reads a session-global apply state: `patch_rank`, the accumulator and the node
   * masks all live on the target. */
  SculptSession *ss = ob.runtime->sculpt_session;
  if (ss == nullptr || ss->curve_patch_session == nullptr) {
    return;
  }
  CurvePatchSession &session = *ss->curve_patch_session;
  CurvePatchObjectTarget *target = session.target_for(ob);
  if (target == nullptr || target->effect == nullptr) {
    return;
  }
  /* The one patch `session_apply()` is stamping: it runs this symmetry pass patch by patch, so the
   * passes of a patch reach the accumulator back to back (see #curve_patch_blend_over). The list
   * shows the topmost curve first, so the stamping order is the reverse of the document's. */
  const Span<CurvePatchItem> items = session.items_for(*target);
  const int patch_i = int(items.size()) - 1 - target->apply.patch_rank;
  if (patch_i < 0 || patch_i >= int(items.size())) {
    return;
  }
  const CurvePatchItem &item = items[patch_i];
  if (item.params.hidden) {
    return;
  }
  if (!session_item_is_buildable(item)) {
    /* Skipped rather than refused: asking for every spline of a curve must not fail because one
     * of them is a stray single point. */
    return;
  }
  CurvePatchTargetState state = session.target_state(*target);
  state.effect.apply_pass(depsgraph, brush, state, item);
}

/* Tessellate every patch's control curve, project it onto the target's surface snapshot, and
 * rebuild the structures derived from it. No mesh writes, no PBVH, no reports. */
static void session_rebuild_geometry(CurvePatchSession &session, CurvePatchObjectTarget &target)
{
  const CurvePatchTextureBinding &texture = target.texture ? *target.texture :
                                                             session.doc.texture;
  /* With several targets the curve can run off one mesh onto another; the snapshot must then not
   * fold those samples down onto the first mesh's side faces. A single-object session keeps the
   * plain nearest-point shrinkwrap, so the same document behaves exactly as it always did there.
   */
  const float min_normal_dot = session.targets.size() > 1 ?
                                   bke::CURVE_PATCH_SHRINKWRAP_MIN_NORMAL_DOT :
                                   -1.0f;
  for (CurvePatchItem &item : session.items_for(target)) {
    item.geometry.surface.min_normal_dot = min_normal_dot;
    bke::curve_patch_build_from_control_curve(item.control_curve,
                                              item.params,
                                              texture.stamp_texture_weights_cdf,
                                              bke::CurvePatchBuildMode::SurfaceWindowed,
                                              item.geometry);
  }
}

/* Restore the effect's snapshot, then re-apply the patch through every symmetry pass. */
static bool session_apply(const Scene &scene,
                          const Depsgraph &depsgraph,
                          Sculpt &sd,
                          PaintModeSettings &paint_mode_settings,
                          CurvePatchSession &session,
                          CurvePatchObjectTarget &target)
{
  Object &ob = *target.ob;
  StrokeCache &cache = *target.cache;

  /* NOTE on `depsgraph`: the interactive caller resolves it with the plain `CTX_data_depsgraph_
   * pointer()`, NOT `CTX_data_ensure_evaluated_depsgraph()`, which is a full
   * `BKE_scene_graph_update_tagged()` rather than a getter. The two consumers below are the same
   * ones an ordinary sculpt dab feeds, and `SculptPaintStroke::update_step()` (`mesh/sculpt.cc`)
   * hands them a depsgraph captured once at stroke start -- sculpt's only `ensure_evaluated` is
   * the one-off at stroke START. Running a scene evaluation per re-stamp is both needless and
   * costly here: `flush_update_step()` at the end of every re-stamp tags `ID_RECALC_SHADING`
   * unconditionally, so the next re-stamp's `ensure` always found pending work and paid for a full
   * evaluation on every frame of a point drag.
   *
   * It was also actively harmful. That evaluation ran between `curve_patch_restore_only()` and the
   * re-stamp below -- with the mesh at its pre-relief positions -- leaving the evaluated mesh
   * sharing the flat position array, which the re-stamp's `vert_positions_for_write()` then
   * stranded (see the long comment in #curve_patch_commit_on_session_end). */

  /* The symmetry machinery and the effect read the brush radius and several matrix helpers off
   * `vc.obact`; for a secondary target those helpers must answer in the SECONDARY's object space,
   * exactly as the multi-object stroke's own Phase 2 loop scopes each of its iterations. */
  ScopedObactOverride obact_override(session.view_context, ob);

  CurvePatchTargetState state = session.target_state(target);

  /* Effect input preparation, once per restamp and before the first symmetry pass. Relief
   * refreshes the vertex normals here; see `ReliefEffect::begin_restamp()` for why that is needed
   * at all. */
  state.effect.begin_restamp(depsgraph, state);

  /* Whole-target encompassing sphere, in canonical (non-mirrored) object space -- lets
   * `do_symmetrical_brush_actions()`'s existing per-pass node-mask query (driven by
   * `cache.location_symm`/`cache.radius`, set below via `cache.location`/`cache.radius` and
   * transformed per pass by `cache_calc_brushdata_symm()`) cover EVERY patch for the effect
   * action above, instead of one small per-dab circle. Conservative bound: any point within
   * `max_radius` of any point on a curve is within `(bbox half-diagonal + max_radius)` of the
   * bbox center, by the triangle inequality.
   *
   * Patches with no strip are skipped: they contribute nothing, and their `poly_3d` can be empty,
   * so reading a first element would be out of bounds. */
  float3 bbox_min(FLT_MAX);
  float3 bbox_max(-FLT_MAX);
  float max_radius = 0.0f;
  float ribbon_end_margin = 0.0f;
  bool any_patch = false;
  for (const CurvePatchItem &item : session.items_for(target)) {
    if (!session_item_is_buildable(item)) {
      continue;
    }
    any_patch = true;
    for (const float3 &p : item.geometry.spline.poly_3d) {
      bbox_min = math::min(bbox_min, p);
      bbox_max = math::max(bbox_max, p);
    }
    /* The same bound the per-node cull uses, so this search sphere stays a genuine superset of the
     * world-space reach actually used below -- including the extra `jitter_amount` a Stamps-mode
     * stamp can be pushed out to. Equals `params.radius` in Ribbon mode. */
    max_radius = math::max(max_radius, curve_patch_max_radius(item.geometry));
    ribbon_end_margin = math::max(ribbon_end_margin, item.geometry.ribbon_end_margin);
  }
  if (!any_patch) {
    return false;
  }
  const float3 bbox_center = (bbox_min + bbox_max) * 0.5f;
  cache.location = bbox_center;
  /* `ribbon_end_margin` extends the strip along the end tangents, i.e. up to that far outside the
   * bbox built from the curve's own points, so the sphere has to grow by it as well -- it feeds
   * the node-mask query the cull tube above then narrows, and a node missing from it is never
   * offered to the cull at all. 0 in Ribbon mode, leaving the sphere exactly as it was. */
  cache.radius = math::distance(bbox_max, bbox_center) + max_radius + ribbon_end_margin;
  cache.radius_squared = cache.radius * cache.radius;

  /* Reset the touched-node accumulator for THIS restamp. `curve_patch_restore_only()` already
   * consumed the previous restamp's set (to revert those nodes' normals); each symmetry pass of
   * the effect action below now ORs its own node mask back in, leaving `last_restamp_nodes`
   * describing exactly what this restamp displaced -- ready for the next frame's restore. */
  bke::pbvh::Tree &pbvh = *bke::object::pbvh_get(ob);
  target.apply.last_restamp_nodes.resize(pbvh.nodes_num());
  target.apply.last_restamp_nodes.fill(false);

  /* Resized but deliberately NOT filled: this one accumulates across restamps. */
  target.apply.all_touched_nodes.resize(pbvh.nodes_num());

  /* Reset the cross-pass blend accumulator for THIS restamp too -- see `pass_weight_accum`'s doc
   * comment. Unlike the effect's snapshot, it must not persist across restamps: each restamp's
   * passes blend only against each other, not against a previous drag frame's weights. */
  target.apply.pass_weight_accum.clear();

  /* `std::nullopt` (not a frozen value) lets `do_symmetrical_brush_actions()` recompute the
   * strength from the LIVE brush via `brush_strength()` -- so a mid-edit change of the brush's
   * Strength slider is picked up on the next re-stamp. The modal editor
   * (`paint_curve_patch_edit.cc`) watches the slider and triggers a re-stamp when it changes, so
   * this tracks the slider in real time. Radius/axis stay frozen (see
   * `CurvePatchParams::radius`). */
  /* One symmetry run per patch, bottom of the list first: a patch overlapping another is
   * composited over it, which needs the earlier patch's result on the accumulator before the later
   * one is folded in. Not a restore between patches -- that would erase the earlier contribution. */
  const Span<CurvePatchItem> items = session.items_for(target);
  /* Feathering is always off for a Curve Patch: the encompassing sphere overlaps its own mirror, so
   * the overlap measure would dim the whole patch even when the axes come only from the mesh --
   * the effect's per-pass blend already accounts for overlaps. */
  SymmetryOverride symmetry_override;
  symmetry_override.disable_feather = true;
  for (const int rank : items.index_range()) {
    const CurvePatchItem &item = items[items.size() - 1 - rank];
    if (item.params.hidden || !session_item_is_buildable(item)) {
      continue;
    }
    target.apply.patch_rank = rank;
    /* The curve's own axes add to the mesh's. Set per patch because each curve mirrors on its own
     * (the pass set is rebuilt inside `do_symmetrical_brush_actions()` on every call). */
    symmetry_override.extra_mirror_axes = ePaintSymmetryFlags(item.params.symmetry_flags);
    do_symmetrical_brush_actions(depsgraph,
                                 scene,
                                 sd,
                                 ob,
                                 curve_patch_apply_effect_action,
                                 paint_mode_settings,
                                 std::nullopt,
                                 &symmetry_override);
  }

  /* Final-quality smoothing (commit only) and whatever else this target has to close off. */
  state.effect.end_restamp(state);

  /* A normal interactive stroke calls this once per step (`SculptPaintStroke::update_step()`,
   * `mesh/sculpt.cc`) -- without it, nothing tells the depsgraph the object needs re-shading, sets
   * `RV3D_PAINTING` (the fast redraw path the PBVH-draw viewport relies on), or refreshes the
   * mesh's eager bounds, so the re-stamped data never actually reaches the screen even though it
   * is correct underneath. All three effects wanted this and differed only in the kind, which is
   * what `CurvePatchEffect::update_type()` now supplies.
   *
   * Skipped for a session with no viewport behind it (the headless apply path): there is no
   * interactive redraw to arm, and `flush_update_step()` dereferences `vc.region` unconditionally
   * on the `UpdateType::Image` branch. Such a caller tags the ID itself once it is done, the same
   * way #curve_patch_discard_on_session_end does. */
  if (session.view_context.region != nullptr) {
    flush_update_step(session.view_context, ob, state.effect.update_type());
  }
  return true;
}

/* A separate channel from `CURVE_PATCH_PROFILING`: that one is marked in its own comment as
 * temporary instrumentation and would take the visibility of a quality degradation with it on the
 * first cleanup. Kept ahead of the readiness bail, where it has always been. */
static void session_report_frame_cap(ReportList *reports, CurvePatchSession &session)
{
  if (session.reported_frame_cap) {
    return;
  }
  /* One warning for the session, not one per patch: the message names the quality of the result,
   * and which of several curves ran out of windows is not something the user can act on. */
  const bool any_capped = std::any_of(
      session.doc.patches.begin(), session.doc.patches.end(), [](const CurvePatchItem &item) {
        return item.geometry.frames.capped;
      });
  if (any_capped) {
    session.reported_frame_cap = true;
    BKE_report(reports,
               RPT_WARNING,
               "Curve Patch: curve too complex for full surface wrap, quality reduced");
  }
}

#if CURVE_PATCH_PROFILING
/* DEBUG-cpatch: one line per interactive restamp. Kept out of the re-stamp's own body so that the
 * hot path reads as the three steps it actually is. */
static void session_report_diagnostics(const CurvePatchSession &session,
                                       const double t_begin,
                                       const double t_restore,
                                       const double t_geometry,
                                       const double t_end)
{
  static double prof_prev_start = 0.0;
  const double prof_interval_ms = (prof_prev_start > 0.0) ? (t_begin - prof_prev_start) * 1000.0 :
                                                            -1.0;
  prof_prev_start = t_begin;
  const CurvePatchObjectTarget &primary = session.primary_target();
  IndexMaskMemory prof_memory;
  const int64_t prof_nodes =
      IndexMask::from_bits(primary.apply.last_restamp_nodes, prof_memory).size();
  /* `ribbon` covers the spline rebuild plus the ribbon/LUT build -- previously an unaccounted gap
   * between `restore` and `normals`, which made `total` look larger than the sum of its parts. */
  /* `displaced` is how many vertices THIS re-stamp actually wrote (`pass_weight_accum` is cleared
   * per re-stamp and gains one entry per written vertex); `snapshot` is how many the patch has
   * ever touched. A re-stamp that repeats an earlier one must report the same `displaced` and
   * leave `snapshot` unchanged -- if the commit re-stamp does not, the two passes are not seeing
   * the same geometry, which is the open question behind the doubled pattern on commit. */
  /* `apply` covers the normal refresh, every symmetry pass, the final-quality smoothing and the
   * viewport flush. The normal refresh used to have a column of its own, but `begin_restamp()`
   * moved inside #session_apply together with the passes it prepares, and there is no longer a
   * point between them the orchestrator can time from -- reporting a column it cannot measure
   * would be worse than not reporting it. */
  /* Reported for the PRIMARY target (the one the user is editing on); secondary targets add their
   * own apply time to the wall-clock columns but are not itemized. */
  printf(
      "[DEBUG-cpatch] total=%.2fms | restore=%.2f ribbon=%.2f apply=%.2f | "
      "nodes=%lld displaced=%lld snapshot=%lld quality=%d lut=%d frames=%d capped=%d "
      "interval=%.2fms\n",
      (t_end - t_begin) * 1000.0,
      (t_restore - t_begin) * 1000.0,
      (t_geometry - t_restore) * 1000.0,
      (t_end - t_geometry) * 1000.0,
      (long long)prof_nodes,
      (long long)session.effect().displaced_size().value_or(
          primary.apply.pass_weight_accum.size()),
      (long long)session.effect().snapshot_size(),
      session.active_item().params.final_quality ? 1 : 0,
      session.active_item().geometry.ribbon.res,
      int(session.active_item().geometry.frames.frames.size()),
      session.active_item().geometry.frames.capped ? 1 : 0,
      prof_interval_ms);
  fflush(stdout);
}
#endif

/** A patch added after the session started (Add, Duplicate, an undo that brings one back) has no
 * surface snapshot yet; without it its stamps ignore the surface normals the others use. */
static void session_surface_ensure(CurvePatchSession &session, CurvePatchObjectTarget &target)
{
  BLI_assert(target.ob != nullptr);
  Object &ob = *target.ob;
  const bke::pbvh::Tree *pbvh = bke::object::pbvh_get(ob);
  if (pbvh == nullptr || pbvh->type() != bke::pbvh::Type::Mesh) {
    return;
  }
  const Mesh &mesh = *BKE_object_get_original_mesh(&ob);
  for (CurvePatchItem &item : session.items_for(target)) {
    if (!item.geometry.surface.ready) {
      bke::curve_patch_surface_snapshot_build(mesh, item.geometry.surface);
    }
  }
}

/** Phase 1 of a re-stamp: something retopologized a target's object while the patch was live.
 * Mark only THAT target: its snapshot keys no longer name the elements they were taken from, while
 * the other targets can still be restored and committed. Returns whether at least one target can
 * still be restored, applied or committed. */
static bool session_validate_targets(CurvePatchSession &session, ReportList *reports)
{
  bool reported_invalidated = false;
  session.for_each_usable_target([&](CurvePatchObjectTarget &target) {
    if (curve_patch_apply_target_changed(*target.ob, target)) {
      target.apply.invalidated = true;
      if (!reported_invalidated) {
        reported_invalidated = true;
        BKE_report(reports,
                   RPT_WARNING,
                   "Curve Patch canceled: the mesh changed while it was being edited");
      }
    }
  });
  return session.has_valid_target();
}

/** Phase 2 of a re-stamp: resolve which textures the primary samples this time, from \a tex_brush
 * (null when there is no live brush, which clears the binding). Done here, once, on the main
 * thread: the effects' parallel per-element walk only reads the result. Ahead of the geometry
 * rebuild because the stamp layout draws each stamp's slot from the weight table resolved here. */
static void session_resolve_texture_bindings(CurvePatchSession &session, const Brush *tex_brush)
{
  if (tex_brush != nullptr) {
    /* The primary's binding is shared by every patch of the document, so it is resolved from the
     * active patch's radius -- the only one whose brush the user is currently looking at. Each
     * secondary gets its own binding in ITS local units in #session_sync_secondary_mirrors (the
     * ribbon caps are lengths). */
    curve_patch_texture_binding_from_brush(*tex_brush,
                                            session.active_item().params.radius,
                                            session.doc.texture,
                                            session.stamp_textures_disabled);
  }
  else {
    curve_patch_texture_binding_clear(session.doc.texture);
    session.doc.texture.stamp_textures_disabled = session.stamp_textures_disabled;
  }
}

/** Phase 3 of a re-stamp: carry the document into each secondary's own space (curve + params + its
 * own texture binding) and gate only the later build/apply on reach. The mirror is updated even
 * out of reach because the overlay draws a secondary's curves from it. */
static void session_sync_secondary_mirrors(CurvePatchSession &session,
                                           const CurvePatchWorldStamp &world_stamp,
                                           const Brush *tex_brush,
                                           ReportList *reports)
{
  if (session.targets.size() > 1) {
    session.doc.revision = curve_patch_document_content_revision(session.doc);
  }
  session.for_each_usable_target([&](CurvePatchObjectTarget &target) {
    if (target.is_primary) {
      return;
    }
    target.in_reach = curve_patch_target_in_reach(
        *target.ob, world_stamp.center, world_stamp.reach_radius);
    curve_patch_target_mirror_sync(session, target, reports);
    if (!target.texture) {
      target.texture = std::make_unique<CurvePatchTextureBinding>();
    }
    if (tex_brush != nullptr && session.doc.has_active_item()) {
      curve_patch_texture_binding_from_brush(
          *tex_brush,
          target.mirror_items[session.doc.active_patch].params.radius,
          *target.texture,
          session.stamp_textures_disabled);
    }
    else {
      curve_patch_texture_binding_clear(*target.texture);
      target.texture->stamp_textures_disabled = session.stamp_textures_disabled;
    }
  });
}

/** Phase 4a of a re-stamp: the primary's own geometry, rebuilt before the secondaries sync -- the
 * order the single-object path established, and what the `CURVE_PATCH_PROFILING` columns measure.
 */
static void session_rebuild_primary(CurvePatchSession &session, ReportList *reports)
{
  CurvePatchObjectTarget &primary = session.primary_target();
  if (!primary.is_usable()) {
    return;
  }
  primary.in_reach = true;
  session_surface_ensure(session, primary);
  session_rebuild_geometry(session, primary);
  session_report_frame_cap(reports, session);
}

/** Phase 4b of a re-stamp: rebuild and apply for every target in reach. The primary applies
 * exactly as the single-object path always did; a secondary applies against its own mirror,
 * surface snapshots and cache. */
static void session_apply_all_targets(const Scene &scene,
                                      const Depsgraph &depsgraph,
                                      Sculpt &sd,
                                      PaintModeSettings &paint_mode_settings,
                                      CurvePatchSession &session)
{
  CurvePatchObjectTarget &primary = session.primary_target();
  if (primary.is_usable()) {
    primary.applied_this_restamp = session_apply(
        scene, depsgraph, sd, paint_mode_settings, session, primary);
  }
  session.for_each_usable_target([&](CurvePatchObjectTarget &target) {
    if (target.is_primary || !target.in_reach) {
      return;
    }
    session_surface_ensure(session, target);
    session_rebuild_geometry(session, target);
    target.applied_this_restamp =
        session_apply(scene, depsgraph, sd, paint_mode_settings, session, target);
  });
}

/** Phase 5 of a re-stamp: a target that was restored but not applied (out of reach, or no
 * buildable patch of its own) still changed on screen: flush it once, or the previous stamp stays
 * visible until an unrelated redraw. */
static void session_flush_unapplied_targets(CurvePatchSession &session)
{
  if (session.view_context.region == nullptr) {
    return;
  }
  session.for_each_usable_target([&](const CurvePatchObjectTarget &target) {
    if (!target.applied_this_restamp) {
      flush_update_step(session.view_context, *target.ob, target.effect->update_type());
    }
  });
}

void curve_patch_restore_and_restamp(const Scene &scene,
                                     const Depsgraph &depsgraph,
                                     Sculpt &sd,
                                     PaintModeSettings &paint_mode_settings,
                                     CurvePatchSession &session,
                                     ReportList *reports)
{
  /* A bend curve has no canvas: nothing is restored and nothing is stamped. The live preview is
   * the Text Decal itself, refreshed by the context wrapper below. */
  if (session.is_bend_curve_only) {
    return;
  }
  /* The document lives on the primary's object (the session's owner), so every session-level step
   * below resolves through it. */
  CurvePatchObjectTarget &primary = session.primary_target();
  if (primary.ob == nullptr) {
    return;
  }
  Object &owner = *primary.ob;

  if (!session_validate_targets(session, reports)) {
    return;
  }

#if CURVE_PATCH_PROFILING
  const double prof_t0 = BLI_time_now_seconds(); /* DEBUG-cpatch */
#endif
  /* Restore every usable target regardless of reach: an object the curve was dragged away from
   * must lose its previous stamp, or neither Esc nor a later commit could take it back. Only the
   * geometry rebuild and apply below are gated on reach. */
  curve_patch_restore_only(session);
  for (CurvePatchObjectTarget &target : session.targets) {
    target.applied_this_restamp = false;
  }
#if CURVE_PATCH_PROFILING
  const double prof_t_restore = BLI_time_now_seconds(); /* DEBUG-cpatch */
#endif

  /* The world-space stamp every secondary derives from the DOCUMENT's control curves, not the
   * primary's built geometry: a broken primary must not stop the valid secondary targets, and a
   * curve edit is visible here before the primary rebuild. The document itself stays in the
   * primary's local space. */
  const CurvePatchWorldStamp world_stamp = curve_patch_world_stamp_from_primary(owner, session);
  if (!world_stamp.any_buildable) {
    /* The meshes have already been restored above; flush so the viewports show that, rather than
     * the relief from the previous re-stamp, until the next event arrives. */
    session.for_each_usable_target([&](const CurvePatchObjectTarget &target) {
      if (session.view_context.region != nullptr) {
        flush_update_step(session.view_context, *target.ob, target.effect->update_type());
      }
    });
    return;
  }

  /* Resolve the brush the bindings sample. The session owns the only `StrokeCache` for the whole
   * live-edit lifetime, but a sculpt stroke that leaks through in another viewport (before the
   * modal's pass-through gate was widened) could tear it down and leave this null -- bail rather
   * than crash. The cache is read off the TARGET (the source of truth), with the owner-side
   * publication kept as the leak guard: the leaked stroke tears the published pointer down, so a
   * null on either side means the re-stamp cannot run. */
  SculptSession *owner_ss = owner.runtime->sculpt_session;
  if (primary.cache == nullptr || owner_ss == nullptr || owner_ss->cache == nullptr) {
    return;
  }
  const Brush *tex_brush = BKE_paint_brush_for_read(primary.cache->paint);
  session_resolve_texture_bindings(session, tex_brush);

  session_rebuild_primary(session, reports);
#if CURVE_PATCH_PROFILING
  const double prof_t_geometry = BLI_time_now_seconds(); /* DEBUG-cpatch */
#endif

  session_sync_secondary_mirrors(session, world_stamp, tex_brush, reports);

  session_apply_all_targets(scene, depsgraph, sd, paint_mode_settings, session);

  session_flush_unapplied_targets(session);

#if CURVE_PATCH_PROFILING
  session_report_diagnostics(
      session, prof_t0, prof_t_restore, prof_t_geometry, BLI_time_now_seconds());
#endif
}

void curve_patch_restore_and_restamp(bContext &C, CurvePatchSession &session)
{
  if (session.is_bend_curve_only) {
    /* Write the live curve into the row and re-rasterize the Text Decal at once, so the text
     * follows the point being dragged instead of waiting for the commit. */
    curve_patch_layer_live_update(C, session);
    return;
  }
  ToolSettings *tool_settings = CTX_data_tool_settings(&C);
  curve_patch_restore_and_restamp(*CTX_data_scene(&C),
                                  *CTX_data_depsgraph_pointer(&C),
                                  *tool_settings->sculpt,
                                  tool_settings->paint_mode,
                                  session,
                                  CTX_wm_reports(&C));
  /* The external curve objects follow every edit as it happens. */
  curve_patch_layer_sync_objects(session);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Cross-Editor Exclusivity
 * \{ */

const char *curve_patch_active_session_message(const bContext &C)
{
  /* The Image Editor's session first: it is a module singleton, so it is live regardless of which
   * object or mode the context happens to describe. The 3D one hangs off the active object, so a
   * context pointing elsewhere would report "nothing live" for a patch that very much is. */
  if (image_curve_patch_session_active()) {
    return "Finish the Curve Patch in the Image Editor first (Return to apply, Esc to cancel)";
  }
  const Object *ob = CTX_data_active_object(&C);
  if (ob != nullptr && ob->runtime->sculpt_session != nullptr &&
      ob->runtime->sculpt_session->curve_patch_session != nullptr)
  {
    return "Finish the Curve Patch in the 3D Viewport first (Return to apply, Esc to cancel)";
  }
  return nullptr;
}

const char *curve_patch_space_mismatch_message(const bContext &C)
{
  const Object *ob = CTX_data_active_object(&C);
  if (ob == nullptr || ob->type != OB_MESH) {
    return nullptr;
  }
  Material *ma = BKE_object_material_get(const_cast<Object *>(ob), ob->actcol);
  const MaterialPaintLayer *row = ma != nullptr ?
                                       BKE_paint_layers_active_curve_patch_row_get(*ma) :
                                       nullptr;
  if (row == nullptr || row->source != MA_PAINT_LAYER_SOURCE_CURVE_PATCH ||
      row->curve_patch == nullptr || (row->flag & MA_PAINT_LAYER_ENABLED) == 0 ||
      curve_patch_layer_row_space(*row) != MA_CURVE_PATCH_SPACE_2D)
  {
    return nullptr;
  }
  return "The active Curve Patch effect is in 2D Space: edit its curves in the Image Editor";
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Session Teardown
 * \{ */

/* The sculpt layer controls are locked for exactly the lifetime of a session (see
 * #layers::curve_patch_blocks_layer_edit), but polls and RNA editable callbacks are only re-run on
 * redraw. Without this the Properties editor keeps showing them in their old state until the cursor
 * happens to pass over it. */
void curve_patch_session_tag_layer_ui(Object &ob)
{
  WM_main_add_notifier(NC_GEOM | ND_DATA, ob.data);
}

void curve_patch_tag_target_mesh_dirty(Object &ob)
{
  if (ob.type != OB_MESH) {
    return;
  }
  Mesh &mesh = *id_cast<Mesh *>(ob.data);
  BKE_mesh_batch_cache_dirty_tag(&mesh, BKE_MESH_BATCH_DIRTY_ALL);
  DEG_id_tag_update(&mesh.id, ID_RECALC_GEOMETRY);
}

void curve_patch_stroke_cache_free(SculptSession *ss, StrokeCache *cache)
{
  if (cache == nullptr) {
    return;
  }
  face_set::face_set_color_stroke_cache_clear(*cache);
  MEM_delete(cache);
  if (ss != nullptr && ss->cache == cache) {
    ss->cache = nullptr;
  }
}

uint64_t curve_patch_session_serial_next()
{
  static uint64_t serial = 0;
  return ++serial;
}

void curve_patch_session_free(Object &ob)
{
  /* The per-point texture browse target cannot outlive its session; drop the pick with it. */
  curve_patch_point_texture_pick_reset();
  CurvePatchSession &session = *ob.runtime->sculpt_session->curve_patch_session;
  /* \a ob may be any published object of the session (a modal event can arrive with a secondary as
   * the active object); the clears below go through the OWNER, who the document belongs to. */
  Object &owner = session.owner != nullptr ? *session.owner : ob;
  SculptSession &owner_ss = *owner.runtime->sculpt_session;

  /* Every target's cache dies with the session, whichever object holds it: the owner's is the
   * anchor stroke's cache, a secondary's the stroke's own per-object cache taken over at target
   * creation (or a stand-in). Each object's published pointers are cleared so no target keeps a
   * dangling session or callback. */
  for (const CurvePatchObjectTarget &target : session.targets) {
    SculptSession *target_ss =
        target.ob != nullptr && target.ob->runtime != nullptr ?
            target.ob->runtime->sculpt_session :
            nullptr;
    curve_patch_stroke_cache_free(target_ss, target.cache);
    if (target_ss == nullptr) {
      continue;
    }
    target_ss->curve_patch_session = nullptr;
    target_ss->free_curve_patch_session = nullptr;
    curve_patch_session_tag_layer_ui(*target.ob);
  }

  MEM_delete(&session);
  owner_ss.curve_patch_session = nullptr;
  owner_ss.free_curve_patch_session = nullptr;
  curve_patch_session_tag_layer_ui(owner);
}

bool curve_patch_commit_on_session_end(bContext &C, Object &ob)
{
  SculptSession *ss = ob.runtime->sculpt_session;
  if (!ss || !ss->curve_patch_session) {
    return false;
  }
  CurvePatchSession *session = ss->curve_patch_session;
  if (session->owner != &ob) {
    /* A secondary target's session pointer must never tear the SHARED session down: the owner's
     * own path (or the modal) ends it once, for every target. */
    return false;
  }

  /* Capture the row before the session dies below. The written patch rectangles are read after the
   * commit re-stamp, just before the free: the re-stamp resets the accumulator, so an earlier read
   * would describe the preview. */
  Material *layer_material = session->layer_material;
  bUUID layer_row_marker = session->layer_row_marker;
  Vector<rcti> patch_px;

  /* Mirrors the commit branch of `curve_patch_edit_finish()` (`paint_curve_patch_edit.cc`), which
   * cannot be reused directly because it is tied to the modal operator's `customdata`. The modal
   * is left running; it notices the freed session on its next event and tears its own state down
   * through its liveness guard. Keep the two in step when either changes. */
  curve_patch_set_final_quality(session->doc, true);
  curve_patch_restore_and_restamp(C, *session);
  curve_patch_set_final_quality(session->doc, false);

  bool committed = false;
  if (!session->has_valid_target()) {
    /* Every target's mesh changed underneath it, so nothing can be written -- and
     * `curve_patch_restore_only()` is a no-op for those targets, leaving each mesh as the foreign
     * operator left it. The curves do not depend on the mesh, so an effect of the Stack Layers
     * keeps them. */
    curve_patch_restore_only(*session);
    curve_patch_layer_commit_document(C, *session);
  }
  else {
    curve_patch_finish_commit(C, *session);
    /* A session entered from a Stack Layers row writes its document back into the row's
     * PaintVector before the session is freed, so leaving Sculpt Mode loses no curve edit. */
    curve_patch_layer_commit_document(C, *session);
    session->for_each_usable_target([&](const CurvePatchObjectTarget &target) {
      flush_update_done(&C, *target.ob, UpdateType::Position);
    });
    committed = true;
  }

  /* The session and its target list die below. Keep the OBJECT pointers, which stay valid across
   * the teardown (the mode-exit path owns them), so the evaluated-mesh republish afterwards does
   * not read freed session memory. */
  patch_px = curve_patch_layer_session_patch_rects(*session);
  Vector<Object *> target_objects;
  target_objects.reserve(session->targets.size());
  session->for_each_usable_target([&](const CurvePatchObjectTarget &target) {
    target_objects.append(target.ob);
  });

  curve_patch_session_free(ob);

  /* After the free: the image effect's destructor has closed the session's undo step, so the
   * storage shrink belongs to the committed state rather than to an edit the step never saw. */
  if (committed && layer_material != nullptr) {
    /* No context here: this path already tags the mesh and runs
     * `CTX_data_ensure_evaluated_depsgraph()` below, after the evaluated-mesh republish tags. That
     * evaluation also runs the regeneration the crop scheduled, so an extra one inside the crop
     * would evaluate the stale mesh first (see the ordering note below). */
    curve_patch_layer_content_crop_after_session_patches(
        layer_material, layer_row_marker, patch_px, nullptr, nullptr, CTX_data_main(&C));
  }

  /* Republish the relief to the EVALUATED mesh, which is what Object Mode draws. Without this the
   * mode exit left the original mesh correct -- the .blend saves and reloads with the relief, and
   * a sculpt-mode re-entry rebuilds the PBVH from it -- while Object Mode kept drawing the surface
   * without it.
   *
   * The cause is implicit sharing. `curve_patch_restore_and_restamp()` restores the pre-relief
   * positions and only then calls `CTX_data_ensure_evaluated_depsgraph()`, which is a full scene
   * evaluation rather than a getter: the evaluated mesh ends up SHARING that flat position array.
   * The re-stamp that follows writes through `Mesh::vert_positions_for_write()`, and with the
   * array shared that hands the original a freshly allocated buffer
   * (`attribute_storage_access.cc`), stranding the evaluated mesh on the old flat one. This is the
   * failure #34473 documents, and the remedy is the one `BKE_sculptsession_bm_to_me()` uses for it
   * (`blenkernel/intern/paint.cc`).
   *
   * Tagging alone is not enough here, which is why the evaluation is forced: the interactive
   * commit path gets its republish for free from the ordinary redraw that follows it, but this one
   * runs inside the mode-exit operator and the session is torn down before any redraw can happen.
   *
   * Order matters twice over. This has to run AFTER the frees above: with `ss->cache` still alive
   * `BKE_sculpt_update_object_before_eval()` takes its keep-PBVH branch and re-copies nothing,
   * whereas a null `cache` makes it free the PBVH so the mesh is genuinely re-copied from the
   * original. And the tag has to precede the evaluation, or there is nothing for it to act on.
   * Every stamped target is republished, not just the primary: a secondary relief that kept its
   * preview out of the evaluated mesh would vanish the moment Object Mode drew from it. */
  for (Object *target_ob : target_objects) {
    curve_patch_tag_target_mesh_dirty(*target_ob);
  }
  CTX_data_ensure_evaluated_depsgraph(&C);

  /* The session's sculpt slots (its cache and the published session) are released above, so the
   * re-stamps this session's occupancy blocked can go through now: the tag schedules the refresh
   * that runs them. A no-op when nothing went pending meanwhile. */
  if (Main *notify_bmain = CTX_data_main(&C)) {
    BKE_paint_layers_curve_patch_object_restamp_pending_session_end_notify(*notify_bmain);
  }

  return committed;
}

/** The live Curve Patch session \a ob owns, or null. A session is published on every target, but
 * its document lives on the owner, so anything that stores or commits it runs once, there. */
static CurvePatchSession *curve_patch_session_owned(Object &ob)
{
  SculptSession *ss = ob.runtime ? ob.runtime->sculpt_session : nullptr;
  CurvePatchSession *session = ss != nullptr ? ss->curve_patch_session : nullptr;
  return (session != nullptr && session->owner == &ob) ? session : nullptr;
}

void curve_patch_store_on_mode_exit(Object &ob)
{
  if (CurvePatchSession *session = curve_patch_session_owned(ob)) {
    /* The pixels of a session that ends without a commit are put back, but the curves of an effect
     * of the Stack Layers are not a preview: they are kept, and the bake is stale. Not part of the
     * discard itself, which also runs while the object is freed, when the material may be gone. */
    curve_patch_layer_store_document(*session);
  }
}

void curve_patch_discard_on_session_end(Object &ob)
{
  SculptSession *ss = ob.runtime->sculpt_session;
  if (!ss || !ss->curve_patch_session) {
    return;
  }
  if (ss->curve_patch_session->owner != &ob) {
    /* A secondary's session pointer detaches only that target (its own teardown callback). */
    curve_patch_target_detach_on_session_end(ob);
    return;
  }

  /* Same order as the cancel branch of `curve_patch_edit_finish()`: put the surface back before
   * anything the restore reads is torn down. Safe even for an invalidated patch -- the
   * element-count guard at the top of `curve_patch_restore_only()` turns it into a no-op. */
  curve_patch_restore_only(*ss->curve_patch_session);
  /* Republish the restored surface for the same reason the commit path does -- see the long
   * comment in #curve_patch_commit_on_session_end -- or the discarded relief keeps being drawn in
   * Object Mode. No forced evaluation is needed here, and none is possible without a `bContext`:
   * unlike the commit, nothing evaluates the graph between the restore and the mode exit's own
   * tag, so there is no flat/stale snapshot to undo -- only the tag to place. */
  ss->curve_patch_session->for_each_usable_target([](const CurvePatchObjectTarget &target) {
    curve_patch_tag_target_mesh_dirty(*target.ob);
  });
  /* The entry expanded a cropped row to its full logical map; the discard restored the pristine
   * pixels but nothing would store them back. Re-apply the exact entry layout, so an Esc changes
   * no storage -- for an ATLAS row that is the entry atlas, not one union rectangle. Captured
   * before the free because the session owns the layout. */
  Material *const layer_material = ss->curve_patch_session->layer_material;
  const bUUID layer_row_marker = ss->curve_patch_session->layer_row_marker;
  const bool restore_entry = ss->curve_patch_session->layer_content_was_cropped &&
                             ss->curve_patch_session->layer_entry_regions_known;
  const PaintLayerContentRegions layer_entry_regions =
      ss->curve_patch_session->layer_entry_regions;
  /* The patch took ownership of the anchor stroke's `StrokeCache` (see
   * #curve_patch_begin_editing), so it dies with the session here too -- along with every other
   * target's cache. */
  curve_patch_session_free(ob);

  if (restore_entry && layer_material != nullptr) {
    /* No bContext on this path (an object teardown, a mode exit without one): the helper only
     * tags the material and notifies, which the caller's own update then picks up. */
    curve_patch_layer_content_crop_after_session_patches(
        layer_material, layer_row_marker, {}, &layer_entry_regions, nullptr);
  }

  /* Same reason as the commit path: the occupied slots are free from this point on, so a
   * re-stamp the session's occupancy had blocked gets its next update through. Runs on G_MAIN,
   * which is the main the drag release tags as well -- this path has no bContext (an object
   * teardown, a mode exit without one), and a material's pending rows are global state keyed by
   * session uid. */
  if (G_MAIN != nullptr) {
    BKE_paint_layers_curve_patch_object_restamp_pending_session_end_notify(*G_MAIN);
  }
}

bool curve_patch_session_has_commit_content(CurvePatchSession &session)
{
  bool has_content = false;
  session.for_each_usable_target([&](CurvePatchObjectTarget &target) {
    if (has_content) {
      return;
    }
    CurvePatchTargetState state = session.target_state(target);
    has_content = state.effect.commit_has_content(state);
  });
  return has_content;
}

void curve_patch_finish_commit(const Scene &scene,
                               const Depsgraph &depsgraph,
                               CurvePatchSession &session)
{
  /* Image canvases keep their own undo system, and a session that displaced nothing has no state
   * to record. Return before touching the undo stack: an empty step would cost one dead Ctrl+Z. */
  if (!curve_patch_session_has_commit_content(session)) {
    return;
  }

  /* ONE shared sculpt undo step for the whole session: the first target with content opens it,
   * the rest extend it, and it is parked once at the end. A per-target loop of `push_begin_ex()`
   * would leave only the last target in the stack. */
  CurvePatchCommitStep step;
  struct FaceSetWrite {
    CurvePatchObjectTarget *target;
    IndexMask face_mask;
    IndexMask node_mask;
    /* `IndexMaskMemory` is a non-movable linear allocator, and the masks above reference it, so
     * each write owns its memory behind a pointer: a Vector<FaceSetWrite> would need to relocate
     * the allocator (and would invalidate the masks' storage while doing so). */
    std::unique_ptr<IndexMaskMemory> memory = std::make_unique<IndexMaskMemory>();
  };
  Vector<std::unique_ptr<FaceSetWrite>> face_set_writes;
  Vector<CurvePatchObjectTarget *> content_targets;

  session.for_each_usable_target([&](CurvePatchObjectTarget &target) {
    CurvePatchTargetState state = session.target_state(target);
    if (!state.effect.commit_has_content(state)) {
      return;
    }
    if (!step.open) {
      undo::push_begin_ex(scene, *target.ob, "Curve Patch");
      step.open = true;
    }
    else {
      undo::push_begin_add_object(*target.ob);
    }
    state.effect.commit_push_nodes(depsgraph, state);
    content_targets.append(&target);
  });

  /* Nothing opened a step: an Image canvas owns its own undo system, and a session that displaced
   * nothing has no state to record. Closing the (non-existent) shared step here would make
   * `wm_operator_finished()` push an empty step -- one dead Ctrl+Z. */
  if (!step.open) {
    return;
  }

  /* Face sets asked for while the relief is still ON the mesh -- every
   * `commit_push_nodes()` above has swapped its snapshot back out, so the displaced positions are
   * current again. Only targets that actually stored content are considered: a face-set write
   * without a matching node push would have no undo data. The OR over every target decides how
   * the shared step is closed. */
  for (CurvePatchObjectTarget *target : content_targets) {
    CurvePatchTargetState state = session.target_state(*target);
    std::unique_ptr<FaceSetWrite> write = std::make_unique<FaceSetWrite>();
    write->target = target;
    if (state.effect.commit_wants_face_set(
            state, *write->memory, write->face_mask, write->node_mask))
    {
      step.face_set_follows = true;
      face_set_writes.append(std::move(write));
    }
  }

  /* Forced into the stack only when a face-set step follows: that step's `push_begin_ex()` would
   * free this one out of `ustack->step_init` (the committing operator carries `OPTYPE_UNDO`, so
   * `wm->op_undo_depth` is non-zero here and a plain parked step is pushed by
   * `wm_operator_finished()` rather than us). Forcing is safe because the step was opened above
   * and no foreign code runs in between, so it is always ours.
   *
   * When no face-set step follows, the step must stay parked instead: `wm_operator_finished()`
   * pushes it for us, whereas an already-pushed step leaves `step_init` empty and makes that call
   * allocate an extra, empty step -- one dead Ctrl+Z before the relief is undone. */
  undo::push_end_all_ex(false, step.face_set_follows);

  if (face_set_writes.is_empty()) {
    return;
  }

  /* One shared face-set step and one shared face set id across every stamped object: the
   * alternative -- per-target ids in per-target steps -- would cost one Ctrl+Z per object. */
  bool face_set_step_open = false;
  for (const std::unique_ptr<FaceSetWrite> &write : face_set_writes) {
    Object &ob = *write->target->ob;
    if (!face_set_step_open) {
      undo::push_begin_ex(scene, ob, "Curve Patch Face Set");
      face_set_step_open = true;
    }
    else {
      undo::push_begin_add_object(ob);
    }
    /* Stored BEFORE the attribute is created (so the step's "before" data is the pre-create
     * state), exactly as the single-object path ordered it. */
    undo::push_nodes(depsgraph, ob, write->node_mask, undo::NodeDataFlag::FaceSet);
    /* Order matters: the attribute has to EXIST before the next available ID is queried. On a
     * mesh that never had face sets, `find_next_available_id()` reads an empty span and answers 1,
     * while `ensure_face_sets_mesh()` then creates every face at 1 -- so querying first would put
     * the whole mesh and this patch in the same set. Creating first makes the answer 2. Same
     * ordering the trim gesture relies on (`sculpt_trim.cc` creates in `gesture_begin`). */
    face_set::create_face_sets_mesh(ob);
  }
  int shared_face_set_id = 0;
  for (const std::unique_ptr<FaceSetWrite> &write : face_set_writes) {
    shared_face_set_id = math::max(shared_face_set_id,
                                   face_set::find_next_available_id(*write->target->ob));
  }
  for (const std::unique_ptr<FaceSetWrite> &write : face_set_writes) {
    CurvePatchTargetState state = session.target_state(*write->target);
    state.effect.commit_face_set(state, shared_face_set_id, write->face_mask, write->node_mask);
  }
  /* Left parked in `ustack->step_init` on purpose: this is the last step of the committing
   * operator, so `wm_operator_finished()` pushes it via the operator's own `OPTYPE_UNDO`.
   * `push_end_all_ex` -- not a per-object `push_end_ex` -- finalizes the FaceSet data of EVERY
   * object added to this shared step. */
  undo::push_end_all_ex(false, false);
}

void curve_patch_finish_commit(bContext &C, CurvePatchSession &session)
{
  curve_patch_finish_commit(*CTX_data_scene(&C), *CTX_data_depsgraph_pointer(&C), session);

  /* Both commit paths issue their own `flush_update_done(..., UpdateType::Position)` right after
   * calling this, and that call is SHARED with every effect -- but only `UpdateType::Image`
   * reaches the `SPACE_IMAGE` loop in `flush_update_done()`, so with an Image editor open beside
   * the viewport a committed canvas would stay stale there until some unrelated event repainted
   * it. The extra, effect-typed flush is issued here rather than by changing the update type at
   * those two shared call sites -- per TARGET, since each target's effect can differ in kind.
   *
   * Issuing both is safe: every `UpdateType::Position`-only step (`store_bounds_orig()`,
   * `fake_neighbors_free()`, `BKE_pbvh_bmesh_after_stroke()`) is skipped by the second one, and
   * everything it does do -- clearing `RV3D_PAINTING`, tagging regions for redraw, and tagging the
   * ID when the mesh has linked duplicates or a non-active 3D region cannot draw from the PBVH --
   * is idempotent. It is also distinct from the `flush_update_step()` a re-stamp ends with, which
   * only arms the interactive paint-redraw path for the duration of the session.
   *
   * Skipped when the target wrote nothing: `all_touched_nodes` gains a bit from the first pass
   * that writes anything, so a set with no bit raised means there is nothing to repaint. */
  session.for_each_usable_target([&](const CurvePatchObjectTarget &target) {
    const UpdateType update_type = target.effect->update_type();
    if (update_type != UpdateType::Position &&
        bits::any_bit_set(target.apply.all_touched_nodes))
    {
      flush_update_done(&C, *target.ob, update_type);
    }
  });
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Session Start
 * \{ */

bool curve_patch_session_publish(Object &ob,
                                 CurvePatchSession &session,
                                 const CurvePatchEffectType effect_type,
                                 PaintModeSettings &paint_mode_settings)
{
  SculptSession &ss = *ob.runtime->sculpt_session;

  /* A fresh session starts with nothing active; the session object may be reused from a previous
   * patch. */
  session.doc.active_point = -1;
  session.reported_frame_cap = false;

  /* Mesh only: the snapshot and `bvhtree_from_mesh_corner_tris_ex` are tied to mesh topology
   * (faces / corner_verts / corner_tris), which CCG does not have. On Grids `surface.ready` stays
   * false, so positions/normals are never shrinkwrapped onto a BVH -- but windowed frames still
   * build off the control curve's own per-point normals (see
   * #curve_patch_build_from_control_curve), so Grids gets the same windowing Mesh does, just
   * without the extra surface snap/refinement. */
  /* Cleared rather than assumed empty: this session object may be reused from a previous patch,
   * and a stale window set left over from a Mesh object would otherwise still be sampled on a
   * Grids one. The snapshot holds a copy of every vertex position plus a BVH, so it is also worth
   * tens of megabytes on a dense object.
   *
   * One snapshot PER PATCH, because the core build reads it off `CurvePatchGeometry` and the
   * sampler reads its normals back the same way. They all describe the same pristine mesh, so this
   * is redundant work -- bounded by the fact that the interactive editor publishes exactly one
   * patch, and only the headless every-spline path pays for more than one. */
  const Mesh *mesh = bke::object::pbvh_get(ob)->type() == bke::pbvh::Type::Mesh ?
                         BKE_object_get_original_mesh(&ob) :
                         nullptr;
  for (CurvePatchItem &item : session.doc.patches) {
    item.geometry.frames.clear();
    item.geometry.surface.clear();
    if (mesh != nullptr) {
      bke::curve_patch_surface_snapshot_build(*mesh, item.geometry.surface);
    }
  }

  /* Chosen BEFORE the session is published, so a refusal never leaves a live session whose every
   * entry point would dereference a null effect. One effect instance per TARGET: a single-object
   * session has exactly one target, and a multi-object session creates one per secondary later
   * (see #curve_patch_begin_editing). */
  std::unique_ptr<CurvePatchEffect> effect = curve_patch_effect_create(effect_type,
                                                                       ob,
                                                                       paint_mode_settings);
  if (!effect) {
    return false;
  }

  /* The PRIMARY target: the document stays where it is (its items ARE this target's view), and
   * the cache the session takes over is the one already published on `ss.cache`. */
  const int64_t target_index = session.targets.append_and_get_index_as();
  CurvePatchObjectTarget &target = session.targets[target_index];
  target.ob = &ob;
  target.cache = ss.cache;
  target.effect = std::move(effect);
  target.is_primary = true;
  target.use_face_set_on_commit = session.use_face_set_on_commit;
  session.owner = &ob;
  session.owns_image_undo_step = effect_type == CurvePatchEffectType::Image;
  session.effect_type = effect_type;

  ss.curve_patch_session = &session;
  ss.free_curve_patch_session = curve_patch_discard_on_session_end;
  curve_patch_session_tag_layer_ui(ob);
  target.apply.element_num = target.effect->element_num(ob);
  target.apply.faces_num = -1;
  target.apply.corners_num = -1;
  if (mesh != nullptr) {
    target.apply.faces_num = mesh->faces_num;
    target.apply.corners_num = mesh->corners_num;
  }
  return true;
}

/* Shared tail of the Curve Patch handoff: freeze brush params, repoint the ViewContext at the
 * session's owned copy, publish the session and stamp the initial preview.
 * `session->doc.patches` must already hold the active item with its control curve fully built
 * (positions, radii, handles); this fills that item's `params`. Used by
 * both the anchor-drag path and the roll-stroke bridge.
 *
 * Returns true when a session was published on the object. The caller is responsible for launching
 * `SCULPT_OT_curve_patch_edit` -- starting a modal from here inverted the layering: the data layer
 * cannot know whether its caller wants an interactive editor at all, which is exactly what a
 * headless apply path needs. */
static bool curve_patch_begin_editing(Object &ob,
                                      const Brush &brush,
                                      const ViewContext &vc,
                                      CurvePatchSession *session,
                                      const float3 &plane_normal,
                                      const float frozen_radius,
                                      PaintModeSettings &paint_mode_settings)
{
  SculptSession &ss = *ob.runtime->sculpt_session;
  StrokeCache &cache = *ss.cache;

  /* Both interactive entry points are reached from `SculptPaintStroke::done()`, and
   * `sculpt_brush_stroke_invoke()` already ran `BKE_sculpt_mask_layers_ensure()` for a Mask brush
   * before the spawning stroke's first dab (`mesh/sculpt.cc`). Ensuring it a second time HERE
   * would be worse than redundant: on Multires without an existing layer that call tags
   * `ID_RECALC_GEOMETRY` and runs `BKE_scene_graph_evaluated_ensure()`, rebuilding `subdiv_ccg`
   * and the Paint BVH underneath the `ss.cache` this function is in the middle of taking over. */
  BLI_assert(brush.sculpt_brush_type != SCULPT_BRUSH_TYPE_MASK ||
             bke::object::pbvh_get(ob)->type() != bke::pbvh::Type::Grids ||
             !ss.subdiv_ccg->masks.is_empty());

  /* `frozen_radius` is the world-space radius the anchor (or roll) stroke measured; the Size
   * slider that produced it is in pixels. Record the ratio so a later Size change converts back to
   * world units, and so absolute brush jitter (also pixels) can be converted the same way.
   * `cache.paint` is the same `Paint *` the stroke's own init
   * (`SculptPaintStroke::stroke_cache_init()`, via `sd.paint`) resolved for this stroke -- the
   * accessor the rest of the curve-patch modal uses for `BKE_brush_alpha_get()`/`brush_strength()`
   * (see `paint_curve_patch_edit.cc`) is `sd.paint` reached through `CTX_data_tool_settings()`,
   * which is not in scope here; `cache.paint` is the equivalent already sitting on the
   * `StrokeCache` this function has. */
  const int brush_size = BKE_brush_size_get(cache.paint, &brush);
  const float radius_per_size = brush_size > 0 ? frozen_radius / float(brush_size) : 0.0f;
  /* Rolled once, then frozen -- see `CurvePatchParams::stamp_seed`. This is the only place a real
   * RNG is touched; everything downstream hashes this seed. */
  RandomNumberGenerator rng = RandomNumberGenerator::from_random_seed();

  /* Initialize params for ALL patches, not just the active one. Each patch gets its own
   * plane_normal fitted to its own curve, AND its own stamp_seed so each spline gets an
   * independent texture distribution (matching the single-spline behavior where the full texture
   * fills the curve length). All patches share the same radius and brush settings. */
  for (CurvePatchItem &item : session->doc.patches) {
    /* `plane_normal` is the caller's own measurement against the surface (the anchor stroke's
     * `sculpt_normal`, or the roll's frozen projection normal). It serves as the fallback for a
     * patch whose curve is still a straight segment and therefore spans no plane of its own --
     * which is every patch at the moment its anchor stroke ends. */
    const float3 patch_plane_normal = curve_patch_plane_normal_from_curve(item.control_curve,
                                                                          plane_normal);
    const uint32_t patch_stamp_seed = rng.get_uint32();
    item.params = curve_patch_params_from_brush(brush,
                                                frozen_radius,
                                                radius_per_size,
                                                patch_plane_normal,
                                                patch_stamp_seed,
                                                brush.curve_patch.swap_axis != 0);
  }

  /* `cache.vc` otherwise still points at the just-finished stroke's own `ViewContext`, torn down
   * together with that stroke's operator. Repoint it at this session's owned copy so every
   * re-stamp's `calc_local_from_screen()` (via `cache->vc`) dereferences valid memory for the
   * whole lifetime of the patch (see `CurvePatchSession::view_context`). */
  session->view_context = vc;
  cache.vc = &session->view_context;

  /* Freeze the anchor brush's Face Set request: `ReliefEffect::face_set_masks()` prefers the live
   * brush so the toggle stays flippable mid-edit, but needs this fallback when no live brush is
   * available at commit time (see `CurvePatchSession::use_face_set_on_commit`). Texture mode
   * implies the request for the same reason as the live OR there. */
  session->use_face_set_on_commit = brush.curve_patch.face_set != 0 ||
                                    face_set::brush_texture_data_mode_is_active(brush);

  /* The brush gate should have refused this brush long before a session was started; refuse
   * defensively rather than publishing a session with no effect. Both callers hand this function
   * ownership of `ss.cache` (see their doc comments), so the bail frees it the same way their own
   * Dynamic Topology refusals do -- #curve_patch_session_publish deliberately frees nothing. */
  const std::optional<CurvePatchEffectType> effect_type = curve_patch_effect_type_for_brush(
      brush, *cache.paint, ob, paint_mode_settings);
  CurvePatchRefusal refusal = CurvePatchRefusal::None;
  if (!effect_type) {
    const bke::pbvh::Tree *pbvh = bke::object::pbvh_get(ob);
    if (pbvh == nullptr || pbvh->type() != bke::pbvh::Type::Mesh) {
      refusal = CurvePatchRefusal::Geometry;
    }
    else if (ELEM(paint_mode_settings.canvas_source,
                  PAINT_CANVAS_SOURCE_MATERIAL,
                  PAINT_CANVAS_SOURCE_IMAGE))
    {
      /* The brush type is fine (it got past `supports_curve_patch`); what failed is the canvas.
       */
      refusal = CurvePatchRefusal::NoImageCanvas;
    }
    else {
      refusal = CurvePatchRefusal::BrushType;
    }
  }
  else if (!curve_patch_session_publish(ob, *session, *effect_type, paint_mode_settings)) {
    refusal = *effect_type == CurvePatchEffectType::Image ? CurvePatchRefusal::NoImageCanvas :
                                                            CurvePatchRefusal::NoAttribute;
  }
  if (refusal != CurvePatchRefusal::None) {
    /* Refusing silently is indistinguishable from the feature not being wired up at all: the
     * stroke just ends and the mesh sits pristine. Name the reason instead -- every branch here
     * is a configuration the user can act on. */
    BKE_report(CTX_wm_reports(vc.C), RPT_WARNING, curve_patch_refusal_message(refusal));
    MEM_delete(session);
    curve_patch_stroke_cache_free(&ss, ss.cache);
    return false;
  }

  /* Secondary targets never come from the anchor stroke (the stroke is narrowed to the clicked
   * object before it starts); they join later through the modal's Shift+drag gesture, which calls
   * #curve_patch_session_add_target. */

  /* Stamp the initial curve right away: neither `curve_patch_edit_invoke()` nor
   * `curve_patch_edit_modal()` re-stamps on its own until the user performs a first edit, so
   * without this the mesh would sit pristine with no visible feedback at all until then. */
  curve_patch_restore_and_restamp(*vc.C, *session);

  /* This re-stamp runs nested inside the just-finishing stroke's `PaintStroke::done()`, which
   * clears `RV3D_PAINTING` the instant this call chain returns -- so the fast paint-redraw path
   * `flush_update_step()` set up is torn down before the viewport redraws. Issue the full
   * finished-stroke redraw (tags every viewport and refreshes bounds independently of
   * `RV3D_PAINTING`) so this first preview reaches the screen immediately -- for every target. */
  for (const CurvePatchObjectTarget &target : session->targets) {
    if (target.ob != nullptr) {
      flush_update_done(vc.C, *target.ob, target.effect->update_type());
    }
  }

  return true;
}

bool curve_patch_start_from_anchor(const Depsgraph &depsgraph,
                                   Object &ob,
                                   Sculpt &sd,
                                   const Brush &brush,
                                   const ViewContext &vc)
{
  SculptSession &ss = *ob.runtime->sculpt_session;
  StrokeCache &cache = *ss.cache;

  /* The anchor stroke's last step already stamped one dab onto the real mesh at the release
   * location. `ReliefEffect::orig_positions_` below only snapshots a vertex's
   * position the first time THIS patch's own re-stamp touches it, so if that vertex is still
   * displaced by the anchor dab right now, the patch would adopt the displaced position as
   * "original" and could never restore past it. Restore the mesh to its pristine
   * pre-stroke state before anything else touches it, while no `curve_patch_session` is published
   * anywhere yet (see the matching branch in `restore_from_undo_step_if_necessary()`,
   * `mesh/sculpt.cc`).
   * This has to happen before the handoff aborts the stroke's undo transaction: the restore reads
   * the transaction's per-node data. */
  if (ss.cache != nullptr) {
    restore_from_undo_step_if_necessary(depsgraph, sd, ob);
  }

  /* Dynamic Topology has no stable per-vertex index across recomputes (`BMVert`s themselves are
   * created/destroyed as topology changes), which `ReliefEffect::orig_positions_` and the
   * relief re-stamp in `ReliefEffect::apply_pass()` both depend on. Refuse rather than
   * crashing deep inside the first re-stamp -- mirrors the "refuse + `BKE_report`" idiom already
   * used for the 2-point-minimum case in `paint_curve_patch_edit.cc`. The anchor dab is already
   * undone by `restore_from_undo_step_if_necessary()` above, so bailing here leaves the mesh as if
   * the anchor stroke never happened; `ss.cache` ownership was handed to this function by the
   * caller (see this function's own doc comment), so it must be freed here too. */
  if (bke::object::pbvh_get(ob)->type() == bke::pbvh::Type::BMesh) {
    BKE_report(CTX_wm_reports(vc.C), RPT_WARNING, "Curve Patch does not support Dynamic Topology");
    curve_patch_stroke_cache_free(&ss, ss.cache);
    return false;
  }

  auto *session = MEM_new<CurvePatchSession>(__func__);

  /* The stroke's own measurement, handed to #curve_patch_begin_editing as the plane fallback for
   * patches whose curve is a straight segment. */
  const float3 plane_normal = cache.sculpt_normal;
  /* Only an object-space paint curve can be adopted as a control curve. A screen-space one
   * (`use_3d_space == false`, as left behind by a legacy file or by a Curve stroke drawn in the
   * Image Editor) stores region PIXELS, and the control-curve build would read those as
   * object-space coordinates -- placing the patch far outside the mesh, always in the same shape,
   * regardless of where the anchor stroke landed. Such a curve cannot describe where the user
   * stroked, so fall through to the anchor seed below exactly as if the brush had no paint curve
   * at all. */
  const PaintCurve *paint_curve = brush.paint_curve;
  if (paint_curve != nullptr && paint_curve->use_3d_space) {
    const int curves_num = paint_curve->geometry.wrap().curves_num();
    for (int i = 0; i < curves_num; i++) {
      bke::CurvesGeometry control_curve = ED_paintcurve_control_curve_for_patch(*paint_curve, i);
      if (control_curve.points_num() >= 2) {
        CurvePatchItem item;
        item.source_curve_index = i;
        item.control_curve = std::move(control_curve);
        session->doc.patches.append(std::move(item));
      }
    }

    if (!session->doc.patches.is_empty()) {
      /* Keep the active patch synced with the source PaintCurve spline. The patch list
       * intentionally excludes splines with fewer than two points, so its index is not the source
       * spline index. */
      session->doc.active_patch = curve_patch_index_for_source_curve(session->doc,
                                                                     paint_curve->active_curve);
      if (session->doc.active_patch < 0) {
        session->doc.active_patch = 0;
      }
      /* No plane is fitted here: #curve_patch_begin_editing fits one PER patch, and overwriting
       * `plane_normal` with the active patch's fit would only replace the stroke's measured
       * normal -- the fallback every straight-segment patch depends on -- with a value the loop
       * recomputes anyway. */
    }
  }

  if (session->doc.patches.is_empty()) {
    session->doc.patches.resize(1);
    session->doc.active_patch = 0;
    /* The anchor click-to-release screen distance is often just a handful of pixels -- or zero,
     * for a plain click -- which used to seed a control curve far too short to be a useful
     * starting shape, and its direction (the raw drag vector) did not match the brush's texture
     * Angle at all. Instead orient the starting segment along the brush texture Angle
     * (`MTex::rot`) and always span exactly one brush diameter along it, so every anchor stroke
     * starts from a usable, editable two-point curve that lines up with the angle the user set in
     * the brush's texture settings.
     *
     * `MTex::rot` is a screen-space rotation, so convert it into an in-plane object-space
     * direction the same way the brush's own `calc_brush_local_mat()` does: build a screen-space
     * unit vector at the angle, unproject it to a world-space delta at the anchor's depth, rotate
     * that into object space, then flatten it into the anchor plane.
     *
     * The extra -90 degrees aligns the curve with the brush texture's own orientation: `MTex::rot`
     * defines the texture's X (transverse) axis, whereas the curve runs along the strip's LENGTH,
     * which is that axis rotated a quarter turn (matching `calc_brush_local_mat()`'s motion axis
     * being the 90-degree rotation of `[cos(rot), sin(rot)]`). */
    const float angle = brush.mtex.rot + float(M_PI_2);
    const float screen_dir[2] = {std::cos(angle), std::sin(angle)};
    const float3 loc_world = math::transform_point(ob.object_to_world(), cache.initial_location);
    const float zfac = ED_view3d_calc_zfac(vc.rv3d, loc_world);
    float3 dir_world;
    ED_view3d_win_to_delta(vc.region, screen_dir, zfac, dir_world);
    float3 direction = math::transform_direction(ob.world_to_object(), dir_world);
    direction -= cache.sculpt_normal * math::dot(direction, cache.sculpt_normal);
    if (math::length_squared(direction) > 1e-12f) {
      direction = math::normalize(direction);
    }
    else {
      /* The angle direction happened to point straight along the surface normal (a near-edge-on
       * view): fall back to any in-plane direction so the curve is still usable. */
      direction = math::normalize(math::cross(cache.sculpt_normal, cache.view_normal));
      if (math::length_squared(direction) < 1e-12f) {
        direction = float3(1.0f, 0.0f, 0.0f);
      }
    }
    /* `std::array`, not a raw C array: `blender::Span` has no constructor for the latter. */
    const std::array<float3, 2> anchor_positions = {
        cache.initial_location - direction * cache.initial_radius,
        cache.initial_location + direction * cache.initial_radius};
    const std::array<float, 2> anchor_radii = {1.0f, 1.0f};
    session->doc.patches[0].control_curve = curve_patch_control_curve_from_points(
        anchor_positions, anchor_radii, /*cyclic=*/false);
  }

  ToolSettings *tool_settings = CTX_data_tool_settings(vc.C);
  return curve_patch_begin_editing(ob,
                                   brush,
                                   vc,
                                   session,
                                   plane_normal,
                                   cache.initial_radius,
                                   tool_settings->paint_mode);
}

CurvePatchSession *curve_patch_start_from_layer(
    bContext &C,
    Object &ob,
    Sculpt &sd,
    const FunctionRef<void(CurvePatchDocument &)> publish_document,
    const ViewContext &vc,
    const FunctionRef<void(Span<int>)> prepare_canvas,
    const bool curve_only,
    const bool stamp_textures_disabled)
{
  if (ob.runtime->sculpt_session == nullptr) {
    BKE_report(CTX_wm_reports(&C), RPT_WARNING, "Curve Patch: the object has no Sculpt session");
    return nullptr;
  }
  SculptSession &ss = *ob.runtime->sculpt_session;
  if (ss.curve_patch_session != nullptr) {
    return nullptr;
  }
  const bke::pbvh::Tree *pbvh = bke::object::pbvh_get(ob);
  if (pbvh == nullptr) {
    BKE_report(CTX_wm_reports(&C),
               RPT_WARNING,
               "Curve Patch: the sculpt data is not ready yet; try again");
    return nullptr;
  }
  if (pbvh->type() == bke::pbvh::Type::BMesh) {
    BKE_report(CTX_wm_reports(&C), RPT_WARNING, "Curve Patch does not support Dynamic Topology");
    return nullptr;
  }
  Brush *brush = BKE_paint_brush(&sd.paint);
  if (brush == nullptr) {
    BKE_report(CTX_wm_reports(&C), RPT_ERROR, "Curve Patch: no active brush");
    return nullptr;
  }
  /* No stroke took the measurements `brush_strength()` multiplies by: `overlap_factor` stays 0 and
   * every texel of the patch gets a strength of zero -- "painted" with no coverage and no
   * diagnostic. The headless apply makes the same call before its own re-stamp. Also builds the
   * brush's lazy pressure curves. */
  curve_patch_prepare_brush_for_headless(sd.paint, *brush);

  CurvePatchSession *session = MEM_new<CurvePatchSession>(__func__);
  session->is_bend_curve_only = curve_only;
  session->stamp_textures_disabled = stamp_textures_disabled;
  /* The document is the one \a publish_document fills: the owned container's items for the vector
   * source (frozen parameters straight from DNA), the curve object's evaluated splines for the
   * object source. A publish drops the curves it cannot use; what remains must stamp. */
  publish_document(session->doc);
  if (session->doc.patches.is_empty() ||
      std::none_of(session->doc.patches.begin(),
                   session->doc.patches.end(),
                   [](const CurvePatchItem &item) {
                     return !item.params.hidden && item.control_curve.points_num() >= 2;
                   }))
  {
    BKE_report(
        CTX_wm_reports(&C), RPT_WARNING, "Curve Patch layer has no usable control curve yet");
    MEM_delete(session);
    return nullptr;
  }
  session->doc.active_patch = std::clamp(session->doc.active_patch,
                                         0,
                                         std::max<int>(session->doc.patches.size() - 1, 0));

  ToolSettings *tool_settings = CTX_data_tool_settings(&C);
  PaintModeSettings &paint_mode_settings = tool_settings->paint_mode;

  /* A Stack Layers Curve Patch always writes the row's material channel maps; it must not fall
   * through to a vertex-color or relief target because of the brush type or the current canvas.
   * The caller creates the row's channel map before this (so the image targets exist) and sets the
   * Material canvas. */
  if (!bke::brush::supports_curve_patch(*brush)) {
    BKE_report(CTX_wm_reports(&C),
               RPT_WARNING,
               curve_patch_refusal_message(CurvePatchRefusal::BrushType));
    MEM_delete(session);
    return nullptr;
  }
  const bool mask_stroke =
      BKE_paint_layers_target_mode(&paint_mode_settings) == PaintLayersTargetMode::Mask;
  const Vector<PaintMaterialImageTarget> image_targets =
      mask_stroke ?
          BKE_paint_material_mask_image_targets_get(ob, paint_mode_settings) :
          BKE_paint_material_image_targets_get(ob,
                                               paint_mode_settings,
                                               brush->material_paint,
                                               sd.paint.visible_material_channels);
  if (image_targets.is_empty()) {
    BKE_report(CTX_wm_reports(&C),
               RPT_WARNING,
               curve_patch_refusal_message(CurvePatchRefusal::NoImageCanvas));
    MEM_delete(session);
    return nullptr;
  }
  const CurvePatchEffectType effect_type = CurvePatchEffectType::Image;

  /* The stand-in cache of a session that started outside a stroke, seeded from the active patch's
   * frozen parameters exactly as the headless apply does. The re-stamp below overwrites location
   * and radius with the curve's own encompassing sphere. */
  ss.cache = MEM_new<StrokeCache>(__func__);
  const CurvePatchApplyInput input;
  curve_patch_apply_cache_init(*ss.cache,
                               ob,
                               sd,
                               *brush,
                               paint_mode_settings,
                               session->doc.patches[session->doc.active_patch].params,
                               effect_type,
                               input);
  session->view_context = vc;
  ss.cache->vc = &session->view_context;

  if (!curve_patch_session_publish(ob, *session, effect_type, paint_mode_settings)) {
    BKE_report(
        CTX_wm_reports(&C), RPT_WARNING, "Curve Patch: this object cannot carry the effect");
    MEM_delete(session);
    curve_patch_stroke_cache_free(&ss, ss.cache);
    return nullptr;
  }

  /* Published, so a refusal can no longer happen before the first stamp; the effect snapshots the
   * canvas lazily on its first write, which is after this. Only the maps the session writes are
   * reset. */
  {
    Vector<int> channels;
    for (const paint::image::ImagePaintTarget &target : ss.cache->image_paint_targets) {
      if (target.is_material_channel) {
        channels.append(int(target.channel));
      }
    }
    prepare_canvas(channels);
  }

  /* Nothing opened a stroke transaction, so the effect's undo hook runs before the only re-stamp
   * -- the same order the headless apply uses. */
  session->effect().session_undo_begin();
  curve_patch_restore_and_restamp(C, *session);
  if (!session->has_valid_target()) {
    /* The target check failed (a stale mesh); publishing would leave a session that cannot
     * restore. Tear down the same way a refused publish does. */
    curve_patch_session_free(ob);
    return nullptr;
  }
  return session;
}

bool roll_start_curve_patch_from_stroke(const Depsgraph &depsgraph,
                                        Object &ob,
                                        Sculpt & /*sd*/,
                                        const Brush &brush,
                                        const ViewContext &vc,
                                        const Span<float3> control_positions,
                                        const Span<float> control_radii,
                                        const float3 &plane_normal)
{
  BLI_assert(control_positions.size() == control_radii.size());
  SculptSession &ss = *ob.runtime->sculpt_session;

  /* Dynamic Topology has no stable per-vertex index for `ReliefEffect::orig_positions_`; refuse
   * (mirrors `curve_patch_start_from_anchor()`). Ownership of `ss.cache` was handed to us by the
   * caller, so free it here on every bail path. Checked before the restore below so an unsupported
   * object is left untouched. */
  if (bke::object::pbvh_get(ob)->type() == bke::pbvh::Type::BMesh) {
    BKE_report(CTX_wm_reports(vc.C), RPT_WARNING, "Curve Patch does not support Dynamic Topology");
    curve_patch_stroke_cache_free(&ss, ss.cache);
    return false;
  }

  if (control_positions.size() < 2) {
    curve_patch_stroke_cache_free(&ss, ss.cache);
    return false;
  }

  /* Undo the entire live roll stroke back to pristine so the Curve Patch re-stamp starts from a
   * clean baseline -- the effect's snapshot must not capture what the roll already wrote. Unlike
   * Curve Patch's single anchor dab, roll is an additive multi-dab stroke, so the FULL restore is
   * needed, not the per-dab `restore_from_undo_step_if_necessary()` which does nothing for the
   * roll stroke method.
   *
   * Dispatched by target, exactly as the internal per-brush `restore_from_undo_step()` does
   * (`mesh/sculpt.cc`): the anchor entry point reaches that dispatcher through
   * `restore_from_undo_step_if_necessary()`, but this bridge calls the primitives directly and so
   * has to make the same choice itself. Reverting positions for a Mask brush would revert nothing
   * and leave the roll's painted mask baked into `MaskEffect`'s snapshot as if it were the
   * pre-patch original -- permanently, since neither Esc nor a curve edit would take it back. */
  if (brush.sculpt_brush_type == SCULPT_BRUSH_TYPE_MASK) {
    undo::restore_mask_from_undo_step(ob);
  }
  else {
    undo::restore_position_from_undo_step(depsgraph, ob);
    bke::pbvh::update_normals(depsgraph, ob, *bke::object::pbvh_get(ob));
  }

  auto *session = MEM_new<CurvePatchSession>(__func__);
  session->doc.patches.resize(1);
  session->doc.active_patch = 0;
  session->doc.patches[0].control_curve = curve_patch_control_curve_from_points(
      control_positions, control_radii, /*cyclic=*/false);

  const StrokeCache &cache = *ss.cache;

  /* Fall back to the stroke's surface/view normal if the roll never froze a projection normal
   * (a stroke too short to paint a single deferred dab). Curve Patch needs a unit plane normal for
   * its lateral decomposition. */
  float3 plane = plane_normal;
  if (math::length_squared(plane) < 1e-8f) {
    plane = (math::length_squared(cache.sculpt_normal) > 1e-8f) ? cache.sculpt_normal :
                                                                  cache.view_normal;
  }
  ToolSettings *tool_settings = CTX_data_tool_settings(vc.C);
  /* The roll bridge stays single-object: its handoff edits one contour on one mesh. */
  return curve_patch_begin_editing(ob,
                                   brush,
                                   vc,
                                   session,
                                   math::normalize(plane),
                                   cache.initial_radius,
                                   tool_settings->paint_mode);
}

/** \} */

}  // namespace blender::ed::sculpt_paint

namespace blender {

/* -------------------------------------------------------------------- */
/** \name Public Read-Only View of a Running Session
 *
 * Declared in `ED_curve_patch.hh`. The handle is a forward-declared `CurvePatchSession *` so RNA
 * and transform can hold a typed pointer without this module's private header. Every accessor
 * tolerates null.
 * \{ */

const ed::sculpt_paint::CurvePatchSession *ED_curve_patch_session_get(const Object &ob)
{
  const SculptSession *ss = ob.runtime ? ob.runtime->sculpt_session : nullptr;
  return ss != nullptr ? ss->curve_patch_session : nullptr;
}

bool ED_curve_patch_session_is_alive(const Object &ob,
                                     const ed::sculpt_paint::CurvePatchSession *session)
{
  /* The session lives on the object's SculptSession and is destroyed with the modal edit it was
   * handed out for, while a Python reference to it outlives both. Pointer identity against the
   * session currently published on the object is the liveness test: no session on \a ob, or a new
   * one replacing the old, both read as dead. The stale pointer is never dereferenced here. */
  return session != nullptr && ED_curve_patch_session_get(ob) == session;
}

/* Every accessor below reports the ACTIVE patch, which is what a script asking "the running Curve
 * Patch" means: the one the modal editor is acting on. Null when the session is half-built and has
 * no active patch yet. */
static const ed::sculpt_paint::CurvePatchItem *active_item_from_session(
    const ed::sculpt_paint::CurvePatchSession *session)
{
  if (session == nullptr || !session->has_active_item()) {
    return nullptr;
  }
  return &session->active_item();
}

int ED_curve_patch_session_point_num(const ed::sculpt_paint::CurvePatchSession *session)
{
  const ed::sculpt_paint::CurvePatchItem *item = active_item_from_session(session);
  return item != nullptr ? item->control_curve.points_num() : 0;
}

int ED_curve_patch_session_active_point(const ed::sculpt_paint::CurvePatchSession *session)
{
  const ed::sculpt_paint::CurvePatchItem *item = active_item_from_session(session);
  if (item == nullptr) {
    return -1;
  }
  /* Validated here rather than trusted: the index outlives the modal that set it, and is only
   * reset when a session ends or a new control curve is built. */
  const int point_num = item->control_curve.points_num();
  return session->doc.active_point < point_num ? session->doc.active_point : -1;
}

bool ED_curve_patch_session_is_cyclic(const ed::sculpt_paint::CurvePatchSession *session)
{
  const ed::sculpt_paint::CurvePatchItem *item = active_item_from_session(session);
  if (item == nullptr || item->control_curve.curves_num() == 0) {
    return false;
  }
  return item->control_curve.cyclic()[0];
}

float ED_curve_patch_session_radius(const ed::sculpt_paint::CurvePatchSession *session)
{
  const ed::sculpt_paint::CurvePatchItem *item = active_item_from_session(session);
  return item != nullptr ? item->params.radius : 0.0f;
}

float ED_curve_patch_session_active_point_opacity(
    const ed::sculpt_paint::CurvePatchSession *session)
{
  const ed::sculpt_paint::CurvePatchItem *item = active_item_from_session(session);
  if (item == nullptr) {
    return 1.0f;
  }
  const int point = ED_curve_patch_session_active_point(session);
  if (point < 0) {
    return 1.0f;
  }
  return paintcurve_geom_opacity_get(item->control_curve, point);
}

float ED_curve_patch_session_active_point_opacity_falloff(
    const ed::sculpt_paint::CurvePatchSession *session)
{
  const ed::sculpt_paint::CurvePatchItem *item = active_item_from_session(session);
  if (item == nullptr) {
    return 1.0f;
  }
  const int point = ED_curve_patch_session_active_point(session);
  if (point < 0) {
    return 1.0f;
  }
  return paintcurve_geom_opacity_falloff_get(item->control_curve, point);
}

int ED_curve_patch_session_stamp_num(const ed::sculpt_paint::CurvePatchSession *session)
{
  const ed::sculpt_paint::CurvePatchItem *item = active_item_from_session(session);
  return item != nullptr ? int(item->geometry.stamps.size()) : 0;
}

Span<float3> ED_curve_patch_session_positions(const ed::sculpt_paint::CurvePatchSession *session)
{
  const ed::sculpt_paint::CurvePatchItem *item = active_item_from_session(session);
  return item != nullptr ? item->control_curve.positions() : Span<float3>();
}

/** Whether \a session was entered from an effect whose Space is 2D: its curves are canvas UV (or
 * about to become so), never object-space curves the 3D Viewport may draw. */
static bool curve_patch_session_row_is_2d(const ed::sculpt_paint::CurvePatchSession &session)
{
  if (session.layer_material == nullptr) {
    return false;
  }
  const MaterialPaintLayer *row = BKE_paint_layers_find(*session.layer_material,
                                                        session.layer_row_marker);
  return row != nullptr && row->curve_patch != nullptr &&
         ed::sculpt_paint::curve_patch_layer_row_space(*row) == MA_CURVE_PATCH_SPACE_2D;
}

void ED_curve_patch_overlay_data_get(const ed::sculpt_paint::CurvePatchSession *session,
                                     CurvePatchOverlayData &r_data)
{
  r_data.splines.clear();
  r_data.owned_splines.clear();
  r_data.active_index = -1;
  if (session == nullptr || curve_patch_session_row_is_2d(*session)) {
    return;
  }
  if (session->has_active_item() && ed::sculpt_paint::curve_patch_layer_solo(*session)) {
    /* Solo: the curves that are not selected are neither drawn nor pickable. */
    r_data.splines.append(&session->doc.active_item().control_curve);
    r_data.active_index = 0;
    return;
  }
  r_data.splines.reserve(session->doc.patches.size());
  for (const ed::sculpt_paint::CurvePatchItem &item : session->doc.patches) {
    r_data.splines.append(&item.control_curve);
  }
  if (session->has_active_item()) {
    r_data.active_index = session->doc.active_patch;
  }
}

void ED_curve_patch_overlay_data_get(const Object *ob, CurvePatchOverlayData &r_data)
{
  ED_curve_patch_overlay_data_get(ob ? ED_curve_patch_session_get(*ob) : nullptr, r_data);
}

Object *ED_curve_patch_session_owner(const ed::sculpt_paint::CurvePatchSession *session)
{
  return session != nullptr ? session->owner : nullptr;
}

void ED_curve_patch_overlay_data_get_target(const Object *ob, CurvePatchOverlayData &r_data)
{
  r_data.splines.clear();
  r_data.owned_splines.clear();
  r_data.active_index = -1;
  if (ob == nullptr || ob->runtime == nullptr || ob->runtime->sculpt_session == nullptr ||
      ob->runtime->sculpt_session->curve_patch_session == nullptr)
  {
    return;
  }
  const ed::sculpt_paint::CurvePatchSession &session =
      *ob->runtime->sculpt_session->curve_patch_session;
  if (!session.has_active_item()) {
    return;
  }
  /* The overlay hands in the object of an evaluated view context, whose pointer is never one a
   * target registered (targets hold the original objects). */
  const Object *ob_orig = DEG_get_original(ob);
  const ed::sculpt_paint::CurvePatchObjectTarget *target = session.target_for(*ob_orig);
  if (target == nullptr || target->is_primary) {
    /* The owner draws the document itself, exactly as the session-level accessor does. */
    ED_curve_patch_overlay_data_get(&session, r_data);
    return;
  }
  /* A secondary draws ITS OWN mirror of the document: the same curves carried into this object's
   * local space (rebuilt on every restamp, whether or not the target is in reach, so the overlay
   * always has something to draw). Index-parallel to the document, so the active index matches. */
  r_data.splines.reserve(target->mirror_items.size());
  for (const ed::sculpt_paint::CurvePatchItem &item : target->mirror_items) {
    r_data.splines.append(&item.control_curve);
  }
  r_data.active_index = session.doc.active_patch;
}

void ED_curve_patch_overlay_data_get_stack(const Object *ob,
                                           const Depsgraph *depsgraph,
                                           CurvePatchOverlayData &r_data)
{
  r_data.splines.clear();
  r_data.owned_splines.clear();
  r_data.active_index = -1;
  /* The curves are a tool of Sculpt Mode; the overlay has no business drawing them elsewhere. */
  if (ob == nullptr || (ob->mode & OB_MODE_SCULPT) == 0) {
    return;
  }
  /* The material the sculpt paint session works on: the object's active slot, the same resolution
   * a stroke's material-paint target takes. */
  const Material *ma = BKE_object_material_get(const_cast<Object *>(ob), ob->actcol);
  if (ma == nullptr) {
    return;
  }
  const MaterialPaintLayer *row = BKE_paint_layers_active_curve_patch_row_get(
      const_cast<Material &>(*ma));
  if (row == nullptr || row->source != MA_PAINT_LAYER_SOURCE_CURVE_PATCH ||
      row->curve_patch == nullptr)
  {
    return;
  }
  /* A switched-off effect is not a paint target and hides nothing: its curves (and the handles
   * over them) stay off, the same rule #BKE_paint_layers_target_is_live gives the stroke. */
  if ((row->flag & MA_PAINT_LAYER_ENABLED) == 0) {
    return;
  }
  /* The curves of a 2D Space effect are canvas UV, not object space: drawn here they would read
   * as world positions. */
  if (ed::sculpt_paint::curve_patch_layer_row_space(*row) != MA_CURVE_PATCH_SPACE_3D) {
    return;
  }
  if (row->curve_patch->vectors == nullptr) {
    return;
  }
  const PaintVector &pv = *row->curve_patch->vectors;
  const bool solo = (pv.flag & PAINT_VECTOR_SHOW_ALL_CURVES) == 0;
  r_data.splines.reserve(pv.items_num);
  r_data.owned_splines.reserve(pv.items_num);
  int curve_index = 0;
  int active_curve = 0;
  for (const int i : IndexRange(pv.items_num)) {
    const PaintVectorItem &item = pv.items[i];
    if (item.type != PAINT_VECTOR_ITEM_CURVE_PATCH || (solo && i != pv.active_item)) {
      continue;
    }
    /* A curve that names an external Curves object draws that object's spline through the ONE
     * conversion the mode has (the evaluated copy, mapped into the painted object's space), so the
     * overlay shows what the stamp reads. A live session draws its own document instead, through
     * #ED_curve_patch_overlay_data_get. The copies live in \a r_data, which the overlay reuses
     * across redraws; the reserve keeps the pointers into it stable. */
    if (item.curve_object != nullptr) {
      bke::CurvesGeometry object_curve;
      if (ed::sculpt_paint::curve_patch_item_object_curve(item, *ob, depsgraph, object_curve)) {
        r_data.owned_splines.append(std::move(object_curve));
        r_data.splines.append(&r_data.owned_splines.last());
        if (i == pv.active_item) {
          active_curve = curve_index;
        }
        curve_index++;
        continue;
      }
    }
    r_data.splines.append(&item.curve_patch_geometry.wrap());
    if (i == pv.active_item) {
      active_curve = curve_index;
    }
    curve_index++;
  }
  if (!r_data.splines.is_empty()) {
    r_data.active_index = active_curve;
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Public Mutable Access for Transform and RNA
 *
 * Lets `editors/transform` (`transform_convert_curve_patch.cc`) drag a live Curve Patch's active
 * point via `transform.translate/rotate/resize`, and the RNA `CurvePatchSession.point_*` methods
 * mutate the patch from a script, without depending on this module's private header the way the
 * modal editor itself does.
 * \{ */

static ed::sculpt_paint::CurvePatchSession *mutable_session_from_object(Object &ob)
{
  SculptSession *ss = ob.runtime ? ob.runtime->sculpt_session : nullptr;
  return ss != nullptr ? ss->curve_patch_session : nullptr;
}

/** Null when there is no running session or no valid active point -- the two conditions every
 * function below tolerates by returning false/doing nothing. */
static ed::sculpt_paint::CurvePatchItem *active_item_with_valid_point(Object &ob)
{
  ed::sculpt_paint::CurvePatchSession *patch = mutable_session_from_object(ob);
  if (patch == nullptr || !patch->has_active_item()) {
    return nullptr;
  }
  ed::sculpt_paint::CurvePatchItem &item = patch->active_item();
  const int point_num = item.control_curve.points_num();
  if (patch->doc.active_point < 0 || patch->doc.active_point >= point_num) {
    return nullptr;
  }
  return &item;
}

bool ED_curve_patch_session_active_point_opacity_set(Object &ob, const float opacity)
{
  ed::sculpt_paint::CurvePatchItem *item = active_item_with_valid_point(ob);
  ed::sculpt_paint::CurvePatchSession *patch = mutable_session_from_object(ob);
  if (item == nullptr || patch == nullptr) {
    return false;
  }
  paintcurve_geom_opacity_set(item->control_curve, patch->doc.active_point, opacity);
  patch->rna_look_changed = true;
  return true;
}

bool ED_curve_patch_session_active_point_opacity_falloff_set(Object &ob, const float falloff)
{
  ed::sculpt_paint::CurvePatchItem *item = active_item_with_valid_point(ob);
  ed::sculpt_paint::CurvePatchSession *patch = mutable_session_from_object(ob);
  if (item == nullptr || patch == nullptr) {
    return false;
  }
  paintcurve_geom_opacity_falloff_set(item->control_curve, patch->doc.active_point, falloff);
  patch->rna_look_changed = true;
  return true;
}

bool ED_curve_patch_session_active_point_handle_get(Object &ob,
                                                    const int handle_index,
                                                    float r_co[3])
{
  ed::sculpt_paint::CurvePatchItem *item = active_item_with_valid_point(ob);
  if (item == nullptr) {
    return false;
  }
  const ed::sculpt_paint::CurvePatchSession &patch =
      *ob.runtime->sculpt_session->curve_patch_session;
  const float3 &co = paintcurve_geom_co(item->control_curve, patch.doc.active_point, handle_index);
  r_co[0] = co.x;
  r_co[1] = co.y;
  r_co[2] = co.z;
  return true;
}

bool ED_curve_patch_session_active_point_handle_set(Object &ob,
                                                    const int handle_index,
                                                    const float co[3])
{
  ed::sculpt_paint::CurvePatchItem *item = active_item_with_valid_point(ob);
  if (item == nullptr) {
    return false;
  }
  const ed::sculpt_paint::CurvePatchSession &patch =
      *ob.runtime->sculpt_session->curve_patch_session;
  paintcurve_geom_co(item->control_curve, patch.doc.active_point, handle_index) = float3(
      co[0], co[1], co[2]);
  item->control_curve.tag_positions_changed();
  return true;
}

/** The session + active patch gate every point mutation below shares. */
static ed::sculpt_paint::CurvePatchSession *session_with_active_item(Object &ob)
{
  ed::sculpt_paint::CurvePatchSession *patch = mutable_session_from_object(ob);
  if (patch == nullptr || !patch->has_active_item()) {
    return nullptr;
  }
  return patch;
}

/** The write the single-point and the batch point_set share: move one point of the session's
 * active patch, position plus stamp-size radius (the paint-curve convention, 1.0 = full brush
 * size). No undo push, no re-stamp -- the callers apply both through their flags. False when \a
 * index names no point. */
static bool curve_patch_session_point_write(ed::sculpt_paint::CurvePatchSession &patch,
                                            const int index,
                                            const float position[3],
                                            const float radius)
{
  bke::CurvesGeometry &geom = patch.active_item().control_curve;
  if (index < 0 || index >= geom.points_num()) {
    return false;
  }
  /* The pivot write is what a live G-move does (#ED_curve_patch_session_active_point_handle_set
   * with handle 1): the handles stay where they are, so the curve reshapes through the point. */
  paintcurve_geom_co(geom, index, 1) = float3(position[0], position[1], position[2]);
  /* The paint-curve radius materializer, so a single-point edit on a curve without a `radius`
   * attribute does not silently turn every OTHER point into the hair-curve 0.01 default. */
  paintcurve_geom_radius_for_write(geom)[index] = max_ff(radius, 0.0f);
  geom.tag_positions_changed();
  return true;
}

/** The tail every point mutation below shares. The RNA layer owns both decisions -- it passes its
 * `record_undo` / `restamp` arguments straight through -- so the flags say whether the edit
 * becomes a session undo step and whether the live patch is re-stamped now; the viewport notifier
 * stays the RNA wrapper's own. */
static void curve_patch_session_after_mutation(bContext &C,
                                               ed::sculpt_paint::CurvePatchSession &patch,
                                               const bool restamp,
                                               const bool record_undo)
{
  if (record_undo) {
    ed::sculpt_paint::curve_patch_undo_push(patch);
  }
  if (restamp) {
    ed::sculpt_paint::curve_patch_restore_and_restamp(C, patch);
  }
}

bool ED_curve_patch_session_point_set(bContext &C,
                                      Object &ob,
                                      const int index,
                                      const float position[3],
                                      const float radius,
                                      const bool restamp,
                                      const bool record_undo)
{
  ed::sculpt_paint::CurvePatchSession *patch = session_with_active_item(ob);
  if (patch == nullptr) {
    return false;
  }
  if (!curve_patch_session_point_write(*patch, index, position, radius)) {
    return false;
  }
  curve_patch_session_after_mutation(C, *patch, restamp, record_undo);
  return true;
}

int ED_curve_patch_session_point_insert(bContext &C,
                                        Object &ob,
                                        const int index,
                                        const float position[3],
                                        const float radius,
                                        const bool restamp,
                                        const bool record_undo)
{
  ed::sculpt_paint::CurvePatchSession *patch = session_with_active_item(ob);
  if (patch == nullptr) {
    return -1;
  }
  bke::CurvesGeometry &geom = patch->active_item().control_curve;
  if (!paintcurve_geometry_is_valid(geom)) {
    return -1;
  }
  /* Out of range appends. Resolve the insert position before the call so the document's point
   * cursors can follow the shift it makes. */
  const int old_total = geom.points_num();
  const int insert_index = (index < 0 || index >= old_total) ? old_total : index;
  /* The owner spline uses the half-open ranges #paintcurve_curve_of_point_from_geometry answers
   * with: a boundary index belongs to the later spline, one past the last point appends to the
   * last spline. */
  int owner_curve = geom.curves_num() - 1;
  const OffsetIndices<int> points_by_curve = geom.points_by_curve();
  for (const int ci : geom.curves_range()) {
    if (insert_index < points_by_curve[ci].one_after_last()) {
      owner_curve = ci;
      break;
    }
  }

  /* The geometry mutation itself is the shared insert primitive; only the owner resolution above
   * and the document-cursor sync below are this layer's own. The stable stamp seed follows
   * `restamp`: a caller applying many mutations with restamp disabled materializes it once up
   * front instead. */
  PaintCurvePointInsertParams params;
  params.owner_curve = owner_curve;
  params.global_index = insert_index;
  params.position = float3(position);
  params.radius = max_ff(radius, 0.0f);
  /* The junction rule and the stamp interpolation are spline-local: a point inserted at the start
   * of a spline has no PREVIOUS neighbor (the previous spline's last point is not adjacent to it),
   * and one appended at the end has no next one. Passing flat-storage neighbors here would let a
   * prepend re-type the previous spline's last handle and inherit its stamp values across the
   * gap. */
  const IndexRange owner_range = points_by_curve[owner_curve];
  const bool at_owner_start = insert_index == owner_range.start();
  const bool at_owner_end = insert_index == owner_range.one_after_last();
  params.prev_point_index = at_owner_start ? -1 : insert_index - 1;
  params.next_point_index = at_owner_end ? -1 : insert_index;
  params.prev_junction = at_owner_start ? PaintCurveJunctionMode::None :
                                          PaintCurveJunctionMode::AlignedOrFree;
  params.next_junction = at_owner_end ? PaintCurveJunctionMode::None :
                                        PaintCurveJunctionMode::AlignedOrFree;
  params.stamp_seed_ensure = restamp;
  const int placed_index = paintcurve_geometry_insert_point_at(geom, params);
  if (placed_index < 0) {
    return -1;
  }

  /* The insertion shifted every point from the insert position up: a cursor at or past it names
   * the moved point now. When no point was active, the newly inserted one becomes the active
   * point -- the lead decision for this path, matching the modal's "the fresh point is the one
   * you keep editing" semantics. The texture-pick cursor only follows the shift: -1 means
   * "nothing targeted", and aiming the browse flow at the new point is not an insert's decision
   * to make (its flow re-validates the pick against the point count anyway). */
  if (patch->doc.active_point < 0) {
    patch->doc.active_point = insert_index;
  }
  else if (patch->doc.active_point >= insert_index) {
    patch->doc.active_point++;
  }
  if (patch->doc.texture_pick_point >= insert_index) {
    patch->doc.texture_pick_point++;
  }
  curve_patch_session_after_mutation(C, *patch, restamp, record_undo);
  return placed_index;
}

bool ED_curve_patch_session_point_remove(bContext &C,
                                         Object &ob,
                                         const int index,
                                         const bool restamp,
                                         const bool record_undo)
{
  ed::sculpt_paint::CurvePatchSession *patch = session_with_active_item(ob);
  if (patch == nullptr) {
    return false;
  }
  bke::CurvesGeometry &geom = patch->active_item().control_curve;
  if (index < 0 || index >= geom.points_num()) {
    return false;
  }
  /* Two points is the floor whether the curve is open or closed -- the same refusal the modal's
   * delete action gives. */
  if (geom.points_num() - 1 < 2) {
    return false;
  }
  IndexMaskMemory memory;
  const IndexMask delete_mask = IndexMask::from_indices<int>(Span<int>(&index, 1), memory);
  /* The stable stamp seed follows `restamp`, the same gate the insert path uses.
   * #paintcurve_geometry_remove_points already runs the handle recompute and topology tag
   * (#paintcurve_geometry_after_remove_points) as its post-removal fixup. */
  paintcurve_geometry_remove_points(geom, delete_mask, restamp);
  /* The removed index names nothing, and the selection bits moved with the shift: clear both,
   * the same way the delete action's `host.active_point_set(-1, 0)` does. */
  patch->doc.active_point = -1;
  paintcurve_geom_set_all_selection(geom, 0);
  curve_patch_session_after_mutation(C, *patch, restamp, record_undo);
  return true;
}

bool ED_curve_patch_session_points_set(bContext &C,
                                       Object &ob,
                                       const Span<float3> positions,
                                       const Span<float> radii,
                                       const bool restamp,
                                       const bool record_undo)
{
  ed::sculpt_paint::CurvePatchSession *patch = session_with_active_item(ob);
  if (patch == nullptr) {
    return false;
  }
  bke::CurvesGeometry &geom = patch->active_item().control_curve;
  /* The batch writes EXISTING points, one entry per point of the active patch, so the count has
   * to match exactly. `radii` follows #BKE_paint_curve_points_set: empty means every point
   * gets 1.0, otherwise it runs parallel to `positions`. */
  if (positions.is_empty() || positions.size() != geom.points_num()) {
    return false;
  }
  if (!radii.is_empty() && radii.size() != positions.size()) {
    return false;
  }
  /* The single-point write in a loop with both flags deferred: every point is written first, then
   * ONE undo step and ONE re-stamp cover the whole batch. */
  for (const int i : positions.index_range()) {
    const float radius = radii.is_empty() ? PAINT_CURVE_RADIUS_DEFAULT : radii[i];
    const float co[3] = {positions[i].x, positions[i].y, positions[i].z};
    if (!curve_patch_session_point_write(*patch, i, co, radius)) {
      return false;
    }
  }
  curve_patch_session_after_mutation(C, *patch, restamp, record_undo);
  return true;
}

void ED_curve_patch_session_restamp(bContext &C, Object &ob)
{
  ed::sculpt_paint::CurvePatchSession *patch = mutable_session_from_object(ob);
  if (patch == nullptr) {
    return;
  }
  ed::sculpt_paint::curve_patch_restore_and_restamp(C, *patch);
}

void ED_curve_patch_session_undo_push(Object &ob)
{
  ed::sculpt_paint::CurvePatchSession *patch = mutable_session_from_object(ob);
  if (patch == nullptr) {
    return;
  }
  ed::sculpt_paint::curve_patch_undo_push(*patch);
}

void ED_curve_patch_sessions_preview_swap(Main &bmain)
{
  for (Object &ob : bmain.objects) {
    const SculptSession *ss = ob.runtime ? ob.runtime->sculpt_session : nullptr;
    if (ss == nullptr || ss->curve_patch_session == nullptr) {
      continue;
    }
    ed::sculpt_paint::CurvePatchSession &patch = *ss->curve_patch_session;
    /* The session is published on every target, so iterating the objects covers them all; each
     * object swaps its own target's preview. A mesh that changed under the session no longer
     * matches the snapshot keys; the same per-target guard `curve_patch_restore_only` applies.
     * Nothing changes between the paired calls, so both make the same decision. */
    ed::sculpt_paint::CurvePatchObjectTarget *target = patch.target_for(ob);
    if (target == nullptr || !target->is_usable() ||
        ed::sculpt_paint::curve_patch_apply_target_changed(ob, *target))
    {
      continue;
    }
    target->effect->preview_swap(ob);
  }
}

void ED_curve_patch_sessions_store_for_save(Main &bmain)
{
  for (Object &ob : bmain.objects) {
    ed::sculpt_paint::CurvePatchSession *session = ed::sculpt_paint::curve_patch_session_owned(ob);
    if (session == nullptr) {
      /* A non-owner target: the session is published on it as well, but the document is stored
       * once, by the owner. */
      continue;
    }
    /* The store itself refuses a session that was not entered from a Stack Layers row, and a row
     * that was deleted while the session ran. */
    ed::sculpt_paint::curve_patch_layer_store_document_for_save(*session);
  }
}

/** \} */

}  // namespace blender
