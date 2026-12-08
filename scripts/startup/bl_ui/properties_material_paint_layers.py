# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""The Layer Material tab's own draw code: the material's global paint channel set and the
channels of one stack layer.

Split out of `properties_material.py` so the panels stay thin and the channel vocabulary lives in
one place. Most panels still draw from `properties_material.py` (they need the Layer Material tab
context); this module also registers the User Settings panels, whose options are Preferences
properties and so belong to no material's tab context. The tab's base panel class lives here too,
so a panel split into its own module (`properties_material_mesh_maps.py`) can import it without
creating an import cycle with `properties_material.py`.
"""

from collections import namedtuple

from bpy.types import Panel

from bl_ui.properties_paint_common import (
    _LAYER_VALUE_PANEL_BY_CHANNEL,
    _MATERIAL_PAINT_CHANNEL_TOGGLE_LABELS,
    _MATERIAL_PAINT_CHANNEL_TOGGLE_UI_UNITS_X,
    _MATERIAL_PAINT_CHANNEL_UI_ORDER,
    curve_patch_layer_active_row,
    material_paint_color_channels,
    MaterialPaintChannelView,
    _draw_channel_panel,
)

from bl_ui.utils import PresetPanel


class LayerMaterialButtonsPanel:
    """Base for the Layer Material tab, which edits the material of the active paint layer.

    The owner material is reached through the active object's active material slot, so the tab
    follows whichever stack the object shows; `context.material` in this tab is that same owner
    (the context path holds exactly one Material). Like #BrushMaterialButtonsPanel, these panels
    share drawing through module level helpers rather than by subclassing registered panels.
    """
    bl_space_type = 'PROPERTIES'
    bl_region_type = 'WINDOW'
    bl_context = "layer_material"

    @staticmethod
    def _owner_material(context):
        """The layered material that owns the stack, or None.

        Same owner as `bl_operators.material_paint_layers.context_material`; the operator path also
        falls back to `context.material`, the panel does not need to.
        """
        ob = context.object
        mat = ob.active_material if ob is not None else None
        return mat if (mat is not None and mat.is_layered) else None

    @staticmethod
    def _active_layer(context):
        """The active row of the owning material, or `(None, None)` when there is none."""
        owner = LayerMaterialButtonsPanel._owner_material(context)
        if owner is None:
            return None, None
        return owner, owner.paint_layers.active

    @staticmethod
    def _shown_mask_item(context, owner, layer):
        """The mask item the tab edits instead of the layer, or None.

        `paint_layers.active` answers the row a mask correction hangs on, so a correction is asked
        for itself. The base mask is no row of the stack: it is the layer's own mask slot, and is
        what the tab shows while the brush works in Mask mode.
        """
        item = owner.paint_layers.active_mask_item
        if item is not None:
            return item
        if (layer is not None and len(layer.mask_items) and
                context.tool_settings.paint_mode.layer_target_mode == 'MASK'):
            return layer.mask_items[0]
        return None

    @staticmethod
    def _disable_editing_if_frozen(layout, owner):
        """Keep a stack-editing panel's widgets off while the material is Frozen.

        The BKE edit guard is the real lock; greying the widgets out keeps the tab from offering
        an edit that would be refused. Only the Freeze/Unfreeze toggle and its chevron, which live
        in #MATERIAL_PT_frozen in the Material tab, stay enabled.
        """
        if owner is not None and owner.paint_layers_frozen:
            layout.enabled = False

    @staticmethod
    def _curve_patch_subject(context):
        """The row whose Curve Patch panel is shown: the active mask item when it is one, else
        the active row. The resolver is shared with the 3D View's Curve Patch Curves panel so both
        answer the same row."""
        owner, layer = LayerMaterialButtonsPanel._active_layer(context)
        if owner is None:
            return None, None
        subject = curve_patch_layer_active_row(context)
        return owner, subject if subject is not None else layer

    @staticmethod
    def _object_mask_editing(context):
        """While the active row's object mask is edited, the tab shows only the Mask panel."""
        return context.scene.tool_settings.paint_mode.layer_object_mask_edit

    @classmethod
    def poll(cls, context):
        # No COMPAT_ENGINES test, for the same reason as the Brush Material tab: the generated tree
        # feeds the viewport whatever the scene's render engine is.
        if cls._object_mask_editing(context):
            return False
        mat = context.material
        return mat is not None and not mat.grease_pencil


# Channel count at which a row is considered heavy: five records weigh 34 generated nodes, six
# weigh 40, over the AUTO-bake threshold of 36. A row this wide bakes instead of evaluating live.
_MATERIAL_PAINT_LAYER_HEAVY_CHANNEL_COUNT = 6


# The draw state of one mask item (see #_mask_item_ui_state).
_MaskItemUIState = namedtuple(
    "_MaskItemUIState", ("record", "base", "flat_value", "assignable", "show_map", "has_map")
)


def _mask_item_ui_state(context, item):
    """The draw state of one mask item, computed once so the branches below read by state.

    `record` is the item's structural Base Color record (its constant and its map). `flat_value` is
    the grey the base mask and a Fill correction lay while they have no map. `assignable` is
    whether the map slot is the user's to assign (only a Fill correction's; the base mask owns no
    assignable slot). `show_map` is whether the stack's own map is drawn at all (read-only, and
    only while Developer Extras is on). `has_map` is whether the record carries one.

    `assignable` and `show_map` ask the RNA view of #BKE_paint_layers_mapping_available rather than
    re-encoding which sources take a mapping: only a Fill correction may carry one, and a Paint
    correction or a filter may not. The base mask is excluded explicitly: its map the Mask brush
    paints is never the user's to assign, and it is a debug view.
    """
    record = item.channels[0] if len(item.channels) else None
    base = item.is_mask_base
    assignable = not base and item.mapping_available
    return _MaskItemUIState(
        record=record,
        base=base,
        flat_value=base or item.source == 'CONSTANT',
        assignable=assignable,
        show_map=assignable or _developer_ui_enabled(context),
        has_map=record is not None and record.image is not None,
    )


def material_layer_visible_channels(material):
    """The channels of the material's global set the layer widget can draw, in display order.

    A layer row offers a switch for every channel of the material's set, Height included: its record
    is edited through the row's own channel panel. Custom has no channel widget and is absent from
    the display order, so a set that names it still offers it nowhere in a layer; the records
    themselves are never dropped.
    """
    if material is None:
        return []
    return [
        channel_id for channel_id in _MATERIAL_PAINT_CHANNEL_UI_ORDER
        if material.paint_layers_channel_in_set(channel=channel_id)
    ]


def material_layer_channel_weight(layer):
    """How many channels the row takes part in, so how many it wires in the generated tree.

    The row's generated nodes follow the channels it takes part in, not the records it carries: a
    record with neither a map nor any alpha wires nothing and costs no node, so a fresh row of a
    six-channel material is not heavy. The measure is C++'s
    (#BKE_paint_layers_layer_channel_weight, the generator's own participation rule); above
    #_MATERIAL_PAINT_LAYER_HEAVY_CHANNEL_COUNT the row is heavy enough to bake in AUTO mode.
    """
    return layer.channel_weight


def draw_material_channel_set(layout, material):
    """Checkboxes for the material's global paint channel set, one per supported channel.

    Base Color is an ordinary channel: the stack can work without it. The set itself can never be
    empty, so the last remaining checkbox is drawn disabled rather than accepting a click that BKE
    would refuse.
    """
    col = layout.column()
    enabled = [
        channel_id for channel_id in _MATERIAL_PAINT_CHANNEL_UI_ORDER
        if material.paint_layers_channel_in_set(channel=channel_id)
    ]
    last_enabled = enabled[0] if len(enabled) == 1 else None
    for channel_id in _MATERIAL_PAINT_CHANNEL_UI_ORDER:
        row = col.row(align=True)
        row.enabled = channel_id != last_enabled
        row.prop_enum(material, "paint_layers_channels", channel_id)


def _layer_images_locked(layer):
    """Whether a row's channel maps belong to the row and must not be replaced or unlinked.

    A Paint (IMAGE) layer creates and owns its maps, which the brush writes into; a Curve Patch
    effect's maps are minted the same way (when its tool is entered) and stamped from its curves;
    a Fill (CONSTANT) is never painted, so the user may assign their own maps there.
    """
    return layer.source in {'IMAGE', 'CURVE_PATCH'}


