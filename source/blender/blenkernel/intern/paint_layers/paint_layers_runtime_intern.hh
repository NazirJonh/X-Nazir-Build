/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/** \file
 * \ingroup bke
 *
 * Internal header of the Paint Layers runtime: the session caches the runtime owns. Not for
 * general inclusion.
 */

#include "BKE_paint_layers_runtime.hh"

#include <memory>
#include <mutex>

#include "BLI_map.hh"

#include "BKE_paint_material_composite.hh"

namespace blender {

/**
 * The session-wide cache of the mesh-map atlas copies: the copies every describe of the session's
 * one file share, keyed like the pass's own map. Owned by the #Main's #PaintLayersRuntime, not by
 * #Main directly. The entries are #std::weak_ptr on purpose -- the memory stays owned by the
 * described payloads that read it, so a payload dropping its copy frees it however many passes
 * shared it -- and the mutex is why the pass cache stays the first layer: a pass reads its own map
 * without one. The lookup and the insert run under the mutex, the pixel copy never does.
 */
struct PaintLayersMeshMapAtlasSessionCache {
  std::mutex mutex;
  Map<PaintLayersMeshMapAtlasKey, std::weak_ptr<const PaintMaterialMeshMapAtlas>> copies;
};

/** The mesh-map atlas session cache of \a bmain, created with the runtime. Never null. */
PaintLayersMeshMapAtlasSessionCache *BKE_paint_layers_mesh_map_atlas_session_cache_ensure(
    Main &bmain);

}  // namespace blender
