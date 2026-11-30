/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/** \file
 * \ingroup editors
 *
 * The wmJob half of the paint-layer bake planner: a heavy row (see
 * #BKE_paint_layers_bake_is_heavy) is computed on a worker from a localized description and
 * written back on the main thread. The synchronous half stays in `BKE_paint_layers_bake_plan_run`,
 * run at the regeneration point; this only drains what that point leaves pending, from the editor
 * side of the depsgraph update.
 *
 * This file also holds the debounce of the renders an edit starts (a Material row's maps and the
 * heavy rows): #material_changed (`render_update.cc`) arms #paint_layers_bake_debounce_arm instead
 * of letting the next scene update start them, and its #BLI_timer tick, run from the shared
 * main-loop hook the way `bpy.app.timers` works, starts them once 0.3s after the *last* edit of a
 * burst (a trailing-edge debounce: arming restarts the timer, so a continuous drag never lets it
 * reach a tick).
 *
 * #MA_PAINT_LAYERS_BAKE_SCHEDULED stays set for as long as anything the tick started is still
 * running. #paint_layers_bake_scheduled_settle clears it, called from the free callback of every
 * job type the tick can start, success or cancel alike, so a script reading
 * `Material.paint_layers_is_stale` never sees "fresh" while a job it cannot see is still writing.
 */

#include <cstdint>

#include "BLI_span.hh"
#include "BLI_vector.hh"

namespace blender {
struct Main;
struct Material;
struct MaterialPaintLayer;
struct PaintLayersFreezeState;
struct ReportList;
struct wmOperatorType;
struct wmWindow;
struct wmWindowManager;
}  // namespace blender

