/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/** \file
 * \ingroup bke
 *
 * Session-only runtime data of the Paint Layers subsystem, attached lazily to a #Main.
 *
 * The runtime is kept in a side table keyed by #Main rather than in a #Main field, so #BKE_main.hh
 * stays free of paint-subsystem types. #BKE_paint_layers_runtime_free is the one hook
 * #BKE_main_clear calls, which is also the file-load reset; repeated calls are safe and a freed
 * runtime is re-created on the next #BKE_paint_layers_runtime_ensure.
 */

namespace blender {

struct Main;
struct PaintLayersRuntime;
struct PaintLayersMeshMapAtlasSessionCache;

/** The runtime of \a bmain, created on first use. Never null. */
PaintLayersRuntime *BKE_paint_layers_runtime_ensure(Main &bmain);

/**
 * Drop \a bmain's runtime, and with it every session cache it owns.
 *
 * Safe to call on a #Main that has no runtime and safe to call repeatedly; the next ensure
 * re-creates an empty one. This is the reset a file load runs, so the next file's describes never
 * read a key of the previous file's images.
 */
void BKE_paint_layers_runtime_free(Main &bmain);

}  // namespace blender
