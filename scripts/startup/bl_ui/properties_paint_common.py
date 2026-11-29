# SPDX-FileCopyrightText: 2012-2023 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

import bpy
from bpy.types import (
    Menu,
    Panel,
    UIGrid,
    UIList,
)
from bpy.app.translations import (
    contexts as i18n_contexts,
    pgettext_iface as iface_,
    pgettext_n as n_,
)


def is_paint_layer_map(image):
    """True when `image` is a map of a PBR paint layer created by "Create PBR Paint Maps".

    Membership is the `paint_layer_id` UUID alone, not `Image.is_paint_canvas`: the two are
    related but distinct. `is_paint_canvas` marks any auto-created write target (a classic texture
    paint slot included), while a layer UUID marks an image an add-on or the engine has grouped
    into one PBR layer -- an add-on-authored layer map need not carry the canvas flag.

    A layer map is owned by the engine: its name follows the "<Channel> TexLayer" contract the
    layer's maps are found by, so renaming it, duplicating it through New or replacing it through
    Open all break that grouping. Hosts drawing a canvas row use this to close the row's editing
    controls; the Image Editor offers the channel selector
    (`SpaceImageEditor.material_paint_canvas`) in its place.
    """
    return image is not None and bool(image.paint_layer_id)


def draw_paint_canvas_row(layout, data, propname, *, material=None, new=None, open_op=None):
    """Draw a canvas image browse row, closed when the assigned image is a PBR paint layer map.

    Shared by every host that shows a paint canvas outside the Image Editor (the 3D viewport's
    Texture Slots panel and the Clone source), so they cannot drift apart on which controls a
    layer map keeps. See `is_paint_layer_map`.
    """
    if is_paint_layer_map(getattr(data, propname)):
        layout.template_ID_browser(
            data, propname,
            material=material,
            use_rename=False,
            use_unlink=False,
            use_users=False,
        )
        return
    # Omitted rather than passed as None: the RNA function takes operator names as strings, and an
    # empty one would still draw a button that runs nothing.
    kwargs = {}
    if new is not None:
        kwargs["new"] = new
    if open_op is not None:
        kwargs["open"] = open_op
    layout.template_ID_browser(data, propname, material=material, **kwargs)


class BrushAssetShelf:
    bl_options = {
        'DEFAULT_VISIBLE',
        'NO_ASSET_DRAG',
        'STORE_ENABLED_CATALOGS_IN_PREFERENCES',
        # Ensure `bl_activate_operator` is called when spawning the context menu. Operators there
        # rely on the imported, active brush, not just the active asset representation.
        'ACTIVATE_FOR_CONTEXT_MENU',
    }
    bl_activate_operator = "BRUSH_OT_asset_activate"
    bl_reorder_operator = "ASSETSHELF_OT_asset_favorite_reorder_to"
    bl_reorder_direction_operator = "ASSETSHELF_OT_asset_favorite_reorder"
    filter_brush = True
    brush_type_prop = None
    mode_prop = None

    @classmethod
    def poll(cls, context):
        return (ob := getattr(context, "object", None)) is not None and ob.mode == cls.mode

    @classmethod
    def has_tool_with_brush_type(cls, context, brush_type):
        """
        Test if any tool active in the current space matches *brush_type*.

        :param context: The context.
        :type context: :class:`bpy.types.Context`
        :param brush_type: Brush type identifier to match against tool brush types.
        :type brush_type: int
        :return: True when a registered tool uses this brush type.
        :rtype: bool
        """
        from bl_ui.space_toolsystem_common import ToolSelectPanelHelper
        space_type = context.space_data.type

        brush_type_items = bpy.types.Brush.bl_rna.properties[cls.brush_type_prop].enum_items

        tool_helper_cls = ToolSelectPanelHelper._tool_class_from_space_type(space_type)
        for item in ToolSelectPanelHelper._tools_flatten(
                tool_helper_cls.tools_from_context(context, mode=context.mode),
        ):
            if item is None:
                continue
            if item.idname in {
                    "builtin.arc",
                    "builtin.curve",
                    "builtin.line",
                    "builtin.box",
                    "builtin.circle",
                    "builtin.polyline",
            }:
                continue
            if item.options is None or ('USE_BRUSHES' not in item.options):
                continue
            if item.brush_type is not None:
                if brush_type_items[item.brush_type].value == brush_type:
                    return True

        return False

    @classmethod
    def brush_type_poll(cls, context, asset):
        """
        Test if *asset* is compatible with the active tool's brush type.

        :param context: The context.
        :type context: :class:`bpy.types.Context`
        :param asset: Brush asset to test.
        :type asset: :class:`bpy.types.AssetRepresentation`
        :return: True when the asset's brush type matches the active tool.
        :rtype: bool
        """
        from bl_ui.space_toolsystem_common import ToolSelectPanelHelper
        tool = ToolSelectPanelHelper.tool_active_from_context(context)

        if not tool:
            return True
        if not cls.brush_type_prop:
            return True

        asset_brush_type = asset.metadata.get(cls.brush_type_prop)
        # Asset metadata doesn't store a brush type. Only show it when the tool doesn't require a
        # certain brush type.
        if asset_brush_type is None:
            return False

        # For the general brush that supports any brush type, filter out brushes that show up for
        # other tools already.
        if tool.brush_type == 'ANY':
            return not cls.has_tool_with_brush_type(context, asset_brush_type)

        brush_type_items = bpy.types.Brush.bl_rna.properties[cls.brush_type_prop].enum_items
        return brush_type_items[tool.brush_type].value == asset_brush_type

    @classmethod
    def asset_poll(cls, asset):
        if asset.id_type != 'BRUSH':
            return False
        if cls.mode_prop and not asset.metadata.get(cls.mode_prop, False):
            return False

        context = bpy.context
        prefs = context.preferences

        is_asset_shelf_region = context.region and context.region.type == 'ASSET_SHELF'
        # Show all brushes in the popup asset shelves. Otherwise filter out brushes that
        # are incompatible with the tool.
        if is_asset_shelf_region and prefs.view.use_filter_brushes_by_tool:
            return cls.brush_type_poll(context, asset)

        return True

    @classmethod
    def get_active_asset(cls):
        # Only show active highlight when using the brush tool.
        from bl_ui.space_toolsystem_common import ToolSelectPanelHelper
        tool = ToolSelectPanelHelper.tool_active_from_context(bpy.context)
        if not tool or not tool.use_brushes:
            return None

        paint_settings = UnifiedPaintPanel.paint_settings(bpy.context)
        return paint_settings.brush_asset_reference if paint_settings else None

    @classmethod
    def draw_context_menu(self, context, asset, layout):
        del context, asset
        # Currently this menu adds operators that deal with the affected brush and don't take the
        # asset into account. Luckily that is okay for now, since right clicking in the grid view
        # also activates the item.
        layout.menu_contents("VIEW3D_MT_brush_context_menu")

    @staticmethod
    def get_shelf_name_from_context(context):
        """
        Look up the brush asset-shelf identifier for the current paint mode.

        :param context: The context.
        :type context: :class:`bpy.types.Context`
        :return: The asset-shelf ``bl_idname``, or ``None`` when no paint mode is active.
        :rtype: str | None
        """
        mode_map = {
            'SCULPT': "VIEW3D_AST_brush_sculpt",
            'PAINT_VERTEX': "VIEW3D_AST_brush_vertex_paint",
            'PAINT_WEIGHT': "VIEW3D_AST_brush_weight_paint",
            'PAINT_TEXTURE': "VIEW3D_AST_brush_texture_paint",
            'PAINT_2D': "IMAGE_AST_brush_paint",
            'PAINT_GREASE_PENCIL': "VIEW3D_AST_brush_gpencil_paint",
            'SCULPT_GREASE_PENCIL': "VIEW3D_AST_brush_gpencil_sculpt",
            'WEIGHT_GREASE_PENCIL': "VIEW3D_AST_brush_gpencil_weight",
            'VERTEX_GREASE_PENCIL': "VIEW3D_AST_brush_gpencil_vertex",
            'SCULPT_CURVES': "VIEW3D_AST_brush_sculpt_curves",
        }
        mode = UnifiedPaintPanel.get_brush_mode(context)
        if not mode:
            return None

        return mode_map[mode]

    @staticmethod
    def draw_popup_selector(layout, context, brush, show_name=True):
        """
        Draw a brush asset-shelf popover into *layout* for the active paint mode.

        :param layout: Layout to draw into.
        :type layout: :class:`bpy.types.UILayout`
        :param context: The context.
        :type context: :class:`bpy.types.Context`
        :param brush: Brush whose preview/name is shown on the button.
        :type brush: :class:`bpy.types.Brush` | None
        :param show_name: Display the brush name next to the preview.
        :type show_name: bool
        """
        preview_icon_id = brush.preview.icon_id if brush and brush.preview else 0

        shelf_name = BrushAssetShelf.get_shelf_name_from_context(context)
        if not shelf_name:
            return

        display_name = brush.name if (brush and show_name) else None
        # A Curve Patch layer's brush snapshot is not a user brush: the user knows the brush it was
        # made from, so that name is shown, and the button is marked so the popover does not look
        # like the place to switch brushes mid-session.
        is_curve_patch_snapshot = bool(display_name) and brush.is_curve_patch_snapshot
        if is_curve_patch_snapshot:
            display_name = brush.curve_patch_source_name or iface_("Curve Patch")
        elif display_name and brush.has_unsaved_changes:
            # Show "*" to the left for consistency with unsaved files in the title bar.
            display_name = "* " + display_name

        if is_curve_patch_snapshot:
            layout.label(text="", icon='CURVE_BEZCURVE')

        layout.template_asset_shelf_popover(
            shelf_name,
            name=display_name,
            icon='BRUSH_DATA' if not preview_icon_id else 'NONE',
            icon_value=preview_icon_id,
        )


def draw_material_mask_brush_reset(layout, context):
    """Offer a way back to the default Mask brush, only while the Mask is the paint target."""
    if context.tool_settings.paint_mode.layer_target_mode != 'MASK':
        return
    layout.operator("paint.material_mask_brush_reset", text="", icon='FILE_REFRESH')


def brush_asset_shelf_filter_draw(panel, context):
    if context.asset_shelf.bl_idname != BrushAssetShelf.get_shelf_name_from_context(context):
        return

    layout = panel.layout
    prefs = context.preferences

    layout.prop(prefs.view, "use_filter_brushes_by_tool", text="By Active Tool")


class UnifiedPaintPanel:
    # subclass must set
    # bl_space_type = 'IMAGE_EDITOR'
    # bl_region_type = 'UI'

    @staticmethod
    def get_brush_mode(context):
        """ Get the correct mode for this context. For any context where this returns None,
            no brush options should be displayed."""
        mode = context.mode

        if mode == 'PARTICLE':
            # Particle brush settings currently completely do their own thing.
            return None

        from bl_ui.space_toolsystem_common import ToolSelectPanelHelper
        tool = ToolSelectPanelHelper.tool_active_from_context(context)

        if not tool:
            # If there is no active tool, then there can't be an active brush.
            return None

        if not tool.use_brushes:
            return None

        space_data = context.space_data
        tool_settings = context.tool_settings

        if space_data:
            space_type = space_data.type
            if space_type == 'IMAGE_EDITOR':
                return 'PAINT_2D'
            elif space_type in {'VIEW_3D', 'PROPERTIES'}:
                if mode == 'PAINT_TEXTURE':
                    if tool_settings.image_paint:
                        return mode
                    else:
                        return None
                return mode
        return None

    @staticmethod
    def paint_settings(context):
        tool_settings = context.tool_settings

        mode = UnifiedPaintPanel.get_brush_mode(context)

        # 3D paint settings
        if mode == 'SCULPT':
            return tool_settings.sculpt
        elif mode == 'PAINT_VERTEX':
            return tool_settings.vertex_paint
        elif mode == 'PAINT_WEIGHT':
            return tool_settings.weight_paint
        elif mode == 'PAINT_TEXTURE':
            return tool_settings.image_paint
        elif mode == 'PARTICLE':
            return tool_settings.particle_edit
        # 2D paint settings
        elif mode == 'PAINT_2D':
            return tool_settings.image_paint
        elif mode == 'SCULPT_CURVES':
            return tool_settings.curves_sculpt
        # Grease Pencil settings
        elif mode == 'PAINT_GREASE_PENCIL':
            return tool_settings.gpencil_paint
        elif mode == 'SCULPT_GREASE_PENCIL':
            return tool_settings.gpencil_sculpt_paint
        elif mode == 'WEIGHT_GREASE_PENCIL':
            return tool_settings.gpencil_weight_paint
        elif mode == 'VERTEX_GREASE_PENCIL':
            return tool_settings.gpencil_vertex_paint
        return None

    @staticmethod
    def prop_unified(
            layout,
            context,
            brush,
            prop_name,
            unified_paint_settings_override=None,
            unified_name=None,
            pressure_name=None,
            text=None,
            slider=False,
            header=False,
    ):
        """ Generalized way of adding brush options to the UI,
            along with their pen pressure setting and global toggle, if they exist.

            :param unified_paint_settings_override allows a caller to pass in a specific object for usage. Needed for
            some 'brush-like' tools."""
        row = layout.row(align=True)
        # A Curve Patch effect's brush snapshot stamps with the opacity of each curve, which is
        # edited on the curve (and by the Strength ring): its own Strength would silently scale
        # every stamp, so the slider is shown but locked.
        if prop_name == "strength" and brush is not None and brush.is_curve_patch_snapshot:
            row.enabled = False
        if unified_paint_settings_override:
            ups = unified_paint_settings_override
        else:
            paint = UnifiedPaintPanel.paint_settings(context)
            # A non-brush tool (e.g. the sculpt 3D Cursor) has no unified paint settings object;
            # draw the brush property on its own instead of crashing.
            if paint is None:
                row.prop(brush, prop_name, icon='NONE', text=text, slider=slider)
                if pressure_name:
                    row.prop(brush, pressure_name, text="")
                return row
            ups = paint.unified_paint_settings
        prop_owner = brush
        if unified_name and getattr(ups, unified_name):
            prop_owner = ups

        row.prop(prop_owner, prop_name, icon='NONE', text=text, slider=slider)

        if unified_name and not header:
            # NOTE: We don't draw UnifiedPaintSettings in the header to reduce clutter. D5928#136281
            row.prop(ups, unified_name, text="", icon='BRUSHES_ALL')

        if pressure_name:
            row.prop(brush, pressure_name, text="")

        return row

    @staticmethod
    def prop_custom_pressure(
            layout,
            context,
            parent_row,
            brush,
            *,
            pressure_name,
            curve_visibility_name,
            custom_curve_name,
    ):
        paint = UnifiedPaintPanel.paint_settings(context)

        is_active = getattr(paint, curve_visibility_name)
        parent_row.prop(
            paint,
            curve_visibility_name,
            text="",
            icon='DOWNARROW_HLT' if is_active else 'RIGHTARROW',
            emboss=False,
        )
        if is_active:
            subcol = layout.column()
            subcol.active = getattr(brush, pressure_name)
            subcol.template_curve_mapping(brush, custom_curve_name, brush=True, show_presets=True)

    @staticmethod
    def prop_unified_color(parent, context, brush, prop_name, *, text=None):
        paint = UnifiedPaintPanel.paint_settings(context)
        ups = None if paint is None else paint.unified_paint_settings
        prop_owner = ups if ups and ups.use_unified_color else brush
        parent.prop(prop_owner, prop_name, text=text)

    @staticmethod
    def prop_unified_color_picker(parent, context, brush, prop_name, value_slider=True):
        paint = UnifiedPaintPanel.paint_settings(context)
        ups = None if paint is None else paint.unified_paint_settings
        prop_owner = ups if ups and ups.use_unified_color else brush
        parent.template_color_picker(prop_owner, prop_name, value_slider=value_slider)


### Classes to let various paint modes' panels share code, by sub-classing these classes. ###
class BrushPanel(UnifiedPaintPanel):
    @classmethod
    def poll(cls, context):
        return cls.get_brush_mode(context) is not None


class BrushSelectPanel(BrushPanel):
    bl_label = "Brush Asset"

    # Use header preset function to set the title.
    def draw_header_preset(self, context):
        # layout = self.layout  # UNUSED.

        settings = self.paint_settings(context)
        if settings is None:
            return

        brush = settings.brush
        if brush is None:
            return

        if brush.has_unsaved_changes:
            self.bl_label = n_("Brush Asset (Unsaved)")
        else:
            self.bl_label = n_("Brush Asset")

    def draw(self, context):
        layout = self.layout
        settings = self.paint_settings(context)
        if settings is None:
            return

        brush = settings.brush

        row = layout.row()

        col = row.column(align=True)
        BrushAssetShelf.draw_popup_selector(col, context, brush, show_name=False)
        if brush:
            col.prop(brush, "name", text="")

        if brush is None:
            return

        col = row.column()
        col.menu("VIEW3D_MT_brush_context_menu", icon='DOWNARROW_HLT', text="")
        favorite_icon = 'SOLO_ON' if settings.brush_asset_is_favorite else 'SOLO_OFF'
        col.operator("assetshelf.asset_favorite_toggle", text="", icon=favorite_icon)


class ColorPalettePanel(BrushPanel):
    bl_label = "Color Palette"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        if not super().poll(context):
            return False

        settings = cls.paint_settings(context)
        if (brush := settings.brush) is None:
            return False

        if context.space_data.type == 'IMAGE_EDITOR' or context.image_paint_object:
            capabilities = brush.image_paint_capabilities
            return capabilities.has_color

        elif context.vertex_paint_object:
            capabilities = brush.vertex_paint_capabilities
            return capabilities.has_color

        elif context.sculpt_object:
            capabilities = brush.sculpt_capabilities
            return capabilities.has_color
        return False

    def draw(self, context):
        layout = self.layout
        settings = self.paint_settings(context)

        layout.template_ID(settings, "palette", new="palette.new")
        if settings.palette:
            layout.template_palette(settings, "palette", show_empty_message=True, show_sort_buttons=True)


def _image_editor_clone_stamp_tool_active(context):
    """The Clone Stamp tool and the legacy Clone tool share the CLONE brush; panels split by tool."""
    space = context.space_data
    if space is None or space.type != 'IMAGE_EDITOR':
        return False
    if space.mode != 'PAINT':
        return False
    tool = context.workspace.tools.from_space_image_mode('PAINT', create=False)
    return tool is not None and tool.idname == 'builtin_brush.texture_clone'


class ClonePanel(BrushPanel):
    bl_label = "Clone"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        if not super().poll(context):
            return False

        settings = cls.paint_settings(context)

        mode = cls.get_brush_mode(context)
        if mode == 'PAINT_TEXTURE':
            if _image_editor_clone_stamp_tool_active(context):
                return False
            brush = settings.brush
            return brush.image_brush_type == 'CLONE'
        return False

    def draw_header(self, context):
        settings = self.paint_settings(context)
        self.layout.prop(settings, "use_clone_layer", text="")

    def draw(self, context):
        layout = self.layout
        settings = self.paint_settings(context)

        layout.active = settings.use_clone_layer

        ob = context.active_object
        col = layout.column()

        if settings.mode == 'MATERIAL':
            if len(ob.material_slots) > 1:
                col.label(text="Materials")
                col.template_list(
                    "MATERIAL_UL_matslots", "",
                    ob, "material_slots",
                    ob, "active_material_index",
                    rows=2,
                )

            mat = ob.active_material
            if mat:
                col.label(text="Source Clone Slot")
                col.template_list(
                    "TEXTURE_UL_texpaintslots", "",
                    mat, "texture_paint_slots",
                    mat, "paint_clone_slot",
                    rows=2,
                )

        elif settings.mode == 'IMAGE':
            mesh = ob.data

            clone_text = mesh.uv_layer_clone.name if mesh.uv_layer_clone else ""
            col.label(text="Source Clone Image")
            mat = ob.active_material if ob else None
            draw_paint_canvas_row(
                col, settings, "clone_image",
                material=mat, new="image.new", open_op="image.open",
            )
            col.label(text="Source Clone UV Map")
            col.menu("VIEW3D_MT_tools_projectpaint_clone", text=clone_text, translate=False)


class PBRClonePanel(BrushPanel):
    bl_label = "Clone Stamp"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        if not super().poll(context):
            return False
        mode = cls.get_brush_mode(context)
        settings = cls.paint_settings(context)
        if settings is None:
            return False
        brush = getattr(settings, "brush", None)
        if brush is None:
            return False
        if mode == 'PAINT_TEXTURE':
            if not getattr(brush, "image_brush_type", '') == 'CLONE':
                return False
            # In the Image Editor the stamp tool owns this panel; the 3D Viewport keeps the
            # source-based behavior regardless of which CLONE tool selected the brush.
            space = context.space_data
            if space is not None and space.type == 'IMAGE_EDITOR':
                return _image_editor_clone_stamp_tool_active(context)
            return True
        if mode == 'SCULPT':
            return getattr(brush, "sculpt_brush_type", '') == 'CLONE'
        return False

    def draw(self, context):
        layout = self.layout
        settings = self.paint_settings(context)
        col = layout.column(align=True)
        col.prop(settings, "clone_mode", text="Mode")
        col.prop(settings, "clone_blend", text="Blend", expand=True)
        # No "Set Source" button: the source is picked with Shift+LMB on the mesh, which the
        # status bar spells out while the tool is active. A button cannot pick a point anyway.
        col.operator("paint.clone_source_reset", text="Reset Source")


def mask_texture_grid_display_mode(context):
    """Which persisted display mode the Mask grid uses in this editor.

    The Image Editor and the 3D View each keep their own mode, so a panel draws the one that
    belongs to the editor it is in instead of one shared value.
    """
    tool_settings = context.tool_settings
    if getattr(getattr(context, "space_data", None), "type", None) == 'IMAGE_EDITOR':
        return tool_settings.mask_texture_grid_display_image_editor
    return tool_settings.mask_texture_grid_display_view3d


def _slot_row_button(row):
    """A sub-row beside a slot's two-unit drop row, unaligned so it keeps rounded corners."""
    button = row.row(align=False)
    button.scale_y = 2.0
    return button


def _draw_mask_correction(panel, brush):
    """The Mask slot's extended correction, in a collapsible sub-panel.

    Mirrors a channel's Correction Image: the socket menu's switch owns whether the block exists,
    and the header's eye is the block's own Apply Correction switch, so the parameters stay put
    while the effect is toggled. There is no Invert here on purpose: the Mask slot already has
    #Brush.use_mask_texture_invert next to it, and that is the right place for the slot's
    direction.
    """
    correction = brush.mask_correction
    if correction is None:
        return

    header, body = panel.panel("mask_correction", default_closed=True)
    header.use_property_split = False
    header.use_property_decorate = False
    split = header.split(factor=0.7)
    split.label(text="Correction")
    right = split.row(align=True)
    right.alignment = 'RIGHT'
    right.prop(
        correction,
        "enabled",
        text="",
        emboss=False,
        icon='RESTRICT_VIEW_OFF' if correction.enabled else 'RESTRICT_VIEW_ON',
    )
    if not body:
        return

    mask_tex_slot = brush.mask_texture_slot
    texture = mask_tex_slot.texture
    # Keep this in step with the fallbacks in BrushMaskCorrectionSampler::resolve(): when the
    # sampler declines a map, the spatial controls must not look functional.
    spatial_available = (
        texture is not None and texture.type == 'IMAGE' and
        texture.image is not None and
        mask_tex_slot.map_mode != '3D' and
        texture.image.source != 'TILED' and
        texture.node_tree is None and
        texture.extension != 'CHECKER' and
        not texture.use_calculate_alpha and
        (
            not texture.use_interpolation or
            (
                abs(texture.filter_size - 1.0) < 1e-6 and
                texture.extension not in {'CLIP', 'CLIP_CUBE'}
            )
        )
    )

    col = body.column(align=True)
    col.prop(correction, "channel", text="Channel")

    col.separator()
    col.prop(correction, "use_levels", text="Levels", toggle=True)
    if correction.use_levels:
        levels = col.box().column(align=True)
        levels.prop(correction, "levels_in_black", text="Input Black")
        levels.prop(correction, "levels_in_white", text="Input White")
        levels.prop(correction, "levels_gamma", text="Gamma")
        levels.prop(correction, "levels_out_black", text="Output Black")
        levels.prop(correction, "levels_out_white", text="Output White")

    col.separator()
    col.prop(correction, "use_smoothstep", text="Smoothstep", toggle=True)
    if correction.use_smoothstep:
        smoothstep = col.box().column(align=True)
        smoothstep.prop(correction, "smoothstep_min", text="Min")
        smoothstep.prop(correction, "smoothstep_max", text="Max")
        smoothstep.prop(correction, "smoothstep_softness", text="Softness")

    col.separator()
    col.prop(correction, "use_curve", text="Curve", toggle=True)
    if correction.use_curve:
        col.template_curve_mapping(correction, "curve", type='NONE')

    col.separator()
    col.prop(correction, "use_threshold", text="Threshold", toggle=True)
    if correction.use_threshold:
        col.prop(correction, "threshold", text="Threshold")

    col.separator()
    col.prop(correction, "use_posterize", text="Posterize", toggle=True)
    if correction.use_posterize:
        col.prop(correction, "posterize_steps", text="Steps")

    col.separator()
    col.prop(correction, "use_clamp", text="Clamp", toggle=True)
    if correction.use_clamp:
        clamp = col.box().column(align=True)
        clamp.prop(correction, "clamp_min", text="Minimum")
        clamp.prop(correction, "clamp_max", text="Maximum")

    col.separator()
    spatial = col.column(align=True)
    spatial.enabled = spatial_available
    spatial.label(text="Spatial (image masks only)")
    spatial.prop(correction, "use_blur", text="Blur", toggle=True)
    if correction.use_blur:
        blur = spatial.box().column(align=True)
        blur.prop(correction, "blur_shape", text="Shape")
        blur.prop(correction, "blur_radius", text="Radius")

    spatial.prop(correction, "use_sharpen", text="Sharpen", toggle=True)
    if correction.use_sharpen:
        sharpen = spatial.box().column(align=True)
        sharpen.prop(correction, "sharpen_radius", text="Radius")
        sharpen.prop(correction, "sharpen_amount", text="Amount")

    spatial.prop(correction, "use_morph", text="Erode / Dilate", toggle=True)
    if correction.use_morph:
        morph = spatial.box().column(align=True)
        morph.prop(correction, "morph_mode", text="Mode")
        morph.prop(correction, "morph_radius", text="Radius")

    spatial.prop(correction, "use_median", text="Median", toggle=True)
    if correction.use_median:
        spatial.prop(correction, "median_radius", text="Radius")


def draw_mask_texture_panel(layout, context, brush, *, is_popover=False, show_grid=True,
                            show_invert=True, show_correction=True):
    """The Mask slot's texture grid and placement settings.

    Shared by the stock Texture Mask panel and the PBR channels panel. The Mask clips the stroke's
    coverage in every paint mode, and the PBR canvases hide the Texture Mask panel, so both places
    have to offer the same controls or the two panels drift apart.

    With ``show_grid=False`` only the placement settings are drawn. The PBR panel needs them next
    to the slot row, but must not put the image grid there: it competed with the channel rows for
    image drops.

    ``show_correction=False`` leaves the Correction sub-panel out: the PBR panel draws it higher
    up, as its own section, instead of inside Mask Transform Settings.

    ``mask_texture_strength_random`` is deliberately not gated by ``show_invert``: the PBR panel
    draws Invert itself beside the slot row, but the influence random still belongs to this shared
    block so the stock panel never loses it.
    """
    if brush is None:
        return None

    layout.use_property_split = True
    layout.use_property_decorate = False

    mask_tex_slot = brush.mask_texture_slot
    if show_grid:
        col = draw_brush_texture_image_grid(
            layout, mask_tex_slot, mask_texture_grid_display_mode(context), is_popover,
        )
    else:
        col = layout.column()

    # map_mode
    col.row().prop(mask_tex_slot, "mask_map_mode", text="Mask Mapping")

    if mask_tex_slot.map_mode == 'STENCIL':
        if brush.mask_texture and brush.mask_texture.type == 'IMAGE':
            col.operator("brush.stencil_fit_image_aspect").mask = True
        col.operator("brush.stencil_reset_transform").mask = True
        tiling_col = col.column(heading="Tiling", align=True)
        tiling_col.prop(mask_tex_slot, "use_stencil_tile_x", text="X")
        tiling_col.prop(mask_tex_slot, "use_stencil_tile_y", text="Y")

    col.prop(brush, "use_pressure_masking", text="Pressure Masking")
    if show_invert and mask_tex_slot.texture is not None:
        col.prop(brush, "use_mask_texture_invert", text="Invert")
    if mask_tex_slot.texture is not None:
        col.prop(brush, "mask_texture_strength_random", text="Mask Influence Random", slider=True)
    # angle and texture_angle_source
    if mask_tex_slot.has_texture_angle:
        angle_col = col.column()
        angle_col.prop(mask_tex_slot, "angle", text="Angle")
        if mask_tex_slot.has_texture_angle_source:
            angle_col.prop(mask_tex_slot, "use_rake", text="Rake")

            if (brush.brush_capabilities.has_random_texture_angle and
                    mask_tex_slot.has_random_texture_angle):
                angle_col.prop(mask_tex_slot, "use_random", text="Random")
                if mask_tex_slot.use_random:
                    angle_col.prop(mask_tex_slot, "random_angle", text="Random Angle")

    # scale and offset
    col.prop(mask_tex_slot, "offset")
    col.prop(mask_tex_slot, "scale")

    if (brush.mask_texture and brush.mask_texture.type == 'IMAGE' and
            mask_tex_slot.map_mode != 'STENCIL'):
        col.prop(mask_tex_slot, "use_preserve_aspect")

    # The Mask slot mirrors its own coordinates, with per-stamp random flips on top. Drawn into a
    # sub column so the returned column stays the one the placement settings went into. The '3D'
    # mapping samples in object space and takes no flip, so the handles would do nothing there.
    if mask_tex_slot.texture is not None:
        if mask_tex_slot.map_mode != '3D':
            sub = layout.column(heading="Flip", align=True)
            sub.prop(mask_tex_slot, "use_flip_x", text="X")
            sub.prop(mask_tex_slot, "use_flip_y", text="Y")
            sub.prop(mask_tex_slot, "use_random_flip_x", text="Random X")
            sub.prop(mask_tex_slot, "use_random_flip_y", text="Random Y")

    # "Correction Image" for the Mask slot: the switch in the socket menu owns the block, the
    # sub-panel below only draws its parameters and the block's own Apply Correction toggle.
    if show_correction and mask_tex_slot.texture is not None and brush.mask_correction is not None:
        col.separator()
        _draw_mask_correction(col, brush)
    return col