namespace blender::ed::material_bake {

/**
 * Start a job for every layered material with a heavy, not-yet-valid baked row and no job of its
 * own already in flight, and the render of every Material row that is due
 * (#material_bake_layered_rows_ensure). Called on the main thread after the depsgraph update; a
 * material with nothing pending is skipped without touching the job system, and a material inside
 * its debounce window is left to the timer's tick.
 */
void paint_layers_bake_jobs_ensure(wmWindowManager &wm, wmWindow *win, Main &bmain);

/**
 * Whether \a ma has a freeze in flight: a #WM_JOB_TYPE_PAINT_LAYERS_FREEZE job (an initial freeze or
 * the pending tiles of an already frozen per-object snapshot), or a shader bake of the shared stack
 * (a #WM_JOB_TYPE_MATERIAL_IMAGES_BAKE job started by #paint_layers_freeze_job_start).
 */
bool paint_layers_freeze_job_in_flight(const wmWindowManager &wm, const Material &ma);

/**
 * Whether \a state is still waiting for a shader bake that can fill it: true for a shared state and
 * for a per-object state, since a per-object freeze is one surface bake per object tile. False once
 * the state has finished.
 */
bool paint_layers_freeze_can_use_shader_bake(const Material &ma,
                                             const PaintLayersFreezeState &state);

/**
 * Start the renders the Material rows of \a ma are due for, so their maps land before a freeze
 * reads them. Non-blocking: the renderer runs its own jobs and this returns immediately. The freeze
 * operator checks #BKE_paint_layers_frozen_material_rows_need_maps before it starts the job and
 * records a deferred freeze when a Canvas or narrowed row still needs its maps; the deferred tick
 * calls this again until they are there. A blocking render here would hold the UI for as long as the
 * source takes. No-op for a stack without Material rows or with all their maps current.
 */
void paint_layers_freeze_rows_ensure(Main &bmain, Material &ma);

/**
 * Record a Freeze the user asked for while a Material row's source render is still landing, and
 * start those renders. The next #paint_layers_freeze_jobs_ensure that finds the rows ready starts
 * the freeze, so one press of Freeze shows the bake and then the freeze in the status bar. The
 * request expires after a couple of minutes, and #paint_layers_freeze_defer_cancel drops it.
 */
void paint_layers_freeze_defer(Main &bmain, Material &ma);

/**
 * Drop a deferred Freeze of \a ma. An Unfreeze cancels it, and so does a Freeze that can start at
 * once (it takes the request over). Cheap; safe for a material with no request.
 */
void paint_layers_freeze_defer_cancel(const Material &ma);

/**
 * Freeze \a ma on a worker, reporting progress and cancellable from the window. A shared stack fills
 * its channels through one shader bake (#material_bake_to_images, non-blocking); a per-object stack
 * fills them through one surface bake per object tile. A stack the shader preparation refuses, a
 * per-object stack with too many object tiles to batch, or one whose first bake cannot even be
 * started falls back to the CPU composite job. A shader bake that is accepted and then lands
 * nothing aborts quietly and is retried on the CPU by #paint_layers_freeze_jobs_ensure: a CPU job
 * may not be started from the bake's done callback. The preparation runs on this (main) thread; the
 * pixel work runs in the jobs, and the commit runs on the main thread when the last one ends. No
 * undo step is pushed here: the ending pushes one, so the user gets a single step for the whole
 * snapshot.
 * Returns false when a job or a bake already owns the material, or when the preparation refused,
 * with its reason in \a reports. A CPU fallback whose preparation would wait for a Material row's
 * rendered map records a deferred freeze (#paint_layers_freeze_defer) and returns false too, with
 * \a r_deferred set when it is non-null: #paint_layers_freeze_jobs_ensure starts it once the map
 * lands. A true refusal leaves \a r_deferred false.
 */
bool paint_layers_freeze_job_start(wmWindowManager &wm,
                                   wmWindow *win,
                                   Main &bmain,
                                   Material &ma,
                                   ReportList *reports,
                                   bool *r_deferred = nullptr);

/**
 * Start a freeze job for the pending objects of every frozen per-object material of \a bmain.
 * Called from #paint_layers_bake_jobs_ensure on the scene update's deferred tick. A material is
 * rescanned at most once a second, and a refused scan waits longer; a running job or bake skips it.
 * Objects that cannot store a tile (linked, non-mesh) are left pending for the panel's status line.
 *
 * A per-object shader freeze starts one #WM_JOB_TYPE_MATERIAL_IMAGES_BAKE job per (object, UV tile),
 * each keyed on its own stack object so it does not restart the others, and runs them one at a time
 * through a one-shot #BLI_timer after each bake's done callback: a job may not be started from
 * inside another job's free path. Those jobs are deliberately not listed in the status bar; only the
 * window's aggregate progress is shown. The preparation builds the first surface and releases it to
 * the first launch; every later surface is built and freed with its own bake, so the chain's peak
 * memory is one object's surface rather than the whole batch.
 */
void paint_layers_freeze_jobs_ensure(wmWindowManager &wm, wmWindow *win, Main &bmain);

/**
 * Estimated bytes a surface proxy vertex costs: the six float3 attributes, the tangent-sign scalar,
 * the per-corner UVs and the computed edges (#bake_surface_proxy_mesh documents the same figure).
 * The freeze budget below is an estimate of the surfaces it holds at once, not an exact allocation.
 */
inline constexpr int64_t PAINT_LAYERS_FREEZE_SURFACE_BYTES_PER_TEXEL = 166;

/**
 * The most surface-proxy memory one per-object shader freeze may hold at once. The chain keeps a
 * single surface (and its localized material copy) alive, so a batch of several objects only needs
 * one surface to fit. One 2048-side surface is already about 0.65 GiB; above this limit the freeze
 * falls back to the CPU composite.
 */
inline constexpr int64_t PAINT_LAYERS_FREEZE_SURFACE_BYTES_MAX = int64_t(1) << 30;

/** The outcome of #paint_layers_freeze_batch_decide. */
struct PaintLayersFreezeBatchDecision {
  /** Whether the per-object shader batch may start. */
  bool shader = false;
  /** A static explanation, for reports and tests; never null. */
  const char *reason = "";
};

/**
 * The part of the admission rule that needs no surface yet: everything except the surface-build
 * gate, which only the decision taken after the build can answer. Production uses this precheck to
 * refuse an impossible batch before it allocates a surface; it then refuses on the first surface
 * that fails to build, so it never reaches the post-build gate below.
 */
PaintLayersFreezeBatchDecision paint_layers_freeze_batch_precheck(int target_count,
                                                                 int size,
                                                                 bool retarget_supported);

/**
 * The complete admission rule: only when there is something to bake, the surface proxy accepts the
 * side, the material's coordinates can be retargeted onto the proxy, the first surface was built,
 * and that one surface's estimated memory stays under
 * #PAINT_LAYERS_FREEZE_SURFACE_BYTES_MAX. Pure: no window, GPU or DNA access. Production does not
 * call it -- it refuses on the first null surface instead -- so this is the test-facing post-build
 * gate that keeps the admission answer testable on its own.
 */
PaintLayersFreezeBatchDecision paint_layers_freeze_batch_decide(int target_count,
                                                               int size,
                                                               bool retarget_supported,
                                                               bool surfaces_built);

/**
 * Register the load/undo pre-callbacks that release a running freeze job before the file or the undo
 * step replaces the materials the job holds. Called once from the editor startup init
 * (#paint_layers_bake_undo_callback_init), beside the other paint-layer callback registrations.
 */
void paint_layers_freeze_callbacks_init();

/**
 * Start the source-graph cache bake of \a ma, or settle a cache its graph can no longer fill, the
 * same call the debounced auto path makes for a material the user is looking at. What happened is
 * read off the state the caller checked before it: a fresh cache, a bake already in flight, or a
 * graph that feeds nothing (whose release lands inline) all answer false.
 * \return true only when a bake job was started.
 */
bool paint_layers_source_cache_bake_start(wmWindowManager &wm,
                                          wmWindow *win,
                                          Main &bmain,
                                          Material &ma);

/**
 * Arm the debounce for a source-graph cache bake of \a ma whose landing left it stale: an edit
 * that happened while the bake flew, or a channel that failed to land, would otherwise wait for an
 * unrelated edit to be served. The auto-path decision (#BKE_paint_layers_source_cache_bake_due)
 * and the wanted policy gate it, so a graph whose channels never all render does not arm the bake
 * again and again. Called from the landing, on the main thread.
 */
void paint_layers_source_cache_landing_rearm(Material &ma);

/**
 * Register the #BKE_CB_EVT_UNDO_POST handler that clears a stale #MA_PAINT_LAYERS_BAKE_SCHEDULED
 * mark left in a memfile-undo snapshot. Called once from the editor's startup init
 * (#ED_operatortypes_paint), after #BKE_callback_global_init, so it is registered before the first
 * scene update; the callback system owns and frees the store. It also calls
 * #paint_layers_blend_callbacks_init, so the blend tier shares that one startup entry point.
 */
void paint_layers_bake_undo_callback_init();

/**
 * Register the Combined preview's GPU providers for owned effects and mask effects with BKE, once.
 * Everything that computes an effect on the main thread asks them before the CPU path -- the sync
 * bake's writer, a mask item's grey in a bake and in the composite, and the heavy job's creation --
 * and the mask path can run before any bake job exists, so this is called once from the editor's
 * startup init (#ED_operatortypes_paint) as well as from the job start. It only sets two pointers;
 * a provider still refuses per effect when it cannot answer, which leaves that effect on the CPU
 * path.
 */
void paint_layers_owned_gpu_provider_ensure();

/**
 * Render the shader-bake answers that are due for \a ma's tree-reading rows: a node-group source
 * or node-group generator (a stack row, or the same kinds laid as a correction or a mask item)
 * whose definition's identity or values moved since the last render is computed here, on the main
 * thread, through the registered backend (see `paint_layers_shader_bake_backend.cc`). The caller
 * gates on the wanted policy (a material the user is looking at), so an unseen material keeps
 * serving its stale answer the way every other cache does.
 *
 * The compute is a blocking EEVEE pass per due row; a row a sweep has just rendered answers false
 * on `BKE_paint_layers_shader_bake_due`, so the steady state costs one identity check per row.
 */
void paint_layers_shader_bake_rows_ensure(Main &bmain, Material &ma);

/**
 * Install the shader-bake backend (the render hook and the main it renders in). Called once from
 * the same startup entry point as #paint_layers_bake_undo_callback_init, before the first scene
 * update could ask a node-group row for its pixels.
 */
void ED_paint_layers_shader_bake_backend_register();

/**
 * Whether (\a owner, \a job_type) is the exact job named by \a exclude_owner / \a
 * exclude_job_type. Pure -- pointer and integer comparisons only, nothing dereferenced -- since it
 * is the one thing standing between a settle call made from a job's own free callback and
 * `WM_jobs_test` still reporting that very job as running (`wm_jobs_handle_finished` and
 * `wm_jobs_kill_job` in `wm_jobs.cc` both free the job before clearing `running` or removing it).
 */
bool paint_layers_bake_job_is_excluded(const void *owner,
                                       int job_type,
                                       const void *exclude_owner,
                                       int exclude_job_type);

/**
 * Whether \a ma has a paint-layer bake job in flight: its heavy bake, a "bake to images" job of its
 * own, or the render of one of its Material rows. \a exclude_owner / \a exclude_job_type name a job
 * that `WM_jobs_test` still reports as running from inside its own free callback and that must be
 * treated as gone; every other caller passes null and zero (the value of `WM_JOB_TYPE_ANY`, which
 * this header cannot name without pulling the window-manager API in).
 *
 * The freeze planner asks it before it starts a freeze (the two would race over the same maps), and
 * #ED_paint_layers_stale_or_pending uses it.
 */
bool paint_layers_bake_jobs_in_flight(const wmWindowManager &wm,
                                      const Material &ma,
                                      const void *exclude_owner = nullptr,
                                      int exclude_job_type = 0);

/**
 * Whether \a ma's paint-layer bake is not the one its current stack would produce, counting both
 * what #BKE_paint_layers_is_stale can see on its own (a pending edit, a render nobody started, or
 * the editor's scheduled mark) and a job already running for it through `wmJob`, which
 * #BKE_paint_layers_is_stale cannot see by itself.
 *
 * A consumer of the bake with window-manager access should ask this instead of
 * `Material.paint_layers_is_stale`, since a job running but not yet marked would otherwise be
 * missed.
 */
bool ED_paint_layers_stale_or_pending(const wmWindowManager &wm, const Material &ma);

/**
 * Whether \a ma has a paint-layer bake job in flight right now, through any of the `wmJob` types
 * the bake uses (#paint_layers_bake_jobs_in_flight: the heavy bake, a bake-to-images job of its
 * own, or the render of one of its Material rows).
 *
 * The one question a second bake system of the same material asks in its poll -- the mesh map bake
 * refuses to start while this answers true -- so the two never bind their GPU contexts beside each
 * other. The defer is symmetric: the cache render defers to a running mesh map bake
 * (#ED_paint_layers_bake_defer_for_mesh_map), and this refusal is the other direction.
 */
bool ED_paint_layers_bake_jobs_in_flight(const wmWindowManager &wm, const Material &ma);

/**
 * The quiet time a due render of \a ma waits out while a mesh map bake of the same material is
 * running: #paint_layers_bake_mesh_map_defer_seconds when one does, 0.0 when nothing defers. The
 * two deferring places -- the debounce tick and the scene-update sweep
 * (#paint_layers_bake_debounce_tick, #paint_layers_bake_jobs_ensure) -- ask this instead of
 * repeating the job test, so the condition and its quiet time live in exactly one place and the
 * two defers cannot drift apart.
 */
double ED_paint_layers_bake_defer_for_mesh_map(const wmWindowManager &wm, const Material &ma);

/**
 * Resolve \a pending materials (by `ID::session_uid`) against \a bmain, appending the ones still
 * there to \a r_found; a session_uid with no match (the material was deleted, or belonged to a
 * file that has since been closed) is silently dropped.
 *
 * Pure with respect to window-manager and job state -- a #Main and a list of numbers are all it
 * needs -- so it is testable without a #wmWindowManager or a timer.
 */
void paint_layers_bake_debounce_resolve(Main &bmain,
                                        Span<uint32_t> pending,
                                        Vector<Material *> &r_found);

/**
 * Whether arming should first remove the debounce #BLI_timer before registering a new one: true
 * whenever one is already running. Named on its own so the trailing-edge intent is checkable
 * directly: arming while a timer runs must restart its countdown, or a continuous drag would still
 * tick, and bake, every 0.3s instead of once at the end.
 */
bool paint_layers_bake_debounce_should_replace_timer();

/**
 * Record that \a ma was just edited and make sure the debounce timer is armed (or, if one is
 * already running, restarted for the nearest due time) to start its due renders once \a ma's time
 * comes: \a delay_seconds after this edit, zero meaning the short default (0.3s). \a ma is marked
 * #MA_PAINT_LAYERS_BAKE_SCHEDULED for as long as it is waiting.
 *
 * A caller with no #wmWindowManager (background mode) has no main loop to run the timer, and no
 * `wmJob` to start either; it never reaches this.
 */
void paint_layers_bake_debounce_arm(Material &ma, double delay_seconds = 0.0);

/**
 * Whether \a session_uid sits in the debounce's pending map right now, waiting for its tick. A
 * named read of the map the tick defers into: the mesh map defer
 * (#ED_paint_layers_bake_defer_for_mesh_map) relies on the re-armed entry -- the render it put
 * off must come back once the bake is over -- and the pending map itself is file-local. Exists
 * for tests; production reads the map directly, in the one file where it lives.
 */
bool paint_layers_bake_debounce_pending_contains(uint32_t session_uid);

/**
 * Whether an already-#MA_PAINT_LAYERS_BAKE_SCHEDULED material should have that mark cleared now,
 * from \a jobs_in_flight alone: once nothing is left running, never before. Named on its own since
 * it is the one decision the tick and #paint_layers_bake_scheduled_settle make per material.
 */
bool paint_layers_bake_scheduled_settle_clears(bool jobs_in_flight);

/**
 * Clear #MA_PAINT_LAYERS_BAKE_SCHEDULED for every material of \a bmain that has no bake job in
 * flight and is not waiting in its debounce window (the tick settles that one). Called from the
 * free callback of every job type the debounce can start, so the mark survives exactly as long as
 * something started for the material is running, success or #WM_jobs_stop_all_from_owner cancel
 * alike, and from #paint_layers_bake_jobs_ensure as a backstop.
 *
 * \a exclude_owner / \a exclude_job_type name the caller's own, just-finishing job, which
 * `WM_jobs_test` still reports as running from inside its free callback; pass `nullptr` and
 * `WM_JOB_TYPE_ANY` (from `WM_api.hh`) for a caller with no such job of its own.
 */
void paint_layers_bake_scheduled_settle(Main &bmain,
                                        wmWindowManager &wm,
                                        const void *exclude_owner,
                                        int exclude_job_type);

/**
 * Disarm the debounce timer and forget every material still waiting on it, without starting their
 * renders. Must be called whenever the file is about to stop existing -- a new file, closing,
 * quitting -- or a stale tick would run against whatever comes next. Called from
 * #ED_editors_exit, never for memfile undo (its materials keep their session_uids, so a pending
 * entry stays meaningful across a Ctrl+Z).
 */
void paint_layers_bake_debounce_reset();

/**
 * Re-arm the blend-tier #BLI_timer for #BKE_paint_layers_blend_tier_next_deadline(), replacing an
 * already-running timer so a scrub pushes the demotion out instead of letting an earlier deadline
 * fire mid-drag (trailing edge). A no-op when nothing is waiting.
 *
 * Separate from #paint_layers_bake_debounce_arm on purpose: demoting a blend tier is not a bake,
 * and one timer cannot serve two unrelated deadlines without one clearing the other.
 */
void paint_layers_blend_timer_arm();

/**
 * Disarm the blend-tier timer and forget every runtime tier record
 * (#BKE_paint_layers_blend_tier_clear). Called from #paint_layers_bake_debounce_reset, so file
 * changes and #ED_editors_exit cover it, and from the load/undo handlers registered by
 * #paint_layers_blend_callbacks_init.
 */
void paint_layers_blend_timer_reset();

/**
 * Register the #BKE_CB_EVT_LOAD_POST and #BKE_CB_EVT_UNDO_POST handlers that reconcile a
 * restored file with the runtime-only blend tier: BKE clears the records and marks trees that were
 * saved dynamic for regeneration, the editor then drops its timer. Called once from the same
 * startup place as #paint_layers_bake_undo_callback_init.
 */
void paint_layers_blend_callbacks_init();

/**
 * "Bake Paint Layers Now": collapse \a ma's debounce and start its due renders immediately, the
 * same calls the tick makes, without waiting out the rest of the window. The material is found as
 * the neighboring Layer Material tab operators find it (the `"material"` context pointer).
 *
 * Only starts the bake and returns, `OPERATOR_FINISHED`. A caller that must wait for freshness is
 * a consumer of the *result* instead, and goes through #BKE_paint_layers_bake_gate_decide.
 */
void MATERIAL_OT_paint_layers_bake_now(wmOperatorType *ot);

/**
 * "Use Row Result": bake another row's result for every channel it takes part in into the active
 * row's channel maps. A heavy row (or a map of 2048 pixels and more) is rendered on a worker, a
 * light one inline so the operator can report an empty outcome at once.
 */
void MATERIAL_OT_paint_layer_use_row_result(wmOperatorType *ot);

/**
 * "Update Now" of a Material row narrowed to one source row: re-render its maps here, whatever the
 * row's update setting says. The row is the active one of the `"material"` context pointer, or the
 * one the `row_marker` property names. This is the only thing a row whose Update is Manual waits
 * for; a row that follows its source can be forced through it all the same.
 */
void MATERIAL_OT_paint_layer_source_update_now(wmOperatorType *ot);

/**
 * The body of "Update Now", for both the operator and the Outliner's action button: forget what
 * \a row's maps were made from and run the render pass that re-makes them, then notify. Returns
 * false, doing nothing, when \a row does not read a material.
 */
bool paint_layer_source_update_now(Main &bmain, Material &ma, MaterialPaintLayer &row);

/**
 * The compact source controls of the Outliner's Material correction and mask rows: each button
 * names its owner by `session_uid` and its row by `marker` (both stamped by the row build) and
 * steps one setting -- the scope, the live-or-canvas mode, the canvas size, the update setting.
 * They write through the row's RNA properties, so the setters' bake reset and tagging stay the
 * one place that logic lives.
 */
void MATERIAL_OT_paint_layer_source_scope_toggle(wmOperatorType *ot);
void MATERIAL_OT_paint_layer_source_canvas_toggle(wmOperatorType *ot);
void MATERIAL_OT_paint_layer_source_size_cycle(wmOperatorType *ot);
void MATERIAL_OT_paint_layer_source_refresh_toggle(wmOperatorType *ot);

}  // namespace blender::ed::material_bake
