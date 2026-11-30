# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""The Mesh Maps operators and helpers: the bake wrappers, the atlas slot and ID colour edits and
the bake status plumbing around the layered material's shared mesh map atlases.

Split out of `material_paint_layers.py`, which keeps the paint-layer stack operators. The Mesh
Maps panel (`bl_ui.properties_material_mesh_maps`) reads the helpers here and drives these
operators; everything goes through the layered material's active slot, the same owner the panel
and the C++ bake job pick."""

import os

import bmesh
import bpy
from bpy.props import EnumProperty, IntProperty, StringProperty
from bpy.types import Operator

from bl_operators.material_paint_layers import context_material
from bl_operators.presets import AddPresetBase


# Every map type the RNA enum offers, in RNA order; fixed after startup.
_MESH_MAP_TYPE_ENTRIES = tuple(
    (item.identifier, item.name, item.description)
    for item in bpy.types.MaterialPaintLayer.bl_rna.properties['mesh_map_type'].enum_items
    if item.identifier != ''
)


def mesh_map_type_items(mat):
    """(identifier, name, description) of the maps `mat` can bake, from the RNA enum.

    Without a material this returns the full list, so the operator's enum callback has a value to
    return before its poll rejects the call.
    """
    if mat is None:
        return _MESH_MAP_TYPE_ENTRIES
    return tuple(entry for entry in _MESH_MAP_TYPE_ENTRIES
                 if mat.mesh_map_type_is_bakeable(entry[0]))


def mesh_map_layer_name(type_id):
    """The default layer name of a map type, from the RNA enum's display name.

    'AO' keeps its short historical name, already saved in files; a type absent from the enum falls
    back to the identifier so an unknown type cannot crash the operator.
    """
    if type_id == 'AO':
        return "AO Map"
    for identifier, name, _description in _MESH_MAP_TYPE_ENTRIES:
        if identifier == type_id:
            return "{} Map".format(name)
    return "{} Map".format(type_id)


def mesh_map_owner(context):
    """The layered material whose atlas the Mesh Maps operators touch."""
    mat = context_material(context)
    return mat if (mat is not None and mat.is_layered) else None


class OBJECT_OT_mesh_map_refresh(Operator):
    bl_idname = "object.mesh_map_refresh"
    bl_label = "Refresh Mesh Map Status"
    bl_description = "Re-check mesh map bake statuses for the active object"
    # No undo step: the operator only recomputes derived statuses, nothing the user authored.
    bl_options = {'REGISTER'}

    @classmethod
    def poll(cls, context):
        ob = context.object
        return ob is not None and ob.type == 'MESH'

    def execute(self, context):
        depsgraph = context.evaluated_depsgraph_get()
        changed = context.object.mesh_map_states.refresh_all(depsgraph=depsgraph)
        self.report({'INFO'}, "Changed {} mesh map status(es)".format(changed))
        return {'FINISHED'}


class MATERIAL_OT_mesh_map_add_layer(Operator):
    """Add a Mesh Map layer of one map type to the material.

    More than one layer of the same type is allowed: they share the type's atlas, so the panel
    bakes a type once while the stack shows each row separately.
    """

    bl_idname = "material.mesh_map_add_layer"
    bl_label = "Add Mesh Map Layer"
    bl_description = "Add a Mesh Map layer to the material"
    bl_options = {'REGISTER', 'UNDO'}

    type: EnumProperty(
        name="Map Type",
        items=lambda self, context: mesh_map_type_items(mesh_map_owner(context)),
    )

    slot_uid: IntProperty(
        name="Atlas Copy",
        description="The atlas copy the layer reads; zero is the primary",
        default=0,
        min=0,
    )

    @classmethod
    def poll(cls, context):
        return mesh_map_owner(context) is not None

    def execute(self, context):
        mat = mesh_map_owner(context)
        layer = mat.paint_layers.new(source='MESH_MAP', name=mesh_map_layer_name(self.type))
        if layer is None:
            self.report({'ERROR'}, "Cannot add Mesh Map layer")
            return {'CANCELLED'}
        layer.mesh_map_type = self.type
        layer.mesh_map_slot_uid = self.slot_uid
        mat.paint_layers.active = layer
        return {'FINISHED'}


class MATERIAL_OT_mesh_map_slot_new(Operator):
    """Append a new copy of a map type: it gets its own atlas and bakes on its own"""

    bl_idname = "material.mesh_map_slot_new"
    bl_label = "Add Map Copy"
    bl_options = {'REGISTER', 'UNDO'}

    type: EnumProperty(
        name="Map Type",
        items=lambda self, context: mesh_map_type_items(mesh_map_owner(context)),
    )
    name: StringProperty(
        name="Name",
        description="The copy's name; empty uses the type",
        maxlen=64,
    )

    @classmethod
    def poll(cls, context):
        return mesh_map_owner(context) is not None

    def invoke(self, context, _event):
        return context.window_manager.invoke_props_dialog(self)

    def draw(self, _context):
        layout = self.layout
        layout.use_property_split = True
        layout.prop(self, "name")

    def execute(self, context):
        mat = mesh_map_owner(context)
        slot = mat.mesh_map_slots.new(type=self.type, name=self.name)
        if slot is None:
            self.report({'ERROR'}, "Cannot create the atlas copy")
            return {'CANCELLED'}
        self.report({'INFO'}, "Added atlas copy {:d}".format(slot.uid))
        return {'FINISHED'}


class MATERIAL_OT_mesh_map_slot_remove(Operator):
    """Remove an atlas copy; layers reading it stay but sample nothing"""

    bl_idname = "material.mesh_map_slot_remove"
    bl_label = "Remove Map Copy"
    bl_options = {'REGISTER', 'UNDO'}

    type: EnumProperty(
        name="Map Type",
        items=lambda self, context: mesh_map_type_items(mesh_map_owner(context)),
    )
    slot_uid: IntProperty(name="Atlas Copy", default=0, min=0)

    @classmethod
    def poll(cls, context):
        return mesh_map_owner(context) is not None

    def execute(self, context):
        mat = mesh_map_owner(context)
        if self.slot_uid == 0:
            self.report({'WARNING'}, "The primary atlas cannot be removed")
            return {'CANCELLED'}
        slot = next((candidate for candidate in mat.mesh_map_slots
                     if candidate.type == self.type and candidate.uid == self.slot_uid), None)
        if slot is None:
            return {'CANCELLED'}
        if mat.mesh_map_slots.remove(slot=slot):
            self.report({'INFO'}, "Removed the atlas copy")
            return {'FINISHED'}
        return {'CANCELLED'}


class MATERIAL_OT_mesh_map_id_color_add(Operator):
    """Name the active object with a custom color in this material's Object ID map"""

    bl_idname = "material.mesh_map_id_color_add"
    bl_label = "Add Object ID Color"
    bl_options = {'REGISTER', 'UNDO'}

    @classmethod
    def poll(cls, context):
        return mesh_map_owner(context) is not None and context.object is not None

    def execute(self, context):
        mat = mesh_map_owner(context)
        ob = context.object
        if not any(slot.material == mat for slot in ob.material_slots):
            self.report({'ERROR'}, "The active object does not use this material")
            return {'CANCELLED'}
        record = mat.mesh_map_id_colors.ensure(object=ob)
        if record is None:
            self.report({'ERROR'}, "Cannot create the color record")
            return {'CANCELLED'}
        return {'FINISHED'}