def draw_pbr_mask_slot(layout, context, brush):
    """The Mask slot with its label row, its always-shown slot and the transform sub-panel.

    Same shape as a PBR channel: the label row carries the slot's socket menu and the assigned
    source, the slot row is always drawn (the mask texture is dropped there), and the placement
    settings fold into Mask Transform Settings. The label row opens with the "Mask" checkbox: it
    switches the assigned texture out of the stroke without unlinking it, and greys the slot's
    controls while off so the unused feature reads as such. The overlay opacity and visibility
    live in the Cursor panel, shared with every other brush. Drawn after the channel rows, never
    above them: the channels are what a PBR texture set is dropped on, and a Mask widget placed
    first used to take those drops.
    """
    material_paint = brush.material_paint
    use_mask_texture = material_paint is None or material_paint.use_mask_texture

    label_row = layout.row(align=True)
    label_row.use_property_split = False
    label_row.use_property_decorate = False
    split = label_row.split(factor=0.4, align=True)
    label = split.row(align=True)
    if material_paint is not None:
        label.prop(material_paint, "use_mask_texture", text="Mask")
    else:
        label.label(text="Mask")
    controls = split.row(align=True)
    controls.enabled = use_mask_texture
    controls.context_pointer_set("paint_mask_brush", brush)
    controls.template_node_socket(
        color=(0.32, 0.32, 0.32, 1.0), menu="PAINT_MT_material_paint_mask_socket",
    )
    # Same affordance as a channel header: the assigned source stays reachable, and clicking it
    # opens the image browser for the slot.
    if brush.mask_texture is not None:
        controls.template_ID_browser(
            brush.mask_texture_slot, "texture", compact=True,
            open="brush.texture_image_open", image_filter='PAINT_SOURCE',
            browse_images=True, use_users=False,
        )
    else:
        # An empty slot still needs a visible target beside the socket: the compact preview draws
        # nothing without an ID, so the empty state uses the regular browser field.
        controls.template_ID_browser(
            brush.mask_texture_slot, "texture",
            text="", open="brush.texture_image_open", image_filter='PAINT_SOURCE',
            browse_images=True, use_users=False,
        )

    use_grid = material_paint is not None and material_paint.use_mask_grid_source_picker
    texture = brush.mask_texture_slot.texture
    broken_image_slot = texture is not None and texture.type == 'IMAGE' and texture.image is None

    slot_col = layout.column()
    slot_col.enabled = use_mask_texture

    if use_grid:
        # The grid template draws the slot row itself (browse / open / unlink and its own collapse
        # arrow), exactly like the stock Texture Mask panel, so no second slot row is drawn here.
        draw_brush_texture_image_grid(
            slot_col, brush.mask_texture_slot, mask_texture_grid_display_mode(context),
            is_popover=False,
        )
        if texture is not None:
            # The template owns its row, so the mirror toggle sits right under it.
            slot_col.prop(brush, "use_mask_texture_invert", text="Invert",
                          icon='ARROW_LEFTRIGHT', toggle=True)
    else:
        row = draw_texture_drop_row(slot_col, brush.mask_texture_slot, "texture", "Mask")
        # `template_ID_browser` scales its own row to two units, so match it or the buttons would
        # sit half as tall beside it. Unaligned so they keep their rounded corners.
        if broken_image_slot:
            # A texture without an image cannot be sampled; offer a way to drop the broken slot.
            clear = _slot_row_button(row)
            clear.label(text="", icon='ERROR')
            clear.operator("paint.mask_texture_clear", text="", icon='X')
        if texture is not None:
            # Same icon toggle in the slot's own row as the channels' Source Invert.
            invert = _slot_row_button(row)
            invert.prop(brush, "use_mask_texture_invert", text="", icon='ARROW_LEFTRIGHT',
                        toggle=True)

    if material_paint is not None and paint_mask_target_active(context):
        # Shortcuts to the Mask-target stroke settings (same properties as the PBR Paint panel
        # above); they act on strokes that paint the Mask, not on this clip texture.
        layout.separator()
        layout.prop(material_paint, "mask_source")
        if material_paint.mask_source_has_texture:
            layout.prop(material_paint, "use_mask_source_invert", text="Invert Source")

    # Its own section above Mask Transform Settings, not nested inside it: the correction is a
    # property of the mask's content, while the transform places the texture that feeds it.
    if brush.mask_texture is not None and brush.mask_correction is not None:
        layout.separator()
        _draw_mask_correction(layout, brush)

    transform_col = layout.column()
    transform_col.enabled = use_mask_texture
    header, panel = transform_col.panel("pbr_paint_mask_transform", default_closed=True)
    header.label(text="Mask Transform Settings")
    if panel:
        draw_mask_texture_panel(
            panel, context, brush, show_grid=False, show_invert=False, show_correction=False,
        )


class TextureMaskPanel(BrushPanel):
    bl_label = "Texture Mask"
    bl_options = {'DEFAULT_CLOSED'}

    def draw_header_preset(self, context):
        tool_settings = context.tool_settings
        prop_name = (
            "mask_texture_grid_display_view3d" if context.space_data.type == 'VIEW_3D' else
            "mask_texture_grid_display_image_editor"
        )
        self.layout.prop_menu_enum(tool_settings, prop_name, text="", icon='DOWNARROW_HLT')

    def draw(self, context):
        draw_mask_texture_panel(
            self.layout, context, context.tool_settings.image_paint.brush,
            is_popover=self.is_popover,
        )


def draw_texture_drop_row(layout, data, propname, label):
    """Image Browser row for a Texture pointer property, labelled for the slot it fills.

    Clicking opens the Image Browser popover (images, not textures); picking one assigns it
    wrapped in a new image texture. Dropping an image (Asset Browser, Outliner, file system) on
    the row does the same, and a drop of an existing Texture data-block assigns it directly.
    """
    row = layout.row(align=True)
    row.template_ID_browser(
        data,
        propname,
        open="brush.texture_image_open",
        text=iface_("Drop image: {:s}").format(label),
        image_filter='PAINT_SOURCE',
        browse_images=True,
        # The user count is not actionable here; the row is a paint source picker, not a
        # data-block manager.
        use_users=False,
    )
    return row


def curve_patch_mask_effect_active(context):
    """Whether the Curve Patch tool currently edits a mask item.

    A mask Curve Patch has no stamp texture: the brush's Mask slot is its only texture input, and
    the sampler consumes it as coverage. The Stroke panel hides the texture-source controls for
    that role instead of offering a choice the session ignores.
    """
    settings = getattr(context, "tool_settings", None)
    paint_mode = getattr(settings, "paint_mode", None) if settings is not None else None
    if paint_mode is None or paint_mode.layer_target_mode != 'MASK':
        return False
    ob = getattr(context, "object", None)
    ma = ob.active_material if ob is not None else None
    if ma is None or not ma.is_layered:
        return False
    item = ma.paint_layers.active_mask_item
    return item is not None and item.source == 'CURVE_PATCH'


def draw_curve_patch_brush_drop_row(layout, payload):
    """Brush slot of a Curve Patch effect: the ID browser of the brush it was made from.

    The effect stamps with a private snapshot whose own name means nothing to the user, so the
    browser edits `source_brush`: it shows the name and preview of the brush the snapshot was
    duplicated from, and picking another one in its popover replaces the snapshot with a duplicate
    of that brush. Dropping a brush (Asset Browser, Asset Shelf), the menu next to the browser and
    the property's update all end in the same editor entry (ED_curve_patch_layer_brush_assign),
    which ends a live session and renews the curves. The context pointer marks the row as a drop
    target (CurvePatchLayerBrushDropTarget); it is inherited only by children of the layout it is
    set on, so it is set on the row.
    """
    row = layout.row(align=True)
    row.context_pointer_set("curve_patch_layer_brush", payload)
    row.template_ID_browser(
        payload,
        "source_brush",
        text=iface_("Drop brush: Curve Patch"),
        filter_type="PAINT_IDF_curve_patch_brush",
        # The snapshot is private to the effect: no user count and no rename of a brush the effect
        # does not own, and no unlink (an effect without a snapshot has nothing to stamp with).
        use_users=False,
        use_unlink=False,
        use_rename=False,
    )
    row.menu("PAINT_MT_curve_patch_layer_brush", text="", icon='DOWNARROW_HLT')
    return row


def _draw_curve_patch_pbr_slot_channels(layout, slot):
    """Channel block of a PBR-kind Curve Patch slot: the channel toggles, then an image drop row
    per enabled channel, in the shared material paint display order.

    A PBR set stamps every enabled channel that carries an image; an enabled channel without one
    is skipped by the stamps (its drop row stays, so filling it does not need re-toggling). Each
    drop row publishes the `curve_patch_slot_channel` context pointer, so dropping an image on it
    assigns the image to that channel exactly (see the drop target in interface_drop_image.cc).
    """
    channels = {channel.channel: channel for channel in slot.channels}
    toggles = layout.grid_flow(
        row_major=True, columns=0, even_columns=False, even_rows=False, align=False)
    toggles.use_property_split = False
    toggles.use_property_decorate = False
    for channel_id in _MATERIAL_PAINT_CHANNEL_UI_ORDER:
        col = toggles.column(align=False)
        col.ui_units_x = _MATERIAL_PAINT_CHANNEL_TOGGLE_UI_UNITS_X
        col.prop(
            channels[channel_id],
            "enabled",
            text=_MATERIAL_PAINT_CHANNEL_TOGGLE_LABELS[channel_id],
            toggle=True)
    layout.separator(factor=0.4)
    for channel_id in _MATERIAL_PAINT_CHANNEL_UI_ORDER:
        channel = channels[channel_id]
        if not channel.enabled:
            continue
        row = layout.row(align=True)
        # A context pointer set on a layout is inherited only by its children, so the channel
        # target is published on the row hosting its own drop button.
        row.context_pointer_set("curve_patch_slot_channel", channel)
        draw_texture_drop_row(row, channel, "image", channel.name)


class SCULPT_UL_curve_patch_textures(UIList):
    def draw_item(self, _context, layout, _data, item, _icon, _active_data, _active_propname, _index):
        # Marks the row's buttons as the target of a texture drop: dropping on a row replaces
        # that slot's texture (the list context below appends new slots instead).
        layout.context_pointer_set("curve_patch_texture_slot", item)
        if item.kind in {'PBR', 'MATERIAL'}:
            # A PBR set / material names itself after its first stamped image or the material, so the
            # row reads like what the user dropped; an unfilled one shows the generic label instead.
            layout.label(text=item.name, icon='MATERIAL' if item.kind == 'MATERIAL' else 'OUTLINER_OB_IMAGE')
        elif item.texture:
            layout.prop(item.texture, "name", text="", emboss=False, icon_value=layout.icon(item.texture))
        else:
            layout.label(text="Empty", icon='TEXTURE_DATA')
        layout.prop(item, "weight", text="", emboss=False)


class StrokePanel(BrushPanel):
    bl_label = "Stroke"
    bl_options = {'DEFAULT_CLOSED'}
    bl_ui_units_x = 13

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        mode = self.get_brush_mode(context)
        settings = self.paint_settings(context)
        brush = settings.brush

        col = layout.column()

        col.prop(brush, "stroke_method")
        col.separator()

        if brush.stroke_method == 'CURVE_PATCH' and mode in {'SCULPT', 'PAINT_2D'}:
            tex_slot = brush.texture_slot
            cp = brush.curve_patch
            mask_effect = curve_patch_mask_effect_active(context)
            if mode == 'SCULPT':
                # Curve Patch applies its own relief directly and never reaches the brush
                # implementation, so every supported brush gives the same result. Say so,
                # otherwise the allowlist implies a distinction that does not exist.
                if brush.sculpt_brush_type == 'PAINT':
                    # Which array the patch writes follows the Paint Mode canvas, so naming the
                    # active color attribute unconditionally would be wrong for the other two.
                    canvas_source = context.tool_settings.paint_mode.canvas_source
                    if canvas_source == 'MATERIAL_PAINT':
                        col.label(text="Paints the enabled material channels; direction is ignored")
                    elif canvas_source in {'MATERIAL', 'IMAGE'}:
                        col.label(text="Paints the canvas image; direction is ignored")
                    else:
                        col.label(text="Paints the active color attribute; direction is ignored")
                else:
                    col.label(text="Brush type affects strength, radius and texture only")
            col.row().prop(cp, "stamp_mode", text="Curve Patch", expand=True)
            if cp.stamp_mode == 'STAMPS':
                col.row().prop(cp, "stamp_layout", text="Layout", expand=True)
            col.prop(cp, "use_swap_axis", text="Swap Axis")
            if cp.stamp_mode == 'STAMPS':
                is_points = cp.stamp_layout == 'POINTS'
                # Spacing drives the FILL layout only: Points centers one stamp on every
                # control point, so the value has nothing to act on there.
                row = col.row()
                row.active = not is_points
                row.prop(brush, "spacing", text="Spacing", slider=True)
                col.prop(brush, "jitter", text="Jitter", slider=True)
                # Per-stamp randomization lives in its own collapsed sub-panel: it is a tuning
                # block the user reaches for occasionally, not an everyday stamp setting.
                random_header, random_panel = col.panel(
                    "curve_patch_random_panel", default_closed=True)
                random_header.label(text="Random")
                if random_panel:
                    row = random_panel.row(align=True)
                    row.prop(brush, "size_random", text="Size", slider=True)
                    if is_points:
                        # Per-point radius handles: edit each point's own stamp size.
                        row.prop(cp, "show_point_radius_handles", text="", icon='CON_TRACKTO')
                    row = random_panel.row(align=True)
                    row.prop(brush, "strength_random", text="Strength", slider=True)
                    if is_points:
                        # Per-point strength handles: edit each point's own stamp strength.
                        row.prop(cp, "show_point_strength_handles", text="", icon='SMOOTHCURVE')
                    row = random_panel.row()
                    row.active = not is_points
                    row.prop(cp, "stamp_spacing_random", text="Spacing", slider=True)
                    random_panel.prop(cp, "stamp_flip_x_random", text="Flip X", slider=True)
                    random_panel.prop(cp, "stamp_flip_y_random", text="Flip Y", slider=True)
                    random_panel.prop(tex_slot, "use_random", text="Rotation")
                    if tex_slot.use_random:
                        random_panel.prop(tex_slot, "random_angle", text="Rotation Amount")
                if mode == 'SCULPT':
                    # Stamp Projection (Curve / Planar) is meaningless on a flat 2D canvas: both
                    # degenerate to the same result there.
                    col.row().prop(cp, "stamp_projection", text="Projection", expand=True)
                col.separator()
                if mask_effect:
                    col.label(text="Texture: the brush's Mask slot", icon='MOD_MASK')
                source_row = col.row()
                source_row.active = not mask_effect
                source_row.prop(cp, "stamp_texture_source", text="Textures", expand=True)
                if not mask_effect and cp.stamp_texture_source == 'MULTI':
                    row = col.row()
                    # A context pointer set on a layout is inherited only by its children, so the
                    # list target is published on each layout hosting a drop target: the list
                    # itself, the add/remove buttons and the drop zone below.
                    # Dropping images appends one slot per image (dropping on a row replaces that
                    # slot, see the UIList above).
                    row.context_pointer_set("curve_patch_texture_list", cp)
                    if len(cp.texture_slots) == 0:
                        # An empty UIList draws no rows and has no hook for an empty-state line, so
                        # a list-sized drop zone takes its place until the first slot exists.
                        empty_col = row.column(align=True)
                        empty_col.scale_y = 3.0
                        empty_col.operator(
                            "brush.curve_patch_texture_slot_add",
                            text=iface_("Drop Textures Here"),
                            icon='IMAGE_DATA')
                    else:
                        row.template_list(
                            "SCULPT_UL_curve_patch_textures", "",
                            cp, "texture_slots",
                            cp, "texture_active_index",
                            rows=3,
                        )
                    sub = row.column(align=True)
                    sub.context_pointer_set("curve_patch_texture_list", cp)
                    sub.operator("brush.curve_patch_texture_slot_add", icon='ADD', text="")
                    sub.operator("brush.curve_patch_texture_slot_remove", icon='REMOVE', text="")
                    sub.separator()
                    sub.operator("brush.curve_patch_texture_slot_move", icon='TRIA_UP', text="").type = 'UP'
                    sub.operator("brush.curve_patch_texture_slot_move", icon='TRIA_DOWN', text="").type = 'DOWN'
                    slots = cp.texture_slots
                    if len(slots) > 0:
                        # Once the list has rows, a drop on a row replaces that slot's texture, so
                        # appending needs its own zone: dropping several images here adds one slot
                        # per image, clicking adds one empty slot.
                        add_row = col.row(align=True)
                        add_row.context_pointer_set("curve_patch_texture_list", cp)
                        add_row.operator(
                            "brush.curve_patch_texture_slot_add",
                            text=iface_("Drop Textures to Add"),
                            icon='IMAGE_DATA')
                    index = cp.texture_active_index
                    if 0 <= index < len(slots):
                        active_slot = slots[index]
                        # What this slot stamps: one texture, or a whole per-channel image set
                        # (a PBR set) the brush stores for it.
                        col.row().prop(active_slot, "kind", text="Slot Kind", expand=True)
                        if active_slot.kind == 'TEXTURE':
                            draw_texture_drop_row(col, active_slot, "texture", active_slot.name or "Stamp")
                        elif active_slot.kind == 'MATERIAL':
                            # Live reference to the whole material (a Material can also be dropped
                            # on the slot row): every Principled input is read on each restamp,
                            # plain images directly and node graphs from a cached bake.
                            # The paint-slot browser (same as Source: Material): a drop target for
                            # materials and assets, with copy/paste, Browse and Unlink.
                            col.template_ID_browser(
                                active_slot,
                                "material",
                                text=iface_("Drop material"),
                                use_users=False,
                            )
                            col.prop(active_slot, "bake_size", text="Bake Size")
                        else:
                            _draw_curve_patch_pbr_slot_channels(col, active_slot)
                            # Seed the set from the brush's own PBR Paint channel sources, so an
                            # already-configured brush becomes a stamp set without re-dropping.
                            col.operator(
                                "brush.curve_patch_pbr_slot_from_brush",
                                text="From Brush Channels",
                                icon='UV_DATA')
                        col.prop(active_slot, "weight", text="Weight")
            else:
                source_row = col.row()
                source_row.active = not mask_effect
                source_row.prop(cp, "ribbon_texture_source", text="Textures", expand=True)
                if not mask_effect and cp.ribbon_texture_source == 'MULTI':
                    draw_texture_drop_row(col, cp, "texture_start", "Start")
                    col.prop(cp, "cap_start_length", text="Start Length")
                    draw_texture_drop_row(col, cp, "texture_middle", "Middle")
                    draw_texture_drop_row(col, cp, "texture_end", "End")
                    col.prop(cp, "cap_end_length", text="End Length")
                    col.separator()
                col.row().prop(cp, "length_mode", text="Curve Patch Length", expand=True)
                if cp.length_mode == 'REPEAT':
                    col.prop(cp, "length_repeat", text="Repeats")
                # Ribbon-only: the strip's width follows the per-point radii, so the width
                # transition between control points is shaped here. Stamps mode sizes each
                # stamp from its own point and keeps the strip uniform, so there is nothing
                # to shape there. Opacity is shaped separately, by each point's falloff.
                col.prop(cp, "radius_interp", text="Radius Interpolation")
            falloff_header, falloff_panel = col.panel("curve_patch_falloff_panel", default_closed=True)
            falloff_header.label(text="Falloff")
            if falloff_panel:
                falloff_panel.row().prop(cp, "end_falloff", text="End Falloff", expand=True)
                sub = falloff_panel.row()
                sub.enabled = cp.end_falloff == 'SMOOTH'
                sub.prop(cp, "end_falloff_percent", text="Falloff Length", slider=True)
                start_box = falloff_panel.box()
                start_box.label(text="Falloff Start Point")
                start_box.row().prop(cp, "start_point_shape", text="Shape", expand=True)
                end_box = falloff_panel.box()
                end_box.label(text="Falloff End Point")
                end_box.row().prop(cp, "end_point_shape", text="Shape", expand=True)
            col.separator()

        # The ROLL half only matters when the Roll stroke hands off to a Curve Patch session,
        # which requires "Edit After Stroke". Without that qualifier the option renders dead
        # for every plain Roll stroke.
        # Color brushes are excluded: face sets are derived from displacement magnitude and have no
        # color meaning, and a color patch commits no face-set step. The Erase brush is excluded
        # for the same reason - it writes no displacement at all.
        show_face_set = mode == 'SCULPT' and brush.sculpt_brush_type not in {'PAINT', 'ERASE'} and (
            brush.stroke_method == 'CURVE_PATCH' or
            (brush.stroke_method == 'ROLL' and brush.use_roll_edit_after)
        )
        if show_face_set:
            # An active Face Sets From Texture mode implies Create Face Set on commit: the
            # per-dab texture write is suppressed for the whole Curve Patch anchor phase, so the
            # commit is its only chance. Showing both would be a duplicate.
            if brush.texture_data_mode == 'NONE':
                col.prop(brush.curve_patch, "use_face_set", text="Create Face Set")
                col.separator()

        if brush.stroke_method == 'ANCHORED':
            col.prop(brush, "use_edge_to_edge", text="Edge to Edge")

        if brush.stroke_method == 'AIRBRUSH':
            col.prop(brush, "rate", text="Rate", slider=True)

        if brush.stroke_method == 'SPACE':
            row = col.row(align=True)
            row.prop(brush, "spacing", text="Spacing")
            row.prop(brush, "use_pressure_spacing", toggle=True, text="")

        # Roll rides the spaced-stroke path (it places its dabs by spacing, same as Space), so it
        # edits spacing like Line and Curve do. No pressure toggle: the pressure branch in
        # #paint_space_stroke_spacing only runs for Space.
        if brush.stroke_method in {'LINE', 'CURVE', 'ROLL'}:
            row = col.row(align=True)
            row.prop(brush, "spacing", text="Spacing")

        if mode == 'SCULPT':
            col.row().prop(brush, "use_scene_spacing", text="Spacing Distance", expand=True)

        if mode in {'PAINT_TEXTURE', 'PAINT_2D', 'SCULPT'}:
            if brush.image_paint_capabilities.has_space_attenuation or brush.sculpt_capabilities.has_space_attenuation:
                col.prop(brush, "use_space_attenuation")

        if brush.stroke_method == 'CURVE':
            col.separator()
            col.template_ID(brush, "paint_curve", new="paintcurve.new")
            if brush.paint_curve:
                col.prop(brush.paint_curve, "use_3d_space", text="3D Curve")
                if mode == 'SCULPT':
                    sculpt = context.tool_settings.sculpt
                    if sculpt:
                        col.prop(sculpt, "paint_curve_source_object", text="Source Curve")
                        col.prop(sculpt, "paint_curve_sync_to_source", text="Sync to Source")
                        row = col.row(align=True)
                        row.operator(
                            "paintcurve.from_curve_object",
                            text="Re-import from Source",
                            icon='IMPORT',
                        )
                        row.operator(
                            "paintcurve.to_curve_object",
                            text="Export to Scene Curve",
                            icon='OUTLINER_OB_CURVE',
                        )
                col.operator("paintcurve.clear", text="Clear Curve", icon='X')
            col.operator("paintcurve.draw")
            if brush.paint_curve:
                col.prop(brush.paint_curve, "show_radius_handles", text="Radius Handles")
            col.separator()

        if brush.stroke_method in {'SPACE', 'LINE', 'CURVE'}:
            col.separator()
            row = col.row(align=True)
            col.prop(brush, "dash_ratio", text="Dash Ratio")
            col.prop(brush, "dash_samples", text="Dash Length")

        # The Jitter and Random blocks share one visibility rule so their per-dab variation
        # settings always appear together: in Sculpt only brush types with jitter support get
        # them, other modes show them for every brush.
        show_stroke_jitter = mode != 'SCULPT' or brush.sculpt_capabilities.has_jitter

        # Per-stamp randomization. The Curve Patch stroke draws these same properties in its own
        # Random sub-panel above (as Size / Strength), so they are hidden here to avoid two
        # sliders for one field.
        if brush.stroke_method != 'CURVE_PATCH':
            if show_stroke_jitter:
                col.separator()
                col.label(text="Random")
                col.prop(brush, "size_random", text="Size", slider=True)
                col.prop(brush, "strength_random", text="Strength", slider=True)
                if brush.stroke_method in {'SPACE', 'LINE', 'CURVE', 'ROLL'}:
                    col.prop(brush, "spacing_random", text="Spacing", slider=True)
                # Substance Painter-like Dynamic Strokes seed control: reproducible random
                # patterns per stamp, or a fixed pattern for the whole stroke.
                col.prop(brush, "random_seed_mode", text="Seed Mode")
                if brush.random_seed_mode != 'PER_STROKE':
                    col.prop(brush, "random_seed", text="Seed")

        # Minimum Size / Minimum Strength (Substance Painter-like floors on the pressure response):
        # shown only while the matching pressure toggle drives the parameter. Curve Patch stamps
        # size themselves from their control-point radii instead of the stroke pixel radius, so the
        # floors do not apply there.
        if brush.stroke_method != 'CURVE_PATCH' and (
                brush.use_pressure_size or brush.use_pressure_strength):
            col.separator()
            pressure_min_col = col.column(heading="Pressure Minimum", align=True)
            if brush.use_pressure_size:
                pressure_min_col.prop(brush, "size_min", text="Size", slider=True)
            if brush.use_pressure_strength:
                pressure_min_col.prop(brush, "strength_min", text="Strength", slider=True)

        # Flow buildup for the Image Editor canvas (Substance Painter-like Flow): the sculpt color
        # engine already multiplies every dab by Flow, the 2D canvas opts in via this flag.
        if mode == 'PAINT_2D':
            col.separator()
            col.prop(brush, "use_flow_2d")
            if brush.use_flow_2d:
                col.prop(brush, "flow", text="Flow", slider=True)

        if show_stroke_jitter:
            col.separator()
            row = col.row(align=True)
            if brush.jitter_unit == 'BRUSH':
                row.prop(brush, "jitter", slider=True)
            else:
                row.prop(brush, "jitter_absolute")
            row.prop(brush, "use_pressure_jitter", toggle=True, text="")
            if self.is_popover is False:
                row.prop(
                    settings,
                    "show_jitter_curve",
                    icon='DOWNARROW_HLT' if settings.show_jitter_curve else 'RIGHTARROW',
                    text="",
                    emboss=False,
                )
            # Pen pressure mapping curve for Jitter.
            if settings.show_jitter_curve and self.is_popover is False:
                subcol = col.column()
                subcol.active = brush.use_pressure_jitter
                subcol.template_curve_mapping(brush, "curve_jitter", brush=True, show_presets=True)
            col.row().prop(brush, "jitter_unit", expand=True)
            col.prop(brush, "jitter_axis", text="Axis")

        col.separator()
        UnifiedPaintPanel.prop_unified(
            layout,
            context,
            brush,
            "input_samples",
            unified_name="use_unified_input_samples",
            slider=True,
        )


class SmoothStrokePanel(BrushPanel):
    bl_label = "Stabilize Stroke"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        if not super().poll(context):
            return False
        settings = cls.paint_settings(context)
        brush = settings.brush
        if brush.brush_capabilities.has_smooth_stroke:
            return True
        return False

    def draw_header(self, context):
        settings = self.paint_settings(context)
        brush = settings.brush

        self.layout.use_property_split = False
        self.layout.prop(brush, "use_smooth_stroke", text=self.bl_label if self.is_popover else "")

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        settings = self.paint_settings(context)
        brush = settings.brush

        col = layout.column()
        col.active = brush.use_smooth_stroke
        col.prop(brush, "smooth_stroke_mode", text="Mode")
        col.prop(brush, "smooth_stroke_radius", text="Radius", slider=True)
        col.prop(brush, "smooth_stroke_factor", text="Factor", slider=True)


class FalloffPanel(BrushPanel):
    bl_label = "Falloff"
    bl_options = {'DEFAULT_CLOSED'}

    @classmethod
    def poll(cls, context):
        if not super().poll(context):
            return False
        settings = cls.paint_settings(context)
        if not (settings and settings.brush and settings.brush.curve_distance_falloff):
            return False
        if cls.get_brush_mode(context) == 'SCULPT_CURVES':
            brush = settings.brush
            if brush.curves_sculpt_brush_type in {'ADD', 'DELETE'}:
                return False
        return True

    def draw(self, context):
        layout = self.layout
        settings = self.paint_settings(context)
        mode = self.get_brush_mode(context)
        brush = settings.brush

        if brush is None:
            return

        col = layout.column(align=True)
        if context.region.type == 'TOOL_HEADER':
            col.prop(brush, "curve_distance_falloff_preset", expand=True)
        else:
            row = col.row(align=True)
            col.prop(brush, "curve_distance_falloff_preset", text="")

        if brush.curve_distance_falloff_preset == 'CUSTOM':
            layout.template_curve_mapping(
                brush, "curve_distance_falloff",
                brush=True,
                use_negative_slope=True,
                show_presets=True,
            )
            col = layout.column(align=True)
            row = col.row(align=True)

        show_texture_clip_shape = (
            mode in {'PAINT_2D', 'PAINT_TEXTURE'} or
            (mode == 'SCULPT' and brush.sculpt_brush_type != 'POSE')
        )
        show_falloff_shape = False
        if mode in {'SCULPT', 'PAINT_VERTEX', 'PAINT_WEIGHT'} and brush.sculpt_brush_type != 'POSE':
            show_falloff_shape = True
        if not show_falloff_shape and mode == 'SCULPT_CURVES' and context.space_data.type == 'PROPERTIES':
            show_falloff_shape = True

        if show_texture_clip_shape:
            col.separator()
            row = col.row(align=True)
            row.use_property_split = True
            row.use_property_decorate = False
            row.prop(brush, "texture_clip_shape", expand=True)

        if show_falloff_shape:
            col.separator()
            row = col.row(align=True)
            row.use_property_split = True
            row.use_property_decorate = False
            row.prop(brush, "falloff_shape", expand=True)


