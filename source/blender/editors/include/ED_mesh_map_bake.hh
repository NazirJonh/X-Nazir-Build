/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/** \file
 * \ingroup editors
 *
 * The progress of a running mesh map bake, for status lines and scripts. The job counts its pairs,
 * elapsed time and ETA itself (#MeshMapBakeJob in `mesh_map_bake.cc`, on top of the
 * `pair_progress` the worker publishes), and a main-thread-only registry there keeps the latest
 * snapshot keyed by the material's `ID::session_uid`: the job's start, update, end and free
 * callbacks all run on the main thread and are the only writers, so the RNA getters on #Material
 * can read it without atomics and without holding a job pointer.
 */

namespace blender {
struct Material;
}  // namespace blender

namespace blender::ed::object {

/** One snapshot of a running mesh map bake, filled by #ED_mesh_map_bake_progress_get. */
struct MeshMapBakeProgress {
  /** Pairs of the run already committed, failed or skipped. */
  int done = 0;
  /** Pairs the run planned in total. */
  int total = 0;
  /** Seconds since the run began, computed when the snapshot is read. */
  double elapsed_sec = 0.0;
  /** Estimated seconds left: the pairs' average pace, with the pair in flight's own progress. Zero
   * while the run has nothing finished to pace it. */
  double eta_sec = 0.0;
  /** Whether a mesh map bake job of this material is running. */
  bool running = false;
  /** The UI label of the map type the pair in flight bakes, or empty when the run winds up. */
  char active_map[64] = "";
};

/**
 * Fill \a r_progress with the running bake's snapshot and return true; return false when no bake
 * job of \a material is in flight -- nothing was started, the run just ended, or it was killed.
 * Main thread only (the registry behind this is written by the job's callbacks, which run there,
 * and read from RNA getters and panels, which run there too).
 */
bool ED_mesh_map_bake_progress_get(const Material &material, MeshMapBakeProgress *r_progress);

/**
 * Drop every progress snapshot. Called from #ED_editors_exit when a file stops existing: the
 * snapshots name materials by `ID::session_uid`, so the entries of a replaced file are unreachable
 * from then on, and the job whose end callback would have cleared its own entry is gone with it.
 * A memfile undo keeps its materials and their session UIDs, so its entries stay there.
 */
void ED_mesh_map_bake_progress_reset();

}  // namespace blender::ed::object