def _developer_ui_enabled(context):
    """Whether Developer Extras is on; a missing context (a headless draw) counts as off."""
    return context is not None and context.preferences.view.show_developer_ui


def _map_is_internal_hidden(context, record):
    """Whether the record's map is one the stack generated and hides while Developer Extras is off.

    The maps the system creates for a row (its paint canvases, a correction's map, a bake) are its
    internals: the user reaches them through painting and the layer UI. While Developer Extras is
    off a panel may still name one read-only, but must not offer its browser; with it on the
    browser is shown for debugging. A map the user assigned (a dropped file) is never hidden here.
    """
    if record.image is None or not record.image.is_paint_layer_internal_map:
        return False
    return not _developer_ui_enabled(context)


def _layer_channel_subpanel_hidden(context, layer, record):
    """Whether a layer channel's whole subpanel is debug-only.

    A Paint row owns the map of every channel it carries, and a Curve Patch effect's maps are
    minted by its tool entry the same way, so with Developer Extras off the subpanel is hidden even
    before that map exists: AO is in the default channel set but has no map until the first stroke,
    and its subpanel has only the stack's own slot and channel settings to show. A Fill row's map
    is the user's to assign, so its subpanel stays and only an internal map on it, if one ever
    lands there, hides it.
    """
    if _layer_images_locked(layer):
        return not _developer_ui_enabled(context)
    return _map_is_internal_hidden(context, record)


def _draw_layer_channel_source_preview(layout, _context, record, locked=False):
    """Compact preview of a layer channel's own image, in the panel header."""
    if record.image is not None:
        row = layout.row(align=True)
        row.enabled = not locked
        row.template_ID_browser(
            record, "image", compact=True, image_filter='PAINT_SOURCE',
        )


def _draw_layer_channel_source(panel, _context, record, locked=False):
    """The layer channel's source row: a "Drop image" picker writing the record's own image.

    `locked` draws it read-only, so the map owned by a Paint row can be seen but not swapped.
    """
    row = panel.row(align=True)
    row.enabled = not locked
    row.template_ID_browser(
        record,
        "image",
        open="image.open",
        text="Drop image: {:s}".format(record.channel),
        image_filter='PAINT_SOURCE',
        use_unlink=True,
        use_users=False,
    )
    # A Normal map made elsewhere comes in either tangent-space convention. The choice lives in the
    # record and becomes a green-flip node chain in the generated graph (Shader Editor).
    if record.channel == 'NORMAL' and not locked:
        space_row = panel.row(align=True)
        space_row.prop(record, "normal_space", text="Tangent Space", expand=True)
    # What the map stores is set in the channel's socket menu (`PAINT_MT_material_layer_channel_socket`),
    # not beside the picker.


def _layer_color_eyedropper_path(record):
    """Path of the record's `color` that `ui.eyedropper_color` resolves from the context.

    The operator resolves `prop_data_path` against #Context, which has no `material` member, so the
    path goes through `blend_data.materials` by name. A linked material is not editable and gets no
    eyedropper.
    """
    material = record.id_data
    if material is None or material.library is not None:
        return None
    name = material.name.replace("\\", "\\\\").replace('"', '\\"')
    return 'blend_data.materials["{:s}"].{:s}'.format(name, record.path_from_id("color"))


def _layer_channel_view(layer, record, channel_id, name):
    """A #MaterialPaintLayerChannel under the shared widget's contract.

    The layer has no brush-side source slot or grid: its source is the channel record's own image,
    assigned through RNA. Its value lives in the record (`color`, RGB without alpha, for colors; `value_scalar` for
    scalars) and is edited through the layer's BKE setters. Its socket menu is the layer's own
    (#PAINT_MT_material_layer_channel_socket), which needs both the record and the owning layer.
    """
    color = None
    scalar = None
    value_panel = None
    if channel_id in ('BASE_COLOR', 'NORMAL', 'EMISSION', 'SPECULAR_TINT'):
        color = (record, "color")
    else:
        scalar = (record, "value_scalar")
        value_panel = _LAYER_VALUE_PANEL_BY_CHANNEL.get(channel_id)
    return MaterialPaintChannelView(
        record,
        channel_id,
        name,
        use=(record, "use"),
        color=color,
        scalar=scalar,
        value_panel=value_panel,
        image=(record, "image"),
        socket_menu="PAINT_MT_material_layer_channel_socket",
        socket_context_set=(("material_paint_layer_channel", record),
                            ("material_paint_layer_owner", layer)),
        source_draw=lambda panel, ctx, enabled: _draw_layer_channel_source(
            panel, ctx, record, locked=_layer_images_locked(layer)),
        source_preview=lambda layout, ctx: _draw_layer_channel_source_preview(
            layout, ctx, record, locked=_layer_images_locked(layer)),
        source_has=lambda: record.image is not None,
        source_active=lambda enabled: record.image is not None,
        invert_channel=channel_id if scalar is not None else None,
        invert_marker=layer.marker,
        eyedropper_path=_layer_color_eyedropper_path(record) if color is not None else None,
    )


def _mask_item_eyedropper_path(item):
    """Path of the item's `mask_color` that `ui.eyedropper_color` resolves from the context.

    Through `blend_data.materials` by name, as for a layer channel's colour; a linked material is not
    editable and gets no eyedropper.
    """
    material = item.id_data
    if material is None or material.library is not None:
        return None
    name = material.name.replace("\\", "\\\\").replace('"', '\\"')
    return 'blend_data.materials["{:s}"].{:s}'.format(name, item.path_from_id("mask_color"))


def draw_material_mask_item(layout, context, item):
    """The controls of one mask item, the base mask or a mask correction: its own settings and one
    coverage channel drawn like a scalar channel of a layer -- the header carries its value as the
    swatch that opens the value popover, the body the map slot it reads once it has one, and the
    gradient slider while it lays a flat grey.

    A Fill correction lays a flat grey while it has no map and takes a map the user assigns. The
    base mask and a Paint or Curve Patch correction own their map instead -- the Mask brush or the
    curves write it -- so their slot is a debug view that Developer Extras reveals, and only a Fill
    correction is offered a Mapping panel (see #BKE_paint_layers_mapping_available). With Developer
    Extras off no such subpanel is drawn (the base mask keeps it only while it still holds a flat
    grey, where that grey is edited). Invert reads the grey as `1 - value`, the map's or the flat
    one; a map the stack owns has it under Contrast, a Fill correction's beside its map slot.
    """
    # The state every branch below reads; what each field means is #_mask_item_ui_state's.
    state = _mask_item_ui_state(context, item)
    record = state.record
    base = state.base
    flat_value = state.flat_value
    assignable = state.assignable
    show_map = state.show_map
    has_map = state.has_map

    col = layout.column()
    if not base:
        # The base is the Multiply item of the row's own mask: it has no blend to choose.
        col.prop(item, "blend_type", text="Blend")
    # The lock sits right of the opacity, as in the other branches of the Layer panel.
    opacity_row = col.row(align=True)
    opacity_row.prop(item, "opacity", text="Opacity")
    opacity_row.prop(item, "locked", text="", icon='LOCKED' if item.locked else 'UNLOCKED')
    col.separator()
    col.prop(item, "mask_contrast", text="Contrast", slider=True)
    if record is None:
        return
    # Invert reads the grey as `1 - value`. A map the user assigns (a Fill correction's) keeps its
    # toggle beside the map slot below; every map the stack owns -- the base mask's, a Paint or a
    # Curve Patch correction's -- has it here, under Contrast, where it stays reachable with
    # Developer Extras off.
    if not assignable:
        col.prop(record, "invert", text="Invert", toggle=True)

    # The sub-panel is the stack's own map, so it is a debug view: with Developer Extras off it is
    # not drawn for a row that owns its map (the base mask included), nor for a correction at all --
    # only the base mask keeps it while the flat grey is the mask's whole content, where that grey
    # is edited.
    if not assignable and not _developer_ui_enabled(context) and (has_map or not base):
        return

    header, panel = layout.panel("material_paint_mask_item", default_closed=False)
    header.use_property_split = True
    header.use_property_decorate = False
    row = header.row(align=True)
    split = row.split(factor=0.4, align=True)
    split.label(text="Mask")
    value_row = split.row(align=True)
    if has_map:
        if show_map:
            sub = value_row.row(align=True)
            sub.enabled = assignable
            sub.template_ID_browser(record, "image", compact=True, image_filter='PAINT_SOURCE')
    elif flat_value:
        controls = value_row.row(align=True)
        # The value is the swatch alone: it shows the grey the item lays and opens the value
        # popover, where the gradient slider and the palette are -- the same widget a scalar
        # channel's value wears. `mask_value` is the scalar, so the swatch takes its colour from
        # the value itself.
        controls.context_pointer_set("material_paint_layer_mask_item", item)
        controls.template_material_paint_value_swatch(
            item, "mask_value", index=0, panel="PAINT_PT_material_mask_item_value")
        path = _mask_item_eyedropper_path(item)
        if path:
            eye = controls.operator("ui.eyedropper_color", text="", icon='EYEDROPPER')
            eye.prop_data_path = path
    else:
        value_row.label(text="No map yet")
    if not panel:
        return

    panel.separator()
    if assignable:
        row = panel.row(align=True)
        row.template_ID_browser(
            record,
            "image",
            open="image.open",
            text="Drop image: Mask",
            image_filter='PAINT_SOURCE',
            use_unlink=True,
            use_users=False,
        )
        if has_map:
            # The browser with a map is two buttons high; the toggle matches it, like its neighbours.
            invert = row.column(align=True)
            invert.scale_y = 2.0
            invert.prop(record, "invert", text="", icon='ARROW_LEFTRIGHT', toggle=True)
    elif has_map:
        # The base mask and a Paint or Curve Patch correction own their map: it is shown
        # read-only, and only while Developer Extras is on. Their Invert sits with the item's
        # settings, above.
        row = panel.row(align=True)
        if show_map:
            sub = row.row(align=True)
            sub.enabled = False
            sub.template_ID_browser(record, "image", compact=True, image_filter='PAINT_SOURCE')
    elif not base:
        panel.label(text="The first stroke creates the map", icon='INFO')

    # A mask that lays a flat grey edits it where the map will be once it has one: the gradient
    # value slider sits in the body, with the item's own invert beside it.
    if not has_map and flat_value:
        row = panel.row(align=True)
        row.template_material_paint_value_slider(item, "mask_value", index=0)
        if not base:
            row.prop(record, "invert", text="", icon='ARROW_LEFTRIGHT', toggle=True)
    panel.separator()