class DisplayPanel(BrushPanel):
    bl_label = "Brush Cursor"
    bl_options = {'DEFAULT_CLOSED'}

    def draw_header(self, context):
        settings = self.paint_settings(context)
        if settings and not self.is_popover:
            self.layout.prop(settings, "show_brush", text="")

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False

        mode = self.get_brush_mode(context)
        settings = self.paint_settings(context)
        brush = settings.brush
        tex_slot = brush.texture_slot
        tex_slot_mask = brush.mask_texture_slot

        if self.is_popover:
            row = layout.row(align=True)
            row.use_property_split = False
            row.prop(settings, "show_brush", text="Display Cursor")

        col = layout.column()
        col.active = settings.show_brush

        col.prop(brush, "cursor_color_add", text="Cursor Color")
        if mode == 'SCULPT' and brush.sculpt_capabilities.has_secondary_color:
            col.prop(brush, "cursor_color_subtract", text="Inverse Color")

        col.separator()

        row = col.row(align=True)
        row.active = settings.show_brush
        row.prop(brush, "cursor_overlay_alpha", text="Falloff Opacity")
        row.prop(brush, "use_cursor_overlay_override", toggle=True, text="", icon='BRUSH_DATA')
        row.prop(
            brush, "use_cursor_overlay", text="", toggle=True,
            icon='HIDE_OFF' if brush.use_cursor_overlay else 'HIDE_ON',
        )

        # TODO: These settings are a mess. Both `has_overlay` and the following two blocks should read the
        # appropriate texture depending on the mode, see `BKE_brush_mask_texture_get` vs `BKE_brush_color_texture_get`
        texture_overlay_settings_active = brush.brush_capabilities.has_overlay and settings.show_brush
        if mode in {'PAINT_2D', 'PAINT_TEXTURE', 'PAINT_VERTEX', 'SCULPT'}:
            row = col.row(align=True)
            row.active = texture_overlay_settings_active
            row.prop(brush, "texture_overlay_alpha", text="Texture Opacity")
            row.prop(brush, "use_primary_overlay_override", toggle=True, text="", icon='BRUSH_DATA')
            if tex_slot.map_mode != 'STENCIL':
                row.prop(
                    brush, "use_primary_overlay", text="", toggle=True,
                    icon='HIDE_OFF' if brush.use_primary_overlay else 'HIDE_ON',
                )

        # A PBR brush previews its Mask together with the texture, so Texture Opacity covers both.
        if mode in {'PAINT_TEXTURE', 'PAINT_2D'} and brush.material_paint is None:
            row = col.row(align=True)
            row.active = texture_overlay_settings_active
            row.prop(brush, "mask_overlay_alpha", text="Mask Texture Opacity")
            row.prop(brush, "use_secondary_overlay_override", toggle=True, text="", icon='BRUSH_DATA')
            if tex_slot_mask.map_mode != 'STENCIL':
                row.prop(
                    brush, "use_secondary_overlay", text="", toggle=True,
                    icon='HIDE_OFF' if brush.use_secondary_overlay else 'HIDE_ON',
                )


# Recent / Favorites of the PBR source picker are the brush Texture panel's: same asset shelf,
# same Preferences catalog-memory domain (#image_grid_catalog_memory_domain /
# #IMAGE_TEXTURE_SHELF_IDNAME), so picking a texture in either panel shows up in both.
_MATERIAL_PAINT_GRID_CATALOG_DOMAIN = "image_grid"
_MATERIAL_PAINT_GRID_MEMBERSHIP_SHELF = "VIEW3D_AST_image_texture"

# The catalog filter, unlike Recent / Favorites above, is the channel's own: narrowing the Base
# Color picker to a catalog of albedo maps must not narrow the Normal picker too. One catalog
# memory entry holds both the catalog set and the Recent/Favorites mode, so the two live in
# separate domains. The entry is keyed by (library, domain), so each channel also keeps a
# separate filter per asset library on top of this.
_MATERIAL_PAINT_GRID_CATALOG_FILTER_DOMAIN_PREFIX = "pbr_paint_source:"


def _material_paint_grid_catalog_filter_domain(channel):
    return "{:s}{:s}".format(_MATERIAL_PAINT_GRID_CATALOG_FILTER_DOMAIN_PREFIX, channel.channel)


def _material_paint_source_images(context):
    """Images offerable as a channel source, in the same set the Image Browser's PAINT_SOURCE
    filter shows: auto-created paint canvases are write targets, never sources, and the render
    result / compositing buffers are not data-blocks a paint source can point at (both rejected
    by #image_id_passes_paint_filter). The maps the paint layer stack owns hide the way the
    browsers hide them -- a bake or row result carries no canvas flag to catch it above, and a
    tiled or saved map is not a generated source either -- unless Show Internal Paint Maps is on.
    """
    reveal_internal = context.preferences.experimental.show_paint_layer_internal_maps
    return [
        image for image in bpy.data.images
        if not image.is_paint_canvas
        and (reveal_internal or not image.is_paint_layer_internal_map)
        and image.type not in {'RENDER_RESULT', 'COMPOSITING'}
    ]


class PAINT_GT_mp_source(UIGrid):
    """Inline preview grid picking a material paint channel's source image.

    Listed only for the "Current File" library: local images are not assets, so the asset grid
    cannot show them. A tile hands its identifier (the image name) to the activate operator, which
    reads the channel off the layout context.

    The name is abbreviated because it is spliced into the grid's session id together with the
    region pointer and the grid_id, which together must fit `uiViewStateLink.idname` (64 bytes).
    """
    bl_idname = "PAINT_GT_mp_source"
    bl_activate_operator = "paint.material_channel_source_image_set"

    # Rebuilt once per redraw by get_item_count, which the grid always calls before get_item.
    _images = []

    def get_item_count(self, context, _data, _propname):
        PAINT_GT_mp_source._images = _material_paint_source_images(context)
        return len(PAINT_GT_mp_source._images)

    def get_item(self, _context, data, _propname, index):
        images = PAINT_GT_mp_source._images
        if index >= len(images) or data is None:
            # An empty identifier still occupies the index, keeping the scrollbar in sync.
            return "", "", 0, 0
        image = images[index]
        preview = image.preview_ensure()
        icon = preview.icon_id if preview is not None else 0
        # The channel travels in front of the image name; a tile has no other way to tell the
        # operator which channel it belongs to. Channel identifiers never contain a slash.
        return "{:s}/{:s}".format(data.channel, image.name), image.name, icon, 0


class PAINT_MT_material_paint_channel_socket(Menu):
    bl_label = "Material Paint Channel"

    def draw(self, context):
        layout = self.layout

        # The channel that owns the clicked socket is passed through the layout context by
        # #_material_paint_channel_socket_icon_draw; without it only the generic info is shown.
        channel = getattr(context, "material_paint_channel", None)
        material_paint = channel.id_data.material_paint if channel is not None else None
        if channel is None or material_paint is None:
            layout.label(text="Material Paint Channel", icon='INFO')
            layout.label(text="Painted values feed the material's Principled BSDF inputs.")
            return

        channel_id = channel.channel
        drawn_any = False

        if channel_id == 'BASE_COLOR':
            layout.prop(material_paint, "use_sync_base_color_with_brush", text="Sync with Brush")
            drawn_any = True
        elif channel_id == 'ALPHA':
            # Alpha is an ordinary painted channel now: the stroke mask is the brush's Mask
            # texture (its own panel), not an Alpha image sampling other channels' writes.
            layout.label(text="Use For:")
            col = layout.column(align=True)
            col.prop(material_paint, "use_alpha_map", text="Alpha Map")
            drawn_any = True

        if channel.source_image is not None:
            if drawn_any:
                layout.separator()
            # A popup menu has no label column, so enums are drawn as sub-menus
            # ("Label" > choices) rather than split label/value rows that would drift apart.
            # Tangent Space (Normal channel only) now lives beside the source picker buttons in
            # the panel, #_draw_material_paint_source_texture, once a source image is assigned.
            layout.prop_menu_enum(
                channel.source_image.colorspace_settings, "name", text="Color Space",
            )
            drawn_any = True
            if _material_paint_correction_available(channel, material_paint):
                # The corrections themselves live in the channel's body panel once enabled
                # (#_draw_material_paint_source_correction); the menu only carries the switch,
                # like "Source Picker: Grid" below. A Normal map has no levels or hue to shift.
                layout.prop(channel, "use_correction_image", text="Correction Image")

        # Kept last so it stays in the same spot regardless of which options above it are shown.
        if drawn_any:
            layout.separator()
        layout.prop(channel, "use_grid_source_picker", text="Source Picker: Grid")


class PAINT_MT_material_paint_mask_socket(Menu):
    """Socket popup for the brush's Mask texture slot (#Brush.mask_mtex).

    Mirrors a PBR channel's socket menu: it offers the same per-slot options the Mask panel body
    edits, so the two entry points cannot disagree.
    """

    bl_label = "Mask Texture Slot"

    def draw(self, context):
        layout = self.layout
        layout.use_property_split = False
        layout.use_property_decorate = False

        # The brush is handed over through the layout context by the Mask panel header.
        brush = getattr(context, "paint_mask_brush", None)
        if brush is None:
            layout.label(text="Mask Texture Slot", icon='INFO')
            return
        mask_tex_slot = brush.mask_texture_slot
        # One column keeps every item on its own row: a popup menu has no label column, so the
        # enum is a sub-menu rather than a split label/value pair that would sit off to the side.
        col = layout.column()
        col.prop_menu_enum(mask_tex_slot, "mask_map_mode", text="Mapping")
        col.prop(brush, "use_pressure_masking", text="Pressure Masking")
        if mask_tex_slot.texture is not None or brush.mask_correction is not None:
            # The switch owns the block, like a channel's "Correction Image": the adjustments
            # themselves are drawn in the Mask panel body (#draw_mask_texture_panel), so the popup
            # stays the same compact per-slot menu a PBR channel has. It stays reachable after the
            # texture is unlinked, otherwise an existing block could never be deleted.
            col.separator()
            col.prop(brush, "use_mask_correction_image", text="Correction Image")
        if brush.material_paint is not None:
            col.separator()
            col.prop(brush.material_paint, "use_mask_grid_source_picker",
                     text="Source Picker: Grid")


class PAINT_MT_material_layer_channel_socket(Menu):
    """Socket popup for a layer channel (#MaterialPaintLayerChannel).
    The layer counterpart of #PAINT_MT_material_paint_channel_socket, but the layer has none of
    the brush-side options (Sync with Brush, Alpha Use For, Source Picker): those belong to the
    brush's paint semantics, not to a stack row's stored value. What is left is the channel's
    source image color space and a way to remove the record.
    """

    bl_label = "Paint Layer Channel"

    def draw(self, context):
        layout = self.layout

        # The record and its layer are handed over through the layout context by the layer
        # adapter's `socket_context_set`; without them only the generic info is shown.
        channel = getattr(context, "material_paint_layer_channel", None)
        layer = getattr(context, "material_paint_layer_owner", None)
        if channel is None or layer is None:
            layout.label(text="Paint Layer Channel", icon='INFO')
            layout.label(text="The row's value and source for this channel.")
            return

        drawn_any = False
        if channel.image is not None:
            layout.prop_menu_enum(
                channel.image.colorspace_settings, "name", text="Color Space",
            )
            # What the map stores, next to the color space that decodes it: a glossiness or a
            # specular colour is read as the channel's value everywhere the map is read. A
            # correction's map is read in the channel's own scale, so it has none to choose.
            if channel.channel in {'ROUGHNESS', 'SPECULAR'} and not layer.is_correction:
                layout.prop_menu_enum(channel, "map_encoding", text="Map Encoding")
            drawn_any = True

        # Parity with the old Channels box: remove the record from here. Every channel of a layer
        # removes the same way; the material's global set is what always keeps Base Color.
        if drawn_any:
            layout.separator()
        row = layout.row()
        op = row.operator(
            "material.paint_layer_channel_remove", text="Remove Channel", icon='X')
        op.marker = layer.marker
        op.channel = channel.channel


class PAINT_MT_material_paint_brush_sync(Menu):
    bl_label = "Sync Brush"

    def draw(self, context):
        layout = self.layout
        paint_mode_settings = context.tool_settings.paint_mode

        # Continuous mirroring is a mode; the two entries below are one-shot copies that work
        # whether or not it is on, so they must not change this toggle.
        layout.prop(paint_mode_settings, "use_brush_sync", text="Automatic Sync")
        layout.separator()

        op = layout.operator(
            "paint.material_paint_brush_sync",
            text="Use Image Editor Settings in Sculpt Mode",
            icon='VIEW3D',
        )
        op.direction = 'IMAGE_TO_SCULPT'
        op = layout.operator(
            "paint.material_paint_brush_sync",
            text="Use Sculpt Mode Settings in Image Editor",
            icon='IMAGE',
        )
        op.direction = 'SCULPT_TO_IMAGE'


class VIEW3D_MT_tools_projectpaint_clone(Menu):
    bl_label = "Clone Layer"

    def draw(self, context):
        layout = self.layout

        for i, uv_layer in enumerate(context.active_object.data.uv_layers):
            props = layout.operator("wm.context_set_int", text=uv_layer.name, translate=False)
            props.data_path = "active_object.data.uv_layer_clone_index"
            props.value = i


def brush_settings(layout, context, brush, popover=False):
    """ Draw simple brush settings for Sculpt,
        Texture/Vertex/Weight Paint modes, or skip certain settings for the popover """

    mode = UnifiedPaintPanel.get_brush_mode(context)

    ### Draw simple settings unique to each paint mode. ###
    brush_shared_settings(layout, context, brush, popover)

    # Sculpt Mode #
    if mode == 'SCULPT':
        capabilities = brush.sculpt_capabilities
        sculpt_brush_type = brush.sculpt_brush_type

        # normal_radius_factor
        if capabilities.has_normal_radius:
            layout.prop(brush, "normal_radius_factor", slider=True)

        if capabilities.has_tilt:
            layout.prop(brush, "tilt_strength_factor", slider=True)

        row = layout.row(align=True)
        if capabilities.has_hardness:
            row.prop(brush, "hardness", slider=True)
            if capabilities.has_hardness_pressure:
                row.prop(brush, "invert_hardness_pressure", text="")
                row.prop(brush, "use_hardness_pressure", text="")

        # auto_smooth_factor and use_inverse_smooth_pressure
        if capabilities.has_auto_smooth:
            pressure_name = "use_inverse_smooth_pressure" if capabilities.has_auto_smooth_pressure else None
            UnifiedPaintPanel.prop_unified(
                layout,
                context,
                brush,
                "auto_smooth_factor",
                pressure_name=pressure_name,
                slider=True,
            )

        # topology_rake_factor
        if (
                capabilities.has_topology_rake and
                context.sculpt_object.use_dynamic_topology_sculpting
        ):
            layout.prop(brush, "topology_rake_factor", slider=True)

        # normal_weight
        if capabilities.has_normal_weight:
            layout.prop(brush, "normal_weight", slider=True)

        # crease_pinch_factor
        if capabilities.has_pinch_factor:
            text = iface_("Pinch")
            if sculpt_brush_type in {'BLOB', 'SNAKE_HOOK'}:
                text = iface_("Magnify")
            layout.prop(brush, "crease_pinch_factor", slider=True, text=text, translate=False)

        # rake_factor
        if capabilities.has_rake_factor:
            layout.prop(brush, "rake_factor", slider=True)

        # plane_offset, use_offset_pressure, use_plane_trim, plane_trim
        if capabilities.has_plane_offset:
            layout.separator()
            UnifiedPaintPanel.prop_unified(
                layout,
                context,
                brush,
                "plane_offset",
                pressure_name="use_offset_pressure",
                slider=True,
            )

            if sculpt_brush_type != 'PLANE':
                row = layout.row(heading="Plane Trim")
                row.prop(brush, "use_plane_trim", text="")
                sub = row.row()
                sub.active = brush.use_plane_trim
                sub.prop(brush, "plane_trim", slider=True, text="")

            layout.separator()

        # height
        if capabilities.has_height:
            layout.prop(brush, "height", slider=True, text="Height")
            # The reference surface cannot be stored for Dyntopo, and the persistent base is a
            # reference of its own that takes precedence.
            col = layout.column()
            if brush.use_persistent or (
                    context.sculpt_object and context.sculpt_object.use_dynamic_topology_sculpting
            ):
                col.enabled = False
            col.prop(brush, "use_layer_uniform_depth")

        if capabilities.has_plane_height:
            layout.prop(brush, "plane_height", slider=True, text="Height")

        if capabilities.has_plane_depth:
            layout.prop(brush, "plane_depth", slider=True, text="Depth")

        # use_persistent, set_persistent_base
        if capabilities.has_persistence:
            layout.separator()
            col = layout.column()
            # Persistent base is not supported when Dyntopo is enabled.
            if context.sculpt_object and context.sculpt_object.use_dynamic_topology_sculpting:
                col.enabled = False
            col.prop(brush, "use_persistent")
            col.operator("sculpt.set_persistent_base")
            layout.separator()

        is_erase_mask = paint_mask_target_erase_brush(context, brush)
        if capabilities.has_color or is_erase_mask:
            material_paint = brush.material_paint
            synced_with_material_paint = (
                material_paint is None or material_paint.use_sync_base_color_with_brush
            )
            ups = UnifiedPaintPanel.paint_settings(context).unified_paint_settings
            mask_alpha = _mask_alpha_channel(context, brush)
            if mask_alpha is not None:
                # A mask holds one grayscale value; offering an RGB color here would suggest
                # that a color is written into it.
                _draw_mask_alpha_pair(layout, mask_alpha)
            else:
                row = layout.row(align=True)
                row.active = synced_with_material_paint
                UnifiedPaintPanel.prop_unified_color(row, context, brush, "color", text="")
                UnifiedPaintPanel.prop_unified_color(
                    row, context, brush, "secondary_color", text="")
                row.separator()
                row.operator("paint.brush_colors_flip", icon='FILE_REFRESH', text="", emboss=False)
                row.prop(ups, "use_unified_color", text="", icon='BRUSHES_ALL')
            if not is_erase_mask:
                # Only in Source: Material mode does the PBR brush read the Base Color channel's
                # blend; it takes the Blend Mode slot instead of the brush-level blend, which is
                # not what drives such a stroke.
                base_channel = None
                if material_paint is not None and material_paint.source_mode == 'MATERIAL':
                    base_channel = next(
                        (channel for channel in material_paint.channels
                         if channel.channel == 'BASE_COLOR'), None)
                if base_channel is not None:
                    layout.prop(base_channel, "blend", text="Blend Mode")
                else:
                    layout.prop(brush, "blend", text="Blend Mode")

        # Per sculpt tool options.

        if sculpt_brush_type == 'CLAY_STRIPS':
            row = layout.row()
            row.prop(brush, "tip_roundness")

            row = layout.row()
            row.prop(brush, "tip_scale_x")

        elif sculpt_brush_type == 'ELASTIC_DEFORM':
            layout.separator()
            layout.prop(brush, "elastic_deform_type")
            layout.prop(brush, "elastic_deform_volume_preservation", slider=True)
            layout.separator()

        elif sculpt_brush_type == 'SNAKE_HOOK':
            layout.separator()
            layout.prop(brush, "snake_hook_deform_type")
            layout.separator()

        elif sculpt_brush_type == 'POSE':
            layout.separator()
            layout.prop(brush, "deform_target")
            layout.separator()
            layout.prop(brush, "pose_deform_type")
            layout.prop(brush, "pose_origin_type")
            layout.prop(brush, "pose_offset")
            layout.prop(brush, "pose_smooth_iterations")
            if brush.pose_deform_type == 'ROTATE_TWIST' and brush.pose_origin_type in {'TOPOLOGY', 'FACE_SETS'}:
                layout.prop(brush, "pose_ik_segments")
            if brush.pose_deform_type == 'SCALE_TRANSLATE':
                layout.prop(brush, "use_pose_lock_rotation")
            layout.prop(brush, "use_pose_ik_anchored")
            layout.prop(brush, "use_connected_only")
            layout.prop(brush, "disconnected_distance_max")

            layout.separator()

        elif sculpt_brush_type == 'CLOTH':
            layout.separator()
            layout.prop(brush, "cloth_simulation_area_type")
            if brush.cloth_simulation_area_type != 'GLOBAL':
                layout.prop(brush, "cloth_sim_limit")
                layout.prop(brush, "cloth_sim_falloff")

            if brush.cloth_simulation_area_type == 'LOCAL':
                layout.prop(brush, "use_cloth_pin_simulation_boundary")

            layout.separator()
            layout.prop(brush, "cloth_deform_type")
            layout.prop(brush, "cloth_force_falloff_type")
            layout.separator()
            layout.prop(brush, "cloth_mass")
            layout.prop(brush, "cloth_damping")
            layout.prop(brush, "cloth_constraint_softbody_strength")
            layout.separator()
            layout.prop(brush, "use_cloth_collision")
            layout.separator()

        elif sculpt_brush_type == 'PLANE':
            row = layout.row(align=True)
            row.prop(brush, "area_radius_factor")
            row.prop(brush, "use_pressure_area_radius", text="")
            layout.separator()
            layout.prop(brush, "plane_inversion_mode")
            layout.separator()
            layout.prop(brush, "stabilize_normal")
            layout.prop(brush, "stabilize_plane")

        elif sculpt_brush_type == 'GRAB':
            layout.prop(brush, "use_grab_active_vertex")
            layout.prop(brush, "use_grab_silhouette")

        elif sculpt_brush_type == 'SCENE_PROJECT':
            layout.separator()
            layout.prop(brush, "project_ray_direction_type")
            layout.prop(brush, "minimum_distance")
            layout.prop(brush, "use_bidirectional")

        elif sculpt_brush_type == 'ERASE':
            row = layout.row(align=True)
            row.prop(brush, "flow")
            row.prop(brush, "invert_flow_pressure", text="")
            row.prop(brush, "use_flow_pressure", text="")

        elif sculpt_brush_type == 'PAINT':
            row = layout.row(align=True)
            row.prop(brush, "flow")
            row.prop(brush, "invert_flow_pressure", text="")
            row.prop(brush, "use_flow_pressure", text="")

            row = layout.row(align=True)
            row.prop(brush, "wet_mix")
            row.prop(brush, "invert_wet_mix_pressure", text="")
            row.prop(brush, "use_wet_mix_pressure", text="")

            row = layout.row(align=True)
            row.prop(brush, "wet_persistence")
            row.prop(brush, "invert_wet_persistence_pressure", text="")
            row.prop(brush, "use_wet_persistence_pressure", text="")

            row = layout.row(align=True)
            row.prop(brush, "wet_paint_radius_factor")

            row = layout.row(align=True)
            row.prop(brush, "density")
            row.prop(brush, "invert_density_pressure", text="")
            row.prop(brush, "use_density_pressure", text="")

            row = layout.row()
            row.prop(brush, "tip_roundness")

            row = layout.row()
            row.prop(brush, "tip_scale_x")

        elif sculpt_brush_type == 'SMEAR':
            col = layout.column()
            col.prop(brush, "smear_deform_type")

        elif sculpt_brush_type == 'BOUNDARY':
            layout.prop(brush, "deform_target")
            layout.separator()
            col = layout.column()
            col.prop(brush, "boundary_deform_type")
            col.prop(brush, "boundary_falloff_type")
            col.prop(brush, "boundary_offset")

        elif sculpt_brush_type == 'TOPOLOGY':
            col = layout.column()
            col.prop(brush, "slide_deform_type")

        elif sculpt_brush_type == 'MULTIPLANE_SCRAPE':
            col = layout.column()
            col.prop(brush, "multiplane_scrape_angle")
            col.prop(brush, "use_multiplane_scrape_dynamic")
            col.prop(brush, "show_multiplane_scrape_planes_preview")

        elif sculpt_brush_type == 'SMOOTH':
            col = layout.column()
            col.prop(brush, "smooth_deform_type")
            if brush.smooth_deform_type == 'SURFACE':
                col.prop(brush, "surface_smooth_shape_preservation")
                col.prop(brush, "surface_smooth_current_vertex")
                col.prop(brush, "surface_smooth_iterations")
            col.prop(brush, "use_smooth_preserve_layers")

        elif sculpt_brush_type == 'DISPLACEMENT_SMEAR':
            col = layout.column()
            col.prop(brush, "smear_deform_type")

        elif sculpt_brush_type == 'MASK':
            layout.row().prop(brush, "mask_tool", expand=True)

        # End sculpt_brush_type interface.

    # 3D and 2D Texture Paint Mode.
    elif mode in {'PAINT_TEXTURE', 'PAINT_2D'}:
        capabilities = brush.image_paint_capabilities

        if brush.image_brush_type == 'FILL':
            is_mask_target = paint_mask_target_active(context)
            if brush.color_type == 'COLOR' or is_mask_target:
                draw_image_paint_fill_expand(layout, context, brush)
                if brush.fill_expand == 'PIXELS' and mode == 'PAINT_2D':
                    layout.prop(brush, "fill_threshold", text="Fill Threshold", slider=True)
            if brush.color_type == 'GRADIENT' and not is_mask_target:
                layout.row().prop(brush, "gradient_fill_mode", expand=True)

    elif mode == 'SCULPT_CURVES':
        if brush.curves_sculpt_brush_type == 'ADD':
            layout.prop(brush.curves_sculpt_settings, "add_amount")
            col = layout.column(heading="Interpolate", align=True)
            col.prop(brush.curves_sculpt_settings, "use_length_interpolate", text="Length")
            col.prop(brush.curves_sculpt_settings, "use_radius_interpolate", text="Radius")
            col.prop(brush.curves_sculpt_settings, "use_shape_interpolate", text="Shape")
            col.prop(brush.curves_sculpt_settings, "use_point_count_interpolate", text="Point Count")

            col = layout.column()
            col.active = not brush.curves_sculpt_settings.use_length_interpolate
            col.prop(brush.curves_sculpt_settings, "curve_length", text="Length")

            col = layout.column()
            col.active = not brush.curves_sculpt_settings.use_radius_interpolate
            col.prop(brush.curves_sculpt_settings, "curve_radius", text="Radius")

            col = layout.column()
            col.active = not brush.curves_sculpt_settings.use_point_count_interpolate
            col.prop(brush.curves_sculpt_settings, "points_per_curve", text="Points")

        if brush.curves_sculpt_brush_type == 'DENSITY':
            col = layout.column()
            col.prop(brush.curves_sculpt_settings, "density_add_attempts", text="Count Max")
            col = layout.column(heading="Interpolate", align=True)
            col.prop(brush.curves_sculpt_settings, "use_length_interpolate", text="Length")
            col.prop(brush.curves_sculpt_settings, "use_radius_interpolate", text="Radius")
            col.prop(brush.curves_sculpt_settings, "use_shape_interpolate", text="Shape")
            col.prop(brush.curves_sculpt_settings, "use_point_count_interpolate", text="Point Count")

            col = layout.column()
            col.active = not brush.curves_sculpt_settings.use_length_interpolate
            col.prop(brush.curves_sculpt_settings, "curve_length", text="Length")

            col = layout.column()
            col.active = not brush.curves_sculpt_settings.use_radius_interpolate
            col.prop(brush.curves_sculpt_settings, "curve_radius", text="Radius")

            col = layout.column()
            col.active = not brush.curves_sculpt_settings.use_point_count_interpolate
            col.prop(brush.curves_sculpt_settings, "points_per_curve", text="Points")

        elif brush.curves_sculpt_brush_type == 'GROW_SHRINK':
            layout.prop(brush.curves_sculpt_settings, "use_uniform_scale")
            layout.prop(brush.curves_sculpt_settings, "minimum_length")


# PAINT_OT_material_channel_value_invert is implemented in C
# (source/blender/editors/sculpt_paint/paint_ops.cc) so it can read the channel's value range
# from BKE_paint_material_channel_range, the single source of truth also used by the RNA "value"
# range callback and by the Custom channel's user-defined range.

# Display order for Material Paint toggles and channel panels (independent of DNA enum indices).
# One order serves the material's channel set, a layer row's channel switches and the brush panel.
# Height is listed after Normal, the place the layer stack offers it.
_MATERIAL_PAINT_CHANNEL_UI_ORDER = (
    'BASE_COLOR',
    'METALLIC',
    'ROUGHNESS',
    'NORMAL',
    'HEIGHT',
    'ALPHA',
    'AO',
    'EMISSION',
    'SPECULAR',
    'EMISSION_STRENGTH',
    'TRANSMISSION',
    'SUBSURFACE',
    'COAT',
    'COAT_ROUGHNESS',
    'SHEEN',
    'SPECULAR_TINT',
    'ANISOTROPIC',
)
# Max width per channel toggle (Blender UI units). grid_flow uses this to fit as many buttons
# as possible on each row and wrap the rest; without a fixed cell width every toggle expands to
# the full panel width and stacks vertically.
_MATERIAL_PAINT_CHANNEL_TOGGLE_UI_UNITS_X = 2
_MATERIAL_PAINT_SOCKET_COLOR_FLOAT = (0.63, 0.63, 0.63, 1.0)
_MATERIAL_PAINT_SOCKET_COLOR_VECTOR = (0.39, 0.39, 0.78, 1.0)
_MATERIAL_PAINT_SOCKET_COLOR_RGBA = (0.78, 0.78, 0.16, 1.0)


def _draw_material_paint_channel_toggles(layout, channels, toggle_ids, toggle_labels):
    """Draw channel enable toggles in wrapped rows of fixed-max-width buttons."""
    # align=False keeps each toggle as its own button; align=True would merge neighbors into one bar.
    flow = layout.grid_flow(row_major=True, columns=0, even_columns=False, even_rows=False, align=False)
    flow.use_property_split = False
    flow.use_property_decorate = False
    for channel_id in toggle_ids:
        col = flow.column(align=False)
        col.ui_units_x = _MATERIAL_PAINT_CHANNEL_TOGGLE_UI_UNITS_X
        col.prop(channels[channel_id], "use", text=toggle_labels[channel_id], toggle=True)


_MATERIAL_PAINT_CHANNEL_TOGGLE_LABELS = {
    'BASE_COLOR': "Color",
    'METALLIC': "Metal",
    'ROUGHNESS': "Rough",
    'SPECULAR': "Spec",
    'NORMAL': "Normal",
    'HEIGHT': "Height",
    'ALPHA': "Alpha",
    'AO': "AO",
    'EMISSION': "Emit",
    'CUSTOM': "Custom",
    'EMISSION_STRENGTH': "Emit Str",
    'TRANSMISSION': "Trans",
    'SUBSURFACE': "SSS",
    'COAT': "Coat",
    'COAT_ROUGHNESS': "Coat Rough",
    'SHEEN': "Sheen",
    'SPECULAR_TINT': "Spec Tint",
    'ANISOTROPIC': "Aniso",
}


# The descriptor's per-channel facts, read once from the one table through
# #PaintModeSettings.paint_channel_info (the settings instance is only what Python can always
# reach; the table is global), so this module and the ones importing from it never mirror the
# channel capabilities by hand: a channel added to the descriptor, or one whose supports flags
# change, reaches every list below without a further edit here.
_MATERIAL_PAINT_CHANNEL_SUPPORT = None


def material_paint_channel_support(paint_mode):
    """The descriptor facts of every display channel, as ``{channel_id: (is_color, vertex, image,
    layer)}``.

    The tuple members are the descriptor's ``is_color``, ``supports_vertex_paint``,
    ``supports_image_paint`` and ``supports_layer_paint``. ``paint_mode`` is only the RNA path to
    the table: any ``PaintModeSettings`` answers the same.
    """
    global _MATERIAL_PAINT_CHANNEL_SUPPORT
    if _MATERIAL_PAINT_CHANNEL_SUPPORT is None:
        _MATERIAL_PAINT_CHANNEL_SUPPORT = {
            channel: paint_mode.paint_channel_info(channel)
            for channel in _MATERIAL_PAINT_CHANNEL_UI_ORDER
        }
    return _MATERIAL_PAINT_CHANNEL_SUPPORT


