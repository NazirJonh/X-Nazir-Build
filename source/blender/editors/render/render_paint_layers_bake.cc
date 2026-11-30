/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup edrend
 *
 * See #ED_paint_layers_bake.hh: the wmJob half of the heavy paint-layer bake planner and the
 * debounce of the renders an edit starts. It lives beside the material bake because it is a bake
 * job, and the window manager is kept out of paint-layer knowledge.
 */

#include <algorithm>

#include "ED_material_bake.hh"
#include "ED_material_combined.hh"
#include "ED_paint_layers_bake.hh"
#include "ED_undo.hh"

#include "paint_material_combined_owned_gpu.hh"

#include "BLI_function_ref.hh"
#include "BLI_index_range.hh"
#include "BLI_listbase.h"
#include "BLI_map.hh"
#include "BLI_set.hh"
#include "BLI_time.h"
#include "BLI_timer.h"
#include "BLI_uuid.h"
#include "BLI_vector.hh"

#include "MEM_guardedalloc.h"

#include "BKE_callbacks.hh"
#include "BKE_context.hh"
#include "BKE_global.hh"
#include "BKE_layer.hh"
#include "BKE_lib_id.hh"
#include "BKE_library.hh"
#include "BKE_main.hh"
#include "BKE_material.hh"
#include "BKE_paint.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_node_group.hh"
#include "BKE_paint_layers_shader_bake.hh"
#include "BKE_paint_layers_source_graph.hh"
#include "BKE_paint_types.hh"
#include "BKE_report.hh"

#include "DNA_ID.h"
#include "DNA_material_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"
#include "DNA_windowmanager_types.h"

#include "RNA_access.hh"
#include "RNA_define.hh"
#include "RNA_prototypes.hh"

#include "WM_api.hh"
#include "WM_types.hh"