class MATERIAL_OT_mesh_map_id_color_remove(Operator):
    """Drop the custom color record; the object returns to its stable name-hash color"""

    bl_idname = "material.mesh_map_id_color_remove"
    bl_label = "Remove Object ID Color"
    bl_options = {'REGISTER', 'UNDO'}

    index: IntProperty(name="Index", default=0)

    @classmethod
    def poll(cls, context):
        return mesh_map_owner(context) is not None

    def execute(self, context):
        mat = mesh_map_owner(context)
        # The operator cannot carry the object itself: an Operator's RNA has no data-block
        # storage, so an ID PointerProperty is refused at registration. The panel passes the
        # record's index in the collection instead and the object is read back from it.
        records = list(mat.mesh_map_id_colors)
        if self.index < 0 or self.index >= len(records):
            return {'CANCELLED'}
        record = records[self.index]
        if record.object is None:
            return {'CANCELLED'}
        if not mat.mesh_map_id_colors.remove(object=record.object):
            return {'CANCELLED'}
        return {'FINISHED'}


class OBJECT_OT_mesh_map_image_open(Operator):
    """Show a map's atlas image in the Image Editor"""

    bl_idname = "object.mesh_map_image_open"
    bl_label = "Open Atlas in Image Editor"

    type: EnumProperty(name="Map Type", items=_MESH_MAP_TYPE_ENTRIES)

    @classmethod
    def poll(cls, context):
        return mesh_map_owner(context) is not None

    def execute(self, context):
        mat = mesh_map_owner(context)
        slot = mat.mesh_map_slots.find(type=self.type)
        image = slot.image if slot is not None else None
        if image is None:
            self.report({'ERROR'}, "The map has no atlas image yet")
            return {'CANCELLED'}
        shown = False
        for window in context.window_manager.windows:
            for area in window.screen.areas:
                if area.type != 'IMAGE_EDITOR':
                    continue
                space = area.spaces.active
                if space.type != 'IMAGE_EDITOR':
                    continue
                space.image = image
                area.tag_redraw()
                shown = True
        if not shown:
            self.report({'INFO'}, "No Image Editor is open; the atlas is \"{}\"".format(image.name))
        return {'FINISHED'}


class OBJECT_OT_mesh_map_image_save(Operator):
    """Save a map's atlas image to disk"""

    bl_idname = "object.mesh_map_image_save"
    bl_label = "Save Atlas Image"
    bl_options = {'REGISTER'}

    type: EnumProperty(name="Map Type", items=_MESH_MAP_TYPE_ENTRIES)
    filepath: StringProperty(
        name="File Path", description="Where to write the atlas; a tiled atlas writes one file "
        "per UDIM tile", subtype='FILE_PATH', maxlen=1024)
    file_format: EnumProperty(
        name="Format",
        items=(
            ('PNG8', "PNG (8-bit)", "Portable Network Graphics; 8-bit per channel"),
            ('PNG16', "PNG (16-bit)", "Portable Network Graphics; 16-bit per channel, keeps "
             "normal and height gradients smooth"),
            ('OPEN_EXR', "OpenEXR", "Full float precision for the data maps"),
        ),
        default='OPEN_EXR',
    )

    @classmethod
    def poll(cls, context):
        return mesh_map_owner(context) is not None

    def _atlas_image(self, context):
        mat = mesh_map_owner(context)
        slot = mat.mesh_map_slots.find(type=self.type)
        return slot.image if slot is not None else None

    def invoke(self, context, event):
        image = self._atlas_image(context)
        if image is None:
            self.report({'ERROR'}, "The map has no atlas image yet")
            return {'CANCELLED'}
        if image.filepath:
            return self.execute(context)
        context.window_manager.fileselect_add(self)
        return {'RUNNING_MODAL'}

    def execute(self, context):
        image = self._atlas_image(context)
        if image is None:
            self.report({'ERROR'}, "The map has no atlas image yet")
            return {'CANCELLED'}
        filepath = self.filepath or image.filepath
        if not filepath:
            self.report({'ERROR'}, "No file path given")
            return {'CANCELLED'}
        # A tiled atlas needs the <UDIM> token in the path, one file per tile; a plain name would
        # try to write the tile raster over a single-file name.
        if image.source == 'TILED' and '<UDIM>' not in filepath and '<UVTILE>' not in filepath:
            base, ext = os.path.splitext(filepath)
            filepath = base + ".<UDIM>" + (ext or ".png")
        if self.file_format == 'OPEN_EXR':
            image.filepath_raw = filepath
            image.file_format = 'OPEN_EXR'
            image.save()
        else:
            # A float atlas saved through Image.save() truncates a PNG to 8-bit; the 16-bit path
            # renders through a throw-away scene whose image settings carry the color depth, so
            # the user's own scene settings are never touched.
            import bpy as _bpy
            temp_scene = _bpy.data.scenes.new("Mesh Map Save")
            try:
                settings = temp_scene.render.image_settings
                settings.file_format = 'PNG'
                settings.color_depth = '16' if self.file_format == 'PNG16' else '8'
                settings.compression = 15
                image.filepath_raw = filepath
                image.save_render(filepath, scene=temp_scene)
            finally:
                _bpy.data.scenes.remove(temp_scene)
        self.report({'INFO'}, "Saved atlas of {} to \"{}\"".format(self.type, filepath))
        return {'FINISHED'}