def material_paint_channel_is_color(paint_mode, channel_id):
    """Whether the channel holds a colour rather than data (the descriptor's ``is_color``).

    ``paint_mode`` is only the RNA path to the table: any ``PaintModeSettings`` answers the same.
    """
    return material_paint_channel_support(paint_mode).get(
        channel_id, (False, False, False, False))[0]


def material_paint_color_channels(paint_mode):
    """The channel ids the descriptor table calls colour, as a frozenset."""
    return frozenset(
        channel_id for channel_id in _MATERIAL_PAINT_CHANNEL_UI_ORDER
        if material_paint_channel_is_color(paint_mode, channel_id))


def _material_paint_map_channels(paint_mode):
    """Channel ids that can own a Principled paint map on the Material (image) canvas.

    The descriptor's ``supports_image_paint`` set: Height, AO and Custom have no Principled socket,
    so they are excluded (see #material_paint_missing_map_channels) until their flag flips in the
    one table.
    """
    return frozenset(
        channel_id for channel_id, (_is_color, _vertex, image, _layer)
        in material_paint_channel_support(paint_mode).items() if image)


def _material_paint_layer_channels(paint_mode):
    """Channel ids a Stack Layers material paints into its own row maps.

    The descriptor's ``supports_layer_paint`` set: rows without a Principled backend whose map the
    row owns, so a stroke can write them there. They join the Material (image) canvas only when
    the active material is layered; never the vertex canvas.
    """
    return frozenset(
        channel_id for channel_id, (_is_color, _vertex, _image, layer)
        in material_paint_channel_support(paint_mode).items() if layer)


def _material_paint_vertex_channels(paint_mode):
    """Channel ids the PAINT_CANVAS_SOURCE_MATERIAL_PAINT (vertex color) canvas can store.

    The descriptor's ``supports_vertex_paint`` set: one float (or color) per vertex has no
    meaningful representation for a texture-map-only channel. CUSTOM is vertex-only and is handled
    separately via the ``show_custom`` argument, not here (it is not in the display order).
    """
    return frozenset(
        channel_id for channel_id, (_is_color, vertex, _image, _layer)
        in material_paint_channel_support(paint_mode).items() if vertex)


def _material_paint_canvas_channels(show_custom, paint_mode, *, active_channels=None):
    """The channels a PBR Paint canvas can store, in display order.

    ``show_custom`` selects the PAINT_CANVAS_SOURCE_MATERIAL_PAINT (vertex color) canvas, whose
    per-vertex storage cannot hold a texture-map-only channel (#_material_paint_vertex_channels);
    the Material (image) canvas is limited to #_material_paint_map_channels, the channels with a
    Principled paint map. Height and AO have no Principled socket, so neither is in that set, and a
    plain material's brush never paints either (a layer row's own Height and AO maps are edited
    through the stack); Height has no per-vertex storage either, while AO keeps one.

    ``active_channels`` (#material_paint_layered_active_channels) is set only for a Stack Layers
    material. Its row owns the channel maps, so the Material (image) canvas also paints the layer
    channels (#_material_paint_layer_channels, the descriptor's ``supports_layer_paint`` set; never
    the vertex canvas), and the result is narrowed to the material's Active Channels: a channel the
    set leaves out has no layer record to paint into, so it is dropped even while the canvas could
    store it.
    """
    if show_custom:
        supported = _material_paint_vertex_channels(paint_mode)
    else:
        supported = _material_paint_map_channels(paint_mode)
        if active_channels is not None:
            supported = supported | _material_paint_layer_channels(paint_mode)
    return [
        channel_id for channel_id in _MATERIAL_PAINT_CHANNEL_UI_ORDER
        if channel_id in supported and
        (active_channels is None or channel_id in active_channels)
        ]


def material_paint_layered_active_channels(context):
    """The Active Channel ids of the context's active Stack Layers material, or ``None``.

    ``None`` when the active object's active material is not layered, so nothing narrows the
    channel lists. Otherwise the ids of the material's global paint channel set - the Active
    Channels the Layer Material Settings keep and the New Layered Material dialog starts a stack
    from. A stroke can only write channels the set names: outside it the stack owns no record, no
    map and no generated wiring, so the PBR Paint UI offers nothing there (the same rule
    #BKE_paint_layers_channel_clamp_to_set applies to cursors that must not rest on a channel the
    material leaves out). Custom stays outside this filter: it is not part of the Active Channels
    UI and binds a vertex attribute on its own, independent of the stack.
    """
    ob = getattr(context, "active_object", None)
    material = getattr(ob, "active_material", None) if ob is not None else None
    if material is None or not material.is_layered:
        return None
    return frozenset(
        channel_id
        for channel_id in _MATERIAL_PAINT_CHANNEL_UI_ORDER
        if material.paint_layers_channel_in_set(channel=channel_id)
    )


def _material_paint_toggle_ids(paint, show_custom, paint_mode, *, active_channels=None):
    """Return ``(visible, toggle_ids)``: the visible channel set and the channels offered as toggles.

    The offered channels are the ones the canvas can store (#_material_paint_canvas_channels).
    ``show_custom`` also draws the vertex-only Custom channel, which has no entry in the display
    order.

    ``active_channels`` (#material_paint_layered_active_channels) marks a Stack Layers material and
    narrows both results to its Active Channels: a channel the set leaves out owns no layer record,
    so its visibility bit alone must not resurrect it - ``visible`` is intersected with the set,
    which keeps the per-channel value rows of the PBR Paint panel from drawing it as well. Custom
    is spared: it is not part of the Active Channels UI and binds a vertex attribute on its own.
    """
    channel_ids = _material_paint_canvas_channels(
        show_custom, paint_mode, active_channels=active_channels)
    # Falling back to every channel keeps the list usable if the panel is drawn for a mode without
    # its own visibility set; the paint helpers still gate what a stroke writes.
    visible = set(paint.visible_material_channels) if paint is not None else set(channel_ids)
    if active_channels is not None:
        visible &= active_channels
    toggle_ids = [channel_id for channel_id in channel_ids if channel_id in visible]
    if show_custom:
        toggle_ids.append('CUSTOM')
    return visible, toggle_ids


def draw_material_paint_channel_toggles(layout, brush, paint, paint_mode, *,
                                        show_custom, active_channels=None):
    """Draw only the channel enable toggles of the PBR Paint UI (one or more channels).

    For tools that write into the brush's material channels without being a brush themselves,
    such as the Sculpt Color Gradient tool. ``active_channels``
    (#material_paint_layered_active_channels) marks a Stack Layers active material: the toggles
    narrow to its Active Channels and its Material canvas also offers the layer channels
    (Height and AO, see #_material_paint_layer_channels).
    """
    material_paint = brush.material_paint if brush is not None else None
    if material_paint is None:
        return
    channels = {channel.channel: channel for channel in material_paint.channels}
    _visible, toggle_ids = _material_paint_toggle_ids(
        paint, show_custom, paint_mode, active_channels=active_channels)
    _draw_material_paint_channel_toggles(
        layout, channels, toggle_ids, _MATERIAL_PAINT_CHANNEL_TOGGLE_LABELS,
    )


# The channels the tools' colour ramp drives; every other scalar channel can paint through its
# own value ramp instead. Normal is neither: a ramp cannot drive a packed tangent. The set itself
# is #material_paint_color_channels, read from the descriptor rather than mirrored by hand.
# Width the gizmo-ramp eye adds to a channel toggle's cell (Blender UI units): the eye sits right
# before the toggle inside the same cell.
_GRADIENT_TOOL_CHANNEL_EYE_UI_UNITS_X = 1.3


def _gradient_tool_channel_rows(layout, channels, toggle_ids, ramps, paint_mode):
    """Draw one row per visible channel: the gizmo-ramp eye, then the enable toggle."""
    flow = layout.grid_flow(
        row_major=True, columns=0, even_columns=False, even_rows=False, align=False)
    flow.use_property_split = False
    flow.use_property_decorate = False
    for channel_id in toggle_ids:
        channel = channels.get(channel_id)
        if channel is None:
            continue
        record = ramps.get(channel_id)
        has_ramp = channel_id in material_paint_color_channels(paint_mode) or (
            channel_id != 'NORMAL' and record is not None and record.ramp is not None)
        col = flow.column(align=False)
        col.ui_units_x = (_MATERIAL_PAINT_CHANNEL_TOGGLE_UI_UNITS_X +
                          _GRADIENT_TOOL_CHANNEL_EYE_UI_UNITS_X)
        row = col.row(align=True)
        if channel_id != 'NORMAL':
            # The eye is always in the layout, even before a channel has a value ramp: it is
            # disabled while there is no ramp to show (the Gradient Layer's list does the same).
            gizmo_shown = has_ramp and paint_mode.gradient_gizmo_channel == channel_id
            eye_row = row.row(align=True)
            eye_row.enabled = has_ramp
            eye = eye_row.operator(
                "paint.gradient_tool_gizmo_channel_set",
                text="",
                icon='HIDE_OFF' if gizmo_shown else 'HIDE_ON',
            )
            eye.channel = channel_id
        else:
            # Normal has no ramp at all; keep its switch in line with the rest.
            row.label(text="", icon='BLANK1')
        row.prop(channel, "use", text=_MATERIAL_PAINT_CHANNEL_TOGGLE_LABELS[channel_id], toggle=True)


def _gradient_tool_channel_panels(layout, channels, toggle_ids, ramps, paint_mode,
                                  color_ramp_owner, color_ramp_prop):
    """Draw a subpanel per enabled channel: its colour ramp or its own value ramp."""
    channel_col = layout.column(align=False)
    first = True
    for channel_id in toggle_ids:
        channel = channels.get(channel_id)
        if channel is None or not channel.use:
            continue
        if not first:
            channel_col.separator()
        first = False
        header, panel = channel_col.panel(
            "gradient_tool_{:s}".format(channel_id.lower()),
            default_closed=False,
        )
        header.label(text=_MATERIAL_PAINT_CHANNEL_TOGGLE_LABELS[channel_id])
        if not panel:
            continue
        if channel_id in material_paint_color_channels(paint_mode):
            panel.template_color_ramp(color_ramp_owner, color_ramp_prop, expand=True)
            continue
        record = ramps.get(channel_id)
        if record is not None and record.ramp is not None:
            # Value mode keeps Interpolation and the tools menu (Flip, Distribute, Eyedropper,
            # Reset) and only swaps the active stop's colour picker for the value slider.
            panel.template_color_ramp(record, "ramp", expand=True, value=True)
        elif channel_id == 'NORMAL':
            # No ramp can drive a packed tangent (the Gradient Layer hides Normal from its
            # generator list for the same reason); the map is painted as the brush paints it.
            panel.label(text="Normal cannot be driven by a ramp", icon='INFO')
        else:
            panel.operator(
                "paint.gradient_tool_value_ramp_add",
                icon='ADD',
                text="Add Value Ramp",
            ).channel = channel_id
    if first:
        layout.label(text="No enabled channels", icon='INFO')


def draw_gradient_tool_channels(layout, context, brush, paint, *, show_custom,
                                color_ramp_owner, color_ramp_prop):
    """The gradient tools' channel selector, in the Gradient Layer's channel list look.

    One row per visible channel: the gizmo-ramp eye sits right before the enable toggle, so the
    row reads "what the gizmos show" and "what the tool paints" side by side. The eye is disabled
    while the channel has no ramp to show (a scalar channel gets one through the Add button in its
    subpanel); Normal has no ramp at all. Every enabled channel then gets its own subpanel: a
    colour channel shows the tools' colour ramp, a scalar channel its own grey value ramp.

    A Stack Layers active material narrows the rows to its Active Channels
    (#material_paint_layered_active_channels), like every other PBR Paint channel list.
    """
    paint_mode = context.tool_settings.paint_mode
    material_paint = brush.material_paint if brush is not None else None
    if material_paint is None:
        return
    channels = {channel.channel: channel for channel in material_paint.channels}
    _visible, toggle_ids = _material_paint_toggle_ids(
        paint, show_custom, paint_mode,
        active_channels=material_paint_layered_active_channels(context))
    ramps = {record.channel: record for record in paint_mode.gradient_value_ramps}

    _gradient_tool_channel_rows(layout, channels, toggle_ids, ramps, paint_mode)
    _gradient_tool_channel_panels(
        layout, channels, toggle_ids, ramps, paint_mode, color_ramp_owner, color_ramp_prop)


def _material_paint_channel_socket_color(channel_id):
    """Socket color matching Principled BSDF socket colors."""
    if channel_id in ('BASE_COLOR', 'EMISSION', 'SPECULAR_TINT'):
        return _MATERIAL_PAINT_SOCKET_COLOR_RGBA
    if channel_id == 'NORMAL':
        return _MATERIAL_PAINT_SOCKET_COLOR_VECTOR
    # Metallic / Roughness / Specular / Height / Alpha / AO / Custom — float sockets.
    return _MATERIAL_PAINT_SOCKET_COLOR_FLOAT


def _material_paint_channel_socket_icon_draw(layout, channel_id, channel, menu=None,
                                             context_set=None):
    """Colored socket button matching the Principled BSDF socket for this channel.

    Routed through ``menu=`` (instead of the plain, background-less socket) so the button is
    drawn as a real node-link socket: a menu button carrying #BUT_NODE_LINK, which gets the
    normal button background/border merged with the adjacent value field. A background-less
    socket here would leave light-colored swatches (e.g. white Base Color) with no visible
    border against the panel background.

    The channel is handed to the popup menu through the layout context so it can offer the
    channel's source-image color space and its per-channel paint options. \a context_set carries
    any further pointers a specific menu needs (the layer menu also wants the owning layer); it is
    empty for a channel with no menu, so the plain socket is drawn.
    """
    socket = layout.row(align=True)
    socket.context_pointer_set("material_paint_channel", channel)
    for name, value in (context_set or ()):
        socket.context_pointer_set(name, value)
    if menu:
        socket.template_node_socket(
            color=_material_paint_channel_socket_color(channel_id),
            menu=menu,
        )
    else:
        socket.template_node_socket(color=_material_paint_channel_socket_color(channel_id))


def _material_paint_channel_color_eyedropper_path(context, data, prop):
    """RNA path string for ``ui.eyedropper_color.prop_data_path``, resolved from context.

    Built from the *actual* property location (``data.path_from_id(prop)``, relative to the
    owning Brush ID) rather than a hardcoded channel-index table, so it stays correct if
    material paint channels are ever added, removed, or reordered.
    """
    settings = UnifiedPaintPanel.paint_settings(context)
    brush = getattr(settings, "brush", None) if settings else None
    if brush is None or brush.material_paint is None:
        return None
    return "{:s}.brush.{:s}".format(settings.path_from_id(), data.path_from_id(prop))


def _material_paint_channel_color_eyedropper_draw(layout, context, data, prop):
    path = _material_paint_channel_color_eyedropper_path(context, data, prop)
    if path is None:
        return
    eye = layout.operator("ui.eyedropper_color", text="", icon='EYEDROPPER')
    eye.prop_data_path = path


def brush_color_eyedropper_draw(layout, context):
    """Draw a scene color picker for the active paint brush color.

    Writes into the same color the brush context menu edits (unified or per-brush), so in PBR
    paint the sampled value propagates to the material's Base Color like the manual field does.
    """
    settings = UnifiedPaintPanel.paint_settings(context)
    if settings is None:
        return
    ups = settings.unified_paint_settings
    sub = "unified_paint_settings" if ups.use_unified_color else "brush"
    eye = layout.operator("ui.eyedropper_color", text="", icon='EYEDROPPER')
    eye.prop_data_path = "{:s}.{:s}.color".format(settings.path_from_id(), sub)


def _material_paint_channel_source_draw(layout, _context, channel):
    """Draw the assigned source as a small preview plus its name.

    A channel with a source no longer paints its fixed value, so the header shows what replaced
    it instead of a color field or slider that cannot be used. Returns True when a source was
    drawn.
    """
    if channel.source_image is not None:
        # Compact browser button: preview and name in a field, opens the Image Browser on click
        # and shows the full preview on hover.
        layout.template_ID_browser(
            channel, "source_image", compact=True, image_filter='PAINT_SOURCE'
        )
        return True
    texture = channel.source_texture_slot.texture
    if texture is not None:
        # A procedural texture has no image to browse for; `icon()` returns its preview.
        layout.label(text=texture.name, icon_value=layout.icon(texture))
        return True
    return False


def _material_paint_channel_has_source(channel):
    """True when a source image or any assigned texture (including procedural) drives the channel."""
    return channel.source_image is not None or channel.source_texture_slot.texture is not None


def _material_paint_channel_source_active(channel, *, source_enabled):
    """True when something other than the channel's own fixed value drives it while painting.

    In Material mode the per-channel slots are ignored, so what matters is whether the source
    material resolves the channel at all. 'BAKED' counts only once a bake has landed, which the
    panel cannot know, so it is treated as driven: reporting the value slider as live would be
    wrong for the far more common case where the bake is ready.
    """
    if source_enabled:
        return _material_paint_channel_has_source(channel)
    return channel.material_source_resolution in {'CONSTANT', 'IMAGE', 'BAKED'}


class MaterialPaintChannelView:
    """One channel of a brush (#BrushMaterialPaintChannel) or a layer
    (#MaterialPaintLayerChannel), exposed under the property names the shared channel widget reads.

    The widget branches on the channel id (Base Color / Normal / scalar / ...), never on the owning
    type: an adapter supplies where the color, scalar, toggle and image live, and how the source row
    is drawn. A brush and a layer therefore share one draw path.
    """

    def __init__(
        self,
        channel,
        channel_id,
        name,
        *,
        use,
        color=None,
        scalar=None,
        scalar_index=None,
        value_panel=None,
        image=None,
        blend=None,
        socket_menu=None,
        socket_context_set=(),
        source_draw=None,
        source_preview=None,
        source_has=None,
        source_active=None,
        invert_channel=None,
        invert_marker=None,
        eyedropper=False,
        eyedropper_path=None,
    ):
        self.channel = channel
        self.channel_id = channel_id
        self.name = name
        #: (data, propname) of the enable toggle.
        self.use = use
        #: (data, propname) of a color channel's color, else None.
        self.color = color
        #: (data, propname) of a scalar channel's numeric value, else None.
        self.scalar = scalar
        #: Array index for the scalar value (brush `value`), or None for a plain float.
        self.scalar_index = scalar_index
        #: Popover panel idname the scalar channel's value swatch opens, else None.
        self.value_panel = value_panel
        #: (data, propname) of the source image, else None.
        self.image = image
        #: (data, propname) of the channel's own blend, else None.
        self.blend = blend
        #: Popup menu idname for the socket button, or None.
        self.socket_menu = socket_menu
        #: Extra (name, value) pointers the socket menu needs beyond the channel itself. The value
        #: swatch publishes the same ones, so its popover edits the record the panel drew.
        self.socket_context_set = socket_context_set
        #: callable(panel, context, enabled) drawing the source row, or None.
        self.source_draw = source_draw
        #: callable(layout, context) drawing the compact source preview in the header, or None.
        self.source_preview = source_preview
        #: callable() -> bool, whether a source is assigned.
        self.source_has = source_has
        #: callable(source_enabled) -> bool, whether a source drives the channel.
        self.source_active = source_active
        #: Channel id string for the value-invert operator, or None when the owner has none.
        self.invert_channel = invert_channel
        #: UUID marker of the stack layer the invert operator acts on, or None for the brush.
        self.invert_marker = invert_marker
        #: Whether the color field offers the eyedropper (brush only; its path resolves via the
        #: active paint brush, which a layer channel is not).
        self.eyedropper = eyedropper
        #: Full context path of the color the eyedropper writes (an owner that is not the active
        #: brush, e.g. a layer channel), or None to use the brush path.
        self.eyedropper_path = eyedropper_path


def _draw_channel_subpanel_header(
    header,
    context,
    view,
    *,
    value_active=True,
    color_picker_after_socket=False,
):
    """Panel header: label | socket button | optional value/color field (Principled-style split).

    A scalar channel shows its value as a gradient swatch opening the value popover (the slider and
    the palette) followed by the numeric slider. Once a source image or texture drives the channel,
    the value/color field is replaced by that source's preview and name: the field itself is
    unusable in that state.
    """
    header.use_property_split = True
    header.use_property_decorate = False
    row = header.row(align=True)
    # Match UI_ITEM_PROP_SEP_DIVIDE (0.4) used by property split labels in the Properties editor.
    split = row.split(factor=0.4, align=True)
    split.label(text=view.name)
    if view.color is not None and color_picker_after_socket:
        # Color channels: socket + color strip merged; eyedropper fused to color strip.
        controls = split.row(align=True)
        _material_paint_channel_socket_icon_draw(controls, view.channel_id, view.channel,
                                                 menu=view.socket_menu,
                                                 context_set=view.socket_context_set)
        if view.source_preview is not None and view.source_has is not None and view.source_has():
            view.source_preview(controls, context)
            return
        value_controls = controls.row(align=True)
        value_controls.active = value_active
        data, prop = view.color
        value_controls.prop(data, prop, text="")
        if view.eyedropper_path:
            eye = value_controls.operator("ui.eyedropper_color", text="", icon='EYEDROPPER')
            eye.prop_data_path = view.eyedropper_path
        elif view.eyedropper:
            _material_paint_channel_color_eyedropper_draw(value_controls, context, data, prop)
    else:
        value_row = split.row(align=True)
        _material_paint_channel_socket_icon_draw(value_row, view.channel_id, view.channel,
                                                 menu=view.socket_menu,
                                                 context_set=view.socket_context_set)
        if view.source_preview is not None and view.source_has is not None and view.source_has():
            view.source_preview(value_row, context)
            return
        if view.scalar is not None:
            controls = value_row.row(align=True)
            controls.active = value_active
            if view.value_panel is not None:
                # The swatch shows the value's gradient color (derived from the scalar itself by
                # #widget_value_swatch) and opens the value popover; editing stays in the popover
                # and the slider beside it.
                data, prop = view.scalar
                # The popover cannot see the swatch it was opened from, and an owner that is not
                # the active one (a pinned material, a layer that is not the active row) would be
                # resolved to the wrong record. Publish the row identity the socket menu already
                # gets from \a view (#MaterialPaintChannelView.socket_context_set); the popover
                # inherits it through the button's context (see #_layer_value_record_resolve).
                for name, value in view.socket_context_set:
                    controls.context_pointer_set(name, value)
                controls.template_material_paint_value_swatch(
                    data, prop, index=view.scalar_index or 0, panel=view.value_panel)
            data, prop = view.scalar
            kwargs = {"text": "", "slider": True}
            if view.scalar_index is not None:
                kwargs["index"] = view.scalar_index
            controls.prop(data, prop, **kwargs)


def _draw_channel_panel(layout, context, view, *, source_enabled=True):
    """One channel's collapsible panel: header (socket + value) and body (source, value, extras).

    Dispatches on the channel id only; every owner-specific property comes from \a view.
    """
    is_scalar = view.scalar is not None
    is_color = view.color is not None
    panel_id = "material_paint_value_%s" % view.channel_id.lower()
    header, panel = layout.panel(panel_id, default_closed=False)

    if view.source_active is not None:
        has_source = view.source_active(source_enabled)
    else:
        has_source = False

    if is_color:
        _draw_channel_subpanel_header(
            header,
            context,
            view,
            color_picker_after_socket=True,
            value_active=not has_source,
        )
    else:
        _draw_channel_subpanel_header(
            header,
            context,
            view,
            value_active=not has_source,
        )
    if not panel:
        return

    if is_color:
        # Base Color is the only color channel with its own blend; Normal and Emission have none.
        if view.blend is not None:
            panel.use_property_split = False
        panel.separator()
        if view.blend is not None:
            data, prop = view.blend
            row = panel.row(align=True)
            row.prop(data, prop, text="Blend")
            panel.separator()
        if view.source_draw is not None:
            view.source_draw(panel, context, source_enabled)
            # Base Color and Normal keep a separator under their Drop image slot; the other
            # channels read right with the slot and their value widget stacked tight.
            if view.channel_id in {'BASE_COLOR', 'NORMAL'}:
                panel.separator()
        return

    panel.separator()
    if view.source_draw is not None:
        view.source_draw(panel, context, source_enabled)
    if not has_source and is_scalar:
        data, prop = view.scalar
        row = panel.row(align=True)
        row.template_material_paint_value_slider(data, prop, index=0)
        if view.invert_channel is not None:
            op = row.operator(
                "paint.material_channel_value_invert", text="", icon='ARROW_LEFTRIGHT',
            )
            op.channel = view.invert_channel
            if view.invert_marker:
                op.marker = view.invert_marker
    panel.separator()


# Value-swatch popover panels per scalar channel (#PAINT_PT_material_value_*, generated below).
#
# One table is the single source of truth: which record owner a popover edits, the channel it picks
# the record by, its title and the record's scalar property. The panel classes (see
# #_material_value_popover_class) and the per-owner lookups the channel views read are both built
# from it, so an idname cannot be spelled one way by a panel and another way by the map pointing at
# it -- a typo there only disabled the swatch, silently. A channel outside the table keeps a plain
# slider: Height has no UI row yet, so it never needs one.
_MATERIAL_VALUE_POPOVER_TABLE = (
    # owner, channel id, label, value property
    ('brush', 'METALLIC', "Metallic Value", 'value'),
    ('brush', 'ROUGHNESS', "Roughness Value", 'value'),
    ('brush', 'ALPHA', "Alpha Value", 'value'),
    ('brush', 'AO', "AO Value", 'value'),
    ('brush', 'SPECULAR', "Specular Value", 'value'),
    ('brush', 'EMISSION_STRENGTH', "Emission Strength Value", 'value'),
    ('brush', 'TRANSMISSION', "Transmission Value", 'value'),
    ('brush', 'SUBSURFACE', "Subsurface Value", 'value'),
    ('brush', 'COAT', "Coat Value", 'value'),
    ('brush', 'COAT_ROUGHNESS', "Coat Roughness Value", 'value'),
    ('brush', 'SHEEN', "Sheen Value", 'value'),
    ('brush', 'ANISOTROPIC', "Anisotropic Value", 'value'),
    ('brush', 'CUSTOM', "Custom Value", 'value'),
    ('layer', 'METALLIC', "Metallic Value", 'value_scalar'),
    ('layer', 'ROUGHNESS', "Roughness Value", 'value_scalar'),
    ('layer', 'ALPHA', "Alpha Value", 'value_scalar'),
    ('layer', 'AO', "AO Value", 'value_scalar'),
    ('layer', 'SPECULAR', "Specular Value", 'value_scalar'),
    ('layer', 'EMISSION_STRENGTH', "Emission Strength Value", 'value_scalar'),
    ('layer', 'TRANSMISSION', "Transmission Value", 'value_scalar'),
    ('layer', 'SUBSURFACE', "Subsurface Value", 'value_scalar'),
    ('layer', 'COAT', "Coat Value", 'value_scalar'),
    ('layer', 'COAT_ROUGHNESS', "Coat Roughness Value", 'value_scalar'),
    ('layer', 'SHEEN', "Sheen Value", 'value_scalar'),
    ('layer', 'ANISOTROPIC', "Anisotropic Value", 'value_scalar'),
)


def _material_value_popover_idname(owner, channel_id):
    """Idname of a value popover: ``PAINT_PT_material_value_<owner>_<channel>``.

    Built here rather than read back from the registered class, because keymaps and presets may
    refer to these panels: the shape of the name is part of the UI contract.
    """
    return "PAINT_PT_material_value_{:s}_{:s}".format(owner, channel_id.lower())


def _value_panel_map(owner):
    """Channel id -> value popover idname, for the channels \a owner draws."""
    return {
        channel_id: _material_value_popover_idname(owner, channel_id)
        for row_owner, channel_id, _label, _value_prop in _MATERIAL_VALUE_POPOVER_TABLE
        if row_owner == owner
    }


_BRUSH_VALUE_PANEL_BY_CHANNEL = _value_panel_map('brush')
_LAYER_VALUE_PANEL_BY_CHANNEL = _value_panel_map('layer')


def _brush_channel_view(channel, channel_id, material_paint):
    """A #BrushMaterialPaintChannel under the shared widget's contract."""
    color = None
    scalar = None
    scalar_index = None
    value_panel = None
    blend = None
    if channel_id == 'BASE_COLOR':
        # Base Color's color is the brush paint's own, not the channel's. Its blend is drawn with
        # the brush settings (it replaces the brush-level Blend Mode there), not in this panel.
        color = (material_paint, "base_color")
    elif channel_id == 'NORMAL':
        color = (channel, "normal_color")
    elif channel_id in ('EMISSION', 'SPECULAR_TINT'):
        color = (channel, "channel_color")
    else:
        scalar = (channel, "value")
        scalar_index = 0
        value_panel = _BRUSH_VALUE_PANEL_BY_CHANNEL.get(channel_id)
    return MaterialPaintChannelView(
        channel,
        channel_id,
        channel.name,
        use=(channel, "use"),
        color=color,
        scalar=scalar,
        scalar_index=scalar_index,
        value_panel=value_panel,
        image=(channel, "source_image"),
        blend=blend,
        socket_menu="PAINT_MT_material_paint_channel_socket",
        source_draw=lambda panel, ctx, enabled: _draw_material_paint_source_texture(
            panel, ctx, channel, enabled=enabled),
        source_preview=lambda layout, context: _material_paint_channel_source_draw(
            layout, context, channel),
        source_has=lambda: _material_paint_channel_has_source(channel),
        source_active=lambda enabled: _material_paint_channel_source_active(
            channel, source_enabled=enabled),
        invert_channel=channel_id,
        eyedropper=True,
    )


