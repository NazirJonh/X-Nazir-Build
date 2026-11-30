/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup editors
 *
 * The wmJob half of Frozen mode: the stepped freeze of `BKE_paint_layers_frozen.hh` runs on a
 * worker with the main thread released between channel composites, and the pending objects of an
 * already frozen per-object snapshot are added one at a time by the same job type.
 *
 * Everything that reads or writes Blender data runs under `WM_job_main_thread_lock_acquire`, the
 * contract `render_opengl.cc` uses for a worker that needs main-thread resources. The job never
 * touches DNA outside that lock, and its end callback (main thread) publishes the reports and pushes
 * the undo step the operator deliberately does not push while the job runs.
 */

#include "ED_paint_layers_bake.hh"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <utility>

#include "BLI_index_range.hh"
#include "BLI_listbase_iterator.hh"
#include "BLI_map.hh"
#include "BLI_set.hh"
#include "BLI_time.h"
#include "BLI_timer.h"
#include "BLI_utildefines.h"
#include "BLI_uuid.h"
#include "BLI_vector.hh"

#include "BKE_callbacks.hh"
#include "BKE_context.hh"
#include "BKE_global.hh"
#include "BKE_library.hh"
#include "BKE_main.hh"
#include "BKE_mesh.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_frozen.hh"
#include "BKE_paint_layers_generator.hh"
#include "BKE_paint_layers_gradient_surface.hh"
#include "BKE_report.hh"

#include "DNA_ID.h"
#include "DNA_material_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"

#include "ED_material_bake.hh"
#include "ED_undo.hh"

#include "MEM_guardedalloc.h"

#include "WM_api.hh"
#include "WM_types.hh"

namespace blender::ed::material_bake {

/**
 * Start the due row renders, without waiting. The CPU composite reads a Material row's rendered
 * maps for every channel its source supplies as a graph; the freeze operator defers the freeze
 * until those maps land (see #paint_layers_freeze_defer). Blocking here would hold the UI for the
 * whole render, which on a 4K source is minutes.
 */
void paint_layers_freeze_rows_ensure(Main &bmain, Material &ma)
{
  Vector<bUUID> forced;
  BKE_paint_layers_foreach_source_row(ma, [&](MaterialPaintLayer &row) {
    if (!BKE_paint_layers_frozen_material_row_ready(ma, row)) {
      forced.append(row.marker);
    }
    return true;
  });
  if (forced.is_empty()) {
    return;
  }
  /* `force_preview` is what makes the render full rather than partial: while nothing shows the
   * composite, `bake_row_maps_partial` leaves the channels the source group shows live without
   * maps, and the CPU composite freeze needs those maps. The forced rows below are rendered at
   * their own size regardless (preview is skipped for a forced row), so this only widens the
   * channel targets. */
  material_bake_layered_rows_ensure(bmain, ma, /*force_preview=*/true, forced, /*blocking=*/false);
}

namespace {

/**
 * Materials whose Freeze was pressed while a Material-row render was still landing, by session uid,
 * with the time the request stops being followed. Runtime only: it dies with the session and is
 * cleared before a file or an undo step replaces the material pointers.
 */
Map<uint32_t, double> &paint_layers_freeze_deferred()
{
  static Map<uint32_t, double> requests;
  return requests;
}

/** How long a deferred Freeze waits for its Material-row renders before it is dropped. */
constexpr double PAINT_LAYERS_FREEZE_DEFERRED_SECONDS = 180.0;

/** The last time a deferred Freeze asked for its row renders, so a refused render is not retried
 * every update. Keyed like #paint_layers_freeze_deferred. */
Map<uint32_t, double> &paint_layers_freeze_deferred_last_ensure()
{
  static Map<uint32_t, double> last;
  return last;
}

/** How many render attempts a deferred Freeze made. A row whose render keeps coming back without
 * the maps the composite needs (a source channel the render cannot produce) would otherwise retry
 * forever, and each attempt mints, purges and renames bake images. */
Map<uint32_t, int> &paint_layers_freeze_deferred_attempts()
{
  static Map<uint32_t, int> attempts;
  return attempts;
}

/** Renders one deferred Freeze may start before it gives up and tells the user. */
constexpr int PAINT_LAYERS_FREEZE_DEFERRED_ATTEMPTS_MAX = 3;

/**
 * Materials whose shader freeze ended without every channel, by session uid, with the time the CPU
 * retry stops being followed. The shader bake's done callback only records the uid: starting a
 * #wmJob from that callback would re-enter the job system on its own free path, so the main-thread
 * tick (#paint_layers_freeze_jobs_ensure) starts the CPU composite instead. Runtime only, cleared
 * with the other deferred requests before a file or an undo step replaces the material pointers.
 */
Map<uint32_t, double> &paint_layers_freeze_cpu_retry()
{
  static Map<uint32_t, double> requests;
  return requests;
}

/** How long a CPU retry after a failed shader freeze waits to start. */
constexpr double PAINT_LAYERS_FREEZE_CPU_RETRY_SECONDS = 120.0;

/**
 * The materials whose shared-stack freeze runs as a shader bake, by session uid. The bake is a
 * #WM_JOB_TYPE_MATERIAL_IMAGES_BAKE job, so #paint_layers_freeze_job_in_flight cannot find it with
 * the freeze job test; this set is its window-manager-side record. Runtime only, like the deferred
 * requests: a file or an undo step kills the bake through #paint_layers_freeze_pre.
 */
Set<uint32_t> &paint_layers_freeze_bake_in_flight()
{
  static Set<uint32_t> materials;
  return materials;
}

/**
 * The materials whose shader bake must not commit: a pre-callback kill (file load, undo, save) or
 * the start's own disposal of a bake that could not fill every target. The done callback consumes
 * the marker and aborts without a commit, notifier, undo step or error report, the same quiet
 * release the CPU job's `discard` flag gives. Runtime only, like the in-flight set.
 */
Set<uint32_t> &paint_layers_freeze_bake_discarded()
{
  static Set<uint32_t> materials;
  return materials;
}

/**
 * The materials whose deferred Freeze must start the CPU composite directly, by session uid. A
 * shader freeze that had to wait for Material-row maps already knows the shader path refused, so
 * retrying it on every deferred tick would re-run the whole preparation -- validation, view-pass
 * switch, channel images, blocks -- only to abort it again and fall back. Runtime only, cleared
 * with the other deferred requests before a file or an undo step replaces the materials.
 */
Set<uint32_t> &paint_layers_freeze_cpu_only()
{
  static Set<uint32_t> materials;
  return materials;
}

}  // namespace

PaintLayersFreezeBatchDecision paint_layers_freeze_batch_precheck(const int target_count,
                                                                const int size,
                                                                const bool retarget_supported)
{
  if (target_count <= 0) {
    return {false, "there is no object tile to bake"};
  }
  if (!retarget_supported) {
    return {false, "the stack's coordinates cannot be retargeted to the surface proxy"};
  }
  if (size <= 0 || size > BAKE_SURFACE_PROXY_MAX_SIDE) {
    return {false, "the surface proxy caps the bake side at 2048"};
  }
  const int64_t surface_bytes = int64_t(size) * size * PAINT_LAYERS_FREEZE_SURFACE_BYTES_PER_TEXEL;
  if (surface_bytes > PAINT_LAYERS_FREEZE_SURFACE_BYTES_MAX) {
    return {false, "one surface exceeds the surface proxy memory budget"};
  }
  return {true, "the object tiles fit the surface proxy memory budget"};
}

PaintLayersFreezeBatchDecision paint_layers_freeze_batch_decide(const int target_count,
                                                               const int size,
                                                               const bool retarget_supported,
                                                               const bool surfaces_built)
{
  /* The build gate is answerable only after the build, so it is checked before the pre-check's
   * accept reason -- a null surface is the reason to give when the other gates pass. */
  if (!surfaces_built) {
    const PaintLayersFreezeBatchDecision precheck = paint_layers_freeze_batch_precheck(
        target_count, size, retarget_supported);
    if (!precheck.shader) {
      return precheck;
    }
    return {false, "a surface could not be built"};
  }
  return paint_layers_freeze_batch_precheck(target_count, size, retarget_supported);
}

void paint_layers_freeze_defer(Main &bmain, Material &ma)
{
  paint_layers_freeze_deferred().add_overwrite(
      ma.id.session_uid, BLI_time_now_seconds() + PAINT_LAYERS_FREEZE_DEFERRED_SECONDS);
  paint_layers_freeze_deferred_attempts().remove(ma.id.session_uid);
  paint_layers_freeze_rows_ensure(bmain, ma);
}

void paint_layers_freeze_defer_cancel(const Material &ma)
{
  paint_layers_freeze_deferred().remove(ma.id.session_uid);
  paint_layers_freeze_deferred_last_ensure().remove(ma.id.session_uid);
  paint_layers_freeze_deferred_attempts().remove(ma.id.session_uid);
  paint_layers_freeze_cpu_only().remove(ma.id.session_uid);
}

/** The pending objects of a frozen material are rescanned at most this often, not every update. */
constexpr double paint_layers_freeze_pending_scan_seconds = 1.0;

/** A failed pending scan waits longer: a full block grid will not free itself on the next frame. */
constexpr double paint_layers_freeze_pending_retry_seconds = 5.0;

struct PaintLayersFreezeWMJob {
  enum class Mode {
    /** The first freeze, driven by #PaintLayersFreezeState. */
    Freeze,
    /** Add the missing objects of a per-object snapshot. */
    Pending,
  };

