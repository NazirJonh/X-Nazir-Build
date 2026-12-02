/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * See BKE_paint_layers_runtime.hh for why the runtime is kept in a side table keyed by #Main
 * instead of in a #Main field.
 */

#include "paint_layers_runtime_intern.hh"

namespace blender {

struct PaintLayersRuntime {
  /**
   * The cross-pass cache of the mesh-map atlas copies. Created on first use so a #Main that never
   * composites a stack never allocates it; the copies' memory stays owned by the described
   * payloads that read them, this only holds the weak keys.
   */
  std::unique_ptr<PaintLayersMeshMapAtlasSessionCache> mesh_map_atlas_cache;
};

namespace {

/* The side table and its lock. The composite runs on the main thread, but a #Main may be created
 * and cleared on another one (a background bake's temporary Main), so the table itself is
 * guarded rather than assuming single-threaded access to it. Both are leaked on purpose: a global
 * #Main can be freed during static teardown, and a table that has already been destroyed would
 * make that free touch freed memory. */
std::mutex &runtime_mutex()
{
  static std::mutex *mutex = new std::mutex();
  return *mutex;
}

Map<const Main *, std::unique_ptr<PaintLayersRuntime>> &runtimes()
{
  static auto *map = new Map<const Main *, std::unique_ptr<PaintLayersRuntime>>();
  return *map;
}

/** The lookup-or-create half of #BKE_paint_layers_runtime_ensure; the caller holds the lock. */
PaintLayersRuntime *runtime_ensure_locked(Main &bmain)
{
  if (std::unique_ptr<PaintLayersRuntime> *found = runtimes().lookup_ptr(&bmain)) {
    return found->get();
  }
  std::unique_ptr<PaintLayersRuntime> runtime = std::make_unique<PaintLayersRuntime>();
  PaintLayersRuntime *result = runtime.get();
  runtimes().add_new(&bmain, std::move(runtime));
  return result;
}

}  // namespace

PaintLayersRuntime *BKE_paint_layers_runtime_ensure(Main &bmain)
{
  std::lock_guard<std::mutex> lock(runtime_mutex());
  return runtime_ensure_locked(bmain);
}

void BKE_paint_layers_runtime_free(Main &bmain)
{
  std::lock_guard<std::mutex> lock(runtime_mutex());
  runtimes().remove(&bmain);
}

PaintLayersMeshMapAtlasSessionCache *BKE_paint_layers_mesh_map_atlas_session_cache_ensure(
    Main &bmain)
{
  /* The cache is created under the same lock as the runtime: two threads entering this for one
   * #Main must not both see a null cache and replace each other's instance, one of them returning
   * a pointer the other already destroyed. */
  std::lock_guard<std::mutex> lock(runtime_mutex());
  PaintLayersRuntime *runtime = runtime_ensure_locked(bmain);
  if (!runtime->mesh_map_atlas_cache) {
    runtime->mesh_map_atlas_cache = std::make_unique<PaintLayersMeshMapAtlasSessionCache>();
  }
  return runtime->mesh_map_atlas_cache.get();
}

}  // namespace blender