namespace blender::ed::material_bake {

/* Declared at this scope because the definition lives after the anonymous namespace below
 * (#paint_layers_bake_hold_timer_arm goes with the other timer helpers there); declaring it inside
 * the anonymous namespace would name a different, never-defined function. */
static void paint_layers_bake_hold_timer_arm();

/* The same rule for the GPU provider registration: it is called from the job start inside the
 * anonymous namespace and from `ED_operatortypes_paint` in another translation unit, so its
 * definition has to sit at this namespace's own scope (see after the anonymous namespace). */
void paint_layers_owned_gpu_provider_ensure();

namespace {

/** One in-flight heavy bake. The BKE job owns the localized description and the pixel buffers. */
struct PaintLayersBakeWMJob {
  uint32_t material_session_uid = 0;
  PaintLayersBakeJob *bake = nullptr;
};

/**
 * Materials with a heavy bake in flight, so a second poll does not start a second job. The main
 * thread alone touches this: the scheduler, the end callback and the free callback all run there.
 */
Set<uint32_t> &paint_layers_bake_active()
{
  static Set<uint32_t> active;
  return active;
}

/**
 * Materials edited since the debounce timer was last armed, with the time each one is due, by `ID::session_uid` -- not by
 * pointer, since the material may be deleted, or belong to a file that gets closed, while this is
 * waiting; #paint_layers_bake_debounce_resolve turns a surviving uid back into a #Material. A
 * single shared timer drains the whole set on its tick.
 */
Map<uint32_t, double> &paint_layers_bake_debounce_pending()
{
  static Map<uint32_t, double> pending;
  return pending;
}

/** The address of this is the uuid of the debounce timer, shared with no other user of #BLI_timer.
 */
char paint_layers_bake_debounce_timer_tag = 0;

uintptr_t paint_layers_bake_debounce_timer_uuid()
{
  return reinterpret_cast<uintptr_t>(&paint_layers_bake_debounce_timer_tag);
}

/**
 * The blend-tier timer has its own uuid: it is not a bake and does not debounce one. Were it the
 * same timer, an armed bake debounce would be restarted or cleared by a blend scrub and a demotion
 * could ride on (or be lost to) a render that has nothing to do with it.
 */
char paint_layers_blend_timer_tag = 0;

uintptr_t paint_layers_blend_timer_uuid()
{
  return reinterpret_cast<uintptr_t>(&paint_layers_blend_timer_tag);
}

/**
 * The bake-shape timer has its own uuid: it turns a row that was painted live back to its baked
 * shape after the hand stops, and must not be restarted or cleared by an unrelated bake debounce.
 */
char paint_layers_bake_hold_timer_tag = 0;

uintptr_t paint_layers_bake_hold_timer_uuid()
{
  return reinterpret_cast<uintptr_t>(&paint_layers_bake_hold_timer_tag);
}

/** The quiet time after the last edit of a burst before its renders are started. */
constexpr double paint_layers_bake_debounce_seconds = 0.3;

/** The re-arm a due render waits out while a mesh map bake of the same material is running.
 * Both jobs bind a GPU context of their own (#bake_requests_render leaves the context to the
 * engine, the mesh map bake rasterizes and composites atlases beside it), so the cache render
 * defers to the bake instead of racing it for the draw lock. */
constexpr double paint_layers_bake_mesh_map_defer_seconds = 0.5;

bool paint_layers_bake_job_test_excluding(const wmWindowManager &wm,
                                          const void *owner,
                                          const int job_type,
                                          const void *exclude_owner,
                                          const int exclude_job_type)
{
  if (paint_layers_bake_job_is_excluded(owner, job_type, exclude_owner, exclude_job_type)) {
    return false;
  }
  return WM_jobs_test(&wm, owner, job_type);
}

void paint_layers_bake_start(void *customdata, wmJobWorkerStatus *worker_status)
{
  PaintLayersBakeWMJob *job = static_cast<PaintLayersBakeWMJob *>(customdata);
  /* The worker only reads the localized copy and shared images; every write waits for the main
   * thread in #paint_layers_bake_end. #WM_JOB_PROGRESS (set on the job in
   * #paint_layers_bake_job_start) is what makes the window manager read the progress at all. */
  BKE_paint_layers_bake_job_compute(
      *job->bake,
      [worker_status](const float progress) {
        worker_status->progress = progress;
        worker_status->do_update = true;
      },
      [worker_status]() { return worker_status->stop; });
}

void paint_layers_bake_end(void *customdata)
{
  PaintLayersBakeWMJob *job = static_cast<PaintLayersBakeWMJob *>(customdata);
  if (BKE_paint_layers_bake_job_commit(*job->bake)) {
    /* A heavy row that landed while it was painted live keeps that shape until the hand stops; the
     * timer is what turns it back baked, once, after the idle. */
    paint_layers_bake_hold_timer_arm();
    WM_main_add_notifier(NC_MATERIAL | ND_SHADING, nullptr);
  }
}

void paint_layers_bake_free(void *customdata)
{
  PaintLayersBakeWMJob *job = static_cast<PaintLayersBakeWMJob *>(customdata);
  paint_layers_bake_active().remove(job->material_session_uid);
  if (job->bake != nullptr) {
    BKE_paint_layers_bake_job_free(*job->bake);
    job->bake = nullptr;
  }
  /* Always runs, success or #WM_jobs_stop_all_from_owner cancel alike: settle the material that
   * was only waiting on this job. #G_MAIN rather than a parameter, since a `wmJob` free callback
   * takes only its own `customdata`. This job itself is excluded (see
   * #paint_layers_bake_jobs_in_flight) or it would still count as running from in here. */
  if (Main *bmain = G_MAIN) {
    if (wmWindowManager *wm = static_cast<wmWindowManager *>(bmain->wm.first)) {
      for (Material &ma : bmain->materials) {
        if (ma.id.session_uid == job->material_session_uid) {
          paint_layers_bake_scheduled_settle(*bmain, *wm, &ma, WM_JOB_TYPE_PAINT_LAYERS_BAKE);
          break;
        }
      }
    }
  }
  MEM_delete(job);
}

/**
 * Start the heavy bake of \a ma when a row of it needs one and none runs already.
 * \return true when a job was started.
 */
bool paint_layers_bake_job_start(wmWindowManager &wm,
                                 wmWindow *win,
                                 Main &bmain,
                                 Material &ma,
                                 const bool notice_surface_edits = true)
{
  /* A job needs a window to own its progress and timer; background mode has none, and nothing there
   * would redraw the result anyway. */
  if (win == nullptr) {
    return false;
  }
  /* The mesh map bake holds a GPU context of its own, and this job binds one too: starting the two
   * beside each other would race for it. The debounce tick defers a scheduled bake instead of
   * dropping it (#paint_layers_bake_debounce_tick), so this is the backstop for a direct call. */
  if (WM_jobs_test(&wm, &ma, WM_JOB_TYPE_MESH_MAP_BAKE)) {
    return false;
  }
  /* A freeze owns the material's images and snapshot until it ends; a bake writing the same rows
   * would race it, and its pixels would be thrown away by the commit. */
  if (paint_layers_freeze_job_in_flight(wm, ma)) {
    return false;
  }
  /* The scene and view layer of the window are the objects an Object or Generated row is baked for:
   * the job rasterizes their surfaces here, on the main thread, and the worker only reads them. */
  const Scene *scene = WM_window_get_active_scene(win);
  const ViewLayer *view_layer = WM_window_get_active_view_layer(win);
  if (paint_layers_bake_active().contains(ma.id.session_uid)) {
    return false;
  }
  /* A paint or sculpt stroke rewrites the surface every step. Baking it would only be thrown away
   * by the next step, so the whole heavy pass waits for the stroke to end; the planner then sees
   * the final geometry and marks the row stale once. */
  const Paint *paint = BKE_paint_get_active(
      bmain, const_cast<Scene *>(scene), const_cast<ViewLayer *>(view_layer));
  if (paint != nullptr && paint->runtime != nullptr && paint->runtime->stroke_active) {
    return false;
  }
  /* The provider is what lets the creation below precompute the GPU-computed effects' results on
   * this (main) thread; registered once, before the first job that could use it. */
  paint_layers_owned_gpu_provider_ensure();
  /* Creating the job resolves the view once: this is where an Object or Generated row notices an
   * edited surface, or releases a cache whose object can no longer supply one, on the depsgraph
   * update that produced the new geometry. A material with nothing queued returns null and costs
   * one walk over its rows, no surface. */
  PaintLayersBakeJob *bake = BKE_paint_layers_bake_job_create(
      bmain, ma, scene, view_layer, notice_surface_edits);
  if (bake == nullptr) {
    /* Nothing could actually be queued (no size, no localized copy): leave it to the next poll
     * rather than marking the material active. */
    return false;
  }
  PaintLayersBakeWMJob *job = MEM_new<PaintLayersBakeWMJob>(__func__);
  job->material_session_uid = ma.id.session_uid;
  job->bake = bake;
  /* #WM_JOB_PROGRESS is what makes #WM_jobs_test report this job as running at all -- without it
   * #paint_layers_bake_jobs_in_flight and the running-jobs indicator would never see a heavy bake
   * in flight -- and what feeds the window's progress bar. */
  wmJob *wm_job = WM_jobs_get(&wm,
                              win,
                              &ma,
                              "Baking paint layers...",
                              WM_JOB_EXCL_RENDER | WM_JOB_PROGRESS,
                              WM_JOB_TYPE_PAINT_LAYERS_BAKE);
  WM_jobs_customdata_set(wm_job, job, paint_layers_bake_free);
  WM_jobs_timer(wm_job, 0.2, NC_MATERIAL, NC_MATERIAL);
  WM_jobs_callbacks(wm_job, paint_layers_bake_start, nullptr, nullptr, paint_layers_bake_end);
  paint_layers_bake_active().add(ma.id.session_uid);
  /* The editor now has an outstanding bake for \a ma: stamp it before the job can run, so
   * Material.paint_layers_is_stale never reads fresh while the worker is writing. */
  BKE_paint_layers_bake_scheduled_set(ma, true);
  WM_jobs_start(&wm, wm_job);
  return true;
}

/**
 * Clear a #MA_PAINT_LAYERS_BAKE_SCHEDULED mark that a memfile-undo snapshot restored without the
 * editor state it stood for.
 *
 * The flag lives in #Material::paint_layers_flag, so Ctrl+Z restores it from the snapshot; the
 * debounce timer and the `wmJob`s it may have stood for are not part of the snapshot. A mark that
 * comes back is a lie unless something is still running: it is kept exactly when \a ma has a bake
 * job in flight or sits in a live debounce window, and cleared otherwise, so
 * `Material.paint_layers_is_stale` never reads "busy" for a job that no longer exists.
 */
void paint_layers_bake_undo_post(Main *bmain,
                                 PointerRNA ** /*pointers*/,
                                 const int /*pointers_num*/,
                                 void * /*arg*/)
{
  if (bmain == nullptr) {
    return;
  }
  wmWindowManager *wm = static_cast<wmWindowManager *>(bmain->wm.first);
  const bool debounce_armed = BLI_timer_is_registered(paint_layers_bake_debounce_timer_uuid());
  for (Material &ma : bmain->materials) {
    if (!BKE_paint_layers_bake_scheduled_get(ma)) {
      continue;
    }
    if (wm != nullptr && paint_layers_bake_jobs_in_flight(*wm, ma)) {
      continue;
    }
    if (debounce_armed && paint_layers_bake_debounce_pending().contains(ma.id.session_uid)) {
      continue;
    }
    BKE_paint_layers_bake_scheduled_set(ma, false);
  }
}

/**
 * The runtime blend tier is not part of a memfile snapshot, so a load or undo puts back a tree and
 * a persistent marker but no tier records. BKE reconciles the two; the editor then has nothing
 * left to demote and drops its timer rather than waking for a deadline that no longer exists.
 */
void paint_layers_blend_load_post(Main *bmain,
                                  PointerRNA ** /*pointers*/,
                                  const int /*pointers_num*/,
                                  void * /*arg*/)
{
  if (bmain == nullptr) {
    return;
  }
  BKE_paint_layers_blend_load_post(*bmain);
  /* The previous file's definitions and bake answers died with its Main: the cache entries hold
   * raw pointers into it, so they are dropped (without touching the image users -- see
   * #BKE_paint_layers_shader_bake_free_all) before anything can walk them against the new
   * database. */
  BKE_paint_layers_shader_bake_free_all();
  BKE_paint_layers_node_group_forget_all();
  /* A loaded file may have replaced `G_MAIN`: the backend's cached main is the previous file's
   * database from here on, so the hook is re-registered against the new one. */
  ED_paint_layers_shader_bake_backend_register();
  paint_layers_blend_timer_reset();
}

void paint_layers_blend_undo_post(Main *bmain,
                                  PointerRNA ** /*pointers*/,
                                  const int /*pointers_num*/,
                                  void * /*arg*/)
{
  if (bmain == nullptr) {
    return;
  }
  BKE_paint_layers_blend_undo_post(*bmain);
  /* A memfile undo restores the older IDs, and the shader-bake cache's generated images are
   * session-local ones the undo does not carry: entries keyed by a session uid survive it while
   * their image pointers do not. The whole cache goes, and the rows re-bake -- a few passes, and
   * the answer is the restored state's. */
  BKE_paint_layers_shader_bake_free_all();
  /* The memfile changed the definitions' identities (and dropped the runtime signals the memos
   * key on), so the dynamic descriptors built from the pre-undo trees answer for a state that no
   * longer exists. No reader can hold one at the undo post, the same reason the bake cache above
   * goes whole. */
  BKE_paint_layers_node_group_forget_all();
  paint_layers_blend_timer_reset();
}

/* -------------------------------------------------------------------- */
/** \name Source-Graph Cache Bake
 *
 * The CPU-composite cache of a source-graph material is re-baked like every other render an edit
 * makes due: after the debounce, from the same tick and the same scene-update sweep. The policy is
 * the agreed one -- a material the user is actually looking at (the active material of the active
 * object of a window, or one an Image Editor shows the composite of) re-bakes itself; every other
 * material carries only the stale mark until asked or wanted.
 * \{ */

/** Whether \a ma is the active material of \a win's active object. */
static bool paint_layers_source_cache_is_active_material(const wmWindow &win, const Material &ma)
{
  const ViewLayer *view_layer = WM_window_get_active_view_layer(&win);
  Object *ob = BKE_view_layer_active_object_get(view_layer);
  return ob != nullptr && BKE_object_material_get(ob, ob->actcol) == &ma;
}

/** The agreed auto-bake policy: looked at now, or not baked until asked. */
/** The agreed auto-bake policy: looked at now, or not baked until asked. #BKE_paint_layers_
 * preview_wanted folds the user's Preview Cache Only in, so a cache-only material re-bakes its
 * source-graph cache under the same policy a looked-at one does. */
static bool paint_layers_source_cache_wanted(const wmWindow &win, const Material &ma)
{
  return BKE_paint_layers_preview_wanted(ma) || paint_layers_source_cache_is_active_material(win, ma);
}

/** \} */

double paint_layers_bake_debounce_tick(uintptr_t /*uuid*/, void * /*user_data*/)
{
  /* #BLI_timer callbacks carry no context; the main database and its window manager are the ones
   * the main loop is running with. */
  Map<uint32_t, double> &pending = paint_layers_bake_debounce_pending();
  if (G_MAIN == nullptr || G_MAIN->wm.first == nullptr) {
    pending.clear();
    return -1.0;
  }
  Main &bmain = *G_MAIN;
  wmWindowManager &wm = *static_cast<wmWindowManager *>(bmain.wm.first);
  wmWindow *win = static_cast<wmWindow *>(wm.windows.first);

  /* A material waits as long as its own edit asked for (an edit through the row being edited may
   * wait seconds), so only the ones whose time has come are taken; the timer runs again for the
   * nearest of the rest. */
  const double now = BLI_time_now_seconds();
  Vector<uint32_t> pending_uids;
  double next_wait = -1.0;
  for (const auto item : pending.items()) {
    if (item.value <= now + 1e-3) {
      pending_uids.append(item.key);
    }
    else {
      const double wait = item.value - now;
      next_wait = (next_wait < 0.0) ? wait : std::min(next_wait, wait);
    }
  }
  /* Removed before the work: the jobs started below must not be skipped as "still waiting". */
  for (const uint32_t uid : pending_uids) {
    pending.remove(uid);
  }

  Vector<Material *> found;
  paint_layers_bake_debounce_resolve(bmain, pending_uids, found);
  for (Material *ma : found) {
    /* A mesh map bake of the same material is on the GPU right now: nothing is started next to
     * it, and the material keeps its place in the pending map at a later time, so this tick
     * comes back for it once the bake is over (see #paint_layers_bake_jobs_ensure for the same
     * defer in the scene-update sweep). */
    const double mesh_map_defer = ED_paint_layers_bake_defer_for_mesh_map(wm, *ma);
    if (mesh_map_defer > 0.0) {
      pending.add_overwrite(ma->id.session_uid, now + mesh_map_defer);
      next_wait = (next_wait < 0.0) ? mesh_map_defer : std::min(next_wait, mesh_map_defer);
      continue;
    }
    /* A material deleted while waiting is simply absent from \a found. The same calls a scene
     * update makes (#paint_layers_bake_jobs_ensure), now for the material that waited. */
    material_bake_layered_rows_ensure(bmain, *ma);
    paint_layers_bake_job_start(wm, win, bmain, *ma);
    if (win != nullptr && paint_layers_source_cache_wanted(*win, *ma) &&
        BKE_paint_layers_source_cache_bake_due(*ma, /*manual=*/false))
    {
      paint_layers_source_cache_bake_start(wm, win, bmain, *ma);
    }
    /* Nothing started: nothing will ever reach #paint_layers_bake_scheduled_settle for it. A job
     * that did start clears the mark itself when it frees. */
    if (paint_layers_bake_scheduled_settle_clears(paint_layers_bake_jobs_in_flight(wm, *ma))) {
      BKE_paint_layers_bake_scheduled_set(*ma, false);
    }
  }
  /* The timer runs again only for what is still waiting; otherwise it removes itself and the next
   * #paint_layers_bake_debounce_arm registers it again. */
  return next_wait;
}

double paint_layers_blend_timer_tick(uintptr_t /*uuid*/, void * /*user_data*/)
{
  /* Same as the bake debounce tick: a #BLI_timer callback carries no context, so the main database
   * and its window manager are the ones the main loop is running with. */
  if (G_MAIN == nullptr || G_MAIN->wm.first == nullptr) {
    /* Without a main loop to demote with, the deadlines left in the BKE tier would fire against
     * whatever #Main comes next; drop them instead of letting a file inherit another file's
     * scrub. */
    BKE_paint_layers_blend_tier_clear();
    return -1.0;
  }
  const double now = BLI_time_now_seconds();
  /* BKE owns the records and decides what is due: it is the only layer that knows which channels
   * a material's mask really builds, and ED depends on BKE, never the reverse. */
  BKE_paint_layers_blend_tier_demote_due(*G_MAIN, now);
  /* The tick demotes only what has come due; the timer runs again for the nearest record left, or
   * removes itself when nothing is waiting. */
  const double next = BKE_paint_layers_blend_tier_next_deadline();
  return next < 0.0 ? -1.0 : std::max(next - now, 0.0);
}

bool paint_layers_bake_now_poll(bContext *C)
{
  const Material *ma = static_cast<const Material *>(
      CTX_data_pointer_get_type(C, "material", RNA_Material).data);
  if (ma == nullptr || !BKE_paint_layers_is_layered(*ma)) {
    CTX_wm_operator_poll_msg_set(C, "No layered material");
    return false;
  }
  return true;
}

wmOperatorStatus paint_layers_bake_now_exec(bContext *C, wmOperator *op)
{
  Material *ma = static_cast<Material *>(
      CTX_data_pointer_get_type(C, "material", RNA_Material).data);
  Main *bmain = CTX_data_main(C);
  wmWindowManager *wm = CTX_wm_manager(C);
  if (ma == nullptr || bmain == nullptr || wm == nullptr || !BKE_paint_layers_is_layered(*ma)) {
    BKE_report(op->reports, RPT_ERROR, "No layered material");
    return OPERATOR_CANCELLED;
  }
  /* The same hand-off #paint_layers_bake_debounce_arm makes, so `Material.paint_layers_is_stale`
   * keeps reporting stale for as long as what this starts is still running, whether or not a
   * debounce timer happened to be armed for \a ma already. */
  BKE_paint_layers_bake_scheduled_set(*ma, true);
  /* The exact calls #paint_layers_bake_debounce_tick makes, run now instead of waiting out the
   * rest of the window. \a ma's pending entry is left alone: the timer's own tick still fires and
   * finds nothing left to do, both calls being idempotent against a render already running. */
  material_bake_layered_rows_ensure(*bmain, *ma, /*force_preview=*/true);
  paint_layers_bake_job_start(*wm, CTX_wm_window(C), *bmain, *ma);
  if (!paint_layers_bake_debounce_pending().contains(ma->id.session_uid) &&
      paint_layers_bake_scheduled_settle_clears(paint_layers_bake_jobs_in_flight(*wm, *ma)))
  {
    BKE_paint_layers_bake_scheduled_set(*ma, false);
  }
  WM_main_add_notifier(NC_MATERIAL | ND_SHADING, &ma->id);
  return OPERATOR_FINISHED;
}

/* -------------------------------------------------------------------- */
/** \name Use Row Result
 * \{ */

bool paint_layer_row_result_poll(bContext *C)
{
  const Material *owner = static_cast<const Material *>(
      CTX_data_pointer_get_type(C, "material", RNA_Material).data);
  if (owner == nullptr || !BKE_paint_layers_is_layered(*owner) ||
      BLI_uuid_is_nil(BKE_paint_layers_active_get(*owner)))
  {
    CTX_wm_operator_poll_msg_set(C, "No active paint layer");
    return false;
  }
  return true;
}

void paint_layer_row_result_start(void *customdata, wmJobWorkerStatus * /*worker_status*/)
{
  BKE_paint_layers_row_result_job_compute(*static_cast<PaintLayersRowResultJob *>(customdata));
}

void paint_layer_row_result_end(void *customdata)
{
  if (BKE_paint_layers_row_result_job_commit(*static_cast<PaintLayersRowResultJob *>(customdata)))
  {
    WM_main_add_notifier(NC_MATERIAL | ND_SHADING, nullptr);
  }
}

void paint_layer_row_result_free(void *customdata)
{
  BKE_paint_layers_row_result_job_free(*static_cast<PaintLayersRowResultJob *>(customdata));
}

/**
 * Render the result of \a source into the channel maps of \a target: on a worker for a heavy row or
 * a map of 2048 pixels and more, inline for a light one so an empty outcome can be reported.
 *
 * \return false when nothing was started or committed, with the reason reported to \a reports.
 */
bool paint_layer_row_result_run(Main &bmain,
                                wmWindowManager &wm,
                                wmWindow *win,
                                Material &owner,
                                const bUUID &source_marker,
                                const bUUID &target_marker,
                                const int size,
                                ReportList *reports,
                                bool *r_committed_inline = nullptr)
{
  PaintLayersRowResultJob *job = BKE_paint_layers_row_result_job_create(
      bmain, owner, source_marker, target_marker, size);
  if (job == nullptr) {
    BKE_report(reports, RPT_ERROR, "No row to take the result from");
    return false;
  }
  const MaterialPaintLayer *source = BKE_paint_layers_find(owner, source_marker);
  /* A plain row is rendered on the GPU right here: a worker has no GPU context. Each channel the
   * GPU refuses is left for the CPU render below, which is also the whole job when it refuses all
   * of them. */
  bool cpu_needed = source == nullptr;
  if (source != nullptr) {
    Vector<float> gpu_color(int64_t(size) * size * 4);
    for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
      const int channel = int(info.channel);
      /* The job refuses the channel of a tiled stack: the GPU render is the base tile alone. */
      if (ed::material_combined::combined_row_render_gpu(
              owner, *source, channel, size, gpu_color.data(), nullptr) &&
          BKE_paint_layers_row_result_job_channel_set(*job, channel, gpu_color.data()))
      {
        continue;
      }
      /* A channel the row has nothing in costs the CPU nothing to skip, so it does not make the
       * job a heavy one. */
      int width = 0;
      int height = 0;
      cpu_needed |= BKE_paint_layers_row_dimensions(owner, *source, channel, width, height);
    }
  }
  /* The threshold the bake planner uses. */
  const bool heavy = cpu_needed &&
                     ((source != nullptr && BKE_paint_layers_bake_is_heavy(owner, *source)) ||
                      size >= PAINT_LAYERS_HEAVY_BAKE_SIZE);
  /* A job's `endjob` runs from the event loop, which background mode does not have: a job started
   * there would never deliver its result. The inline compute below is the same picture, so it is
   * what a headless run takes. */
  if (heavy && win != nullptr) {
    wmJob *wm_job = WM_jobs_get(&wm,
                                win,
                                &owner,
                                "Rendering row result...",
                                WM_JOB_EXCL_RENDER | WM_JOB_PROGRESS,
                                WM_JOB_TYPE_PAINT_LAYERS_ROW_RESULT);
    WM_jobs_customdata_set(wm_job, job, paint_layer_row_result_free);
    WM_jobs_timer(wm_job, 0.2, NC_MATERIAL, NC_MATERIAL);
    WM_jobs_callbacks(
        wm_job, paint_layer_row_result_start, nullptr, nullptr, paint_layer_row_result_end);
    WM_jobs_start(&wm, wm_job);
    return true;
  }

