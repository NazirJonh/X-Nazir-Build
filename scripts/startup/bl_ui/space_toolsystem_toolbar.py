# SPDX-FileCopyrightText: 2017-2023 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

# For documentation on tool definitions: see "bl_ui.space_toolsystem_common.ToolDef"
# where there are comments for each field and their use.

# For now group all tools together
# we may want to move these into per space-type files.
#
# For now keep this in a single file since it's an area that may change,
# so avoid making changes all over the place.

import bpy

from collections import (
    namedtuple
)

from bpy.types import (
    Operator,
    Panel,
)
from bpy.props import (
    EnumProperty,
)
from bpy.app.translations import (
    pgettext_iface as iface_,
    pgettext_tip as tip_,
    contexts as i18n_contexts,
)

from bl_ui.space_toolsystem_common import (
    ToolSelectPanelHelper,
    ToolDef,
)
from bl_ui.properties_paint_common import (
    BrushAssetShelf,
    UnifiedPaintPanel,
    _draw_mask_alpha_pair,
    _mask_alpha_channel,
    draw_mask_alpha_source,
    draw_paint_shape_handles_controls,
    draw_paint_shape_options_subpanel,
    draw_paint_shape_texture_preview_popover,
    draw_shape_color_row,
    paint_shape_settings,
    paint_shape_tool_has_angle,
    paint_mask_target_active,
    paint_shape_tool_flags,
)

# Items for the Sculpt Mode toolbar display group, used by the operator that switches between the
# groups. The property itself (`WorkSpace.sculpt_paint_tool_display`) is defined in
# `rna_workspace.cc`, since C++ reads it too; the items are taken from the enum there.
_sculpt_paint_display_items = tuple(
    (item.identifier, item.name, item.description)
    for item in bpy.types.WorkSpace.bl_rna.properties["sculpt_paint_tool_display"].enum_items
)


def kmi_to_string_or_none(kmi):
    return kmi.to_string() if kmi else "<none>"


def generate_from_enum_ex(
        _context, *,
        idname_prefix,
        icon_prefix,
        type,
        attr,
        options,
        cursor='DEFAULT',
        tooldef_keywords=None,
        icon_map=None,
        use_separators=True,
):
    if tooldef_keywords is None:
        tooldef_keywords = {}

    tool_defs = []

    enum_items = getattr(
        type.bl_rna.properties[attr],
        "enum_items_static_ui" if use_separators else
        "enum_items_static",
    )

    for enum in enum_items:
        if use_separators:
            if not (name := enum.name):
                # Empty string for a UI Separator.
                tool_defs.append(None)
                continue
            if not (idname := enum.identifier):
                # This is a heading, there is no purpose in showing headings here.
                continue
        else:
            name = enum.name
            idname = enum.identifier

        icon = icon_prefix + idname.lower()
        if icon_map is not None:
            icon = icon_map.get(icon, icon)

        tool_defs.append(
            ToolDef.from_dict(
                dict(
                    idname=idname_prefix + name,
                    label=name,
                    description=enum.description,
                    icon=icon,
                    cursor=cursor,
                    data_block=idname,
                    options=options,
                    **tooldef_keywords,
                ),
            ),
        )
    return tuple(tool_defs)


# Use for shared widget data.
class _template_widget:
    class VIEW3D_GGT_xform_extrude:
        @staticmethod
        def draw_settings(_context, layout, tool):
            props = tool.gizmo_group_properties("VIEW3D_GGT_xform_extrude")
            row = layout.row(align=True)
            row.prop(props, "axis_type", expand=True)

    class VIEW3D_GGT_xform_gizmo:
        @staticmethod
        def draw_settings_with_index(context, layout, index):
            scene = context.scene
            orient_slot = scene.transform_orientation_slots[index]
            layout.prop(orient_slot, "type")