def _draw_material_paint_source_grid(layout, context, channel):
    """Inline source picker, laid out like the brush texture Asset Grid.

    The header carries the same widgets that grid reads from `GridViewSettings` (library, catalogs,
    name match, preview size). Which grid is drawn below follows the chosen library: "Current File"
    lists every local paint-source image, any asset library lists its image assets. Local images are
    not assets, so `template_grid_view_asset` cannot show them and vice versa.

    Both grids activate the same operator, which reads the channel off the layout context: neither
    hands the channel along with the item.
    """
    # One settings object per channel (see #MaterialPaintSourceGridSettings in bl_ui/__init__.py),
    # so a library or preview size picked in one channel does not move the others.
    grid_settings = getattr(
        context.window_manager.material_paint_source_grid_view_settings,
        channel.channel.lower(),
    )

    col = layout.column(align=True)
    # The channel must stay in context for the whole picker, tiles included; the activate operator
    # has no other way to know which channel it is assigning to. The id is published beside the
    # pointer because an operator invoked from a grid tile is not guaranteed to still see the
    # pointer, and the id lets the operator rebuild the channel from the active brush.
    col.context_pointer_set("material_paint_channel", channel)
    col.context_string_set("material_paint_channel_id", channel.channel)

    header = col.row(align=True)
    # Same library list the brush Texture panel offers: picking a paint source is the job the
    # texture asset shelf does, so libraries that cannot hold image assets are not listed.
    header.template_grid_library_selector(
        grid_settings,
        only_image_libraries=True,
        # Recent / Favorites shared with the brush Texture panel's grid.
        catalog_memory_domain=_MATERIAL_PAINT_GRID_CATALOG_DOMAIN,
        # The catalog selector popover next to it already carries a refresh button.
        show_refresh=False,
    )
    catalog_filter_domain = _material_paint_grid_catalog_filter_domain(channel)
    header.template_grid_catalog_selector(
        grid_settings,
        catalog_filter_domain=catalog_filter_domain,
    )
    header.template_grid_name_match_filter(grid_settings)
    header.template_grid_preview_size(grid_settings)

    # Kept to the bare channel id: grid type and region already namespace the session id, whose
    # total length is capped by `uiViewStateLink.idname` (64 bytes).
    grid_id = channel.channel
    if grid_settings.asset_library_reference == 'LOCAL':
        image = channel.source_image
        col.template_grid_view_custom(
            grid_id,
            "PAINT_GT_mp_source",
            data=channel,
            settings=grid_settings,
            use_box=True,
            # Same identifier #PAINT_GT_mp_source.get_item builds, so the assigned image's tile is
            # highlighted however it was assigned (click, browser or a drop on the field above).
            active_identifier=(
                "{:s}/{:s}".format(channel.channel, image.name) if image is not None else ""
            ),
        )
    else:
        col.template_grid_view_asset(
            grid_id,
            grid_settings,
            activate_operator="paint.material_channel_source_image_set",
            # Dragging a tile out of this picker has no meaning yet, and the asset drag it would
            # start claims the press that touch scrolling needs.
            use_drag=False,
            # Handed to the operator as a property, so it does not depend on the layout context
            # surviving all the way into an operator invoked from a tile.
            activate_context_id=channel.channel,
            # Themed box around the tiles, matching the brush Texture panel's grid.
            use_box=True,
            # Highlights the assigned image's tile, and scrolls to it the first time its library
            # is opened.
            active_id=channel.source_image,
            # Recent / Favorites come from the same shelf and the same stored mode the brush
            # Texture panel's grid uses, so both panels show one shared history.
            membership_shelf_idname=_MATERIAL_PAINT_GRID_MEMBERSHIP_SHELF,
            catalog_memory_domain=_MATERIAL_PAINT_GRID_CATALOG_DOMAIN,
            # Own catalog filter per channel, while Recent / Favorites stay shared above.
            catalog_filter_domain=catalog_filter_domain,
        )


def _draw_material_paint_material_status(panel, channel):
    """Report what the brush's source material supplies to this channel.

    Drawn in place of the per-channel image slot in Material mode: the channel has no slot of its
    own there, and without this the panel would silently show nothing for a channel the material
    cannot paint.
    """
    resolution = channel.material_source_resolution
    row = panel.row()
    if resolution == 'IMAGE':
        row.label(text="Image from material", icon='IMAGE_DATA')
        return
    if resolution == 'CONSTANT':
        row.label(text="Constant value from material", icon='CHECKMARK')
        return
    if resolution == 'BAKED':
        row.label(text="Baked from material", icon='CHECKMARK')
        return
    reason = channel.material_source_reason
    label = channel.bl_rna.properties["material_source_reason"].enum_items[reason].name
    row.label(text=label, icon='ERROR')


def _material_paint_correction_available(channel, material_paint):
    """Whether a "Correction Image" block can exist for `channel` at all.

    The correction only ever runs on a channel's own Maps-mode source image, and never on the
    tangent-space Normal map. The socket menu's switch owns the block and the channel body only
    draws it, so both ask this instead of repeating the condition: offering the block where the
    correction could not run reads as a bug. Which channels qualify is the engine's own answer
    (`supports_correction_image`), not a list kept here; a layer record has no such RNA at all,
    and `getattr` answers False for it the way the property check used to.
    """
    if material_paint is None or material_paint.source_mode != 'MAPS':
        return False
    return getattr(channel, "supports_correction_image", False)


def _draw_material_paint_source_correction(panel, channel):
    """The channel's "Correction Image" adjustments: pointwise corrections applied to the sampled
    source before a stroke uses it (the stack layer filters' own parameters, on the brush side).

    Drawn only while the block exists - callers gate on `use_correction_image`, the switch in the
    channel menu - so the panel never sits there with nothing to show. The header's button
    switches the effects off without removing the block, so the parameters stay put.
    Hue/Saturation/Value applies to the color channels only; a scalar channel's texture has no hue
    to shift. Curve applies to every channel (per RGB component for color); Smoothstep, Threshold
    and Clamp apply to the scalar channels only.
    """
    correction = channel.correction
    if correction is None:
        # The channel's switch owns the block; drawing it without one is a caller bug.
        return

    header, body = panel.panel(
        "material_paint_correction_{:s}".format(channel.channel.lower()), default_closed=False)
    header.use_property_split = False
    header.use_property_decorate = False
    # Title on the left, the block's own switch on the right. That switch governs whether the
    # effects are applied, not whether the block exists - the channel menu's switch does that.
    split = header.split(factor=0.7)
    split.label(text="Correction Image")
    right = split.row(align=True)
    right.alignment = 'RIGHT'
    right.prop(
        correction,
        "enabled",
        text="",
        emboss=False,
        # Same polarity as every other visibility toggle in Blender (see the camera background
        # image row): the unrestricted eye means "applied".
        icon='RESTRICT_VIEW_OFF' if correction.enabled else 'RESTRICT_VIEW_ON',
    )
    if not body:
        return

    col = body.column(align=True)
    col.prop(correction, "invert", text="Invert", toggle=True, icon='ARROW_LEFTRIGHT')

    col.separator()
    col.prop(correction, "use_levels", text="Levels", toggle=True)
    if correction.use_levels:
        box = col.box().column(align=True)
        box.prop(correction, "levels_in_black", text="Input Black")
        box.prop(correction, "levels_in_white", text="Input White")
        box.prop(correction, "levels_gamma", text="Gamma")
        box.prop(correction, "levels_out_black", text="Output Black")
        box.prop(correction, "levels_out_white", text="Output White")

    if channel.supports_hsv_correction:
        # The engine applies the stage to every color channel (Base Color, Emission, Specular
        # Tint); the channel's own RNA fact decides here, so the panel cannot offer it where the
        # stroke would skip it, or skip it where the stroke would apply it.
        col.separator()
        col.prop(correction, "use_hsv", text="Hue / Saturation / Value", toggle=True)
        if correction.use_hsv:
            box = col.box().column(align=True)
            box.prop(correction, "hue", text="Hue")
            box.prop(correction, "saturation", text="Saturation")
            box.prop(correction, "value", text="Value")

    if channel.supports_scalar_correction:
        col.separator()
        col.prop(correction, "use_smoothstep", text="Smoothstep", toggle=True)
        if correction.use_smoothstep:
            box = col.box().column(align=True)
            box.prop(correction, "smoothstep_min", text="Min")
            box.prop(correction, "smoothstep_max", text="Max")
            box.prop(correction, "smoothstep_softness", text="Softness")

    col.separator()
    col.prop(correction, "use_curve", text="Curve", toggle=True)
    if correction.use_curve:
        col.template_curve_mapping(correction, "curve", type='NONE')

    if channel.supports_scalar_correction:
        col.separator()
        col.prop(correction, "use_threshold", text="Threshold", toggle=True)
        if correction.use_threshold:
            col.prop(correction, "threshold", text="Threshold")

        col.separator()
        col.prop(correction, "use_clamp", text="Clamp", toggle=True)
        if correction.use_clamp:
            box = col.box().column(align=True)
            box.prop(correction, "clamp_min", text="Minimum")
            box.prop(correction, "clamp_max", text="Maximum")


def _draw_material_paint_source_texture(panel, context, channel, *, enabled=True):
    """Draw the per-channel source image.

    The source replaces the channel's fixed value while painting, so the value row is drawn
    inactive whenever a source is set. Mapping (Mapping mode / Size / Angle) is shared by every
    channel instead of being configured per channel; see #_draw_material_paint_shared_mapping.

    Two pickers are offered, per the channel's `source_select_mode` (toggled from the socket-button
    popup menu's "Source Picker: Grid" checkbox): the Image Browser popover, or a preview grid
    embedded right below the name row.
    """
    if not enabled:
        _draw_material_paint_material_status(panel, channel)
        return

    slot = channel.source_texture_slot
    use_grid = channel.source_select_mode == 'GRID'

    texture = slot.texture
    broken_image_slot = (
        texture is not None and channel.source_image is None and texture.type == 'IMAGE'
    )

    # Aligned, so the sub-rows sit flush against each other with no spacing. Clear Source and the
    # grid toggle each opt out of the alignment *group* in their own sub-row below: `item_align`
    # passes the group down only into sub-rows that are themselves aligned, so an unaligned one
    # keeps its rounded corners while still gaining the parent's zero spacing.
    row = panel.row(align=True)
    # The same drop row in both modes: preview and name of the assigned image, click opens the
    # Image Browser, dropping an image assigns it. Beside the grid, New is dropped (the grid
    # cannot show an image that does not exist yet) and so is the built-in unlink button, since
    # Clear Source below covers that and also recovers a slot left in a broken state.
    browser_kwargs = {} if use_grid else {"new": "image.new"}
    row.template_ID_browser(
        channel,
        "source_image",
        open="image.open",
        text="Drop image: {:s}".format(channel.name),
        image_filter='PAINT_SOURCE',
        use_unlink=not use_grid,
        # The user count is not actionable here; the row is a paint source picker, not a
        # data-block manager.
        use_users=False,
        **browser_kwargs,
    )

    if broken_image_slot or (use_grid and texture is not None):
        # `template_ID_browser` scales its own row to two units for the paint-slot rows, so match
        # that height here or this button would sit half as tall beside it, with a visible seam.
        # Unaligned so the button keeps its rounded corners, see the row comment above.
        clear = _slot_row_button(row)
        if broken_image_slot:
            # IMAGE texture without an image cannot be sampled. `source_image` already reads as
            # unset in this state, so `template_ID`'s own unlink button never appears; offer an
            # explicit way to drop the broken slot instead.
            clear.label(text="", icon='ERROR')
        # Only meaningful once something is assigned; clicking a tile never clears.
        clear.operator(
            "paint.material_channel_source_clear", text="", icon='X',
        ).channel = channel.channel

    # Layer channels share this drawer but have no inversion; only a brush's Alpha, Height and
    # Roughness do (the last reads a glossiness texture as the roughness the stroke paints, see
    # #channel_source_invertible).
    if (channel.channel in {'ALPHA', 'HEIGHT', 'ROUGHNESS'} and texture is not None and
            "use_source_invert" in channel.bl_rna.properties):
        # Inverts the texture itself, so it holds for every read of this channel as a value. The
        # Mask Source has its own invert (#use_mask_source_invert on the brush's material paint),
        # drawn beside the Mask value pair, so the two never have to move together. Matched to the
        # browser's two-unit row height like the buttons above.
        invert = _slot_row_button(row)
        invert.prop(channel, "use_source_invert", text="", icon='ARROW_LEFTRIGHT', toggle=True)

    if use_grid:
        # Same disclosure-triangle pattern as "Show Size Curve" in the Brush Settings panel: an
        # icon-only, unembossed toggle that collapses the grid without losing the assigned image.
        # Wrapped in its own row and matched to `template_ID_browser`'s two-unit row height (see
        # the comment above), or the icon would sit top-aligned against the taller browse button.
        # Drawn last (after Clear Source) so it always sits at the row's right edge.
        toggle = _slot_row_button(row)
        toggle.prop(
            channel,
            "show_source_grid",
            text="",
            icon='DOWNARROW_HLT' if channel.show_source_grid else 'RIGHTARROW',
            emboss=False,
        )

    if channel.channel == 'NORMAL' and channel.source_image is not None:
        # Only meaningful once a Normal source image is assigned; shown here, right after the
        # picker buttons, instead of the socket popup menu, since it applies to what was just set.
        panel.prop(channel, "normal_source_color_space", text="Tangent Space")

    # "Correction Image": only a brush channel carries it (a layer record has no such RNA), only
    # with a source image to correct, and only while the block exists - the channel menu's switch
    # creates and removes it, so a channel without one draws nothing here. Drawn behind the same
    # gate as that switch, so the panel and the menu cannot disagree about whether it can exist.
    if (channel.source_image is not None and
            _material_paint_correction_available(
                channel, getattr(channel.id_data, "material_paint", None)) and
            channel.use_correction_image):
        _draw_material_paint_source_correction(panel, channel)

    if use_grid:
        if channel.show_source_grid:
            _draw_material_paint_source_grid(panel, context, channel)
        return

    if broken_image_slot:
        return
    # Procedural textures are usable as-is.

    # The source image's color space is exposed in the socket-button popup menu,
    # #PAINT_MT_material_paint_channel_socket.


def _draw_material_paint_shared_mapping(layout, material_paint, *,
                                        show_map_mode=True):
    """Mapping shared by every channel's source texture: Mapping mode, Size (X/Y only), Angle,
    Flip (static and per-stamp random).

    Drawn once, in the Image Transform Settings panel above the channel toggles, instead of once per
    channel.
    Multi-channel patterns (a Base Color texture with a matching Normal/Roughness texture meant
    to tile together) need identical mapping to stay aligned, so there is deliberately no
    per-channel override and no Offset control. The Size and Strength Random sliders live in the
    common Stroke panel: one pair of properties drives dab strokes, PBR paint and Curve Patch
    stamps alike.

    \a show_map_mode is false for the Shape tools: their Mask Source texture is placed in the
    shape's own frame, where Area/View projection has no meaning. Size, Preserve Aspect, Angle and
    the random controls still apply; the shared flip is hidden because those tools sample through
    their own UV frame.
    """
    slot = material_paint.shared_texture_slot
    col = layout.column(align=True)
    if show_map_mode:
        col.prop(slot, "map_mode", text="Mapping")
    row = col.row(align=True)
    row.prop(material_paint, "shared_mapping_size_x", text="Size X", slider=True)
    row.prop(material_paint, "shared_mapping_size_y", text="Size Y", slider=True)
    row.prop(material_paint, "shared_mapping_scale_lock", text="", icon_only=True)
    # Preserve Aspect has no effect on the fixed-footprint mappings (3D object space and stencil),
    # and no image ratio to read for a Shape tool: only show it where the sampler can apply it.
    if not show_map_mode or slot.map_mode not in {'3D', 'STENCIL'}:
        col.prop(material_paint, "shared_mapping_preserve_aspect")
    if slot.has_texture_angle:
        col.prop(slot, "angle", text="Angle")
        if slot.has_texture_angle_source:
            col.prop(slot, "use_random", text="Random")
            if slot.use_random:
                col.prop(slot, "random_angle", text="Random Angle")
    # Object-space (3D) placement takes no flip, and the Shape tools sample through their own UV
    # frame, so the handles would do nothing there.
    if show_map_mode and slot.map_mode != '3D':
        sub = col.column(heading="Flip", align=True)
        sub.prop(slot, "use_flip_x", text="X")
        sub.prop(slot, "use_flip_y", text="Y")
        sub.prop(slot, "use_random_flip_x", text="Random X")
        sub.prop(slot, "use_random_flip_y", text="Random Y")


def material_paint_visible_channels_owner(context):
    """The ``Paint`` whose ``visible_material_channels`` the current editor edits.

    Sculpt Mode and the Image Editor / Texture Paint keep independent channel sets, so the owner
    has to follow the mode the panel is drawn in. Returns None when the active mode has no paint
    settings (Particle Edit) or when the mode's paint data was never created.
    """
    settings = UnifiedPaintPanel.paint_settings(context)
    if settings is None or not hasattr(settings, "visible_material_channels"):
        return None
    return settings


def draw_material_paint_visibility_popover(_context, layout, paint, paint_mode_settings):
    """Popover body: checkboxes for which channels appear in the PBR Paint list.

    The "PBR Paint list" checkbox is independent of hiding: turning a channel on here also
    enables its paint `use` flag so the channel row appears ready to assign a source texture.
    Hiding a channel does not clear `use`, its value, or source texture, but it removes the
    channel from the UI and skips it during painting until shown again.

    A Stack Layers active material narrows the checkboxes to its Active Channels
    (#material_paint_layered_active_channels): a channel outside the set has no layer record, so
    its checkbox would only set a bit no panel ever shows.
    """
    if paint is None:
        layout.label(text="No paint settings for this mode", icon='INFO')
        return

    is_vertex_paint = paint_mode_settings.canvas_source == 'MATERIAL_PAINT'
    channel_ids = _material_paint_canvas_channels(
        is_vertex_paint,
        paint_mode_settings,
        active_channels=material_paint_layered_active_channels(_context))

    col = layout.column()
    for identifier in channel_ids:
        row = col.row(align=True)
        row.prop_enum(paint, "visible_material_channels", identifier)


def draw_material_paint_visibility_chevron(_context, layout, _paint_mode_settings, *, panel=None):
    """Chevron icon button opening the channel-visibility popover, for PBR Paint headers.

    The popover panel resolves its own ``Paint`` owner from context
    (#material_paint_visible_channels_owner): ``layout.popover`` cannot pass arguments through, so
    an editor needing a different owner than the active mode's must supply its own \a panel.
    """
    if panel is None:
        panel = "PAINT_PT_material_paint_channel_visibility"
    layout.popover(
        panel=panel,
        text="",
        icon='DOWNARROW_HLT',
    )


def draw_material_paint_sync_toggle(layout, paint_mode_settings):
    """Menu for sharing one brush between Sculpt Mode and the Image Editor.

    Only meaningful for the Material canvas - the other canvas sources are painted by a single
    editor - so it is drawn next to the canvas source in the PBR Paint headers and hidden
    elsewhere.

    ``UILayout.menu`` has no ``depress`` argument, so whether automatic sync is on is carried by
    the icon rather than by a pressed state.
    """
    if paint_mode_settings.canvas_source != 'MATERIAL':
        return
    layout.menu(
        "PAINT_MT_material_paint_brush_sync",
        text="",
        icon='UV_SYNC_SELECT' if paint_mode_settings.use_brush_sync else 'UNLINKED',
    )


def material_paint_has_any_map(paint_mode, ob):
    """True when at least one of `ob`'s Principled channels has a paint map image.

    "Create PBR Paint Maps" and "Create Missing Maps" link every map they create into the
    Principled BSDF, so a single hit means the PBR Paint texture workflow is set up on `ob`:
    strokes land in images, not vertex colors, and vertex-color display controls (the Overlay
    channel display) no longer describe what the viewport shows. Returns False when `ob` is
    None or has no such channel images yet.

    ``paint_mode`` is only the RNA path to the descriptor table
    (#_material_paint_map_channels): any ``PaintModeSettings`` answers the same.
    """
    has_image_fn = getattr(ob, "principled_paint_channel_has_image", None)
    if has_image_fn is None:
        return False
    return any(has_image_fn(channel) for channel in _material_paint_map_channels(paint_mode))


def material_paint_missing_map_channels(ob, brush, paint, paint_mode_settings):
    """Channel identifiers that are writable but have no Principled Image Texture yet.

    Height, AO and Custom have no Principled socket, so they cannot be created as maps and are
    omitted. Returns an empty set when there is no usable brush (distinct from every writable
    channel already having a map).
    """
    writable = material_paint_writable_channels(brush, paint, paint_mode_settings)
    if writable is None:
        return set()
    has_image_fn = getattr(ob, "principled_paint_channel_has_image", None) if ob else None

    # A layered material makes the maps a stroke writes when the stroke starts, so nothing is ever
    # "missing" there for the user to create: an empty channel is a flat value until painted.
    material = ob.active_material if ob is not None else None
    if material is not None and material.is_layered:
        return set()

    missing = set()
    for channel_id in writable:
        if channel_id not in _material_paint_map_channels(paint_mode_settings):
            continue
        if has_image_fn is None or not has_image_fn(channel_id):
            missing.add(channel_id)
    return missing


def material_paint_writable_channels(brush, paint, paint_mode_settings, *, active_channels=None):
    """Channel identifiers \a brush actually writes to for the Material (image) canvas.

    Mirrors #BKE_paint_material_channel_writes_to_target: enabled, listed in
    `visible_material_channels`, and - for Alpha only - `use_alpha_map`, restricted to the channels
    the canvas can store (#_material_paint_canvas_channels, the ones with a Principled paint map).
    Height, AO and Custom have no Principled socket, so `supports_image_paint` is clear for them and
    a plain material's canvas never writes them. ``active_channels``
    (#material_paint_layered_active_channels) marks a Stack Layers active material, whose row owns
    the maps so the layer channels join the writable set (#_material_paint_layer_channels, mirrors
    #MaterialPaintChannelInfo.supports_layer_paint) and channels outside its Active Channels drop
    out, as they do from the panel that edits them.
    If the C++ conditions above change, update this function to match.

    Returns ``None`` when there is no usable brush/channel configuration (distinct from an empty
    set, which means a brush exists but currently writes no channels).
    """
    if brush is None or brush.material_paint is None or paint is None:
        return None
    material_paint = brush.material_paint
    channels = {channel.channel: channel for channel in material_paint.channels}
    visible = set(paint.visible_material_channels)
    writable = set()
    for channel_id in _material_paint_canvas_channels(show_custom=False,
                                                      paint_mode=paint_mode_settings,
                                                      active_channels=active_channels):
        channel = channels.get(channel_id)
        if channel is None or not channel.use or channel_id not in visible:
            continue
        if channel_id == 'ALPHA' and not material_paint.use_alpha_map:
            continue
        writable.add(channel_id)
    return writable


def _mask_alpha_channel(context, brush):
    """The Alpha channel record when its value pair drives the Mask stroke, else ``None``.

    Mirrors #BKE_paint_material_mask_alpha_active: the default Mask brush always owns the pair,
    any other brush must enable its Alpha channel. The Erase brush always owns it too: its Mask
    stroke writes one of the two values (white/black by default), picked with the swap button.
    While this is set, the brush colors do not decide the written value, so the color pickers
    give way to the black-and-white pair.
    """
    paint_mode = context.tool_settings.paint_mode
    if paint_mode.layer_target_mode != 'MASK' or brush is None:
        return None
    material_paint = brush.material_paint
    if material_paint is None or material_paint.mask_source != 'ALPHA':
        return None
    is_erase = getattr(brush, "sculpt_brush_type", None) == 'ERASE'
    for channel in material_paint.channels:
        if channel.channel == 'ALPHA':
            if material_paint.is_mask_default or channel.use or is_erase:
                return channel
            break
    return None


def _draw_mask_alpha_pair(layout, channel):
    """Primary and secondary Mask value as grayscale sliders, with a swap between them."""
    row = layout.row(align=True)
    row.template_material_paint_value_slider(channel, "value", index=0)
    row.operator("paint.brush_colors_flip", icon='FILE_REFRESH', text="", emboss=False)
    row.template_material_paint_value_slider(channel, "value_secondary", index=0)


def _mask_value_target(context, brush):
    """Where a Mask stroke reads its value pair from, as ``(owner, primary, secondary, is_alpha)``.

    ``owner`` is the Alpha channel record for an Alpha Mask Source, otherwise the brush, whose
    colors Base Color / Coverage read. ``primary`` and ``secondary`` name its color properties (the
    ones a palette or a color swatch edits). ``None`` outside Mask mode, so every UI that swaps
    between "the shape/brush colors" and "the Mask value" decides it in one place.
    """
    if brush is None or context.tool_settings.paint_mode.layer_target_mode != 'MASK':
        return None
    channel = _mask_alpha_channel(context, brush)
    if channel is not None:
        return channel, "value_color", "value_secondary_color", True
    return brush, "color", "secondary_color", False


def draw_mask_alpha_source(layout, context, brush, *, channel=None):
    """Mask Source and its inversion that select what the Mask stroke reads.

    Drawn beside the value pair so switching between Alpha and a color-based source does not
    require opening the Brush Material panel. The source choice is shown even when a color-based
    source currently owns the value. The inversion is the Mask Source's own
    (#BrushMaterialPaint.use_mask_source_invert): it mirrors the coverage of any textured source
    and never touches the channels' own reads. Whether the source is textured is the resolved
    ``mask_source_has_texture``, so this panel and the stroke cannot disagree on where the invert
    applies. Returns ``True`` when the Alpha pair is the value source.
    """
    if channel is None:
        channel = _mask_alpha_channel(context, brush)
    material_paint = brush.material_paint if brush is not None else None
    if material_paint is None:
        return False
    layout.prop(material_paint, "mask_source")
    if material_paint.mask_source_has_texture:
        layout.prop(material_paint, "use_mask_source_invert", text="Invert Source")
    return channel is not None


def paint_mask_target_active(context):
    """True while the paint target is the Mask map itself, not a material channel.

    Mirrors #BKE_paint_layers_target_mode. Every panel that gates on the Mask target goes through
    here, so they cannot disagree about where the mode lives or how a missing mode is handled.
    """
    paint_mode = getattr(context.tool_settings, "paint_mode", None)
    return paint_mode is not None and paint_mode.layer_target_mode == 'MASK'


def paint_mask_target_erase_brush(context, brush):
    """True when the Erase brush paints the Mask itself.

    The Erase brush has no painted channel of its own in that mode: its stroke writes the Mask
    value pair, which is why its color controls are the pair rather than a color and a blend mode.
    """
    return (brush is not None and
            getattr(brush, "sculpt_brush_type", None) == 'ERASE' and
            paint_mask_target_active(context))


def mask_target_suppresses_color(context, brush):
    """True when the active tool has no brush color value to show while painting a Mask.

    The Clone tools copy pixels from a source, so neither the Mask pair nor a color picker
    describes what they write. Their own source/reset settings stay visible elsewhere.
    """
    if brush is None or context.tool_settings.paint_mode.layer_target_mode != 'MASK':
        return False
    return (getattr(brush, "image_brush_type", None) == 'CLONE' or
            getattr(brush, "sculpt_brush_type", None) == 'CLONE')


def draw_mask_alpha_swatches(layout, context, brush):
    """Header stand-in for the color swatches while the Mask takes its value from the Alpha pair.

    Each button opens a grayscale popup instead of a color picker. Returns ``False`` when the
    regular color swatches apply.
    """
    if mask_target_suppresses_color(context, brush):
        # Clone tools have no value to show; claiming the row keeps the normal swatches out too.
        return True
    channel = _mask_alpha_channel(context, brush)
    if channel is None:
        return False
    row = layout.row(align=True)
    row.ui_units_x = 4
    row.template_material_paint_value_swatch(
        channel, "value", index=0, panel="PAINT_PT_material_mask_value_primary")
    row.template_material_paint_value_swatch(
        channel, "value_secondary", panel="PAINT_PT_material_mask_value_secondary")
    row.separator()
    return True


# Fold state of the brush's Material source: Source Layout and Bake Size are tuning, so they stay
# behind a chevron like the layer source's Source Settings.
bpy.types.WindowManager.material_paint_source_settings_expanded = bpy.props.BoolProperty(
    name="Source Settings",
    description="Show the source layout and bake size of the brush's material source",
    default=False,
)


def draw_material_paint_brush_source(layout, material_paint):
    """The Brush Source Maps | Material switch, labelled the way the Layer tab labels Fill Source.

    Drawn in the Active Tool panel: the source mode is a property of the active brush, not of the
    channel list the PBR Paint panel edits.
    """
    split = layout.split(factor=0.4, align=True)
    split.label(text="Brush Source")
    row = split.row(align=True)
    for mode_id, mode_label in (('MAPS', "Maps"), ('MATERIAL', "Material")):
        row.operator(
            "paint.material_paint_source_mode_set",
            text=mode_label,
            depress=material_paint.source_mode == mode_id,
        ).mode = mode_id


def _draw_material_paint_image_transform(layout, context, material_paint, *,
                                         show_source_mapping, has_source_mapping):
    """The shared source placement, drawn last, after every channel sub-panel."""
    if not show_source_mapping:
        return
    header, panel = layout.panel("material_paint_transform", default_closed=True)
    header.label(text="Image Transform Settings")
    if panel:
        panel.active = has_source_mapping
        shape_tool = paint_shape_tool_active(context)
        _draw_material_paint_shared_mapping(
            panel,
            material_paint,
            show_map_mode=not shape_tool,
        )
    layout.separator()