class OBJECT_OT_mesh_map_image_pack_all(Operator):
    """Pack every atlas image of the material's mesh maps into the .blend file"""

    bl_idname = "object.mesh_map_image_pack_all"
    bl_label = "Pack Atlas Images"
    bl_options = {'REGISTER'}

    @classmethod
    def poll(cls, context):
        return mesh_map_owner(context) is not None

    def execute(self, context):
        mat = mesh_map_owner(context)
        packed = 0
        skipped = 0
        for slot in mat.mesh_map_slots:
            image = slot.image
            if image is None or image.packed_file is not None:
                continue
            try:
                image.pack()
                packed += 1
            except RuntimeError:
                skipped += 1
        if packed:
            self.report({'INFO'}, "Packed {:d} atlas image(s)".format(packed))
        elif skipped:
            self.report({'WARNING'}, "{:d} atlas image(s) could not be packed".format(skipped))
        else:
            self.report({'INFO'}, "Every atlas image is already packed")
        return {'FINISHED'}


class MATERIAL_OT_mesh_map_preset_add(AddPresetBase, Operator):
    """Add or remove a Mesh Map Settings preset"""

    bl_idname = "material.mesh_map_preset_add"
    bl_label = "Add Mesh Map Settings Preset"
    preset_menu = "MATERIAL_PT_mesh_map_settings_presets"

    preset_defines = [
        "material = bpy.context.object.active_material if bpy.context.object else None",
    ]

    preset_values = [
        "material.mesh_map_settings.resolution",
        "material.mesh_map_settings.samples",
        "material.mesh_map_settings.use_denoise",
        "material.mesh_map_settings.margin",
        "material.mesh_map_settings.ao_distance",
        "material.mesh_map_settings.edge_radius",
    ]

    preset_subdir = "material_paint_layers/mesh_map_settings"


# Automatic STALE recheck ######################################################

# The panel's `Refresh Status` button is the explicit path; this handler is the automatic one. A
# geometry or transform update queues the object, and a short timer coalesces the queue into one
# re-check, so a burst of updates (a drag, an undo) hashes the mesh once. Paint strokes change
# images, not geometry, so the common painting workflow costs nothing here.
_MESH_MAP_AUTO_REFRESH_DELAY = 0.3

_mesh_map_refresh_pending = []
_mesh_map_refresh_timer_scheduled = False


def _mesh_map_states_can_change(states):
    """Whether a re-check could still change a status: one already valid or stale.

    A state that was never baked stays NONE and one that failed stays ERROR until something bakes
    again; only a valid or stale record can flip to STALE here.
    """
    for state in states:
        if state.status in {'VALID', 'STALE'}:
            return True
    return False


def _mesh_map_auto_refresh_handler(scene, depsgraph):
    global _mesh_map_refresh_timer_scheduled
    try:
        for update in depsgraph.updates:
            if update.id is None:
                continue
            if not (update.is_updated_geometry or update.is_updated_transform):
                continue
            # The update's ID can be any data-block (a mesh, a collection, a scene); only an
            # object that carries mesh map states is a bake target.
            obj = update.id.original
            if not isinstance(obj, bpy.types.Object):
                continue
            if obj.type != 'MESH' or not obj.mesh_map_states:
                continue
            if obj.name not in _mesh_map_refresh_pending:
                _mesh_map_refresh_pending.append(obj.name)
        if _mesh_map_refresh_pending and not _mesh_map_refresh_timer_scheduled:
            _mesh_map_refresh_timer_scheduled = True
            bpy.app.timers.register(
                _mesh_map_auto_refresh_timer, first_interval=_MESH_MAP_AUTO_REFRESH_DELAY)
    except Exception:
        # The recheck is a convenience; it must never break the depsgraph callback.
        _mesh_map_refresh_timer_scheduled = False