  BKE_paint_layers_row_result_job_compute(*job);
  const bool any = BKE_paint_layers_row_result_job_commit(*job);
  BKE_paint_layers_row_result_job_free(*job);
  if (!any) {
    BKE_report(reports, RPT_ERROR, "The row contributes to no channel here");
    return false;
  }
  WM_main_add_notifier(NC_MATERIAL | ND_SHADING, &owner.id);
  if (r_committed_inline != nullptr) {
    *r_committed_inline = true;
  }
  return true;
}

/**
 * A "Use Row Result" waiting for the renders of the source's maps. The timer owns it; the material
 * is found again on every tick, since the file or the stack may change meanwhile.
 */
struct PaintLayerRowResultWait {
  Main *bmain = nullptr;
  Material *material = nullptr;
  uint32_t material_session_uid = 0;
  bUUID source_marker = {};
  bUUID target_marker = {};
  int size = 0;
  double deadline = 0.0;
};

double paint_layer_row_result_wait_tick(uintptr_t /*uuid*/, void *user_data)
{
  const PaintLayerRowResultWait &wait = *static_cast<PaintLayerRowResultWait *>(user_data);
  if (G_MAIN == nullptr || G_MAIN != wait.bmain || G_MAIN->wm.first == nullptr) {
    return -1.0;
  }
  Main &bmain = *G_MAIN;
  Material *ma = nullptr;
  for (Material &candidate : bmain.materials) {
    if (&candidate == wait.material && candidate.id.session_uid == wait.material_session_uid) {
      ma = &candidate;
      break;
    }
  }
  if (ma == nullptr) {
    return -1.0;
  }
  wmWindowManager &wm = *static_cast<wmWindowManager *>(bmain.wm.first);
  if (paint_layers_bake_jobs_in_flight(wm, *ma) && BLI_time_now_seconds() < wait.deadline) {
    return 0.25;
  }
  /* No operator is left to show a failure, so it goes to the status bar. */
  ReportList reports;
  BKE_reports_init(&reports, RPT_STORE);
  if (!paint_layer_row_result_run(bmain,
                                  wm,
                                  static_cast<wmWindow *>(wm.windows.first),
                                  *ma,
                                  wait.source_marker,
                                  wait.target_marker,
                                  wait.size,
                                  &reports))
  {
    for (const Report &report : reports.list) {
      WM_global_report(eReportType(report.type), report.message);
    }
  }
  BKE_reports_free(&reports);
  return -1.0;
}

void paint_layer_row_result_wait_free(uintptr_t /*uuid*/, void *user_data)
{
  MEM_delete(static_cast<PaintLayerRowResultWait *>(user_data));
}

/** Parse the string property \a prop of \a op into \a marker. An empty string leaves \a marker as
 * it came in; a set string that does not parse makes this false and leaves it nil. */
static bool paint_layer_row_marker_get(wmOperator *op, const char *prop, bUUID &marker)
{
  char str[UUID_STRING_SIZE];
  RNA_string_get(op->ptr, prop, str);
  if (str[0] == '\0') {
    return true;
  }
  return BLI_uuid_parse_string(&marker, str);
}

wmOperatorStatus paint_layer_row_result_exec(bContext *C, wmOperator *op)
{
  Material *owner = static_cast<Material *>(
      CTX_data_pointer_get_type(C, "material", RNA_Material).data);
  Main *bmain = CTX_data_main(C);
  wmWindowManager *wm = CTX_wm_manager(C);
  if (owner == nullptr || bmain == nullptr || wm == nullptr ||
      !BKE_paint_layers_is_layered(*owner))
  {
    return OPERATOR_CANCELLED;
  }
  MaterialPaintLayer *target = BKE_paint_layers_find(*owner, BKE_paint_layers_active_get(*owner));
  if (target == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "No active paint layer");
    return OPERATOR_CANCELLED;
  }
  /* The source is named by its marker, the row's stable identity, so a menu drawn before the stack
   * changed cannot end up picking another row. Without one the target is updated from the row it
   * was last made from. */
  bUUID source_marker = target->row_result_source;
  if (!paint_layer_row_marker_get(op, "source_marker", source_marker)) {
    /* A set marker that does not parse names nothing: the stored one is let go of. */
    source_marker = BLI_uuid_nil();
  }
  const MaterialPaintLayer *source = BLI_uuid_is_nil(source_marker) ?
                                         nullptr :
                                         BKE_paint_layers_find(*owner, source_marker);
  if (source == nullptr) {
    BKE_report(op->reports,
               RPT_ERROR,
               BLI_uuid_is_nil(source_marker) ? "No source row was chosen for this layer yet" :
                                                "The source row no longer exists");
    return OPERATOR_CANCELLED;
  }