def _draw_mask_output(layout, record, item):
    """The map the filter gives back: White keeps what it matches, Black hides it, Gradient scales
    the match by the standard value.

    White and Black are two states of the item's invert flag; Gradient is a mode of its own. The
    gradient slider is the same one a map-less mask base uses, with its invert toggle beside it.
    The alpha choice moves the coverage into the alpha channel, leaving the background transparent.
    Bake to Image writes that result into a new image, to use as the mask map of another object.
    """
    header, panel = layout.panel("material_paint_mask_output", default_closed=False)
    header.label(text="Output")
    if not panel:
        return
    panel.prop(item, "output_map", text="Format", expand=True)
    panel.prop(item, "output_alpha", text="Alpha Background")
    if item.output_map == 'GRADIENT':
        row = panel.row(align=True)
        row.template_material_paint_value_slider(item, "mask_value")
        row.prop(record, "invert", text="", icon='ARROW_LEFTRIGHT', toggle=True)
    panel.operator("paint.mask_item_bake", text="Bake to Image", icon='IMAGE_DATA')


def _kind_param_is_hidden(by_name, param):
    """Whether a parameter has no effect in the state of its siblings and is left undrawn.

    A Mask Outline lays its ring in the Color only when it reads the shape from the Luminance: from the
    Alpha the ring is white, so the picker would offer a value that changes nothing. A Fill Area uses
    its Fill Color only in the Solid color mode, and its Diffusion Iterations only in the Source one. A
    Height To Normal reads its Normal Intensity only off the world units, and its Surface Size and Height
    Depth only on them.
    """
    if param.name == "color" and "curve_shape" in by_name and "source" in by_name:
        return by_name["source"].enum_value == 'ALPHA'
    if "color_mode" in by_name and "iterations" in by_name:
        if param.name == "color":
            return by_name["color_mode"].enum_value != 'SOLID'
        if param.name == "iterations":
            return by_name["color_mode"].enum_value == 'SOLID'
    if "world_units" in by_name and "surface_size" in by_name:
        if param.name == "strength":
            return by_name["world_units"].bool_value
        if param.name in {"surface_size", "height_depth"}:
            return not by_name["world_units"].bool_value
    if "source_mode" in by_name and "source_tilling" in by_name:
        if param.name == "source_blur":
            return by_name["source_mode"].enum_value != 'PREVIOUS_INPUT'
        if param.name in {"seed", "source_tilling"}:
            return by_name["source_mode"].enum_value != 'DEFAULT_NOISE'
    return False


def draw_material_kind_params(layout, params):
    """The parameters of a row's kind, each drawn as its type asks.

    A float draws as a slider, an integer as a number field, an enum as a menu, a color as a
    picker, a boolean as a checkbox; the value is whichever property of the parameter carries its
    type.
    """
    by_name = {param.name: param for param in params}
    for param in params:
        if _kind_param_is_hidden(by_name, param):
            continue
        _draw_kind_param(layout, param)


def draw_material_node_group_slot(layout, item):
    """The definition tree a node-group kind reads, drawn above the parameters it exposes.

    One tree is shared by every row that names it (the definition/instance model), so the slot is
    the row's own pointer, not a copy: picking another tree re-points this row alone. A filter, a
    node-group source (layer or correction) and a node-group generator all read one; a mask item
    draws the same slot as a row.
    """
    reads_tree = (
        (item.source == 'FILTER' and item.filter_type == 'NODE_GROUP') or
        item.source == 'NODE_GROUP' or
        (item.source == 'GENERATOR' and item.generator == 'NODE_GROUP')
    )
    if not reads_tree:
        return False
    line = layout.row(align=True)
    line.template_ID(item, "kind_tree", text="Node Group")
    if item.kind_tree is not None:
        edit = line.operator("material.paint_layer_node_group_edit", text="", icon='NODETREE')
        edit.marker = item.marker
    if item.kind_tree is None:
        layout.label(text="No node group: the row lays nothing", icon='INFO')
    layout.separator()
    return True


def draw_material_color_balance(layout, balance):
    """The balance a Color Balance filter reads: the method as two buttons, then its three colors.

    Only the triple of the active method is drawn; the other one keeps its values, so a switch
    between the methods never loses them. Every field is a colour picker over the per-channel
    values, named in front of it.
    """
    if balance is None:
        return
    row = layout.row(align=True)
    row.prop(balance, "method", expand=True)

    names = ("lift", "gamma", "gain") if balance.method == 'LGG' else ("slope", "offset", "power")
    col = layout.column(align=True)
    for name in names:
        col.prop(balance, name)


def draw_material_update_now(layout, owner):
    """The button, and the state, of the render a neighborhood effect (Blur) waits for.

    The effect cannot be built live, so its row is rendered once the user leaves the row; this
    asks for the render at once.
    """
    layout.context_pointer_set("material", owner)
    row = layout.row(align=True)
    if owner.paint_layers_is_stale:
        row.label(text="Updating...", icon='TIME')
    row.operator("material.paint_layers_bake_now", text="Update Now", icon='FILE_REFRESH')


def draw_material_layer_fill_source(layout, layer, *, text="Fill Source"):
    """The Fill Source dropdown of a Fill/Material row, like the Render Engine selector.

    Drawn at the top of the Layer body: it selects what the row lays (its own channel maps, or a
    material) before the channel switches and the source slot that follow from the choice.
    """
    layout.prop(layer, "fill_source", text=text)


def _draw_mapping_transform(layout, row, label_wrap):
    """The offset, scale and rotation a mapping moves by, with the wrap it ends at."""
    col = layout.column()
    col.enabled = row.mapping_enabled
    col.prop(row, "mapping_offset", text="Offset")
    sub = col.row(align=True)
    # The tile-holding RNA properties follow the offset so the tile stays put.
    sub.prop(row, "tile_scale", text="Scale")
    sub.prop(row,
             "tile_scale_lock",
             text="",
             icon='LOCKED' if row.tile_scale_lock else 'UNLOCKED',
             icon_only=True)
    col.prop(row, "tile_rotation", text="Rotation")
    col.prop(row, "mapping_wrap", text=label_wrap)
    return col