def _mesh_map_auto_refresh_timer():
    global _mesh_map_refresh_timer_scheduled
    _mesh_map_refresh_timer_scheduled = False
    pending = list(_mesh_map_refresh_pending)
    _mesh_map_refresh_pending.clear()
    context = bpy.context
    if not pending or context.scene is None:
        return
    depsgraph = context.evaluated_depsgraph_get()
    for name in pending:
        ob = context.scene.objects.get(name)
        if ob is None or ob.type != 'MESH':
            continue
        states = ob.mesh_map_states
        if not states or not _mesh_map_states_can_change(states):
            continue
        if any(state.status == 'BAKING' for state in states):
            # An in-flight bake owns the statuses of its material; re-checking mid-bake would
            # fight the job for the same record.
            continue
        try:
            # The refresh reports through its own notifiers, so the UI follows without help here.
            states.refresh_all(depsgraph=depsgraph)
        except Exception:
            # An object from another scene or a vanished depsgraph is skipped, not fatal.
            pass


class OBJECT_OT_mesh_map_source_add(Operator):
    bl_idname = "object.mesh_map_source_add"
    bl_label = "Use High-poly Source"
    bl_description = "Give this material a high-poly source object or collection"
    bl_options = {'REGISTER', 'UNDO'}

    @classmethod
    def poll(cls, context):
        return mesh_map_owner(context) is not None

    def execute(self, context):
        mat = mesh_map_owner(context)
        ob = context.object
        if mat is None or ob is None:
            return {'CANCELLED'}
        if ob.mesh_map_sources.ensure(material=mat) is None:
            self.report({'ERROR'}, "Cannot create a high-poly source")
            return {'CANCELLED'}
        return {'FINISHED'}


class OBJECT_OT_mesh_map_source_remove(Operator):
    bl_idname = "object.mesh_map_source_remove"
    bl_label = "Remove High-poly Source"
    bl_description = "Remove this material's high-poly source"
    bl_options = {'REGISTER', 'UNDO'}

    @classmethod
    def poll(cls, context):
        return mesh_map_owner(context) is not None

    def execute(self, context):
        mat = mesh_map_owner(context)
        ob = context.object
        if mat is None or ob is None:
            return {'CANCELLED'}
        ob.mesh_map_sources.remove(material=mat)
        return {'FINISHED'}


def mesh_map_objects_for_material(mat):
    """The mesh objects of the whole file that a "bake all" over `mat` covers, sources excluded.

    The rule is the bake's own (#Material.mesh_map_bake_target_objects), so the panel and
    `OBJECT_OT_mesh_map_bake_all` with `object_scope='ALL'` cannot disagree. The C++ side resolves
    the whole list in one pass, so asking for it per object would rescan the sources every time.
    """
    if mat is None:
        return []
    return list(mat.mesh_map_bake_target_objects)


# Bake-all inclusion and atlas helpers #########################################

# The map types the bake-all buttons cover are a material custom property (a comma-separated list
# of type identifiers) so the choice survives save/load. When the property is absent every
# supported map is included, which keeps "Bake All Maps" behaving like it did before the include
# checkboxes existed.
_MESH_MAP_INCLUDE_PROP = "mesh_map_bake_included"
_MESH_MAP_TYPE_IDS = {identifier for (identifier, _name, _desc) in _MESH_MAP_TYPE_ENTRIES}


def mesh_map_included_types(mat):
    """The map types the bake-all buttons cover, or None when every supported map is included."""
    if mat is None:
        return None
    raw = mat.get(_MESH_MAP_INCLUDE_PROP)
    if raw is None:
        return None
    return {token for token in str(raw).split(",") if token in _MESH_MAP_TYPE_IDS}


def mesh_map_included_for_bake(mat):
    """The include state as an actual type set (never None, always a subset of the supported types)."""
    included = mesh_map_included_types(mat)
    if included is None:
        return set(_MESH_MAP_TYPE_IDS)
    return included


def mesh_map_used_types(mat):
    """The map types the material's layer stack actually consumes (MESH_MAP source rows)."""
    used = set()
    if mat is None:
        return used
    for row in mat.paint_layers:
        try:
            if row.source == 'MESH_MAP':
                used.add(row.mesh_map_type)
        except AttributeError:
            # A row kind without a source or a map type contributes nothing.
            pass
    return used


def mesh_map_baking_types(mat):
    """The set of map types currently being baked for `mat` across all its objects."""
    baking = set()
    if mat is None:
        return baking
    for ob in mesh_map_objects_for_material(mat):
        for state in ob.mesh_map_states:
            if state.material == mat and state.status == 'BAKING':
                baking.add(state.type)
    return baking


class MATERIAL_OT_mesh_map_include_toggle(Operator):
    """Flip whether a map type takes part in the Bake All buttons"""

    bl_idname = "material.mesh_map_include_toggle"
    bl_label = "Include Map in Bake All"
    bl_options = {'REGISTER', 'UNDO'}

    type: EnumProperty(name="Map Type", items=_MESH_MAP_TYPE_ENTRIES)

    @classmethod
    def poll(cls, context):
        return mesh_map_owner(context) is not None

    def execute(self, context):
        mat = mesh_map_owner(context)
        included = mesh_map_included_for_bake(mat)
        if self.type in included:
            included.discard(self.type)
        else:
            included.add(self.type)
        mat[_MESH_MAP_INCLUDE_PROP] = ",".join(sorted(included))
        return {'FINISHED'}


class MATERIAL_OT_mesh_map_include_set(Operator):
    """Set the include state of every map type at once"""

    bl_idname = "material.mesh_map_include_set"
    bl_label = "Set Included Mesh Maps"
    bl_options = {'REGISTER', 'UNDO'}

    action: EnumProperty(
        name="Action",
        items=(
            ('ALL', "Enable All", "Include every supported map in the bake-all buttons"),
            ('USED', "Only Used by Layers",
             "Include only the maps the material's layer stack consumes"),
            ('NONE', "Disable All", "Exclude every map from the bake-all buttons"),
        ),
    )

    @classmethod
    def poll(cls, context):
        return mesh_map_owner(context) is not None

    def execute(self, context):
        mat = mesh_map_owner(context)
        if self.action == 'ALL':
            # Deleting the property returns to the implicit every-type state.
            if _MESH_MAP_INCLUDE_PROP in mat:
                del mat[_MESH_MAP_INCLUDE_PROP]
        else:
            chosen = mesh_map_used_types(mat) if self.action == 'USED' else set()
            mat[_MESH_MAP_INCLUDE_PROP] = ",".join(sorted(chosen))
        return {'FINISHED'}