  int size = 1024;
  const Scene *scene = CTX_data_scene(C);
  if (scene != nullptr && scene->toolsettings != nullptr) {
    size = scene->toolsettings->paint_mode.new_channel_image_size;
  }
  if (size <= 0) {
    size = 1024;
  }

  /* A Material row the planner keeps live (Auto, or being edited) has rendered nothing but its
   * Normal, and a graph channel can only be read from a map. Render those maps first, then run
   * the job once the renders have landed. */
  Vector<bUUID> forced;
  BKE_paint_layers_material_row_forced_collect(*owner, *source, forced);
  if (!forced.is_empty()) {
    material_bake_layered_rows_ensure(*bmain, *owner, /*force_preview=*/true, forced);
    PaintLayerRowResultWait *wait = MEM_new<PaintLayerRowResultWait>(__func__);
    wait->bmain = bmain;
    wait->material = owner;
    wait->material_session_uid = owner->id.session_uid;
    wait->source_marker = source->marker;
    wait->target_marker = target->marker;
    wait->size = size;
    wait->deadline = BLI_time_now_seconds() + 300.0;
    BLI_timer_register(reinterpret_cast<uintptr_t>(wait),
                       paint_layer_row_result_wait_tick,
                       wait,
                       paint_layer_row_result_wait_free,
                       0.25,
                       false);
    BKE_report(op->reports, RPT_INFO, "Rendering the maps of the source, the result follows");
    return OPERATOR_FINISHED;
  }

  bool committed_inline = false;
  if (!paint_layer_row_result_run(*bmain,
                                  *wm,
                                  CTX_wm_window(C),
                                  *owner,
                                  source->marker,
                                  target->marker,
                                  size,
                                  op->reports,
                                  &committed_inline))
  {
    return OPERATOR_CANCELLED;
  }
  if (committed_inline) {
    ED_undo_push(C, "Use Row Result");
  }
  return OPERATOR_FINISHED;
}

/** \} */

}  // namespace

bool ED_paint_layers_bake_jobs_in_flight(const wmWindowManager &wm, const Material &ma)
{
  return paint_layers_bake_jobs_in_flight(wm, ma);
}

double ED_paint_layers_bake_defer_for_mesh_map(const wmWindowManager &wm, const Material &ma)
{
  if (!WM_jobs_test(&wm, &ma, WM_JOB_TYPE_MESH_MAP_BAKE)) {
    return 0.0;
  }
  return paint_layers_bake_mesh_map_defer_seconds;
}

/**
 * Whether \a ma has a bake job in flight right now, through any of the `wmJob` types the paint-
 * layer bake uses: its own heavy bake, a "bake to images" job of its own, or the render of one of
 * its Material rows, which is keyed on the row (#material_bake_layered_rows_ensure) and so is
 * never a job whose owner is \a ma itself.
 *
 * \a exclude_owner / \a exclude_job_type name a job to treat as already gone even though
 * `WM_jobs_test` still reports it as running: a settle made from inside that very job's free
 * callback would otherwise always see its own, just-finishing job and never let the material it
 * served settle. Every other caller passes no such job, and nothing is excluded.
 *
 * The one thing #BKE_paint_layers_is_stale cannot answer on its own, since BKE has no visibility
 * into `wmJob` state.
 */
bool paint_layers_bake_jobs_in_flight(const wmWindowManager &wm,
                                      const Material &ma,
                                      const void *exclude_owner,
                                      const int exclude_job_type)
{
  if (paint_layers_bake_job_test_excluding(
          wm, &ma, WM_JOB_TYPE_PAINT_LAYERS_BAKE, exclude_owner, exclude_job_type) ||
      paint_layers_bake_job_test_excluding(
          wm, &ma, WM_JOB_TYPE_MATERIAL_IMAGES_BAKE, exclude_owner, exclude_job_type) ||
      paint_layers_bake_job_test_excluding(
          wm, &ma, WM_JOB_TYPE_PAINT_LAYERS_ROW_RESULT, exclude_owner, exclude_job_type))
  {
    return true;
  }
  if (!BKE_paint_layers_is_layered(ma)) {
    return false;
  }
  bool row_running = false;
  BKE_paint_layers_foreach_source_row(ma, [&](const MaterialPaintLayer &row) {
    row_running = paint_layers_bake_job_test_excluding(
        wm, &row, WM_JOB_TYPE_MATERIAL_IMAGES_BAKE, exclude_owner, exclude_job_type);
    return !row_running;
  });
  return row_running;
}