def _draw_mapping_projection(layout, context, row):
    """The main fields of a projected row: place, preset, frame size, roll and the limits."""
    place_row = layout.row(align=True)
    place_row.operator("paint.layer_projection_place",
                       text="Place on Surface",
                       icon='RESTRICT_SELECT_OFF')
    sculpt = context.tool_settings.sculpt
    if sculpt is not None:
        place_row.prop(sculpt, "show_projection_gizmo", text="Show Gizmo", toggle=1)
    # The Decal space unfolds the surface around its center: its depth limit and facing fade are
    # not read, so the preset (clip, depth and facing) and those fields stay out of its panel.
    is_decal = row.mapping_space == 'DECAL'
    if not is_decal:
        layout.prop(row, "projection_preset", text="Preset")

    row_size = layout.row(align=True)
    row_size.prop(row, "projection_size", index=0, text="Size X")
    row_size.prop(row, "projection_size", index=1, text="Y")
    row_size.prop(row, "projection_size_lock",
                  text="",
                  icon='LOCKED' if row.projection_size_lock else 'UNLOCKED')
    layout.prop(row, "projection_roll", text="Roll")
    if not is_decal:
        # A volume kind bounds all three axes by the clip itself and has no single projection
        # direction, so the Limit toggle and the facing fade stay Planar-only; the Depth field
        # is the frame's Size Z and stays for every space.
        # A volume space projects from every side, so the facing fade and the depth limit have
        # no single direction to act along and the projection ignores them.
        volume_space = row.projection_is_volume
        depth_row = layout.row(align=True)
        if not volume_space:
            depth_row.prop(row, "projection_depth", text="Limit", toggle=1)
        depth_row.prop(row, "projection_depth_size", text="Depth")

        if not volume_space:
            facing_row = layout.row(align=True)
            facing_row.prop(row, "projection_facing", text="Facing Fade")
            angle_col = facing_row.column()
            angle_col.enabled = row.projection_facing
            angle_col.prop(row, "projection_angle", text="Angle")
            flip_col = facing_row.column()
            flip_col.enabled = row.projection_facing
            flip_col.prop(row, "projection_facing_invert", text="Flip", toggle=1)

        layout.separator()


def draw_material_layer_mapping(layout, context, row):
    """The Mapping & Projection controls of one row, shared by the Layer tab's sub-panel and the
    inline block a Fill draws after its channel switches."""
    layout.use_property_split = True
    layout.use_property_decorate = False

    if row.is_transform_effect:
        # The effect moves where its layer reads its map: in UV, or in a Decal frame of its
        # own. On a projected layer the effect keeps acting in that projection, and the Decal
        # choice is disabled with that explanation (the RNA editable callback).
        layout.prop(row, "mapping_space", text="Space")
        if (row.mapping_space == 'DECAL' and not row.effect_decal_applies):
            col = layout.column(align=True)
            col.enabled = False
            col.label(text="The layer projects: the effect acts in that projection",
                      icon='INFO')
        elif row.mapping_space == 'DECAL' and row.kind_needs_bake:
            # The viewport shows a Decal effect through the layer's bake, like a Blur.
            draw_material_update_now(layout, row.id_data)
    else:
        layout.prop(row, "mapping_space", text="Projection")

    # An effect in Decal has no frame to place: it is derived from the Mirror center / pivot, the
    # same handle as in UV, so only a row's own projection shows the frame fields.
    if row.mapping_space != 'UV' and not row.is_transform_effect:
        _draw_mapping_projection(layout, context, row)

    if row.is_transform_effect:
        # The effect's step is its parameter set in both spaces: a Mirror reads only the fold's
        # axes and center, so the transform sliders would promise a move it never makes. In
        # Decal the same offset (in UV units at the center), scale, rotation and pivot act in
        # the plane of the surface around the center.
        is_mirror_effect = row.filter_type == 'MIRROR'
        layout.prop(row, "mapping_enabled", text="Enabled")
        if not is_mirror_effect:
            col = _draw_mapping_transform(
                layout, row, "Wrap" if row.mapping_space == 'DECAL' else "UV Wrap")
            # Scale and Rotation turn about the pivot; moving it keeps what the effect shows.
            col.prop(row, "mapping_pivot", text="Pivot")
    elif row.mapping_space == 'UV':
        layout.prop(row, "mapping_enabled", text="UV Adjust")
        _draw_mapping_transform(layout, row, "UV Wrap")

        # Only a live whole-material row reads the source's graph through its UV wrapper: a
        # canvas row reads its baked maps like a Fill reads a texture, so the note has no say
        # there, and neither has the source's main-shader-path limit.
        if (row.mapping_enabled and row.source == 'MATERIAL' and
                row.material_scope == 'MATERIAL' and row.material_canvas_mode == 'LIVE'):
            # The wrapper moves the active UV layer (TexCoord UV and open Image Textures) of the
            # source tree and of the groups on the path to its Principled BSDF; a coordinate-driven
            # procedural texture, a named UV Map node and a group beside that path keep their own input.
            note = layout.column(align=True)
            note.enabled = False
            note.label(text="Only the active UV of the main shader path is mapped",
                       icon='BLANK1')
            note.label(text="Procedural, named-UV and side-group textures are not",
                       icon='BLANK1')
    else:
        # A projected row is addressed by its frame: the wrap and the tiling are the only mapping
        # it follows, an offset or rotation would move the lookup away from the frame. The
        # tiling is the row's mapping scale, applied to the UV only, so the footprint stays put.
        sub = layout.row(align=True)
        sub.prop(row, "mapping_scale", text="Tiling")
        sub.prop(row,
                 "tile_scale_lock",
                 text="",
                 icon='LOCKED' if row.tile_scale_lock else 'UNLOCKED',
                 icon_only=True)
        layout.prop(row, "mapping_wrap", text="UV Wrap")


