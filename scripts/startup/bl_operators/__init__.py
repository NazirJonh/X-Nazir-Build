# SPDX-FileCopyrightText: 2009-2023 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

from __future__ import annotations

# support reloading sub-modules
if "bpy" in locals():
    from importlib import reload
    _modules_loaded[:] = [reload(val) for val in _modules_loaded]
    del reload

_modules = [
    "add_mesh_torus",
    "anim",
    "assets",
    "bone_selection_sets",
    "clip",
    "connect_to_output",
    "console",
    "constraint",
    "copy_global_transform",
    "file",
    "geometry_nodes",
    "grease_pencil",
    "image",
    "image_as_planes",
    "material_mesh_maps",
    "material_paint_layers",
    "mesh",
    "node",
    "object",
    "object_align",
    "object_quick_effects",
    "object_randomize_transform",
    "paint_layer_types",
    "presets",
    "render",
    "rigidbody",
    "screen_play_rendered_anim",
    "sequencer",
    "sculpt_insert_asset",
    "sculpt_mask",
    "spreadsheet",
    "userpref",
    "userpref_sync",
    "uvcalc_follow_active",
    "uvcalc_lightmap",
    "uvcalc_transform",
    "vertexpaint_dirt",
    "view3d",
    "world",
    "wm",
]

import bpy

if bpy.app.build_options.freestyle:
    _modules.append("freestyle")

__import__(name=__name__, fromlist=_modules)
_namespace = globals()
_modules_loaded = [_namespace[name] for name in _modules]
del _namespace


def register():
    from bpy.props import PointerProperty
    from bpy.utils import register_class
    from . import (
        bone_selection_sets,
        copy_global_transform,
        material_mesh_maps,
        material_paint_layers,
        paint_layer_types,
        sculpt_insert_asset,
        sculpt_mask,
        userpref_sync,
    )

    for mod in _modules_loaded:
        for cls in mod.classes:
            register_class(cls)

    bpy.types.WindowManager.sync_settings = PointerProperty(type=userpref_sync.PreferencesSyncSettings)

    bone_selection_sets.register()
    copy_global_transform.register()
    material_mesh_maps.register()
    material_paint_layers.register()
    paint_layer_types.register()
    sculpt_insert_asset.register()
    sculpt_mask.register()


def unregister():
    from bpy.utils import unregister_class
    from . import (
        bone_selection_sets,
        copy_global_transform,
        material_mesh_maps,
        material_paint_layers,
        paint_layer_types,
        sculpt_insert_asset,
        sculpt_mask,
    )

    bone_selection_sets.unregister()
    copy_global_transform.unregister()
    material_mesh_maps.unregister()
    material_paint_layers.unregister()
    paint_layer_types.unregister()
    sculpt_insert_asset.unregister()
    sculpt_mask.unregister()

    if hasattr(bpy.types.WindowManager, "sync_settings"):
        del bpy.types.WindowManager.sync_settings

    for mod in reversed(_modules_loaded):
        for cls in reversed(mod.classes):
            # `IDFilter` has no `is_registered`; it is always registered at this point.
            if getattr(cls, "is_registered", True):
                unregister_class(cls)