/**
 * Register the GPU owned-effect and mask-effect providers of the Combined preview with BKE, once.
 * Everything that computes an effect on the main thread asks them before the CPU path: the sync
 * bake's writer (#bake_effect_row_write), a mask item's grey (#paint_layer_mask_effect_compute) --
 * in a bake and in the composite alike -- and the heavy job's creation
 * (#BKE_paint_layers_owned_effect_gpu_provider_get). The mask path can run before any job exists,
 * so this is called once at editor startup as well as from #paint_layers_bake_job_start; without
 * it every such effect falls back to the CPU composite. Registering itself only sets pointers, so
 * the flag spares the repeat calls rather than any real work; a provider still refuses per effect
 * when it cannot answer, which leaves that effect on the CPU path as before.
 *
 * Defined here, outside the anonymous namespace above, because `ED_operatortypes_paint` in another
 * translation unit calls it: only this scope gives it the external linkage the header declares.
 */
void paint_layers_owned_gpu_provider_ensure()
{
  static bool registered = false;
  if (registered) {
    return;
  }
  registered = true;
  ed::material_combined::paint_material_combined_owned_gpu_register();
}

/**
 * Start the cache bake of \a ma, or settle a cache the graph can no longer fill. A graph that
 * feeds nothing has no job to run: its claim lands inline, the same hand-over the landing makes.
 * Shared by the debounced auto path and the manual #MATERIAL_OT_source_cache_update, which the
 * active-material policy does not gate. \return true when a job was started.
 */
bool paint_layers_source_cache_bake_start(wmWindowManager &wm,
                                          wmWindow *win,
                                          Main &bmain,
                                          Material &ma)
{
  if (win == nullptr || !BKE_paint_layers_source_cache_stale_get(ma)) {
    return false;
  }
  PaintLayersSourceChannelFeed feeds[PAINT_MATERIAL_CHANNEL_NUM];
  const int feeds_num = BKE_paint_layers_source_graph_feeds_find(
      ma, MutableSpan<PaintLayersSourceChannelFeed>(feeds, PAINT_MATERIAL_CHANNEL_NUM));
  if (feeds_num == 0) {
    /* Nothing the graph feeds: there is no cache to bake and none to keep. The images go the way
     * of any map released from the stack, the claim drops to zero, and the mark clears with it. */
    for (const int i : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
      if (Image *image = ma.paint_layers_source_images[i]) {
        id_us_min(&image->id);
        ma.paint_layers_source_images[i] = nullptr;
      }
    }
    ma.paint_layers_source_hash = 0;
    BKE_paint_layers_source_cache_validate(ma);
    WM_main_add_notifier(NC_MATERIAL | ND_SHADING, &ma.id);
    return false;
  }
  /* Channels the graph stopped feeding lose their maps at once: the CPU serves their constant
   * while the rest of the cache re-bakes, the same split the landing stamps. */
  bool dropped = false;
  for (const int i : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
    const bool fed = std::any_of(
        feeds, feeds + feeds_num, [&](const PaintLayersSourceChannelFeed &feed) {
          return int(feed.channel) == i;
        });
    if (!fed && ma.paint_layers_source_images[i] != nullptr) {
      id_us_min(&ma.paint_layers_source_images[i]->id);
      ma.paint_layers_source_images[i] = nullptr;
      dropped = true;
    }
  }
  if (dropped) {
    WM_main_add_notifier(NC_MATERIAL | ND_SHADING, &ma.id);
  }
  /* One job per material: while a bake is in flight, a newer edit's bake does not start. The
   * stale mark stays on with nothing scheduled under it, and the landing re-arms the bake
   * (#paint_layers_source_cache_landing_rearm), so the flight is followed by exactly one bake of
   * what the graph is now. */
  if (paint_layers_bake_job_test_excluding(
          wm, &ma, WM_JOB_TYPE_MATERIAL_IMAGES_BAKE, nullptr, WM_JOB_TYPE_ANY))
  {
    return false;
  }
  Vector<ed::material_bake::BakeTargetSpec> targets;
  for (const int i : IndexRange(feeds_num)) {
    targets.append(ed::material_bake::BakeTargetSpec{
        feeds[i].channel, ma.paint_layers_source_images[int(feeds[i].channel)], false});
  }
  ed::material_bake::MaterialBakeToImagesParams params;
  params.material = &ma;
  params.targets = targets;
  params.size = std::min(int(ma.paint_layers_image_size), int(PAINT_LAYERS_SOURCE_CACHE_MAX_SIZE));
  params.source_graph = true;
  ed::material_bake::material_bake_to_images(bmain, &wm, win, params);
  return true;
}

void paint_layers_source_cache_landing_rearm(Material &ma)
{
  /* A bake that landed below the graph's current state (an edit during the flight), or one that
   * could not land all its channels, leaves the mark on with nothing scheduled to serve it: the
   * next bake is armed here, once, under the same wanted policy the tick applies. The bake's
   * failure memory (#BKE_paint_layers_source_cache_bake_due) keeps a graph whose channels never
   * all render from arming it again and again. */
  if (!BKE_paint_layers_source_cache_bake_due(ma, /*manual=*/false)) {
    return;
  }
  /* No window comes with a job's end callback; the main database and its window manager are the
   * ones the main loop is running with, the same read #paint_layers_bake_debounce_tick makes. No
   * single window decides: a material active in any window's active object is looked at, so the
   * policy reads every window before giving up. */
  if (G_MAIN == nullptr || G_MAIN->wm.first == nullptr) {
    return;
  }
  wmWindowManager &wm = *static_cast<wmWindowManager *>(G_MAIN->wm.first);
  for (const wmWindow &window : wm.windows) {
    if (paint_layers_source_cache_wanted(window, ma)) {
      paint_layers_bake_debounce_arm(ma);
      return;
    }
  }
}

bool paint_layers_bake_job_is_excluded(const void *owner,
                                       const int job_type,
                                       const void *exclude_owner,
                                       const int exclude_job_type)
{
  return owner == exclude_owner && job_type == exclude_job_type;
}

void paint_layers_bake_undo_callback_init()
{
  bCallbackFuncStore *store = MEM_new<bCallbackFuncStore>(__func__);
  store->alloc = true;
  store->arg = nullptr;
  store->func = paint_layers_bake_undo_post;
  BKE_callback_add(store, BKE_CB_EVT_UNDO_POST);

  /* Registered from here so the blend tier is live wherever the paint-layer bake cleanup already
   * is -- this is the one editor-init entry point that runs after #BKE_callback_global_init. */
  paint_layers_blend_callbacks_init();
  /* The shader-bake backend rides the same startup point: the node-group rows ask for their
   * pixels from the first scene update on, and a hook registered later would answer null until
   * then. */
  ED_paint_layers_shader_bake_backend_register();
  /* A freeze job holds the material and its snapshot; the pre-callbacks release it before a load or
   * an undo replaces those IDs. */
  paint_layers_freeze_callbacks_init();
}

void paint_layers_blend_callbacks_init()
{
  bCallbackFuncStore *load_store = MEM_new<bCallbackFuncStore>(__func__);
  load_store->alloc = true;
  load_store->arg = nullptr;
  load_store->func = paint_layers_blend_load_post;
  BKE_callback_add(load_store, BKE_CB_EVT_LOAD_POST);

  bCallbackFuncStore *undo_store = MEM_new<bCallbackFuncStore>(__func__);
  undo_store->alloc = true;
  undo_store->arg = nullptr;
  undo_store->func = paint_layers_blend_undo_post;
  BKE_callback_add(undo_store, BKE_CB_EVT_UNDO_POST);
}