def draw_material_layer_source_row(layout, context, layer, *, draw_fold=True):
    """The source controls of a Material layer: which part of its source it reads, whether it
    shows live or as a canvas, at what size, and what its maps say against the source now.

    Drawn under the source material the Layer panel's ID browser assigns. The scope, the canvas
    mode and the update controls fold behind a chevron: they are tuning, so they stay out of sight
    until they are needed, while the state of the reference keeps drawing below the fold. In the
    Layer panel the chevron sits at the source slot's right edge, like the Source Picker's grid
    toggle, and the panel draws it (#draw_fold=False here); a mask item, which has no slot of its
    own, gets a labelled chevron row instead. A layer whose ``material_scope`` reads one row of
    that material (a dynamic decal configured in one material and laid wherever it is referenced)
    also gets the picker for the row; the search walks the source's rows like the brush's does, and
    the button names the row it currently reads, or the state the reference is in. The Update
    toggle, the button and the status belong to every Material row: a whole-material row follows
    its source the same way, only whole.

    Every Material row chooses how its source shows: live at its own UVs, or rendered to the row's
    canvas and read like an image, where the Mapping and the projections act. A whole-material Live
    row evaluates the source's graph; a narrowed row's source is the referenced row rendered whole
    (mask and effects inside) in either mode. The canvas controls show while the row reads a
    canvas; a narrowed canvas also gets the aspect, the ratio it takes from the row it reads.
    """
    # Imported here rather than at module level: the `bl_ui` modules load early, and this keeps the
    # `bl_operators` import (and its cost) out of startup.
    from bl_operators.material_paint_layers import find_layer_by_marker

    # The fold state lives on the window manager like the Channel Overview's, so it stays open
    # while the active layer changes.
    wm = context.window_manager
    expanded = wm.material_layer_source_settings_expanded
    if draw_fold:
        fold = layout.row(align=True)
        fold.prop(wm, "material_layer_source_settings_expanded", text="Source Settings",
                  icon='DOWNARROW_HLT' if expanded else 'RIGHTARROW', emboss=False)

    narrowed = layer.material_scope == 'ROW'
    # The layer this block edits is named by pointer: a correction or a mask item is not the stack's
    # active row, and the popup's context is gone by the time it runs.
    layout.context_pointer_set("material_paint_layer_source_target", layer)

    if expanded:
        col = layout.box().column(align=True)
        # The Row option narrows the reference to one stack row of the source: a source that is not
        # itself layered has no rows, so its option stays greyed and only the whole material reads.
        source_has_rows = layer.material is not None and layer.material.is_layered
        # A manual row rather than a prop: the Row button needs its own enabled state. The pieces
        # mirror what the property split draws for an expanded enum: the label split at its factor
        # (UI_ITEM_PROP_SEP_DIVIDE), the toggles stacked with their names inside, and the decorator
        # column at the row's end.
        line = col.row(align=True)
        scope = line.split(factor=0.4, align=True)
        scope_name = scope.column(align=True)
        scope_name.alignment = 'RIGHT'
        scope_name.label(text="Scope")
        options = scope.column(align=True)
        # The toggles carry their own names, so the property split stays off here: inside it each
        # toggle grows a label column of its own and the name leaves the button.
        options.use_property_split = False
        options.prop_enum(layer, "material_scope", 'MATERIAL')
        row_option = options.row(align=True)
        row_option.enabled = source_has_rows
        row_option.prop_enum(layer, "material_scope", 'ROW')
        line.column(align=True).prop_decorator(layer, "material_scope")
        if narrowed:
            name = ""
            if layer.material is not None:
                # O(rows) per draw: the stack is small and the answer only paints a button's label,
                # so a memo would cost more than the walk.
                source_row = find_layer_by_marker(
                    layer.material.paint_layers, layer.material_row_marker)
                name = source_row.name if source_row is not None else ""
            picker = col.row(align=True)
            picker.enabled = source_has_rows
            picker.operator("material.paint_layer_source_row_search",
                            text=name if name else "Select Source Row",
                            icon='DOWNARROW_HLT')
            col.separator()
        if layer.material is not None:
            # The Live UV | Canvas switch. Live is the default, so the switch appears at once when
            # the Maps | Material toggle lands here. A narrowed row has both modes too: its source
            # is the referenced row rendered whole (mask and effects inside), and the mode decides
            # whether that render is read at the row's UV or laid on a canvas with the Mapping.
            col.prop(layer, "material_canvas_mode", expand=True)
            hint = col.column(align=True)
            hint.enabled = False
            if layer.material_canvas_mode == 'LIVE':
                if narrowed:
                    hint.label(text="The selected row's result at the active UV", icon='BLANK1')
                    hint.label(text="Its mask and effects are in the render", icon='BLANK1')
                else:
                    hint.label(text="Instant, UV only", icon='BLANK1')
                    hint.label(text="The active UV of the main shader path", icon='BLANK1')
            else:
                hint.label(text="Rendered to an image", icon='BLANK1')
                hint.label(text="Mapping and projections; updates after the render",
                           icon='BLANK1')
            if layer.material_is_canvas:
                col.prop(layer, "material_canvas_size", text="Canvas Size")
                if narrowed:
                    # The ratio a canvas takes: what the row reads. A whole-material canvas is the
                    # source material's own square, so the aspect has no say there yet.
                    col.prop(layer, "material_canvas_aspect", text="Aspect")
                    if layer.material_canvas_aspect == 'CUSTOM':
                        side = col.row(align=True)
                        side.prop(layer, "material_canvas_width", text="W")
                        side.prop(layer, "material_canvas_height", text="H")
        controls = col.row(align=True)
        controls.prop(layer, "source_refresh", text="Update")
        update = controls.operator("material.paint_layer_source_update_now",
                                   text="", icon='FILE_REFRESH')
        update.row_marker = layer.marker
    # The state of the reference stays outside the fold: a stale or broken source should be seen
    # without opening the settings.
    if layer.material is None:
        # No source material at all. A narrowed row is not "gone" here -- the slot being empty is
        # the legal "no source chosen" state the Clear button creates; only a marker that no longer
        # resolves is "gone", and that needs a material to resolve against (see the status branch).
        if narrowed:
            layout.label(text="No source selected", icon='INFO')
    else:
        # A narrowed row that has not picked its reference yet is not "gone": it has nothing to
        # read until a row is chosen, which the search button in the fold asks for.
        if narrowed and not layer.material_row_marker:
            layout.label(text="Select a source row", icon='INFO')
        else:
            status = layer.source_status
            # "Updating..." would push every panel below it down while a render runs: the row's
            # state is already visible in the source area, so that transient line stays out.
            if status not in {'OK', 'UPDATING'}:
                # The words come from BKE's one table (through the read-only RNA property), so
                # adding a status is a change there, not a second copy here.
                text = layer.source_status_text
                if status == 'TOO_LARGE':
                    text = "{} (max {:d} px)".format(text, layer.material_canvas_max_side)
                layout.label(text=text, icon='ERROR')


def draw_material_channel_mixer(layout, mixer):
    """The matrix a Channel Mixer filter reads: one row per output channel, then the constants.

    Each row holds how much of the input red, green and blue its output channel takes; the
    constants are added to the outputs last. The monochrome switch is a parameter of the kind and
    is drawn with the others by draw_material_kind_params.
    """
    col = layout.column(align=True)
    col.label(text="Red Output")
    col.prop(mixer, "red_row", text="")
    col = layout.column(align=True)
    col.label(text="Green Output")
    col.prop(mixer, "green_row", text="")
    col = layout.column(align=True)
    col.label(text="Blue Output")
    col.prop(mixer, "blue_row", text="")
    col = layout.column(align=True)
    col.label(text="Constants")
    col.prop(mixer, "constants", text="")


def draw_material_color_match(layout, params):
    """The parameters of a Color Match row, with the ones a switch silences left out.

    The Source colour matters only when it is the picked one, and the variation's three amounts
    only when the variation is on; the parameters are found by name, the way the kind's schema
    names them.
    """
    hidden = set()
    for param in params:
        if param.name == "source_picked" and not param.bool_value:
            hidden.add("source_color")
        elif param.name == "variation" and not param.bool_value:
            hidden.update(("variation_hue", "variation_chroma", "variation_luma"))
    for param in params:
        if param.name not in hidden:
            _draw_kind_param(layout, param)


def _draw_kind_param(layout, param, text=None):
    """One parameter of a row's kind, drawn as its type asks.

    A float draws as a slider, an integer as a number field, an enum as a menu, a color as a
    picker, a boolean as a checkbox, a vector as three number fields; the value is whichever
    property of the parameter carries its type. ``text`` overrides the schema's own label where a
    panel wants to name the parameter for its place rather than its raw schema name.
    """
    text = param.label if text is None else text
    if param.type == 'ENUM':
        layout.prop(param, "enum_value", text=text)
    elif param.type == 'BOOL':
        layout.prop(param, "bool_value", text=text)
    elif param.type == 'INT':
        layout.prop(param, "int_value", text=text)
    elif param.type == 'COLOR':
        layout.prop(param, "color_value", text=text)
    elif param.type == 'VECTOR':
        layout.prop(param, "vector_value", text=text)
    else:
        layout.prop(param, "value", text=text, slider=True)


# The names of the first parameters of every generator's schema, which place the pattern before the
# pattern's own parameters start. The panel draws them as one section, in this order and by these
# names, so a schema that renames or reorders the rest keeps drawing.
_GENERATOR_PLACEMENT_PARAM_NAMES = (
    "space",
    "scale",
    "scale_y",
    "rotation",
    "offset_x",
    "offset_y",
    "seed",
    "scale_lock",
)


def draw_material_generator_placement(layout, layer):
    """The placement of a generator's pattern: the space and the grid it reads its coordinates in.

    The parameters are the first eight of every generator's schema, looked up by name. The space is
    the parameter's own enum: a switch is an RNA edit, which rebuilds the graph -- the Gradient's
    space operator converts its line's numbers instead, a payload the patterns do not carry.
    """
    params = {param.name: param for param in layer.kind_params}
    space = params.get("space")
    if space is not None:
        layout.prop(space, "enum_value", text="Space", expand=True)
    scale_x = params.get("scale")
    scale_y = params.get("scale_y")
    scale_lock = params.get("scale_lock")
    if scale_x is not None and scale_y is not None:
        # Scale X and Y with the lock beside them, as the mapping of a layer draws its scale: locked,
        # the pattern reads the X value along both axes, so the Y field stays visible but greyed out.
        row = layout.row(align=True)
        _draw_kind_param(row, scale_x)
        sub = row.row(align=True)
        sub.enabled = scale_lock is None or not scale_lock.bool_value
        _draw_kind_param(sub, scale_y)
        if scale_lock is not None:
            row.prop(scale_lock, "bool_value", text="", icon_only=True,
                     icon='LOCKED' if scale_lock.bool_value else 'UNLOCKED')
    for name in _GENERATOR_PLACEMENT_PARAM_NAMES[1:]:
        if name in {"scale", "scale_y", "scale_lock"}:
            continue
        param = params.get(name)
        if param is not None:
            _draw_kind_param(layout, param)


