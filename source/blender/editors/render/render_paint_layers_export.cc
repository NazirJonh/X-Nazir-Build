/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup edrend
 *
 * The final-texture export operator of a layered material: the composite the Image Editor shows,
 * packed and named by the material's export template, written into the engine files the template
 * describes.
 *
 * The run is synchronous on purpose for now: the CPU composite serves a channel from its cache in
 * the time a bake row takes, and the export reports every file it wrote. A job with a progress
 * panel is the shape the bake already has, and this operator is what that shape wraps when the
 * export grows heavy enough to want it.
 */

#include "ED_paint_layers_export.hh"

#include <memory>

#include "BLI_index_range.hh"

#include "BKE_context.hh"
#include "BKE_main.hh"
#include "BKE_material.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_export.hh"
#include "BKE_report.hh"

#include "DNA_material_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"

#include "RNA_access.hh"
#include "RNA_prototypes.hh"

#include "WM_api.hh"
#include "WM_types.hh"

namespace blender::ed::material_bake {

static bool paint_layers_export_poll(bContext *C)
{
  const Material *ma = static_cast<const Material *>(
      CTX_data_pointer_get_type(C, "material", RNA_Material).data);
  if (ma == nullptr || !BKE_paint_layers_is_layered(*ma)) {
    CTX_wm_operator_poll_msg_set(C, "No layered material");
    return false;
  }
  return true;
}

/**
 * The object a projected row reads its surface from: the active one, when it uses this material.
 * The same resolution the composite RNA function makes, so an export cannot read a projection
 * differently from the preview it was judged against.
 */
static Object *paint_layers_export_painted_object(bContext *C, const Material &ma)
{
  Object *object = CTX_data_active_object(C);
  if (object == nullptr) {
    return nullptr;
  }
  bool uses_material = false;
  for (const int slot : IndexRange(object->totcol)) {
    uses_material |= BKE_object_material_get(object, short(slot + 1)) == &ma;
  }
  return uses_material ? object : nullptr;
}

static wmOperatorStatus paint_layers_export_exec(bContext *C, wmOperator *op)
{
  Material *ma = static_cast<Material *>(
      CTX_data_pointer_get_type(C, "material", RNA_Material).data);
  Main *bmain = CTX_data_main(C);
  Scene *scene = CTX_data_scene(C);
  if (ma == nullptr || bmain == nullptr || !BKE_paint_layers_is_layered(*ma)) {
    BKE_report(op->reports, RPT_ERROR, "No layered material");
    return OPERATOR_CANCELLED;
  }

  paint_layers_export::ExportManifest manifest;
  const bool ok = paint_layers_export::export_run_material(
      *bmain, scene, *ma, paint_layers_export_painted_object(C, *ma), op->reports, &manifest);
  if (ok) {
    WM_main_add_notifier(NC_MATERIAL | ND_SHADING, &ma->id);
  }
  return ok ? OPERATOR_FINISHED : OPERATOR_CANCELLED;
}

void MATERIAL_OT_paint_layers_export(wmOperatorType *ot)
{
  ot->name = "Export Textures";
  ot->idname = "MATERIAL_OT_paint_layers_export";
  ot->description =
      "Write this material's channels as the files its export template describes: every engine "
      "preset packs and names them the way the engine's importer expects";
  ot->exec = paint_layers_export_exec;
  ot->poll = paint_layers_export_poll;
  /* No #OPTYPE_UNDO: the files are the export's only effect, and the temporary images it
   * composites into are freed before it returns. */
  ot->flag = OPTYPE_REGISTER;
}

}  // namespace blender::ed::material_bake