  Mode mode = Mode::Freeze;
  uint32_t material_session_uid = 0;
  wmJob *wm_job = nullptr;
  /** The window the progress belongs to; compared by address, never dereferenced after it may die. */
  wmWindow *window = nullptr;
  /** Owned by this job; the worker reports through it under the main-thread lock. */
  ReportList reports;
  /** Freeze mode: created by #paint_layers_freeze_init, on the main thread when the job starts. */
  PaintLayersFreezeState *state = nullptr;
  /** Pending mode: the objects to add, by `ID.session_uid`, resolved on each step. */
  Vector<uint32_t> object_session_uids;
  int object_index = 0;
  int objects_added = 0;
  bool cancelled = false;
  /** Set by the undo/load pre-callback: release the state without committing or pushing undo. */
  bool discard = false;
  /** The material was deleted while the job held its state: its pointers are no longer valid. */
  bool material_gone = false;
};

/**
 * The state of a shared-stack freeze that a shader bake is filling, handed to the bake as its
 * #MaterialBakeToImagesParams::on_finished_user_data. Ownership follows the `inside_call` protocol:
 * while the start function is still inside #material_bake_to_images, an inline completion only
 * records its verdict in the `*_inside_call` fields. Once the call returns, the start function
 * disposes the run and state itself on refusal or inline end, and hands both to the job only when
 * the bake was accepted; after that accepted return it must not touch either.
 */
struct PaintLayersFreezeBakeRun {
  PaintLayersFreezeState *state;
  uint32_t material_session_uid;
  /** The window the progress belongs to; only compared by address by the undo push. */
  wmWindow *window;
  /**
   * True while #material_bake_to_images is on the stack. An all-constant bake ends inline, inside
   * that call; the done callback must not commit before the caller has checked that the target set
   * was actually accepted, so it only records the verdict there.
   */
  bool inside_call = false;
  bool ended_inside_call = false;
  bool landed_inside_call = false;
  /** A user stop reported by the inline (job-less) end; always false, kept for symmetry. */
  bool cancelled_inside_call = false;
};

/**
 * The shared state and the running count of a per-object shader freeze. Every accepted object bake
 * holds a reference; the last done callback, or the start itself when nothing was accepted, frees
 * this and the state. Only the main thread touches it.
 */
struct PaintLayersFreezeObjectRuns {
  PaintLayersFreezeState *state;
  uint32_t material_session_uid;
  /** The window the progress belongs to; only compared by address by the undo push. */
  wmWindow *window;
  /** Everything the next object bake needs, resolved once by the preparation. */
  Main *bmain;
  Material *ma;
  wmWindowManager *wm;
  wmWindow *win;
  Vector<BakeTargetSpec> bake_targets;
  Vector<PaintLayersFreezeObjectTarget> targets;
  int next_target = 0;
  int size = 0;
  bool need_generated = false;
  /** The first surface, built by the start before the runs exist so its failure can still fall back
   * synchronously. The next launch consumes it. */
  std::shared_ptr<const PaintMaterialCompositeSurface> prepared_surface;
  /** A one-shot timer that starts the next object after the previous bake's job finished. A job may
   * not be started from the bake's own done callback (it runs in that job's free path). */
  bool timer_pending = false;
  /** Accepted bakes still to report: zero or one, since the chain runs one at a time. */
  int pending = 0;
  /** Objects whose bake could not be started, or whose accepted bake landed nothing. */
  int failed = 0;
  /** An object bake reported a user stop: the whole freeze is cancelled, not failed. */
  bool cancelled = false;
  /**
   * True while the launch is inside `material_bake_to_images`. An all-constant surface bake ends
   * inline, so a done callback can run before the call returns; it must only count down.
   */
  bool starting = false;
};

/** One object's surface bake; owned by its done callback. */
struct PaintLayersFreezeObjectJob {
  PaintLayersFreezeObjectRuns *runs;
};

/** The per-object chains whose next object waits for the main-thread tick, keyed by their timer
 * id (the runs address). Runtime only. */
static Map<uintptr_t, PaintLayersFreezeObjectRuns *> &paint_layers_freeze_object_runs_registry()
{
  static Map<uintptr_t, PaintLayersFreezeObjectRuns *> registry;
  return registry;
}

static void paint_layers_freeze_object_runs_finish(PaintLayersFreezeObjectRuns &runs);
static void paint_layers_freeze_object_runs_launch(PaintLayersFreezeObjectRuns &runs);

/** The one-shot main-thread tick that starts the next object after the previous bake ended. */
static double paint_layers_freeze_object_tick(uintptr_t uuid, void *user_data)
{
  auto *runs = static_cast<PaintLayersFreezeObjectRuns *>(user_data);
  runs->timer_pending = false;
  PaintLayersFreezeObjectRuns **stored = paint_layers_freeze_object_runs_registry().lookup_ptr(
      uuid);
  if (stored == nullptr || *stored != runs) {
    /* A kill (undo/load) already released the chain. */
    return -1.0;
  }
  paint_layers_freeze_object_runs_launch(*runs);
  return -1.0;
}

static void paint_layers_freeze_object_runs_schedule(PaintLayersFreezeObjectRuns &runs)
{
  runs.timer_pending = true;
  BLI_timer_register(reinterpret_cast<uintptr_t>(&runs),
                     paint_layers_freeze_object_tick,
                     &runs,
                     nullptr,
                     0.0,
                     false);
}

static void paint_layers_freeze_object_runs_cancel_all()
{
  Vector<PaintLayersFreezeObjectRuns *> runs_list;
  for (const auto item : paint_layers_freeze_object_runs_registry().items()) {
    runs_list.append(item.value);
  }
  for (PaintLayersFreezeObjectRuns *runs : runs_list) {
    runs->cancelled = true;
    if (runs->pending == 0) {
      /* No bake is running: the chain is waiting on its timer. */
      paint_layers_freeze_object_runs_finish(*runs);
    }
    /* A running bake's done callback finishes the chain when it reports. */
  }
}

static Material *paint_layers_freeze_material_find(Main &bmain, const uint32_t session_uid)
{
  for (Material &ma : bmain.materials) {
    if (ma.id.session_uid == session_uid) {
      return &ma;
    }
  }
  return nullptr;
}

static Object *paint_layers_freeze_object_find(Main &bmain, const uint32_t session_uid)
{
  for (Object &ob : bmain.objects) {
    if (ob.id.session_uid == session_uid) {
      return &ob;
    }
  }
  return nullptr;
}

/** Resolve the window a job was started for, if it still exists. */
static wmWindow *paint_layers_freeze_job_window(wmWindowManager &wm, const wmWindow *window)
{
  if (window == nullptr) {
    return nullptr;
  }
  for (wmWindow &win : wm.windows) {
    if (&win == window) {
      return &win;
    }
  }
  return nullptr;
}

bool paint_layers_freeze_job_in_flight(const wmWindowManager &wm, const Material &ma)
{
  if (paint_layers_freeze_bake_in_flight().contains(ma.id.session_uid)) {
    return true;
  }
  return WM_jobs_test(&wm, &ma, WM_JOB_TYPE_PAINT_LAYERS_FREEZE);
}

bool paint_layers_freeze_can_use_shader_bake(const Material &ma,
                                             const PaintLayersFreezeState &state)
{
  UNUSED_VARS(ma);
  /* Both scopes can be filled by the shader bake: a shared state by one square target set, a
   * per-object state by one surface render per object tile. What a prepared state cannot take is a
   * bake after it finished. Whether the stack's graph survives the surface proxy is only known when
   * a render runs; the per-object path reports that failure instead of refusing here. */
  return BKE_paint_layers_freeze_state_bake_pending(state);
}

/** Push the single memfile step a finished freeze or a batch of pending tiles deserves. */
static void paint_layers_freeze_undo_push(Main &bmain, wmWindow *win, const char *name)
{
  wmWindowManager *wm = static_cast<wmWindowManager *>(bmain.wm.first);
  if (wm == nullptr || win == nullptr) {
    /* Without a window there is no scene or screen to hang a memfile step on; the job may outlive
     * the window it was started from. Skipping the step beats pushing through an empty context. */
    return;
  }
  Scene *scene = WM_window_get_active_scene(win);
  if (scene == nullptr) {
    return;
  }
  /* A temporary context is the only way to reach the undo stack from a job callback; the operator
   * that started the job has already returned. `ED_undo_memfile_push` ignores the current mode
   * step and pushes a whole-file step, which is what the operator's own synchronous path does. */
  bContext *C = CTX_create();
  CTX_data_main_set(C, &bmain);
  CTX_wm_manager_set(C, wm);
  CTX_wm_window_set(C, win);
  CTX_data_scene_set(C, scene);
  ED_undo_memfile_push(C, name);
  CTX_free(C);
}

/** The name of the undo step a finished job pushes. */
static const char *paint_layers_freeze_undo_name(const PaintLayersFreezeWMJob &job)
{
  return job.mode == PaintLayersFreezeWMJob::Mode::Freeze ? "Freeze Material Stack" :
                                                            "Freeze Object Tiles";
}

/**
 * Create the freeze state when the job is actually about to run, on the main thread. Doing it here
 * instead of in the operator means a job that waits for a render cannot move the material's view
 * pass, fold its response values or allocate the channel images while the render still reads them.
 * A preparation that refuses finishes the state and leaves its reason in the job's reports; the
 * worker then finds nothing to do and the end callback shows it.
 */
static void paint_layers_freeze_init(void *customdata)
{
  PaintLayersFreezeWMJob &job = *static_cast<PaintLayersFreezeWMJob *>(customdata);
  if (job.mode != PaintLayersFreezeWMJob::Mode::Freeze) {
    return;
  }
  Main *bmain = G_MAIN;
  Material *ma = (bmain != nullptr) ?
                     paint_layers_freeze_material_find(*bmain, job.material_session_uid) :
                     nullptr;
  if (ma == nullptr) {
    BKE_report(&job.reports,
               RPT_ERROR,
               "The material was removed before the frozen stack could be captured");
    job.cancelled = true;
    return;
  }
  job.state = BKE_paint_layers_freeze_state_create(*bmain, *ma);
  if (BKE_paint_layers_freeze_state_finished(*job.state)) {
    /* Keep the state for the free path; move only its messages so the end callback can show them. */
    BKE_paint_layers_freeze_state_reports_move(*job.state, &job.reports);
  }
}

static void paint_layers_freeze_start(void *customdata, wmJobWorkerStatus *worker_status)
{
  PaintLayersFreezeWMJob &job = *static_cast<PaintLayersFreezeWMJob *>(customdata);
  if (job.discard) {
    return;
  }
  Main *bmain = G_MAIN;
  if (bmain == nullptr) {
    job.cancelled = true;
    return;
  }

  if (job.mode == PaintLayersFreezeWMJob::Mode::Freeze) {
    if (job.state == nullptr || BKE_paint_layers_freeze_state_finished(*job.state)) {
      return;
    }
    for (;;) {
      bool stop = false;
      WM_job_main_thread_lock_acquire(job.wm_job);
      stop = worker_status->stop || G.is_break;
      if (!stop && paint_layers_freeze_material_find(*bmain, job.material_session_uid) == nullptr) {
        /* The material and its snapshot were deleted between two steps. The state's pointers are
         * dangling; drop it without touching the material, and let the free callback release the
         * state's own storage. */
        job.material_gone = true;
        job.cancelled = true;
        stop = true;
      }
      if (!stop) {
        BKE_paint_layers_freeze_state_step(*job.state);
      }
      else if (!job.material_gone &&
               !BKE_paint_layers_freeze_state_finished(*job.state)) {
        /* Cancel is a real abort, not a pause: the material must not keep a half-built snapshot.
         * A deleted material has no live state to abort; its pointers are already gone. */
        BKE_paint_layers_freeze_state_abort(*job.state);
      }
      WM_job_main_thread_lock_release(job.wm_job);

      if (stop) {
        job.cancelled = true;
        break;
      }
      worker_status->progress = BKE_paint_layers_freeze_state_progress(*job.state);
      worker_status->do_update = true;
      if (BKE_paint_layers_freeze_state_finished(*job.state) ||
          BKE_paint_layers_freeze_state_composites_done(*job.state))
      {
        break;
      }
    }
    return;
  }

  /* Pending mode: one object per step. A failure (no free block, a linked object that slipped in)
   * stops the batch, but the objects already added are valid and stay. */
  while (job.object_index < job.object_session_uids.size()) {
    bool stop = false;
    WM_job_main_thread_lock_acquire(job.wm_job);
    stop = worker_status->stop || G.is_break;
    if (!stop) {
      Material *ma = paint_layers_freeze_material_find(*bmain, job.material_session_uid);
      Object *ob = paint_layers_freeze_object_find(
          *bmain, job.object_session_uids[job.object_index]);
      if (ma == nullptr) {
        /* The material was deleted while the job ran: nothing left to add to. */
        job.object_index = job.object_session_uids.size();
      }
      else if (ob != nullptr && BKE_paint_layers_frozen_object_pending_for(*ma, *ob)) {
        if (BKE_paint_layers_frozen_freeze_object(*bmain, *ma, *ob, &job.reports)) {
          job.objects_added++;
        }
        else {
          job.object_index = job.object_session_uids.size();
        }
      }
      job.object_index++;
    }
    WM_job_main_thread_lock_release(job.wm_job);

    if (stop) {
      job.cancelled = true;
      break;
    }
    worker_status->progress = std::min(
        1.0f,
        float(job.object_index) /
            float(std::max<int64_t>(job.object_session_uids.size(), 1)));
    worker_status->do_update = true;
  }
}

static void paint_layers_freeze_end(void *customdata)
{
  PaintLayersFreezeWMJob &job = *static_cast<PaintLayersFreezeWMJob *>(customdata);
  if (job.material_gone) {
    /* The material was deleted under the worker. Its snapshot and IDs are gone with it; release
     * only the state's own storage and do not touch any material pointer. */
    if (job.state != nullptr) {
      BKE_paint_layers_freeze_state_material_gone(*job.state);
      BKE_paint_layers_freeze_state_free(*job.state);
      job.state = nullptr;
    }
    return;
  }
  /* `endjob` runs for a normal completion and also for a kill (an undo or a file load kills every
   * job before it swaps the data). The stop flag is the only distinction the callback is given, and
   * a killed freeze must never commit or push undo into the operation that killed it. */
  const bool *stop_flag = (job.wm_job != nullptr) ? WM_jobs_stop_flag(job.wm_job) : nullptr;
  const bool killed = (stop_flag != nullptr && *stop_flag) || G.is_break;
  if (job.discard || killed) {
    /* Release the state now, while its IDs are still valid, and push nothing: the undo being
     * decoded owns the step the user will see. */
    if (job.state != nullptr && !job.material_gone &&
        !BKE_paint_layers_freeze_state_finished(*job.state))
    {
      BKE_paint_layers_freeze_state_abort(*job.state);
    }
    return;
  }
  Main *bmain = G_MAIN;
  if (bmain == nullptr) {
    return;
  }
  /* Check the material before the window: a closed window must not skip the material_gone branch
   * and leave the free callback aborting dangling state pointers. */
  if (job.mode == PaintLayersFreezeWMJob::Mode::Freeze &&
      paint_layers_freeze_material_find(*bmain, job.material_session_uid) == nullptr)
  {
    job.material_gone = true;
    if (job.state != nullptr) {
      BKE_paint_layers_freeze_state_material_gone(*job.state);
      BKE_paint_layers_freeze_state_free(*job.state);
      job.state = nullptr;
    }
    return;
  }
  wmWindowManager *wm = static_cast<wmWindowManager *>(bmain->wm.first);
  if (wm == nullptr) {
    return;
  }
  wmWindow *win = job.wm_job != nullptr ? paint_layers_freeze_job_window(*wm, job.window) :
                                          nullptr;

  if (job.mode == PaintLayersFreezeWMJob::Mode::Freeze) {
    if (paint_layers_freeze_material_find(*bmain, job.material_session_uid) == nullptr) {
      job.material_gone = true;
      if (job.state != nullptr) {
        BKE_paint_layers_freeze_state_material_gone(*job.state);
        BKE_paint_layers_freeze_state_free(*job.state);
        job.state = nullptr;
      }
      return;
    }
    const bool has_state = job.state != nullptr;
    if (has_state) {
      if (BKE_paint_layers_freeze_state_composites_done(*job.state)) {
        /* The heavy composites ran on the worker; building the frozen tree and creating its ID is
         * main-thread work, so the commit happens here. */
        BKE_paint_layers_freeze_state_commit(*job.state);
      }
      else if (!BKE_paint_layers_freeze_state_finished(*job.state)) {
        /* A cancel, or an abnormal end: release the half-built snapshot on the main thread. */
        BKE_paint_layers_freeze_state_abort(*job.state);
      }
    }
    const bool succeeded = has_state && BKE_paint_layers_freeze_state_succeeded(*job.state);
    if (has_state) {
      BKE_paint_layers_freeze_state_reports_move(*job.state, &job.reports);
    }
    if (succeeded) {
      Material *ma = paint_layers_freeze_material_find(*bmain, job.material_session_uid);
      const double size_mib = (ma != nullptr) ?
                                  double(BKE_paint_layers_frozen_size_bytes(*ma)) /
                                      (1024.0 * 1024.0) :
                                  0.0;
      WM_global_reportf(RPT_INFO, "The material stack is frozen (%.1f MiB)", size_mib);
      if (ma != nullptr) {
        WM_main_add_notifier(NC_MATERIAL | ND_SHADING, &ma->id);
      }
      paint_layers_freeze_undo_push(*bmain, win, paint_layers_freeze_undo_name(job));
    }
    else if (job.cancelled) {
      WM_global_report(RPT_WARNING, "Freeze cancelled; the material is still live");
    }
    else {
      WM_reports_from_reports_move(wm, &job.reports);
    }
    return;
  }

  if (job.objects_added > 0) {
    Material *ma = paint_layers_freeze_material_find(*bmain, job.material_session_uid);
    if (ma != nullptr) {
      WM_main_add_notifier(NC_MATERIAL | ND_SHADING, &ma->id);
      WM_global_reportf(RPT_INFO,
                        "Frozen tiles added for %d object(s)",
                        job.objects_added);
      paint_layers_freeze_undo_push(*bmain, win, paint_layers_freeze_undo_name(job));
    }
  }
  if (!job.reports.list.is_empty()) {
    WM_reports_from_reports_move(wm, &job.reports);
  }
}

static void paint_layers_freeze_free(void *customdata)
{
  PaintLayersFreezeWMJob &job = *static_cast<PaintLayersFreezeWMJob *>(customdata);
  if (job.state != nullptr) {
    /* A job killed before its worker or end callback ran never aborted its state. The callback is
     * on the main thread, and `wm_jobs_kill_job` holds the main-thread lock around it. A state
     * whose material was deleted must not touch that material: it releases its own IDs instead. */
    if (job.material_gone) {
      BKE_paint_layers_freeze_state_material_gone(*job.state);
    }
    else if (!BKE_paint_layers_freeze_state_finished(*job.state)) {
      BKE_paint_layers_freeze_state_abort(*job.state);
    }
    BKE_paint_layers_freeze_state_free(*job.state);
    job.state = nullptr;
  }
  BKE_reports_free(&job.reports);
  MEM_delete(&job);
}

/**
 * Publish the outcome of a finished freeze state: the size line, notifier and single undo step on
 * success, the state's own reason on failure. Frees nothing; the caller releases the state.
 */
static void paint_layers_freeze_state_publish(Main &bmain,
                                              Material &ma,
                                              PaintLayersFreezeState &state,
                                              wmWindow *window,
                                              const char *undo_name)
{
  const bool succeeded = BKE_paint_layers_freeze_state_succeeded(state);
  ReportList reports;
  BKE_reports_init(&reports, RPT_STORE);
  BKE_paint_layers_freeze_state_reports_move(state, &reports);

  wmWindowManager *wm = static_cast<wmWindowManager *>(bmain.wm.first);
  wmWindow *win = (wm != nullptr) ? paint_layers_freeze_job_window(*wm, window) : nullptr;

  if (succeeded) {
    const double size_mib = double(BKE_paint_layers_frozen_size_bytes(ma)) / (1024.0 * 1024.0);
    WM_global_reportf(RPT_INFO, "The material stack is frozen (%.1f MiB)", size_mib);
    WM_main_add_notifier(NC_MATERIAL | ND_SHADING, &ma.id);
    paint_layers_freeze_undo_push(bmain, win, undo_name);
  }
  else if (wm != nullptr && !reports.list.is_empty()) {
    /* The refused bake left its reason in the state: show it instead of a generic message. */
    WM_reports_from_reports_move(wm, &reports);
  }
  else {
    WM_global_report(RPT_WARNING, "Freeze cancelled; the material is still live");
  }
  BKE_reports_free(&reports);
}

/**
 * The one word the shader bake gives when it ends: commit the state it filled, publish the reports
 * and push the single undo step. Runs on the main thread, exactly once per accepted bake, and owns
 * \a run (and its state), which it frees.
 *
 * A killed, discarded or user-cancelled bake reports `landed` false and then only aborts: no commit,
 * notifier, undo step or error report may land in the operation being decoded, or be shown for a
 * fallback the editor chose itself. #paint_layers_freeze_pre marks the kill in
 * #paint_layers_freeze_bake_discarded, and so does the start when it disposes a bake that could not
 * cover every target; a progress-bar stop reaches here as \a cancelled.
 *
 * Any other `landed` false is a stack the shader bake could not fill. It too aborts quietly, without
 * an error, and records the material in #paint_layers_freeze_cpu_retry: the next main-thread tick
 * starts the CPU composite for it. A user cancel (\a cancelled) is not that: the bake landed nothing
 * because it was stopped, so the freeze aborts just as quietly but records no retry -- redoing the
 * same work on the CPU would ignore the cancel. A job may never be started or killed from this
 * callback, which can run from a bake's own free path.
 */
static void paint_layers_freeze_bake_finish(PaintLayersFreezeBakeRun &run,
                                            const bool landed,
                                            const bool cancelled)
{
  PaintLayersFreezeState &state = *run.state;
  const uint32_t material_session_uid = run.material_session_uid;
  const bool discarded = paint_layers_freeze_bake_discarded().remove(material_session_uid);
  paint_layers_freeze_bake_in_flight().remove(material_session_uid);

  Main *bmain = G_MAIN;
  Material *ma = (bmain != nullptr) ?
                     paint_layers_freeze_material_find(*bmain, material_session_uid) :
                     nullptr;
  if (ma == nullptr) {
    /* The material and its snapshot are gone: the state may not dereference them. */
    BKE_paint_layers_freeze_state_material_gone(state);
    BKE_paint_layers_freeze_state_free(state);
    MEM_delete(&run);
    return;
  }

  if (discarded || cancelled) {
    /* A kill (undo/save/load), the start's own disposal, or a user stop: release the half-built
     * snapshot without the "did not produce every channel" failure the bake's verdict would
     * otherwise add, and without a CPU retry -- a cancel is not a failure to route around. */
    BKE_paint_layers_freeze_state_abort(state);
    BKE_paint_layers_freeze_state_free(state);
    MEM_delete(&run);
    return;
  }

  if (!landed) {
    /* The bake ended without every target (a coordinate the surface proxy cannot carry, or a
     * channel the render skipped). Abort quietly and hand the freeze to the CPU composite from the
     * next main-thread tick: starting a job here, on a bake's own free path, would re-enter the
     * job system and double-free. */
    BKE_paint_layers_freeze_state_abort(state);
    paint_layers_freeze_cpu_retry().add_overwrite(
        material_session_uid,
        BLI_time_now_seconds() + PAINT_LAYERS_FREEZE_CPU_RETRY_SECONDS);
    WM_global_report(RPT_INFO, "Freeze will retry on the CPU");
    BKE_paint_layers_freeze_state_free(state);
    MEM_delete(&run);
    return;
  }

  BKE_paint_layers_freeze_state_bake_finish(state, landed);
  if (BKE_paint_layers_freeze_state_composites_done(state)) {
    /* The bake wrote every target image; building the frozen tree and creating its ID is
     * main-thread work, so the commit happens here. */
    BKE_paint_layers_freeze_state_commit(state);
  }
  else if (!BKE_paint_layers_freeze_state_finished(state)) {
    /* A cancelled or abnormal ending: release the half-built snapshot. */
    BKE_paint_layers_freeze_state_abort(state);
  }

  paint_layers_freeze_state_publish(*bmain, *ma, state, run.window, "Freeze Material Stack");

  BKE_paint_layers_freeze_state_free(state);
  MEM_delete(&run);
}

/**
 * The bake's done callback. An all-constant bake calls this before #material_bake_to_images returns;
 * the start function then decides whether the target set was complete and calls
 * #paint_layers_freeze_bake_finish itself, so the inline case does not commit an image that was
 * skipped. Every job ending runs it after the start has returned.
 */
static void paint_layers_freeze_bake_done(void *user_data,
                                          const bool landed,
                                          const bool cancelled)
{
  PaintLayersFreezeBakeRun &run = *static_cast<PaintLayersFreezeBakeRun *>(user_data);
  if (run.inside_call) {
    run.ended_inside_call = true;
    run.landed_inside_call = landed;
    run.cancelled_inside_call = cancelled;
    return;
  }
  paint_layers_freeze_bake_finish(run, landed, cancelled);
}

/**
 * Finish a per-object shader freeze after every accepted object bake reported (or after the start
 * found one that refused before a job was made). Commits only when no object failed; otherwise it
 * aborts quietly and records the material for a CPU retry, so the material stays live. A user stop
 * recorded in #PaintLayersFreezeObjectRuns::cancelled is not such a failure: it aborts just as
 * quietly but records no retry, since that would redo the work the user stopped. The last callback,
 * or the start when no bake was launched, calls this; both run on the main thread.
 *
 * A per-object bake that lands nothing because the surface proxy cannot carry the stack is not
 * retried on the CPU here: starting or killing a job from a done callback re-enters the job system
 * (the callback can run from a job's free path), which double-frees. #paint_layers_freeze_jobs_ensure
 * starts the CPU composite on its next tick instead.
 */
static void paint_layers_freeze_object_runs_finish(PaintLayersFreezeObjectRuns &runs)
{
  PaintLayersFreezeState &state = *runs.state;
  const uint32_t material_session_uid = runs.material_session_uid;
  const int failed = runs.failed;
  const bool discarded = paint_layers_freeze_bake_discarded().remove(material_session_uid);
  paint_layers_freeze_bake_in_flight().remove(material_session_uid);
  if (runs.timer_pending) {
    runs.timer_pending = false;
    BLI_timer_unregister(reinterpret_cast<uintptr_t>(&runs));
  }
  paint_layers_freeze_object_runs_registry().remove(reinterpret_cast<uintptr_t>(&runs));

  Main *bmain = G_MAIN;
  Material *ma = (bmain != nullptr) ?
                     paint_layers_freeze_material_find(*bmain, material_session_uid) :
                     nullptr;
  if (ma == nullptr) {
    /* The material and its snapshot are gone: the state may not dereference them. */
    BKE_paint_layers_freeze_state_material_gone(state);
    BKE_paint_layers_freeze_state_free(state);
    MEM_delete(&runs);
    return;
  }

  if (discarded || runs.cancelled) {
    /* A kill (undo/save/load) or a user stop: release the half-built snapshot without a failure
     * report and without a CPU retry, which would only redo the work the user just stopped. */
    BKE_paint_layers_freeze_state_abort(state);
    BKE_paint_layers_freeze_state_free(state);
    MEM_delete(&runs);
    return;
  }

  if (failed > 0) {
    /* A surface bake did not land (a coordinate the proxy cannot carry, or an object that vanished
     * after the batch was admitted). Abort quietly and let the next main-thread tick retry the
     * freeze on the CPU composite: a job may never be started from this callback. */
    BKE_paint_layers_freeze_state_abort(state);
    paint_layers_freeze_cpu_retry().add_overwrite(
        material_session_uid,
        BLI_time_now_seconds() + PAINT_LAYERS_FREEZE_CPU_RETRY_SECONDS);
    WM_global_report(RPT_INFO, "Freeze will retry on the CPU");
    BKE_paint_layers_freeze_state_free(state);
    MEM_delete(&runs);
    return;
  }

  BKE_paint_layers_freeze_state_bake_finish(state, true);
  if (BKE_paint_layers_freeze_state_composites_done(state)) {
    /* Every object block is written and every target alive: the commit is main-thread work. */
    BKE_paint_layers_freeze_state_commit(state);
  }
  else if (!BKE_paint_layers_freeze_state_finished(state)) {
    BKE_paint_layers_freeze_state_abort(state);
  }

  paint_layers_freeze_state_publish(
      *bmain, *ma, state, runs.window, "Freeze Material Stack");

  BKE_paint_layers_freeze_state_free(state);
  MEM_delete(&runs);
}

/**
 * One object's surface bake ended. Count it down; the next one starts from a main-thread timer,
 * never from here: this can run from a bake's free path, where starting a job would re-enter the
 * job system. The last one finishes the freeze.
 *
 * \a cancelled marks a user stop: the freeze as a whole is then cancelled, so the finish aborts
 * quietly and no CPU retry is recorded. Only a genuine failure counts toward #failed.
 */
static void paint_layers_freeze_object_done(void *user_data,
                                            const bool landed,
                                            const bool cancelled)
{
  auto *job = static_cast<PaintLayersFreezeObjectJob *>(user_data);
  PaintLayersFreezeObjectRuns &runs = *job->runs;
  MEM_delete(job);

  runs.pending--;
  if (cancelled) {
    runs.cancelled = true;
  }
  else if (!landed) {
    runs.failed++;
  }
  if (runs.pending > 0 || runs.starting) {
    /* The launch still owns the runs: it continues after the call returns. */
    return;
  }
  if (runs.cancelled || runs.failed > 0 || runs.next_target >= runs.targets.size()) {
    paint_layers_freeze_object_runs_finish(runs);
    return;
  }
  paint_layers_freeze_object_runs_schedule(runs);
}

/**
 * Whether any row of \a ma's stack -- a correction or mask item included -- holds a generator that
 * reads the Generated space. That is the only consumer of the surface's orco grid, so a stack
 * without one builds its surfaces a third smaller (#BKE_paint_layers_gradient_surface_build).
 */
static bool paint_layers_freeze_stack_needs_generated(const Material &ma)
{
  bool needed = false;
  BKE_paint_layers_foreach(
      ma, [&](const MaterialPaintLayer &row, const MaterialPaintLayer * /*parent*/) {
        if (BKE_paint_layers_generator_subtree_holds_generated(row)) {
          needed = true;
          return false;
        }
        return true;
      });
  return needed;
}

/** Build the one surface a target bakes through, or null when the object can no longer supply it. */
static std::shared_ptr<const PaintMaterialCompositeSurface> paint_layers_freeze_object_surface_build(
    const PaintLayersFreezeObjectTarget &object_target,
    const int size,
    const bool need_generated)
{
  Object *object = object_target.object;
  Mesh *mesh = (object != nullptr && object->type == OB_MESH && object->data != nullptr &&
                GS(object->data->name) == ID_ME) ?
                   id_cast<Mesh *>(object->data) :
                   nullptr;
  if (mesh == nullptr || object_target.uv_map_name == nullptr) {
    return nullptr;
  }
  return BKE_paint_layers_gradient_surface_build(*object,
                                                 *mesh,
                                                 object_target.uv_map_name,
                                                 size,
                                                 BKE_paint_composite_island_padding(size),
                                                 need_generated,
                                                 object_target.uv_tile);
}

/**
 * Start the next object's surface bake of the chain, or finish it when every target is done. One
 * bake is alive at a time: its surface, its localized material and its job are released before the
 * next is built, so peak memory follows one object rather than the whole batch.
 */
static void paint_layers_freeze_object_runs_launch(PaintLayersFreezeObjectRuns &runs)
{
  if (runs.cancelled || runs.failed > 0 || runs.next_target >= runs.targets.size()) {
    paint_layers_freeze_object_runs_finish(runs);
    return;
  }
  /* The chain may wait for a main-thread tick between two bakes, and the window it was started
   * from can be closed in that gap. Its raw `win` is then dangling: resolve it against the live
   * manager before launching anything, and finish quietly when it is gone. */
  if (runs.wm == nullptr || paint_layers_freeze_job_window(*runs.wm, runs.win) == nullptr) {
    runs.cancelled = true;
    paint_layers_freeze_object_runs_finish(runs);
    return;
  }
  const PaintLayersFreezeObjectTarget &object_target = runs.targets[runs.next_target];
  std::shared_ptr<const PaintMaterialCompositeSurface> surface = std::move(
      runs.prepared_surface);
  if (surface == nullptr) {
    surface = paint_layers_freeze_object_surface_build(
        object_target, runs.size, runs.need_generated);
  }
  if (surface == nullptr) {
    /* No UVs, an empty surface or one above the proxy's side limit. The objects already baked live
     * in the state, which the finish releases; the CPU retry then freezes the whole stack. */
    runs.failed++;
    paint_layers_freeze_object_runs_finish(runs);
    return;
  }

  runs.next_target++;
  auto *job = MEM_new<PaintLayersFreezeObjectJob>(__func__);
  job->runs = &runs;
  const int image_tile = object_target.image_tile;

  MaterialBakeToImagesParams params;
  params.material = runs.ma;
  params.targets = runs.bake_targets;
  params.blocking = false;
  params.reuse_existing = true;
  params.size = runs.size;
  params.set_material = runs.ma;
  params.tiles = Span<const int>(&image_tile, 1);
  params.job_name = "Freezing object tiles...";
  /* Keyed on the material and in its own job type: the status bar finds the chain by the material,
   * and a second freeze cannot replace the running job's slot. Only one object bake is alive at a
   * time, so the material key does not restart an earlier object. */
  params.job_owner = runs.ma;
  params.object_freeze_job = true;
  params.freeze_targets = true;
  params.on_finished = paint_layers_freeze_object_done;
  params.on_finished_user_data = job;
  params.surface = surface.get();
  params.uv_tile = object_target.uv_tile;
  params.image_tile = object_target.image_tile;

  /* Count it before the call: an all-constant surface bake reports inline, inside the call. */
  runs.pending = 1;
  runs.starting = true;
  const MaterialBakeToImagesResult result = material_bake_to_images(
      *runs.bmain, runs.wm, runs.win, params);
  runs.starting = false;
  if (!result.ok) {
    /* Preflight refused: no target was made and no callback will run. */
    runs.pending = 0;
    runs.failed++;
    MEM_delete(job);
    paint_layers_freeze_object_runs_finish(runs);
    return;
  }

  /* Every channel the state made must be a target the bake actually made; a channel the
   * Principled resolver skipped would leave its block tile empty. The accepted job (if any) is
   * left to report, and the failure count makes the finish abort instead of committing a hole. */
  for (const BakeTargetSpec &spec : runs.bake_targets) {
    if (!result.created_channels.contains(spec.channel)) {
      runs.failed++;
      break;
    }
  }

  if (runs.pending == 0) {
    /* The bake ended inline: no callback will come back, so the chain continues here. */
    paint_layers_freeze_object_runs_launch(runs);
  }
}

/**
 * Start the chain of one surface bake per (object, UV tile) of the prepared per-object shader
 * state. Surface building and #material_bake_to_images both run on this (main) thread; the bake's
 * done callback only counts down and schedules the next object on a main-thread tick. Returns false,
 * with \a state already released, when the batch is refused or its first surface cannot be built:
 * the caller then falls back to the CPU composite, which can still freeze the stack. True means the
 * runs struct owns the state from here, including the case where every bake ended inline.
 *
 * The batch is admitted only when the surface proxy can carry the stack and one surface fits
 * #PAINT_LAYERS_FREEZE_SURFACE_BYTES_MAX. Only the first surface is built before the first job
 * starts; every later one is built when its turn comes, so a later failure aborts into the CPU retry
 * without having held the whole batch in memory.
 */
static bool paint_layers_freeze_object_jobs_start(wmWindowManager &wm,
                                                  wmWindow *win,
                                                  Main &bmain,
                                                  Material &ma,
                                                  PaintLayersFreezeState *state)
{
  /** More objects than one screenful of progress, or than a sane batch of renders: CPU is better. */
  constexpr int objects_max = 16;

  const Span<const PaintLayersFreezeObjectTarget> object_targets =
      BKE_paint_layers_freeze_state_object_targets(*state);
  const int size = BKE_paint_layers_freeze_state_size(*state);
  /* The cheap refusal first: a proxy the graph cannot use, a side the proxy cannot carry, or a
   * surface the budget cannot hold must not allocate one at all. The surface-build gate is only
   * answerable after the build, so the pre-check leaves it out; the first build below refuses a
   * stack the proxy cannot carry. */
  const PaintLayersFreezeBatchDecision precheck = paint_layers_freeze_batch_precheck(
      int(object_targets.size()), size, bake_surface_coordinates_supported(ma));
  if (!precheck.shader || object_targets.size() > objects_max) {
    BKE_paint_layers_freeze_state_abort(*state);
    BKE_paint_layers_freeze_state_free(*state);
    return false;
  }

  Vector<BakeTargetSpec> bake_targets;
  const Span<const PaintLayersFreezeTarget> baked = BKE_paint_layers_freeze_state_targets(*state);
  bake_targets.reserve(baked.size());
  for (const PaintLayersFreezeTarget &target : baked) {
    BakeTargetSpec spec;
    spec.channel = eMaterialPaintChannel(target.channel);
    spec.existing = target.image;
    /* The images belong to the freeze state, not to a bake link. */
    spec.detached = true;
    bake_targets.append(spec);
  }

  const bool need_generated = paint_layers_freeze_stack_needs_generated(ma);
  /* Build the first surface before the chain exists: a stack the proxy cannot carry falls back to
   * the CPU synchronously, with no snapshot half-started. */
  std::shared_ptr<const PaintMaterialCompositeSurface> first_surface =
      paint_layers_freeze_object_surface_build(object_targets[0], size, need_generated);
  if (first_surface == nullptr) {
    BKE_paint_layers_freeze_state_abort(*state);
    BKE_paint_layers_freeze_state_free(*state);
    return false;
  }

  auto *runs = MEM_new<PaintLayersFreezeObjectRuns>(__func__);
  runs->state = state;
  runs->material_session_uid = ma.id.session_uid;
  runs->window = win;
  runs->bmain = &bmain;
  runs->ma = &ma;
  runs->wm = &wm;
  runs->win = win;
  runs->bake_targets = std::move(bake_targets);
  runs->targets.clear();
  runs->targets.reserve(object_targets.size());
  for (const PaintLayersFreezeObjectTarget &target : object_targets) {
    runs->targets.append(target);
  }
  runs->size = size;
  runs->need_generated = need_generated;
  runs->prepared_surface = std::move(first_surface);

  paint_layers_freeze_object_runs_registry().add(reinterpret_cast<uintptr_t>(runs), runs);
  /* Before the first call, because an all-constant bake ends inline: its done callback is what
   * removes the uid again. */
  paint_layers_freeze_bake_in_flight().add(ma.id.session_uid);

  paint_layers_freeze_object_runs_launch(*runs);
  return true;
}

/**
 * Start the full freeze of \a ma on the CPU composite job. The preparation (validation, the view
 * pass, the channel images and their tiles) runs in the job's main-thread init callback, when the job
 * actually starts; the composites and the commit then run on the worker under the main-thread lock.
 * Returns false when a job is already running, a bake owns the material, or there is no window, with
 * the reason in \a reports. A preparation that refuses is reported by the job's end callback.
 */
static bool paint_layers_freeze_cpu_job_start(wmWindowManager &wm,
                                              wmWindow *win,
                                              Main &bmain,
                                              Material &ma,
                                              ReportList *reports)
{
  UNUSED_VARS(bmain);
  if (win == nullptr) {
    BKE_report(reports, RPT_ERROR, "Freezing on a worker needs a window");
    return false;
  }
  if (paint_layers_freeze_job_in_flight(wm, ma)) {
    BKE_report(reports, RPT_WARNING, "The material stack is already being frozen");
    return false;
  }
  if (paint_layers_bake_jobs_in_flight(wm, ma)) {
    BKE_report(reports,
               RPT_ERROR,
               "The freeze cannot start while a bake of this material is running");
    return false;
  }
  /* A stop pressed on an earlier bake leaves the shared break flag set; that must not abort this
   * job before its first step. */
  G.is_break = false;

  auto *job = MEM_new<PaintLayersFreezeWMJob>(__func__);
  job->mode = PaintLayersFreezeWMJob::Mode::Freeze;
  job->material_session_uid = ma.id.session_uid;
  job->window = win;
  BKE_reports_init(&job->reports, RPT_STORE);

  wmJob *wm_job = WM_jobs_get(&wm,
                              win,
                              &ma,
                              "Freezing paint layers...",
                              WM_JOB_EXCL_RENDER | WM_JOB_PROGRESS,
                              WM_JOB_TYPE_PAINT_LAYERS_FREEZE);
  job->wm_job = wm_job;
  WM_jobs_customdata_set(wm_job, job, paint_layers_freeze_free);
  WM_jobs_timer(wm_job, 0.2, NC_MATERIAL, NC_MATERIAL);
  WM_jobs_callbacks(
      wm_job, paint_layers_freeze_start, paint_layers_freeze_init, nullptr, paint_layers_freeze_end);
  WM_jobs_start(&wm, wm_job);
  return true;
}

/** What a shader-refused freeze did when it was handed to the CPU composite. */
enum class PaintLayersFreezeCpuFallbackResult {
  /** A CPU composite job was started. */
  Started,
  /** The CPU preparation would wait for a rendered map: the freeze is queued and will retry. */
  Deferred,
  /** The CPU composite refused the stack; its reason is in the reports. */
  Refused,
};

/**
 * Hand a freeze the shader path could not serve to the CPU composite, which reads the rendered maps
 * of every enabled Material row -- including the Live rows the shader bake would have evaluated from
 * the source graph itself. When one of those maps is still missing the CPU job's preparation would
 * refuse, so record a deferred freeze (#paint_layers_freeze_defer) instead, which
 * #paint_layers_freeze_jobs_ensure starts once the maps land.
 */
static PaintLayersFreezeCpuFallbackResult paint_layers_freeze_cpu_fallback(
    wmWindowManager &wm, wmWindow *win, Main &bmain, Material &ma, ReportList *reports)
{
  if (!BKE_paint_layers_frozen_material_rows_ready(ma)) {
    const uint32_t uid = ma.id.session_uid;
    const double now = BLI_time_now_seconds();
    /* Keep an existing deferral's deadline: a render that never lands still expires. A direct
     * operator call has none yet and records one here. */
    if (!paint_layers_freeze_deferred().contains(uid)) {
      paint_layers_freeze_deferred().add_overwrite(
          uid, now + PAINT_LAYERS_FREEZE_DEFERRED_SECONDS);
      paint_layers_freeze_deferred_last_ensure().remove(uid);
      paint_layers_freeze_deferred_attempts().remove(uid);
    }
    /* The shader path already refused this stack; the retry that follows the row renders must not
     * prepare it again. */
    paint_layers_freeze_cpu_only().add(uid);
    /* Rate-limit the renders like the deferred tick's own loop: a refused render is not retried on
     * every update, and a render that keeps landing without the maps the composite needs is not
     * retried forever. */
    const double *last = paint_layers_freeze_deferred_last_ensure().lookup_ptr(uid);
    const int tries = paint_layers_freeze_deferred_attempts().lookup_default(uid, 0);
    if ((last == nullptr || *last + 2.0 <= now) &&
        tries < PAINT_LAYERS_FREEZE_DEFERRED_ATTEMPTS_MAX)
    {
      paint_layers_freeze_rows_ensure(bmain, ma);
      paint_layers_freeze_deferred_attempts().add_overwrite(uid, tries + 1);
      paint_layers_freeze_deferred_last_ensure().add_overwrite(uid, now);
    }
    return PaintLayersFreezeCpuFallbackResult::Deferred;
  }
  return paint_layers_freeze_cpu_job_start(wm, win, bmain, ma, reports) ?
             PaintLayersFreezeCpuFallbackResult::Started :
             PaintLayersFreezeCpuFallbackResult::Refused;
}

bool paint_layers_freeze_job_start(wmWindowManager &wm,
                                   wmWindow *win,
                                   Main &bmain,
                                   Material &ma,
                                   ReportList *reports,
                                   bool *r_deferred)
{
  if (r_deferred != nullptr) {
    *r_deferred = false;
  }
  /* A shader refuse goes to the CPU composite; this returns true only when a job started and marks
   * *r_deferred for a deferral so the operator can report it as a queued freeze, not a cancel. */
  const auto fall_back_to_cpu = [&]() -> bool {
    const PaintLayersFreezeCpuFallbackResult result = paint_layers_freeze_cpu_fallback(
        wm, win, bmain, ma, reports);
    if (result == PaintLayersFreezeCpuFallbackResult::Deferred && r_deferred != nullptr) {
      *r_deferred = true;
    }
    return result == PaintLayersFreezeCpuFallbackResult::Started;
  };

  if (win == nullptr) {
    BKE_report(reports, RPT_ERROR, "Freezing on a worker needs a window");
    return false;
  }
  if (paint_layers_freeze_job_in_flight(wm, ma)) {
    BKE_report(reports, RPT_WARNING, "The material stack is already being frozen");
    return false;
  }
  if (paint_layers_bake_jobs_in_flight(wm, ma)) {
    BKE_report(reports,
               RPT_ERROR,
               "The freeze cannot start while a bake of this material is running");
    return false;
  }
  /* A stop pressed on an earlier bake leaves the shared break flag set; that must not abort this
   * job before its first step. */
  G.is_break = false;

  /* A fresh freeze owns the material's record: drop a discard marker a previous kill may have
   * left, or its own bake ending would silently abort. A pending CPU retry is served by this freeze
   * instead. */
  paint_layers_freeze_bake_discarded().remove(ma.id.session_uid);
  paint_layers_freeze_cpu_retry().remove(ma.id.session_uid);

  /* The preparation that the shader bake needs (validation, the view pass, the images and tiles)
   * runs here, on the main thread; the bake then fills those images and reports back. A per-object
   * stack is no exception: it prepares the block layout here and then starts one surface bake per
   * object tile. */
  PaintLayersFreezeState *state = BKE_paint_layers_freeze_state_create(
      bmain, ma, PaintLayersFreezeBackend::ShaderBake);
  if (BKE_paint_layers_freeze_state_finished(*state)) {
    /* The shader preparation refused: nothing to bake, mixed channel sizes, a validation the CPU
     * path may still pass. Release what it made and let the CPU job re-validate and report its own
     * refusal for a stack the CPU cannot freeze either. */
    BKE_paint_layers_freeze_state_abort(*state);
    BKE_paint_layers_freeze_state_free(*state);
    return fall_back_to_cpu();
  }
  if (!paint_layers_freeze_can_use_shader_bake(ma, *state)) {
    /* The state is not waiting for a bake (defensive: the preparation above checks this). */
    BKE_paint_layers_freeze_state_abort(*state);
    BKE_paint_layers_freeze_state_free(*state);
    return fall_back_to_cpu();
  }
  if (BKE_paint_layers_freeze_state_per_object(*state)) {
    /* A per-object snapshot lays a block per object; one square target set cannot fill it. Start a
     * surface bake per object tile, or hand the freeze to the CPU composite when the preparation
     * gave no tile to bake, when there are more than the batch handles, or when no bake was
     * accepted at all (the state is released by then). */
    if (!paint_layers_freeze_object_jobs_start(wm, win, bmain, ma, state)) {
      return fall_back_to_cpu();
    }
    return true;
  }

  Vector<BakeTargetSpec> targets;
  const Span<const PaintLayersFreezeTarget> baked =
      BKE_paint_layers_freeze_state_targets(*state);
  targets.reserve(baked.size());
  for (const PaintLayersFreezeTarget &target : baked) {
    BakeTargetSpec spec;
    spec.channel = eMaterialPaintChannel(target.channel);
    spec.existing = target.image;
    /* The images belong to the freeze state, not to a bake link: nothing may find them back or
     * release them through one. */
    spec.detached = true;
    targets.append(spec);
  }

  auto *run = MEM_new<PaintLayersFreezeBakeRun>(__func__);
  run->state = state;
  run->material_session_uid = ma.id.session_uid;
  run->window = win;

  /* Before the call, because an all-constant bake ends inline: its done callback is what removes
   * the uid again. */
  paint_layers_freeze_bake_in_flight().add(ma.id.session_uid);

  MaterialBakeToImagesParams params;
  params.material = &ma;
  params.targets = targets;
  params.blocking = false;
  params.reuse_existing = true;
  params.size = BKE_paint_layers_freeze_state_size(*state);
  params.set_material = &ma;
  params.tiles = BKE_paint_layers_freeze_state_tiles(*state);
  params.job_name = "Freezing paint layers...";
  params.job_owner = &ma;
  params.freeze_targets = true;
  params.on_finished = paint_layers_freeze_bake_done;
  params.on_finished_user_data = run;
  run->inside_call = true;
  const MaterialBakeToImagesResult result = material_bake_to_images(bmain, &wm, win, params);
  run->inside_call = false;

  /* Every target the state made must be a target the bake actually made; a channel the Principled
   * resolver skips is not in `created_channels`, and committing its unwritten image would freeze a
   * hole. */
  bool every_target_created = true;
  for (const BakeTargetSpec &spec : targets) {
    if (!result.created_channels.contains(spec.channel)) {
      every_target_created = false;
      break;
    }
  }

  if (!result.ok) {
    /* Preflight refused: no target was made, so no callback ran (freeze passes no `before_render`,
     * the only accepted-with-a-callback refusal). The state and run are still ours. */
    paint_layers_freeze_bake_in_flight().remove(ma.id.session_uid);
    BKE_paint_layers_freeze_state_abort(*state);
    BKE_paint_layers_freeze_state_free(*state);
    MEM_delete(run);
    return fall_back_to_cpu();
  }

  if (!every_target_created) {
    /* Some target is a channel the shader resolver refused. The CPU composite handles those, so
     * hand the freeze over to it. */
    if (run->ended_inside_call) {
      /* Job-less inline end: nothing else will report, so release it here. */
      paint_layers_freeze_bake_in_flight().remove(ma.id.session_uid);
      BKE_paint_layers_freeze_state_abort(*state);
      BKE_paint_layers_freeze_state_free(*state);
      MEM_delete(run);
    }
    else {
      /* A bake job is live. Mark it discarded and dispose it; its own free path then aborts the
       * state and frees the run without committing or reporting. */
      paint_layers_freeze_bake_discarded().add(ma.id.session_uid);
      WM_jobs_kill_type(&wm, &ma, WM_JOB_TYPE_MATERIAL_IMAGES_BAKE);
    }
    return fall_back_to_cpu();
  }

  if (run->ended_inside_call) {
    /* The all-constant bake filled every target before returning: commit it now, since no job will
     * come back with the ending. It never had a job, so a cancel is impossible here. */
    paint_layers_freeze_bake_finish(
        *run, run->landed_inside_call, run->cancelled_inside_call);
  }
  /* Accepted: a job ending (or the inline finish above) owns the state and the run from here. Do
   * not touch either. */
  return true;
}

/**
 * Mark a freeze job for release without a commit or an undo push. `WM_jobs_kill_type_if` calls this
 * for every job of the freeze type just before it kills it.
 */
static bool paint_layers_freeze_job_discard(void *customdata, void (*free_fn)(void *))
{
  if (free_fn != paint_layers_freeze_free) {
    return false;
  }
  static_cast<PaintLayersFreezeWMJob *>(customdata)->discard = true;
  return true;
}

/**
 * The kill predicate for a shader-bake freeze. #paint_layers_freeze_pre marks the in-flight uids as
 * discarded before it kills, so the job's free callback reports `landed` false into a quiet abort;
 * this predicate only has to tell a freeze bake from the ordinary bakes of the same type.
 */
static bool paint_layers_freeze_bake_kill(void *customdata, void (*free_fn)(void *))
{
  UNUSED_VARS(free_fn);
  return material_bake_job_is_freeze(customdata);
}

/**
 * Release every freeze job before a file load or an undo/redo replaces the materials the job holds.
 * The job's own end callback would otherwise push an undo step into the operation being decoded, and
 * a still-running worker would read the old pointers after the swap.
 */
static void paint_layers_freeze_pre(Main *bmain,
                                    PointerRNA ** /*pointers*/,
                                    const int /*pointers_num*/,
                                    void * /*arg*/)
{
  /* Stop every per-object chain first: a chain waiting on its main-thread tick has no wmJob for the
   * kill below to find. A running bake's done callback finishes its own chain. */
  paint_layers_freeze_object_runs_cancel_all();
  /* A deferred Freeze belongs to the data being replaced: drop it before the swap so it can never
   * start against the loaded (or undone) materials. */
  paint_layers_freeze_deferred().clear();
  paint_layers_freeze_deferred_last_ensure().clear();
  paint_layers_freeze_deferred_attempts().clear();
  paint_layers_freeze_cpu_only().clear();
  /* A CPU retry names a material of the file or undo step being replaced; it must not start against
   * the loaded data. */
  paint_layers_freeze_cpu_retry().clear();
  if (bmain == nullptr || bmain->wm.is_empty()) {
    return;
  }
  wmWindowManager *wm = static_cast<wmWindowManager *>(bmain->wm.first);
  /* Mark the shader-bake freezes as discarded *before* killing them: their done callback would
   * otherwise add the "did not produce every channel" failure for a bake the pre-callback is
   * cancelling on purpose. The marker is consumed by that callback. */
  for (const uint32_t material_session_uid : paint_layers_freeze_bake_in_flight()) {
    paint_layers_freeze_bake_discarded().add(material_session_uid);
  }
  WM_jobs_kill_type_if(wm, WM_JOB_TYPE_PAINT_LAYERS_FREEZE, paint_layers_freeze_job_discard);
  /* A shared-stack freeze is a material-images bake whose targets are the freeze state's own
   * images. Kill it too, before the swap; its done callback then aborts without a commit or undo. */
  WM_jobs_kill_type_if(wm, WM_JOB_TYPE_MATERIAL_IMAGES_BAKE, paint_layers_freeze_bake_kill);
  /* One object tile of a per-object chain runs in its own type so the status bar sees it. */
  WM_jobs_kill_type_if(wm, WM_JOB_TYPE_PAINT_LAYERS_OBJECT_BAKE, paint_layers_freeze_bake_kill);
}

/**
 * A save keeps the same materials, so a deferred Freeze and its CPU retry must survive it. An
 * active freeze, however, owns channel images that are not yet in a committed snapshot: letting the
 * save write them would pack a partial snapshot and orphan its images in the file. Cancel only the
 * running jobs and chains; the queued requests stay.
 */
static void paint_layers_freeze_save_pre(Main *bmain,
                                         PointerRNA ** /*pointers*/,
                                         const int /*pointers_num*/,
                                         void * /*arg*/)
{
  const bool had_freeze = !paint_layers_freeze_bake_in_flight().is_empty();
  paint_layers_freeze_object_runs_cancel_all();
  if (bmain != nullptr && !bmain->wm.is_empty()) {
    wmWindowManager *wm = static_cast<wmWindowManager *>(bmain->wm.first);
    for (const uint32_t material_session_uid : paint_layers_freeze_bake_in_flight()) {
      paint_layers_freeze_bake_discarded().add(material_session_uid);
    }
    WM_jobs_kill_type_if(wm, WM_JOB_TYPE_PAINT_LAYERS_FREEZE, paint_layers_freeze_job_discard);
    WM_jobs_kill_type_if(wm, WM_JOB_TYPE_MATERIAL_IMAGES_BAKE, paint_layers_freeze_bake_kill);
    WM_jobs_kill_type_if(wm, WM_JOB_TYPE_PAINT_LAYERS_OBJECT_BAKE, paint_layers_freeze_bake_kill);
  }
  if (had_freeze) {
    WM_global_report(RPT_WARNING,
                     "The freeze was cancelled to save the file; freeze the material again");
  }
}

void paint_layers_freeze_callbacks_init()
{
  /* Load and undo replace the data a deferred Freeze or a CPU retry names, so they are dropped
   * before the swap. A save keeps them: only the jobs actually writing a snapshot are cancelled. */
  for (const eCbEvent type : {BKE_CB_EVT_LOAD_PRE, BKE_CB_EVT_UNDO_PRE, BKE_CB_EVT_REDO_PRE})
  {
    bCallbackFuncStore *store = MEM_new<bCallbackFuncStore>(__func__);
    store->alloc = true;
    store->arg = nullptr;
    store->func = paint_layers_freeze_pre;
    BKE_callback_add(store, type);
  }
  bCallbackFuncStore *save_store = MEM_new<bCallbackFuncStore>(__func__);
  save_store->alloc = true;
  save_store->arg = nullptr;
  save_store->func = paint_layers_freeze_save_pre;
  BKE_callback_add(save_store, BKE_CB_EVT_SAVE_PRE);
}

/**
 * Start a job that adds the objects \a ma's per-object snapshot is missing. Returns false when
 * nothing is pending, a job or bake is running, or no pending object can take a tile.
 */
static bool paint_layers_freeze_pending_job_start(wmWindowManager &wm,
                                                  wmWindow *win,
                                                  Main &bmain,
                                                  Material &ma)
{
  if (win == nullptr || !ID_IS_EDITABLE(&ma.id) || ID_IS_OVERRIDE_LIBRARY(&ma.id) ||
      paint_layers_freeze_job_in_flight(wm, ma) || paint_layers_bake_jobs_in_flight(wm, ma))
  {
    return false;
  }
  Vector<uint32_t> object_uids;
  for (Object &ob : bmain.objects) {
    if (BKE_paint_layers_frozen_object_can_receive(ob) &&
        BKE_paint_layers_frozen_object_pending_for(ma, ob))
    {
      object_uids.append(ob.id.session_uid);
    }
  }
  if (object_uids.is_empty()) {
    return false;
  }

  /* A new object is composited from the same rendered Material-row maps. If one is not ready, start
   * its render and let the next scan add the object once the maps land, rather than silently
   * composite without the row. */
  if (!BKE_paint_layers_frozen_material_rows_ready(ma)) {
    paint_layers_freeze_rows_ensure(bmain, ma);
    return false;
  }

  auto *job = MEM_new<PaintLayersFreezeWMJob>(__func__);
  job->mode = PaintLayersFreezeWMJob::Mode::Pending;
  job->material_session_uid = ma.id.session_uid;
  job->object_session_uids = std::move(object_uids);
  job->window = win;
  BKE_reports_init(&job->reports, RPT_STORE);

  wmJob *wm_job = WM_jobs_get(&wm,
                              win,
                              &ma,
                              "Freezing object tiles...",
                              WM_JOB_EXCL_RENDER | WM_JOB_PROGRESS,
                              WM_JOB_TYPE_PAINT_LAYERS_FREEZE);
  job->wm_job = wm_job;
  WM_jobs_customdata_set(wm_job, job, paint_layers_freeze_free);
  WM_jobs_timer(wm_job, 0.2, NC_MATERIAL, NC_MATERIAL);
  WM_jobs_callbacks(wm_job, paint_layers_freeze_start, nullptr, nullptr, paint_layers_freeze_end);
  WM_jobs_start(&wm, wm_job);
  return true;
}

void paint_layers_freeze_jobs_ensure(wmWindowManager &wm, wmWindow *win, Main &bmain)
{
  if (win == nullptr) {
    return;
  }
  /* Runtime only: the scan is cheap, but a scene update runs many times per second and a pending
   * material would otherwise walk every object each time. A successful pass is rechecked after a
   * second; a refusal (a full grid) waits longer, because nothing changes it frame to frame. */
  static Map<uint32_t, double> next_scan;
  const double now = BLI_time_now_seconds();

  /* A shader freeze that ended without every channel left its material here instead of starting a
   * job from the bake's own done callback. This is the main-thread tick that may start the CPU
   * composite. An entry is dropped once it has expired, once its material is gone or frozen, or
   * once the CPU job was attempted; a material that is still busy keeps its place until it expires. */
  Map<uint32_t, double> &cpu_retry = paint_layers_freeze_cpu_retry();
  if (!cpu_retry.is_empty()) {
    Vector<uint32_t> finished;
    for (const auto item : cpu_retry.items()) {
      const uint32_t uid = item.key;
      if (item.value < now) {
        /* The retry waited past its deadline (a row render never landed, or another job owned the
         * material for the whole window). The freeze is gone without a report otherwise; say so. */
        WM_global_report(RPT_WARNING,
                         "The CPU retry of a freeze expired before it could run; freeze the "
                         "material again");
        finished.append(uid);
        continue;
      }
      Material *ma = paint_layers_freeze_material_find(bmain, uid);
      if (ma == nullptr || !BKE_paint_layers_is_layered(*ma) || !ID_IS_EDITABLE(&ma->id) ||
          ID_IS_OVERRIDE_LIBRARY(&ma->id) || BKE_paint_layers_is_frozen(*ma))
      {
        finished.append(uid);
        continue;
      }
      if (paint_layers_freeze_job_in_flight(wm, *ma) ||
          paint_layers_bake_jobs_in_flight(wm, *ma))
      {
        /* Still busy with another freeze or a bake: wait for it to end. */
        continue;
      }
      if (!BKE_paint_layers_frozen_material_rows_ready(*ma)) {
        /* The CPU composite reads a rendered map for every enabled Material row, Live rows
         * included; keep their render going and retry later. */
        paint_layers_freeze_rows_ensure(bmain, *ma);
        continue;
      }
      ReportList reports;
      BKE_reports_init(&reports, RPT_STORE);
      paint_layers_freeze_cpu_job_start(wm, win, bmain, *ma, &reports);
      BKE_reports_free(&reports);
      /* Remove it whether the job started or not: its own path reports a refusal, and a second
       * attempt would only repeat it. */
      finished.append(uid);
    }
    for (const uint32_t uid : finished) {
      cpu_retry.remove(uid);
    }
  }

  const int skipped_tags = ID_TAG_LOCALIZED | ID_TAG_COPIED_ON_EVAL | ID_TAG_NO_MAIN;

  for (Material &ma : bmain.materials) {
    if ((ma.id.tag & skipped_tags) != 0 || !BKE_paint_layers_is_layered(ma) ||
        !BKE_paint_layers_is_frozen(ma) || !ID_IS_EDITABLE(&ma.id) ||
        ID_IS_OVERRIDE_LIBRARY(&ma.id) || ma.paint_layers_frozen == nullptr ||
        ma.paint_layers_frozen->scope != PAINT_LAYERS_FROZEN_SCOPE_PER_OBJECT)
    {
      continue;
    }
    /* The debounce gate comes before the full snapshot validation: that walk is not free, and a
     * recently checked material is not due for another scan yet. A newly frozen material has no
     * entry, so its first scan still validates it. */
    const double *next = next_scan.lookup_ptr(ma.id.session_uid);
    if (next != nullptr && *next > now) {
      continue;
    }
    if (!BKE_paint_layers_frozen_validate(ma)) {
      continue;
    }
    if (paint_layers_freeze_job_in_flight(wm, ma)) {
      continue;
    }
    next_scan.add_overwrite(ma.id.session_uid,
                            now + paint_layers_freeze_pending_scan_seconds);
    if (paint_layers_freeze_pending_job_start(wm, win, bmain, ma)) {
      continue;
    }
    /* Nothing was started. A full grid or an unplaceable object is not a per-frame event: keep the
     * material out of the scan for longer, and let the panel's pending line explain the state. */
    next_scan.add_overwrite(ma.id.session_uid,
                            now + paint_layers_freeze_pending_retry_seconds);
  }

  /* A Freeze pressed while its Material-row renders were landing waits here: start it as soon as
   * the renders a Canvas or narrowed row lays are current and no bake of the material is still
   * running. The user sees the row bake's progress bar first and the freeze job's after it, from one
   * press of Freeze. A Live row's missing map does not block: the shader bake evaluates its source
   * graph itself, and only a fallback to the CPU composite has to wait for it. */
  Map<uint32_t, double> &deferred = paint_layers_freeze_deferred();
  if (!deferred.is_empty()) {
    /* A failed row render would otherwise be retried on every update for the whole timeout. */
    Map<uint32_t, double> &last_ensure = paint_layers_freeze_deferred_last_ensure();
    Map<uint32_t, int> &attempts = paint_layers_freeze_deferred_attempts();
    Vector<uint32_t> finished;
    for (const auto item : deferred.items()) {
      const uint32_t uid = item.key;
      if (item.value < now) {
        WM_global_report(RPT_WARNING,
                         "Freeze stopped waiting for a Material layer's source render; update the "
                         "layer and freeze again");
        finished.append(uid);
        continue;
      }
      Material *ma = paint_layers_freeze_material_find(bmain, uid);
      if (ma == nullptr || !BKE_paint_layers_is_layered(*ma) || !ID_IS_EDITABLE(&ma->id) ||
          ID_IS_OVERRIDE_LIBRARY(&ma->id) || BKE_paint_layers_is_frozen(*ma))
      {
        /* Gone, unfrozen some other way, or no longer freezable: the request has no target. */
        finished.append(uid);
        continue;
      }
      if (paint_layers_freeze_job_in_flight(wm, *ma)) {
        /* It is already freezing; the request is served. */
        finished.append(uid);
        continue;
      }
      if (paint_layers_bake_jobs_in_flight(wm, *ma)) {
        /* The row render is still running: wait for its end, then start the freeze. */
        continue;
      }
      if (BKE_paint_layers_frozen_material_rows_need_maps(*ma)) {
        /* A Canvas or narrowed row went stale again, or the render has not been started: keep it
         * going, at most once every couple of seconds so a refused render is not retried every
         * update. A Live row alone does not wait here; #paint_layers_freeze_job_start hands a
         * shader-refused freeze to #paint_layers_freeze_cpu_fallback, which starts this deferral
         * again when the CPU composite needs that row's map. */
        const double *last = last_ensure.lookup_ptr(uid);
        if (last == nullptr || *last + 2.0 <= now) {
          const int tries = attempts.lookup_default(uid, 0);
          if (tries >= PAINT_LAYERS_FREEZE_DEFERRED_ATTEMPTS_MAX) {
            /* The render keeps landing without the maps the composite needs. Retrying forever would
             * churn bake images and never freeze; say so and let the user act on the row. */
            WM_global_report(RPT_WARNING,
                             "Freeze stopped: a Material layer's source render did not produce the "
                             "maps the snapshot needs; update that layer or switch it to Canvas mode");
            finished.append(uid);
            continue;
          }
          paint_layers_freeze_rows_ensure(bmain, *ma);
          attempts.add_overwrite(uid, tries + 1);
          last_ensure.add_overwrite(uid, now);
        }
        continue;
      }
      ReportList reports;
      BKE_reports_init(&reports, RPT_STORE);
      /* A retry for a freeze whose shader path already refused starts the CPU composite directly;
       * re-preparing the shader state would only allocate and abort it again. */
      const bool cpu_only = paint_layers_freeze_cpu_only().contains(uid);
      const bool started = cpu_only ?
                               paint_layers_freeze_cpu_job_start(wm, win, bmain, *ma, &reports) :
                               paint_layers_freeze_job_start(wm, win, bmain, *ma, &reports);
      BKE_reports_free(&reports);
      if (started) {
        finished.append(uid);
      }
    }
    for (const uint32_t uid : finished) {
      deferred.remove(uid);
      last_ensure.remove(uid);
      attempts.remove(uid);
      paint_layers_freeze_cpu_only().remove(uid);
    }
  }
}

}  // namespace blender::ed::material_bake