_CURVATURE_PATTERN_PARAMS = (
    "mode",
    "sharp",
    "fine",
    "soft",
    "medium",
    "large",
    "big",
    "huge",
)
_CURVATURE_LEVELS_PARAMS = ("contrast", "brightness", "invert")
_GENERATOR_GLOBAL_PARAMS = ("global_blur", "global_balance", "global_contrast", "global_invert")
# The SP local tail of the mesh-map generators (AO, Edge, Object Random, Thickness, UV Border).
_GENERATOR_LOCAL_TAIL_PARAMS = ("blur", "balance", "contrast", "invert")
_CURVATURE_MICRO_PARAMS = ("micro_intensity", "micro_radius", "micro_scale")


def _draw_kind_param_group(layout, by_name, names, texts=None):
    """Draw the named parameters in the given order, skipping one the kind does not read now."""
    texts = texts or {}
    for name in names:
        param = by_name.get(name)
        if param is not None and param.is_active:
            _draw_kind_param(layout, param, texts.get(name))


def _draw_curvature_pattern_params(layout, layer):
    """The Curvature schema split into the blocks it is read in.

    The core pattern (mode and the seven detail sizes), its local levels, and the micro details.
    The shared Global block is a sibling of the Pattern panel, not part of it. Micro is its own
    collapsed section and greys out until a World Space Normals atlas stands -- the row reads its
    divergence from that map, so the three sliders have nothing to act on without it. The section
    stays visible (not hidden) so the dependency is discoverable.
    """
    by_name = {param.name: param for param in layer.kind_params}

    header, panel = layout.panel("material_generator_curvature", default_closed=False)
    header.label(text="Curvature")
    if panel:
        _draw_kind_param_group(panel, by_name, _CURVATURE_PATTERN_PARAMS)

    header, panel = layout.panel("material_generator_levels", default_closed=False)
    header.label(text="Levels")
    if panel:
        _draw_kind_param_group(panel, by_name, _CURVATURE_LEVELS_PARAMS,
                               {"invert": "Invert Pattern"})

    header, panel = layout.panel("material_generator_micro", default_closed=True)
    header.label(text="Micro Details")
    if panel:
        panel.enabled = layer.generator_map_image_secondary is not None
        _draw_kind_param_group(panel, by_name, _CURVATURE_MICRO_PARAMS)


_MESH_MAP_GENERATOR_KINDS = (
    'AMBIENT_OCCLUSION',
    'EDGE',
    'OBJECT_RANDOM',
    'THICKNESS',
    'UV_BORDER',
)


def draw_material_generator_global_params(layout, layer):
    """The Global section every generator carries: blur, balance, contrast and invert.

    It is a sibling of the Pattern panel, drawn above it: the post controls apply to the finished
    pattern, not to the pattern's own parameters. A kind without the block draws nothing.
    """
    by_name = {param.name: param for param in layer.kind_params}
    if not any(name in by_name for name in _GENERATOR_GLOBAL_PARAMS):
        return
    header, panel = layout.panel("material_generator_global", default_closed=False)
    header.label(text="Global")
    if panel:
        _draw_kind_param_group(panel, by_name, _GENERATOR_GLOBAL_PARAMS)


def draw_material_generator_pattern_params(layout, layer):
    """The pattern parameters of a generator row, after its placement.

    A parameter the kind does not read under the choices made now is left out (a Minkowski-only
    Exponent, the Offset of a noise type that reads none): the rule is the graph build's own,
    answered through the parameter's `is_active` rather than mirrored here.

    The Curvature schema is long enough to read in blocks, so it draws as nested sections. The
    mesh-map generators get an explicit local section (Ambient Occlusion / Pattern) with their SP
    tail. Every other kind keeps the flat local list. The shared Global block is drawn above this
    panel by #draw_material_generator_global_params, so it is left out here.
    """
    if layer.generator == 'CURVATURE':
        _draw_curvature_pattern_params(layout, layer)
        return

    by_name = {param.name: param for param in layer.kind_params}
    if layer.generator in _MESH_MAP_GENERATOR_KINDS:
        title = "Ambient Occlusion" if layer.generator == 'AMBIENT_OCCLUSION' else "Pattern"
        header, panel = layout.panel("material_generator_local_tail", default_closed=False)
        header.label(text=title)
        if panel:
            _draw_kind_param_group(
                panel,
                by_name,
                _GENERATOR_LOCAL_TAIL_PARAMS,
                {"invert": "Invert"},
            )
        return

    for param in layer.kind_params:
        if param.name in _GENERATOR_PLACEMENT_PARAM_NAMES:
            continue
        if param.name in _GENERATOR_GLOBAL_PARAMS:
            continue
        if not param.is_active:
            continue
        _draw_kind_param(layout, param)


def draw_material_smart_asset_rows(layout, rows):
    """The offered parameters of the given rows: one smart-asset instance's part of the stack.

    Each parameter is the row's own property, so an edit here is an edit in the row's place with
    the undo and the invalidation that any edit of it gets. Every offered parameter carries the
    instance's own switch: off, the value greys out and stops answering edits, and a reload takes
    the asset's own value instead -- the asset and the other instances are not touched. A payload
    parameter (a ramp, curves, a color balance) is drawn in its row's own panel and not here.
    Items under a row (a correction, a mask item, a folder child) draw after it, indented, with
    their name as the caption.
    """
    drawn_any = False

    def draw_item(item, depth):
        nonlocal drawn_any
        params = [param for param in item.kind_params if param.asset_offered]
        if not params:
            return
        drawn_any = True
        column = layout
        if depth > 0:
            caption = layout.row()
            caption.label(text=item.name + ":", icon='DOT')
            column = layout.column(align=True)
        for param in params:
            row = column.row(align=True)
            # The instance's own switch, left of the value: the mark stays either way, so the
            # parameter stays offered -- off only makes this instance ignore it.
            row.prop(param, "asset_enabled", text="")
            value = row.row(align=True)
            value.active = param.asset_enabled
            value.enabled = param.asset_enabled
            _draw_kind_param(value, param)

    def draw_row(row, depth):
        draw_item(row, depth)
        for effect in row.effects:
            draw_row(effect, depth + 1)
        for item in row.mask_items:
            draw_row(item, depth + 1)
        for child in row.children:
            draw_row(child, depth + 1)

    for row in rows:
        draw_row(row, 0)
    return drawn_any


def draw_material_smart_asset_expose(layout, ma):
    """The parameters this smart asset offers its instances, with an expose toggle each.

    The asset's own list: a checked parameter is one an import marks and binds, and the instances'
    panel shows; an unchecked one arrives as a plain local value, edited in its row's own place.
    The toggle edits the list the import reads, so what is unchecked here changes what the next
    import of the asset carries. Items under a row (a correction, a mask item, a folder child)
    draw after it, indented, with their name as the caption.
    """
    drawn_any = False

    def draw_item(item, depth):
        nonlocal drawn_any
        params = list(item.kind_params)
        if not params:
            return
        drawn_any = True
        column = layout
        if depth > 0:
            caption = layout.row()
            caption.label(text=item.name + ":", icon='DOT')
            column = layout.column(align=True)
        for param in params:
            column.prop(param, "asset_exposed", text=param.label)

    def draw_row(row, depth):
        draw_item(row, depth)
        for effect in row.effects:
            draw_row(effect, depth + 1)
        for item in row.mask_items:
            draw_row(item, depth + 1)
        for child in row.children:
            draw_row(child, depth + 1)

    for row in ma.paint_layers:
        draw_row(row, 0)
    return drawn_any


