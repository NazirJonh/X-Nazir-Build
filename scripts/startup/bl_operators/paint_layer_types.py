# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Operators behind user-created paint-layer types.

The type registry and the row helpers live in :mod:`bpy_extras.paint_layers`; this module only
turns them into undoable operators and keeps the UI reports out of the library module. The Add
menu, the Layer Material Properties panel and the bound-script slot all call these.
"""

import bpy
from bpy.types import Operator

from bpy_extras import paint_layers as plt


def context_material(context):
    """The material the paint-layer operators act on: the context's, else the object's."""
    material = getattr(context, "material", None)
    if material is None:
        ob = getattr(context, "object", None)
        material = ob.active_material if ob is not None else None
    return material


class _PaintLayerOperator(Operator):
    """Undoable operator base: acts on the row named by ``marker`` or on the active row."""

    bl_options = {'UNDO', 'REGISTER'}

    marker: bpy.props.StringProperty(
        name="Layer",
        description="UUID marker of the row to act on; the active layer when unset",
        options={'SKIP_SAVE'},
    )

    def _layer(self, context):
        material = context_material(context)
        if material is None:
            return None
        if self.marker:
            return material.paint_layers.find(self.marker)
        return material.paint_layers.active

    @classmethod
    def poll(cls, context):
        material = context_material(context)
        return material is not None and material.is_layered


class MATERIAL_OT_paint_layer_type_add(_PaintLayerOperator):
    """Add a registered custom layer type to the active material's stack"""

    bl_idname = "material.paint_layer_type_add"
    bl_label = "Add Custom Layer Type"
    bl_description = "Add a layer built by a registered custom layer type"

    type_id: bpy.props.StringProperty(
        name="Type",
        description="Identifier of the registered layer type",
        options={'SKIP_SAVE'},
    )

    role: bpy.props.StringProperty(
        name="Role",
        description="Role to build: LAYER, EFFECT or MASK_ITEM; empty for the type's first",
        options={'SKIP_SAVE'},
    )

    def execute(self, context):
        material = context_material(context)
        if material is None or not material.is_layered:
            self.report({'ERROR'}, "No layered material is active")
            return {'CANCELLED'}
        if not self.type_id:
            self.report({'ERROR'}, "No layer type was given")
            return {'CANCELLED'}
        anchor = material.paint_layers.active
        try:
            row = plt.create_layer(material, self.type_id, context=context, anchor=anchor,
                                   role=self.role or None)
        except plt.LayerTypeError as ex:
            self.report({'ERROR'}, str(ex))
            return {'CANCELLED'}
        except Exception as ex:  # A type's build callback is add-on code; report it, don't crash.
            self.report({'ERROR'}, "Could not build layer type {}: {}".format(self.type_id, ex))
            return {'CANCELLED'}
        self.report({'INFO'}, "Added {}".format(row.name))
        return {'FINISHED'}


class MATERIAL_OT_paint_layer_type_update(_PaintLayerOperator):
    """Let the row's layer type apply its parameters to the rows it built"""

    bl_idname = "material.paint_layer_type_update"
    bl_label = "Update Custom Layer"
    bl_description = "Rebuild or adjust the rows this layer type owns from its parameters"

    def execute(self, context):
        row = self._layer(context)
        if row is None:
            self.report({'ERROR'}, "No active paint layer")
            return {'CANCELLED'}
        try:
            if not plt.rebuild_layer(row, context):
                self.report({'INFO'}, "This layer type has no update step")
                return {'CANCELLED'}
        except Exception as ex:
            self.report({'ERROR'}, "Could not update {}: {}".format(row.name, ex))
            return {'CANCELLED'}
        return {'FINISHED'}


class MATERIAL_OT_paint_layer_type_clear(_PaintLayerOperator):
    """Remove the custom type mark from the row; the rows the type built stay"""

    bl_idname = "material.paint_layer_type_clear"
    bl_label = "Remove Type Mark"
    bl_description = "Forget the layer type on this row without removing the rows it built"

    def execute(self, context):
        row = self._layer(context)
        if row is None:
            self.report({'ERROR'}, "No active paint layer")
            return {'CANCELLED'}
        plt.clear_type(row)
        return {'FINISHED'}


class MATERIAL_OT_paint_layer_type_param_enum_set(_PaintLayerOperator):
    """Set one enum parameter of the row's custom layer type"""

    bl_idname = "material.paint_layer_type_param_enum_set"
    bl_label = "Set Layer Parameter"
    bl_options = {'UNDO', 'REGISTER', 'INTERNAL'}

    type_id: bpy.props.StringProperty(options={'SKIP_SAVE'})
    param: bpy.props.StringProperty(options={'SKIP_SAVE'})
    value: bpy.props.StringProperty(options={'SKIP_SAVE'})

    def execute(self, context):
        row = self._layer(context)
        if row is None:
            self.report({'ERROR'}, "No active paint layer")
            return {'CANCELLED'}
        if plt.type_id(row) != self.type_id:
            self.report({'ERROR'}, "The active layer is not an instance of that type")
            return {'CANCELLED'}
        try:
            plt.set_param(row, self.param, self.value)
        except (KeyError, plt.LayerTypeError) as ex:
            self.report({'ERROR'}, str(ex))
            return {'CANCELLED'}
        return {'FINISHED'}