def draw_material_paint_channels(
        context, layout, brush, paint, paint_mode, *, show_custom, draw_source=False):
    """Draw Material / Material Paint channel enable + value rows.

    Used by View3D Canvas and Image Editor Paint Canvas panels. Only Base Color has a blend
    mode; the scalar channels always use Mix. The brush-level Blend setting is not what drives
    these strokes.

    :arg context: Current ``Context``, used to resolve the active brush's RNA path for the
        color eyedropper.
    :arg layout: Layout to draw into.
    :arg brush: Active paint ``Brush``, or ``None``.
    :arg paint: Active ``Paint`` RNA data-block (per-editor visible channel set).
    :arg paint_mode: ``PaintModeSettings`` RNA data-block (Custom name/range only).
    :arg show_custom: When True, draw the Custom channel (Material Paint mode).
    """
    if brush is None:
        layout.label(text="No active brush", icon='INFO')
        return

    material_paint = brush.material_paint
    if material_paint is None:
        if not draw_source:
            return
        # Resolution only matters for images not created yet; once channels exist, this control
        # does nothing (there is no live-resize), so it is offered alongside the button that
        # creates them instead of as a permanent row above. The Material Paint (vertex color)
        # canvas has no images at all - every channel is a per-vertex attribute - so the control
        # is meaningless there.
        row = layout.row(align=True)
        row.operator(
            "paint.material_paint_brush_ensure",
            text="PBR Paint",
            icon='ADD',
        )
        if paint_mode is not None and not show_custom:
            row.prop(paint_mode, "new_channel_image_size", text="")
        return

    is_erase_brush = brush.sculpt_brush_type == 'ERASE'
    channels = {channel.channel: channel for channel in material_paint.channels}
    source_maps_enabled = material_paint.source_mode == 'MAPS'
    is_mask_target = paint_mask_target_active(context)

    if draw_source:
        # The source mode is a brush property, shown in the Active Tool panel; the channel list
        # below follows its mode.
        draw_material_paint_brush_source(layout, material_paint)

    if draw_source and not source_maps_enabled:
        col = layout.column()
        # Normally unreachable: the operator above makes the brush local on the way in. It can
        # still be hit by a file saved in Material mode with a linked brush, so report the reason
        # instead of silently showing an empty selector.
        brush_is_linked = brush.library is not None
        if brush_is_linked:
            col.label(text="Linked brush cannot use a source material", icon='ERROR')
        sub = col.column()
        sub.enabled = not brush_is_linked
        sub.prop(material_paint, "material_source_kind", expand=True)
        wm = context.window_manager
        expanded = wm.material_paint_source_settings_expanded
        if material_paint.material_source_kind == 'DEFAULT':
            # Same control as the per-channel image slots (see #_draw_material_paint_source_texture):
            # passing text gives the paint-slot layout, a labelled drop button while empty and a
            # preview row once assigned. Browse and Unlink come with the template. The Source
            # Settings chevron shares the row, at its right edge, like the Layer tab's source slot.
            row = sub.row(align=True)
            row.template_ID_browser(
                material_paint,
                "source_material",
                text=iface_("Drop material"),
                # The user count is not actionable here; the row is a paint source picker, not a
                # data-block manager.
                use_users=False,
            )
            fold = _slot_row_button(row)
            fold.prop(wm, "material_paint_source_settings_expanded", text="",
                      icon='DOWNARROW_HLT' if expanded else 'RIGHTARROW', emboss=False)
        else:
            row = sub.row(align=True)
            row.template_ID_browser(
                material_paint,
                "source_layer_owner",
                text=iface_("Drop layer material"),
                filter_type="PAINT_IDF_layer_material",
                use_users=False,
            )
            fold = _slot_row_button(row)
            fold.prop(wm, "material_paint_source_settings_expanded", text="",
                      icon='DOWNARROW_HLT' if expanded else 'RIGHTARROW', emboss=False)
            layer_owner = material_paint.source_layer_owner
            if layer_owner is None:
                sub.label(text="Pick a layered material", icon='INFO')
            elif not layer_owner.is_layered:
                # The picker filters these out; this covers a file saved with an owner that has
                # since lost its stack.
                sub.label(text="Layer Material must be a layered material", icon='ERROR')
            else:
                sub.prop(material_paint, "layer_source_scope", expand=True)
                if material_paint.layer_source_scope == 'ROW':
                    row_item = layer_owner.paint_layers.find(material_paint.source_layer_marker) \
                        if material_paint.source_layer_marker else None
                    sub.context_pointer_set("brush_material_paint", material_paint)
                    sub.operator(
                        "paint.brush_layer_source_row_search",
                        text=row_item.name if row_item is not None else iface_("Select Layer Row"),
                        icon='VIEWZOOM',
                    )
                sub.prop(material_paint, "source_refresh_mode")
                if material_paint.source_refresh_mode == 'AUTO':
                    sub.prop(material_paint, "source_refresh_delay")
                stale = material_paint.source_is_stale
                baking = material_paint.source_is_baking
                status = sub.row(align=True)
                if baking:
                    status.label(text="Updating source...", icon='TIME')
                elif stale:
                    status.label(text="Source changed", icon='ERROR')
                else:
                    status.label(text="Source up to date", icon='CHECKMARK')
                if material_paint.source_refresh_mode == 'MANUAL':
                    row = sub.row(align=True)
                    row.enabled = stale and not baking
                    row.operator(
                        "paint.brush_layer_source_update",
                        text="Update Now",
                        icon='FILE_REFRESH',
                    )
        if expanded:
            sub.prop(material_paint, "source_layout")
            sub.prop(material_paint, "source_bake_size")

    if draw_source and is_mask_target:
        layout.prop(material_paint, "mask_source")
        if material_paint.mask_source_has_texture:
            layout.prop(material_paint, "use_mask_source_invert", text="Invert Source")

    if draw_source:
        return

    if is_erase_brush:
        # Picking a mode applies its stock stroke parameters (falloff, antialiasing, pressure
        # size) as a one-shot preset; tweaks made afterwards are kept.
        layout.prop(material_paint, "erase_mode", expand=True)
        # The Texture panel is hidden for PBR canvases, so the brush texture (the erase strength
        # mask) gets its own drop/assign zone here.
        tex_header, tex_panel = layout.panel("erase_brush_texture", default_closed=False)
        tex_header.label(text="Texture")
        if tex_panel:
            tex_col = draw_brush_texture_image_grid(
                tex_panel, brush.texture_slot, context.tool_settings.texture_grid_display_view3d,
            )
            draw_brush_texture_properties(
                tex_col, brush, context.sculpt_object, default_closed=True,
            )

    # Use one aligned grid_flow so channel toggles wrap when the panel is too narrow.
    # Labels may be clipped in very tight cells; the short labels below keep controls readable.
    # `show_custom` is only passed True for the PAINT_CANVAS_SOURCE_MATERIAL_PAINT (vertex color)
    # canvas, so it also selects the vertex-storable channel subset here. A Stack Layers active
    # material narrows both results to its Active Channels: the panel must not offer a channel the
    # material's set leaves out, whose stroke would have no layer record to land in.
    visible, toggle_ids = _material_paint_toggle_ids(
        paint, show_custom, paint_mode,
        active_channels=material_paint_layered_active_channels(context))
    toggle_labels = _MATERIAL_PAINT_CHANNEL_TOGGLE_LABELS
    if is_mask_target:
        # A Mask stroke reads one channel at most (see #BrushMaterialPaint.mask_source), the
        # others would only suggest that their values reach the mask.
        mask_channel_ids = {
            'ALPHA': ['ALPHA'],
            'BASE_COLOR': ['BASE_COLOR'],
        }.get(material_paint.mask_source, [])
        toggle_ids = [channel_id for channel_id in toggle_ids if channel_id in mask_channel_ids]

    # Shared source-texture mapping is drawn before the channel toggles so it reads as a setup step
    # rather than being buried under whichever channel panels happen to be open.
    #
    # A Mask stroke is configured by #BrushMaterialPaint::mask_source, and the default Mask brush
    # owns the Alpha record without enabling it as a painted channel. Requiring `use` here would
    # leave Image Transform Settings permanently greyed in Mask mode, so the selected Mask Source
    # channel counts on its own.
    mask_channel_id = None
    if (is_mask_target and
            material_paint.mask_source in {'ALPHA', 'BASE_COLOR'} and
            material_paint.mask_source in channels):
        mask_channel_id = material_paint.mask_source
    if mask_channel_id is not None:
        has_source_mapping = _material_paint_channel_source_active(
            channels[mask_channel_id], source_enabled=source_maps_enabled,
        )
    else:
        has_source_mapping = any(
            channels[channel_id].use and _material_paint_channel_source_active(
                channels[channel_id], source_enabled=source_maps_enabled,
            )
            for channel_id in toggle_ids if channel_id != 'CUSTOM'
        )
    # Material mode still needs mapping for direct Images and brush-mapped Baked channels. An
    # explicit Baked Target UV source does not use it, but it stays useful when channels resolve
    # differently or the layout is switched back to Brush Mapping. A material that only yields
    # constants has nothing to place, so the panel is hidden entirely. In Mask mode the Mask
    # Source channel decides whether there is anything to place.
    show_source_mapping = source_maps_enabled or (
        mask_channel_id is not None and
        _material_paint_channel_source_active(
            channels[mask_channel_id], source_enabled=source_maps_enabled,
        )
    ) or any(
        channels[channel_id].use and
        channels[channel_id].material_source_resolution in {'IMAGE', 'BAKED'}
        for channel_id in toggle_ids if channel_id != 'CUSTOM'
    )

    # Wrapped rows of fixed-width toggles; see #_draw_material_paint_channel_toggles.
    if is_erase_brush:
        if is_mask_target:
            # An Erase stroke in Mask mode writes the mask itself, not material channels. Its
            # Alpha pair (white/black) is the two-value control the Mask brush uses as well.
            channel = _mask_alpha_channel(context, brush)
            if channel is not None:
                _draw_mask_alpha_pair(layout, channel)
        else:
            erase_col = layout.column(align=True)
            erase_col.label(text="Channels to Erase")
            _draw_material_paint_channel_toggles(erase_col, channels, toggle_ids, toggle_labels)
    else:
        # Section heading, like Sculpt's Symmetrize: the switches are one group, apart from the
        # per-channel panels below.
        layout.label(text="Channels")
        _draw_material_paint_channel_toggles(layout, channels, toggle_ids, toggle_labels)

    # Image maps: resolution only matters while at least one enabled channel still needs a map.
    if source_maps_enabled and not show_custom and paint_mode is not None:
        missing_maps = material_paint_missing_map_channels(
            getattr(context, "active_object", None), brush, paint, paint_mode,
        )
        if missing_maps:
            row = layout.row(align=True)
            row.operator(
                "paint.material_paint_images_ensure",
                text="Create Missing Maps",
                icon='IMAGE_DATA',
            )
            row.prop(paint_mode, "new_channel_image_size", text="")

    if is_erase_brush:
        # The per-channel value/blend editors are hidden while erasing: an erase stroke removes
        # coverage, it does not paint channel values; configure the values with a Paint brush.
        layout.separator()
        _draw_material_paint_image_transform(
            layout, context, material_paint,
            show_source_mapping=show_source_mapping,
            has_source_mapping=has_source_mapping)
        draw_pbr_mask_slot(layout, context, brush)
        return

    if not source_maps_enabled:
        # Material mode reads the source material's channels; the per-channel value and source
        # editors below configure brush maps the stroke never reads, so they stay out entirely.
        _draw_material_paint_image_transform(
            layout, context, material_paint,
            show_source_mapping=show_source_mapping,
            has_source_mapping=has_source_mapping)
        return

    # The separator after the channel switches is already drawn above; another one here would
    # double the gap before the Base Color sub-panel.
    # layout.panel() sections need a non-aligned column: align=True sets space_y to 0, so
    # consecutive panel headers/bodies stack with no gap (unlike bl_parent_id sub-panels).
    channel_col = layout.column(align=False)
    channel_panel_sep = False

    def _channel_panel_sep():
        nonlocal channel_panel_sep
        if channel_panel_sep:
            channel_col.separator()
        channel_panel_sep = True

    # Value rows are only drawn for enabled channels, so a disabled channel does not clutter the
    # panel with a grayed-out row. Normal and Emission are texture-map-only channels: a vertex
    # canvas has no per-vertex storage for them (see #_material_paint_vertex_channels), so skip
    # them for Material Paint; their `use`/visibility bits can still be set from a prior Material
    # (image) canvas session, so this is an explicit `not show_custom` guard, not just membership in
    # `visible`.
    vertex_channels = _material_paint_vertex_channels(paint_mode)
    for channel_id in ('BASE_COLOR', 'METALLIC', 'ROUGHNESS', 'AO', 'ALPHA', 'NORMAL', 'HEIGHT',
                       'EMISSION', 'SPECULAR',
                       'EMISSION_STRENGTH', 'TRANSMISSION', 'SUBSURFACE', 'COAT',
                       'COAT_ROUGHNESS', 'SHEEN', 'SPECULAR_TINT', 'ANISOTROPIC'):
        if show_custom and channel_id not in vertex_channels:
            continue
        if channel_id == 'HEIGHT' and channel_id not in toggle_ids:
            # Height is offered only on a layered material (see #_material_paint_canvas_channels);
            # its `use` and visibility bits can outlive that canvas, so they alone do not decide.
            continue
        channel = channels[channel_id]
        if is_mask_target:
            # Only the channel the Mask reads; the default Mask brush owns the Alpha pair without
            # enabling the channel (see #BKE_paint_material_mask_alpha_active).
            if channel_id not in mask_channel_ids:
                continue
            if not (channel.use or (channel_id == 'ALPHA' and
                                    _mask_alpha_channel(context, brush) is not None)):
                continue
        elif not (channel.use and channel_id in visible):
            continue
        _channel_panel_sep()
        # One shared channel widget for the brush and the layer stack; the adapter supplies where
        # this channel's color/scalar/source live.
        _draw_channel_panel(
            channel_col,
            context,
            _brush_channel_view(channel, channel_id, material_paint),
            source_enabled=source_maps_enabled,
        )

    if show_custom:
        channel = channels['CUSTOM']
        if channel.use:
            _channel_panel_sep()
            row = channel_col.row(align=True)
            row.use_property_split = False
            _material_paint_channel_socket_icon_draw(
                row, 'CUSTOM', channel, menu="PAINT_MT_material_paint_channel_socket")
            controls = row.row(align=True)
            controls.template_material_paint_value_swatch(
                channel, "value", index=0, panel=_BRUSH_VALUE_PANEL_BY_CHANNEL['CUSTOM'])
            controls.prop(channel, "value", index=0, text=channel.name, slider=True)

            # The bindings are a fixed array indexed by channel, so key them by their own
            # read-only `channel` rather than by a hard-coded index, same as `channels` above.
            bindings = {binding.channel: binding for binding in paint_mode.channel_layer_bindings}
            row = channel_col.row(align=True)
            row.prop(bindings[channel.channel], "attribute_name", text="Name")

            # Unlike the fixed channels, the custom channel targets an arbitrary float attribute,
            # so the range its painted values are clamped to is user-defined.
            row = channel_col.row(align=True)
            row.prop(paint_mode, "channel_custom_range", text="Range")

    # Last, so the channel rows keep their position and stay the drop target a PBR texture set is
    # aimed at. Image Transform Settings comes right before the Mask label.
    layout.separator()
    _draw_material_paint_image_transform(
        layout, context, material_paint,
        show_source_mapping=show_source_mapping,
        has_source_mapping=has_source_mapping)
    draw_pbr_mask_slot(layout, context, brush)


def brush_shared_settings(layout, context, brush, popover=False):
    """ Draw simple brush settings that are shared between different paint modes. """

    # paint    paint = UnifiedPaintPanel.paint_settings(context)  # UNUSED.
    mode = UnifiedPaintPanel.get_brush_mode(context)

    ### Determine which settings to draw. ###
    blend_mode = False
    size = False
    size_mode = False
    size_pressure = False
    strength = False
    strength_pressure = False
    size_pressure = False
    weight = False
    direction = False

    # 3D and 2D Texture Paint #
    if mode in {'PAINT_TEXTURE', 'PAINT_2D'}:
        if not popover:
            blend_mode = brush.image_paint_capabilities.has_color
            size = brush.image_paint_capabilities.has_radius
            strength = strength_pressure = True
            size_pressure = True

    # Sculpt #
    if mode == 'SCULPT':
        size_mode = True
        if not popover:
            size = True
            strength = True
            strength_pressure = brush.sculpt_capabilities.has_strength_pressure
            direction = brush.sculpt_capabilities.has_direction
            size_pressure = brush.sculpt_capabilities.has_size_pressure

    # Vertex Paint #
    if mode == 'PAINT_VERTEX':
        if not popover:
            blend_mode = True
            size = True
            strength = True
            strength_pressure = True
            size_pressure = True

    # Weight Paint #
    if mode == 'PAINT_WEIGHT':
        if not popover:
            size = True
            weight = brush.weight_paint_capabilities.has_weight
            strength = strength_pressure = True
            size_pressure = True
        # Only draw blend mode for the Draw tool, because for other tools it is pointless. D5928#137944
        if brush.weight_brush_type == 'DRAW':
            blend_mode = True

    # Sculpt Curves #
    if mode == 'SCULPT_CURVES':
        tool = brush.curves_sculpt_brush_type
        size = True
        strength = tool not in {'ADD', 'DELETE'}
        direction = tool in {'GROW_SHRINK', 'SELECTION_PAINT'}
        strength_pressure = tool not in {'SLIDE', 'ADD', 'DELETE'}
        size_pressure = True

    # Grease Pencil #
    if mode == 'PAINT_GREASE_PENCIL':
        size_mode = True
        size = True
        strength = True

    # Grease Pencil #
    if mode == 'SCULPT_GREASE_PENCIL':
        size = True
        strength = True
        size_pressure = True

    ### Draw settings. ###
    ups = UnifiedPaintPanel.paint_settings(context).unified_paint_settings

    if blend_mode:
        row = layout.row()
        row.active = context.tool_settings.paint_mode.canvas_source not in {'MATERIAL', 'MATERIAL_PAINT'}
        row.prop(brush, "blend", text="Blend")
        layout.separator()

    if weight:
        UnifiedPaintPanel.prop_unified(
            layout,
            context,
            brush,
            "weight",
            unified_name="use_unified_weight",
            slider=True,
        )

    size_owner = ups if ups.use_unified_size else brush
    size_prop = "size"
    if size_mode and (size_owner.use_locked_size == 'SCENE'):
        size_prop = "unprojected_size"
    if size or size_mode:
        if size:
            pressure_name = "use_pressure_size" if size_pressure else None
            unified_row = UnifiedPaintPanel.prop_unified(
                layout,
                context,
                brush,
                size_prop,
                unified_name="use_unified_size",
                pressure_name=pressure_name,
                text="Size",
                slider=True,
            )
            if not popover and size_pressure and mode in {
                'PAINT_TEXTURE',
                'PAINT_2D',
                'SCULPT',
                'PAINT_VERTEX',
                'PAINT_WEIGHT',
                    'SCULPT_CURVES'}:
                UnifiedPaintPanel.prop_custom_pressure(
                    layout,
                    context,
                    unified_row,
                    brush,
                    pressure_name=pressure_name,
                    curve_visibility_name="show_size_curve",
                    custom_curve_name="curve_size",
                )
        if size_mode:
            layout.row().prop(size_owner, "use_locked_size", expand=True)
            layout.separator()

    if strength:
        pressure_name = "use_pressure_strength" if strength_pressure else None
        unified_row = UnifiedPaintPanel.prop_unified(
            layout,
            context,
            brush,
            "strength",
            unified_name="use_unified_strength",
            pressure_name=pressure_name,
            slider=True,
        )
        if not popover and strength_pressure and mode in {
            'PAINT_TEXTURE',
            'PAINT_2D',
            'SCULPT',
            'PAINT_VERTEX',
            'PAINT_WEIGHT',
                'SCULPT_CURVES'}:
            UnifiedPaintPanel.prop_custom_pressure(
                layout,
                context,
                unified_row,
                brush,
                pressure_name=pressure_name,
                curve_visibility_name="show_strength_curve",
                custom_curve_name="curve_strength",
            )
        layout.separator()

    if direction:
        layout.row().prop(brush, "direction", expand=True)


def draw_color_jitter_panel(layout, context, brush):
    ups = UnifiedPaintPanel.paint_settings(context).unified_paint_settings

    prop_owner = ups if ups.use_unified_color else brush
    layout.use_property_split = False

    header, panel = layout.panel("color_jitter_panel", default_closed=True)
    header.prop(prop_owner, "use_color_jitter", text="Randomize Color")
    if panel:
        panel.use_property_split = True
        panel.use_property_decorate = False

        col = panel.column(align=True)
        col.use_property_split = True

        row = col.row(align=True)
        row.enabled = prop_owner.use_color_jitter
        row.prop(prop_owner, "hue_jitter", slider=True, text="Hue")
        row.prop(prop_owner, "use_stroke_random_hue", text="", icon='GP_SELECT_STROKES')
        row.prop(prop_owner, "use_random_press_hue", text="", icon='STYLUS_PRESSURE')

        row = col.row(align=True)
        row.enabled = prop_owner.use_color_jitter
        row.prop(prop_owner, "saturation_jitter", slider=True, text="Saturation")
        row.prop(prop_owner, "use_stroke_random_sat", text="", icon='GP_SELECT_STROKES')
        row.prop(prop_owner, "use_random_press_sat", text="", icon='STYLUS_PRESSURE')

        row = col.row(align=True)
        row.enabled = prop_owner.use_color_jitter
        row.prop(prop_owner, "value_jitter", slider=True, text="Value", text_ctxt=i18n_contexts.color)
        row.prop(prop_owner, "use_stroke_random_val", text="", icon='GP_SELECT_STROKES')
        row.prop(prop_owner, "use_random_press_val", text="", icon='STYLUS_PRESSURE')


def brush_settings_advanced(layout, context, settings, brush, popover=False):
    """Draw advanced brush settings for Sculpt, Texture/Vertex/Weight Paint modes."""

    mode = UnifiedPaintPanel.get_brush_mode(context)

    container = layout
    # In the popover we want to combine advanced brush settings with non-advanced brush settings.
    if popover:
        brush_settings(layout, context, brush, popover=True)
        layout.separator()
        header, panel = layout.panel("advanced_panel", default_closed=False)
        header.label(text="Advanced")
        container = panel
        if panel is None:
            return

    if mode == 'SCULPT':
        container.prop(brush, "sculpt_brush_type")

        capabilities = brush.sculpt_capabilities
        if capabilities.has_accumulate:
            container.prop(brush, "use_accumulate")

        container.prop(brush, "use_frontface", text="Front Faces Only")

        # Vertex Paint Channel Output. Only the Paint brush writes color attributes through
        # the channel-masked path shared with Vertex Paint Mode (see #sculpt_paint_color.cc).
        # PBR Paint (MATERIAL) and Image (IMAGE) canvases paint images (or do nothing when
        # empty, see do_paint_brush early-out for MATERIAL/IMAGE), so the vertex channel
        # mask never applies there.
        if brush.sculpt_brush_type == 'PAINT':
            paint_mode_settings = getattr(getattr(context, "tool_settings", None), "paint_mode", None)
            canvas_source = getattr(paint_mode_settings, "canvas_source", None)
            if canvas_source not in {'MATERIAL', 'IMAGE'}:
                container.separator()
                col = container.column(align=True)
                col.label(text="Channel Output:", icon='GROUP_VCOL')

                row = col.row(align=True)
                row.prop(brush, "use_vertex_paint_channel_r", text="Red", icon='RGB_RED', toggle=True)
                row.prop(brush, "use_vertex_paint_channel_g", text="Green", icon='RGB_GREEN', toggle=True)
                row.prop(brush, "use_vertex_paint_channel_b", text="Blue", icon='RGB_BLUE', toggle=True)

        # sculpt plane settings
        if capabilities.has_sculpt_plane:
            container.prop(brush, "sculpt_plane")
            if brush.sculpt_brush_type != 'PLANE':
                col = container.column(heading="Original", align=True)
                col.prop(brush, "use_original_normal", text="Normal")
                col.prop(brush, "use_original_plane", text="Plane")

        draw_auto_masking_panel(container, brush)

        if capabilities.has_color and popover:
            draw_color_jitter_panel(container, context, brush)

    elif mode == 'SCULPT_GREASE_PENCIL':
        gp_settings = brush.gpencil_settings

        col = container.column(heading="Affect", align=True)
        col.prop(gp_settings, "use_edit_position", text="Position")
        col.prop(gp_settings, "use_edit_strength", text="Strength", text_ctxt=i18n_contexts.id_gpencil)
        col.prop(gp_settings, "use_edit_thickness", text="Thickness")
        col.prop(gp_settings, "use_edit_uv", text="UV")

    # 3D and 2D Texture Paint.
    elif mode in {'PAINT_TEXTURE', 'PAINT_2D'}:
        container.prop(brush, "image_brush_type")

        capabilities = brush.image_paint_capabilities
        use_accumulate = capabilities.has_accumulate

        if mode == 'PAINT_2D':
            container.prop(brush, "use_paint_antialiasing")
        else:
            container.prop(brush, "use_alpha")

        if capabilities.has_accumulate:
            container.prop(brush, "use_accumulate")

        # Tool specific settings
        if brush.image_brush_type == 'SOFTEN':
            container.row().prop(brush, "direction", expand=True)
            container.prop(brush, "sharp_threshold")
            if mode == 'PAINT_2D':
                container.prop(brush, "blur_kernel_radius")
            container.prop(brush, "blur_mode")

        elif brush.image_brush_type == 'MASK':
            container.prop(brush, "weight", text="Mask Value", slider=True)

        elif brush.image_brush_type == 'CLONE':
            if mode == 'PAINT_2D':
                container.prop(settings, "clone_image", text="Image")
                container.prop(settings, "clone_alpha", text="Alpha")

        if popover:
            draw_color_jitter_panel(container, context, brush)

    # Vertex Paint #
    elif mode == 'PAINT_VERTEX':
        container.prop(brush, "vertex_brush_type")

        container.prop(brush, "use_alpha")

        # Vertex Paint Channel Output
        container.separator()
        col = container.column(align=True)
        col.label(text="Channel Output:", icon='GROUP_VCOL')

        # Channel toggle buttons for RGB channels
        row = col.row(align=True)
        row.prop(brush, "use_vertex_paint_channel_r", text="Red", icon='RGB_RED', toggle=True)
        row.prop(brush, "use_vertex_paint_channel_g", text="Green", icon='RGB_GREEN', toggle=True)
        row.prop(brush, "use_vertex_paint_channel_b", text="Blue", icon='RGB_BLUE', toggle=True)

        # TODO: Make this a "Capability"
        if brush.vertex_brush_type != 'SMEAR':
            container.prop(brush, "use_accumulate")

        container.prop(brush, "use_frontface", text="Front Faces Only")
        if popover:
            draw_color_jitter_panel(container, context, brush)

    # Weight Paint
    elif mode == 'PAINT_WEIGHT':
        container.prop(brush, "weight_brush_type")

        # TODO: Make this a "Capability"
        if brush.weight_brush_type != 'SMEAR':
            container.prop(brush, "use_accumulate")

        container.prop(brush, "use_frontface", text="Front Faces Only")

    # Sculpt Curves
    elif mode == 'SCULPT_CURVES':
        container.prop(brush, "curves_sculpt_brush_type")


def draw_auto_masking_panel(layout, brush):
    header, panel = layout.panel("auto_masking_panel", default_closed=True)
    header.label(text="Auto-Masking")

    if panel is None:
        return

    parent = panel

    automasking = brush.mesh_automasking_settings
    col = parent.column(align=True)

    col.prop(automasking, "use_automasking_topology", text="Topology")
    col.prop(automasking, "use_automasking_face_sets", text="Face Sets")

    parent.separator()

    col = parent.column(align=True)
    row = col.row()
    row.prop(automasking, "use_automasking_boundary_edges", text="Mesh Boundary")

    if automasking.use_automasking_boundary_edges:
        props = row.operator("sculpt.mask_from_boundary", text="Create Mask")
        props.settings_source = 'BRUSH'
        props.boundary_mode = 'MESH'

    row = col.row()
    row.prop(automasking, "use_automasking_boundary_face_sets", text="Face Sets Boundary")

    if automasking.use_automasking_boundary_face_sets:
        props = row.operator("sculpt.mask_from_boundary", text="Create Mask")
        props.settings_source = 'BRUSH'
        props.boundary_mode = 'FACE_SETS'

    if automasking.use_automasking_boundary_edges or automasking.use_automasking_boundary_face_sets:
        col = parent.column()
        col.use_property_split = False
        split = col.split(factor=0.4)
        col = split.column()
        split.prop(automasking, "boundary_edges_propagation_steps")

    col.separator()

    col = parent.column(align=True)
    row = col.row()
    row.prop(automasking, "use_automasking_cavity", text="Cavity")

    is_cavity_active = automasking.use_automasking_cavity or automasking.use_automasking_cavity_inverted

    if is_cavity_active:
        props = row.operator("sculpt.mask_from_cavity", text="Create Mask")
        props.settings_source = 'BRUSH'

    col.prop(automasking, "use_automasking_cavity_inverted", text="Cavity (inverted)")

    if is_cavity_active:
        col = parent.column(align=True)
        col.prop(automasking, "cavity_factor", text="Factor")
        col.prop(automasking, "cavity_blur_steps", text="Blur")

        col = parent.column()
        col.prop(automasking, "use_automasking_custom_cavity_curve", text="Custom Curve")

        if automasking.use_automasking_custom_cavity_curve:
            col.template_curve_mapping(automasking, "cavity_curve", brush=True)

    col.separator()

    col = parent.column(align=True)
    col.prop(automasking, "use_automasking_view_normal", text="View Normal")

    if automasking.use_automasking_view_normal:
        col.prop(automasking, "use_automasking_view_occlusion", text="Occlusion")
        subcol = col.column(align=True)
        subcol.active = not automasking.use_automasking_view_occlusion
        subcol.prop(automasking, "view_normal_limit", text="Limit")
        subcol.prop(automasking, "view_normal_falloff", text="Falloff")

    col = parent.column()
    col.prop(automasking, "use_automasking_start_normal", text="Area Normal")

    if automasking.use_automasking_start_normal:
        col = parent.column(align=True)
        col.prop(automasking, "start_normal_limit", text="Limit")
        col.prop(automasking, "start_normal_falloff", text="Falloff")


def _image_paint_fill_canvas(context, is_sculpt_texture_fill):
    """Image the Fill brush writes to, or None when the settings alone cannot tell."""
    space_data = context.space_data
    tool_settings = context.tool_settings
    if getattr(space_data, "type", None) == 'IMAGE_EDITOR':
        # A Material/Stack Layer canvas is multi-channel and uses brush colors, even though one
        # of its maps may be displayed in the editor. Only a plain Image canvas has one known
        # data/color target whose scalar UI can be decided here.
        if tool_settings.paint_mode.canvas_source == 'MATERIAL':
            return None
        return space_data.image
    if is_sculpt_texture_fill:
        paint_mode = tool_settings.paint_mode
        if paint_mode.canvas_source == 'IMAGE':
            return paint_mode.canvas_image
        return None
    image_paint = tool_settings.image_paint
    if image_paint.mode == 'IMAGE':
        return image_paint.canvas
    return None


def draw_image_paint_fill_expand(layout, context, brush):
    """Horizontal Face / Island / Mesh / Pixels, Loop and wireframe buttons for paint Fill."""
    is_sculpt_texture_fill = getattr(brush, 'sculpt_brush_type', None) == 'TEXTURE_FILL'
    is_image_fill = brush.image_brush_type == 'FILL'
    if not is_image_fill and not is_sculpt_texture_fill:
        return False
    is_mask_target = paint_mask_target_active(context)
    if not is_mask_target and brush.color_type != 'COLOR':
        return False
    row = layout.row()
    row.use_property_split = False
    modes = row.row(align=True)
    for mode in ('FACE', 'ISLAND', 'MESH', 'PIXELS'):
        modes.prop_enum(brush, "fill_expand", mode, text="")
    # Loop picks edges rather than faces, so it is set apart from the face expansions.
    row.separator()
    row.row(align=True).prop_enum(brush, "fill_expand", 'LOOP', text="")
    row.separator()
    row.prop(brush, "fill_show_wire", text="", icon='SHADING_WIRE', toggle=True)

    # The fill mirrors across the paint object's mesh symmetry -- the same flag the 3D
    # viewport header toggles. The 3D header draws those buttons itself, so surface them
    # only in the Image Editor, where the fill would otherwise mirror invisibly.
    if getattr(context.space_data, "type", None) == 'IMAGE_EDITOR':
        ob = context.image_paint_object or context.active_object
        if ob is not None and ob.type == 'MESH':
            row = layout.row(align=True)
            row.label(icon='MOD_MIRROR')
            sub = row.row(align=True)
            sub.scale_x = 0.6
            sub.prop(ob, "use_mesh_mirror_x", text="X", toggle=True)
            sub.prop(ob, "use_mesh_mirror_y", text="Y", toggle=True)
            sub.prop(ob, "use_mesh_mirror_z", text="Z", toggle=True)

    # The header already draws the value swatches (the Mask pair or the brush colors); a second
    # set of wide sliders there would duplicate them and push the swatches out of view. The
    # panel keeps the sliders next to the fill options.
    if context.region is not None and context.region.type == 'TOOL_HEADER':
        return True

    if is_mask_target:
        channel = _mask_alpha_channel(context, brush)
        if channel is not None:
            _draw_mask_alpha_pair(layout, channel)
        # Fill is a solid coverage by Fill Mode only: the Mask Source texture deliberately does
        # not modulate it, so neither the source selector nor its invert belongs here.
        return True

    # The fixed scalar only reaches non-color data images. A Material/Stack Layer canvas uses the
    # regular brush color and secondary color, so it must not show the grayscale value sliders;
    # the target channel there is not a single known data image.
    canvas_image = _image_paint_fill_canvas(context, is_sculpt_texture_fill)
    if canvas_image is None or not canvas_image.colorspace_settings.is_data:
        return True

    # A non-color canvas stores one scalar; two grayscale sliders describe the primary and
    # inverted fill without pretending either is an RGB color. The properties derive from the
    # active color owner (unified settings or the brush), so the sliders and the fill read the
    # same values.
    paint_panel = UnifiedPaintPanel.paint_settings(context)
    ups = paint_panel.unified_paint_settings if paint_panel is not None else None
    owner = ups if ups is not None and ups.use_unified_color else brush
    if (not hasattr(owner, "fill_value") or
            not hasattr(owner, "fill_value_secondary")):
        return True
    row = layout.row(align=True)
    row.template_material_paint_value_slider(owner, "fill_value", index=0)
    row.operator("paint.brush_colors_flip", icon='FILE_REFRESH', text="", emboss=False)
    row.template_material_paint_value_slider(owner, "fill_value_secondary", index=0)
    return True