def draw_material_mask_coverage_item(layout, _context, item):
    """The controls of a map-driven mask filter (Color ID): its map, how it matches and its output.

    Color ID takes an external ID Map (dropped like any paint source, never painted) and a list of
    the colors to keep, newest first, each with a switch and a delete button. Simple mode shares one
    tolerance and softness; Advanced hides them and unfolds a tolerance on every colour.
    """
    record = item.channels[0] if len(item.channels) else None
    if record is None:
        return
    layout.separator()

    if item.filter_type == 'COLOR_ID':
        # The empty-slot variant is the drop target: the ID Map can be dragged onto it.
        row = layout.row(align=True)
        row.template_ID_browser(
            record,
            "image",
            open="image.open",
            text="Drop image: ID Map",
            image_filter='PAINT_SOURCE',
            use_unlink=True,
            use_users=False,
        )
        layout.prop(item, "color_id_mode", text="Mode", expand=True)
        if item.color_id_mode == 'SIMPLE':
            draw_material_kind_params(layout, item.kind_params)

        # Pick Color sits right before the colours, with air above and below it.
        layout.separator()
        row = layout.row(align=True)
        row.enabled = record.image is not None
        row.operator("paint.id_color_pick", text="Pick Color", icon='EYEDROPPER')
        layout.separator()

        if not len(item.id_colors):
            layout.label(text="No colors: nothing is kept", icon='INFO')
        advanced = item.color_id_mode == 'ADVANCED'
        for index, color in enumerate(item.id_colors):
            row = layout.row(align=True)
            row.prop(color, "enabled", text="")
            sub = row.row(align=True)
            sub.enabled = color.enabled
            sub.prop(color, "color", text="")
            remove = row.operator("material.paint_layer_id_color_remove", text="", icon='X')
            remove.index = index
            if advanced:
                row.prop(color,
                         "show_advanced",
                         text="",
                         icon='TRIA_DOWN' if color.show_advanced else 'TRIA_RIGHT',
                         emboss=False)
            if advanced and color.show_advanced:
                sub = layout.row()
                sub.use_property_split = True
                sub.prop(color, "tolerance", text="Tolerance", slider=True)
                # A little air below an unfolded colour, so the rows read apart.
                layout.separator()

        # The output sits below the colours: it is what all of them together give back.
        layout.separator()
        _draw_mask_output(layout, record, item)
        return

    # UV Island: the map is created by the first pick.
    layout.operator("paint.uv_island_pick", text="Select Islands (Box)", icon='RESTRICT_SELECT_OFF')
    layout.separator()
    _draw_mask_output(layout, record, item)


def draw_material_effect_image_slot(layout, item):
    """The image slot of an effect whose kind reads one, and the kind's parameters.

    The slot is the row's own image -- the same drop the Fill correction's map takes. A kind that
    reads it decides what the image means; an empty slot leaves its effect the identity, so the
    slot is drawn first, where the eye lands. The label comes from the property itself, so it stays
    the row's own wording for any future slot-reading kind.
    """
    layout.separator()
    row = layout.row(align=True)
    row.template_ID_browser(
        item,
        "effect_image",
        open="image.open",
        text="Drop image",
        image_filter='PAINT_SOURCE',
        use_unlink=True,
        use_users=False,
    )
    draw_material_kind_params(layout, item.kind_params)


def material_layer_has_height_controls(material, layer):
    """Whether `draw_material_layer_height` has anything to draw for \a layer.

    The one condition shared by the drawing helper and the Layer tab's Advanced panel, so the panel
    is not shown empty and a change to when Height applies updates both.
    """
    if not material.paint_layers_channel_in_set(channel='HEIGHT'):
        return False
    return any(entry.channel == 'HEIGHT' for entry in layer.channel_settings)


def draw_material_layer_height(layout, material, layer):
    """Draw a layer's Height record controls, on the channel they belong to.

    Offered only while the material's channel set carries Height at all, and only for a row that has
    a Height entry to write: Inherit follows the row's blend (Mix, Add and Subtract keep their
    meaning, any other blend reads as Mix), and every mode works on the distance from the neutral
    level, so a neutral record changes nothing whatever the mode. The
    write switch suppresses a record the row already holds -- on a row with none it would be a flag
    waiting to silence a map added later -- so it is drawn only where it acts.
    """
    if not material_layer_has_height_controls(material, layer):
        return
    settings = next((entry for entry in layer.channel_settings if entry.channel == 'HEIGHT'), None)
    col = layout.column(align=True)
    col.prop(settings, "height_blend_type", text="Height Blend")
    if settings.height_blend_type != 'INHERIT':
        col.prop(settings, "height_scale", text="Height Scale")
    if any(record.channel == 'HEIGHT' for record in layer.channels):
        col.prop(settings, "height_write", text="Write Height")


def draw_material_layer_mapping_panel(layout, context, layer):
    """A layer's inline Mapping & Projection panel, above the controls it places.

    Used by a Fill above its channel switches (the map slots are its content) and by a Fill that
    reads a material above its Source Material slot. Collapsed by default, like the registered
    `LAYER_MATERIAL_PT_mapping` panel that serves every other mapped row.
    """
    header, panel = layout.panel("material_layer_mapping_fill", default_closed=True)
    header.label(text="Mapping & Projection")
    header.menu("LAYER_MT_mapping_reset", text="", icon='RECOVER_LAST')
    if panel:
        draw_material_layer_mapping(panel, context, layer)