class OBJECT_OT_mesh_map_bake_stale(Operator):
    """Bake every map whose status is Stale; maps of other objects re-bake too when no stale map
    belongs to the active object"""

    bl_idname = "object.mesh_map_bake_stale"
    bl_label = "Bake Stale Maps"
    bl_options = {'REGISTER', 'UNDO'}

    @classmethod
    def poll(cls, context):
        ob = context.object
        if ob is None or ob.type != 'MESH':
            return False
        mat = ob.active_material
        return mat is not None and mat.is_layered

    def execute(self, context):
        ob = context.object
        mat = ob.active_material
        stale = set()
        active_stale = False
        for other in mesh_map_objects_for_material(mat):
            for state in other.mesh_map_states:
                if state.material != mat or state.status != 'STALE':
                    continue
                stale.add(state.type)
                active_stale = active_stale or other == ob
        if not stale:
            self.report({'INFO'}, "No stale mesh map to bake")
            return {'CANCELLED'}
        scope = 'ACTIVE' if active_stale else 'ALL'
        # Forward to the same background job the panel drives; a background run falls through to
        # the synchronous path the bake-all operator itself provides. The job counts its own
        # pairs, elapsed time and ETA (the read-only mesh_map_bake_* properties on Material), so
        # the panel's progress line needs no tracking on this side.
        return bpy.ops.object.mesh_map_bake_all('INVOKE_DEFAULT', types=stale, object_scope=scope)


class OBJECT_OT_mesh_map_bake_maps(Operator):
    """Bake the included maps of the active object"""

    bl_idname = "object.mesh_map_bake_maps"
    bl_label = "Bake All Maps"
    bl_options = {'REGISTER', 'UNDO'}

    @classmethod
    def poll(cls, context):
        ob = context.object
        if ob is None or ob.type != 'MESH':
            return False
        mat = ob.active_material
        return mat is not None and mat.is_layered

    def execute(self, context):
        ob = context.object
        mat = ob.active_material
        included = mesh_map_included_for_bake(mat)
        return bpy.ops.object.mesh_map_bake_all(
            'INVOKE_DEFAULT', types=included, object_scope='ACTIVE')


class OBJECT_OT_mesh_map_bake_objects(Operator):
    """Bake the included maps of every object that uses this material"""

    bl_idname = "object.mesh_map_bake_objects"
    bl_label = "Bake All Objects"
    bl_options = {'REGISTER', 'UNDO'}

    @classmethod
    def poll(cls, context):
        ob = context.object
        if ob is None or ob.type != 'MESH':
            return False
        mat = ob.active_material
        return mat is not None and mat.is_layered

    def execute(self, context):
        ob = context.object
        mat = ob.active_material
        included = mesh_map_included_for_bake(mat)
        return bpy.ops.object.mesh_map_bake_all(
            'INVOKE_DEFAULT', types=included, object_scope='ALL')


class OBJECT_OT_mesh_map_bake_selected_faces(Operator):
    """Bake only the texels of the selected faces; the rest of the atlas keeps its previous bake"""

    bl_idname = "object.mesh_map_bake_selected_faces"
    bl_label = "Bake Selected Faces"
    bl_options = {'REGISTER', 'UNDO'}

    @classmethod
    def poll(cls, context):
        ob = context.object
        if ob is None or ob.type != 'MESH':
            return False
        mat = ob.active_material
        return mat is not None and mat.is_layered

    def execute(self, context):
        ob = context.object
        mat = ob.active_material
        included = mesh_map_included_for_bake(mat)
        # The operator reads the face selection of the active object itself and reports an error
        # when nothing is selected.
        return bpy.ops.object.mesh_map_bake_faces('INVOKE_DEFAULT', types=included)