def draw_color_settings(context, layout, brush, color_type=False):
    """Draw color wheel and gradient settings."""
    if mask_target_suppresses_color(context, brush):
        return

    ups = UnifiedPaintPanel.paint_settings(context).unified_paint_settings

    if color_type:
        row = layout.row()
        row.use_property_split = False
        if getattr(brush, 'sculpt_brush_type', None) != 'TEXTURE_FILL':
            row.prop(brush, "color_type", expand=True)

    # Color wheel
    mask_alpha = _mask_alpha_channel(context, brush)
    if mask_alpha is not None:
        # Same reason as in the sculpt brush settings: the Mask value is not a color.
        _draw_mask_alpha_pair(layout, mask_alpha)
    elif brush.color_type == 'COLOR':
        material_paint = brush.material_paint
        # PBR Paint's Base Color channel becomes the color source once it stops mirroring the
        # brush color; keep Color/Secondary Color visible but inert so the brush's own color
        # cannot be mistaken for what strokes will actually paint.
        synced_with_material_paint = (
            material_paint is None or material_paint.use_sync_base_color_with_brush
        )
        if not synced_with_material_paint:
            layout.label(text="Base Color (PBR Paint) is the color source", icon='INFO')

        col = layout.column()
        col.active = synced_with_material_paint

        UnifiedPaintPanel.prop_unified_color_picker(col, context, brush, "color", value_slider=True)

        row = col.row(align=True)
        UnifiedPaintPanel.prop_unified_color(row, context, brush, "color", text="")
        UnifiedPaintPanel.prop_unified_color(row, context, brush, "secondary_color", text="")
        row.separator()
        row.operator("paint.brush_colors_flip", icon='FILE_REFRESH', text="", emboss=False)
        row.prop(ups, "use_unified_color", text="", icon='BRUSHES_ALL')

        draw_color_jitter_panel(col, context, brush)

    # Gradient
    elif brush.color_type == 'GRADIENT':
        layout.template_color_ramp(brush, "gradient", expand=True)

        layout.use_property_split = True

        col = layout.column()

        if brush.image_brush_type == 'DRAW':
            UnifiedPaintPanel.prop_unified(
                col,
                context,
                brush,
                "secondary_color",
                unified_name="use_unified_color",
                text="Background Color",
                header=True,
            )

            col.prop(brush, "gradient_stroke_mode", text="Gradient Mapping")
            if brush.gradient_stroke_mode in {'SPACING_REPEAT', 'SPACING_CLAMP'}:
                col.prop(brush, "grad_spacing")


def paint_shape_color_props(_shape):
    """Ordered (primary, secondary) color property names of the shape tool. The color row draws its
    swatches in this order and the palette targets the same pair, so a palette click always sets
    the first swatch (Shift: the second)."""
    return "stroke_color", "fill_color"


def draw_shape_color_row(
        layout, shape, *, context=None, brush=None, header=False, show_swap=False):
    """Draw the value the shape writes, optionally followed by a compact swap button.

    Outside Mask mode these are the shape's own stroke and fill colors, in the
    ``paint_shape_color_props`` order, swapped by ``paint.shape_colors_swap``. In Mask mode the
    Mask owns the written value, so the same row shows the Alpha value pair and the swap button
    flips that pair instead.

    ``header`` keeps the swatches in a fixed-width row so they match the brush color swatch
    width (a little wider when the swap button is shown)."""
    mask_target = None
    if context is not None:
        if brush is None:
            paint = UnifiedPaintPanel.paint_settings(context)
            brush = paint.brush if paint is not None else None
        mask_target = _mask_value_target(context, brush)

    row = layout.row(align=True)
    if header:
        row.ui_units_x = 5 if show_swap else 4

    if mask_target is not None:
        # The shape's own colors never reach the mask. The Alpha pair is edited through grayscale
        # swatches; Base Color / Coverage read the brush colors.
        if mask_target[3]:
            row.template_material_paint_value_swatch(
                mask_target[0], "value", index=0, panel="PAINT_PT_material_mask_value_primary")
            row.template_material_paint_value_swatch(
                mask_target[0], "value_secondary", index=0,
                panel="PAINT_PT_material_mask_value_secondary")
        else:
            UnifiedPaintPanel.prop_unified_color(row, context, brush, "color", text="")
            UnifiedPaintPanel.prop_unified_color(
                row, context, brush, "secondary_color", text="")
        if show_swap:
            # The same operator as the X key, so the button and the shortcut cannot diverge, and
            # without the Draw/Fill brush-type poll of ``paint.brush_colors_flip`` that a shape
            # tool's brush may not satisfy.
            row.operator("paint.shape_colors_swap", text="", icon='ARROW_LEFTRIGHT')
        row.separator()
        return row

    primary, secondary = paint_shape_color_props(shape)
    row.prop(shape, primary, text="")
    row.prop(shape, secondary, text="")
    if show_swap:
        row.operator("paint.shape_colors_swap", text="", icon='ARROW_LEFTRIGHT')
    row.separator()
    return row


def paint_shape_linked_3d_object(context):
    """The object whose live 3D Sculpt Paint Shape session this Image Editor shows, or None.

    Single source of truth for "this Image Editor is linked to a 3D session" (mirrors the C++
    #image3d_linked_session): the current space must be an Image Editor in Paint/View mode without
    a Vector session of its own, showing a non-UDIM image that the active object's live session
    draws to. Everything else (the shared settings, the Transform button, the cage) keys off
    this."""
    space = getattr(context, "space_data", None)
    if space is None or space.type != 'IMAGE_EDITOR':
        return None
    if getattr(space, "mode", None) not in ('PAINT', 'VIEW'):
        return None
    # An Image Editor with its own Vector session takes priority.
    if getattr(space, "paint_shape_session_settings", None) is not None:
        return None
    image = getattr(space, "image", None)
    if image is None or image.source == 'TILED':
        return None
    ob = getattr(context, "object", None)
    if ob is None:
        return None
    if not ob.paint_shape_session_shows_image(image):
        return None
    return ob


def _paint_shape_tool_id(context):
    """Identifier of the active tool, or an empty string when there is none."""
    from bl_ui.space_toolsystem_common import ToolSelectPanelHelper
    tool = ToolSelectPanelHelper.tool_active_from_context(context)
    return tool.idname if tool else ""


def paint_shape_tool_active(context):
    """True when one of the Shape tools is the active tool in this context."""
    return _paint_shape_tool_id(context).startswith("builtin.paint_shape_")


def paint_shape_texture_preview_visible(context):
    """Whether the Mask Source texture preview is meaningful for the active tool.

    Only a Mask target uses the Mask Source, and only the Rectangle/Ellipse tools have a frame
    (#ShapeSample::shape_uv) the texture can be placed in. The textured Vector/spline shapes keep
    their own texture fills.
    """
    if context.tool_settings.paint_mode.layer_target_mode != 'MASK':
        return False
    is_line, _is_rect, is_sized = paint_shape_tool_flags(context)
    return is_sized and not is_line


def draw_paint_shape_texture_preview_popover(context, layout, *, panel):
    """Header button opening the texture preview controls, shown for Rect/Ellipse in Mask mode."""
    if not paint_shape_texture_preview_visible(context):
        return False
    shape = paint_shape_settings(context)
    layout.popover(
        panel=panel,
        text="",
        icon='IMAGE_RGB_ALPHA' if shape.use_texture_preview else 'IMAGE_DATA',
    )
    return True


def paint_shape_tool_flags(context):
    """(is_line, is_rect, is_sized) for the active Shape tool, derived from the active tool so the
    settings UI does not read the operator-only ``shape.type``."""
    tool_id = _paint_shape_tool_id(context)
    is_line = tool_id == "builtin.paint_shape_line"
    is_rect = tool_id in ("", "builtin.paint_shape_rect")
    is_sized = tool_id in ("", "builtin.paint_shape_rect", "builtin.paint_shape_ellipse")
    return is_line, is_rect, is_sized


def paint_shape_tool_has_angle(context):
    """Whether the active Shape tool has a meaningful Angle: the drawn-by-points tools (Line,
    Polyline, Curve Patch) carry their orientation in the points."""
    return _paint_shape_tool_id(context) not in (
        "builtin.paint_shape_line",
        "builtin.paint_shape_polyline",
        "builtin.paint_shape_curve",
    )


def paint_shape_settings(context):
    """The ``PaintShapeSettings`` the shape UI should edit.

    A live Image Vector session owns a private copy of the settings, exposed on its ``SpaceImage``
    as ``paint_shape_session_settings``; the UI of that space edits the copy, so settings changes in
    other spaces never reach the session. An Image Editor linked to a live 3D Sculpt shape session
    (no Vector session of its own, target image shown) instead edits that session's copy, exposed on
    the owner object as ``paint_shape_session_settings``. Every other space (other Image Editors,
    the 3D Viewport) uses the shared ``tool_settings.image_paint.shape``."""
    space = getattr(context, "space_data", None)
    if space is not None and space.type == 'IMAGE_EDITOR':
        session_settings = getattr(space, "paint_shape_session_settings", None)
        if session_settings is not None:
            return session_settings
        ob = paint_shape_linked_3d_object(context)
        if ob is not None:
            return ob.paint_shape_session_settings
    elif context.mode == 'SCULPT':
        ob = getattr(context, "object", None)
        session_settings = (getattr(ob, "paint_shape_session_settings", None)
                            if ob is not None else None)
        if session_settings is not None:
            return session_settings
    return context.tool_settings.image_paint.shape


def paint_shape_handles_owner(context):
    """(owner, is_image_session) whose live shape session exposes handle editing, or (None, False).

    The live Vector session owns the handle-edit flag: the Image Editor's own session exposes it
    on ``space_data``, while a 3D Sculpt session (shown directly or linked into an Image Editor)
    exposes it on the active object."""
    space = getattr(context, "space_data", None)
    if space is not None and space.type == 'IMAGE_EDITOR':
        if getattr(space, "paint_shape_session_settings", None) is not None:
            if getattr(space, "paint_shape_handles_available", False):
                return space, True
            return None, False
        ob = paint_shape_linked_3d_object(context)
        if ob is not None and getattr(ob, "paint_shape_handles_available", False):
            return ob, False
        return None, False
    if context.mode == 'SCULPT':
        ob = getattr(context, "object", None)
        if (ob is not None and
                getattr(ob, "paint_shape_session_settings", None) is not None and
                getattr(ob, "paint_shape_handles_available", False)):
            return ob, False
    return None, False


def draw_paint_shape_handles_controls(context, layout):
    """Handles toggle of the live shape session, plus point type / delete while it is on.

    Mirrors the Curve stroke method's editable handles: the toggle shows the Bézier handles of
    every point of the active shape; the point buttons act on the selected point (V and
    Del/Backspace do the same in the viewport, Ctrl+Click adds a point on a segment)."""
    owner, is_image_session = paint_shape_handles_owner(context)
    if owner is None:
        return

    layout.prop(owner, "paint_shape_handles_active",
                text="Handles", icon='IPO_BEZIER', toggle=True)
    if not owner.paint_shape_handles_active:
        return

    row = layout.row(align=True)
    if is_image_session:
        op_type = "paint.image_shape_point_type"
        op_delete = "paint.image_shape_point_delete"
    else:
        op_type = "sculpt.paint_shape_point_type"
        op_delete = "sculpt.paint_shape_point_delete"
    row.operator(op_type, text="Vector", icon='HANDLE_VECTOR').type = 'VECTOR'
    row.operator(op_type, text="Auto", icon='HANDLE_AUTO').type = 'AUTO'
    row.operator(op_delete, text="Delete Point", icon='X')


def draw_paint_shape_extra_options(context, layout, shape):
    """The rarer Shape settings, shown in the header's Options popover and in the Active Tool's
    Shape Options subpanel: the rectangle/ellipse default size, the stroke alignment, the
    non-uniform corner radii and the textures. The tool header shows only the main fields."""
    is_line, is_rect, is_sized = paint_shape_tool_flags(context)
    if is_sized:
        sub = layout.column(align=True)
        sub.prop(shape, "size", index=0, text="Size X")
        sub.prop(shape, "size", index=1, text="Size Y")
    if not is_line:
        layout.prop(shape, "stroke_align", text="Align")
    if is_rect:
        if not shape.use_uniform_corners:
            sub = layout.column(align=True)
            sub.prop(shape, "corner_radius", index=0, text="Top Left")
            sub.prop(shape, "corner_radius", index=1, text="Top Right")
            sub.prop(shape, "corner_radius", index=2, text="Bottom Right")
            sub.prop(shape, "corner_radius", index=3, text="Bottom Left")
        layout.prop(shape, "use_uniform_corners", text="Uniform Corners")

    draw_paint_shape_texture_options(context, layout, shape)


def draw_paint_shape_options_subpanel(context, layout, shape):
    """The Shape Options subpanel of the Active Tool panel: the rarer settings of
    #draw_paint_shape_extra_options, collapsed under the main fields."""
    header, panel = layout.panel("paint_shape_options", default_closed=True)
    header.label(text="Shape Options")
    if panel:
        draw_paint_shape_extra_options(context, panel, shape)


def draw_paint_shape_texture_options(context, layout, shape):
    """The texture fill/stroke and the shared Curve Pattern of the Shape tools, shown in the
    tool popover and the Active Tool subpanel (through #draw_paint_shape_extra_options)."""
    if shape.use_fill:
        draw_paint_shape_texture_part(layout, shape, "fill_texture")
    if shape.use_stroke:
        draw_paint_shape_texture_part(layout, shape, "stroke_texture")
    if (shape.fill_type == 'TEXTURE' and shape.fill_texture.source == 'CURVE_PATTERN') or \
       (shape.stroke_type == 'CURVE_PATTERN' and shape.use_stroke):
        draw_paint_shape_curve_pattern(layout, shape)


def draw_paint_shape_texture_part(layout, shape, texture_prop):
    """One part's Texture section: the type selector, the source picker and, in a Settings
    subpanel, the mapping controls."""
    col = layout.column(align=True)
    is_fill = texture_prop == "fill_texture"
    if is_fill:
        # Two buttons in one row (Solid / Texture) instead of a dropdown.
        col.label(text="Fill")
        col.row(align=True).prop(shape, "fill_type", expand=True)
        if shape.fill_type != 'TEXTURE':
            return
    else:
        col.prop(shape, "stroke_type", text="Stroke")
        if shape.stroke_type not in ('TEXTURE', 'CURVE_PATTERN'):
            return

    tex = getattr(shape, texture_prop)
    col.prop(tex, "source", text="Source")
    if tex.source == 'IMAGE':
        # The Image Browser row: click opens the asset shelf popover, dropping an image on it
        # (Asset Browser, Outliner, file system) assigns it.
        col.template_ID_browser(
            tex,
            "image",
            new="image.new",
            open="image.open",
            text=iface_("Drop image: {:s}").format(iface_("Fill") if is_fill else iface_("Stroke")),
            image_filter='PAINT_SOURCE',
            use_users=False,
        )
    elif tex.source == 'MATERIAL':
        # The Shape keeps its own material source, independent of the brush's Brush Material:
        # Fill and Stroke each assign and bake their own #PaintShapeTexture material/layer.
        col.prop(tex, "material_source_kind", expand=True)
        if tex.material_source_kind == 'DEFAULT':
            col.template_ID_browser(
                tex,
                "material",
                text=iface_("Drop material"),
                use_users=False,
            )
        else:
            col.template_ID_browser(
                tex,
                "layer_owner",
                text=iface_("Drop layer material"),
                filter_type="PAINT_IDF_layer_material",
                use_users=False,
            )
            layer_owner = tex.layer_owner
            if layer_owner is None:
                col.label(text="Pick a layered material", icon='INFO')
            elif not layer_owner.is_layered:
                # The picker filters these out; this covers a file saved with an owner that has
                # since lost its stack.
                col.label(text="Layer Material must be a layered material", icon='ERROR')
            else:
                col.prop(tex, "layer_source_scope", expand=True)
                if tex.layer_source_scope == 'ROW':
                    row_item = layer_owner.paint_layers.find(tex.layer_marker) \
                        if tex.layer_marker else None
                    col.context_pointer_set("shape_texture", tex)
                    col.operator(
                        "paint.brush_layer_source_row_search",
                        text=row_item.name if row_item is not None else iface_("Select Layer Row"),
                        icon='VIEWZOOM',
                    )
    elif tex.source == 'BRUSH':
        col.label(text="Uses the brush's channel sources", icon='INFO')
    elif tex.source == 'CURVE_PATTERN':
        # The tile itself is drawn by draw_paint_shape_curve_pattern.
        return
    elif tex.source == 'TEXTURE':
        col.label(text="Procedural textures are not composited yet", icon='ERROR')
        return

    header, panel = layout.panel("paint_shape_{:s}_settings".format(texture_prop), default_closed=True)
    header.label(text="Settings")
    if not panel:
        return
    col = panel.column(align=True)
    if tex.source == 'IMAGE':
        col.prop(tex, "image_channel", text="Channel")
    col.prop(tex, "mapping", text="Mapping")
    if tex.mapping == 'FIT':
        col.prop(tex, "fit_mode", text="Fit")
        col.prop(tex, "repeat", index=0, text="Repeat X")
        col.prop(tex, "repeat", index=1, text="Repeat Y")
    elif tex.mapping == 'MASK':
        col.prop(tex, "anchor", text="Anchor")
        row = col.row(align=True)
        row.prop(tex, "scale", index=0, text="Scale X")
        row.prop(tex, "scale", index=1, text="Y")
        col.prop(tex, "use_uniform_scale", text="Uniform Scale")
        col.prop(tex, "tile_x", text="Tile X")
        col.prop(tex, "tile_y", text="Tile Y")
        col.prop(tex, "mirror", text="Mirror")
    elif tex.mapping == 'ALONG':
        col.prop(tex, "tile_length", text="Tile Length")
        col.prop(tex, "whole_repeats", text="Fit Whole Repeats")
        col.prop(tex, "rotate_90", text="Rotate 90°")

    col.prop(tex, "angle", text="Angle")
    col.prop(tex, "offset", index=0, text="Offset X")
    col.prop(tex, "offset", index=1, text="Offset Y")
    col.prop(tex, "flip_x", text="Flip X")
    col.prop(tex, "flip_y", text="Flip Y")
    col.prop(tex, "opacity", text="Opacity", slider=True)
    col.prop(tex, "use_tint", text="Tint")


def draw_paint_shape_curve_pattern(layout, shape):
    """The shared Curve Pattern tile settings."""
    header, panel = layout.panel("paint_shape_curve_pattern", default_closed=True)
    header.label(text="Curve Pattern")
    if not panel:
        return
    pattern = shape.curve_pattern
    col = panel.column()
    col.prop(shape, "curve_source_mode", text="Source")
    if shape.curve_source_mode == 'OBJECT':
        col.prop(shape, "curve_source_object")
    else:
        col.prop(shape, "curve_source_collection")
    col.prop(pattern, "mode", expand=True)
    col.prop(pattern, "line_width", text="Line Width", slider=True)
    col.prop(pattern, "resolution")
    col.prop(pattern, "crop_min_x", text="Crop Min X")
    col.prop(pattern, "crop_min_y", text="Crop Min Y")
    col.prop(pattern, "crop_max_x", text="Crop Max X")
    col.prop(pattern, "crop_max_y", text="Crop Max Y")
    col.prop(pattern, "wrap_crossing", text="Wrap Crossing")
    col.prop(pattern, "use_sdf_relief", text="Relief")
    col.prop(pattern, "world_space", text="World Space")


def _brush_texture_for_slot(brush, tex_slot):
    if tex_slot == brush.texture_slot:
        return brush.texture
    if tex_slot == brush.mask_texture_slot:
        return brush.mask_texture
    if tex_slot == brush.face_set_color_texture_slot:
        return brush.face_set_color_texture
    return brush.texture


def draw_brush_texture_image_grid(layout, tex_slot, display_mode, is_popover=False):
    """
    Draw either the compact asset image grid or the legacy ID preview list,
    per the panel's `*_grid_display_*` tool setting.
    """
    col = layout.column()
    if display_mode == 'ASSET_GRID':
        col.template_asset_image_grid(tex_slot, "texture", is_popover=is_popover)
    else:
        col.template_ID_preview(tex_slot, "texture", new="texture.new", rows=3, cols=8)
    return col


def draw_brush_texture_properties(layout, brush, sculpt, *, default_closed=True):
    header, panel = layout.panel("brush_texture_properties", default_closed=default_closed)
    header.label(text="Properties")
    if panel:
        brush_texture_settings(panel, brush, sculpt)


def draw_brush_mask_texture_properties(layout, brush, *, default_closed=True):
    header, panel = layout.panel("brush_mask_texture_properties", default_closed=default_closed)
    header.label(text="Properties")
    if panel:
        brush_mask_texture_settings(panel, brush)


# Used in both the View3D toolbar and texture properties
def brush_texture_settings(layout, brush, sculpt, tex_slot=None):
    if tex_slot is None:
        tex_slot = brush.texture_slot

    layout.use_property_split = True
    layout.use_property_decorate = False

    # map_mode
    layout.prop(tex_slot, "map_mode", text="Mapping")

    # Roll is sculpt-only. `sculpt` is this function's third parameter and is truthy only in a
    # sculpt context: callers pass `context.sculpt_object` (space_view3d_toolbar.py:797,
    # properties_texture.py:729) or a literal 0 from the image editor (space_image.py:1362).
    if sculpt and brush.stroke_method == 'ROLL':
        row = layout.row()
        row.active = brush.use_pressure_size
        row.prop(brush, "use_roll_pressure_scale", text="Pressure Scale")
        layout.prop(brush, "use_roll_edit_after", text="Edit After Stroke")

    layout.separator()

    brush_texture = _brush_texture_for_slot(brush, tex_slot)
    if tex_slot.map_mode == 'STENCIL':
        if brush_texture and brush_texture.type == 'IMAGE':
            layout.operator("brush.stencil_fit_image_aspect").mask = False
        layout.operator("brush.stencil_reset_transform").mask = False
        # Substance Painter-like Stencil Tiling: repeat the stencil past its bounds instead of
        # cutting off.
        tiling_col = layout.column(heading="Tiling", align=True)
        tiling_col.prop(tex_slot, "use_stencil_tile_x", text="X")
        tiling_col.prop(tex_slot, "use_stencil_tile_y", text="Y")

    # angle and texture_angle_source
    if tex_slot.has_texture_angle:
        col = layout.column()
        col.prop(tex_slot, "angle", text="Angle")
        if tex_slot.has_texture_angle_source:
            col.prop(tex_slot, "use_rake", text="Rake")

            if brush.brush_capabilities.has_random_texture_angle and tex_slot.has_random_texture_angle:
                if sculpt:
                    if brush.sculpt_capabilities.has_random_texture_angle:
                        col.prop(tex_slot, "use_random", text="Random")
                        if tex_slot.use_random:
                            col.prop(tex_slot, "random_angle", text="Random Angle")
                else:
                    col.prop(tex_slot, "use_random", text="Random")
                    if tex_slot.use_random:
                        col.prop(tex_slot, "random_angle", text="Random Angle")

    # scale and offset
    layout.prop(tex_slot, "offset")
    layout.prop(tex_slot, "scale")

    if brush.texture and brush.texture.type == 'IMAGE' and tex_slot.map_mode not in {'STENCIL', '3D'}:
        layout.prop(tex_slot, "use_preserve_aspect")

    # Flip and invert the stamp content (Invert Alpha style controls). The random flips draw per
    # stamp, so they have no effect without a texture either. The '3D' mapping samples the texture
    # in object space and takes no flip, so the handles would do nothing; the invert still applies
    # to the sampled value there.
    if tex_slot.texture is not None:
        if tex_slot.map_mode != '3D':
            col = layout.column(heading="Flip", align=True)
            col.prop(tex_slot, "use_flip_x", text="X")
            col.prop(tex_slot, "use_flip_y", text="Y")
            col.prop(tex_slot, "use_random_flip_x", text="Random X")
            col.prop(tex_slot, "use_random_flip_y", text="Random Y")
        layout.prop(brush, "use_texture_invert", text="Invert")

    if sculpt:
        # texture_sample_bias
        layout.prop(brush, "texture_sample_bias", slider=True, text="Sample Bias")

        if brush.sculpt_brush_type == 'DRAW':
            col = layout.column()
            col.active = tex_slot.map_mode == 'AREA_PLANE'
            col.prop(brush, "use_color_as_displacement", text="Vector Displacement")

            if brush.use_color_as_displacement and tex_slot.map_mode == 'AREA_PLANE':
                row = col.row(heading="VDM Flip", align=True)
                row.prop(tex_slot, "vdm_flip_x", text="X", toggle=True)
                row.prop(tex_slot, "vdm_flip_y", text="Y", toggle=True)

            # Insert Mesh is not supported on multires objects, so it is hidden entirely
            # rather than merely disabled.
            if not any(m.type == 'MULTIRES' for m in sculpt.modifiers):
                col.prop(brush, "use_insert_mesh", text="Insert Mesh")
                sub = col.column()
                sub.active = brush.use_insert_mesh
                sub.prop(brush, "use_insert_into_active", text="Into Target Mesh")
                row = sub.row()
                row.prop(brush, "vdm_insert_quality", text="Quality", expand=True)
                row = sub.row()
                row.prop(brush, "vdm_insert_method", text="Method", expand=True)


def brush_mask_texture_settings(layout, brush):
    mask_tex_slot = brush.mask_texture_slot

    layout.use_property_split = True
    layout.use_property_decorate = False

    # map_mode
    layout.row().prop(mask_tex_slot, "mask_map_mode", text="Mask Mapping")

    if mask_tex_slot.map_mode == 'STENCIL':
        if brush.mask_texture and brush.mask_texture.type == 'IMAGE':
            layout.operator("brush.stencil_fit_image_aspect").mask = True
        layout.operator("brush.stencil_reset_transform").mask = True
        tiling_col = layout.column(heading="Tiling", align=True)
        tiling_col.prop(mask_tex_slot, "use_stencil_tile_x", text="X")
        tiling_col.prop(mask_tex_slot, "use_stencil_tile_y", text="Y")

    col = layout.column()
    col.prop(brush, "use_pressure_masking", text="Pressure Masking")
    # angle and texture_angle_source
    if mask_tex_slot.has_texture_angle:
        col = layout.column()
        col.prop(mask_tex_slot, "angle", text="Angle")
        if mask_tex_slot.has_texture_angle_source:
            col.prop(mask_tex_slot, "use_rake", text="Rake")

            if brush.brush_capabilities.has_random_texture_angle and mask_tex_slot.has_random_texture_angle:
                col.prop(mask_tex_slot, "use_random", text="Random")
                if mask_tex_slot.use_random:
                    col.prop(mask_tex_slot, "random_angle", text="Random Angle")

    # scale and offset
    col.prop(mask_tex_slot, "offset")
    col.prop(mask_tex_slot, "scale")

    if brush.mask_texture and brush.mask_texture.type == 'IMAGE' and mask_tex_slot.map_mode != 'STENCIL':
        col.prop(mask_tex_slot, "use_preserve_aspect")


def brush_basic_texpaint_settings(layout, context, brush, *, compact=False):
    """Draw Tool Settings header for Vertex Paint and 2D and 3D Texture Paint modes."""
    capabilities = brush.image_paint_capabilities
    is_mask_target = paint_mask_target_active(context)
    is_erase_mask = paint_mask_target_erase_brush(context, brush)

    draw_image_paint_fill_expand(layout, context, brush)

    if ((capabilities.has_color or is_erase_mask) and
            not mask_target_suppresses_color(context, brush)):
        if not draw_mask_alpha_swatches(layout, context, brush):
            material_paint = brush.material_paint
            row = layout.row(align=True)
            # Mask Source Base Color / Coverage reads the brush colors even when the brush paints
            # material channels that are not synced to them, so keep the swatches editable there.
            if not is_mask_target:
                row.active = (material_paint is None or
                              material_paint.use_sync_base_color_with_brush)
            row.ui_units_x = 4
            UnifiedPaintPanel.prop_unified_color(row, context, brush, "color", text="")
            UnifiedPaintPanel.prop_unified_color(row, context, brush, "secondary_color", text="")
            row.separator()
        if not is_erase_mask:
            layout.prop(brush, "blend", text="" if compact else iface_("Blend"), translate=False)

    UnifiedPaintPanel.prop_unified(
        layout,
        context,
        brush,
        "size",
        pressure_name="use_pressure_size",
        unified_name="use_unified_size",
        slider=True,
        text="Size",
        header=True,
    )
    UnifiedPaintPanel.prop_unified(
        layout,
        context,
        brush,
        "strength",
        pressure_name="use_pressure_strength",
        unified_name="use_unified_strength",
        header=True,
    )