def draw_material_layer_channels(layout, context, material, layer, *,
                                 draw_buttons=True, draw_details=True):
    """Draw a stack layer's channels with the shared PBR Paint channel widget.

    The same fixed channel order and toggle buttons as the brush panel, but each channel's value
    and source come from the layer's own #MaterialPaintLayerChannel records. The channel set drives
    the rows: every channel of the material's set is offered, and one the layer carries no record
    for (or carries DISABLED) reads as off. Enabling it lazily creates the record; a channel outside
    the set is never shown, even when the row still holds its record and map.
    """
    channel_ids = material_layer_visible_channels(material)
    is_filter = layer.source == 'FILTER'
    # A filter and an Anchor Point Reader have no map or value per channel: the switches are all.
    switches_only = is_filter or layer.source == 'ANCHOR_POINT'
    is_generator = layer.source == 'GENERATOR'
    if is_filter:
        if layer.reads_height:
            # It reads the Height and lays a normal: Normal is the only channel it works in.
            channel_ids = [channel_id for channel_id in channel_ids if channel_id == 'NORMAL']
        elif not layer.normal_channel_supported:
            # A tangent normal is not a colour a filter may change.
            channel_ids = [channel_id for channel_id in channel_ids if channel_id != 'NORMAL']
    if is_generator:
        # A tangent normal is not a ramp a generator can produce either.
        channel_ids = [channel_id for channel_id in channel_ids if channel_id != 'NORMAL']
    if not channel_ids:
        if draw_buttons:
            layout.label(text="No channels", icon='INFO')
        return

    records = {record.channel: record for record in layer.channels}
    # The descriptor's colour channels decide which rows show a colour ramp (the generator's eye
    # and the subpanels below), read through the RNA rather than mirrored here.
    colour_channels = material_paint_color_channels(context.tool_settings.paint_mode)

    # The switches are one group, apart from the per-channel map and value panels below; the Layer
    # tab keeps them unlabelled, the PBR Paint panel carries the Channels heading.
    flow = layout.grid_flow(row_major=True, columns=0, even_columns=False, even_rows=False,
                            align=False)
    flow.use_property_split = False
    flow.use_property_decorate = False
    for channel_id in (channel_ids if draw_buttons else ()):
        record = records.get(channel_id)
        enabled = record is not None and record.use
        col = flow.column(align=False)
        if is_generator:
            # A generator lays every channel from ramps: a colour channel from the row's own band,
            # a scalar one from its record's value ramp. The band a Gradient keeps in its payload;
            # the schema kinds keep theirs in the row's ramp, which the kind's ramp_supported
            # answers for.
            color_channel = channel_id in colour_channels
            if color_channel:
                if layer.gradient_supported:
                    has_ramp = layer.gradient_ramp is not None
                else:
                    has_ramp = layer.ramp_supported and layer.kind_ramp is not None
            else:
                has_ramp = record is not None and record.gradient_ramp is not None
            col.ui_units_x = _MATERIAL_PAINT_CHANNEL_TOGGLE_UI_UNITS_X + 1.3
            row = col.row(align=True)
            if layer.gradient_supported and channel_id != 'NORMAL':
                # An eye opens the channel's ramp on the Gradient's handles; exactly one channel
                # can be open. The eye sits right before its channel switch, so the row reads
                # "what the gizmo shows" and "what the row paints" side by side. It is always in
                # the layout, even before a channel is activated: it is disabled while there is no
                # ramp to show, and turns into a working eye as soon as the channel gets its value
                # ramp.
                gizmo_shown = has_ramp and layer.gradient_gizmo_channel == channel_id
                eye_row = row.row(align=True)
                eye_row.enabled = has_ramp
                eye = eye_row.operator(
                    "paint.paint_layer_gradient_set_gizmo_channel",
                    text="",
                    icon='HIDE_OFF' if gizmo_shown else 'HIDE_ON',
                )
                eye.marker = layer.marker
                eye.channel = channel_id
            else:
                # A pattern has no gizmo to open its ramp on: an empty label keeps its switch in
                # line with a Gradient's rows.
                row.label(text="", icon='BLANK1')
            op = row.operator(
                "material.paint_layer_channel_toggle",
                text=_MATERIAL_PAINT_CHANNEL_TOGGLE_LABELS[channel_id],
                depress=enabled,
            )
        else:
            col.ui_units_x = _MATERIAL_PAINT_CHANNEL_TOGGLE_UI_UNITS_X
            op = col.operator(
                "material.paint_layer_channel_toggle",
                text=_MATERIAL_PAINT_CHANNEL_TOGGLE_LABELS[channel_id],
                depress=enabled,
            )
        op.marker = layer.marker
        op.channel = channel_id
        op.enable = not enabled

    if not draw_details:
        return

    # A Fill's mapping sits above the channel map slots it places: the slots are the content, the
    # mapping decides where that content is read.
    if layer.source == 'CONSTANT' and (layer.mapping_available or layer.projection_supported):
        draw_material_layer_mapping_panel(layout, context, layer)
        layout.separator()

    if switches_only:
        # The switches are the whole choice: no map or value per channel.
        return

    if is_generator:
        # Every enabled channel gets its own subpanel, like a painted layer's channels. A colour
        # channel shows the row's ColorRamp inside it; a scalar channel shows its own value ramp,
        # whose grey stops are edited with the gradient value slider the Mask Base uses.
        channel_col = layout.column(align=False)
        for channel_id in channel_ids:
            record = records.get(channel_id)
            if record is None or not record.use:
                continue
            header, panel = channel_col.panel(
                "material_paint_gradient_{:s}".format(channel_id.lower()),
                default_closed=False,
            )
            header.label(text=_MATERIAL_PAINT_CHANNEL_TOGGLE_LABELS[channel_id])
            if not panel:
                continue
            if channel_id in colour_channels:
                # The colour band: a Gradient's is its payload's, the schema kinds' is the row's
                # own, which the kind's ramp_supported answers for.
                if layer.gradient_supported:
                    if layer.gradient_ramp is not None:
                        panel.template_color_ramp(layer, "gradient_ramp", expand=True)
                elif layer.ramp_supported and layer.kind_ramp is not None:
                    panel.template_color_ramp(layer, "kind_ramp", expand=True)
            else:
                # A scalar channel reads its own black-to-white value ramp: as many grey stops as
                # the gradient needs, each edited with the gradient value slider rather than a
                # colour picker. Sync Base Color copies the colour ramp's stop layout, so a user
                # can lay out colours first and then tune each channel's values at the same
                # positions; every generator reads it, its Base Color band being wherever the kind
                # keeps it.
                if record.gradient_ramp is not None:
                    # The full template keeps Interpolation and the tools menu (Flip, Distribute,
                    # Eyedropper, Reset) available. Value mode only swaps the active stop's colour
                    # picker for the gradient value slider and leaves Colour Mode out.
                    panel.template_color_ramp(
                        record, "gradient_ramp", expand=True, value=True)
                row = panel.row(align=True)
                op = row.operator(
                    "paint.paint_layer_gradient_sync_channel",
                    text="Sync Base Color",
                    icon='FILE_REFRESH',
                )
                op.marker = layer.marker
                op.channel = channel_id
        if not any((records.get(channel_id) is not None and
                    records[channel_id].use) for channel_id in channel_ids):
            layout.label(text="No enabled channels", icon='INFO')
        return

    if material_layer_channel_weight(layer) >= _MATERIAL_PAINT_LAYER_HEAVY_CHANNEL_COUNT:
        layout.label(
            text="Six or more channels: the row becomes heavy and bakes in AUTO mode",
            icon='ERROR',
        )

    channel_col = layout.column(align=False)
    for channel_id in channel_ids:
        record = records.get(channel_id)
        if record is None or not record.use:
            continue
        # The subpanel exists for the channel's own map: its slot and the settings around it. A
        # row that owns its maps keeps the whole subpanel debug-only, even before a map is minted
        # (AO starts without one). The channel switch above stays either way.
        if _layer_channel_subpanel_hidden(context, layer, record):
            continue
        _draw_channel_panel(
            channel_col,
            context,
            _layer_channel_view(
                layer, record, channel_id,
                _MATERIAL_PAINT_CHANNEL_TOGGLE_LABELS[channel_id]),
            source_enabled=True,
        )


# The User Settings panels: the conveniences of the Layer Material tab itself, rather than settings
# of any material's stack. The options they draw are Preferences properties
# (paint_layers_auto_activate_tab, paint_layers_paint_default_channels,
# paint_layers_fill_default_channels), and the layer-add side reads
# them directly in C++ (ED_buttons_layer_material_auto_show,
# ED_buttons_paint_layers_add_params_from_user_settings), so no property name is looked up by
# string. The Default Channels menu offers the same channels by the same names the New Layered
# Material dialog and the Active Channels subpanel offer: it reads the shared C++ enum items
# (`rna_enum_material_paint_channel_flag_items`), not a snapshot taken at import time.


# The User Settings options a preset saves, in panel order. Kept beside the panels so a new option
# added to the User Settings panel extends this list and the panel together;
# AddPresetPaintLayersUserSettings imports it lazily, so no cycle appears at startup.
PAINT_LAYERS_USER_SETTINGS_PRESET_VALUES = (
    "prefs.paint_layers_auto_activate_tab",
    "prefs.paint_layers_cache_budget_mb",
    "prefs.paint_layers_paint_default_channels",
    "prefs.paint_layers_fill_default_channels",
)


class LAYER_MATERIAL_PT_user_settings_presets(PresetPanel, Panel):
    """Presets of the User Settings."""

    bl_label = "User Settings Presets"
    preset_subdir = "paint_layers/user_settings"
    preset_operator = "script.execute_preset"
    preset_add_operator = "material.paint_layers_user_settings_preset_add"


class _LayerMaterialDefaultChannelsMenu:
    """The checkbox list over every channel in display order, for one Default Channels option."""

    bl_space_type = 'PROPERTIES'
    bl_region_type = 'HEADER'
    bl_ui_units_x = 10
    # The Preferences property this menu toggles.
    prefs_property = ""

    def draw(self, context):
        layout = self.layout
        col = layout.column(align=True)
        prefs = context.preferences.edit
        for channel_id in _MATERIAL_PAINT_CHANNEL_UI_ORDER:
            col.prop_enum(prefs, self.prefs_property, channel_id)


class LAYER_MATERIAL_PT_user_settings_paint_channels_menu(_LayerMaterialDefaultChannelsMenu, Panel):
    """The channels a new Paint row takes part in right away."""

    bl_idname = "LAYER_MATERIAL_PT_user_settings_paint_channels_menu"
    bl_label = "Paint Layer Default Channels"
    prefs_property = "paint_layers_paint_default_channels"


class LAYER_MATERIAL_PT_user_settings_fill_channels_menu(_LayerMaterialDefaultChannelsMenu, Panel):
    """The channels a new Fill row takes part in right away."""

    bl_idname = "LAYER_MATERIAL_PT_user_settings_fill_channels_menu"
    bl_label = "Fill Layer Default Channels"
    prefs_property = "paint_layers_fill_default_channels"


classes = (
    LAYER_MATERIAL_PT_user_settings_presets,
    LAYER_MATERIAL_PT_user_settings_paint_channels_menu,
    LAYER_MATERIAL_PT_user_settings_fill_channels_menu,
)