class OBJECT_OT_mesh_map_bake_island(Operator):
    """Click a face in the viewport to bake its UV island only; the rest of the atlas keeps its
    previous bake"""

    bl_idname = "object.mesh_map_bake_island"
    bl_label = "Bake UV Island"
    bl_options = {'REGISTER'}

    @classmethod
    def poll(cls, context):
        ob = context.object
        if ob is None or ob.type != 'MESH':
            return False
        mat = ob.active_material
        return mat is not None and mat.is_layered

    @staticmethod
    def _island_faces(mesh, start_face):
        """The faces connected to \a start_face through shared UV corner positions."""
        uv_layer = mesh.uv_layers.active
        if uv_layer is None:
            return []
        uv_data = uv_layer.data
        joined = {}
        for polygon in mesh.polygons:
            for loop_index in polygon.loop_indices:
                uv = uv_data[loop_index].uv
                key = (round(uv.x, 5), round(uv.y, 5))
                joined.setdefault(key, []).append(polygon.index)
        faces = {start_face}
        queue = [start_face]
        while queue:
            current = queue.pop()
            for loop_index in mesh.polygons[current].loop_indices:
                uv = uv_data[loop_index].uv
                key = (round(uv.x, 5), round(uv.y, 5))
                for neighbor in joined.get(key, ()):
                    if neighbor not in faces:
                        faces.add(neighbor)
                        queue.append(neighbor)
        return sorted(faces)

    @staticmethod
    def _status_text(context, text):
        # A status hint is a UI nicety; a context without a workspace (scripted or background
        # invoke) simply shows none.
        if context.workspace is not None:
            context.workspace.status_text_set(text)

    def invoke(self, context, _event):
        if context.object is None or context.object.type != 'MESH':
            return {'CANCELLED'}
        context.window_manager.modal_handler_add(self)
        self._status_text(
            context, "Click a face to bake its UV island, Esc or right click cancels")
        return {'RUNNING_MODAL'}

    def modal(self, context, event):
        if event.type == 'ESC' or (event.type == 'RIGHTMOUSE' and event.value == 'PRESS'):
            self._status_text(context, None)
            return {'CANCELLED'}
        if event.type == 'LEFTMOUSE' and event.value == 'PRESS':
            self._status_text(context, None)
            return self._bake_at(context, event.mouse_region_x, event.mouse_region_y)
        return {'PASS_THROUGH'}

    def _bake_at(self, context, mouse_x, mouse_y):
        ob = context.object
        mat = ob.active_material
        from bpy_extras import view3d_utils
        region = context.region
        region_data = context.region_data
        if region is None or region_data is None:
            self.report({'ERROR'}, "No 3D viewport under the click")
            return {'CANCELLED'}
        origin = view3d_utils.region_2d_to_origin_3d(region, region_data, (mouse_x, mouse_y))
        direction = view3d_utils.region_2d_to_vector_3d(region, region_data, (mouse_x, mouse_y))
        # Object.raycast works in object space; the click comes in world space.
        matrix_inverse = ob.matrix_world.inverted()
        result, _hit_location, _hit_normal, face_index = ob.raycast(
            matrix_inverse @ origin,
            matrix_inverse.to_3x3() @ direction,
            depsgraph=context.evaluated_depsgraph_get())
        if not result or face_index < 0:
            self.report({'INFO'}, "No face under the click")
            return {'CANCELLED'}
        faces = self._island_faces(ob.data, face_index)
        if not faces:
            self.report({'ERROR'}, "The clicked face has no UV island")
            return {'CANCELLED'}
        included = mesh_map_included_for_bake(mat)
        # The bake operator reads the face selection of the active object, so the island's faces
        # are selected for the call and the previous selection is always put back afterwards.
        bm = None
        prev_select = []
        try:
            if ob.mode == 'EDIT':
                bm = bmesh.from_edit_mesh(ob.data)
                bm.faces.ensure_lookup_table()
                prev_select = [face.select for face in bm.faces]
                for index in faces:
                    bm.faces[index].select = True
                bm.select_flush_mode()
                bmesh.update_edit_mesh(ob.data)
            else:
                prev_select = [polygon.select for polygon in ob.data.polygons]
                for index in faces:
                    ob.data.polygons[index].select = True
            return bpy.ops.object.mesh_map_bake_faces('INVOKE_DEFAULT', types=included)
        finally:
            if bm is None:
                for polygon, selected in zip(ob.data.polygons, prev_select):
                    polygon.select = selected
            else:
                for face, selected in zip(bm.faces, prev_select):
                    face.select = selected
                bm.select_flush_mode()
                bmesh.update_edit_mesh(ob.data)


class OBJECT_OT_mesh_map_source_match_by_name(Operator):
    """Pair high-poly objects to the low-poly ones of this material by name suffixes

    The high-poly object is looked up with `bpy.data.objects.get`, i.e. across the whole file, not
    just the current scene: a matching object from another scene or a linked library is paired
    too. An existing collection source on the low-poly object is replaced by the object pair; the
    report counts those replacements so the overwrite is not silent.
    """

    bl_idname = "object.mesh_map_source_match_by_name"
    bl_label = "Match by Name"
    bl_options = {'REGISTER', 'UNDO'}

    low_suffix: StringProperty(
        name="Low Suffix", description="Name ending that marks a low-poly object", default="_low",
        maxlen=64)
    high_suffix: StringProperty(
        name="High Suffix", description="Name ending that marks a high-poly object",
        default="_high", maxlen=64)

    @classmethod
    def poll(cls, context):
        return mesh_map_owner(context) is not None

    def invoke(self, context, _event):
        # The suffixes are the only decision; a props dialog keeps the panel at one button.
        return context.window_manager.invoke_props_dialog(self)

    def draw(self, _context):
        layout = self.layout
        layout.use_property_split = True
        layout.prop(self, "low_suffix")
        layout.prop(self, "high_suffix")

    def execute(self, context):
        mat = mesh_map_owner(context)
        if mat is None:
            return {'CANCELLED'}
        lows = mesh_map_objects_for_material(mat)
        if not lows:
            self.report({'ERROR'}, "No object of this material to pair")
            return {'CANCELLED'}
        paired = 0
        replaced_collections = 0
        unmatched = []
        for low in lows:
            # A high-poly object of the same material is a source, not a low-poly target: its name
            # carries the high suffix. Skipping it also keeps the pair from matching itself.
            if self.high_suffix and low.name.endswith(self.high_suffix):
                continue
            stem = low.name
            if self.low_suffix and stem.endswith(self.low_suffix):
                stem = stem[: -len(self.low_suffix)]
            high = bpy.data.objects.get(stem + self.high_suffix)
            if high is None or high.type != 'MESH' or high == low:
                unmatched.append(low.name)
                continue
            source = low.mesh_map_sources.ensure(material=mat)
            if source is None:
                unmatched.append(low.name)
                continue
            # The RNA setters keep the object-XOR-collection invariant; setting both makes the
            # result the same whichever form a previous assignment used. A collection source is
            # replaced by the object pair, which is reported below instead of happening silently.
            if source.high_poly_collection is not None:
                replaced_collections += 1
            source.high_poly = high
            source.high_poly_collection = None
            paired += 1
        report_set = {'WARNING'} if (unmatched or replaced_collections) else {'INFO'}
        message = "Paired {:d} object(s)".format(paired)
        if replaced_collections:
            message += "; replaced {:d} collection source(s) with object pairs".format(
                replaced_collections)
        if unmatched:
            message += "; without a high-poly match: {}".format(", ".join(unmatched))
        if paired:
            self.report(report_set, message)
            return {'FINISHED'}
        self.report({'WARNING'},
                    "No match for: {}".format(", ".join(unmatched) if unmatched else "any object"))
        return {'CANCELLED'}