void paint_layers_bake_jobs_ensure(wmWindowManager &wm, wmWindow *win, Main &bmain)
{
  /* Backstop for the settle calls of the job free callbacks: it runs on every scene update, and
   * the per-material flag check inside makes an empty sweep cheap, so a material whose settle was
   * missed for any reason the exclusion in those callbacks does not foresee still settles on the
   * very next update. */
  paint_layers_bake_scheduled_settle(bmain, wm, nullptr, WM_JOB_TYPE_ANY);
  /* A localized or evaluated copy shares its description with the original, so only a material that
   * lives in the main database is baked. */
  const int no_bake_tags = ID_TAG_LOCALIZED | ID_TAG_COPIED_ON_EVAL | ID_TAG_NO_MAIN;
  for (Material &ma : bmain.materials) {
    if ((ma.id.tag & no_bake_tags) != 0 || !BKE_paint_layers_is_layered(ma) ||
        !ID_IS_EDITABLE(&ma.id))
    {
      continue;
    }
    /* A freeze job is writing this material's snapshot and images; a bake of the same rows would
     * race it and be discarded by the commit. */
    if (paint_layers_freeze_job_in_flight(wm, ma)) {
      continue;
    }
    /* Leaving the row that was edited ends its wait: what a preview was waiting for is now the
     * render at the row's own size, which is due at once. */
    {
      static Map<uint32_t, bUUID> last_active;
      const bUUID active = BKE_paint_layers_active_get(ma);
      const bUUID *seen = last_active.lookup_ptr(ma.id.session_uid);
      if (seen == nullptr || !BLI_uuid_equal(*seen, active)) {
        last_active.add_overwrite(ma.id.session_uid, active);
        if (seen != nullptr) {
          paint_layers_bake_debounce_pending().remove(ma.id.session_uid);
        }
      }
    }
    /* A material inside its debounce window is left alone: whatever it turns out to need is
     * started by the tick once the window closes. Everything else -- a bake left stale by a file
     * load, or by anything that never goes through #material_changed -- is still caught here on
     * every call; only a just-edited material's own renders are deferred. */
    if (paint_layers_bake_debounce_pending().contains(ma.id.session_uid)) {
      continue;
    }
    /* A mesh map bake of the same material is on the GPU: the renders below defer to it the way
     * the tick does. The re-armed debounce is what brings the material back once the bake is over
     * -- without it, nothing pending and no job running would leave the sweep with no reason to
     * ever come back for the renders it just skipped. */
    const double mesh_map_defer = ED_paint_layers_bake_defer_for_mesh_map(wm, ma);
    if (mesh_map_defer > 0.0) {
      paint_layers_bake_debounce_arm(ma, mesh_map_defer);
      continue;
    }
    /* The rows that read another material are rendered from that material, a job of their own per
     * row and independent of the heavy planner's one job per layered material. */
    material_bake_layered_rows_ensure(bmain, ma);
    /* An edited surface (a stroke, a mesh edit) re-bakes only the material that is being looked
     * at: the same object's other slots carry the same rows and would re-bake on every stroke.
     * They are not lost, since the identity is compared with what was baked, not with an event:
     * the sweep that runs once the material is active (see
     * #rna_Object_active_material_index_update) notices the difference and bakes it then. Value
     * edits and a load stay stale by hash, which this does not touch. */
    bool surface_wanted = false;
    for (const wmWindow &window : wm.windows) {
      if (paint_layers_source_cache_wanted(window, ma)) {
        surface_wanted = true;
        break;
      }
    }
    /* The node-group rows' shader-bake rides the same wanted policy, and runs BEFORE the bake
     * job starts: the pixels that land here are what the row's own bake hash sees (the bake
     * image's pixel version), so the bake this sweep starts reads the fresh answer instead of
     * lagging one sweep behind it. */
    if (surface_wanted) {
      paint_layers_shader_bake_rows_ensure(bmain, ma);
    }
    paint_layers_bake_job_start(wm, win, bmain, ma, surface_wanted);
    /* The source-graph cache rides the same sweep, under its own policy: a material that is being
     * looked at re-bakes a stale cache here; the others keep the mark until asked. The due
     * decision keeps a graph the bake already failed to land from being retried every sweep. */
    if (win != nullptr && paint_layers_source_cache_wanted(*win, ma) &&
        BKE_paint_layers_source_cache_bake_due(ma, /*manual=*/false))
    {
      paint_layers_source_cache_bake_start(wm, win, bmain, ma);
    }
  }

  /* Objects assigned to an already frozen per-object material need their own tile. The scan is
   * debounced inside; a material with nothing pending costs one flag check. */
  paint_layers_freeze_jobs_ensure(wm, win, bmain);
}

bool ED_paint_layers_stale_or_pending(const wmWindowManager &wm, const Material &ma)
{
  return BKE_paint_layers_is_stale(ma) || paint_layers_bake_jobs_in_flight(wm, ma) ||
         paint_layers_freeze_job_in_flight(wm, ma);
}

bool paint_layers_bake_scheduled_settle_clears(const bool jobs_in_flight)
{
  return !jobs_in_flight;
}

void paint_layers_bake_scheduled_settle(Main &bmain,
                                        wmWindowManager &wm,
                                        const void *exclude_owner,
                                        const int exclude_job_type)
{
  for (Material &ma : bmain.materials) {
    /* Cheap flag check first: the common case, called from every job's free callback whether or
     * not it has anything to do with the debounce, is that nothing is scheduled. */
    if (!BKE_paint_layers_bake_scheduled_get(ma)) {
      continue;
    }
    /* Still waiting in its debounce window: the tick decides, not a job that just freed. */
    if (paint_layers_bake_debounce_pending().contains(ma.id.session_uid)) {
      continue;
    }
    if (paint_layers_bake_scheduled_settle_clears(
            paint_layers_bake_jobs_in_flight(wm, ma, exclude_owner, exclude_job_type)))
    {
      BKE_paint_layers_bake_scheduled_set(ma, false);
    }
  }
}

void paint_layers_bake_debounce_resolve(Main &bmain,
                                        const Span<uint32_t> pending,
                                        Vector<Material *> &r_found)
{
  if (pending.is_empty()) {
    return;
  }
  /* A linear scan: the pending set is a handful of just-edited materials at most, never worth a
   * lookup table built and torn down on every tick. */
  for (Material &ma : bmain.materials) {
    if (pending.contains(ma.id.session_uid)) {
      r_found.append(&ma);
    }
  }
}

bool paint_layers_bake_debounce_should_replace_timer()
{
  /* Arming while a timer already runs must restart its countdown from now, not let the earlier one
   * fire on schedule -- otherwise a continuous drag (a slider held for two seconds) would still
   * start a bake every 0.3s instead of once after the drag ends. */
  return BLI_timer_is_registered(paint_layers_bake_debounce_timer_uuid());
}

bool paint_layers_bake_debounce_pending_contains(const uint32_t session_uid)
{
  return paint_layers_bake_debounce_pending().contains(session_uid);
}

void paint_layers_bake_debounce_arm(Material &ma, const double delay_seconds)
{
  BKE_paint_layers_bake_scheduled_set(ma, true);
  const double delay = delay_seconds > 0.0 ? delay_seconds : paint_layers_bake_debounce_seconds;
  Map<uint32_t, double> &pending = paint_layers_bake_debounce_pending();
  /* Overwritten, not kept: each edit pushes the material's own time further out, so only a genuine
   * pause lets it come due. */
  pending.add_overwrite(ma.id.session_uid, BLI_time_now_seconds() + delay);
  /* The timer runs at the nearest time of everything waiting. */
  const double now = BLI_time_now_seconds();
  double nearest = delay;
  for (const double due : pending.values()) {
    nearest = std::min(nearest, std::max(due - now, 0.0));
  }
  if (paint_layers_bake_debounce_should_replace_timer()) {
    BLI_timer_unregister(paint_layers_bake_debounce_timer_uuid());
  }
  /* No window and no #wmEvent: this timer belongs to no editor. #BLI_timer runs it from the shared
   * main-loop hook (#BLI_timer_execute), the same mechanism `bpy.app.timers` uses. */
  BLI_timer_register(paint_layers_bake_debounce_timer_uuid(),
                     paint_layers_bake_debounce_tick,
                     nullptr,
                     nullptr,
                     nearest,
                     false);
}

void paint_layers_blend_timer_arm()
{
  /* Deliberately not armed: demoting a channel rebuilds its group into a static Mix, which
   * recompiles the material right after the user stopped scrubbing -- the stall the dynamic tier
   * exists to avoid. The dynamic shape lasts for the session; a save/load or undo rebuilds it
   * statically (#BKE_paint_layers_blend_load_post / #BKE_paint_layers_blend_undo_post). Keep the
   * timer path below for when the idle demote is wanted again. */
  constexpr bool kDemoteOnIdle = false;
  if (!kDemoteOnIdle) {
    return;
  }

  const double deadline = BKE_paint_layers_blend_tier_next_deadline();
  if (deadline < 0.0) {
    /* Nothing is scrubbing: leave any already-registered timer alone instead of churning it on
     * every material edit that has nothing to demote. */
    return;
  }
  const double delay = std::max(deadline - BLI_time_now_seconds(), 0.0);
  /* Re-registering an active #BLI_timer is not allowed, and arming must push the wake-up out to
   * the nearest deadline BKE now has (every scrub notes a later one), so the old timer goes. */
  if (BLI_timer_is_registered(paint_layers_blend_timer_uuid())) {
    BLI_timer_unregister(paint_layers_blend_timer_uuid());
  }
  /* No window and no #wmEvent: the tier timer belongs to no editor. #BLI_timer runs it from the
   * shared main-loop hook (#BLI_timer_execute), the same mechanism `bpy.app.timers` uses. */
  BLI_timer_register(paint_layers_blend_timer_uuid(),
                     paint_layers_blend_timer_tick,
                     nullptr,
                     nullptr,
                     delay,
                     false);
}

