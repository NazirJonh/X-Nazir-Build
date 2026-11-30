/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/** \file
 * \ingroup edrend
 *
 * The final-texture export of a layered material. The pipeline itself is BKE
 * (#BKE_paint_layers_export.hh); this header only names the operator the UI calls.
 */

namespace blender {
struct wmOperatorType;
}  // namespace blender

namespace blender::ed::material_bake {

/** Write every file the material's export template describes. Polls for a layered material;
 * refuses a stale stack the same way the composite RNA function does, so the files cannot be
 * written from pixels the preview has already outlived. */
void MATERIAL_OT_paint_layers_export(wmOperatorType *ot);

}  // namespace blender::ed::material_bake