# Cage preview #############################################################

# The preview draws the cage as a viewport overlay instead of touching the cage object's display
# settings, so a save while previewing cannot turn the temporary wireframe into file data.
_MESH_MAP_CAGE_PREVIEW_COLOR = (1.0, 0.3, 0.3, 0.9)

_mesh_map_cage_preview_handle = None
_mesh_map_cage_preview_batch = None
_mesh_map_cage_preview_key = None
_mesh_map_cage_preview_cages = ()


def _mesh_map_cage_preview_stop():
    """Remove the preview overlay and its cached batches; safe to call when nothing is shown."""
    global _mesh_map_cage_preview_handle, _mesh_map_cage_preview_batch, _mesh_map_cage_preview_key
    global _mesh_map_cage_preview_cages
    if _mesh_map_cage_preview_handle is not None:
        bpy.types.SpaceView3D.draw_handler_remove(_mesh_map_cage_preview_handle, 'WINDOW')
        _mesh_map_cage_preview_handle = None
        _mesh_map_cage_preview_batch = None
        _mesh_map_cage_preview_key = None
        _mesh_map_cage_preview_cages = ()


def _mesh_map_cage_preview_load_post(_scene, _depsgraph):
    # A new file's cages are not the ones the preview was switched on for: the draw callback would
    # quietly draw nothing, but the handler and its cache have no business outliving the file.
    _mesh_map_cage_preview_stop()


def _mesh_map_cage_preview_depsgraph_update(_scene, _depsgraph):
    """Invalidate the cached overlay when the scene updates, and drop it if its owner vanished.

    Runs outside the draw callback, so it is a safe place to touch the handler and the cache.
    Clearing the key here also catches a cage whose vertices changed without its counts or matrix
    changing; the next redraw rebuilds the batches once.
    """
    global _mesh_map_cage_preview_key
    _mesh_map_cage_preview_key = None
    if _mesh_map_cage_preview_handle is None:
        return
    try:
        if mesh_map_owner(bpy.context) is None:
            _mesh_map_cage_preview_stop()
    except Exception:
        _mesh_map_cage_preview_stop()


def _mesh_map_cage_preview_geometry_key(context):
    """The cheap identity of every previewed cage, plus the cage objects themselves.

    Only names, evaluated counts and matrices are read: no `to_mesh()` and no batches. This runs on
    every redraw, so the expensive work stays behind the key comparison in
    #_mesh_map_cage_preview_batches. Returns `(None, ())` when there is nothing to draw.
    """
    mat = mesh_map_owner(context)
    if mat is None:
        return None, ()
    depsgraph = context.evaluated_depsgraph_get()
    key_parts = []
    cages = []
    for ob in mesh_map_objects_for_material(mat):
        for source in ob.mesh_map_sources:
            if source.material != mat or source.cage is None:
                continue
            cage_eval = source.cage.evaluated_get(depsgraph)
            mesh = cage_eval.data
            if mesh is None or not mesh.vertices or not mesh.edges:
                continue
            matrix = cage_eval.matrix_world
            key_parts.append((source.cage.name, len(mesh.vertices), len(mesh.edges),
                              matrix.translation.copy(), matrix.to_quaternion().copy(),
                              matrix.to_scale().copy()))
            cages.append(source.cage)
    return (tuple(key_parts) if key_parts else None), tuple(cages)


def _mesh_map_cage_preview_batches(context):
    """The line batches of every cage of the owner material, keyed by what built them."""
    global _mesh_map_cage_preview_batch, _mesh_map_cage_preview_key
    global _mesh_map_cage_preview_cages
    key, cages = _mesh_map_cage_preview_geometry_key(context)
    if key is None:
        return None
    if key == _mesh_map_cage_preview_key and _mesh_map_cage_preview_batch is not None:
        _mesh_map_cage_preview_cages = cages
        return _mesh_map_cage_preview_batch

    import gpu
    from gpu_extras import batch as gpu_batch

    mat = mesh_map_owner(context)
    depsgraph = context.evaluated_depsgraph_get()
    batches = []
    for ob in mesh_map_objects_for_material(mat):
        for source in ob.mesh_map_sources:
            if source.material != mat or source.cage is None:
                continue
            cage_eval = source.cage.evaluated_get(depsgraph)
            mesh = cage_eval.to_mesh()
            if mesh is None:
                continue
            try:
                verts = [v.co.copy() for v in mesh.vertices]
                edges = [(e.vertices[0], e.vertices[1]) for e in mesh.edges]
            finally:
                cage_eval.to_mesh_clear()
            if not verts or not edges:
                continue
            matrix = cage_eval.matrix_world
            coords = []
            for a, b in edges:
                coords.append(matrix @ verts[a])
                coords.append(matrix @ verts[b])
            shader = gpu.shader.from_builtin('UNIFORM_COLOR')
            batches.append(gpu_batch.batch_for_shader(shader, 'LINES', {"pos": coords}))
    if not batches:
        return None
    _mesh_map_cage_preview_key = key
    _mesh_map_cage_preview_batch = batches
    _mesh_map_cage_preview_cages = cages
    return batches