class MATERIAL_OT_paint_layer_type_param_enum_menu(_PaintLayerOperator):
    """Open the popup that picks one enum parameter of the row's custom layer type"""

    bl_idname = "material.paint_layer_type_param_enum_menu"
    bl_label = "Choose Layer Parameter"
    bl_options = {'REGISTER', 'INTERNAL'}

    type_id: bpy.props.StringProperty(options={'SKIP_SAVE'})
    param: bpy.props.StringProperty(options={'SKIP_SAVE'})

    def invoke(self, context, event):
        row = self._layer(context)
        if row is None:
            self.report({'ERROR'}, "No active paint layer")
            return {'CANCELLED'}
        layer_type = plt.type_of(row)
        param = layer_type.param(self.param) if layer_type is not None else None
        if param is None or param.type != 'ENUM':
            self.report({'ERROR'}, "The row's type has no enum parameter {!r}".format(self.param))
            return {'CANCELLED'}
        current = plt.get_param(row, param.name)

        def draw_menu(menu, _context):
            column = menu.layout.column(align=True)
            for ident, item_label, _description in param.items:
                op = column.operator(
                    "material.paint_layer_type_param_enum_set",
                    text=item_label,
                    icon='CHECKMARK' if ident == current else 'NONE',
                    depress=ident == current,
                )
                op.type_id = layer_type.idname
                op.param = param.name
                op.value = ident
                # The row a mask item's UI sits on is answered by `active`, not by the item, so
                # the popup carries the row it was opened for onto each choice.
                op.marker = self.marker

        context.window_manager.popup_menu(draw_menu, title=param.label)
        return {'FINISHED'}


class MATERIAL_OT_paint_layer_type_script_bind(_PaintLayerOperator):
    """Bind a Text datablock to the row as its custom UI/controller script"""

    bl_idname = "material.paint_layer_type_script_bind"
    bl_label = "Bind Layer Script"
    bl_description = "Bind a Text datablock to this row; an empty name unbinds it"

    script: bpy.props.StringProperty(
        name="Script",
        description="Name of a Text datablock; empty to unbind",
        options={'SKIP_SAVE'},
    )

    def execute(self, context):
        row = self._layer(context)
        if row is None:
            self.report({'ERROR'}, "No active paint layer")
            return {'CANCELLED'}
        if self.script and bpy.data.texts.get(self.script) is None:
            self.report({'ERROR'}, "Text datablock {!r} does not exist".format(self.script))
            return {'CANCELLED'}
        plt.set_script(row, self.script)
        return {'FINISHED'}


class MATERIAL_OT_paint_layer_type_script_new(_PaintLayerOperator):
    """Create a Text datablock and bind it to the row as its custom script"""

    bl_idname = "material.paint_layer_type_script_new"
    bl_label = "New Layer Script"
    bl_description = "Create a new Text datablock with a starter layer script and bind it"

    def execute(self, context):
        row = self._layer(context)
        if row is None:
            self.report({'ERROR'}, "No active paint layer")
            return {'CANCELLED'}
        name = row.name + " Script"
        text = bpy.data.texts.new(name)
        text.write(
            '"""Draw and control this custom paint layer.\n\n'
            'Run it from the Layer Material Properties panel. The namespace has bpy, context,\n'
            'layer, material, params and plt. Define draw(context, layout, layer) to add widgets.\n'
            '"""\n\n'
            'def draw(context, layout, layer):\n'
            '    layout.label(text="Custom layer: " + layer.name)\n'
        )
        plt.set_script(row, text.name)
        self.report({'INFO'}, "Created and bound {!r}".format(text.name))
        return {'FINISHED'}


class MATERIAL_OT_paint_layer_type_script_run(_PaintLayerOperator):
    """Run the row's bound script now and cache its namespace for the panel"""

    bl_idname = "material.paint_layer_type_script_run"
    bl_label = "Run Layer Script"
    bl_description = "Execute the bound Text datablock; scripts never run when a file opens"

    def execute(self, context):
        row = self._layer(context)
        if row is None:
            self.report({'ERROR'}, "No active paint layer")
            return {'CANCELLED'}
        try:
            plt.run_script(row, context)
        except plt.LayerTypeError as ex:
            self.report({'ERROR'}, str(ex))
            return {'CANCELLED'}
        except Exception as ex:
            self.report({'ERROR'}, "Script failed: {}".format(ex))
            return {'CANCELLED'}
        return {'FINISHED'}


classes = (
    MATERIAL_OT_paint_layer_type_add,
    MATERIAL_OT_paint_layer_type_update,
    MATERIAL_OT_paint_layer_type_clear,
    MATERIAL_OT_paint_layer_type_param_enum_set,
    MATERIAL_OT_paint_layer_type_param_enum_menu,
    MATERIAL_OT_paint_layer_type_script_bind,
    MATERIAL_OT_paint_layer_type_script_new,
    MATERIAL_OT_paint_layer_type_script_run,
)


@bpy.app.handlers.persistent
def _migrate_on_load(_dummy):
    """Bring custom layer instances of the file that just opened up to their type's version."""
    # Handlers are dropped when a file loads, so this one is marked persistent; without it the
    # startup file's own load would already have removed it before the first user file opens.
    # `migrate_materials` isolates one row's failure; this outer catch keeps a failure outside
    # that loop from aborting the rest of the file-opening handlers.
    try:
        plt.migrate_materials()
    except Exception as ex:
        print("Paint layer type migration failed: {}".format(ex))
    # The file boundary freed every row the runtime caches name; start clean so a stale script
    # namespace or a queued auto-update timer never reaches the previous file's rows.
    plt.reset_runtime_caches()


def register():
    handlers = bpy.app.handlers.load_post
    if _migrate_on_load not in handlers:
        handlers.append(_migrate_on_load)


def unregister():
    handlers = bpy.app.handlers.load_post
    while _migrate_on_load in handlers:
        handlers.remove(_migrate_on_load)