class _defs_view3d_generic:
    @ToolDef.from_fn
    def cursor():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("view3d.cursor3d")
            layout.prop(props, "use_depth")
            layout.prop(props, "orientation")
        return dict(
            idname="builtin.cursor",
            label="Cursor",
            description=(
                "Set the cursor location, drag to transform"
            ),
            icon="ops.generic.cursor",
            keymap="3D View Tool: Cursor",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def cursor_click():
        return dict(
            idname="builtin.none",
            label="None",
            icon="ops.generic.cursor",
            keymap=(),
        )

    @ToolDef.from_fn
    def ruler():
        def description(_context, _item, km):
            if km is not None:
                kmi_add = km.keymap_items.find_from_operator("view3d.ruler_add")
                kmi_remove = km.keymap_items.find_from_operator("view3d.ruler_remove")
            else:
                kmi_add = None
                kmi_remove = None
            return tip_(
                "Measure distance and angles\n"
                " \u2022 {:s} anywhere for new measurement\n"
                " \u2022 Drag ruler segment to measure an angle\n"
                " \u2022 {:s} to remove the active ruler\n"
                " \u2022 Ctrl while dragging to snap\n"
                " \u2022 Shift while dragging to measure surface thickness"
            ).format(
                kmi_to_string_or_none(kmi_add),
                kmi_to_string_or_none(kmi_remove),
            )
        return dict(
            idname="builtin.measure",
            label="Measure",
            description=description,
            icon="ops.view3d.ruler",
            widget="VIEW3D_GGT_ruler",
            keymap="3D View Tool: Measure",
        )


class _defs_annotate:

    def draw_settings_common(context, layout, tool):
        gpd = context.annotation_data
        region_type = context.region.type

        if gpd is not None:
            if gpd.layers.active_note is not None:
                text = gpd.layers.active_note
                maxw = 25
                if len(text) > maxw:
                    text = text[:maxw - 5] + '..' + text[-3:]
            else:
                text = ""

            gpl = context.active_annotation_layer
            if gpl is not None:
                if context.space_data.type in {'VIEW_3D', 'SEQUENCE_EDITOR', 'IMAGE_EDITOR', 'NODE_EDITOR'}:
                    layout.label(text="Annotation:")
                    if region_type == 'TOOL_HEADER':
                        sub = layout.split(align=True, factor=0.5)
                        sub.ui_units_x = 6.5
                        sub.prop(gpl, "color", text="")
                    else:
                        sub = layout.row(align=True)
                        sub.prop(gpl, "color", text="")
                    sub.popover(
                        panel="TOPBAR_PT_annotation_layers",
                        text=text,
                    )
                elif context.space_data.type == 'PROPERTIES':
                    row = layout.row(align=True)
                    row.prop(gpl, "color", text="Annotation")
                    row.popover(
                        panel="TOPBAR_PT_annotation_layers",
                        text=text,
                    )
                else:
                    layout.label(text="Annotation:")
                    layout.prop(gpl, "color", text="")

        space_type = tool.space_type
        tool_settings = context.tool_settings

        if space_type == 'VIEW_3D':
            if region_type == 'TOOL_HEADER':
                row = layout.row(align=True)
            else:
                row = layout.row().column(align=True)
            row.prop(tool_settings, "annotation_stroke_placement_view3d", text="Placement")
            if tool_settings.annotation_stroke_placement_view3d in {'SURFACE', 'STROKE'}:
                row.prop(tool_settings, "use_annotation_stroke_endpoints")
                row.prop(tool_settings, "use_annotation_project_only_selected")

        elif space_type in {'IMAGE_EDITOR', 'NODE_EDITOR', 'SEQUENCE_EDITOR', 'CLIP_EDITOR'}:
            row = layout.row(align=True)
            row.prop(tool_settings, "annotation_stroke_placement_view2d", text="Placement")

        if tool.idname == "builtin.annotate_line":
            props = tool.operator_properties("gpencil.annotate")
            if region_type == 'TOOL_HEADER':
                row = layout.row()
                row.ui_units_x = 15
                row.prop(props, "arrowstyle_start", text="Start")
                row.separator()
                row.prop(props, "arrowstyle_end", text="End", text_ctxt=i18n_contexts.id_curve)
            else:
                col = layout.row().column(align=True)
                col.prop(props, "arrowstyle_start", text="Style Start")
                col.prop(props, "arrowstyle_end", text="End")
        elif tool.idname == "builtin.annotate":
            props = tool.operator_properties("gpencil.annotate")
            if region_type == 'TOOL_HEADER':
                row = layout.row()
                row.prop(props, "use_stabilizer", text="Stabilize Stroke")
                subrow = layout.row(align=False)
                subrow.active = props.use_stabilizer
                subrow.prop(props, "stabilizer_radius", text="Radius", slider=True)
                subrow.prop(props, "stabilizer_factor", text="Factor", slider=True)
            else:
                layout.prop(props, "use_stabilizer", text="Stabilize Stroke")
                col = layout.column(align=False)
                col.active = props.use_stabilizer
                col.prop(props, "stabilizer_radius", text="Radius", slider=True)
                col.prop(props, "stabilizer_factor", text="Factor", slider=True)

    @ToolDef.from_fn.with_args(draw_settings=draw_settings_common)
    def scribble(*, draw_settings):
        return dict(
            idname="builtin.annotate",
            label="Annotate",
            icon="ops.gpencil.draw",
            cursor='PAINT_BRUSH',
            keymap="Generic Tool: Annotate",
            draw_settings=draw_settings,
            options={'KEYMAP_FALLBACK'},
        )

    @ToolDef.from_fn.with_args(draw_settings=draw_settings_common)
    def line(*, draw_settings):
        return dict(
            idname="builtin.annotate_line",
            label="Annotate Line",
            icon="ops.gpencil.draw.line",
            cursor='PAINT_BRUSH',
            keymap="Generic Tool: Annotate Line",
            draw_settings=draw_settings,
            options={'KEYMAP_FALLBACK'},
        )

    @ToolDef.from_fn.with_args(draw_settings=draw_settings_common)
    def poly(*, draw_settings):
        return dict(
            idname="builtin.annotate_polygon",
            label="Annotate Polygon",
            icon="ops.gpencil.draw.poly",
            cursor='PAINT_BRUSH',
            keymap="Generic Tool: Annotate Polygon",
            draw_settings=draw_settings,
            options={'KEYMAP_FALLBACK'},
        )

    @ToolDef.from_fn
    def eraser():
        def draw_settings(context, layout, _tool):
            # TODO: Move this setting to tool_settings
            prefs = context.preferences
            layout.prop(prefs.edit, "grease_pencil_eraser_radius", text="Radius")
        return dict(
            idname="builtin.annotate_eraser",
            label="Annotate Eraser",
            icon="ops.gpencil.draw.eraser",
            cursor='ERASER',
            keymap="Generic Tool: Annotate Eraser",
            draw_settings=draw_settings,
            options={'KEYMAP_FALLBACK'},
        )


class _defs_transform:

    def draw_transform_sculpt_tool_settings(context, layout):
        if context.mode != 'SCULPT':
            return
        sculpt = context.tool_settings.sculpt
        layout.prop(sculpt, "transform_mode")
        if len(context.objects_in_mode) > 1:
            layout.prop(sculpt, "transform_all_objects", text="Affect All Objects")
            row = layout.row()
            row.enabled = sculpt.transform_all_objects
            row.prop(sculpt, "transform_origin_correct", text="Correct Origin")

    @ToolDef.from_fn
    def translate():
        def draw_settings(context, layout, _tool):
            _defs_transform.draw_transform_sculpt_tool_settings(context, layout)
            _template_widget.VIEW3D_GGT_xform_gizmo.draw_settings_with_index(context, layout, 1)
        return dict(
            idname="builtin.move",
            label="Move",
            # cursor='SCROLL_XY',
            icon="ops.transform.translate",
            widget="VIEW3D_GGT_xform_gizmo",
            operator="transform.translate",
            keymap="3D View Tool: Move",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def rotate():
        def draw_settings(context, layout, _tool):
            _defs_transform.draw_transform_sculpt_tool_settings(context, layout)
            _template_widget.VIEW3D_GGT_xform_gizmo.draw_settings_with_index(context, layout, 2)
        return dict(
            idname="builtin.rotate",
            label="Rotate",
            # cursor='SCROLL_XY',
            icon="ops.transform.rotate",
            widget="VIEW3D_GGT_xform_gizmo",
            operator="transform.rotate",
            keymap="3D View Tool: Rotate",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def scale():
        def draw_settings(context, layout, _tool):
            _defs_transform.draw_transform_sculpt_tool_settings(context, layout)
            _template_widget.VIEW3D_GGT_xform_gizmo.draw_settings_with_index(context, layout, 3)
        return dict(
            idname="builtin.scale",
            label="Scale",
            # cursor='SCROLL_XY',
            icon="ops.transform.resize",
            widget="VIEW3D_GGT_xform_gizmo",
            operator="transform.resize",
            keymap="3D View Tool: Scale",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def scale_cage():
        def draw_settings(context, layout, _tool):
            _template_widget.VIEW3D_GGT_xform_gizmo.draw_settings_with_index(context, layout, 3)
        return dict(
            idname="builtin.scale_cage",
            label="Scale Cage",
            icon="ops.transform.resize.cage",
            widget="VIEW3D_GGT_xform_cage",
            operator="transform.resize",
            keymap="3D View Tool: Scale",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def shear():
        def draw_settings(context, layout, _tool):
            # props = tool.operator_properties("transform.shear")
            _template_widget.VIEW3D_GGT_xform_gizmo.draw_settings_with_index(context, layout, 2)
        return dict(
            idname="builtin.shear",
            label="Shear",
            icon="ops.transform.shear",
            widget="VIEW3D_GGT_xform_shear",
            keymap="3D View Tool: Shear",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def bend():
        return dict(
            idname="builtin.bend",
            label="Bend",
            icon="ops.gpencil.edit_bend",
            widget=None,
            keymap="3D View Tool: Bend",
        )

    @ToolDef.from_fn
    def transform():
        def draw_settings(context, layout, tool):
            if layout.use_property_split:
                layout.label(text="Gizmos:")

            show_drag = True
            tool_settings = context.tool_settings
            if tool_settings.workspace_tool_type == 'FALLBACK':
                show_drag = False

            if show_drag:
                props = tool.gizmo_group_properties("VIEW3D_GGT_xform_gizmo")
                layout.prop(props, "drag_action")

            _defs_transform.draw_transform_sculpt_tool_settings(context, layout)
            _template_widget.VIEW3D_GGT_xform_gizmo.draw_settings_with_index(context, layout, 1)

        return dict(
            idname="builtin.transform",
            label="Transform",
            description=(
                "Supports any combination of grab, rotate, and scale at once"
            ),
            icon="ops.transform.transform",
            widget="VIEW3D_GGT_xform_gizmo",
            keymap="3D View Tool: Transform",
            draw_settings=draw_settings,
        )


class _defs_view3d_select:

    @ToolDef.from_fn
    def select():
        return dict(
            idname="builtin.select",
            label="Tweak",
            icon="ops.generic.select",
            widget=None,
            keymap="3D View Tool: Tweak",
        )

    @ToolDef.from_fn
    def box():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("view3d.select_box")
            row = layout.row()
            row.use_property_split = False
            row.prop(props, "mode", text="", expand=True, icon_only=True)
        return dict(
            idname="builtin.select_box",
            label="Select Box",
            icon="ops.generic.select_box",
            widget=None,
            keymap="3D View Tool: Select Box",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def lasso():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("view3d.select_lasso")
            row = layout.row()
            row.use_property_split = False
            row.prop(props, "mode", text="", expand=True, icon_only=True)
        return dict(
            idname="builtin.select_lasso",
            label="Select Lasso",
            icon="ops.generic.select_lasso",
            widget=None,
            keymap="3D View Tool: Select Lasso",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def circle():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("view3d.select_circle")
            row = layout.row()
            row.use_property_split = False
            row.prop(props, "mode", text="", expand=True, icon_only=True)
            layout.prop(props, "radius")

        def draw_cursor(_context, tool, xy):
            from gpu_extras.presets import draw_circle_2d
            props = tool.operator_properties("view3d.select_circle")
            radius = props.radius
            draw_circle_2d(xy, (1.0,) * 4, radius, segments=32)

        return dict(
            idname="builtin.select_circle",
            label="Select Circle",
            icon="ops.generic.select_circle",
            widget=None,
            keymap="3D View Tool: Select Circle",
            draw_settings=draw_settings,
            draw_cursor=draw_cursor,
        )


ToolDefaults = namedtuple("ToolDefaults", ["origin_base", "aspect_base", "origin_depth", "aspect_depth"])


class _defs_view3d_add:

    sculpt_tool_defaults = {
        'CUBE': ToolDefaults('EDGE', 'FREE', 'EDGE', 'FREE'),
        'CONE': ToolDefaults('CENTER', 'FIXED', 'EDGE', 'FREE'),
        'CYLINDER': ToolDefaults('CENTER', 'FIXED', 'EDGE', 'FREE'),
        'SPHERE_UV': ToolDefaults('CENTER', 'FIXED', 'CENTER', 'FIXED'),
        'SPHERE_ICO': ToolDefaults('CENTER', 'FIXED', 'CENTER', 'FIXED'),
    }

    @staticmethod
    def description_interactive_add(context, _item, _km, *, prefix):
        km = context.window_manager.keyconfigs.user.keymaps["View3D Placement Modal"]

        def keymap_item_from_propvalue(propvalue):
            for item in km.keymap_items:
                if item.propvalue == propvalue:
                    return item
            return None

        if km is not None:
            kmi_snap = keymap_item_from_propvalue('SNAP_ON')
            kmi_center = keymap_item_from_propvalue('PIVOT_CENTER_ON')
            kmi_fixed_aspect = keymap_item_from_propvalue('FIXED_ASPECT_ON')
        else:
            kmi_snap = None
            kmi_center = None
            kmi_fixed_aspect = None
        return tip_(
            "{:s}\n"
            " \u2022 {:s} toggles snap while dragging\n"
            " \u2022 {:s} toggles dragging from the center\n"
            " \u2022 {:s} toggles fixed aspect"
        ).format(
            prefix,
            kmi_to_string_or_none(kmi_snap),
            kmi_to_string_or_none(kmi_center),
            kmi_to_string_or_none(kmi_fixed_aspect),
        )

    # Layout tweaks here would be good to avoid,
    # this shows limits in layout engine, as buttons are using a lot of space.
    @staticmethod
    def draw_settings_interactive_add(layout, tool_settings, tool, extra):
        show_extra = False
        if not extra:
            row = layout.row()
            row.prop(tool_settings, "plane_depth", text="Depth")
            row = layout.row()
            row.prop(tool_settings, "plane_orientation", text="Orientation")
            row = layout.row()
            row.prop(tool_settings, "snap_elements_tool")

            region_is_header = bpy.context.region.type == 'TOOL_HEADER'
            if region_is_header:
                # Don't draw the "extra" popover here as we might have other settings & this should be last.
                show_extra = True
            else:
                extra = True

        if extra:
            props = tool.operator_properties("view3d.interactive_add")
            layout.use_property_split = True
            layout.row().prop(tool_settings, "plane_axis", expand=True)
            layout.row().prop(tool_settings, "plane_axis_auto")

            layout.label(text="Base")
            layout.row().prop(props, "plane_origin_base", expand=True)
            layout.row().prop(props, "plane_aspect_base", expand=True)
            layout.label(text="Height")
            layout.row().prop(props, "plane_origin_depth", expand=True)
            layout.row().prop(props, "plane_aspect_depth", expand=True)
        return show_extra

    @staticmethod
    def draw_settings_defaults_init(mode, tool, primitive_type):
        if mode != 'SCULPT':
            return

        defaults = _defs_view3d_add.sculpt_tool_defaults[primitive_type]

        props = tool.operator_properties("view3d.interactive_add")

        if not props.is_property_set("plane_origin_base"):
            props.plane_origin_base = defaults.origin_base

        if not props.is_property_set("plane_aspect_base"):
            props.plane_aspect_base = defaults.aspect_base

        if not props.is_property_set("plane_origin_depth"):
            props.plane_origin_depth = defaults.origin_depth

        if not props.is_property_set("plane_aspect_depth"):
            props.plane_aspect_depth = defaults.aspect_depth

    @ToolDef.from_fn
    def cube_add():
        def draw_settings(context, layout, tool, *, extra=False):
            show_extra = _defs_view3d_add.draw_settings_interactive_add(layout, context.tool_settings, tool, extra)
            if show_extra:
                layout.popover("TOPBAR_PT_tool_settings_extra", text="...")

            _defs_view3d_add.draw_settings_defaults_init(context.mode, tool, 'CUBE')

        return dict(
            idname="builtin.primitive_cube_add",
            label="Add Cube",
            icon="ops.mesh.primitive_cube_add_gizmo",
            description=lambda *args: _defs_view3d_add.description_interactive_add(
                *args, prefix=tip_("Add cube to mesh interactively"),
            ),
            widget="VIEW3D_GGT_placement",
            keymap="3D View Tool: Object, Add Primitive",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def cone_add():
        def draw_settings(context, layout, tool, *, extra=False):
            show_extra = _defs_view3d_add.draw_settings_interactive_add(layout, context.tool_settings, tool, extra)
            if extra:
                return

            props = tool.operator_properties("mesh.primitive_cone_add")
            layout.prop(props, "vertices")
            layout.prop(props, "end_fill_type")

            if show_extra:
                layout.popover("TOPBAR_PT_tool_settings_extra", text="...")

            _defs_view3d_add.draw_settings_defaults_init(context.mode, tool, 'CONE')

        return dict(
            idname="builtin.primitive_cone_add",
            label="Add Cone",
            icon="ops.mesh.primitive_cone_add_gizmo",
            description=lambda *args: _defs_view3d_add.description_interactive_add(
                *args, prefix=tip_("Add cone to mesh interactively"),
            ),
            widget="VIEW3D_GGT_placement",
            keymap="3D View Tool: Object, Add Primitive",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def cylinder_add():
        def draw_settings(context, layout, tool, *, extra=False):
            show_extra = _defs_view3d_add.draw_settings_interactive_add(layout, context.tool_settings, tool, extra)
            if extra:
                return

            props = tool.operator_properties("mesh.primitive_cylinder_add")
            layout.prop(props, "vertices")
            layout.prop(props, "end_fill_type")

            if show_extra:
                layout.popover("TOPBAR_PT_tool_settings_extra", text="...")

            _defs_view3d_add.draw_settings_defaults_init(context.mode, tool, 'CYLINDER')

        return dict(
            idname="builtin.primitive_cylinder_add",
            label="Add Cylinder",
            icon="ops.mesh.primitive_cylinder_add_gizmo",
            description=lambda *args: _defs_view3d_add.description_interactive_add(
                *args, prefix=tip_("Add cylinder to mesh interactively"),
            ),
            widget="VIEW3D_GGT_placement",
            keymap="3D View Tool: Object, Add Primitive",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def uv_sphere_add():
        def draw_settings(context, layout, tool, *, extra=False):
            show_extra = _defs_view3d_add.draw_settings_interactive_add(layout, context.tool_settings, tool, extra)
            if extra:
                return

            props = tool.operator_properties("mesh.primitive_uv_sphere_add")
            layout.prop(props, "segments")
            layout.prop(props, "ring_count")

            if show_extra:
                layout.popover("TOPBAR_PT_tool_settings_extra", text="...")

            _defs_view3d_add.draw_settings_defaults_init(context.mode, tool, 'SPHERE_UV')

        return dict(
            idname="builtin.primitive_uv_sphere_add",
            label="Add UV Sphere",
            icon="ops.mesh.primitive_sphere_add_gizmo",
            description=lambda *args: _defs_view3d_add.description_interactive_add(
                *args, prefix=tip_("Add sphere to mesh interactively"),
            ),
            widget="VIEW3D_GGT_placement",
            keymap="3D View Tool: Object, Add Primitive",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def ico_sphere_add():
        def draw_settings(context, layout, tool, *, extra=False):
            show_extra = _defs_view3d_add.draw_settings_interactive_add(layout, context.tool_settings, tool, extra)
            if extra:
                return

            props = tool.operator_properties("mesh.primitive_ico_sphere_add")
            layout.prop(props, "subdivisions")

            if show_extra:
                layout.popover("TOPBAR_PT_tool_settings_extra", text="...")

            _defs_view3d_add.draw_settings_defaults_init(context.mode, tool, 'SPHERE_ICO')

        return dict(
            idname="builtin.primitive_ico_sphere_add",
            label="Add Ico Sphere",
            icon="ops.mesh.primitive_sphere_add_gizmo",
            description=lambda *args: _defs_view3d_add.description_interactive_add(
                *args, prefix=tip_("Add sphere to mesh interactively"),
            ),
            widget="VIEW3D_GGT_placement",
            keymap="3D View Tool: Object, Add Primitive",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def insert_asset():
        def draw_settings(context, layout, tool, *, extra=False):
            settings = context.scene.sculpt_insert_asset

            if not extra:
                row = layout.row(align=True)
                row.label(text="Object")
                row.prop(settings, "insert_type", expand=True)
                row = layout.row(align=True)
                row.label(text="Source")
                row.prop(settings, "source_mode", text="")

                if settings.source_mode == 'OBJECT':
                    row = layout.row(align=True)
                    row.prop(settings, "object", text="")
                    row.operator(
                        "sculpt.insert_asset_open_browser", text="Browser",
                        icon='FILEBROWSER')
                elif settings.source_mode == 'COLLECTION':
                    row = layout.row(align=True)
                    row.prop(settings, "collection", text="")
                    row.operator(
                        "sculpt.insert_asset_open_browser", text="Browser",
                        icon='FILEBROWSER')
                else:
                    # No source field: picking goes through the "Browser" operator (only objects
                    # the tool can insert are offered, see `SCULPT_IDF_insert_root`).
                    row = layout.row(align=True)
                    row.operator(
                        "sculpt.insert_asset_open_browser", text="Browser",
                        icon='FILEBROWSER')

                # Random applies to collections and to asset-browser picks only; a single scene
                # object is always inserted as-is.
                if settings.source_mode != 'OBJECT':
                    row = layout.row(align=True)
                    row.prop(settings, "insert_mode", expand=True)

                # Object assets cannot become instances; scene objects and collections can.
                # The list itself leaves Instance out for the asset browser source.
                layout.prop(settings, "placement", text="")

                row = layout.row(align=True)
                row.label(text="Point")
                row.prop(settings, "snap_mode", expand=True)
                row = layout.row(align=True)
                row.prop(settings, "interaction_mode", expand=True)
                row = layout.row(align=True)
                row.label(text="Start Scale")
                row.prop(settings, "scale_mode_quick", text="")
                if settings.scale_mode == 'FIXED':
                    row.prop(settings, "fixed_scale", text="")

                row = layout.row(align=True)
                row.prop(settings, "use_correction", toggle=True)
                # A text-less toggle: the icon shows the recording state.
                row.prop(
                    settings, "use_record", text="", toggle=True,
                    icon='REC' if settings.use_record else 'RADIOBUT_OFF')
                row.popover(
                    panel="SCULPT_PT_insert_asset_correction", text="", icon='DOWNARROW_HLT')

                region_is_header = context.region.type == 'TOOL_HEADER'
                if region_is_header:
                    # Don't draw the "extra" popover here as we might have other settings & this should be last.
                    layout.popover("SCULPT_PT_insert_asset_extra", text="", icon='PREFERENCES')
                    return

            # Extended settings (extra popover or non-header region).
            draw_insert_asset_extra(context, layout)

        return dict(
            idname="builtin.sculpt_insert_asset",
            label="Insert Asset",
            icon="PACKAGE",
            description=tip_(
                "Insert an object or asset on the sculpt surface\n"
                " \u2022 Click snaps the point onto the surface and follows the mouse\n"
                " \u2022 Release switches to scale: move the mouse away from or toward the origin, click to accept\n"
                " \u2022 Then rotate: mouse spins the object, X/Y/Z rotate around its own axes\n"
                " \u2022 S, G and R jump back to scale, surface move and rotation\n"
                " \u2022 Click again to confirm, Esc or right click cancels\n"
                " \u2022 Right click opens the browser to pick the source"),
            # The placement gizmo group draws the snap cursor's preview plane under the mouse, like
            # the interactive Add Cube/Cone tools, so the insert position is visible before the click.
            widget="VIEW3D_GGT_placement",
            keymap="3D View Tool: Sculpt, Insert Asset",
            draw_settings=draw_settings,
        )


# -----------------------------------------------------------------------------
# Sculpt Insert Asset panels

# RNA path (relative to the scene) of the tool's settings struct, and the reset operator of its
# correction panel. Kept in sync with `_SETTINGS_DATA_PATH` / `_RESET_OP_IDNAME` in
# `bl_operators/sculpt_insert_asset.py` (the settings themselves and the operators live there;
# the UI lives here, like everywhere else in `bl_ui`).
_INSERT_ASSET_SETTINGS_DATA_PATH = "sculpt_insert_asset"
_INSERT_ASSET_RESET_OP_IDNAME = "sculpt.insert_asset_correction_reset"


def draw_insert_asset_extra(context, layout):
    """Extended tool options, shared by the Extra Options popover and the non-header tool
    settings draw."""
    settings = getattr(context.scene, _INSERT_ASSET_SETTINGS_DATA_PATH)
    layout.use_property_split = False

    header, body = layout.panel("SCULPT_INSERT_face_sets", default_closed=False)
    header.prop(settings, "use_face_sets", text="Use Face Sets")
    if body is not None:
        body.active = settings.use_face_sets
        body.prop(settings, "replace_face_sets")
        row = body.row(align=True)
        row.prop(settings, "use_face_set_color", text="Custom Face Set Color")
        sub = row.row(align=True)
        sub.active = settings.use_face_set_color
        sub.prop(settings, "face_set_color", text="")

    # Cursor-driven Start Scale modes, as quick buttons here as well as in the header menu.
    layout.separator()
    row = layout.row(align=True)
    row.label(text="Start Scale")
    row.prop_enum(settings, "scale_mode", 'ZERO')
    row.prop_enum(settings, "scale_mode", 'ORIGINAL')
    layout.separator()

    header, body = layout.panel("SCULPT_INSERT_snap", default_closed=False)
    header.label(text="Snap")
    if body is not None:
        col = body.column()
        col.use_property_split = True
        col.prop(settings, "scale_sensitivity")
        col.prop(settings, "rotation_snap_step")

    header, body = layout.panel("SCULPT_INSERT_advanced", default_closed=False)
    header.label(text="Advanced")
    if body is not None:
        col = body.column()
        col.prop(settings, "apply_mask")
        col.prop(settings, "use_gizmo")


class SCULPT_PT_insert_asset_correction(Panel):
    bl_label = "Correction"
    bl_space_type = 'VIEW_3D'
    bl_region_type = 'HEADER'
    bl_ui_units_x = 14

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        settings = getattr(context.scene, _INSERT_ASSET_SETTINGS_DATA_PATH)

        layout.prop(settings, "use_correction")
        col = layout.column()
        col.active = settings.use_correction

        sub = col.column(heading="Offset Position", align=True)
        sub.prop(settings, "corr_use_offset", text="Use")
        row = sub.column(align=True)
        row.active = settings.corr_use_offset
        row.prop(settings, "corr_offset", text="")

        sub = col.column(heading="Rotation", align=True)
        sub.prop(settings, "corr_use_rotation", text="Use")
        row = sub.column(align=True)
        row.active = settings.corr_use_rotation
        row.prop(settings, "corr_rotation", text="")

        layout.separator()
        layout.operator(_INSERT_ASSET_RESET_OP_IDNAME)


class SCULPT_PT_insert_asset_extra(Panel):
    bl_label = "Extra Options"
    bl_space_type = 'VIEW_3D'
    bl_region_type = 'HEADER'
    bl_ui_units_x = 14

    @classmethod
    def poll(cls, context):
        return hasattr(context.scene, _INSERT_ASSET_SETTINGS_DATA_PATH)

    def draw(self, context):
        draw_insert_asset_extra(context, self.layout)


# -----------------------------------------------------------------------------
# Object Modes (named based on context.mode)

class _defs_edit_armature:

    @ToolDef.from_fn
    def roll():
        return dict(
            idname="builtin.roll",
            label="Roll",
            icon="ops.armature.bone.roll",
            widget="VIEW3D_GGT_tool_generic_handle_free",
            keymap=(),
        )

    @ToolDef.from_fn
    def bone_envelope():
        return dict(
            idname="builtin.bone_envelope",
            label="Bone Envelope",
            icon="ops.transform.bone_envelope",
            widget="VIEW3D_GGT_tool_generic_handle_free",
            keymap=(),
        )

    @ToolDef.from_fn
    def bone_size():
        return dict(
            idname="builtin.bone_size",
            label="B-Bone Size",
            icon="ops.transform.bone_size",
            widget="VIEW3D_GGT_tool_generic_handle_free",
            keymap=(),
        )

    @ToolDef.from_fn
    def extrude():
        return dict(
            idname="builtin.extrude",
            label="Extrude",
            icon="ops.armature.extrude_move",
            widget="VIEW3D_GGT_xform_extrude",
            keymap=(),
            draw_settings=_template_widget.VIEW3D_GGT_xform_extrude.draw_settings,
        )

    @ToolDef.from_fn
    def extrude_cursor():
        return dict(
            idname="builtin.extrude_to_cursor",
            label="Extrude to Cursor",
            cursor='CROSSHAIR',
            icon="ops.armature.extrude_cursor",
            widget=None,
            keymap=(),
        )


class _defs_edit_mesh:

    @ToolDef.from_fn
    def rip_region():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("mesh.rip_move")
            props_macro = props.MESH_OT_rip
            layout.prop(props_macro, "use_fill")

        return dict(
            idname="builtin.rip_region",
            label="Rip Region",
            icon="ops.mesh.rip",
            widget="VIEW3D_GGT_tool_generic_handle_free",
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def rip_edge():
        return dict(
            idname="builtin.rip_edge",
            label="Rip Edge",
            icon="ops.mesh.rip_edge",
            widget="VIEW3D_GGT_tool_generic_handle_free",
            keymap=(),
        )

    @ToolDef.from_fn
    def poly_build():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("mesh.polybuild_face_at_cursor_move")
            props_macro = props.MESH_OT_polybuild_face_at_cursor
            layout.prop(props_macro, "create_quads")

        def description(_context, _item, km):
            if km is not None:
                kmi_add = km.keymap_items.find_from_operator("mesh.polybuild_face_at_cursor_move")
                kmi_extrude = km.keymap_items.find_from_operator("mesh.polybuild_extrude_at_cursor_move")
                kmi_delete = km.keymap_items.find_from_operator("mesh.polybuild_delete_at_cursor")
            else:
                kmi_add = None
                kmi_extrude = None
                kmi_delete = None
            return tip_(
                "Use multiple operators in an interactive way to add, delete, or move geometry\n"
                " \u2022 {:s} - Add geometry by moving the cursor close to an element\n"
                " \u2022 {:s} - Extrude edges by moving the cursor\n"
                " \u2022 {:s} - Delete mesh element"
            ).format(
                kmi_to_string_or_none(kmi_add),
                kmi_to_string_or_none(kmi_extrude),
                kmi_to_string_or_none(kmi_delete),
            )
        return dict(
            idname="builtin.poly_build",
            description=description,
            label="Poly Build",
            icon="ops.mesh.polybuild_hover",
            widget="VIEW3D_GGT_mesh_preselect_elem",
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def edge_slide():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("transform.edge_slide")
            layout.prop(props, "correct_uv")

        return dict(
            idname="builtin.edge_slide",
            label="Edge Slide",
            icon="ops.transform.edge_slide",
            widget="VIEW3D_GGT_tool_generic_handle_normal",
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def vert_slide():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("transform.vert_slide")
            layout.prop(props, "correct_uv")

        return dict(
            idname="builtin.vertex_slide",
            label="Vertex Slide",
            icon="ops.transform.vert_slide",
            widget="VIEW3D_GGT_tool_generic_handle_free",
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def spin():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("mesh.spin")
            layout.prop(props, "steps")
            layout.prop(props, "dupli")
            props = tool.gizmo_group_properties("MESH_GGT_spin")
            row = layout.row(align=True)
            row.prop(props, "axis", expand=True)

        return dict(
            idname="builtin.spin",
            label="Spin",
            icon="ops.mesh.spin",
            widget="MESH_GGT_spin",
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def inset():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("mesh.inset")
            layout.prop(props, "use_outset")
            layout.prop(props, "use_individual")
            layout.prop(props, "use_even_offset")
            layout.prop(props, "use_relative_offset")

        return dict(
            idname="builtin.inset_faces",
            label="Inset Faces",
            icon="ops.mesh.inset",
            widget="VIEW3D_GGT_tool_generic_handle_free",
            widget_properties=[
                ("radius", 75.0),
                ("backdrop_fill_alpha", 0.0),
            ],
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def bevel():
        def draw_settings(context, layout, tool, *, extra=False):
            props = tool.operator_properties("mesh.bevel")

            region_is_header = context.region.type == 'TOOL_HEADER'

            edge_bevel = props.affect == 'EDGES'

            if not extra:
                if region_is_header:
                    layout.prop(props, "offset_type", text="")
                else:
                    layout.row().prop(props, "affect", expand=True)
                    layout.separator()
                    layout.prop(props, "offset_type")

                layout.prop(props, "segments")

                if region_is_header:
                    layout.prop(props, "affect", text="")

                layout.prop(props, "profile", text="Shape", slider=True)

                if region_is_header:
                    layout.popover("TOPBAR_PT_tool_settings_extra", text="...")
                else:
                    extra = True

            if extra:
                layout.use_property_split = True
                layout.use_property_decorate = False

                layout.prop(props, "material")

                col = layout.column()
                col.prop(props, "harden_normals")
                col.prop(props, "clamp_overlap")
                col.prop(props, "loop_slide")

                col = layout.column(heading="Mark")
                col.active = edge_bevel
                col.prop(props, "mark_seam", text="Seam")
                col.prop(props, "mark_sharp", text="Sharp")

                col = layout.column()
                col.active = edge_bevel
                col.prop(props, "miter_outer", text="Miter Outer")
                col.prop(props, "miter_inner", text="Inner")
                if props.miter_inner == 'ARC':
                    col.prop(props, "spread")

                layout.separator()

                col = layout.column()
                col.active = edge_bevel
                col.prop(props, "vmesh_method", text="Intersections")

                layout.prop(props, "face_strength_mode", text="Face Strength")

                layout.prop(props, "profile_type")

                if props.profile_type == 'CUSTOM':
                    tool_settings = context.tool_settings
                    layout.template_curveprofile(tool_settings, "custom_bevel_profile_preset")

        return dict(
            idname="builtin.bevel",
            label="Bevel",
            icon="ops.mesh.bevel",
            widget="VIEW3D_GGT_tool_generic_handle_normal",
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def extrude():
        return dict(
            idname="builtin.extrude_region",
            label="Extrude Region",
            # The operator description isn't useful in this case, give our own.
            description=(
                "Extrude freely or along an axis"
            ),
            icon="ops.mesh.extrude_region_move",
            widget="VIEW3D_GGT_xform_extrude",
            # Important to use same operator as 'E' key.
            operator="view3d.edit_mesh_extrude_move_normal",
            keymap=(),
            draw_settings=_template_widget.VIEW3D_GGT_xform_extrude.draw_settings,
        )

    @ToolDef.from_fn
    def extrude_manifold():
        return dict(
            idname="builtin.extrude_manifold",
            label="Extrude Manifold",
            description=(
                "Extrude, dissolves edges whose faces form a flat surface and intersect new edges"
            ),
            icon="ops.mesh.extrude_manifold",
            widget="VIEW3D_GGT_tool_generic_handle_normal",
            keymap=(),
        )

    @ToolDef.from_fn
    def extrude_normals():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("mesh.extrude_region_shrink_fatten")
            props_macro = props.TRANSFORM_OT_shrink_fatten
            layout.prop(props_macro, "use_even_offset")
        return dict(
            idname="builtin.extrude_along_normals",
            label="Extrude Along Normals",
            icon="ops.mesh.extrude_region_shrink_fatten",
            widget="VIEW3D_GGT_tool_generic_handle_normal",
            operator="mesh.extrude_region_shrink_fatten",
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def extrude_individual():
        return dict(
            idname="builtin.extrude_individual",
            label="Extrude Individual",
            icon="ops.mesh.extrude_faces_move",
            widget="VIEW3D_GGT_tool_generic_handle_normal",
            keymap=(),
        )

    @ToolDef.from_fn
    def extrude_cursor():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("mesh.dupli_extrude_cursor")
            layout.prop(props, "rotate_source")

        return dict(
            idname="builtin.extrude_to_cursor",
            label="Extrude to Cursor",
            cursor='CROSSHAIR',
            icon="ops.mesh.dupli_extrude_cursor",
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def loopcut_slide():

        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("mesh.loopcut_slide")
            props_macro = props.MESH_OT_loopcut
            layout.prop(props_macro, "number_cuts")
            props_macro = props.TRANSFORM_OT_edge_slide
            layout.prop(props_macro, "correct_uv")

        return dict(
            idname="builtin.loop_cut",
            label="Loop Cut",
            icon="ops.mesh.loopcut_slide",
            widget="VIEW3D_GGT_mesh_preselect_edgering",
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def offset_edge_loops_slide():
        return dict(
            idname="builtin.offset_edge_loop_cut",
            label="Offset Edge Loop Cut",
            icon="ops.mesh.offset_edge_loops_slide",
            widget=None,
            keymap=(),
        )

    @ToolDef.from_fn
    def vertex_smooth():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("mesh.vertices_smooth")
            layout.prop(props, "repeat")
        return dict(
            idname="builtin.smooth",
            label="Smooth",
            icon="ops.mesh.vertices_smooth",
            widget="VIEW3D_GGT_tool_generic_handle_normal",
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def vertex_randomize():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("transform.vertex_random")
            layout.prop(props, "uniform")
            layout.prop(props, "normal")
            layout.prop(props, "seed")
        return dict(
            idname="builtin.randomize",
            label="Randomize",
            icon="ops.transform.vertex_random",
            widget="VIEW3D_GGT_tool_generic_handle_normal",
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def tosphere():
        return dict(
            idname="builtin.to_sphere",
            label="To Sphere",
            icon="ops.transform.tosphere",
            widget=None,
            keymap=(),
        )

    @ToolDef.from_fn
    def shrink_fatten():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("transform.shrink_fatten")
            layout.prop(props, "use_even_offset")

        return dict(
            idname="builtin.shrink_fatten",
            label="Shrink/Fatten",
            icon="ops.transform.shrink_fatten",
            widget="VIEW3D_GGT_tool_generic_handle_normal",
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def push_pull():
        return dict(
            idname="builtin.push_pull",
            label="Push/Pull",
            icon="ops.transform.push_pull",
            widget="VIEW3D_GGT_tool_generic_handle_normal",
            keymap=(),
        )

    @ToolDef.from_fn
    def knife():
        def draw_settings(_context, layout, tool, *, extra=False):
            show_extra = False
            props = tool.operator_properties("mesh.knife_tool")
            if not extra:
                layout.prop(props, "use_occlude_geometry")
                layout.prop(props, "only_selected")
                layout.prop(props, "xray")
                region_is_header = bpy.context.region.type == 'TOOL_HEADER'
                if region_is_header:
                    show_extra = True
                else:
                    extra = True
            if extra:
                layout.use_property_decorate = False
                layout.use_property_split = True

                layout.prop(props, "visible_measurements")
                layout.prop(props, "angle_snapping")
                layout.prop(props, "angle_snapping_increment", text="Snap Increment")
            if show_extra:
                layout.popover("TOPBAR_PT_tool_settings_extra", text="...")
        return dict(
            idname="builtin.knife",
            label="Knife",
            cursor='KNIFE',
            icon="ops.mesh.knife_tool",
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
            options={'KEYMAP_FALLBACK'},
        )

    @ToolDef.from_fn
    def bisect():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("mesh.bisect")
            layout.prop(props, "use_fill")
            layout.prop(props, "clear_inner")
            layout.prop(props, "clear_outer")
            layout.prop(props, "threshold")
        return dict(
            idname="builtin.bisect",
            label="Bisect",
            icon="ops.mesh.bisect",
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
        )


def curve_draw_settings(context, layout, tool, *, extra=False):
    # Tool settings initialize operator options.
    tool_settings = context.tool_settings
    cps = tool_settings.curve_paint_settings
    region_type = context.region.type

    if region_type == 'TOOL_HEADER':
        if not extra:
            layout.prop(cps, "curve_type", text="")
            layout.prop(cps, "depth_mode", expand=True)
            layout.popover("TOPBAR_PT_tool_settings_extra", text="...")
            return

    layout.use_property_split = True
    layout.use_property_decorate = False

    if region_type != 'TOOL_HEADER':
        layout.prop(cps, "curve_type")
        layout.separator()
    if cps.curve_type == 'BEZIER':
        layout.prop(cps, "fit_method")
        layout.prop(cps, "error_threshold")
        if region_type != 'TOOL_HEADER':
            row = layout.row(heading="Detect Corners", align=True)
        else:
            row = layout.row(heading="Corners", align=True)
        row.prop(cps, "use_corners_detect", text="")
        sub = row.row(align=True)
        sub.active = cps.use_corners_detect
        sub.prop(cps, "corner_angle", text="")
        layout.separator()

    col = layout.column(align=True)
    col.prop(cps, "radius_taper_start", text="Taper Start", slider=True)
    col.prop(cps, "radius_taper_end", text="End", slider=True)
    col = layout.column(align=True)
    col.prop(cps, "radius_min", text="Radius Min")
    col.prop(cps, "radius_max", text="Max")
    col.prop(cps, "use_pressure_radius")

    if region_type != 'TOOL_HEADER' or cps.depth_mode == 'SURFACE':
        layout.separator()

    if region_type != 'TOOL_HEADER':
        row = layout.row()
        row.prop(cps, "depth_mode", expand=True)
    if cps.depth_mode == 'SURFACE':
        col = layout.column()
        col.prop(cps, "use_project_only_selected")
        col.prop(cps, "surface_offset")
        col.prop(cps, "use_offset_absolute")
        col.prop(cps, "use_stroke_endpoints")
        if cps.use_stroke_endpoints:
            colsub = layout.column(align=True)
            colsub.prop(cps, "surface_plane")

    props = tool.operator_properties("curves.draw")
    col = layout.column(align=True)
    col.prop(props, "is_curve_2d", text="Curve 2D")
    col.prop(props, "bezier_as_nurbs", text="As NURBS")


class _defs_edit_curve:

    @ToolDef.from_fn
    def draw():
        return dict(
            idname="builtin.draw",
            label="Draw",
            cursor='PAINT_BRUSH',
            icon="ops.curve.draw",
            widget=None,
            keymap=(),
            draw_settings=curve_draw_settings,
        )

    @ToolDef.from_fn
    def extrude():
        return dict(
            idname="builtin.extrude",
            label="Extrude",
            icon="ops.curve.extrude_move",
            widget="VIEW3D_GGT_xform_extrude",
            keymap=(),
            draw_settings=_template_widget.VIEW3D_GGT_xform_extrude.draw_settings,
        )

    @ToolDef.from_fn
    def extrude_cursor():
        return dict(
            idname="builtin.extrude_cursor",
            label="Extrude to Cursor",
            cursor='CROSSHAIR',
            icon="ops.curve.extrude_cursor",
            widget=None,
            keymap=(),
        )

    @ToolDef.from_fn
    def pen():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("curve.pen")
            layout.prop(props, "close_spline")
            layout.prop(props, "extrude_handle")
        return dict(
            idname="builtin.pen",
            label="Curve Pen",
            cursor='CROSSHAIR',
            icon="ops.curve.pen",
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def tilt():
        return dict(
            idname="builtin.tilt",
            label="Tilt",
            icon="ops.transform.tilt",
            widget="VIEW3D_GGT_tool_generic_handle_free",
            keymap=(),
        )

    @ToolDef.from_fn
    def curve_radius():
        return dict(
            idname="builtin.radius",
            label="Radius",
            description=(
                "Expand or contract the radius of the selected curve points"
            ),
            icon="ops.curve.radius",
            widget="VIEW3D_GGT_tool_generic_handle_free",
            keymap=(),
        )

    @ToolDef.from_fn
    def curve_vertex_randomize():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("transform.vertex_random")
            layout.prop(props, "uniform")
            layout.prop(props, "normal")
            layout.prop(props, "seed")
        return dict(
            idname="builtin.randomize",
            label="Randomize",
            icon="ops.curve.vertex_random",
            widget="VIEW3D_GGT_tool_generic_handle_normal",
            keymap=(),
            draw_settings=draw_settings,
        )


class _defs_edit_curves:

    @ToolDef.from_fn
    def draw():
        def curve_draw(context, layout, tool, *, extra=False):
            curve_draw_settings(context, layout, tool, extra=extra)

        return dict(
            idname="builtin.draw",
            label="Draw",
            cursor='PAINT_BRUSH',
            icon="ops.curve.draw",
            widget=None,
            keymap=(),
            draw_settings=curve_draw,
        )

    @ToolDef.from_fn
    def pen():
        def draw_settings(context, layout, tool):
            props = tool.operator_properties("curves.pen")
            layout.prop(props, "size")
        return dict(
            idname="builtin.pen",
            label="Pen",
            cursor='CROSSHAIR',
            icon="ops.curve.pen",
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
        )


class _defs_edit_text:

    @ToolDef.from_fn
    def select_text():
        return dict(
            idname="builtin.select_text",
            label="Select Text",
            cursor='TEXT',
            icon="ops.generic.select_box",
            widget=None,
            keymap=(),
        )


class _defs_pose:

    @ToolDef.from_fn
    def breakdown():
        return dict(
            idname="builtin.breakdowner",
            label="Breakdowner",
            icon="ops.pose.breakdowner",
            widget=None,
            keymap="3D View Tool: Breakdowner",
        )

    @ToolDef.from_fn
    def push():
        return dict(
            idname="builtin.push",
            label="Push",
            icon="ops.pose.push",
            widget=None,
            keymap="3D View Tool: Push",
        )

    @ToolDef.from_fn
    def relax():
        return dict(
            idname="builtin.relax",
            label="Relax",
            icon="ops.pose.relax",
            widget=None,
            keymap="3D View Tool: Relax",
        )


class _defs_particle:

    @staticmethod
    def generate_from_brushes(context):
        return generate_from_enum_ex(
            context,
            idname_prefix="builtin_brush.",
            icon_prefix="brush.particle.",
            type=bpy.types.ParticleEdit,
            attr="tool",
            options={'USE_BRUSHES'}
        )


def _active_gradient_layer(context):
    """The active Gradient row of the layered material the paint tools write, or None.

    The Color Gradient tool edits this row instead of painting while it is active, so its
    settings show the row's own parameters instead of the Sculpt gradient colors.
    """
    if context is None:
        # The tool registry flattens the active tool lists once with no context at startup.
        return None
    tool_settings = context.tool_settings
    if tool_settings is None:
        return None
    ob = context.active_object
    mat = ob.active_material if ob is not None else None
    if mat is None or not mat.is_layered:
        return None
    # A Gradient mask correction is the active item of its row's mask: the item holds the line, not
    # the row. A plain mask item has no gradient, so the header stays out of the mask's way.
    layer = mat.paint_layers.active_mask_item
    if layer is None:
        if tool_settings.paint_mode.layer_target_mode == 'MASK':
            # A Mask stroke paints the row's mask, which the gradient's own line does not reach.
            return None
        layer = mat.paint_layers.active
    if layer is None or not layer.gradient_supported:
        return None
    return layer


def _draw_layer_gradient_tool_settings(layout, context, layer, region_is_header):
    row = layout.row(align=True)
    row.label(text="Layer Gradient", icon='LAYER_ACTIVE')
    row.prop(layer, "gradient_gizmo", text="", toggle=True, icon='GIZMO')
    layout.prop(layer, "gradient_type", expand=True)
    layout.prop(layer, "gradient_distribution", expand=True)
    if layer.gradient_distribution == 'MIDPOINT':
        layout.prop(layer, "gradient_midpoint", slider=True)
    layout.prop(layer, "gradient_repeat")

    paint_mode = context.tool_settings.paint_mode
    action = layout.row(align=True)
    action.prop(paint_mode, "gradient_tool_mode", expand=True)

    snap = layout.row(align=True)
    snap.prop(paint_mode, "gradient_snap",
              text="" if region_is_header else "Snap to Surface",
              toggle=True,
              icon='SNAP_ON' if paint_mode.gradient_snap else 'SNAP_OFF')

    if not region_is_header:
        layout.label(text="Move: drag the handles. Stroke: drag to redraw the line.", icon='INFO')
        layout.label(text="The line is also editable in the Gradient panel", icon='INFO')


class _defs_sculpt:
    @ToolDef.from_fn
    def mask():
        return dict(
            idname="builtin_brush.mask",
            label="Mask",
            icon="brush.sculpt.mask",
            options={'USE_BRUSHES'},
            brush_type='MASK',
        )

    @ToolDef.from_fn
    def draw_face_sets():
        return dict(
            idname="builtin_brush.draw_face_sets",
            label="Draw Face Sets",
            icon="brush.sculpt.draw_face_sets",
            options={'USE_BRUSHES'},
            brush_type='DRAW_FACE_SETS',
        )

    @ToolDef.from_fn
    def paint():
        return dict(
            idname="builtin_brush.paint",
            label="Paint",
            icon="brush.sculpt.paint",
            options={'USE_BRUSHES'},
            brush_type='PAINT',
        )

    @ToolDef.from_fn
    def erase():
        return dict(
            idname="builtin_brush.erase",
            label="Erase",
            icon="brush.gpencil_draw.erase",
            options={'USE_BRUSHES'},
            brush_type='ERASE',
        )

    @ToolDef.from_fn
    def texture_fill():
        return dict(
            idname="builtin_brush.texture_fill",
            label="Fill",
            icon="brush.paint_texture.fill",
            options={'USE_BRUSHES'},
            brush_type='TEXTURE_FILL',
        )

    @staticmethod
    def poll_dyntopo(context):
        if context is None:
            return True
        return context.sculpt_object and context.sculpt_object.use_dynamic_topology_sculpting

    @ToolDef.from_fn
    def dyntopo_density():
        return dict(
            idname="builtin_brush.simplify",
            label="Density",
            icon="brush.sculpt.simplify",
            options={'USE_BRUSHES'},
            brush_type='SIMPLIFY',
        )

    @staticmethod
    def poll_multires(context):
        if context is None or context.sculpt_object is None:
            return True

        for mod in context.sculpt_object.modifiers:
            if mod.type == 'MULTIRES':
                return True
        return False

    @ToolDef.from_fn
    def multires_eraser():
        return dict(
            idname="builtin_brush.displacement_eraser",
            label="Multires Displacement Eraser",
            icon="brush.sculpt.displacement_eraser",
            options={'USE_BRUSHES'},
            brush_type='DISPLACEMENT_ERASER',
        )

    @ToolDef.from_fn
    def multires_smear():
        return dict(
            idname="builtin_brush.displacement_smear",
            label="Multires Displacement Smear",
            icon="brush.sculpt.displacement_smear",
            options={'USE_BRUSHES'},
            brush_type='DISPLACEMENT_SMEAR',
        )

    @staticmethod
    def draw_lasso_stroke_settings(layout, props, draw_inline, draw_popover):
        if draw_inline:
            layout.prop(props, "use_smooth_stroke", text="Stabilize Stroke")

            layout.use_property_split = True
            layout.use_property_decorate = False
            col = layout.column()
            col.active = props.use_smooth_stroke
            col.prop(props, "smooth_stroke_radius", text="Radius", slider=True)
            col.prop(props, "smooth_stroke_factor", text="Factor", slider=True)

        if draw_popover:
            layout.popover("TOPBAR_PT_tool_settings_extra", text="Stroke")

    @staticmethod
    def draw_trim_slice_settings(layout, props):
        if props.trim_mode != 'SLICE':
            return
        layout.prop(props, "use_slice_mask_selection", expand=False)
        layout.prop(props, "use_slice_random_face_set", expand=False)
        layout.prop(props, "use_slice_new_object", expand=False)

    @ToolDef.from_fn
    def mask_border():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("paint.mask_box_gesture")
            layout.prop(props, "use_front_faces_only", expand=False)

        return dict(
            idname="builtin.box_mask",
            label="Box Mask",
            icon="ops.sculpt.border_mask",
            widget=None,
            cursor='PAINT_CROSS',
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def mask_lasso():
        def draw_settings(_context, layout, tool, *, extra=False):
            draw_popover = False
            props = tool.operator_properties("paint.mask_lasso_gesture")

            if not extra:
                layout.prop(props, "use_front_faces_only", expand=False)
                region_is_header = bpy.context.region.type == 'TOOL_HEADER'
                if region_is_header:
                    draw_popover = True
                else:
                    extra = True

            _defs_sculpt.draw_lasso_stroke_settings(layout, props, extra, draw_popover)

        return dict(
            idname="builtin.lasso_mask",
            label="Lasso Mask",
            icon="ops.sculpt.lasso_mask",
            widget=None,
            cursor='PAINT_CROSS',
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def mask_line():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("paint.mask_line_gesture")
            layout.prop(props, "use_front_faces_only", expand=False)
            layout.prop(props, "use_limit_to_segment", expand=False)

        return dict(
            idname="builtin.line_mask",
            label="Line Mask",
            icon="ops.sculpt.line_mask",
            widget=None,
            cursor='PAINT_CROSS',
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def mask_polyline():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("paint.mask_polyline_gesture")
            layout.prop(props, "use_front_faces_only", expand=False)

        return dict(
            idname="builtin.polyline_mask",
            label="Polyline Mask",
            icon="ops.sculpt.polyline_mask",
            widget=None,
            cursor='PAINT_CROSS',
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def hide_border():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("paint.hide_show")
            layout.prop(props, "area", expand=False)

        return dict(
            idname="builtin.box_hide",
            label="Box Hide",
            icon="ops.sculpt.border_hide",
            widget=None,
            cursor='PAINT_CROSS',
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def hide_lasso():
        def draw_settings(_context, layout, tool, *, extra=False):
            draw_popover = False
            props = tool.operator_properties("paint.hide_show_lasso_gesture")

            if not extra:
                layout.prop(props, "area", expand=False)
                region_is_header = bpy.context.region.type == 'TOOL_HEADER'
                if region_is_header:
                    draw_popover = True
                else:
                    extra = True

            _defs_sculpt.draw_lasso_stroke_settings(layout, props, extra, draw_popover)

        return dict(
            idname="builtin.lasso_hide",
            label="Lasso Hide",
            icon="ops.sculpt.lasso_hide",
            widget=None,
            cursor='PAINT_CROSS',
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def hide_line():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("paint.hide_show_line_gesture")
            layout.prop(props, "use_limit_to_segment", expand=False)

        return dict(
            idname="builtin.line_hide",
            label="Line Hide",
            icon="ops.sculpt.line_hide",
            widget=None,
            cursor='PAINT_CROSS',
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def hide_polyline():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("paint.hide_show_polyline_gesture")
            layout.prop(props, "area", expand=False)

        return dict(
            idname="builtin.polyline_hide",
            label="Polyline Hide",
            icon="ops.sculpt.polyline_hide",
            widget=None,
            cursor='PAINT_CROSS',
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def face_set_box():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("sculpt.face_set_box_gesture")
            layout.prop(props, "use_front_faces_only", expand=False)

        return dict(
            idname="builtin.box_face_set",
            label="Box Face Set",
            icon="ops.sculpt.border_face_set",
            widget=None,
            cursor='PAINT_CROSS',
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def face_set_lasso():
        def draw_settings(_context, layout, tool, *, extra=False):
            draw_popover = False
            props = tool.operator_properties("sculpt.face_set_lasso_gesture")

            if not extra:
                layout.prop(props, "use_front_faces_only", expand=False)
                region_is_header = bpy.context.region.type == 'TOOL_HEADER'
                if region_is_header:
                    draw_popover = True
                else:
                    extra = True

            _defs_sculpt.draw_lasso_stroke_settings(layout, props, extra, draw_popover)

        return dict(
            idname="builtin.lasso_face_set",
            label="Lasso Face Set",
            icon="ops.sculpt.lasso_face_set",
            widget=None,
            cursor='PAINT_CROSS',
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def face_set_line():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("sculpt.face_set_line_gesture")
            layout.prop(props, "use_front_faces_only", expand=False)
            layout.prop(props, "use_limit_to_segment", expand=False)
            layout.prop(props, "keep_existing_face_sets", expand=False)

        return dict(
            idname="builtin.line_face_set",
            label="Line Face Set",
            icon="ops.sculpt.line_face_set",
            widget=None,
            cursor='PAINT_CROSS',
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def face_set_polyline():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("sculpt.face_set_polyline_gesture")
            layout.prop(props, "use_front_faces_only", expand=False)

        return dict(
            idname="builtin.polyline_face_set",
            label="Polyline Face Set",
            icon="ops.sculpt.polyline_face_set",
            widget=None,
            cursor='PAINT_CROSS',
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def trim_box():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("sculpt.trim_box_gesture")
            layout.prop(props, "trim_solver", expand=False)
            layout.prop(props, "trim_mode", expand=False)
            layout.prop(props, "trim_orientation", expand=False)
            layout.prop(props, "trim_extrude_mode", expand=False)
            layout.prop(props, "use_cursor_depth", expand=False)
            _defs_sculpt.draw_trim_slice_settings(layout, props)
        return dict(
            idname="builtin.box_trim",
            label="Box Trim",
            icon="ops.sculpt.box_trim",
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def trim_lasso():
        def draw_settings(_context, layout, tool, *, extra=False):
            draw_popover = False
            props = tool.operator_properties("sculpt.trim_lasso_gesture")

            if not extra:
                layout.prop(props, "trim_solver", expand=False)
                layout.prop(props, "trim_mode", expand=False)
                layout.prop(props, "trim_orientation", expand=False)
                layout.prop(props, "trim_extrude_mode", expand=False)
                layout.prop(props, "use_cursor_depth", expand=False)
                _defs_sculpt.draw_trim_slice_settings(layout, props)
                region_is_header = bpy.context.region.type == 'TOOL_HEADER'
                if region_is_header:
                    draw_popover = True
                else:
                    extra = True

            _defs_sculpt.draw_lasso_stroke_settings(layout, props, extra, draw_popover)

        return dict(
            idname="builtin.lasso_trim",
            label="Lasso Trim",
            icon="ops.sculpt.lasso_trim",
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def trim_line():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("sculpt.trim_line_gesture")
            layout.prop(props, "trim_solver", expand=False)
            layout.prop(props, "trim_mode", expand=False)
            layout.prop(props, "trim_orientation", expand=False)
            layout.prop(props, "trim_extrude_mode", expand=False)
            layout.prop(props, "use_cursor_depth", expand=False)
            _defs_sculpt.draw_trim_slice_settings(layout, props)
            layout.prop(props, "use_limit_to_segment", expand=False)
        return dict(
            idname="builtin.line_trim",
            label="Line Trim",
            icon="ops.sculpt.line_trim",
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def trim_polyline():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("sculpt.trim_polyline_gesture")
            layout.prop(props, "trim_solver", expand=False)
            layout.prop(props, "trim_mode", expand=False)
            layout.prop(props, "trim_orientation", expand=False)
            layout.prop(props, "trim_extrude_mode", expand=False)
            layout.prop(props, "use_cursor_depth", expand=False)
            _defs_sculpt.draw_trim_slice_settings(layout, props)

        return dict(
            idname="builtin.polyline_trim",
            label="Polyline Trim",
            icon="ops.sculpt.polyline_trim",
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def project_line():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("sculpt.project_line_gesture")
            layout.prop(props, "use_limit_to_segment", expand=False)

        return dict(
            idname="builtin.line_project",
            label="Line Project",
            icon="ops.sculpt.line_project",
            widget=None,
            cursor='PAINT_CROSS',
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def mesh_filter():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("sculpt.mesh_filter")
            layout.prop(props, "type", expand=False)
            layout.prop(props, "strength")
            row = layout.row(align=True)
            row.prop(props, "deform_axis")
            layout.prop(props, "orientation", expand=False)
            if props.type == 'SURFACE_SMOOTH':
                layout.prop(props, "surface_smooth_shape_preservation", expand=False)
                layout.prop(props, "surface_smooth_current_vertex", expand=False)
            elif props.type == 'SHARPEN':
                layout.prop(props, "sharpen_smooth_ratio", expand=False)
                layout.prop(props, "sharpen_intensify_detail_strength", expand=False)
                layout.prop(props, "sharpen_curvature_smooth_iterations", expand=False)

        return dict(
            idname="builtin.mesh_filter",
            label="Mesh Filter",
            icon="ops.sculpt.mesh_filter",
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def cloth_filter():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("sculpt.cloth_filter")
            layout.prop(props, "type", expand=False)
            layout.prop(props, "strength")
            row = layout.row(align=True)
            row.prop(props, "force_axis")
            layout.prop(props, "orientation", expand=False)
            layout.prop(props, "cloth_mass")
            layout.prop(props, "cloth_damping")
            layout.prop(props, "use_face_sets")
            layout.prop(props, "use_collisions")

        return dict(
            idname="builtin.cloth_filter",
            label="Cloth Filter",
            icon="ops.sculpt.cloth_filter",
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def color_filter():
        def draw_settings(context, layout, tool):
            props = tool.operator_properties("sculpt.color_filter")
            settings = context.tool_settings.sculpt
            ups = settings.unified_paint_settings if settings else None
            region_is_header = context.region.type == 'TOOL_HEADER'

            layout.prop(props, "type", expand=False)

            if props.type == 'FILL' and ups:
                row = layout.row(align=True)
                if region_is_header:
                    row.ui_units_x = 4
                    row.prop(ups, "color", text="")
                    row.prop(ups, "secondary_color", text="")
                else:
                    row.prop(ups, "color", text="")
                    row.prop(ups, "secondary_color", text="")
                    row.operator("paint.brush_colors_flip", icon='FILE_REFRESH', text="")

            layout.prop(props, "strength")

        return dict(
            idname="builtin.color_filter",
            label="Color Filter",
            icon="ops.sculpt.color_filter",
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def color_gradient():
        def draw_settings(context, layout, tool):
            settings = context.tool_settings.sculpt
            region_is_header = context.region.type == 'TOOL_HEADER'

            layer = _active_gradient_layer(context)
            if layer is not None:
                _draw_layer_gradient_tool_settings(layout, context, layer, region_is_header)
                return

            layout.prop(settings, "gradient_type", text="" if region_is_header else "Type")
            if settings.gradient_type == 'CURVE':
                if region_is_header:
                    layout.popover("VIEW3D_PT_sculpt_color_gradient_curve_advanced", text="Curve")
                else:
                    col = layout.column(align=True)
                    col.prop(settings, "gradient_curve_mode", text="Mode")
                    col.prop(settings, "gradient_curve_width")
                    col.prop(settings, "gradient_curve_smooth", slider=True)
                    col.prop(settings, "gradient_curve_distance", text="Distance")
            is_mask_target = paint_mask_target_active(context)
            if is_mask_target:
                # A Mask stroke writes one grayscale value; the gradient colors and ramp do not
                # reach it, so the Alpha pair replaces them in place.
                brush = settings.brush
                channel = _mask_alpha_channel(context, brush)
                if channel is not None:
                    _draw_mask_alpha_pair(layout, channel)
                elif brush is not None:
                    # Base Color / Coverage take their value from the brush colors; keep those
                    # editable instead of leaving the Mask branch without any value control.
                    row = layout.row(align=True)
                    UnifiedPaintPanel.prop_unified_color(row, context, brush, "color", text="")
                    UnifiedPaintPanel.prop_unified_color(
                        row, context, brush, "secondary_color", text="")
                    row.operator("paint.brush_colors_flip", icon='FILE_REFRESH', text="")
                draw_mask_alpha_source(layout, context, brush, channel=channel)
            else:
                row = layout.row(align=True)
                row.prop(settings, "gradient_color_source", expand=True)
                if settings.gradient_color_source == 'COLORS':
                    row = layout.row(align=True)
                    if region_is_header:
                        row.ui_units_x = 4
                    row.prop(settings, "gradient_color", text="")
                    row.prop(settings, "gradient_secondary_color", text="")
                    row.operator("sculpt.color_gradient_colors_flip", icon='FILE_REFRESH', text="")
                else:
                    layout.template_color_ramp(
                        settings, "gradient_color_ramp", expand=True, compact=region_is_header,
                    )
                    layout.operator(
                        "sculpt.color_gradient_colors_flip", icon='ARROW_LEFTRIGHT', text="Flip")
                # Color Mode / Interpolation live on the ramp but drive the Colors source as well.
                layout.popover(
                    "VIEW3D_PT_sculpt_color_gradient_ramp_advanced", text="Color Ramp Advanced")
            layout.prop(settings, "gradient_opacity", text="Opacity", slider=True)
            layout.prop(settings, "gradient_blend_mode", text="Blend")
            layout.prop(settings, "gradient_repeat", text="Repeat")
            if settings.gradient_type != 'CURVE':
                # Interactive editing: the gradient stays live with draggable handles after the
                # drag ends; confirmed with Enter, cancelled with Esc.
                props = tool.operator_properties("sculpt.color_gradient")
                layout.prop(props, "interactive")
            if (not is_mask_target and
                    context.tool_settings.paint_mode.canvas_source in {'MATERIAL', 'MATERIAL_PAINT'}):
                show_custom = (
                    context.tool_settings.paint_mode.canvas_source == 'MATERIAL_PAINT')
                if region_is_header:
                    # The header has no room for the channel list; the popover keeps the
                    # channel choice (the only selector this tool has) one click away.
                    brush = settings.brush
                    if brush is not None and brush.material_paint is not None:
                        layout.popover(
                            "VIEW3D_PT_sculpt_color_gradient_channels", text="Channels")
                else:
                    from bl_ui.properties_paint_common import draw_gradient_tool_channels
                    draw_gradient_tool_channels(
                        layout, context, settings.brush, settings,
                        show_custom=show_custom,
                        color_ramp_owner=settings,
                        color_ramp_prop="gradient_color_ramp",
                    )

        return dict(
            idname="builtin.color_gradient",
            label="Color Gradient",
            icon="ops.paint.weight_gradient",
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def mask_by_color():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("sculpt.mask_by_color")
            layout.prop(props, "threshold")
            layout.prop(props, "contiguous")
            layout.prop(props, "invert")
            layout.prop(props, "preserve_previous_mask")

        return dict(
            idname="builtin.mask_by_color",
            label="Mask by Color",
            icon="ops.sculpt.mask_by_color",
            widget=None,
            cursor='PAINT_CROSS',
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def mask_by_topology_island():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("sculpt.mask_by_topology_island")
            layout.prop(props, "preserve_previous_mask")

        return dict(
            idname="builtin.mask_by_topology_island",
            label="Mask Topology Island",
            icon="glyph:e762",
            widget=None,
            cursor='EYEDROPPER',
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def clone():
        def draw_settings(context, layout, _tool):
            paint = context.tool_settings.sculpt
            layout.prop(paint, "clone_mode", text="Mode")
            layout.prop(paint, "clone_blend", text="Blend", expand=True)
            layout.operator("paint.clone_source_reset", text="Reset Source")

        return dict(
            idname="builtin_brush.clone",
            label="Clone Stamp",
            icon="brush.paint_texture.clone",
            options={'USE_BRUSHES'},
            brush_type='CLONE',
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def clone_mesh():
        def draw_settings(context, layout, _tool):
            # Shown in the Active Tool panel only, the tool header stays empty.
            if context.region.type == 'TOOL_HEADER':
                return
            paint = context.tool_settings.sculpt
            brush = paint.brush
            layout.prop(paint, "clone_mode", text="Mode")
            if brush is not None:
                layout.prop(brush.clone_stamp_mesh, "apply_mode", text="Apply")
                layout.prop(brush.clone_stamp_mesh, "missing_source", text="Missing Source")
            layout.operator("paint.clone_mesh_source_reset", text="Reset Source")

        return dict(
            idname="builtin_brush.clone_mesh",
            label="Clone Stamp Mesh",
            icon="brush.paint_texture.clone",
            options={'USE_BRUSHES'},
            brush_type='CLONE_MESH',
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def layer_eraser():
        return dict(
            idname="builtin_brush.layer_eraser",
            label="Erase Sculpt Layer",
            icon="brush.sculpt.displacement_eraser",
            options={'USE_BRUSHES'},
            brush_type='LAYER_ERASER',
        )

    @ToolDef.from_fn
    def face_set_edit():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("sculpt.face_set_edit")
            layout.prop(props, "mode", expand=False)
            layout.prop(props, "modify_hidden")

        return dict(
            idname="builtin.face_set_edit",
            label="Edit Face Set",
            icon="ops.sculpt.face_set_edit",
            widget=None,
            cursor='PAINT_CROSS',
            keymap="3D View Tool: Sculpt, Face Set Edit",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def curves_edit():
        def draw_settings(context, layout, _tool, *, extra=False):
            cps = context.tool_settings.curve_paint_settings

            if context.region.type == 'TOOL_HEADER' and not extra:
                # The header button is placed after "Overlay Curve" by
                # `_draw_tool_settings_context_mode.SCULPT`.
                return

            # The D key hands the source curve to the Draw tool, which reads these settings.
            layout.use_property_split = True
            layout.use_property_decorate = False
            layout.label(text="Fast Curves Create Tool")
            layout.row().prop(cps, "depth_mode", expand=True)

        return dict(
            idname="builtin.curves_edit",
            label="Curve Edit",
            icon="glyph:f0c1",
            widget=None,
            cursor='CROSSHAIR',
            keymap="3D View Tool: Sculpt, Curves Edit",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def sculpt_cursor():
        def draw_settings(context, layout, tool):
            props = tool.operator_properties("sculpt.cursor_set")
            sculpt = context.tool_settings.sculpt

            layout.prop(sculpt, "sculpt_cursor_gizmo", expand=True)

            layout.prop(sculpt, "sculpt_cursor_mode")
            layout.prop(props, "orientation")

            layout.prop(sculpt, "pin_sculpt_cursor",
                        icon='PINNED' if sculpt.pin_sculpt_cursor else 'UNPINNED')
            layout.prop(sculpt, "use_shared_sculpt_cursor",
                        icon='GHOST_ENABLED' if sculpt.use_shared_sculpt_cursor else 'GHOST_DISABLED')
            layout.prop(props, "use_depth")

            layout.separator()
            layout.prop(sculpt, "transform_all_objects", text="Affect All Objects")
            layout.prop(sculpt, "transform_origin_correct", text="Correct Origin")

            # Skin Pose chain editing mode: bend the chain or rotate the mesh around a pivot.
            brush = sculpt.brush
            if brush is not None and brush.sculpt_brush_type == 'SKIN_POSE':
                col = layout.column(align=True)
                col.label(text="Edit Mode")
                col.row(align=True).prop(brush, "skin_pose_edit_mode", expand=True)

            layout.popover(panel="VIEW3D_PT_sculpt_cursor_gizmo", text="Gizmo Overlay", icon='OVERLAY')
            # Provided by the optional XNazir 3D Cursor extension.
            if hasattr(bpy.types, "VIEW3D_PT_sculpt_cursor_custom_buttons"):
                layout.popover(panel="VIEW3D_PT_sculpt_cursor_custom_buttons",
                               text="Custom Buttons", icon='TOOL_SETTINGS')

        return dict(
            idname="builtin.sculpt_cursor",
            label="3D Cursor",
            description=(
                "Set and transform an independent sculpt cursor that keeps its position "
                "for sculpting operations"
            ),
            icon="ops.generic.cursor",
            keymap="3D View Tool: Sculpt, 3D Cursor",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def projection_frame():
        def draw_settings(context, layout, _tool):
            sculpt = context.tool_settings.sculpt
            layout.prop(sculpt, "projection_gizmo_set", expand=True)

        return dict(
            idname="builtin.projection_frame",
            label="Projection Frame",
            description=(
                "Move, rotate and scale the inline projection frame of the active Fill layer "
                "with a projection space"
            ),
            icon="ops.mesh.primitive_cube_add_gizmo",
            widget=None,
            keymap=None,
            draw_settings=draw_settings,
        )


class _defs_vertex_paint:

    @staticmethod
    def poll_select_mask(context):
        if context is None:
            return True
        ob = context.active_object
        return (
            ob and ob.type == 'MESH' and
            (ob.data.use_paint_mask or ob.data.use_paint_mask_vertex)
        )

    @ToolDef.from_fn
    def blur():
        return dict(
            idname="builtin_brush.blur",
            label="Blur",
            icon="brush.paint_vertex.blur",
            options={'USE_BRUSHES'},
            brush_type='BLUR',
        )

    @ToolDef.from_fn
    def average():
        return dict(
            idname="builtin_brush.average",
            label="Average",
            icon="brush.paint_vertex.average",
            options={'USE_BRUSHES'},
            brush_type='AVERAGE',
        )

    @ToolDef.from_fn
    def smear():
        return dict(
            idname="builtin_brush.smear",
            label="Smear",
            icon="brush.paint_vertex.smear",
            options={'USE_BRUSHES'},
            brush_type='SMEAR',
        )

    @ToolDef.from_fn
    def gradient():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("paint.vertex_color_gradient")
            row = layout.row()
            row.prop(props, "type", expand=True)

        return dict(
            idname="builtin.vertex_gradient",
            label="Gradient",
            icon="ops.paint.weight_gradient",
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
        )


class _defs_texture_paint:

    @staticmethod
    def poll_select_mask(context):
        if context is None:
            return True
        ob = context.active_object
        return (ob and ob.type == 'MESH' and
                (ob.data.use_paint_mask))

    @ToolDef.from_fn
    def brush():
        return dict(
            idname="builtin.brush",
            label="Paint",
            icon="brush.sculpt.paint",
            options={'USE_BRUSHES'},
        )

    @ToolDef.from_fn
    def erase():
        # No brush_type: image brush types have no Erase entry. The tool is recognized by its
        # idname in wm_toolsystem.cc and activates the shared material Erase brush.
        return dict(
            idname="builtin_brush.erase",
            label="Erase",
            icon="brush.gpencil_draw.erase",
            options={'USE_BRUSHES'},
        )

    @ToolDef.from_fn
    def blur():
        return dict(
            idname="builtin_brush.soften",
            label="Blur",
            icon="brush.paint_texture.soften",
            options={'USE_BRUSHES'},
            brush_type='SOFTEN',
        )

    @ToolDef.from_fn
    def smear():
        return dict(
            idname="builtin_brush.smear",
            label="Smear",
            icon="brush.paint_texture.smear",
            options={'USE_BRUSHES'},
            brush_type='SMEAR',
        )

    @ToolDef.from_fn
    def clone():
        return dict(
            idname="builtin_brush.clone",
            label="Clone",
            icon="brush.paint_texture.clone",
            options={'USE_BRUSHES'},
            brush_type='CLONE',
        )

    @ToolDef.from_fn
    def texture_clone():
        def draw_settings(context, layout, _tool):
            paint = context.tool_settings.image_paint
            layout.prop(paint, "clone_mode", text="Mode")
            layout.prop(paint, "clone_blend", text="Blend", expand=True)
            layout.operator("paint.clone_source_reset", text="Reset Source")

        return dict(
            idname="builtin_brush.texture_clone",
            label="Clone Stamp",
            icon="brush.paint_texture.clone",
            options={'USE_BRUSHES'},
            brush_type='CLONE',
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def fill():
        return dict(
            idname="builtin_brush.fill",
            label="Fill",
            icon="brush.paint_texture.fill",
            options={'USE_BRUSHES'},
            brush_type='FILL',
        )

    @ToolDef.from_fn
    def selection_gradient():
        def draw_settings(context, layout, _tool):
            # An active Gradient layer makes this tool edit its line, the same as the 3D Viewport's
            # Color Gradient tool, so the layer settings replace the selection gradient ones.
            layer = _active_gradient_layer(context)
            if layer is not None:
                _draw_layer_gradient_tool_settings(layout, context, layer, context.region.type == 'TOOL_HEADER')
                return

            imapaint = context.tool_settings.image_paint
            layout.prop(imapaint, "gradient_type", text="Type")
            if imapaint.gradient_type == 'CURVE':
                col = layout.column(align=True)
                col.prop(imapaint, "gradient_curve_mode", text="Mode")
                col.prop(imapaint, "gradient_curve_width")
                col.prop(imapaint, "gradient_curve_smooth", slider=True)
            layout.template_color_ramp(imapaint, "color_ramp", expand=True, compact=True)
            layout.popover("IMAGE_PT_paint_select_gradient_advanced", text="Color Ramp Advanced")
            layout.prop(imapaint, "gradient_opacity", text="Opacity")
            layout.prop(imapaint, "gradient_blend_mode", text="Blend")
            layout.prop(imapaint, "gradient_repeat", text="Repeat")
            sima = context.space_data
            if sima.image and sima.image.source == 'TILED':
                layout.prop(imapaint, "use_gradient_multi_udim", text="All UDIM Tiles")
            # On a material canvas the gradient writes the maps of the enabled channels (the same
            # toggles the brush uses), not just the image the editor shows. A Mask gesture writes
            # the one mask map, so it has no channels to choose.
            paint_mode = context.tool_settings.paint_mode
            if (paint_mode.canvas_source == 'MATERIAL' and
                    paint_mode.layer_target_mode != 'MASK' and
                    imapaint.brush is not None and imapaint.brush.material_paint is not None):
                if context.region.type == 'TOOL_HEADER':
                    layout.popover("IMAGE_PT_paint_select_gradient_channels", text="Channels")
                else:
                    from bl_ui.properties_paint_common import draw_gradient_tool_channels
                    draw_gradient_tool_channels(
                        layout, context, imapaint.brush, imapaint,
                        show_custom=False,
                        color_ramp_owner=imapaint,
                        color_ramp_prop="color_ramp",
                    )

        return dict(
            idname="builtin.select_gradient",
            label="Gradient",
            icon="ops.paint.weight_gradient",
            widget=None,
            keymap="Image Editor Tool: Paint, Gradient",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def mask():
        return dict(
            idname="builtin_brush.mask",
            label="Mask",
            icon="brush.paint_texture.mask",
            options={'USE_BRUSHES'},
            brush_type='MASK',
        )


class _defs_image_paint_select_view3d:
    """Selection-mask tools for Sculpt Mode texture painting in the 3D Viewport.

    The operators anchor a tangent plane under the first click and project the gesture onto the
    mesh (the same surface-anchored model the 3D paint-shape tools use), so a selection drawn on
    the surface constrains painting in both the 3D Viewport and the Image Editor.
    """

    @staticmethod
    def draw_select_mode_expand(context, layout, props, *, show_space=False):
        imapaint = context.tool_settings.image_paint
        row = layout.row(align=True)
        row.use_property_split = False
        row.prop(props, "mode", text="", expand=True, icon_only=True)
        layout.separator()
        # Same Selection Expand row (and its Face wireframe toggle) every paint select tool draws.
        _defs_image_paint_select.draw_select_expand(context, layout)
        if show_space:
            layout.separator()
            row = layout.row(align=True)
            row.use_property_split = False
            row.prop(imapaint, "selection_space", expand=True)
        layout.separator()
        # Where Ctrl+V puts the copied fragment: the whole select family shares one clipboard.
        layout.prop(imapaint, "selection_paste_mode", text="Paste")

    @ToolDef.from_fn
    def box():
        def draw_settings(context, layout, tool):
            props = tool.operator_properties("paint.image_select_view3d_box")
            _defs_image_paint_select_view3d.draw_select_mode_expand(context, layout, props, show_space=True)

        return dict(
            idname="builtin.image_paint_select_box",
            label="Select Box",
            cursor='PAINT_CROSS',
            icon="ops.generic.select_box",
            widget=None,
            keymap="3D View Tool: Sculpt, Image Select Box",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def circle():
        def draw_settings(context, layout, tool):
            props = tool.operator_properties("paint.image_select_view3d_circle")
            _defs_image_paint_select_view3d.draw_select_mode_expand(context, layout, props, show_space=True)

        return dict(
            idname="builtin.image_paint_select_circle",
            label="Select Circle",
            cursor='PAINT_CROSS',
            icon="ops.generic.select_circle",
            widget=None,
            keymap="3D View Tool: Sculpt, Image Select Circle",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def lasso():
        def draw_settings(context, layout, tool):
            props = tool.operator_properties("paint.image_select_view3d_lasso")
            _defs_image_paint_select_view3d.draw_select_mode_expand(context, layout, props)

        return dict(
            idname="builtin.image_paint_select_lasso",
            label="Select Lasso",
            cursor='PAINT_CROSS',
            icon="ops.generic.select_lasso",
            widget=None,
            keymap="3D View Tool: Sculpt, Image Select Lasso",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def polyline():
        def draw_settings(context, layout, tool):
            props = tool.operator_properties("paint.image_select_view3d_polyline")
            _defs_image_paint_select_view3d.draw_select_mode_expand(context, layout, props)

        return dict(
            idname="builtin.image_paint_select_polyline",
            label="Select Polyline",
            cursor='PAINT_CROSS',
            icon="ops.sculpt.polyline_mask",
            widget=None,
            keymap="3D View Tool: Sculpt, Image Select Polyline",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def transform():
        def draw_settings(context, layout, _tool):
            imapaint = context.tool_settings.image_paint
            layout.prop(imapaint, "selection_transform_mode", text="Mode")

        return dict(
            idname="builtin.image_paint_select_transform",
            label="Transform Selection",
            icon="ops.transform.transform",
            cursor='PAINT_CROSS',
            widget=None,
            keymap="3D View Tool: Sculpt, Image Select Transform",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def move():
        return dict(
            idname="builtin.image_paint_select_move",
            label="Move Selection",
            icon="ops.transform.translate",
            cursor='PAINT_CROSS',
            widget=None,
            keymap="3D View Tool: Sculpt, Image Select Move",
        )

    @ToolDef.from_fn
    def warp():
        def draw_settings(context, layout, _tool):
            imapaint = context.tool_settings.image_paint
            layout.prop(imapaint, "warp_interpolation", text="Interpolation")
            layout.prop(imapaint, "warp_grid_size", text="Grid Size")

        return dict(
            idname="builtin.image_paint_select_warp",
            label="Warp Selection",
            cursor='PAINT_CROSS',
            # No dedicated warp icon asset; reuse the transform icon (2D parity).
            icon="ops.transform.transform",
            widget=None,
            keymap="3D View Tool: Sculpt, Image Select Warp",
            draw_settings=draw_settings,
        )


_tools_image_paint_select_view3d = (
    (
        _defs_image_paint_select_view3d.box,
        _defs_image_paint_select_view3d.circle,
        _defs_image_paint_select_view3d.lasso,
        _defs_image_paint_select_view3d.polyline,
    ),
    None,
    (
        _defs_image_paint_select_view3d.transform,
        _defs_image_paint_select_view3d.move,
        _defs_image_paint_select_view3d.warp,
    ),
)


class _defs_image_paint_select:

    @staticmethod
    def draw_select_expand(context, layout):
        imapaint = context.tool_settings.image_paint
        row = layout.row()
        row.use_property_split = False
        modes = row.row(align=True)
        modes.prop(imapaint, "selection_expand", text="", expand=True)
        if imapaint.selection_expand == 'FACE':
            # Same toggle the Fill brush carries (#Brush.fill_show_wire): a Face selection picks
            # whole faces, which are only visible as such with the mesh wireframe drawn.
            row.separator()
            row.prop(imapaint, "selection_show_wire", text="", icon='SHADING_WIRE', toggle=True)

    @staticmethod
    def draw_select_mode_expand(context, layout, props, *, radius=False):
        """Draw the Select tool Mode enum, then the shared Selection Expand row (with the Face
        expansion's wireframe toggle beside it). Shared by every Image Editor paint select tool so
        the tool header and the Active Tool panel lay out identically."""
        row = layout.row(align=True)
        row.use_property_split = False
        row.prop(props, "mode", text="", expand=True, icon_only=True)
        if radius:
            layout.prop(props, "radius")
        layout.separator()
        _defs_image_paint_select.draw_select_expand(context, layout)

    @ToolDef.from_fn
    def move():
        def draw_settings(context, layout, _tool):
            # The content mapping the floating fragment is carried with: the UV affine, or a decal
            # that follows the surface across seams. Read when the selection is lifted; shared with
            # the 3D Viewport's Transform / Move Selection tools.
            imapaint = context.tool_settings.image_paint
            layout.prop(imapaint, "selection_transform_mode", text="Mode")

        return dict(
            idname="builtin.select_move",
            label="Move Selection",
            icon="ops.transform.translate",
            widget=None,
            keymap="Image Editor Tool: Paint, Move Selection",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def transform():
        def draw_settings(context, layout, _tool):
            imapaint = context.tool_settings.image_paint
            layout.prop(imapaint, "selection_transform_mode", text="Mode")

        return dict(
            idname="builtin.select_transform",
            label="Transform Selection",
            icon="ops.transform.transform",
            widget=None,
            keymap="Image Editor Tool: Paint, Transform Select",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def warp():
        def draw_settings(context, layout, _tool):
            imapaint = context.tool_settings.image_paint
            layout.prop(imapaint, "warp_interpolation", text="Interpolation")
            layout.prop(imapaint, "warp_grid_size", text="Grid Size")

        return dict(
            idname="builtin.select_warp",
            label="Warp Selection",
            # No dedicated warp icon asset; reuse the transform icon.
            icon="ops.transform.transform",
            widget=None,
            keymap="Image Editor Tool: Paint, Warp Selection",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def box():
        def draw_settings(context, layout, tool):
            props = tool.operator_properties("paint.image_select_box")
            _defs_image_paint_select.draw_select_mode_expand(context, layout, props)

        return dict(
            idname="builtin.select_box",
            label="Select Box",
            icon="ops.generic.select_box",
            widget=None,
            keymap="Image Editor Tool: Paint, Select Box",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def paint_mask_island():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("paint.paint_mask_island")
            row = layout.row()
            row.use_property_split = False
            row.prop(props, "mode", text="", expand=True, icon_only=True)

        return dict(
            idname="builtin.paint_mask_island",
            label="Paint Mask Island",
            # No dedicated icon asset yet: reuse the closest existing "pick to mask" glyph
            # (`ops.sculpt.mask_by_color`). A dedicated asset needs an SVG in the icons pipeline.
            icon="ops.sculpt.mask_by_color",
            widget=None,
            cursor='EYEDROPPER',
            keymap="Image Editor Tool: Paint, Paint Mask Island",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def lasso():
        def draw_settings(context, layout, tool):
            props = tool.operator_properties("paint.image_select_lasso")
            _defs_image_paint_select.draw_select_mode_expand(context, layout, props)

        return dict(
            idname="builtin.select_lasso",
            label="Select Lasso",
            icon="ops.generic.select_lasso",
            widget=None,
            keymap="Image Editor Tool: Paint, Select Lasso",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def polyline():
        def draw_settings(context, layout, tool):
            props = tool.operator_properties("paint.image_select_polyline")
            _defs_image_paint_select.draw_select_mode_expand(context, layout, props)

        return dict(
            idname="builtin.select_polyline",
            label="Select Polyline",
            icon="ops.sculpt.polyline_mask",
            widget=None,
            keymap="Image Editor Tool: Paint, Select Polyline",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def curve():
        def draw_settings(context, layout, tool):
            props = tool.operator_properties("paint.image_select_curve")
            _defs_image_paint_select.draw_select_mode_expand(context, layout, props)

        return dict(
            idname="builtin.select_curve",
            label="Select Curve",
            icon="ops.curve.draw",
            widget=None,
            keymap="Image Editor Tool: Paint, Select Curve",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def magic_wand():
        def draw_settings(context, layout, tool):
            imapaint = context.tool_settings.image_paint
            is_material = context.tool_settings.paint_mode.canvas_source == 'MATERIAL'
            props = tool.operator_properties("paint.image_select_wand")
            _defs_image_paint_select.draw_select_mode_expand(context, layout, props)
            layout.separator()
            layout.prop(imapaint, "use_select_contiguous", text="Contiguous")
            layout.prop(imapaint, "select_use_uv_bounds", text="UV Borders")
            layout.prop(imapaint, "select_drag_tolerance", text="Drag Tolerance")
            layout.separator()
            if is_material:
                layout.prop(imapaint, "select_source_channel", text="Source")
                layout.prop(imapaint, "select_normal_tolerance", text="Normal Tolerance")
            layout.prop(imapaint, "select_tolerance", text="Tolerance")
            layout.prop(imapaint, "select_sample_size", text="Sample")
            layout.separator()
            layout.prop(imapaint, "select_antialias", text="Anti-alias")
            layout.prop(imapaint, "select_aa_edges", text="AA Edges")
            layout.prop(imapaint, "select_smooth_px", text="Smooth")
            layout.prop(imapaint, "select_feather_px", text="Feather")
            layout.prop(imapaint, "select_grow_px", text="Grow/Shrink")
            layout.prop(imapaint, "select_fill_holes_px", text="Fill Holes")

        return dict(
            idname="builtin.select_magic_wand",
            label="Magic Wand",
            icon="ops.generic.select_paint",
            widget=None,
            keymap="Image Editor Tool: Paint, Magic Wand",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def quick_select():
        def draw_settings(context, layout, _tool):
            imapaint = context.tool_settings.image_paint
            row = layout.row(align=True)
            row.use_property_split = False
            row.prop(imapaint, "quick_select_mode", text="", expand=True, icon_only=True)
            layout.separator()
            _defs_image_paint_select.draw_select_expand(context, layout)
            layout.separator()
            layout.prop(imapaint, "quick_select_radius", text="Radius")
            layout.prop(imapaint, "quick_select_edge_sensitivity", text="Edge Sensitivity")
            layout.prop(imapaint, "quick_select_spread", text="Spread")
            layout.prop(imapaint, "quick_select_auto_enhance", text="Auto-Enhance")
            layout.prop(imapaint, "select_use_uv_bounds", text="UV Borders")
            layout.prop(imapaint, "select_feather_px", text="Feather")

        return dict(
            idname="builtin.select_quick",
            label="Quick Select",
            icon="ops.generic.select_lasso",
            widget=None,
            cursor='PAINT_CROSS',
            keymap="Image Editor Tool: Paint, Quick Select",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def circle():
        def draw_settings(context, layout, tool):
            props = tool.operator_properties("paint.image_select_circle")
            _defs_image_paint_select.draw_select_mode_expand(context, layout, props, radius=True)

        def draw_cursor(_context, tool, xy):
            from gpu_extras.presets import draw_circle_2d
            props = tool.operator_properties("paint.image_select_circle")
            radius = props.radius
            draw_circle_2d(xy, (1.0,) * 4, radius, segments=32)

        return dict(
            idname="builtin.select_circle",
            label="Select Circle",
            icon="ops.generic.select_circle",
            widget=None,
            keymap="Image Editor Tool: Paint, Select Circle",
            draw_settings=draw_settings,
            draw_cursor=draw_cursor,
        )


# The eight shape tools, identical in both spaces; only the keymap group differs.
# (attribute name, tool idname, label, icon, keymap suffix)
_PAINT_SHAPE_TOOLS = (
    ("line", "builtin.paint_shape_line", "Shape Line",
     "ops.gpencil.primitive_line", "Shape Line"),
    ("polyline", "builtin.paint_shape_polyline", "Shape Polyline",
     "ops.gpencil.primitive_polyline", "Shape Polyline"),
    ("rect", "builtin.paint_shape_rect", "Shape Rectangle",
     "ops.gpencil.primitive_box", "Shape Rectangle"),
    ("ellipse", "builtin.paint_shape_ellipse", "Shape Ellipse",
     "ops.gpencil.primitive_circle", "Shape Ellipse"),
    ("curve", "builtin.paint_shape_curve", "Shape Curve Patch",
     "ops.gpencil.primitive_curve", "Shape Curve"),
)


def _paint_shape_tools(keymap_prefix, draw_settings, cursor=None):
    """One ToolDef base for the shape tools: ``keymap_prefix`` is the space's keymap group
    ("Image Editor Tool: Paint" or "3D View Tool: Sculpt"), ``draw_settings`` the space's settings
    panel. Module level, so `ToolDef.from_fn` can run without referencing a class name that is not
    bound yet (the trap behind the old `_image_paint_shape_tool` note)."""
    tools = {}
    for name, idname, label, icon, suffix in _PAINT_SHAPE_TOOLS:
        def entry_from_fn(_idname=idname, _label=label, _icon=icon, _suffix=suffix):
            entry = dict(
                idname=_idname,
                label=_label,
                icon=_icon,
                widget=None,
                keymap="{!s}, {!s}".format(keymap_prefix, _suffix),
                draw_settings=draw_settings,
            )
            if cursor is not None:
                entry["cursor"] = cursor
            return entry

        tools[name] = ToolDef.from_fn(entry_from_fn)
    return tools


def _paint_shape_target_channels(context, kind=0):
    """Channel identifiers a shape bake writes for ``kind`` (0 image maps, 1 vertex attributes),
    or ``None`` when the canvas is not Material-based.

    The resolution rule lives in C (#BKE_paint_shape_target_channels, surfaced as
    ``PaintShapeSettings.target_channels``); this only maps the returned bit mask onto the RNA
    channel identifiers the UI uses. Module level on purpose: a nested helper referenced from
    ``ToolDef.from_fn`` runs while the class body is still executing (see ``_paint_shape_tools``)."""
    tool_settings = context.tool_settings
    if tool_settings.paint_mode.canvas_source != 'MATERIAL':
        return None
    mask = paint_shape_settings(context).target_channels(kind=kind)
    channels = set()
    for index, channel_id in enumerate(_defs_image_paint_shape._SHAPE_CHANNEL_DNA_ORDER):
        if mask & (1 << index):
            channels.add(channel_id)
    return channels


def _paint_shape_strength_prop(layout, context, brush, *, text, header):
    """Draw the brush/unified Strength with the same helper the brush panels use, so the shape
    tools share the standard Shift+F behavior. The value is the shape's overall opacity (stroke
    and fill). Shown in the tool header only."""
    if brush is None:
        paint = UnifiedPaintPanel.paint_settings(context)
        ups = None if paint is None else paint.unified_paint_settings
        if not (ups and ups.use_unified_strength):
            return
    UnifiedPaintPanel.prop_unified(
        layout, context, brush, "strength",
        unified_name="use_unified_strength", text=text, header=header)


class _defs_image_paint_shape:

    # DNA order of #eMaterialPaintChannel (DNA_scene_types.h): the per-channel arrays of the
    # shape settings follow the DNA enum, while the writable-channel helpers work with RNA
    # identifiers.
    _SHAPE_CHANNEL_DNA_ORDER = (
        'BASE_COLOR',
        'METALLIC',
        'ROUGHNESS',
        'SPECULAR',
        'NORMAL',
        'CUSTOM',
        'HEIGHT',
        'ALPHA',
        'AO',
        'EMISSION',
        'EMISSION_STRENGTH',
        'TRANSMISSION',
        'SUBSURFACE',
        'COAT',
        'COAT_ROUGHNESS',
        'SHEEN',
        'SPECULAR_TINT',
        'ANISOTROPIC',
    )

    @staticmethod
    def draw_shape_settings(context, layout, _tool):
        imapaint = context.tool_settings.image_paint
        shape = paint_shape_settings(context)
        is_line, is_rect, is_sized = paint_shape_tool_flags(context)

        # Material (PBR) canvas mode bakes into the active object's material channel maps
        # instead of the image open in this editor; say so and show the targeted channel count.
        target_channels = _paint_shape_target_channels(context, 0)
        if target_channels is not None:
            layout.label(text="PBR: {:d} Channels".format(len(target_channels)))

        region_is_header = context.region.type == 'TOOL_HEADER'
        brush = imapaint.brush
        canvas_source = context.tool_settings.paint_mode.canvas_source

        if region_is_header:
            # A flat horizontal row with separators: a column wraps the items of a tool header.
            # Order: Draw Mode -> colors -> Blend -> Width -> Strength -> Fill/Stroke ->
            # Corner Radius -> Angle -> options popover.
            row = layout.row(align=True)
            row.prop(shape, "draw_mode", text="", expand=True)
            layout.separator()
            draw_shape_color_row(
                layout, shape, context=context, brush=brush, header=True, show_swap=not is_line)
            layout.separator()
            if brush is not None:
                blend_row = layout.row(align=True)
                blend_row.active = canvas_source not in {'MATERIAL', 'MATERIAL_PAINT'}
                blend_row.prop(brush, "blend", text="")
                layout.separator()
            layout.prop(shape, "stroke_width", text="Width", slider=True)
            layout.separator()
            _paint_shape_strength_prop(layout, context, brush, text="Strength", header=True)
            if not is_line:
                layout.separator()
                row = layout.row(align=True)
                row.prop(shape, "use_fill", text="Fill", toggle=True, icon='SNAP_FACE')
                row.prop(shape, "use_stroke", text="Stroke", toggle=True, icon='SELECT_SET')
                layout.separator()
                layout.prop(shape, "stroke_align", text="")
                # Corner shape of the stroke outline (Round / Bevel / Miter = sharp).
                layout.prop(shape, "join_type", text="")
            if is_rect:
                layout.separator()
                layout.prop(shape, "corner_radius", index=0, text="Corner Radius")
            if is_sized:
                # Default size of a click without a drag (and the Vector session's new shape).
                layout.separator()
                layout.prop(shape, "size", index=0, text="Size X")
                layout.prop(shape, "size", index=1, text="Size Y")
            if paint_shape_tool_has_angle(context):
                layout.separator()
                layout.prop(shape, "rotation", text="Angle")
            layout.separator()
            draw_paint_shape_handles_controls(context, layout)
            layout.separator()
            layout.popover(panel="IMAGE_PT_tools_shape_options", text="Options")
            draw_paint_shape_texture_preview_popover(
                context, layout, panel="PAINT_PT_shape_texture_preview")
            # Confirm / cancel while the Image Editor owns a live Vector session.
            if bpy.ops.paint.image_shape_vector_apply.poll():
                layout.separator()
                row = layout.row(align=True)
                row.operator("paint.image_shape_vector_apply", text="Apply", icon='CHECKMARK')
                row.operator("paint.image_shape_vector_cancel", text="Cancel", icon='X')
            return

        # Match the Sculpt Mode Active Tool layout: a single full-width Draw Mode row, then the
        # remaining fields drawn directly into the property-split layout (no nested column).
        row = layout.row(align=True)
        row.use_property_split = False
        row.prop(shape, "draw_mode", text="", expand=True)
        draw_shape_color_row(layout, shape, context=context, brush=brush, show_swap=not is_line)
        layout.prop(shape, "stroke_width", text="Width", slider=True)
        if not is_line:
            row = layout.row(align=True)
            row.prop(shape, "use_fill", text="Fill", toggle=True, icon='SNAP_FACE')
            row.prop(shape, "use_stroke", text="Stroke", toggle=True, icon='SELECT_SET')
        if paint_shape_tool_has_angle(context):
            layout.prop(shape, "rotation", text="Angle")
        draw_paint_shape_options_subpanel(context, layout, shape)


# The Image Editor tools come from the shared base.
for _shape_tool_name, _shape_tool in _paint_shape_tools(
        "Image Editor Tool: Paint", _defs_image_paint_shape.draw_shape_settings).items():
    setattr(_defs_image_paint_shape, _shape_tool_name, _shape_tool)
del _shape_tool_name, _shape_tool


class _defs_sculpt_paint_shape:
    # Sculpt Mode (PBR Paint) frontend of the shape tools. The settings are shared with the Image
    # Editor tools (`tool_settings.image_paint.shape`) unless a live session owns a private copy.

    @staticmethod
    def draw_shape_settings(context, layout, tool):
        shape = paint_shape_settings(context)
        settings = context.tool_settings.sculpt
        # Projection (View / Surface) is a per-tool operator property of Pixel mode, applied to the
        # draw operator on invocation; Vector is always surface-anchored.
        props = tool.operator_properties("sculpt.paint_shape_draw")
        region_is_header = context.region.type == 'TOOL_HEADER'
        brush = None if settings is None else settings.brush
        is_line, is_rect, is_sized = paint_shape_tool_flags(context)
        canvas_source = context.tool_settings.paint_mode.canvas_source

        if region_is_header:
            # A flat horizontal row with separators: a column wraps the items of a tool header.
            # Order: Draw Mode -> Projection -> colors -> Blend -> Width -> Strength -> Fill/Stroke
            # -> Corner Radius -> Size -> Angle -> options popover.
            row = layout.row(align=True)
            row.prop(shape, "draw_mode", text="", expand=True)
            layout.separator()
            if shape.draw_mode == 'PIXEL':
                layout.prop(props, "space", text="Projection")
                layout.separator()
            draw_shape_color_row(
                layout, shape, context=context, brush=brush, header=True, show_swap=not is_line)
            layout.separator()
            if brush is not None:
                blend_row = layout.row(align=True)
                blend_row.active = canvas_source not in {'MATERIAL', 'MATERIAL_PAINT'}
                blend_row.prop(brush, "blend", text="")
                layout.separator()
            layout.prop(shape, "stroke_width", text="Width", slider=True)
            layout.separator()
            # Strength lives in the tool header only (Active Tool / Properties use the panel below).
            _paint_shape_strength_prop(layout, context, brush, text="Strength", header=True)
            if not is_line:
                layout.separator()
                row = layout.row(align=True)
                row.prop(shape, "use_fill", text="Fill", toggle=True, icon='SNAP_FACE')
                row.prop(shape, "use_stroke", text="Stroke", toggle=True, icon='SELECT_SET')
                layout.separator()
                layout.prop(shape, "stroke_align", text="")
                # Corner shape of the stroke outline (Round / Bevel / Miter = sharp).
                layout.prop(shape, "join_type", text="")
            if is_rect:
                # The radius rounds the stroke outline too, so it is not tied to Fill.
                layout.separator()
                layout.prop(shape, "corner_radius", index=0, text="Corner Radius")
            if is_sized:
                layout.separator()
                layout.prop(shape, "size", index=0, text="Size X")
                layout.prop(shape, "size", index=1, text="Size Y")
            if paint_shape_tool_has_angle(context):
                layout.separator()
                layout.prop(shape, "rotation", text="Angle")
            layout.separator()
            draw_paint_shape_handles_controls(context, layout)
            layout.separator()
            layout.popover(panel="VIEW3D_PT_tools_shape_options", text="Options")
            draw_paint_shape_texture_preview_popover(
                context, layout, panel="PAINT_PT_shape_texture_preview")
            # Confirm / cancel of a live Vector session (Enter / Esc, mirrored here so the header
            # shows the action next to the other shape controls).
            if bpy.ops.sculpt.paint_shape_vector_apply.poll():
                layout.separator()
                row = layout.row(align=True)
                row.operator("sculpt.paint_shape_vector_apply", text="Apply", icon='CHECKMARK')
                row.operator("sculpt.paint_shape_vector_cancel", text="Cancel", icon='X')
        else:
            row = layout.row(align=True)
            row.use_property_split = False
            row.prop(shape, "draw_mode", text="", expand=True)
            if shape.draw_mode == 'PIXEL':
                layout.prop(props, "space", text="Projection")
            draw_shape_color_row(
                layout, shape, context=context, brush=brush, show_swap=not is_line)
            layout.prop(shape, "stroke_width", text="Width", slider=True)
            if not is_line:
                row = layout.row(align=True)
                row.prop(shape, "use_fill", text="Fill", toggle=True, icon='SNAP_FACE')
                row.prop(shape, "use_stroke", text="Stroke", toggle=True, icon='SELECT_SET')
            if paint_shape_tool_has_angle(context):
                layout.prop(shape, "rotation", text="Angle")

        # The PBR channel toggles, exactly as the Color Gradient tool shows them for the same
        # canvases (the shape tools write the same Sculpt paint channels). A Stack Layers active
        # material narrows them to its Active Channels, like every PBR Paint channel list.
        if (not region_is_header and
                settings is not None and
                canvas_source in {'MATERIAL', 'MATERIAL_PAINT'}):
            from bl_ui.properties_paint_common import (
                material_paint_layered_active_channels,
                draw_material_paint_channel_toggles,
            )
            draw_material_paint_channel_toggles(
                layout, settings.brush, settings, context.tool_settings.paint_mode,
                show_custom=(canvas_source == 'MATERIAL_PAINT'),
                active_channels=material_paint_layered_active_channels(context),
            )

        # Last, so the collapsible Shape Options sits below the channel toggles instead of
        # looking like it owns them.
        if not region_is_header:
            draw_paint_shape_options_subpanel(context, layout, shape)


# The Sculpt Mode tools come from the same base; the cursor is the only other difference.
for _shape_tool_name, _shape_tool in _paint_shape_tools(
        "3D View Tool: Sculpt",
        _defs_sculpt_paint_shape.draw_shape_settings,
        cursor='PAINT_CROSS').items():
    setattr(_defs_sculpt_paint_shape, _shape_tool_name, _shape_tool)
del _shape_tool_name, _shape_tool


class _defs_weight_paint:

    @staticmethod
    def poll_select_tools(context):
        if context is None:
            return VIEW3D_PT_tools_active._tools_select
        ob = context.active_object
        if (
                ob and ob.type == 'MESH' and
                (ob.data.use_paint_mask or ob.data.use_paint_mask_vertex)
        ):
            return VIEW3D_PT_tools_active._tools_select
        elif context.pose_object:
            return VIEW3D_PT_tools_active._tools_select
        return ()

    @ToolDef.from_fn
    def blur():
        return dict(
            idname="builtin_brush.blur",
            label="Blur",
            icon="brush.paint_weight.blur",
            options={'USE_BRUSHES'},
            brush_type='BLUR',
        )

    @ToolDef.from_fn
    def average():
        return dict(
            idname="builtin_brush.average",
            label="Average",
            icon="brush.paint_weight.average",
            options={'USE_BRUSHES'},
            brush_type='AVERAGE',
        )

    @ToolDef.from_fn
    def smear():
        return dict(
            idname="builtin_brush.smear",
            label="Smear",
            icon="brush.paint_weight.smear",
            options={'USE_BRUSHES'},
            brush_type='SMEAR',
        )

    @ToolDef.from_fn
    def sample_weight():
        def draw_settings(context, layout, _tool):
            ups = context.tool_settings.weight_paint.unified_paint_settings
            if ups.use_unified_weight:
                weight = ups.weight
            elif context.tool_settings.weight_paint.brush:
                weight = context.tool_settings.weight_paint.brush.weight
            else:
                return
            layout.label(text=iface_("Weight: {:.3f}").format(weight), translate=False)
        return dict(
            idname="builtin.sample_weight",
            label="Sample Weight",
            icon="ops.paint.weight_sample",
            cursor='EYEDROPPER',
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def sample_weight_group():
        return dict(
            idname="builtin.sample_vertex_group",
            label="Sample Vertex Group",
            icon="ops.paint.weight_sample_group",
            cursor='EYEDROPPER',
            widget=None,
            keymap=(),
        )

    @ToolDef.from_fn
    def gradient():
        def draw_settings(context, layout, tool):
            # TODO: Ideally, this should not depend on there being a current brush
            # See #131061
            brush = context.tool_settings.weight_paint.brush
            if brush is not None:
                from bl_ui.properties_paint_common import UnifiedPaintPanel
                UnifiedPaintPanel.prop_unified(
                    layout,
                    context,
                    brush,
                    "weight",
                    unified_paint_settings_override=context.tool_settings.weight_paint.unified_paint_settings,
                    unified_name="use_unified_weight",
                    slider=True,
                    header=True,
                )
                UnifiedPaintPanel.prop_unified(
                    layout,
                    context,
                    brush,
                    "strength",
                    unified_paint_settings_override=context.tool_settings.weight_paint.unified_paint_settings,
                    unified_name="use_unified_strength",
                    header=True,
                )

            props = tool.operator_properties("paint.weight_gradient")
            row = layout.row()
            row.prop(props, "type", expand=True)
            row = layout.row()
            row.popover("VIEW3D_PT_tools_weight_gradient")

        return dict(
            idname="builtin.gradient",
            label="Gradient",
            icon="ops.paint.weight_gradient",
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
        )


class _defs_grease_pencil_paint:

    @ToolDef.from_fn
    def fill():
        return dict(
            idname="builtin_brush.Fill",
            label="Fill",
            icon="brush.gpencil_draw.fill",
            brush_type='FILL',
            options={'USE_BRUSHES'},
        )

    @ToolDef.from_fn
    def erase():
        return dict(
            idname="builtin_brush.Erase",
            label="Erase",
            icon="brush.gpencil_draw.erase",
            brush_type='ERASE',
            options={'USE_BRUSHES'},
        )

    @ToolDef.from_fn
    def trim():
        def draw_settings(context, layout, _tool):
            brush = context.tool_settings.gpencil_paint.brush
            gp_settings = brush.gpencil_settings
            row = layout.row()
            row.use_property_split = False
            row.prop(gp_settings, "use_active_layer_only")
            row.prop(gp_settings, "use_keep_caps_eraser")

        return dict(
            idname="builtin.trim",
            label="Trim",
            icon="ops.gpencil.stroke_trim",
            cursor='KNIFE',
            keymap=(),
            draw_settings=draw_settings,
        )

    @staticmethod
    def grease_pencil_primitive_toolbar(context, layout, _tool, props):
        paint = context.tool_settings.gpencil_paint
        brush = paint.brush

        if brush is None:
            return False

        gp_settings = brush.gpencil_settings

        row = layout.row(align=True)

        BrushAssetShelf.draw_popup_selector(row, context, brush)

        from bl_ui.properties_paint_common import (
            brush_basic_grease_pencil_paint_settings,
            brush_basic__draw_color_selector,
        )

        brush_basic__draw_color_selector(context, layout, brush, gp_settings)
        brush_basic_grease_pencil_paint_settings(layout, context, brush, props, compact=True)
        return True

    @ToolDef.from_fn
    def line():
        def draw_settings(context, layout, tool):
            props = tool.operator_properties("grease_pencil.primitive_line")
            _defs_grease_pencil_paint.grease_pencil_primitive_toolbar(context, layout, tool, props)

        return dict(
            idname="builtin.line",
            label="Line",
            icon="ops.gpencil.primitive_line",
            cursor='CROSSHAIR',
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
            # Only allow draw brushes, no eraser, fill or tint.
            brush_type='DRAW',
            options={'USE_BRUSHES'},
        )

    @ToolDef.from_fn
    def polyline():
        def draw_settings(context, layout, tool):
            props = tool.operator_properties("grease_pencil.primitive_polyline")
            _defs_grease_pencil_paint.grease_pencil_primitive_toolbar(context, layout, tool, props)

        return dict(
            idname="builtin.polyline",
            label="Polyline",
            icon="ops.gpencil.primitive_polyline",
            cursor='CROSSHAIR',
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
            # Only allow draw brushes, no eraser, fill or tint.
            brush_type='DRAW',
            options={'USE_BRUSHES'},
        )

    @ToolDef.from_fn
    def arc():
        def draw_settings(context, layout, tool):
            props = tool.operator_properties("grease_pencil.primitive_arc")
            _defs_grease_pencil_paint.grease_pencil_primitive_toolbar(context, layout, tool, props)

        return dict(
            idname="builtin.arc",
            label="Arc",
            icon="ops.gpencil.primitive_arc",
            cursor='CROSSHAIR',
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
            # Only allow draw brushes, no eraser, fill or tint.
            brush_type='DRAW',
            options={'USE_BRUSHES'},
        )

    @ToolDef.from_fn
    def curve():
        def draw_settings(context, layout, tool):
            props = tool.operator_properties("grease_pencil.primitive_curve")
            _defs_grease_pencil_paint.grease_pencil_primitive_toolbar(context, layout, tool, props)

        return dict(
            idname="builtin.curve",
            label="Curve",
            icon="ops.gpencil.primitive_curve",
            cursor='CROSSHAIR',
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
            # Only allow draw brushes, no eraser, fill or tint.
            brush_type='DRAW',
            options={'USE_BRUSHES'},
        )

    @ToolDef.from_fn
    def box():
        def draw_settings(context, layout, tool):
            props = tool.operator_properties("grease_pencil.primitive_box")
            _defs_grease_pencil_paint.grease_pencil_primitive_toolbar(context, layout, tool, props)

        return dict(
            idname="builtin.box",
            label="Box",
            icon="ops.gpencil.primitive_box",
            cursor='CROSSHAIR',
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
            # Only allow draw brushes, no eraser, fill or tint.
            brush_type='DRAW',
            options={'USE_BRUSHES'},
        )

    @ToolDef.from_fn
    def circle():
        def draw_settings(context, layout, tool):
            props = tool.operator_properties("grease_pencil.primitive_circle")
            _defs_grease_pencil_paint.grease_pencil_primitive_toolbar(context, layout, tool, props)

        return dict(
            idname="builtin.circle",
            label="Circle",
            icon="ops.gpencil.primitive_circle",
            cursor='CROSSHAIR',
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
            # Only allow draw brushes, no eraser, fill or tint.
            brush_type='DRAW',
            options={'USE_BRUSHES'},
        )

    @ToolDef.from_fn
    def interpolate():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("grease_pencil.interpolate")
            layout.prop(props, "layers")
            layout.prop(props, "flip")
            layout.prop(props, "smooth_factor")
            layout.prop(props, "smooth_steps")
            layout.prop(props, "exclude_breakdowns")

        return dict(
            idname="builtin.interpolate",
            label="Interpolate",
            icon="ops.pose.breakdowner",
            cursor='DEFAULT',
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def eyedropper():
        def draw_settings(context, layout, tool):
            props = tool.operator_properties("ui.eyedropper_grease_pencil_color")
            row = layout.row()
            row.use_property_split = False
            row.prop(props, "mode", expand=True)

            if props.mode == 'MATERIAL':
                col = layout.column()
                col.prop(props, "material_mode")
            elif props.mode == 'PALETTE':
                tool_settings = context.tool_settings
                settings = tool_settings.gpencil_paint

                col = layout.column()

                row = col.row(align=True)
                row.template_ID(settings, "palette", new="palette.new")
                if settings.palette:
                    col.template_palette(settings, "palette")

        return dict(
            idname="builtin.eyedropper",
            label="Eyedropper",
            icon="ops.paint.eyedropper_add",
            cursor='EYEDROPPER',
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
        )


class _defs_grease_pencil_edit:
    @ToolDef.from_fn
    def shear():
        def draw_settings(context, layout, _tool):
            _template_widget.VIEW3D_GGT_xform_gizmo.draw_settings_with_index(context, layout, 2)
        return dict(
            idname="builtin.shear",
            label="Shear",
            icon="ops.gpencil.edit_shear",
            widget="VIEW3D_GGT_xform_shear",
            keymap="3D View Tool: Shear",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def interpolate():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("grease_pencil.interpolate")
            layout.prop(props, "layers")
            layout.prop(props, "exclude_breakdowns")
            layout.prop(props, "flip")
            layout.prop(props, "smooth_factor")
            layout.prop(props, "smooth_steps")

        return dict(
            idname="builtin.interpolate",
            label="Interpolate",
            icon="ops.pose.breakdowner",
            cursor='DEFAULT',
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def texture_gradient():
        return dict(
            idname="builtin.texture_gradient",
            label="Gradient",
            icon="ops.paint.weight_gradient",
            widget=None,
            keymap=(),
        )

    @ToolDef.from_fn
    def pen():
        def draw_settings(context, layout, tool):
            props = tool.operator_properties("grease_pencil.pen")
            layout.prop(props, "size")

            layout.separator()
            tool_settings = context.tool_settings

            sub = layout.row(align=True)
            sub.prop_with_popover(
                tool_settings,
                "gpencil_stroke_placement_view3d",
                text="",
                panel="VIEW3D_PT_grease_pencil_origin",
            )

            sub = layout.row(align=True)
            sub.active = tool_settings.gpencil_stroke_placement_view3d != 'SURFACE'
            sub.prop_with_popover(
                tool_settings.gpencil_sculpt,
                "lock_axis",
                text="",
                panel="VIEW3D_PT_grease_pencil_lock",
            )
        return dict(
            idname="builtin.pen",
            label="Pen",
            cursor='CROSSHAIR',
            icon="ops.curve.pen",
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
        )


class _defs_image_generic:

    @staticmethod
    def poll_uvedit(context):
        if context is None:
            return True
        ob = context.edit_object
        if ob is not None:
            data = ob.data
            if data is not None:
                return bool(getattr(data, "uv_layers", False))
        return False

    @ToolDef.from_fn
    def cursor():
        return dict(
            idname="builtin.cursor",
            label="Cursor",
            description=(
                "Set the cursor location, drag to transform"
            ),
            icon="ops.generic.cursor",
            keymap=(),
        )

    # Currently a place holder so we can switch away from the annotation tool.
    # Falls back to default image editor action.
    @ToolDef.from_fn
    def sample():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("image.sample")
            layout.prop(props, "size")
        return dict(
            idname="builtin.sample",
            label="Sample",
            description=(
                "Sample pixel values under the cursor"
            ),
            icon="ops.paint.weight_sample",  # XXX, needs own icon.
            keymap="Image Editor Tool: Sample",
            draw_settings=draw_settings,
        )


class _defs_image_mask_transform:

    @ToolDef.from_fn
    def translate():
        return dict(
            idname="builtin.move",
            label="Move",
            icon="ops.transform.translate",
            widget="IMAGE_GGT_gizmo2d_translate",
            operator="transform.translate",
            keymap="Image Editor Tool: Mask, Move"
        )

    @ToolDef.from_fn
    def rotate():
        return dict(
            idname="builtin.rotate",
            label="Rotate",
            icon="ops.transform.rotate",
            widget="IMAGE_GGT_gizmo2d_rotate",
            operator="transform.rotate",
            keymap="Image Editor Tool: Mask, Rotate",
        )

    @ToolDef.from_fn
    def scale():
        return dict(
            idname="builtin.scale",
            label="Scale",
            icon="ops.transform.resize",
            widget="IMAGE_GGT_gizmo2d_resize",
            operator="transform.resize",
            keymap="Image Editor Tool: Mask, Scale",
        )

    @ToolDef.from_fn
    def transform():
        return dict(
            idname="builtin.transform",
            label="Transform",
            description=(
                "Supports any combination of grab, rotate, and scale at once"
            ),
            icon="ops.transform.transform",
            widget="IMAGE_GGT_gizmo2d",
            # No keymap default action, only for gizmo!
        )


class _defs_image_mask_select:

    @ToolDef.from_fn
    def select():
        return dict(
            idname="builtin.select",
            label="Tweak",
            icon="ops.generic.select",
            widget=None,
            keymap=(),
        )

    @ToolDef.from_fn
    def box():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("mask.select_box")
            row = layout.row()
            row.use_property_split = False
            row.prop(props, "mode", text="", expand=True, icon_only=True)

        return dict(
            idname="builtin.select_box",
            label="Select Box",
            icon="ops.generic.select_box",
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def lasso():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("mask.select_lasso")
            row = layout.row()
            row.use_property_split = False
            row.prop(props, "mode", text="", expand=True, icon_only=True)

        return dict(
            idname="builtin.select_lasso",
            label="Select Lasso",
            icon="ops.generic.select_lasso",
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def circle():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("mask.select_circle")
            row = layout.row()
            row.use_property_split = False
            row.prop(props, "mode", text="", expand=True, icon_only=True)
            layout.prop(props, "radius")

        def draw_cursor(_context, tool, xy):
            from gpu_extras.presets import draw_circle_2d
            props = tool.operator_properties("mask.select_circle")
            radius = props.radius
            draw_circle_2d(xy, (1.0,) * 4, radius, segments=32)

        return dict(
            idname="builtin.select_circle",
            label="Select Circle",
            icon="ops.generic.select_circle",
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
            draw_cursor=draw_cursor,
        )


class _defs_image_mask_primitive:

    @ToolDef.from_fn
    def box():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("mask.primitive_square_add")
            layout.prop(props, "size")
            layout.prop(props, "location")

        return dict(
            idname="builtin.box",
            label="Box",
            icon="ops.gpencil.primitive_box",
            cursor='CROSSHAIR',
            draw_settings=draw_settings,
            widget=None,
            keymap="Image Editor Tool: Mask, Box",
        )

    @ToolDef.from_fn
    def circle():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("mask.primitive_circle_add")
            layout.prop(props, "size")
            layout.prop(props, "location")

        return dict(
            idname="builtin.circle",
            label="Circle",
            icon="ops.gpencil.primitive_circle",
            cursor='CROSSHAIR',
            draw_settings=draw_settings,
            widget=None,
            keymap="Image Editor Tool: Mask, Circle",
        )


class _defs_image_uv_transform:

    @ToolDef.from_fn
    def translate():
        return dict(
            idname="builtin.move",
            label="Move",
            icon="ops.transform.translate",
            widget="IMAGE_GGT_gizmo2d_translate",
            operator="transform.translate",
            keymap="Image Editor Tool: Uv, Move",
        )

    @ToolDef.from_fn
    def rotate():
        return dict(
            idname="builtin.rotate",
            label="Rotate",
            icon="ops.transform.rotate",
            widget="IMAGE_GGT_gizmo2d_rotate",
            operator="transform.rotate",
            keymap="Image Editor Tool: Uv, Rotate",
        )

    @ToolDef.from_fn
    def scale():
        return dict(
            idname="builtin.scale",
            label="Scale",
            icon="ops.transform.resize",
            widget="IMAGE_GGT_gizmo2d_resize",
            operator="transform.resize",
            keymap="Image Editor Tool: Uv, Scale",
        )

    @ToolDef.from_fn
    def transform():
        return dict(
            idname="builtin.transform",
            label="Transform",
            description=(
                "Supports any combination of grab, rotate, and scale at once"
            ),
            icon="ops.transform.transform",
            widget="IMAGE_GGT_gizmo2d",
            # No keymap default action, only for gizmo!
        )


class _defs_image_uv_select:

    @ToolDef.from_fn
    def select():
        return dict(
            idname="builtin.select",
            label="Tweak",
            icon="ops.generic.select",
            widget=None,
            keymap=(),
        )

    @ToolDef.from_fn
    def box():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("uv.select_box")
            row = layout.row()
            row.use_property_split = False
            row.prop(props, "mode", text="", expand=True, icon_only=True)
        return dict(
            idname="builtin.select_box",
            label="Select Box",
            icon="ops.generic.select_box",
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def lasso():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("uv.select_lasso")
            row = layout.row()
            row.use_property_split = False
            row.prop(props, "mode", text="", expand=True, icon_only=True)
        return dict(
            idname="builtin.select_lasso",
            label="Select Lasso",
            icon="ops.generic.select_lasso",
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def circle():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("uv.select_circle")
            row = layout.row()
            row.use_property_split = False
            row.prop(props, "mode", text="", expand=True, icon_only=True)
            layout.prop(props, "radius")

        def draw_cursor(_context, tool, xy):
            from gpu_extras.presets import draw_circle_2d
            props = tool.operator_properties("uv.select_circle")
            radius = props.radius
            draw_circle_2d(xy, (1.0,) * 4, radius, segments=32)

        return dict(
            idname="builtin.select_circle",
            label="Select Circle",
            icon="ops.generic.select_circle",
            widget=None,
            keymap=(),
            draw_settings=draw_settings,
            draw_cursor=draw_cursor,
        )


class _defs_image_uv_edit:

    @ToolDef.from_fn
    def rip_region():
        return dict(
            idname="builtin.rip_region",
            label="Rip Region",
            icon="ops.mesh.rip",
            # TODO: generic operator (UV version of `VIEW3D_GGT_tool_generic_handle_free`).
            widget=None,
            keymap=(),
            options={'KEYMAP_FALLBACK'},
        )


class _defs_image_uv_sculpt:

    @ToolDef.from_fn
    def grab():
        def draw_settings(context, layout, tool):
            uv_sculpt = context.scene.tool_settings.uv_sculpt
            layout.prop(uv_sculpt, "size")
            layout.prop(uv_sculpt, "strength")
            layout.popover("IMAGE_PT_uv_sculpt_curve")
            layout.popover("IMAGE_PT_uv_sculpt_options")

        def draw_cursor(context, tool, xy):
            from gpu_extras.presets import draw_circle_2d
            uv_sculpt = context.scene.tool_settings.uv_sculpt
            radius = uv_sculpt.size / 2
            draw_circle_2d(xy, (1.0,) * 4, radius)

        return dict(
            idname="sculpt.uv_sculpt_grab",
            label="Grab",
            icon="brush.uv_sculpt.grab",
            keymap=(),
            draw_cursor=draw_cursor,
            draw_settings=draw_settings,
            options={'KEYMAP_FALLBACK'},
        )

    @ToolDef.from_fn
    def relax():
        def draw_settings(context, layout, tool):
            uv_sculpt = context.scene.tool_settings.uv_sculpt
            layout.prop(uv_sculpt, "size")
            layout.prop(uv_sculpt, "strength")
            layout.popover("IMAGE_PT_uv_sculpt_curve")
            layout.popover("IMAGE_PT_uv_sculpt_options")

            props = tool.operator_properties("sculpt.uv_sculpt_relax")
            layout.prop(props, "relax_method", text="Method")

        def draw_cursor(context, tool, xy):
            from gpu_extras.presets import draw_circle_2d
            uv_sculpt = context.scene.tool_settings.uv_sculpt
            radius = uv_sculpt.size / 2
            draw_circle_2d(xy, (1.0,) * 4, radius)

        return dict(
            idname="sculpt.uv_sculpt_relax",
            label="Relax",
            icon="brush.uv_sculpt.relax",
            keymap=(),
            draw_cursor=draw_cursor,
            draw_settings=draw_settings,
            options={'KEYMAP_FALLBACK'},
        )

    @ToolDef.from_fn
    def pinch():
        def draw_settings(context, layout, tool):
            uv_sculpt = context.scene.tool_settings.uv_sculpt
            layout.prop(uv_sculpt, "size")
            layout.prop(uv_sculpt, "strength")
            layout.popover("IMAGE_PT_uv_sculpt_curve")
            layout.popover("IMAGE_PT_uv_sculpt_options")

        def draw_cursor(context, tool, xy):
            from gpu_extras.presets import draw_circle_2d
            uv_sculpt = context.scene.tool_settings.uv_sculpt
            radius = uv_sculpt.size / 2
            draw_circle_2d(xy, (1.0,) * 4, radius)

        return dict(
            idname="sculpt.uv_sculpt_pinch",
            label="Pinch",
            icon="brush.uv_sculpt.pinch",
            keymap=(),
            draw_cursor=draw_cursor,
            draw_settings=draw_settings,
            options={'KEYMAP_FALLBACK'},
        )


class _defs_grease_pencil_sculpt:
    @staticmethod
    def poll_select_mask(context):
        if context is None:
            return True
        ob = context.active_object
        tool_settings = context.scene.tool_settings
        return (
            ob is not None and
            ob.type == 'GREASEPENCIL' and (
                tool_settings.use_gpencil_select_mask_point or
                tool_settings.use_gpencil_select_mask_stroke or
                tool_settings.use_gpencil_select_mask_segment
            )
        )

    @ToolDef.from_fn
    def clone():
        return dict(
            idname="builtin_brush.clone",
            label="Clone",
            icon="ops.gpencil.sculpt_clone",
            options={'USE_BRUSHES'},
            brush_type='CLONE',
        )


class _defs_grease_pencil_weight:
    @ToolDef.from_fn
    def blur():
        return dict(
            idname="builtin_brush.blur",
            label="Blur",
            icon="ops.gpencil.sculpt_blur",
            options={'USE_BRUSHES'},
            brush_type='BLUR',
        )

    @ToolDef.from_fn
    def average():
        return dict(
            idname="builtin_brush.average",
            label="Average",
            icon="ops.gpencil.sculpt_average",
            options={'USE_BRUSHES'},
            brush_type='AVERAGE',
        )

    @ToolDef.from_fn
    def smear():
        return dict(
            idname="builtin_brush.smear",
            label="Smear",
            icon="ops.gpencil.sculpt_smear",
            options={'USE_BRUSHES'},
            brush_type='SMEAR',
        )


class _defs_grease_pencil_vertex:

    @staticmethod
    def poll_select_mask(context):
        if context is None:
            return False
        ob = context.active_object
        tool_settings = context.scene.tool_settings
        return (
            ob is not None and
            ob.type == 'GREASEPENCIL' and (
                tool_settings.use_gpencil_vertex_select_mask_point or
                tool_settings.use_gpencil_vertex_select_mask_stroke or
                tool_settings.use_gpencil_vertex_select_mask_segment
            )
        )

    @ToolDef.from_fn
    def blur():
        return dict(
            idname="builtin_brush.blur",
            label="Blur",
            icon="brush.paint_vertex.blur",
            options={'USE_BRUSHES'},
            brush_type='BLUR',
        )

    @ToolDef.from_fn
    def average():
        return dict(
            idname="builtin_brush.average",
            label="Average",
            icon="brush.paint_vertex.average",
            options={'USE_BRUSHES'},
            brush_type='AVERAGE',
        )

    @ToolDef.from_fn
    def smear():
        return dict(
            idname="builtin_brush.smear",
            label="Smear",
            icon="brush.paint_vertex.smear",
            options={'USE_BRUSHES'},
            brush_type='SMEAR',
        )

    @ToolDef.from_fn
    def replace():
        return dict(
            idname="builtin_brush.replace",
            label="Replace",
            icon="brush.paint_vertex.replace",
            options={'USE_BRUSHES'},
            brush_type='REPLACE',
        )


class _defs_curves_sculpt:
    @ToolDef.from_fn
    def select():
        return dict(
            idname="builtin_brush.selection_paint",
            label="Selection Paint",
            icon="ops.generic.select_paint",
            options={'USE_BRUSHES'},
            brush_type='SELECTION_PAINT',
        )

    @ToolDef.from_fn
    def density():
        return dict(
            idname="builtin_brush.density",
            label="Density",
            icon="ops.curves.sculpt_density",
            options={'USE_BRUSHES'},
            brush_type='DENSITY',
        )

    @ToolDef.from_fn
    def add():
        return dict(
            idname="builtin_brush.add",
            label="Add",
            icon="ops.curves.sculpt_add",
            options={'USE_BRUSHES'},
            brush_type='ADD',
        )

    @ToolDef.from_fn
    def delete():
        return dict(
            idname="builtin_brush.delete",
            label="Delete",
            icon="ops.curves.sculpt_delete",
            options={'USE_BRUSHES'},
            brush_type='DELETE',
        )


class _defs_node_select:

    @ToolDef.from_fn
    def select():
        return dict(
            idname="builtin.select",
            label="Tweak",
            icon="ops.generic.select",
            widget=None,
            keymap="Node Tool: Tweak",
        )

    @ToolDef.from_fn
    def box():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("node.select_box")
            row = layout.row()
            row.use_property_split = False
            row.prop(props, "mode", text="", expand=True, icon_only=True)
        return dict(
            idname="builtin.select_box",
            label="Select Box",
            icon="ops.generic.select_box",
            widget=None,
            keymap="Node Tool: Select Box",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def lasso():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("node.select_lasso")
            row = layout.row()
            row.use_property_split = False
            row.prop(props, "mode", text="", expand=True, icon_only=True)
        return dict(
            idname="builtin.select_lasso",
            label="Select Lasso",
            icon="ops.generic.select_lasso",
            widget=None,
            keymap="Node Tool: Select Lasso",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def circle():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("node.select_circle")
            row = layout.row()
            row.use_property_split = False
            row.prop(props, "mode", text="", expand=True, icon_only=True)
            layout.prop(props, "radius")

        def draw_cursor(_context, tool, xy):
            from gpu_extras.presets import draw_circle_2d
            props = tool.operator_properties("node.select_circle")
            radius = props.radius
            draw_circle_2d(xy, (1.0,) * 4, radius, segments=32)

        return dict(
            idname="builtin.select_circle",
            label="Select Circle",
            icon="ops.generic.select_circle",
            widget=None,
            keymap="Node Tool: Select Circle",
            draw_settings=draw_settings,
            draw_cursor=draw_cursor,
        )


class _defs_node_edit:

    @ToolDef.from_fn
    def links_cut():
        return dict(
            idname="builtin.links_cut",
            label="Links Cut",
            icon="ops.node.links_cut",
            widget=None,
            keymap="Node Tool: Links Cut",
            options={'KEYMAP_FALLBACK'},
        )

    @ToolDef.from_fn
    def links_mute():
        return dict(
            idname="builtin.links_mute",
            label="Mute Links",
            icon="ops.node.links_mute",
            widget=None,
            keymap="Node Tool: Mute Links",
            options={'KEYMAP_FALLBACK'},
        )

    @ToolDef.from_fn
    def add_reroute():
        return dict(
            idname="builtin.add_reroute",
            label="Add Reroute",
            icon="ops.node.add_reroute",
            widget=None,
            keymap="Node Tool: Add Reroute",
            options={'KEYMAP_FALLBACK'},
        )


class _defs_sequencer_generic:

    @ToolDef.from_fn
    def cursor():
        return dict(
            idname="builtin.cursor",
            label="Cursor",
            description=(
                "Set the cursor location, drag to transform"
            ),
            icon="ops.generic.cursor",
            keymap="Preview Tool: Cursor",
        )

    @ToolDef.from_fn
    def blade():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("sequencer.split")
            row = layout.row()
            row.prop(props, "type", expand=True)

            layout.separator()

            props = tool.operator_properties("sequencer.box_blade")
            layout.prop(props, "remove_gaps", expand=True)
            layout.prop(props, "ignore_selection", expand=True)
            layout.prop(props, "ignore_connections", expand=True)
        return dict(
            idname="builtin.blade",
            label="Blade",
            icon="ops.sequencer.blade",
            cursor='CROSSHAIR',
            widget=None,
            keymap="Sequencer Tool: Blade",
            draw_settings=draw_settings,
            options={'KEYMAP_FALLBACK'},
        )

    @ToolDef.from_fn
    def slip():
        return dict(
            idname="builtin.slip",
            label="Slip",
            description=(
                "Shift underlying strip content without affecting handles"
            ),
            icon="ops.sequencer.slip",
            keymap="Sequencer Tool: Slip",
        )

    @ToolDef.from_fn
    def sample():
        return dict(
            idname="builtin.sample",
            label="Sample",
            description=(
                "Sample pixel values under the cursor"
            ),
            icon="ops.paint.weight_sample",  # XXX, needs own icon.
            keymap="Preview Tool: Sample",
        )

    @ToolDef.from_fn
    def translate():
        return dict(
            idname="builtin.move",
            label="Move",
            icon="ops.transform.translate",
            widget="SEQUENCER_GGT_gizmo2d_translate",
            operator="transform.translate",
            keymap="Preview Tool: Move",
        )

    @ToolDef.from_fn
    def rotate():
        return dict(
            idname="builtin.rotate",
            label="Rotate",
            icon="ops.transform.rotate",
            widget="SEQUENCER_GGT_gizmo2d_rotate",
            operator="transform.rotate",
            keymap="Preview Tool: Rotate",
        )

    @ToolDef.from_fn
    def scale():
        return dict(
            idname="builtin.scale",
            label="Scale",
            icon="ops.transform.resize",
            widget="SEQUENCER_GGT_gizmo2d_resize",
            operator="transform.resize",
            keymap="Preview Tool: Scale",
        )

    @ToolDef.from_fn
    def transform():
        return dict(
            idname="builtin.transform",
            label="Transform",
            description=(
                "Supports any combination of grab, rotate, and scale at once"
            ),
            icon="ops.transform.transform",
            widget="SEQUENCER_GGT_gizmo2d",
            # No keymap default action, only for gizmo!
        )


class _defs_sequencer_select:
    @ToolDef.from_fn
    def select_preview():
        return dict(
            idname="builtin.select",
            label="Tweak",
            icon="ops.generic.select",
            widget=None,
            keymap="Preview Tool: Tweak",
        )

    @ToolDef.from_fn
    def box_timeline():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("sequencer.select_box")
            row = layout.row()
            row.use_property_split = False
            row.prop(props, "mode", text="", expand=True, icon_only=True)
        return dict(
            idname="builtin.select_box",
            label="Select Box",
            icon="ops.generic.select_box",
            widget=None,
            keymap="Sequencer Tool: Select Box",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def box_preview():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("sequencer.select_box")
            row = layout.row()
            row.use_property_split = False
            row.prop(props, "mode", text="", expand=True, icon_only=True)
        return dict(
            idname="builtin.select_box",
            label="Select Box",
            icon="ops.generic.select_box",
            widget=None,
            keymap="Preview Tool: Select Box",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def lasso_timeline():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("sequencer.select_lasso")
            row = layout.row()
            row.use_property_split = False
            row.prop(props, "mode", text="", expand=True, icon_only=True)
        return dict(
            idname="sequencer.select_lasso",
            label="Select Lasso",
            icon="ops.generic.select_lasso",
            widget=None,
            keymap="Sequencer Tool: Select Lasso",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def lasso_preview():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("sequencer.select_lasso")
            row = layout.row()
            row.use_property_split = False
            row.prop(props, "mode", text="", expand=True, icon_only=True)
        return dict(
            idname="sequencer.select_lasso",
            label="Select Lasso",
            icon="ops.generic.select_lasso",
            widget=None,
            keymap="Preview Tool: Select Lasso",
            draw_settings=draw_settings,
        )

    @ToolDef.from_fn
    def circle_timeline():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("sequencer.select_circle")
            row = layout.row()
            row.use_property_split = False
            row.prop(props, "mode", text="", expand=True, icon_only=True)
            layout.prop(props, "radius")

        def draw_cursor(_context, tool, xy):
            from gpu_extras.presets import draw_circle_2d
            props = tool.operator_properties("sequencer.select_circle")
            radius = props.radius
            draw_circle_2d(xy, (1.0,) * 4, radius, segments=32)
        return dict(
            idname="sequencer.select_circle",
            label="Select Circle",
            icon="ops.generic.select_circle",
            widget=None,
            keymap="Sequencer Tool: Select Circle",
            draw_settings=draw_settings,
            draw_cursor=draw_cursor,
        )

    @ToolDef.from_fn
    def circle_preview():
        def draw_settings(_context, layout, tool):
            props = tool.operator_properties("sequencer.select_circle")
            row = layout.row()
            row.use_property_split = False
            row.prop(props, "mode", text="", expand=True, icon_only=True)
            layout.prop(props, "radius")

        def draw_cursor(_context, tool, xy):
            from gpu_extras.presets import draw_circle_2d
            props = tool.operator_properties("sequencer.select_circle")
            radius = props.radius
            draw_circle_2d(xy, (1.0,) * 4, radius, segments=32)
        return dict(
            idname="sequencer.select_circle",
            label="Select Circle",
            icon="ops.generic.select_circle",
            widget=None,
            keymap="Preview Tool: Select Circle",
            draw_settings=draw_settings,
            draw_cursor=draw_cursor,
        )


class IMAGE_PT_tools_active(ToolSelectPanelHelper, Panel):
    bl_space_type = 'IMAGE_EDITOR'
    bl_region_type = 'TOOLS'
    bl_label = "Tools"  # not visible
    bl_options = {'HIDE_HEADER'}

    # Satisfy the `ToolSelectPanelHelper` API.
    keymap_prefix = "Image Editor Tool:"

    # Default group to use as a fallback.
    tool_fallback_id = "builtin.select"

    @classmethod
    def tools_from_context(cls, context, mode=None):
        if mode is None:
            if context.space_data is None:
                mode = 'VIEW'
            else:
                mode = context.space_data.mode
        for tools in (cls._tools[None], cls._tools.get(mode, ())):
            for item in tools:
                if not (type(item) is ToolDef) and callable(item):
                    yield from item(context)
                else:
                    yield item

    @classmethod
    def tools_all(cls):
        yield from cls._tools.items()

    _brush_tool = ToolDef.from_dict(
        dict(
            idname="builtin.brush",
            label="Brush",
            icon="brush.generic",
            options={'USE_BRUSHES'},
        )
    )

    # Private tool lists for convenient reuse in `_tools`.

    _tools_transform = (
        _defs_image_uv_transform.translate,
        _defs_image_uv_transform.rotate,
        _defs_image_uv_transform.scale,
        _defs_image_uv_transform.transform,
    )

    _tools_select = (
        (
            _defs_image_uv_select.select,
            _defs_image_uv_select.box,
            _defs_image_uv_select.circle,
            _defs_image_uv_select.lasso,
        ),
    )

    _tools_mask_transform = (
        _defs_image_mask_transform.translate,
        _defs_image_mask_transform.rotate,
        _defs_image_mask_transform.scale,
        _defs_image_mask_transform.transform,
    )

    _tools_mask_select = (
        (
            _defs_image_mask_select.select,
            _defs_image_mask_select.box,
            _defs_image_mask_select.circle,
            _defs_image_mask_select.lasso,
        ),
    )

    _tools_mask_primitive = (
        (
            _defs_image_mask_primitive.circle,
            _defs_image_mask_primitive.box,
        ),
    )

    _tools_annotate = (
        (
            _defs_annotate.scribble,
            _defs_annotate.line,
            _defs_annotate.poly,
            _defs_annotate.eraser,
        ),
    )

    # Three separate toolbar groups (each a hold-menu button) with `None` separators between
    # them, so the toolbar reads top-down: classic marquee selection, then the similarity-based
    # tools, then the tools that edit an existing selection.
    _tools_image_paint_select = (
        (
            _defs_image_paint_select.box,
            _defs_image_paint_select.circle,
            _defs_image_paint_select.lasso,
            _defs_image_paint_select.polyline,
            _defs_image_paint_select.curve,
        ),
        None,
        (
            _defs_image_paint_select.magic_wand,
            _defs_image_paint_select.quick_select,
        ),
        None,
        (
            _defs_image_paint_select.transform,
            _defs_image_paint_select.move,
            _defs_image_paint_select.warp,
        ),
    )

    # Private tools dictionary, store data to implement `tools_all` & `tools_from_context`.
    # The keys match image spaces modes: `context.space_data.mode`.
    # The values represent the tools, see `ToolSelectPanelHelper` for details.
    _tools = {
        None: [
            # for all modes
        ],
        'VIEW': [
            _defs_image_generic.sample,
            *_tools_annotate,
        ],
        'UV': [
            *_tools_select,
            _defs_image_generic.cursor,
            None,
            *_tools_transform,
            None,
            *_tools_annotate,
            None,
            _defs_image_uv_edit.rip_region,
            None,
            _defs_image_uv_sculpt.grab,
            _defs_image_uv_sculpt.relax,
            _defs_image_uv_sculpt.pinch,
        ],
        'MASK': [
            *_tools_mask_select,
            _defs_image_generic.cursor,
            None,
            *_tools_mask_transform,
            None,
            *_tools_annotate,
            None,
            # TODO: Make interactive placement before adding primitive tools
            # *_tools_mask_primitive,
        ],
        'PAINT': [
            _brush_tool,
            None,
            _defs_texture_paint.erase,
            None,
            _defs_texture_paint.fill,
            None,
            _defs_texture_paint.blur,
            _defs_texture_paint.smear,
            _defs_texture_paint.texture_clone,
            _defs_texture_paint.selection_gradient,
            _defs_texture_paint.mask,
            None,
            (
                _defs_image_paint_shape.rect,
                _defs_image_paint_shape.ellipse,
            ),
            (
                _defs_image_paint_shape.line,
                _defs_image_paint_shape.polyline,
                _defs_image_paint_shape.curve,
            ),
            *_tools_image_paint_select,
            # Standalone tool (not part of the selection group above): it writes the 3D Viewport
            # face selection paint mask instead of the Image Editor's own 2D selection mask.
            _defs_image_paint_select.paint_mask_island,
            None,
            *_tools_annotate,
        ],
    }


class NODE_PT_tools_active(ToolSelectPanelHelper, Panel):
    bl_space_type = 'NODE_EDITOR'
    bl_region_type = 'TOOLS'
    bl_label = "Tools"  # not visible
    bl_options = {'HIDE_HEADER'}

    # Satisfy the `ToolSelectPanelHelper` API.
    keymap_prefix = "Node Editor Tool:"

    # Default group to use as a fallback.
    tool_fallback_id = "builtin.select"

    @classmethod
    def tools_from_context(cls, context, mode=None):
        if mode is None:
            if context.space_data is None:
                mode = None
            else:
                mode = context.space_data.tree_type
        for tools in (cls._tools[None], cls._tools.get(mode, ())):
            for item in tools:
                if not (type(item) is ToolDef) and callable(item):
                    yield from item(context)
                else:
                    yield item

    @classmethod
    def tools_all(cls):
        yield from cls._tools.items()

    # Private tool lists for convenient reuse in `_tools`.

    _tools_select = (
        (
            _defs_node_select.select,
            _defs_node_select.box,
            _defs_node_select.circle,
            _defs_node_select.lasso,
        ),
    )

    _tools_annotate = (
        (
            _defs_annotate.scribble,
            _defs_annotate.line,
            _defs_annotate.poly,
            _defs_annotate.eraser,
        ),
    )

    # Private tools dictionary, store data to implement `tools_all` & `tools_from_context`.
    # The keys is always `None` since nodes don't use modes to access different tools.
    # The values represent the tools, see `ToolSelectPanelHelper` for details.
    _tools = {
        None: [
            *_tools_select,
            None,
            *_tools_annotate,
            None,
            _defs_node_edit.links_cut,
            _defs_node_edit.links_mute,
            _defs_node_edit.add_reroute,
        ],
    }


class VIEW3D_PT_tools_active(ToolSelectPanelHelper, Panel):
    bl_space_type = 'VIEW_3D'
    bl_region_type = 'TOOLS'
    bl_label = "Tools"  # not visible
    bl_options = {'HIDE_HEADER'}

    # Satisfy the `ToolSelectPanelHelper` API.
    keymap_prefix = "3D View Tool:"

    # Default group to use as a fallback.
    tool_fallback_id = "builtin.select"

    @classmethod
    def tools_from_context(cls, context, mode=None):
        if mode is None:
            mode = context.mode
        for tools in (cls._tools[None], cls._tools.get(mode, ())):
            for item in tools:
                if not (type(item) is ToolDef) and callable(item):
                    yield from item(context)
                else:
                    yield item

    @classmethod
    def tools_all(cls):
        yield from cls._tools.items()

    # Private tool lists for convenient reuse in `_tools`.

    _brush_tool = ToolDef.from_dict(
        dict(
            idname="builtin.brush",
            label="Brush",
            icon="brush.generic",
            options={'USE_BRUSHES'},
        )
    )

    _sculpt_tool = ToolDef.from_dict(
        dict(
            idname="builtin.brush",
            label="Brush",
            icon="brush.sculpt",
            options={'USE_BRUSHES'},
        )
    )

    _draw_tool = ToolDef.from_dict(
        dict(
            idname="builtin.brush",
            label="Brush",
            icon="brush.draw",
            options={'USE_BRUSHES'},
        )
    )

    _tools_transform = (
        _defs_transform.translate,
        _defs_transform.rotate,
        (
            _defs_transform.scale,
            _defs_transform.scale_cage,
        ),
        _defs_transform.transform,
    )

    _tools_select = (
        (
            _defs_view3d_select.select,
            _defs_view3d_select.box,
            _defs_view3d_select.circle,
            _defs_view3d_select.lasso,
        ),
    )

    _tools_annotate = (
        (
            _defs_annotate.scribble,
            _defs_annotate.line,
            _defs_annotate.poly,
            _defs_annotate.eraser,
        ),
    )

    _tools_grease_pencil_primitives = (
        (
            _defs_grease_pencil_paint.box,
            _defs_grease_pencil_paint.circle,
            _defs_grease_pencil_paint.line,
            _defs_grease_pencil_paint.polyline,
            _defs_grease_pencil_paint.arc,
            _defs_grease_pencil_paint.curve,
        ),
    )

    _tools_view3d_add = (
        _defs_view3d_add.cube_add,
        _defs_view3d_add.cone_add,
        _defs_view3d_add.cylinder_add,
        _defs_view3d_add.uv_sphere_add,
        _defs_view3d_add.ico_sphere_add,
    )

    # Sculpt only: the insert tool's operator (and its settings) is sculpt-mode specific, while
    # the plain Add tools above are shared with Object and Edit Mesh.
    _tools_sculpt_add = (
        *_tools_view3d_add,
        _defs_view3d_add.insert_asset,
    )

    _tools_pose = (
        _defs_pose.breakdown,
        _defs_pose.push,
        _defs_pose.relax,
    )

    _tools_default = (
        *_tools_select,
        _defs_view3d_generic.cursor,
        None,
        *_tools_transform,
        None,
        *_tools_annotate,
        _defs_view3d_generic.ruler,
    )

    # Private tools dictionary, store data to implement `tools_all` & `tools_from_context`.
    # The keys match object-modes from: `context.mode`.
    # The values represent the tools, see `ToolSelectPanelHelper` for details.
    _tools = {
        None: [
            # Don't use this! because of paint modes.
            # _defs_view3d_generic.cursor,
            # End group.
        ],
        'OBJECT': [
            *_tools_default,
            None,
            _tools_view3d_add,
            None,
            _tools_pose,
        ],
        'POSE': [
            *_tools_default,
            None,
            _tools_pose,
        ],
        'EDIT_ARMATURE': [
            *_tools_default,
            None,
            _defs_edit_armature.roll,
            (
                _defs_edit_armature.bone_size,
                _defs_edit_armature.bone_envelope,
            ),
            None,
            (
                _defs_edit_armature.extrude,
                _defs_edit_armature.extrude_cursor,
            ),
            _defs_transform.shear,
        ],
        'EDIT_MESH': [
            *_tools_default,

            None,
            _tools_view3d_add,
            None,
            (
                _defs_edit_mesh.extrude,
                _defs_edit_mesh.extrude_manifold,
                _defs_edit_mesh.extrude_normals,
                _defs_edit_mesh.extrude_individual,
                _defs_edit_mesh.extrude_cursor,
            ),
            _defs_edit_mesh.inset,
            _defs_edit_mesh.bevel,
            (
                _defs_edit_mesh.loopcut_slide,
                _defs_edit_mesh.offset_edge_loops_slide,
            ),
            (
                _defs_edit_mesh.knife,
                _defs_edit_mesh.bisect,
            ),
            _defs_edit_mesh.poly_build,
            _defs_edit_mesh.spin,
            (
                _defs_edit_mesh.vertex_smooth,
                _defs_edit_mesh.vertex_randomize,
            ),
            (
                _defs_edit_mesh.edge_slide,
                _defs_edit_mesh.vert_slide,
            ),
            (
                _defs_edit_mesh.shrink_fatten,
                _defs_edit_mesh.push_pull,
            ),
            (
                _defs_transform.shear,
                _defs_edit_mesh.tosphere,
            ),
            (
                _defs_edit_mesh.rip_region,
                _defs_edit_mesh.rip_edge,
            ),
        ],
        'EDIT_CURVE': [
            *_tools_default,
            None,
            _defs_edit_curve.draw,
            _defs_edit_curve.pen,
            (
                _defs_edit_curve.extrude,
                _defs_edit_curve.extrude_cursor,
            ),
            None,
            _defs_edit_curve.curve_radius,
            _defs_edit_curve.tilt,
            None,
            _defs_transform.shear,
            _defs_edit_curve.curve_vertex_randomize,
        ],
        'EDIT_CURVES': [
            *_tools_default,
            None,
            _defs_edit_curves.draw,
            _defs_edit_curves.pen,
            None,
            _defs_edit_curve.curve_radius,
            _defs_edit_curve.tilt,
        ],
        'EDIT_SURFACE': [
            *_tools_default,
            None,
            _defs_transform.shear,
        ],
        'EDIT_METABALL': [
            *_tools_default,
            None,
            _defs_transform.shear,
        ],
        'EDIT_LATTICE': [
            *_tools_default,
            None,
            _defs_transform.shear,
        ],
        'EDIT_TEXT': [
            _defs_edit_text.select_text,
            _defs_view3d_generic.cursor,
            None,
            *_tools_annotate,
            _defs_view3d_generic.ruler,
        ],
        'EDIT_GREASE_PENCIL': [
            *_tools_select,
            _defs_view3d_generic.cursor,
            None,
            *_tools_transform,
            None,
            _defs_grease_pencil_edit.pen,
            None,
            _defs_edit_curve.curve_radius,
            _defs_transform.bend,
            (
                _defs_grease_pencil_edit.shear,
                _defs_edit_mesh.tosphere,
            ),
            None,
            _defs_grease_pencil_edit.interpolate,
            None,
            _defs_grease_pencil_edit.texture_gradient,
            None,
            *_tools_annotate,
        ],
        'EDIT_POINTCLOUD': [
            *_tools_select,
            _defs_view3d_generic.cursor,
            None,
            *_tools_transform,
            None,
            *_tools_annotate,
            _defs_view3d_generic.ruler,
        ],
        'PARTICLE': [
            *_tools_select,
            _defs_view3d_generic.cursor,
            None,
            _defs_particle.generate_from_brushes,
        ],
        'SCULPT': [
            _sculpt_tool,
            _defs_sculpt.paint,
            _defs_sculpt.mask,
            _defs_sculpt.draw_face_sets,
            lambda context: (
                (
                    _defs_sculpt.dyntopo_density,
                )
                if _defs_sculpt.poll_dyntopo(context)
                else ()
            ),
            lambda context: (
                (
                    _defs_sculpt.multires_eraser,
                    _defs_sculpt.multires_smear,
                )
                if _defs_sculpt.poll_multires(context)
                else ()
            ),
            None,
            _tools_sculpt_add,
            None,
            (
                _defs_sculpt.mask_border,
                _defs_sculpt.mask_lasso,
                _defs_sculpt.mask_line,
                _defs_sculpt.mask_polyline,
            ),
            (
                _defs_sculpt.hide_border,
                _defs_sculpt.hide_lasso,
                _defs_sculpt.hide_line,
                _defs_sculpt.hide_polyline,
            ),
            (
                _defs_sculpt.face_set_box,
                _defs_sculpt.face_set_lasso,
                _defs_sculpt.face_set_line,
                _defs_sculpt.face_set_polyline,
            ),
            (
                _defs_sculpt.trim_box,
                _defs_sculpt.trim_lasso,
                _defs_sculpt.trim_line,
                _defs_sculpt.trim_polyline,
            ),
            _defs_sculpt.project_line,
            None,
            _defs_sculpt.mesh_filter,
            _defs_sculpt.cloth_filter,
            _defs_sculpt.color_filter,
            None,
            _defs_sculpt.face_set_edit,
            _defs_sculpt.curves_edit,
            _defs_sculpt.mask_by_color,
            _defs_sculpt.mask_by_topology_island,
            _defs_sculpt.clone,
            _defs_sculpt.clone_mesh,
            _defs_sculpt.layer_eraser,
            _defs_sculpt.texture_fill,
            _defs_sculpt.erase,
            _defs_sculpt.color_gradient,
            (
                _defs_sculpt_paint_shape.rect,
                _defs_sculpt_paint_shape.ellipse,
            ),
            (
                _defs_sculpt_paint_shape.line,
                _defs_sculpt_paint_shape.polyline,
                _defs_sculpt_paint_shape.curve,
            ),
            None,
            *_tools_image_paint_select_view3d,
            None,
            _defs_transform.translate,
            _defs_transform.rotate,
            _defs_transform.scale,
            _defs_transform.transform,
            None,
            _defs_sculpt.sculpt_cursor,
            _defs_sculpt.projection_frame,
            None,
            *_tools_annotate,
        ],
        'SCULPT_GREASE_PENCIL': [
            _sculpt_tool,
            _defs_grease_pencil_sculpt.clone,
            None,
            *_tools_annotate,
            lambda context: (
                VIEW3D_PT_tools_active._tools_select
                if _defs_grease_pencil_sculpt.poll_select_mask(context)
                else ()
            ),
        ],
        'PAINT_TEXTURE': [
            _brush_tool,
            _defs_texture_paint.erase,
            _defs_texture_paint.blur,
            _defs_texture_paint.smear,
            _defs_texture_paint.clone,
            _defs_texture_paint.fill,
            # In texture paint the tool only edits a Gradient row's line, so it is offered only
            # while such a row is active.
            lambda context: (
                (_defs_sculpt.color_gradient,)
                if _active_gradient_layer(context) is not None
                else ()
            ),
            _defs_texture_paint.mask,
            None,
            lambda context: (
                VIEW3D_PT_tools_active._tools_select
                if _defs_texture_paint.poll_select_mask(context)
                else ()
            ),
            *_tools_annotate,
        ],
        'PAINT_VERTEX': [
            _brush_tool,
            _defs_vertex_paint.blur,
            _defs_vertex_paint.average,
            _defs_vertex_paint.smear,
            _defs_vertex_paint.gradient,
            None,
            lambda context: (
                VIEW3D_PT_tools_active._tools_select
                if _defs_vertex_paint.poll_select_mask(context)
                else ()
            ),
            *_tools_annotate,
        ],
        'PAINT_WEIGHT': [
            _brush_tool,
            _defs_weight_paint.blur,
            _defs_weight_paint.average,
            _defs_weight_paint.smear,
            _defs_weight_paint.gradient,
            None,
            (
                _defs_weight_paint.sample_weight,
                _defs_weight_paint.sample_weight_group,
            ),
            None,
            lambda context: (
                (
                    _defs_view3d_generic.cursor,
                    None,
                    *VIEW3D_PT_tools_active._tools_transform,
                )
                if context is None or context.pose_object
                else ()
            ),
            None,
            _defs_weight_paint.poll_select_tools,
            *_tools_annotate,
        ],
        'PAINT_GREASE_PENCIL': [
            _defs_view3d_generic.cursor,
            None,
            _draw_tool,
            _defs_grease_pencil_paint.erase,
            _defs_grease_pencil_paint.fill,
            *_tools_grease_pencil_primitives,
            None,
            _defs_grease_pencil_paint.trim,
            None,
            _defs_grease_pencil_paint.eyedropper,
            None,
            _defs_grease_pencil_paint.interpolate,
        ],
        'WEIGHT_GREASE_PENCIL': [
            _brush_tool,
            _defs_grease_pencil_weight.blur,
            _defs_grease_pencil_weight.average,
            _defs_grease_pencil_weight.smear,
            None,
            *_tools_annotate,
        ],
        'VERTEX_GREASE_PENCIL': [
            _brush_tool,
            _defs_grease_pencil_vertex.blur,
            _defs_grease_pencil_vertex.average,
            _defs_grease_pencil_vertex.smear,
            _defs_grease_pencil_vertex.replace,
            None,
            *_tools_annotate,
            None,
            lambda context: (
                VIEW3D_PT_tools_active._tools_select
                if _defs_grease_pencil_vertex.poll_select_mask(context)
                else ()
            ),
        ],
        'SCULPT_CURVES': [
            _sculpt_tool,
            _defs_curves_sculpt.select,
            _defs_curves_sculpt.density,
            _defs_curves_sculpt.add,
            _defs_curves_sculpt.delete,
            None,
            *_tools_annotate,
        ],
    }

    # Sculpt Mode toolbar display groups, switched by the "Sculpt" / "Paint" buttons at the top
    # of the toolbar (see #WorkSpace.sculpt_paint_tool_display).
    # These reference the definitions of the master "SCULPT" list above, which must stay
    # complete since it drives keymap registration and tool lookups (brush type to tool,
    # tooltips, ...). Only the drawing uses these lists, see `tools_from_context_for_display`.
    _tools_sculpt_display = [
        _sculpt_tool,
        _defs_sculpt.mask,
        _defs_sculpt.draw_face_sets,
        lambda context: (
            (
                _defs_sculpt.dyntopo_density,
            )
            if _defs_sculpt.poll_dyntopo(context)
            else ()
        ),
        lambda context: (
            (
                _defs_sculpt.multires_eraser,
                _defs_sculpt.multires_smear,
            )
            if _defs_sculpt.poll_multires(context)
            else ()
        ),
        None,
        _tools_sculpt_add,
        None,
        (
            _defs_sculpt.mask_border,
            _defs_sculpt.mask_lasso,
            _defs_sculpt.mask_line,
            _defs_sculpt.mask_polyline,
        ),
        (
            _defs_sculpt.hide_border,
            _defs_sculpt.hide_lasso,
            _defs_sculpt.hide_line,
            _defs_sculpt.hide_polyline,
        ),
        (
            _defs_sculpt.face_set_box,
            _defs_sculpt.face_set_lasso,
            _defs_sculpt.face_set_line,
            _defs_sculpt.face_set_polyline,
        ),
        (
            _defs_sculpt.trim_box,
            _defs_sculpt.trim_lasso,
            _defs_sculpt.trim_line,
            _defs_sculpt.trim_polyline,
        ),
        _defs_sculpt.project_line,
        None,
        _defs_sculpt.layer_eraser,
        None,
        _defs_sculpt.mesh_filter,
        _defs_sculpt.cloth_filter,
        _defs_sculpt.color_filter,
        None,
        _defs_sculpt.face_set_edit,
        _defs_sculpt.mask_by_color,
        None,
        _defs_sculpt.curves_edit,
        None,
        _defs_sculpt.mask_by_topology_island,
        None,
        _defs_transform.translate,
        _defs_transform.rotate,
        _defs_transform.scale,
        _defs_transform.transform,
        None,
        _defs_sculpt.sculpt_cursor,
        None,
        *_tools_annotate,
    ]

    _tools_paint_display = [
        _defs_sculpt.paint,
        None,
        _defs_sculpt.erase,
        None,
        _defs_sculpt.texture_fill,
        None,
        # Kept as a pair so they share a row in the multi-column toolbar layout.
        _defs_sculpt.curves_edit,
        _defs_sculpt.mask_by_topology_island,
        None,
        (
            _defs_sculpt.hide_border,
            _defs_sculpt.hide_lasso,
            _defs_sculpt.hide_line,
            _defs_sculpt.hide_polyline,
        ),
        None,
        _defs_sculpt.clone,
        None,
        _defs_sculpt.color_gradient,
        None,
        (
            _defs_sculpt_paint_shape.rect,
            _defs_sculpt_paint_shape.ellipse,
        ),
        (
            _defs_sculpt_paint_shape.line,
            _defs_sculpt_paint_shape.polyline,
            _defs_sculpt_paint_shape.curve,
        ),
        None,
        # No object Move / Rotate / Scale / Transform here: painting never moves the object.
        *_tools_image_paint_select_view3d,
        None,
        _defs_sculpt.sculpt_cursor,
        _defs_sculpt.projection_frame,
        None,
        *_tools_annotate,
    ]

    # Flat tool identifiers of the display lists, to know which display group a tool belongs to.
    _tools_sculpt_display_ids = frozenset(
        item.idname
        for item in ToolSelectPanelHelper._tools_flatten_with_dynamic(
            _tools_sculpt_display, context=None)
        if item is not None
    )
    _tools_paint_display_ids = frozenset(
        item.idname
        for item in ToolSelectPanelHelper._tools_flatten_with_dynamic(
            _tools_paint_display, context=None)
        if item is not None
    )
    # Default tools per display, also the fallback when the last used tool of the group
    # is not currently available (e.g. the Density tool with dyntopo disabled).
    _tool_id_display_default = {
        'SCULPT': "builtin.brush",
        'PAINT': "builtin_brush.paint",
    }

    # Display group of tools registered at runtime (e.g. by add-ons), that are in neither of the
    # display lists. Tools missing here are shown in the "Sculpt" group.
    _tool_display_from_id_extra = {}

    # The last tool activated per display group, activated when switching the display so toggling
    # returns to the tool last used in that group. Stored on the workspace, next to the group
    # itself: the tools live in the workspace too, so one workspace must not decide another one's.
    _last_tool_id_from_display_prop = {
        'SCULPT': "sculpt_paint_last_sculpt_tool",
        'PAINT': "sculpt_paint_last_paint_tool",
    }

    @classmethod
    def _last_tool_id_from_display_get(cls, context, display):
        workspace = getattr(context, "workspace", None)
        if workspace is not None:
            tool_id = getattr(workspace, cls._last_tool_id_from_display_prop[display])
            if tool_id:
                return tool_id
        return cls._tool_id_display_default[display]

    @classmethod
    def _last_tool_id_from_display_set(cls, context, display, tool_id):
        workspace = getattr(context, "workspace", None)
        if workspace is None:
            return
        prop = cls._last_tool_id_from_display_prop[display]
        if getattr(workspace, prop) != tool_id:
            setattr(workspace, prop, tool_id)

    @classmethod
    def tool_display_group_from_id(cls, idname):
        """
        Group of the Sculpt Mode toolbar split ('SCULPT', 'PAINT' or 'SHARED') `idname` is shown
        in, None when the tool is in neither display list and nothing was registered for it.

        Handed to the tool system by `tool.setup()`, so the asset shelf brush filtering reads the
        same declaration the toolbar draws from instead of keeping its own list of tools. The order
        is the same one `_tools_display_extra` uses: an explicit registration first, then the
        exclusive display lists, then shared; a tool in neither list defaults to "Sculpt".
        """
        declared = cls._tool_display_from_id_extra.get(idname)
        if declared is not None:
            return declared
        in_sculpt = idname in cls._tools_sculpt_display_ids
        in_paint = idname in cls._tools_paint_display_ids
        if in_sculpt and in_paint:
            return 'SHARED'
        if in_paint:
            return 'PAINT'
        if in_sculpt:
            return 'SCULPT'
        return None

    @classmethod
    def tool_display_group_set(cls, idname, display):
        """
        Choose the Sculpt Mode toolbar group ('SCULPT' or 'PAINT') a tool registered at runtime
        is shown in, None to forget it. Add-on tools can set `bl_display_group` instead.
        """
        if display is None:
            cls._tool_display_from_id_extra.pop(idname, None)
        else:
            if display not in {'SCULPT', 'PAINT'}:
                raise ValueError("Display must be 'SCULPT' or 'PAINT', not {!r}".format(display))
            cls._tool_display_from_id_extra[idname] = display

    @classmethod
    def _tools_display_extra(cls, display):
        """
        Tools of the master list that are in neither display list (registered at runtime),
        as `(tools, tools_by_anchor)`. The first are whole new items for the group `display`,
        the second are lists of tools added to a group of the display lists, keyed by the identifier
        of any of its tools.
        """
        known = cls._tools_sculpt_display_ids | cls._tools_paint_display_ids
        from_id = cls._tool_display_from_id_extra
        tools = []
        tools_by_anchor = {}
        for item in cls._tools['SCULPT']:
            if item is None or (not (type(item) is ToolDef) and callable(item)):
                continue
            if type(item) is ToolDef:
                if item.idname not in known and from_id.get(item.idname, 'SCULPT') == display:
                    tools.append(item)
                continue
            group_extra = [
                sub_item for sub_item in item
                if sub_item is not None and sub_item.idname not in known and
                from_id.get(sub_item.idname, 'SCULPT') == display
            ]
            if not group_extra:
                continue
            group_known = [sub_item for sub_item in item if sub_item is not None and sub_item.idname in known]
            if group_known:
                for sub_item in group_known:
                    tools_by_anchor[sub_item.idname] = group_extra
            else:
                tools.append(tuple(group_extra))
        return tools, tools_by_anchor

    @classmethod
    def _tool_display_from_context(cls, context):
        """The display group to show, kept resolved in the workspace.

        Activated tools write it through `on_tool_activated`; a tool-system refresh (mode enter,
        file load, workspace switch, undo) re-applies the active tool's declaration on the C++ side.
        """
        # Stored per workspace: the tools it switches between live in the workspace too, and C++
        # readers (the paint polls, the paint-curve gate) read the same value.
        workspace = getattr(context, "workspace", None)
        return workspace.sculpt_paint_tool_display if workspace is not None else 'SCULPT'

    @classmethod
    def tools_from_context_for_display(cls, context):
        if context.mode != 'SCULPT':
            yield from cls.tools_from_context(context)
            return
        display = cls._tool_display_from_context(context)
        tools = cls._tools_paint_display if display == 'PAINT' else cls._tools_sculpt_display
        tools_extra, tools_extra_by_anchor = cls._tools_display_extra(display)
        # Expand dynamic items exactly like `tools_from_context` does,
        # the drawing itself cannot handle callables.
        for item in tools:
            if not (type(item) is ToolDef) and callable(item):
                yield from item(context)
            elif type(item) is tuple and tools_extra_by_anchor:
                # Tools registered into an existing group are added at the end of it.
                group_extra = []
                for sub_item in item:
                    for extra in tools_extra_by_anchor.get(sub_item.idname, ()):
                        if extra not in group_extra:
                            group_extra.append(extra)
                yield item + tuple(group_extra) if group_extra else item
            else:
                yield item
        if tools_extra:
            yield None
            yield from tools_extra

    @classmethod
    def on_tool_activated(cls, context, space_type, item):
        # Follow tool switches that come from outside the toolbar, e.g. picking a brush
        # of the other display group with the active brush.
        if space_type != 'VIEW_3D':
            return
        if getattr(context, "mode", None) != 'SCULPT':
            return
        display = cls.tool_display_group_from_id(item.idname)
        if display == 'SHARED':
            # Shown in both groups: the tool alone cannot decide which one is displayed.
            return
        # Tools in neither display group are shown in the "Sculpt" group (see
        # `_tools_display_extra`), so activating one selects that group.
        display = display or 'SCULPT'
        workspace = getattr(context, "workspace", None)
        if workspace is not None and workspace.sculpt_paint_tool_display != display:
            # Only on an actual change: this notifies the asset shelf, which rebuilds its whole
            # brush grid for it.
            workspace.sculpt_paint_tool_display = display
        cls._last_tool_id_from_display_set(context, display, item.idname)

    @classmethod
    def tool_display_set(cls, context, display):
        """
        Switch the toolbar display and activate the tool last used in that group.
        Returns true when the tool could be activated.
        """
        from bl_ui.space_toolsystem_common import activate_by_id
        tool_id = cls._last_tool_id_from_display_get(context, display)
        if not activate_by_id(context, 'VIEW_3D', tool_id):
            tool_id = cls._tool_id_display_default[display]
            if not activate_by_id(context, 'VIEW_3D', tool_id):
                return False
        # `on_tool_activated` follows only tools exclusive to one group; when the tool of the
        # group is shared by both, the stored group would stay behind and the Paint-only controls
        # (header Paint Mask button, Select menus, overlay) would keep showing in the Sculpt group.
        workspace = getattr(context, "workspace", None)
        if workspace is not None and workspace.sculpt_paint_tool_display != display:
            workspace.sculpt_paint_tool_display = display
        return True

    def draw(self, context):
        layout = self.layout
        if context.mode == 'SCULPT':
            display = self._tool_display_from_context(context)
            # Same width detection as the tool buttons, the single column icon layout
            # is too narrow for the full names so only the initials are shown.
            region = context.region
            view2d = region.view2d
            width_scale = (
                region.width * (view2d.region_to_view(1.0, 0.0)[0] - view2d.region_to_view(0.0, 0.0)[0]) /
                context.preferences.system.ui_scale
            )
            is_narrow = width_scale <= 80.0
            row = layout.row(align=True)
            row.scale_y = 1.0
            props = row.operator(
                "view3d.sculpt_paint_display_set",
                text=iface_("S" if is_narrow else "Sculpt"),
                depress=(display == 'SCULPT'),
            )
            props.display = 'SCULPT'
            props = row.operator(
                "view3d.sculpt_paint_display_set",
                text=iface_("P" if is_narrow else "Paint"),
                depress=(display == 'PAINT'),
            )
            props.display = 'PAINT'
            layout.separator()
        self.draw_cls(layout, context)


class VIEW3D_OT_sculpt_paint_display_set(Operator):
    """Switch the Sculpt Mode toolbar between sculpting and painting tools"""
    bl_idname = "view3d.sculpt_paint_display_set"
    bl_label = "Sculpt/Paint Tools"

    display: EnumProperty(
        name="Display",
        items=_sculpt_paint_display_items,
    )

    @classmethod
    def poll(cls, context):
        return context.mode == 'SCULPT'

    def execute(self, context):
        if not VIEW3D_PT_tools_active.tool_display_set(context, self.display):
            self.report({'WARNING'}, "Tool not found for display {:s}".format(self.display))
        return {'FINISHED'}


class VIEW3D_OT_sculpt_paint_select_tool_cycle(Operator):
    """Cycle the Paint Selection tools (Box, Circle, Lasso, Polyline), Paint toolbar only"""
    bl_idname = "view3d.sculpt_paint_select_tool_cycle"
    bl_label = "Cycle Paint Selection Tool"
    bl_options = {'INTERNAL'}

    @classmethod
    def poll(cls, context):
        if context.mode != 'SCULPT':
            return False
        return VIEW3D_PT_tools_active._tool_display_from_context(context) == 'PAINT'

    def execute(self, context):
        import bpy
        return bpy.ops.wm.tool_set_by_id(name="builtin.image_paint_select_box", cycle=True)


class PAINT_OT_toolbar_tool_pick(Operator):
    """Switch between Paint, Erase and Fill while the Paint toolbar group or Image Editor Paint is shown"""
    bl_idname = "paint.toolbar_tool_pick"
    bl_label = "Pick Paint Tool"
    bl_options = {'INTERNAL'}

    tool: EnumProperty(
        name="Tool",
        items=(
            ('PAINT', "Paint", ""),
            ('ERASE', "Erase", ""),
            ('FILL', "Fill", ""),
        ),
    )

    # The tool ids of each space, the same tools the Paint toolbar group lists.
    _tool_ids = {
        'VIEW_3D': {
            'PAINT': "builtin_brush.paint",
            'ERASE': "builtin_brush.erase",
            'FILL': "builtin_brush.texture_fill",
        },
        'IMAGE_EDITOR': {
            'PAINT': "builtin.brush",
            'ERASE': "builtin_brush.erase",
            'FILL': "builtin_brush.fill",
        },
    }

    @classmethod
    def poll(cls, context):
        space = context.space_data
        if space is None:
            return False
        if space.type == 'VIEW_3D':
            return context.mode == 'SCULPT' and VIEW3D_PT_tools_active._tool_display_from_context(context) == 'PAINT'
        if space.type == 'IMAGE_EDITOR':
            return space.mode == 'PAINT'
        return False

    def execute(self, context):
        import bpy
        tool_id = self._tool_ids[context.space_data.type][self.tool]
        return bpy.ops.wm.tool_set_by_id(name=tool_id)


class SEQUENCER_PT_tools_active(ToolSelectPanelHelper, Panel):
    bl_space_type = 'SEQUENCE_EDITOR'
    bl_region_type = 'TOOLS'
    bl_label = "Tools"  # not visible
    bl_options = {'HIDE_HEADER'}

    # Satisfy the `ToolSelectPanelHelper` API.
    keymap_prefix = "Sequence Editor Tool:"

    # Default group to use as a fallback.
    tool_fallback_id = "builtin.select"

    @classmethod
    def tools_from_context(cls, context, mode=None):
        if mode is None:
            if context.space_data:
                mode = context.space_data.view_type
        for tools in (cls._tools[None], cls._tools.get(mode, ())):
            for item in tools:
                if not (type(item) is ToolDef) and callable(item):
                    yield from item(context)
                else:
                    yield item

    @classmethod
    def tools_all(cls):
        yield from cls._tools.items()

    # Private tool lists for convenient reuse in `_tools`.
    _tools_annotate = (
        (
            _defs_annotate.scribble,
            _defs_annotate.line,
            _defs_annotate.poly,
            _defs_annotate.eraser,
        ),
    )

    # Private tools dictionary, store data to implement `tools_all` & `tools_from_context`.
    # The keys match sequence editors view type: `context.space_data.view_type`.
    # The values represent the tools, see `ToolSelectPanelHelper` for details.
    _tools = {
        None: [
        ],
        'PREVIEW': [
            (
                _defs_sequencer_select.select_preview,
                _defs_sequencer_select.box_preview,
                _defs_sequencer_select.circle_preview,
                _defs_sequencer_select.lasso_preview,
            ),
            _defs_sequencer_generic.cursor,
            None,
            _defs_sequencer_generic.translate,
            _defs_sequencer_generic.rotate,
            _defs_sequencer_generic.scale,
            _defs_sequencer_generic.transform,
            None,
            _defs_sequencer_generic.sample,
            *_tools_annotate,
        ],
        'SEQUENCER': [
            (
                _defs_sequencer_select.box_timeline,
                _defs_sequencer_select.circle_timeline,
                _defs_sequencer_select.lasso_timeline,
            ),
            _defs_sequencer_generic.blade,
            _defs_sequencer_generic.slip
        ],
        'SEQUENCER_PREVIEW': [
            _defs_sequencer_select.box_timeline,
            *_tools_annotate,
            None,
            _defs_sequencer_generic.blade,
        ],
    }


classes = (
    IMAGE_PT_tools_active,
    NODE_PT_tools_active,
    VIEW3D_PT_tools_active,
    VIEW3D_OT_sculpt_paint_display_set,
    VIEW3D_OT_sculpt_paint_select_tool_cycle,
    PAINT_OT_toolbar_tool_pick,
    SEQUENCER_PT_tools_active,
    SCULPT_PT_insert_asset_correction,
    SCULPT_PT_insert_asset_extra,
)

if __name__ == "__main__":  # only for live edit.
    from bpy.utils import register_class
    for cls in classes:
        register_class(cls)