def brush_basic__draw_color_selector(context, layout, brush, gp_settings):
    tool_settings = context.scene.tool_settings
    settings = tool_settings.gpencil_paint
    ma = gp_settings.material

    row = layout.row(align=True)
    if not gp_settings.use_material_pin:
        ma = context.object.active_material
    icon_id = 0
    txt_ma = ""
    if ma:
        ma.id_data.preview_ensure()
        if ma.id_data.preview:
            icon_id = ma.id_data.preview.icon_id
            txt_ma = ma.name
            maxw = 25
            if len(txt_ma) > maxw:
                txt_ma = txt_ma[:maxw - 5] + '..' + txt_ma[-3:]

    sub = row.row(align=True)
    sub.enabled = not gp_settings.use_material_pin
    sub.ui_units_x = 8
    sub.popover(
        panel="TOPBAR_PT_grease_pencil_materials",
        text=txt_ma,
        translate=False,
        icon_value=icon_id,
    )

    row.prop(gp_settings, "use_material_pin", text="")

    if brush.gpencil_brush_type in {'DRAW', 'FILL'}:
        row.separator(factor=1.0)
        sub_row = row.row(align=True)
        pin_draw_mode = gp_settings.pin_draw_mode
        sub_row.enabled = not pin_draw_mode
        if pin_draw_mode:
            sub_row.prop_enum(gp_settings, "brush_draw_mode", 'MATERIAL', text="", icon='MATERIAL')
            sub_row.prop_enum(gp_settings, "brush_draw_mode", 'VERTEXCOLOR', text="", icon='VPAINT_HLT')
        else:
            sub_row.prop_enum(settings, "color_mode", 'MATERIAL', text="", icon='MATERIAL')
            sub_row.prop_enum(settings, "color_mode", 'VERTEXCOLOR', text="", icon='VPAINT_HLT')

        show_vertex_color = ((not pin_draw_mode) and settings.color_mode == 'VERTEXCOLOR') or \
            (pin_draw_mode and gp_settings.brush_draw_mode == 'VERTEXCOLOR')

        if show_vertex_color:
            sub_row = row.row(align=True)
            sub_row.enabled = show_vertex_color
            sub_row.scale_x = 0.8
            sub_row.prop_with_popover(brush, "color", text="", panel="TOPBAR_PT_grease_pencil_vertex_color")
        row.prop(gp_settings, "pin_draw_mode", text="")


def brush_basic_grease_pencil_paint_settings(layout, context, brush, props, *, compact=False):
    gp_settings = brush.gpencil_settings
    paint = context.tool_settings.gpencil_paint
    tool = context.workspace.tools.from_space_view3d_mode(context.mode, create=False)
    if gp_settings is None:
        return

    is_primitive_tool = tool.idname in {
        "builtin.arc",
        "builtin.curve",
        "builtin.line",
        "builtin.box",
        "builtin.circle",
        "builtin.polyline",
    }

    grease_pencil_brush_type = brush.gpencil_brush_type

    if grease_pencil_brush_type in {'DRAW', 'ERASE', 'TINT'} or is_primitive_tool:
        size = "size"
        if brush.use_locked_size == 'SCENE' and (grease_pencil_brush_type == 'DRAW' or is_primitive_tool):
            size = "unprojected_size"
        row = layout.row(align=True)
        row.prop(brush, size, slider=True, text="Size")
        row.prop(brush, "use_pressure_size", text="")
        if not compact:
            row.prop(
                paint,
                "show_size_curve",
                text="",
                icon='DOWNARROW_HLT' if paint.show_size_curve else 'RIGHTARROW',
                emboss=False,
            )
            if paint.show_size_curve:
                col = layout.column()
                col.active = brush.use_pressure_size
                col.template_curve_mapping(gp_settings, "curve_sensitivity", brush=True, show_presets=True)

        row = layout.row(align=True)
        row.prop(brush, "strength", slider=True, text="Strength")
        row.prop(brush, "use_pressure_strength", text="")
        if not compact:
            row.prop(
                paint,
                "show_strength_curve",
                text="",
                icon='DOWNARROW_HLT' if paint.show_strength_curve else 'RIGHTARROW',
                emboss=False,
            )
            if paint.show_strength_curve:
                col = layout.column()
                col.active = brush.use_pressure_strength
                col.template_curve_mapping(gp_settings, "curve_strength", brush=True, show_presets=True)

    if props:
        layout.prop(props, "subdivision")

    # Brush details
    if is_primitive_tool:
        row = layout.row(align=True)
        if context.region.type == 'TOOL_HEADER':
            row.prop_enum(brush.gpencil_settings, "stroke_type", 'STROKE', text="", icon='GP_DRAW_STROKE')
            row.prop_enum(brush.gpencil_settings, "stroke_type", 'FILL', text="", icon='GP_DRAW_FILL')
            row.prop_enum(brush.gpencil_settings, "stroke_type", 'BOTH', text="", icon='GP_DRAW_BOTH')
        else:
            row.prop(brush.gpencil_settings, "stroke_type")

        row = layout.row(align=True)
        if context.region.type == 'TOOL_HEADER':
            row.prop(gp_settings, "caps_type", text="", expand=True)
        else:
            row.prop(gp_settings, "caps_type", text="Caps Type")

        row = layout.row(align=True)
        settings = context.tool_settings.gpencil_sculpt
        if compact:
            row.prop(settings, "use_thickness_curve", text="", icon='SPHERECURVE')
            sub = row.row(align=True)
            sub.active = settings.use_thickness_curve
            sub.popover(
                panel="TOPBAR_PT_gpencil_primitive",
                text="Thickness Profile",
            )
        else:
            row.prop(settings, "use_thickness_curve", text="Use Thickness Profile")
            sub = row.row(align=True)
            if settings.use_thickness_curve:
                # Pressure curve.
                layout.template_curve_mapping(settings, "thickness_primitive_curve", brush=True)
    elif grease_pencil_brush_type == 'DRAW':
        row = layout.row(align=True)
        if compact:
            row.prop_enum(brush.gpencil_settings, "stroke_type", 'STROKE', text="", icon='GP_DRAW_STROKE')
            row.prop_enum(brush.gpencil_settings, "stroke_type", 'FILL', text="", icon='GP_DRAW_FILL')
            row.prop_enum(brush.gpencil_settings, "stroke_type", 'BOTH', text="", icon='GP_DRAW_BOTH')
        else:
            row.prop(brush.gpencil_settings, "stroke_type")

        row = layout.row(align=True)
        if compact:
            row.prop(gp_settings, "caps_type", text="", expand=True)
        else:
            row.prop(gp_settings, "caps_type", text="Caps Type")
    elif brush.gpencil_brush_type == 'FILL':
        use_property_split_prev = layout.use_property_split
        if compact:
            row = layout.row(align=True)
            row.prop(gp_settings, "fill_direction", text="", expand=True)
        else:
            layout.use_property_split = False
            row = layout.row(align=True)
            row.prop(gp_settings, "fill_direction", expand=True)

        row = layout.row(align=True)
        if gp_settings.fill_solver == 'PIXEL':
            row = layout.row(align=True)
            row.prop(gp_settings, "fill_factor")
            row = layout.row(align=True)
            row.prop(gp_settings, "dilate")
            row = layout.row(align=True)
            row.prop(brush, "size", text="Thickness")
            layout.use_property_split = use_property_split_prev
        else:
            size = "size"
            if brush.use_locked_size == 'SCENE':
                size = "unprojected_size"
            row = layout.row(align=True)
            row.prop(brush, size, slider=True, text="Size")
    elif grease_pencil_brush_type == 'ERASE':
        layout.prop(gp_settings, "eraser_mode", expand=True)
        layout.prop(gp_settings, "use_active_layer_only")
        if gp_settings.eraser_mode in {'HARD', 'SOFT'}:
            layout.prop(gp_settings, "use_keep_caps_eraser")
    elif grease_pencil_brush_type == 'TINT':
        if context.region.type == 'TOOL_HEADER':
            row = layout.row(align=True)
            row.prop_enum(gp_settings, "vertex_mode", 'STROKE', text="", icon='GP_DRAW_STROKE')
            row.prop_enum(gp_settings, "vertex_mode", 'FILL', text="", icon='GP_DRAW_FILL')
            row.prop_enum(gp_settings, "vertex_mode", 'BOTH', text="", icon='GP_DRAW_BOTH')
        else:
            layout.prop(gp_settings, "vertex_mode", text="Stroke Mode")

        layout.popover("VIEW3D_PT_tools_brush_falloff")
        layout.prop(gp_settings, "use_active_layer_only")


def brush_basic_grease_pencil_weight_settings(layout, context, brush, *, compact=False):
    UnifiedPaintPanel.prop_unified(
        layout,
        context,
        brush,
        "size",
        pressure_name="use_pressure_size",
        unified_name="use_unified_size",
        text="Size",
        slider=True,
        header=compact,
    )

    capabilities = brush.sculpt_capabilities
    pressure_name = "use_pressure_strength" if capabilities.has_strength_pressure else None
    UnifiedPaintPanel.prop_unified(
        layout,
        context,
        brush,
        "strength",
        pressure_name=pressure_name,
        unified_name="use_unified_strength",
        text="Strength",
        header=compact,
    )

    if brush.gpencil_weight_brush_type in {'WEIGHT'}:
        UnifiedPaintPanel.prop_unified(
            layout,
            context,
            brush,
            "weight",
            unified_name="use_unified_weight",
            text="Weight",
            slider=True,
            header=compact,
        )
        layout.prop(brush, "direction", expand=True, text="" if compact else "Direction")


def brush_basic_grease_pencil_vertex_settings(layout, context, brush, *, compact=False):
    if brush.gpencil_vertex_brush_type == 'DRAW':
        layout.prop(brush, "blend", text="Blend")
        layout.separator()

    UnifiedPaintPanel.prop_unified(
        layout,
        context,
        brush,
        "size",
        pressure_name="use_pressure_size",
        unified_name="use_unified_size",
        text="Size",
        slider=True,
        header=compact,
    )

    if brush.gpencil_vertex_brush_type in {'DRAW', 'BLUR', 'SMEAR'}:
        UnifiedPaintPanel.prop_unified(
            layout,
            context,
            brush,
            "strength",
            pressure_name="use_pressure_strength",
            unified_name="use_unified_strength",
            text="Strength",
            header=compact,
        )

    gp_settings = brush.gpencil_settings
    if brush.gpencil_vertex_brush_type in {'DRAW', 'REPLACE'}:
        if context.region.type == 'TOOL_HEADER':
            row = layout.row(align=True)
            row.prop_enum(gp_settings, "vertex_mode", 'STROKE', text="", icon='GP_DRAW_STROKE')
            row.prop_enum(gp_settings, "vertex_mode", 'FILL', text="", icon='GP_DRAW_FILL')
            row.prop_enum(gp_settings, "vertex_mode", 'BOTH', text="", icon='GP_DRAW_BOTH')
        else:
            layout.prop(gp_settings, "vertex_mode", text="Stroke Mode")


class PAINT_PT_material_paint_channel_visibility(bpy.types.Panel):
    bl_label = "Visible Channels"
    bl_space_type = 'VIEW_3D'
    bl_region_type = 'HEADER'
    bl_ui_units_x = 10

    def draw(self, context):
        draw_material_paint_visibility_popover(
            context, self.layout, material_paint_visible_channels_owner(context),
            context.tool_settings.paint_mode,
        )


def _paint_brush_resolve(context):
    """The paint settings a value popover draws from, and the brush whose channels it edits.

    Either member can be None. #UnifiedPaintPanel.paint_settings can miss inside a popover (its
    paint-mode resolution is lost through the tool header, and a Properties-editor layer popover
    has no paint mode at all), so the paint modes' own settings are the fallback. The paint is
    returned even without a brush: it still owns the palette the value popovers show.
    """
    paint = UnifiedPaintPanel.paint_settings(context)
    brush = getattr(paint, "brush", None) if paint is not None else None
    if brush is not None:
        return paint, brush
    for attr in ("sculpt", "image_paint", "vertex_paint", "weight_paint"):
        fallback = getattr(context.tool_settings, attr, None)
        fallback_brush = getattr(fallback, "brush", None) if fallback is not None else None
        if fallback_brush is not None:
            return fallback, fallback_brush
        if paint is None and fallback is not None:
            # Keep looking for a brush, but remember the first available paint for the palette.
            paint = fallback
    return paint, None


def _value_palette_section_draw(layout, context, record, target_prop):
    """Collapsible Color Palette section writing a swatch click into ``record``'s ``target_prop``.

    The palette below the scalar value sliders of the value popovers: a swatch writes its color
    into the target color property (a channel's gray ``value_color`` turns back into the channel
    value through its RNA setter). Collapsed by default, as in the paint context menus. The tool
    palette is shown, like #ColorPalettePanel: a Python popover cannot reach the per-picker palette
    of a C color picker.
    """
    # The palette hangs off the Paint, so the brush half is not needed here.
    paint, _brush = _paint_brush_resolve(context)
    if paint is None:
        return
    header, body = layout.panel("color_palette", default_closed=True)
    header.label(text="Color Palette", icon='COLOR')
    if not body:
        return
    body.template_ID(paint, "palette", new="palette.new")
    if paint.palette:
        body.template_palette(
            paint, "palette",
            show_empty_message=True,
            show_sort_buttons=False,
            target_data=record,
            target_property=target_prop,
        )


def _layer_value_record_resolve(context, channel_id):
    """The stack layer's record for \a channel_id that a layer value popover edits, or None.

    The swatch publishes its record on the layout context (#_draw_channel_subpanel_header), which
    the popover inherits through the button; that is the only way to reach a layer which is not the
    active one, or a material other than the active slot's (a pinned Properties editor). Without
    the pointer, the record is looked up the way the Layer Material tab finds its owner.
    """
    record = getattr(context, "material_paint_layer_channel", None)
    if record is not None and record.channel == channel_id:
        return record
    material = context.material
    if material is None:
        ob = context.object
        material = ob.active_material if ob is not None else None
    if material is None or not material.is_layered:
        return None
    layer = material.paint_layers.active
    if layer is None:
        return None
    for record in layer.channels:
        if record.channel == channel_id:
            return record
    return None


class _MaterialChannelValuePopover:
    # Not a registered type itself: subclassing a registered Panel would unregister its `draw`
    # (see #_MaterialMaskValuePopover). TOPBAR/HEADER is the space popover-only panels use so they
    # resolve from every editor's header.
    bl_space_type = 'TOPBAR'
    bl_region_type = 'HEADER'
    bl_ui_units_x = 10

    # 'brush' resolves the record from the active brush's #BrushMaterialPaint, 'layer' from the
    # record the channel view published, falling back to the active material's active stack layer
    # (see #_layer_value_record_resolve).
    _owner = 'brush'
    # The channel the record is picked by; one panel per channel so the palette sub-panel's
    # expanded/collapsed state is remembered per channel (panels are keyed by idname).
    _channel_id = 'METALLIC'
    # The record's scalar property ('value' is an array for a brush, 'value_scalar' a plain float
    # for a layer) and the gray color property a palette swatch writes.
    _value_prop = 'value'
    _color_prop = 'value_color'

    def _record_resolve(self, context):
        """The channel record this popover edits, or None when there is nothing to edit.

        The popover cannot see the swatch button that opened it, so the record comes from the
        context: a layer publishes its own record there, a brush is the active paint mode's.
        """
        if self._owner == 'layer':
            return _layer_value_record_resolve(context, self._channel_id)
        _paint, brush = _paint_brush_resolve(context)
        material_paint = brush.material_paint if brush is not None else None
        if material_paint is None:
            return None
        for record in material_paint.channels:
            if record.channel == self._channel_id:
                return record
        return None

    def draw(self, context):
        record = self._record_resolve(context)
        if record is None:
            return
        layout = self.layout
        # Index 0 for a plain float as well: #template_material_paint_value_slider takes only 0
        # for a non-array property, and a brush's `value` is an array whose value sits at 0.
        layout.template_material_paint_value_slider(record, self._value_prop, index=0)
        layout.separator()
        _value_palette_section_draw(layout, context, record, self._color_prop)


class _MaterialMaskValuePopover:
    # Not a registered type itself: subclassing a registered Panel would unregister its `draw`.
    # TOPBAR/HEADER is the space popover-only panels use so they resolve from every editor's
    # header: with a concrete space type the panel's poll fails elsewhere and `Layout::popover`
    # then draws the swatch button disabled (see #Layout::popover's !ok branch).
    #
    # Each panel names the gray color property a palette swatch writes -- 'value_color' for the
    # primary one, 'value_secondary_color' for the secondary one, so the two never target the
    # pair's same value. Like `_prop_name` there is no default: a new panel cannot silently write
    # the primary value.
    bl_space_type = 'TOPBAR'
    bl_region_type = 'HEADER'
    bl_ui_units_x = 10

    def draw(self, context):
        _paint, brush = _paint_brush_resolve(context)
        channel = _mask_alpha_channel(context, brush)
        if channel is None:
            return
        layout = self.layout
        layout.template_material_paint_value_slider(channel, self._prop_name, index=0)
        layout.separator()
        _value_palette_section_draw(layout, context, channel, self._color_prop)


class PAINT_PT_material_mask_value_primary(_MaterialMaskValuePopover, bpy.types.Panel):
    bl_label = "Mask Value"
    _prop_name = "value"
    _color_prop = "value_color"


class PAINT_PT_material_mask_value_secondary(_MaterialMaskValuePopover, bpy.types.Panel):
    bl_label = "Mask Secondary Value"
    _prop_name = "value_secondary"
    _color_prop = "value_secondary_color"


def _mask_item_value_item_resolve(context):
    """The mask item a Mask panel's value popover edits, or None.

    The swatch publishes the item on the layout context (see `draw_material_mask_item`), which the
    popover inherits through the button: that is how a correction, or a mask of a row that is not
    the active one, is reached. This is a layout-context pointer, not a `bpy.context` screen member
    and not registered anywhere; nothing outside that button hierarchy may rely on it. Without the
    pointer, the active layer's base mask stands in.
    """
    item = getattr(context, "material_paint_layer_mask_item", None)
    if item is not None:
        return item
    material = context.material
    if material is None:
        ob = context.object
        material = ob.active_material if ob is not None else None
    if material is None or not material.is_layered:
        return None
    layer = material.paint_layers.active
    if layer is None:
        return None
    for base in layer.mask_items:
        if base.is_mask_base:
            return base
    return None


class PAINT_PT_material_mask_item_value(bpy.types.Panel):
    """The value popover of one mask item: the gradient slider its flat grey is set with, and the
    palette.

    The pair a scalar channel's value popover offers, for the one coverage a mask item has. The
    swatch in the Mask panel's header opens it; the palette writes the item's grey `mask_color`,
    whose setter keeps the mean the mask reads.
    """

    bl_label = "Mask Value"
    # TOPBAR/HEADER is the space popover-only panels use so they resolve from every editor.
    bl_space_type = 'TOPBAR'
    bl_region_type = 'HEADER'
    bl_ui_units_x = 10

    def draw(self, context):
        item = _mask_item_value_item_resolve(context)
        if item is None:
            return
        layout = self.layout
        layout.template_material_paint_value_slider(item, "mask_value", index=0)
        layout.separator()
        _value_palette_section_draw(layout, context, item, "mask_color")


def _material_value_popover_class(owner, channel_id, label, value_prop):
    """Build one value popover panel from a #_MATERIAL_VALUE_POPOVER_TABLE row.

    The class name is the panel idname: a Python panel type without an explicit `bl_idname` is
    registered under its `__name__` (see the `bl_idname` -> `__name__` fallback in
    `pyrna_register_class`). One factory for all of them means the title, the record lookup and the
    idname the channel views point at are written once, in the table.
    """
    return type(
        _material_value_popover_idname(owner, channel_id),
        (_MaterialChannelValuePopover, bpy.types.Panel),
        {
            "bl_label": label,
            "_owner": owner,
            "_channel_id": channel_id,
            "_value_prop": value_prop,
        },
    )


_MATERIAL_VALUE_POPOVER_CLASSES = tuple(
    _material_value_popover_class(*row) for row in _MATERIAL_VALUE_POPOVER_TABLE)


class PAINT_PT_shape_texture_preview(bpy.types.Panel):
    """Popover of the Mask Source texture preview drawn inside the Rectangle/Ellipse gizmo."""
    bl_label = "Mask Texture Preview"
    # TOPBAR/HEADER resolves from every editor's header, so the Image Editor and the 3D Viewport
    # share this one panel (see #_MaterialMaskValuePopover).
    bl_space_type = 'TOPBAR'
    bl_region_type = 'HEADER'
    bl_ui_units_x = 8

    @classmethod
    def poll(cls, context):
        return paint_shape_texture_preview_visible(context)

    def draw(self, context):
        shape = paint_shape_settings(context)
        layout = self.layout
        layout.use_property_split = True
        layout.use_property_decorate = False
        col = layout.column()
        col.prop(shape, "use_texture_preview", text="Show Texture")
        sub = col.column(align=True)
        sub.active = shape.use_texture_preview
        sub.prop(shape, "texture_preview_opacity", text="Opacity", slider=True)


class PAINTVECTOR_UL_curve_patches(bpy.types.UIList):
    """The items of the active effect's container.

    Shape items live in the same PaintVector and are shown as plain placeholders: they are not
    curves of this layer and are never edited by the Curve Patch tool.
    """

    def draw_item(self, context, layout, data, item, icon, active_data, active_propname, index):
        if item.type == 'CURVE_PATCH':
            row = layout.row(align=True)
            row.prop(item, "curve_name", text="", emboss=False, icon='CURVE_BEZCURVE')
            row.prop(item, "hide", text="", emboss=False,
                     icon='HIDE_ON' if item.hide else 'HIDE_OFF')
        else:
            layout.label(text="Shape", icon='MESH_PLANE')


def curve_patch_layer_active_row(context):
    """The row whose Curve Patch controls are shown: the active mask item when it is a Curve
    Patch, else the active row.

    A mask Curve Patch is not `paint_layers.active` -- that answers the layer it hangs on -- so it
    is asked for through `active_mask_item`, exactly the row the C operators resolve
    (#BKE_paint_layers_active_curve_patch_row_get). The Layer tab's `_shown_mask_item` fallback to
    the first mask item while Mask is the target mode is deliberately not repeated here: the C
    operators do not resolve that item, so offering its curves would be inert.
    """
    ob = getattr(context, "active_object", None) or getattr(context, "object", None)
    ma = ob.active_material if ob is not None else None
    if ma is None or not hasattr(ma, "paint_layers"):
        return None
    item = ma.paint_layers.active_mask_item
    if (item is not None and item.source == 'CURVE_PATCH' and item.curve_patch is not None):
        return item
    row = ma.paint_layers.active
    if row is None or row.curve_patch is None:
        return None
    return row


def curve_patch_layer_active_vector(context):
    """The PaintVector of the active material's Curve Patch row, or None."""
    row = curve_patch_layer_active_row(context)
    return row.curve_patch.vectors if row is not None else None


# The brush types bke::brush::supports_curve_patch() accepts (plus Mask Draw). Kept as data
# rather than a call so the menu can filter without entering Sculpt Mode.
_CURVE_PATCH_BRUSH_TYPES = {
    'DRAW', 'DRAW_SHARP', 'CLAY', 'CLAY_STRIPS', 'CLAY_THUMB', 'INFLATE', 'BLOB',
    'CREASE', 'FLATTEN', 'FILL', 'SCRAPE', 'MULTIPLANE_SCRAPE', 'PLANE', 'PAINT',
}


def curve_patch_brush_supported(brush):
    if brush.sculpt_brush_type in _CURVE_PATCH_BRUSH_TYPES:
        return True
    return brush.sculpt_brush_type == 'MASK' and brush.mask_tool == 'DRAW'


class PAINT_MT_curve_patch_layer_brush(Menu):
    """Pick the private brush a Curve Patch effect stamps with."""

    bl_label = "Curve Patch Layer Brush"

    def draw(self, context):
        layout = self.layout
        layout.operator(
            "paint.curve_patch_layer_brush_assign",
            text="Use Active Brush",
            icon='BRUSH_DATA',
        )
        layout.separator()
        shown = False
        # A grid of brush previews, like the image browser the slot used to open. Every entry goes
        # through the assign operator, which ends in the same editor entry as the ID browser's
        # pick and a brush drop.
        grid = layout.column_flow(columns=3)
        for brush in bpy.data.brushes:
            # A layer's own snapshot is not a source: listing it here would let one layer adopt
            # another's private state by accident.
            if (not brush.use_paint_sculpt or brush.is_curve_patch_snapshot or
                    not curve_patch_brush_supported(brush)):
                continue
            props = grid.operator(
                "paint.curve_patch_layer_brush_assign",
                text=brush.name,
                icon_value=layout.icon(brush),
            )
            props.brush_name = brush.name
            shown = True
        if not shown:
            layout.label(text="No supported brushes", icon='INFO')


class CURVE_PATCH_LAYER_PT_opacity_options(bpy.types.Panel):
    """Popover behind the Point Opacity "Options" button."""

    bl_label = "Opacity Options"
    # A header/TOPBAR popover resolves from every editor, like the other popovers in this file.
    bl_space_type = 'TOPBAR'
    bl_region_type = 'HEADER'
    bl_ui_units_x = 8

    @classmethod
    def poll(cls, context):
        ob = context.object if context.object is not None else context.active_object
        return ob is not None and ob.curve_patch_layer_look is not None

    def draw(self, context):
        layout = self.layout
        ob = context.object if context.object is not None else context.active_object
        session = ob.curve_patch_layer_look
        if session is None or session.active_point < 0:
            layout.label(text="Select a control point", icon='INFO')
            return
        layout.prop(session, "active_point_opacity_falloff", text="Opacity Falloff", slider=True)


def draw_curve_patch_curves(layout, context, row_data):
    """The curve elements of a Curve Patch row, for the row's tool panel or the Layer tab.

    The list with add/remove/duplicate and the Solo toggle, then the active curve's width, opacity,
    external Curve object, point opacity and its own Mirror axes. Shared so a mask Curve Patch
    offers exactly the controls a content effect does.
    """
    pv = row_data.curve_patch.vectors if (row_data is not None and
                                          row_data.curve_patch is not None) else None
    if pv is None:
        layout.label(text="No Curve Patch effect active", icon='INFO')
        return

    layout.separator()
    row = layout.row()
    row.template_list("PAINTVECTOR_UL_curve_patches", "", pv, "elements", pv, "active_item")
    col = row.column(align=True)
    col.operator("paint.curve_patch_layer_curve_move", text="",
                 icon='TRIA_UP').direction = 'UP'
    col.operator("paint.curve_patch_layer_curve_move", text="",
                 icon='TRIA_DOWN').direction = 'DOWN'
    col.separator()
    col.operator("paint.curve_patch_layer_curve_add", text="", icon='ADD')
    col.operator("paint.curve_patch_layer_curve_remove", text="", icon='REMOVE')
    col.operator("paint.curve_patch_layer_curve_duplicate", text="", icon='DUPLICATE')
    col.separator()
    # The icon names the mode the click switches to: Solo shows only the selected curve.
    col.prop(pv, "show_all_curves", text="",
             icon='ONIONSKIN_OFF' if pv.show_all_curves else 'ONIONSKIN_ON')

    if pv.elements and 0 <= pv.active_item < len(pv.elements):
        active = pv.elements[pv.active_item]
        # The look is the container item's: it edits (and bakes) without any editor open, and a
        # running 3D or 2D session follows it. Only the per-point values belong to a session.
        look = (context.object.curve_patch_layer_look
                if context.object is not None else None)
        if active.type == 'CURVE_PATCH':
            col = layout.column(align=True)
            col.prop(active, "opacity", slider=True)
            col.prop(active, "width", slider=True)
            col.separator()
            # An external Curves object can replace this curve's own control curve: the object
            # is the curve's source of truth while set, and shape edits are written back into it.
            col.prop(active, "curve_object", text="Curve Object")
            if active.curve_object is not None:
                col.prop(active, "curve_object_spline", text="Spline")
            col.separator()
            # The per-point value is the curve-wide Opacity's multiplier for one control point;
            # it needs an active control point, which exists only while a session (either
            # space) edits the curve. The falloff lives in the popover.
            point_row = col.row(align=True)
            point_row.active = look is not None and look.active_point >= 0
            if look is not None:
                point_row.prop(look, "active_point_opacity", text="Point Opacity", slider=True)
            else:
                point_row.label(text="Point Opacity (edit the curve to set)")
            point_row.popover(
                panel="CURVE_PATCH_LAYER_PT_opacity_options",
                text="",
                icon='SMOOTHCURVE',
            )
            # Per curve, and added to the mesh's own symmetry rather than replacing it.
            col.separator()
            symm_col = col.column(align=True)
            symm_col.label(text="Mirror")
            symm_row = symm_col.row(align=True)
            symm_row.prop(active, "use_symmetry_x", text="X", toggle=True)
            symm_row.prop(active, "use_symmetry_y", text="Y", toggle=True)
            symm_row.prop(active, "use_symmetry_z", text="Z", toggle=True)


class CURVE_PATCH_LAYER_PT_curves(Panel):
    bl_space_type = 'VIEW_3D'
    bl_region_type = 'UI'
    bl_category = "Tool"
    bl_label = "Curve Patch Curves"

    @classmethod
    def poll(cls, context):
        # 3D View sidebar only: the Tool tab of the Properties editor shares these tool panels,
        # where this curve list would sit beside the Layer Material tab's own Curve Patch block.
        space = getattr(context, "space_data", None)
        if space is None or space.type != 'VIEW_3D':
            return False
        ob = context.active_object
        if ob is None or ob.type != 'MESH':
            return False
        # Deliberately not gated on Sculpt Mode: the brush of the row and the entry into its
        # tool are what this panel is for, and both are settable before the session starts.
        return curve_patch_layer_active_row(context) is not None

    def draw(self, context):
        layout = self.layout
        row_data = curve_patch_layer_active_row(context)
        if row_data is None:
            layout.label(text="No Curve Patch effect active", icon='INFO')
            return
        # The brush slot belongs to the Layer Material tab's Curve Patch controls; here the panel
        # is only the curve list and the active curve's settings.
        draw_curve_patch_curves(layout, context, row_data)


classes = (
    PAINT_GT_mp_source,
    PAINT_PT_material_mask_value_primary,
    PAINT_PT_material_mask_value_secondary,
    PAINT_PT_material_mask_item_value,
    # The eleven value popovers, generated from #_MATERIAL_VALUE_POPOVER_TABLE.
    *_MATERIAL_VALUE_POPOVER_CLASSES,
    PAINT_PT_shape_texture_preview,
    PAINT_MT_material_paint_channel_socket,
    PAINT_MT_material_paint_mask_socket,
    PAINT_MT_material_layer_channel_socket,
    PAINT_MT_material_paint_brush_sync,
    PAINT_PT_material_paint_channel_visibility,
    PAINTVECTOR_UL_curve_patches,
    PAINT_MT_curve_patch_layer_brush,
    CURVE_PATCH_LAYER_PT_opacity_options,
    CURVE_PATCH_LAYER_PT_curves,
    SCULPT_UL_curve_patch_textures,
    VIEW3D_MT_tools_projectpaint_clone,
)


def register():
    bpy.types.ASSETSHELF_PT_filter.append(brush_asset_shelf_filter_draw)


def unregister():
    bpy.types.ASSETSHELF_PT_filter.remove(brush_asset_shelf_filter_draw)


if __name__ == "__main__":  # only for live edit.
    from bpy.utils import register_class
    for cls in classes:
        register_class(cls)