static double paint_layers_bake_hold_tick(uintptr_t /*uuid*/, void * /*user_data*/)
{
  if (G_MAIN == nullptr) {
    BKE_paint_layers_bake_hold_clear();
    return -1.0;
  }
  const double now = BLI_time_now_seconds();
  if (BKE_paint_layers_bake_hold_due(*G_MAIN, now)) {
    /* The hold only tags the depsgraph. A timer is no event, so without a notifier nothing redraws
     * and the regeneration waits for the user's next input, which is why a landed bake showed up
     * only after toggling a row's visibility. */
    WM_main_add_notifier(NC_MATERIAL | ND_SHADING, nullptr);
  }
  const double next = BKE_paint_layers_bake_hold_next_deadline();
  return next < 0.0 ? -1.0 : std::max(next - now, 0.0);
}

static void paint_layers_bake_hold_timer_arm()
{
  const double deadline = BKE_paint_layers_bake_hold_next_deadline();
  if (deadline < 0.0) {
    return;
  }
  if (BLI_timer_is_registered(paint_layers_bake_hold_timer_uuid())) {
    BLI_timer_unregister(paint_layers_bake_hold_timer_uuid());
  }
  BLI_timer_register(paint_layers_bake_hold_timer_uuid(),
                     paint_layers_bake_hold_tick,
                     nullptr,
                     nullptr,
                     std::max(deadline - BLI_time_now_seconds(), 0.0),
                     false);
}

static void paint_layers_bake_hold_timer_reset()
{
  BLI_timer_unregister(paint_layers_bake_hold_timer_uuid());
  BKE_paint_layers_bake_hold_clear();
}

void paint_layers_blend_timer_reset()
{
  /* Process-static tier records tied to a file that is about to stop existing, or to one whose
   * tree a load/undo just rebuilt. A timer left armed would otherwise run against the next #Main,
   * and BKE's records would outlive the nodes they describe. */
  BLI_timer_unregister(paint_layers_blend_timer_uuid());
  BKE_paint_layers_blend_tier_clear();
}

void paint_layers_bake_debounce_reset()
{
  /* The pending set is process-static state tied to a file that is about to stop existing (a new
   * file, closing the file, quitting); a tick left armed would run against the next file's Main.
   */
  BLI_timer_unregister(paint_layers_bake_debounce_timer_uuid());
  paint_layers_bake_debounce_pending().clear();
  /* The blend tier has the same lifetime, and is reset here so every file change that covers the
   * bake debounce covers it too (#ED_editors_exit among them). */
  paint_layers_blend_timer_reset();
  paint_layers_bake_hold_timer_reset();
}

void MATERIAL_OT_paint_layer_use_row_result(wmOperatorType *ot)
{
  ot->name = "Use Row Result";
  ot->description =
      "Bake another row's result for every channel it takes part in into this row's channel maps";
  ot->idname = "MATERIAL_OT_paint_layer_use_row_result";
  /* No #OPTYPE_UNDO: a heavy row or a source whose maps are still rendering commits later, from a
   * job callback, so a step pushed at the call would not hold the change. The inline path pushes its
   * own step once it has written. */
  ot->flag = OPTYPE_REGISTER;
  ot->exec = paint_layer_row_result_exec;
  ot->poll = paint_layer_row_result_poll;

  PropertyRNA *prop = RNA_def_string(ot->srna,
                                     "source_marker",
                                     nullptr,
                                     UUID_STRING_SIZE,
                                     "Source Row",
                                     "Marker of the row whose result is baked");
  RNA_def_property_flag(prop, PROP_SKIP_SAVE);
}

void MATERIAL_OT_paint_layers_bake_now(wmOperatorType *ot)
{
  ot->name = "Bake Paint Layers Now";
  ot->idname = "MATERIAL_OT_paint_layers_bake_now";
  ot->description =
      "Start the renders this material's paint layers are waiting for now, instead of after the "
      "short pause that follows an edit";
  ot->exec = paint_layers_bake_now_exec;
  ot->poll = paint_layers_bake_now_poll;
  /* No #OPTYPE_UNDO: this starts background computation, it makes no user-visible edit to undo. */
  ot->flag = OPTYPE_REGISTER;
}

bool paint_layer_source_update_now(Main &bmain, Material &ma, MaterialPaintLayer &row)
{
  if (row.source != MA_PAINT_LAYER_SOURCE_MATERIAL) {
    return false;
  }
  /* Forgetting the source hash makes the row stale (#BKE_paint_layers_material_bake_retry zeroes
   * #MaterialPaintLayerBake::source_hash), which is what the forced render below asks for: Update
   * Now renders even a row the source has not moved on of, for a user who wants the pixels re-made
   * regardless. The row's scope decides only where the render runs: a narrowed one here on the
   * main thread, a whole-material one through the source-graph job the ensure hands it to. */
  BKE_paint_layers_material_bake_retry(ma, row);
  material_bake_layered_rows_ensure(
      bmain, ma, /*force_preview=*/false, Span<bUUID>{row.marker}, /*blocking=*/false);
  WM_main_add_notifier(NC_MATERIAL | ND_SHADING, &ma.id);
  return true;
}

bool paint_layer_source_update_now_poll(bContext *C)
{
  const Material *ma = static_cast<const Material *>(
      CTX_data_pointer_get_type(C, "material", RNA_Material).data);
  if (ma == nullptr) {
    CTX_wm_operator_poll_msg_set(C, "No material");
    return false;
  }
  if (!BKE_paint_layers_is_layered(*ma)) {
    CTX_wm_operator_poll_msg_set(C, "No layered material");
    return false;
  }
  return true;
}

wmOperatorStatus paint_layer_source_update_now_exec(bContext *C, wmOperator *op)
{
  Material *ma = static_cast<Material *>(
      CTX_data_pointer_get_type(C, "material", RNA_Material).data);
  Main *bmain = CTX_data_main(C);
  if (ma == nullptr || bmain == nullptr || !BKE_paint_layers_is_layered(*ma)) {
    BKE_report(op->reports, RPT_ERROR, "No layered material");
    return OPERATOR_CANCELLED;
  }
  bUUID marker = BLI_uuid_nil();
  if (!paint_layer_row_marker_get(op, "row_marker", marker)) {
    BKE_report(op->reports, RPT_ERROR, "Not a row marker");
    return OPERATOR_CANCELLED;
  }
  if (BLI_uuid_is_nil(marker)) {
    /* No marker named: the active row is the one the panel shows. */
    marker = BKE_paint_layers_active_get(*ma);
    if (BLI_uuid_is_nil(marker)) {
      BKE_report(op->reports, RPT_ERROR, "No active paint layer");
      return OPERATOR_CANCELLED;
    }
  }
  MaterialPaintLayer *row = BKE_paint_layers_find(*ma, marker);
  if (row == nullptr || row->source != MA_PAINT_LAYER_SOURCE_MATERIAL) {
    BKE_report(op->reports, RPT_ERROR, "The active row does not read a material");
    return OPERATOR_CANCELLED;
  }
  /* The body is shared with the Outliner's action button, so the two cannot drift apart. */
  if (!paint_layer_source_update_now(*bmain, *ma, *row)) {
    BKE_report(op->reports, RPT_ERROR, "The active row does not read a material");
    return OPERATOR_CANCELLED;
  }
  return OPERATOR_FINISHED;
}

void MATERIAL_OT_paint_layer_source_update_now(wmOperatorType *ot)
{
  ot->name = "Update Now";
  ot->idname = "MATERIAL_OT_paint_layer_source_update_now";
  ot->description =
      "Re-render the maps this row reads its source into now, whatever the update setting says";
  ot->exec = paint_layer_source_update_now_exec;
  ot->poll = paint_layer_source_update_now_poll;
  /* No #OPTYPE_UNDO: this starts background computation, it makes no user-visible edit to undo.
   * Internal: it only makes sense with the context the panel supplies (a material and its row), so
   * it must not surface in the operator search (F3) where that context is absent. */
  ot->flag = OPTYPE_REGISTER | OPTYPE_INTERNAL;

  RNA_def_string(ot->srna,
                 "row_marker",
                 nullptr,
                 UUID_STRING_SIZE,
                 "Source Row",
                 "Marker of the row to re-render; empty names the active row");
}

/* -------------------------------------------------------------------- */
/** \name Compact source controls (Outliner correction rows)
 * \{ */

/**
 * The row a compact source-control button names: its owner material by the session uid the row
 * build stamped into the button (a pointer would stale between the build and the click) and the
 * row itself by its marker. Only a row reading a material carries the controls.
 */
static MaterialPaintLayer *paint_layer_source_control_row_get(bContext &C,
                                                              wmOperator *op,
                                                              Material **r_ma)
{
  Main *bmain = CTX_data_main(&C);
  if (bmain == nullptr) {
    return nullptr;
  }
  bUUID marker = BLI_uuid_nil();
  if (!paint_layer_row_marker_get(op, "marker", marker) || BLI_uuid_is_nil(marker)) {
    return nullptr;
  }
  const uint32_t uid = uint32_t(RNA_int_get(op->ptr, "session_uid"));
  for (Material &ma : bmain->materials) {
    if (ma.id.session_uid != uid) {
      continue;
    }
    if (!ID_IS_EDITABLE(&ma.id) || ID_IS_OVERRIDE_LIBRARY(&ma.id)) {
      return nullptr;
    }
    MaterialPaintLayer *row = BKE_paint_layers_find(ma, marker);
    if (row == nullptr || row->source != MA_PAINT_LAYER_SOURCE_MATERIAL) {
      return nullptr;
    }
    *r_ma = &ma;
    return row;
  }
  return nullptr;
}

