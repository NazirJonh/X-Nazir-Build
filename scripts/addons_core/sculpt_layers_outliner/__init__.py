# SPDX-FileCopyrightText: 2026 Nazir Galimov
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Sculpt Layers in the Outliner's Stack Layers display mode, as an add-on.

Registers a stack source through the Outliner Stack Layer Python API
(`bpy.types.OutlinerStackSource`): the object's sculpt layer tree as Stack Layers rows, the
Focus Stack button on the View Layer's object rows, and the row operators and menus the rows
use. Disabling the add-on takes all of it back out, and the Outliner falls back to its first
built-in source.
"""

bl_info = {
    "name": "Sculpt Layers Outliner",
    "author": "Nazir Galimov",
    "version": (1, 0, 0),
    "blender": (5, 2, 0),
    "location": "Outliner > Display Mode > Stack Layers",
    "description": "Show an object's sculpt layers as the Outliner's Stack Layers rows",
    "support": 'OFFICIAL',
    "category": "Interface",
}

if "source" in locals():
    from importlib import reload

    # The row map and the helpers the operators read live in the source module: reload it
    # before the modules that import from it.
    source = reload(source)
    menus = reload(menus)
    operators = reload(operators)
    del reload
else:
    from . import menus, operators, source


def _refresh_stale_modules():
    """Re-execute the modules when their class inherits a previous RNA base type.

    The add-on can be enabled after the base type's Python type was re-created (a factory
    reset, a second enable, a script reload). The class defined by the earlier import then
    inherits that dead type, and ``register_class`` refuses it with "expected OutlinerStackSource
    subclass". Dropping the stale registration and re-executing ``source`` (then the modules that
    import from it) defines the class against the current base.
    """
    import bpy
    from importlib import reload

    global source, menus, operators
    if issubclass(source.OutlinerStackSourceSculptLayers, bpy.types.OutlinerStackSource):
        return
    # A script reload can leave the operator and menu classes registered while the source class
    # is already stale. Take them out too, or the new modules' register() raises on a duplicate.
    # Each class is tried on its own: some may not have been registered by the earlier import.
    for module in (operators, menus):
        for cls in reversed(module.classes):
            try:
                bpy.utils.unregister_class(cls)
            except (RuntimeError, ValueError):
                pass
    try:
        source.unregister()
    except (RuntimeError, ValueError, KeyError):
        # The source's menu entry or class may already be gone; drop the class directly then.
        try:
            bpy.utils.unregister_class(source.OutlinerStackSourceSculptLayers)
        except (RuntimeError, ValueError):
            pass
    source = reload(source)
    operators = reload(operators)
    menus = reload(menus)


def register():
    _refresh_stale_modules()
    operators.register()
    menus.register()
    source.register()


def unregister():
    source.unregister()
    menus.unregister()
    operators.unregister()