def _mesh_map_cage_preview_draw():
    """The POST_VIEW overlay callback: draw every cage of the owner material as red lines."""
    global _mesh_map_cage_preview_batch, _mesh_map_cage_preview_key
    import gpu
    try:
        if mesh_map_owner(bpy.context) is None:
            # The owner can vanish between redraws. Removing a draw handler from inside its own
            # callback is unsafe, so the depsgraph handler (or the next toggle/load_post) removes
            # it; here we only skip the work and leave the viewport intact.
            return
        batches = _mesh_map_cage_preview_batches(bpy.context)
    except Exception:
        # A vanished owner or cage just stops the preview; it must never break the viewport.
        _mesh_map_cage_preview_batch = None
        _mesh_map_cage_preview_key = None
        return
    if not batches:
        return
    gpu.state.blend_set('ALPHA')
    gpu.state.line_width_set(2.0)
    shader = gpu.shader.from_builtin('UNIFORM_COLOR')
    shader.uniform_float("color", _MESH_MAP_CAGE_PREVIEW_COLOR)
    for batch in batches:
        batch.draw(shader)


class OBJECT_OT_mesh_map_cage_preview(Operator):
    """Draw the cage of this material's high-poly source as a red wireframe overlay"""

    bl_idname = "object.mesh_map_cage_preview"
    bl_label = "Preview Cage"
    bl_options = {'REGISTER'}

    @classmethod
    def poll(cls, context):
        mat = mesh_map_owner(context)
        if mat is None:
            return False
        ob = context.object
        for source in ob.mesh_map_sources if ob is not None else ():
            if source.material == mat and source.cage is not None:
                return True
        return False

    @staticmethod
    def is_running():
        return _mesh_map_cage_preview_handle is not None

    def execute(self, context):
        global _mesh_map_cage_preview_handle
        if _mesh_map_cage_preview_handle is not None:
            _mesh_map_cage_preview_stop()
            self.report({'INFO'}, "Cage preview off")
            return {'FINISHED'}
        _mesh_map_cage_preview_handle = bpy.types.SpaceView3D.draw_handler_add(
            _mesh_map_cage_preview_draw, (), 'WINDOW', 'POST_VIEW')
        self.report({'INFO'}, "Cage preview on")
        return {'FINISHED'}


def register():
    if _mesh_map_auto_refresh_handler not in bpy.app.handlers.depsgraph_update_post:
        bpy.app.handlers.depsgraph_update_post.append(_mesh_map_auto_refresh_handler)
    if _mesh_map_cage_preview_load_post not in bpy.app.handlers.load_post:
        bpy.app.handlers.load_post.append(_mesh_map_cage_preview_load_post)
    if _mesh_map_cage_preview_depsgraph_update not in bpy.app.handlers.depsgraph_update_post:
        bpy.app.handlers.depsgraph_update_post.append(_mesh_map_cage_preview_depsgraph_update)


def unregister():
    if _mesh_map_auto_refresh_handler in bpy.app.handlers.depsgraph_update_post:
        bpy.app.handlers.depsgraph_update_post.remove(_mesh_map_auto_refresh_handler)
    if _mesh_map_cage_preview_load_post in bpy.app.handlers.load_post:
        bpy.app.handlers.load_post.remove(_mesh_map_cage_preview_load_post)
    if _mesh_map_cage_preview_depsgraph_update in bpy.app.handlers.depsgraph_update_post:
        bpy.app.handlers.depsgraph_update_post.remove(_mesh_map_cage_preview_depsgraph_update)
    if bpy.app.timers.is_registered(_mesh_map_auto_refresh_timer):
        bpy.app.timers.unregister(_mesh_map_auto_refresh_timer)
    _mesh_map_refresh_pending.clear()
    global _mesh_map_refresh_timer_scheduled
    _mesh_map_refresh_timer_scheduled = False
    # A draw handler left behind would keep calling into this module after it is gone.
    _mesh_map_cage_preview_stop()


def mesh_map_summary_status(ob, mat):
    """The worst mesh-map status of `ob` for `mat`, and how many states it has."""
    states = [state for state in ob.mesh_map_states if state.material == mat]
    if len(states) == 0:
        return ('NONE', 0)
    statuses = {state.status for state in states}
    for candidate in ('BAKING', 'ERROR', 'STALE', 'VALID'):
        if candidate in statuses:
            return (candidate, len(states))
    return ('NONE', len(states))


classes = (
    OBJECT_OT_mesh_map_refresh,
    MATERIAL_OT_mesh_map_add_layer,
    MATERIAL_OT_mesh_map_slot_new,
    MATERIAL_OT_mesh_map_slot_remove,
    MATERIAL_OT_mesh_map_include_toggle,
    MATERIAL_OT_mesh_map_include_set,
    MATERIAL_OT_mesh_map_id_color_add,
    MATERIAL_OT_mesh_map_id_color_remove,
    OBJECT_OT_mesh_map_bake_stale,
    OBJECT_OT_mesh_map_bake_maps,
    OBJECT_OT_mesh_map_bake_objects,
    OBJECT_OT_mesh_map_bake_selected_faces,
    OBJECT_OT_mesh_map_bake_island,
    OBJECT_OT_mesh_map_source_add,
    OBJECT_OT_mesh_map_source_remove,
    OBJECT_OT_mesh_map_source_match_by_name,
    OBJECT_OT_mesh_map_cage_preview,
    OBJECT_OT_mesh_map_image_open,
    OBJECT_OT_mesh_map_image_save,
    OBJECT_OT_mesh_map_image_pack_all,
    MATERIAL_OT_mesh_map_preset_add,
)