/**
 * The value of the row's enum \a property, through RNA so the getter is the one the panel reads.
 */
static int paint_layer_source_control_value_get(Material &ma,
                                                MaterialPaintLayer &row,
                                                const char *property)
{
  PointerRNA ptr = RNA_pointer_create_discrete(&ma.id, RNA_MaterialPaintLayer, &row);
  PropertyRNA *prop = RNA_struct_find_property(&ptr, property);
  if (prop == nullptr || RNA_property_type(prop) != PROP_ENUM) {
    return 0;
  }
  return RNA_property_enum_get(&ptr, prop);
}

/**
 * Step the row's enum \a property through its RNA setter: the bake reset, the marker clearing and
 * the tagging the setters do are the one place that logic lives, and the update callback is what
 * arms the editor's render for the edited row.
 */
static bool paint_layer_source_control_value_set(bContext &C,
                                                 Material &ma,
                                                 MaterialPaintLayer &row,
                                                 const char *property,
                                                 const int value)
{
  PointerRNA ptr = RNA_pointer_create_discrete(&ma.id, RNA_MaterialPaintLayer, &row);
  PropertyRNA *prop = RNA_struct_find_property(&ptr, property);
  if (prop == nullptr || RNA_property_type(prop) != PROP_ENUM) {
    return false;
  }
  RNA_property_enum_set(&ptr, prop, value);
  RNA_property_update(&C, &ptr, prop);
  return true;
}

/**
 * The boilerplate every compact control shares: find the row the button names, ask \a next_value
 * for the setting's next value and write it through RNA. A new control is its value function plus
 * one call, not another copy of the row lookup and the RNA round trip.
 */
static wmOperatorStatus paint_layer_source_control_step(
    bContext &C,
    wmOperator *op,
    const char *property,
    const FunctionRef<int(const MaterialPaintLayer &)> next_value)
{
  Material *ma = nullptr;
  MaterialPaintLayer *row = paint_layer_source_control_row_get(C, op, &ma);
  if (row == nullptr) {
    return OPERATOR_CANCELLED;
  }
  return paint_layer_source_control_value_set(C, *ma, *row, property, next_value(*row)) ?
             OPERATOR_FINISHED :
             OPERATOR_CANCELLED;
}

wmOperatorStatus paint_layer_source_scope_toggle_exec(bContext *C, wmOperator *op)
{
  return paint_layer_source_control_step(
      *C, op, "material_scope", [](const MaterialPaintLayer &row) {
        return row.material_scope == MA_PAINT_LAYER_MATERIAL_SCOPE_ROW ?
                   MA_PAINT_LAYER_MATERIAL_SCOPE_MATERIAL :
                   MA_PAINT_LAYER_MATERIAL_SCOPE_ROW;
      });
}

wmOperatorStatus paint_layer_source_canvas_toggle_exec(bContext *C, wmOperator *op)
{
  /* A narrowed row has both modes too: its source is the referenced row rendered whole, and the
   * mode decides whether that render is read at the row's UV or laid on a canvas. */
  Material *ma = nullptr;
  MaterialPaintLayer *row = paint_layer_source_control_row_get(*C, op, &ma);
  if (row == nullptr) {
    return OPERATOR_CANCELLED;
  }
  const int next = paint_layer_source_control_value_get(*ma, *row, "material_canvas_mode") ==
                           MA_PAINT_LAYER_CANVAS_MODE_CANVAS ?
                       MA_PAINT_LAYER_CANVAS_MODE_LIVE :
                       MA_PAINT_LAYER_CANVAS_MODE_CANVAS;
  return paint_layer_source_control_value_set(*C, *ma, *row, "material_canvas_mode", next) ?
             OPERATOR_FINISHED :
             OPERATOR_CANCELLED;
}

/** The next side of the Canvas Size ladder the ceiling covers, cycling back to Inherit. */
static int paint_layer_source_size_next(const int current)
{
  /* The ladder is BKE's, so the ceiling trims it in one place; this module only steps it. */
  const Span<int> presets = BKE_paint_layers_material_canvas_size_presets();
  bool found = false;
  for (const int preset : presets) {
    if (found) {
      return preset;
    }
    found = preset == current;
  }
  if (found) {
    /* The last side the ceiling offers: the ladder starts over at Inherit. */
    return 0;
  }
  /* A hand-set size the ladder does not name: the first offered one is the next stop. */
  return presets.size() > 1 ? presets[1] : 0;
}

wmOperatorStatus paint_layer_source_size_cycle_exec(bContext *C, wmOperator *op)
{
  Material *ma = nullptr;
  MaterialPaintLayer *row = paint_layer_source_control_row_get(*C, op, &ma);
  if (row == nullptr || !BKE_paint_layers_material_row_is_canvas(*row)) {
    return OPERATOR_CANCELLED;
  }
  const int next = paint_layer_source_size_next(int(row->material_canvas_size));
  return paint_layer_source_control_value_set(*C, *ma, *row, "material_canvas_size", next) ?
             OPERATOR_FINISHED :
             OPERATOR_CANCELLED;
}

wmOperatorStatus paint_layer_source_refresh_toggle_exec(bContext *C, wmOperator *op)
{
  return paint_layer_source_control_step(
      *C, op, "source_refresh", [](const MaterialPaintLayer &row) {
        return row.source_refresh == MA_PAINT_LAYER_SOURCE_REFRESH_MANUAL ?
                   MA_PAINT_LAYER_SOURCE_REFRESH_AUTO :
                   MA_PAINT_LAYER_SOURCE_REFRESH_MANUAL;
      });
}

/** The properties every compact source control names its row and owner by. */
static void paint_layer_source_control_props(wmOperatorType *ot)
{
  PropertyRNA *prop = RNA_def_int(ot->srna,
                                  "session_uid",
                                  0,
                                  0,
                                  0,
                                  "Owner Session UID",
                                  "Session uid of the material whose row the control edits",
                                  0,
                                  0);
  RNA_def_property_flag(prop, PROP_SKIP_SAVE);
  prop = RNA_def_string(ot->srna,
                        "marker",
                        nullptr,
                        UUID_STRING_SIZE,
                        "Row",
                        "Marker of the row the control edits");
  RNA_def_property_flag(prop, PROP_SKIP_SAVE);
}

void MATERIAL_OT_paint_layer_source_scope_toggle(wmOperatorType *ot)
{
  ot->name = "Toggle Material Row Scope";
  ot->idname = "MATERIAL_OT_paint_layer_source_scope_toggle";
  ot->description =
      "Switch the row between the whole material and one row of its stack";
  ot->exec = paint_layer_source_scope_toggle_exec;
  /* Internal: a control only makes sense on the row the button names, so it must not appear in the
   * operator search (F3) where that context is absent. */
  ot->flag = OPTYPE_UNDO | OPTYPE_INTERNAL;
  paint_layer_source_control_props(ot);
}

void MATERIAL_OT_paint_layer_source_canvas_toggle(wmOperatorType *ot)
{
  ot->name = "Toggle Material Row Canvas";
  ot->idname = "MATERIAL_OT_paint_layer_source_canvas_toggle";
  ot->description =
      "Switch the row between Live UV and a canvas it renders the source to";
  ot->exec = paint_layer_source_canvas_toggle_exec;
  /* Internal: a control only makes sense on the row the button names, so it must not appear in the
   * operator search (F3) where that context is absent. */
  ot->flag = OPTYPE_UNDO | OPTYPE_INTERNAL;
  paint_layer_source_control_props(ot);
}

void MATERIAL_OT_paint_layer_source_size_cycle(wmOperatorType *ot)
{
  ot->name = "Cycle Material Row Canvas Size";
  ot->idname = "MATERIAL_OT_paint_layer_source_size_cycle";
  ot->description = "Step the row's canvas through the sizes the ceiling offers";
  ot->exec = paint_layer_source_size_cycle_exec;
  /* Internal: a control only makes sense on the row the button names, so it must not appear in the
   * operator search (F3) where that context is absent. */
  ot->flag = OPTYPE_UNDO | OPTYPE_INTERNAL;
  paint_layer_source_control_props(ot);
}

void MATERIAL_OT_paint_layer_source_refresh_toggle(wmOperatorType *ot)
{
  ot->name = "Toggle Material Row Update";
  ot->idname = "MATERIAL_OT_paint_layer_source_refresh_toggle";
  ot->description =
      "Switch the row between following its source and waiting for Update Now";
  ot->exec = paint_layer_source_refresh_toggle_exec;
  /* Internal: a control only makes sense on the row the button names, so it must not appear in the
   * operator search (F3) where that context is absent. */
  ot->flag = OPTYPE_UNDO | OPTYPE_INTERNAL;
  paint_layer_source_control_props(ot);
}

/** \} */

}  // namespace blender::ed::material_bake
