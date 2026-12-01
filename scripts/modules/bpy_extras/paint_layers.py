# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""User-created Paint Layer types for the PBR paint-layer stack.

A *layer type* is a recipe that builds an ordinary subtree of stack rows: a folder, generators,
fills, corrections, masks and nested folders. The type itself adds no evaluation path -- the rows
it builds are the same rows the user could add by hand, so composite, GPU generation, bake, undo,
copy and save all keep working unchanged.

A type is registered from an add-on::

    from bpy_extras import paint_layers as plt

    plt.register_layer_type(
        "example.rust_metal",
        label="Rust Metal",
        icon='MATERIAL',
        parameters=(
            plt.LayerParameter("scale", "FLOAT", default=6.0, min=0.1, max=100.0),
            plt.LayerParameter("amount", "FLOAT", default=0.7, min=0.0, max=1.0),
        ),
        build=build_rust_metal,
    )

A type also declares what kind of row its instance is: the default ``LAYER`` is an ordinary
``STACK`` folder, ``EFFECT`` is a content correction in some row's ``effects``, and ``MASK_ITEM``
is an item of some row's ``mask_items``. The instance's type identity and parameter values live
in the row's system properties under private ``_pl_`` keys; row kinds never read them, and the
kind-parameter collection skips them. That keeps the file readable without the add-on: a missing
type leaves a working row (and its built rows) in place.

The functions here are the public API. The panels and menus that draw it live in
``scripts/startup``; this module has no UI classes so an add-on can use it from any context.
"""

from __future__ import annotations

import sys
import traceback
import uuid

import bpy

__all__ = (
    "LayerParameter",
    "PaintLayerType",
    "LayerTypeError",
    "LayerParams",
    "TYPE_KEY",
    "VERSION_KEY",
    "ICON_KEY",
    "SCRIPT_KEY",
    "PARAM_PREFIX",
    "OWNER_KEY",
    "TOKEN_KEY",
    "GROUP_KEY",
    "RESERVED_PREFIX",
    "register_layer_type",
    "unregister_layer_type",
    "layer_types",
    "get_layer_type",
    "type_id",
    "type_of",
    "set_type",
    "clear_type",
    "ensure_parameters",
    "params",
    "get_param",
    "set_param",
    "reset_params",
    "kind_param",
    "get_kind_param",
    "set_kind_param",
    "add_child",
    "add_generator",
    "add_fill",
    "add_filter",
    "add_mask",
    "add_mask_filter",
    "add_node_group_layer",
    "add_node_group_filter",
    "add_node_group_correction",
    "add_node_group_generator",
    "add_material_layer",
    "generated_children",
    "row_owner",
    "create_layer",
    "rebuild_layer",
    "migrate_materials",
    "run_script",
    "script_name",
    "script_namespace",
    "reset_runtime_caches",
    "set_script",
    "draw_layer_type_ui",
    "draw_parameter",
    "draw_enum_parameter",
    "active_layer",
    "active_row",
)

# ---------------------------------------------------------------------------------------------
# Storage keys.

#: The row's registered type idname.
TYPE_KEY = "_pl_type"
#: The type's schema version at the time the instance was built.
VERSION_KEY = "_pl_version"
#: The icon name the type's rows show, read by the C++ Outliner without running Python.
ICON_KEY = "_pl_icon"
#: The name of the Text datablock bound to the row.
SCRIPT_KEY = "_pl_script"
#: Prefix of the parameter values (``_pl_p_<parameter name>``).
PARAM_PREFIX = "_pl_p_"
#: The marker of the instance on rows the type's ``build`` created.
OWNER_KEY = "_pl_owner"
#: The row's own instance identity, copied with the row so a duplicate's generated children still
#: belong to it.
TOKEN_KEY = "_pl_token"
#: Every reserved key starts with this; the kind-parameter collection skips the prefix.
RESERVED_PREFIX = "_pl_"
#: The nested group in the row's system properties that holds every key above. The root then keeps
#: only the kind's own parameters, and the type's keys are found in one place rather than by name;
#: the keys inside keep their names, so ``'["_pl_p_x"]'`` paths and existing files stay valid.
GROUP_KEY = "_pl"

_MISSING = object()


class LayerTypeError(Exception):
    """A layer type could not be registered, built or read."""


class LayerParameter:
    """One user parameter of a layer type.

    ``type`` is one of ``FLOAT``, ``INT``, ``BOOL``, ``COLOR``, ``VECTOR``, ``STRING`` or
    ``ENUM``. A ``COLOR`` stores four floats (alpha defaults to 1), a ``VECTOR`` three. An
    ``ENUM`` stores the identifier of one of ``items`` and draws as a menu. ``min``/``max`` and
    ``soft_min``/``soft_max`` become the slider range and the soft range of the value's UI data.
    """

    __slots__ = (
        "name", "type", "default", "label", "description", "min", "max",
        "soft_min", "soft_max", "subtype", "items", "precision",
    )

    _TYPES = {'FLOAT', 'INT', 'BOOL', 'COLOR', 'VECTOR', 'STRING', 'ENUM'}
    _SUBTYPES = {
        'NONE', 'FACTOR', 'PERCENTAGE', 'ANGLE', 'TIME', 'TIME_ABSOLUTE', 'DISTANCE',
        'DISTANCE_DIAMETER', 'DISTANCE_CAMERA', 'POWER', 'TEMPERATURE', 'COLOR',
        'TRANSLATION', 'DIRECTION', 'VELOCITY', 'ACCELERATION', 'XYZ', 'XYZ_LENGTH',
        'COORDINATES', 'EULER', 'QUATERNION', 'AXISANGLE', 'LENGTH', 'MASS',
        'WAVELENGTH', 'FREQUENCY', 'PIXEL', 'PIXEL_DIAMETER', 'COLOR_GAMMA',
        'COLOR_TEMPERATURE',
    }

    def __init__(self, name, type="FLOAT", default=None, *, label=None, description="",
                 min=None, max=None, soft_min=None, soft_max=None, subtype="NONE",
                 items=(), precision=3):
        if not isinstance(name, str) or not name:
            raise LayerTypeError("A parameter name must be a non-empty string")
        if not all(ch.isalnum() or ch == '_' for ch in name):
            raise LayerTypeError("Parameter {!r} may contain only letters, digits and '_'".format(name))
        # A leading underscore is how LayerParams reaches its own slots, so an attribute access to
        # a parameter named this way is refused; reject it up front instead of making it unreachable.
        if name.startswith("_"):
            raise LayerTypeError(
                "Parameter name {!r} may not start with '_'".format(name))
        # The value's key is the prefix plus the name, and an IDProperty name holds 63 bytes; a
        # longer name would be truncated silently and read back as another parameter.
        if len((PARAM_PREFIX + name).encode("utf-8")) > 63:
            raise LayerTypeError(
                "Parameter {!r} is too long for an IDProperty key (at most {} bytes)".format(
                    name, 63 - len(PARAM_PREFIX)))
        if name in {"row", "type", "group", "as_dict"}:
            raise LayerTypeError(
                "Parameter name {!r} is reserved by LayerParams".format(name))
        if type not in self._TYPES:
            raise LayerTypeError("Parameter {!r} has an unknown type {!r}".format(name, type))
        if subtype not in self._SUBTYPES:
            raise LayerTypeError("Parameter {!r} has an unknown subtype {!r}".format(name, subtype))
        if type == 'ENUM':
            raw_items = items or ()
            for item in raw_items:
                # A bare string would otherwise pass for a sequence and turn into its characters.
                if not isinstance(item, (tuple, list)):
                    raise LayerTypeError(
                        "Enum item {!r} of {!r} must be an (identifier, label) tuple".format(
                            item, name))
            items = tuple(tuple(item) for item in raw_items)
            if not items:
                raise LayerTypeError("Enum parameter {!r} needs items".format(name))
            normalized = []
            for item in items:
                if len(item) < 2:
                    raise LayerTypeError("Enum item of {!r} needs an identifier and a label".format(name))
                ident, item_label = item[0], item[1]
                item_description = item[2] if len(item) > 2 else ""
                normalized.append((str(ident), str(item_label), str(item_description)))
            items = tuple(normalized)
            if default is None:
                default = items[0][0]
            elif str(default) not in {item[0] for item in items}:
                # A default outside the menu would show a value the popup can never select.
                raise LayerTypeError(
                    "Enum parameter {!r} has a default {!r} that is not one of its items".format(
                        name, default))
        self.name = name
        self.type = type
        try:
            self.default = self._coerce(default)
        except (TypeError, ValueError) as ex:
            raise LayerTypeError(
                "Parameter {!r} has a default {!r} that cannot be coerced: {}".format(
                    name, default, ex)) from ex
        self.label = label if label is not None else name.replace("_", " ").title()
        self.description = description
        self.min = min
        self.max = max
        self.soft_min = soft_min
        self.soft_max = soft_max
        self.subtype = subtype
        self.items = tuple(items) if type == 'ENUM' else ()
        # The UI data of a float shows at most six decimals. `min`/`max` name the parameter's
        # range here, so the clamp cannot use the builtins of the same name.
        decimals = int(3 if precision is None else precision)
        self.precision = 0 if decimals < 0 else (6 if decimals > 6 else decimals)

    def _coerce(self, value):
        if value is None:
            if self.type == 'FLOAT':
                return 0.0
            if self.type == 'INT':
                return 0
            if self.type == 'BOOL':
                return False
            if self.type == 'STRING':
                return ""
            if self.type == 'COLOR':
                return (0.0, 0.0, 0.0, 1.0)
            if self.type == 'VECTOR':
                return (0.0, 0.0, 0.0)
            return ""
        if self.type == 'FLOAT':
            return float(value)
        if self.type == 'INT':
            return int(value)
        if self.type == 'BOOL':
            return bool(value)
        if self.type == 'STRING':
            return str(value)
        if self.type == 'COLOR':
            values = list(value)
            if len(values) == 3:
                values.append(1.0)
            return tuple(float(component) for component in values[:4])
        if self.type == 'VECTOR':
            return tuple(float(component) for component in list(value)[:3])
        return str(value)

    def __repr__(self):
        return "LayerParameter({!r}, {!r}, default={!r})".format(
            self.name, self.type, self.default)


class PaintLayerType:
    """A registered layer type: identity, role(s), parameter schema and build/update/draw callbacks.

    ``build(context, row, params)`` runs once when an instance is added and must configure the
    instance row. For a ``LAYER`` instance that row is a folder and ``build`` fills it with
    ordinary stack rows; for ``EFFECT`` and ``MASK_ITEM`` instances the row is itself a content
    correction or mask item, so ``build`` sets the correction's kind parameters/mapping/blend
    instead of adding children (helpers such as :func:`add_mask` still work on it).
    ``update(context, row, params)`` applies changed parameters to an existing instance; it is
    optional. ``draw(context, layout, row, params)`` adds a type's own widgets to the Layer
    Material Properties panel; ``draw_header(context, layout, row, params)`` does the same above
    the parameters. Any callback may be omitted.

    ``roles`` says which instance kinds the type can build. ``source`` picks the correction kind
    (``IMAGE``, ``CONSTANT``, ``FILTER`` or ``GENERATOR``); ``filter`` and ``generator`` name the
    subtype when ``source`` is ``FILTER`` or ``GENERATOR``. A ``LAYER``-only type leaves the three
    unused.

    ``color`` is one of the Outliner's colour tags (``NONE``, ``COLOR_01`` .. ``COLOR_08``) and
    colours the type's rows only where the user has not chosen a colour yet.

    ``migrate(context, row, params, from_version)`` is called once on a row whose stored
    ``_pl_version`` is older than the type's ``version``, before its ``update``; it may rewrite
    params or the built rows. Newer files are never migrated down.
    """

    def __init__(self, idname, label=None, description="", icon='NONE', color='NONE',
                 roles=("LAYER",),
                 source="IMAGE", filter="NONE", generator="GRADIENT",
                 parameters=(), build=None, update=None, draw=None, draw_header=None,
                 script="", order=0, version=1, migrate=None, auto_update=True):
        if not isinstance(idname, str) or not idname:
            raise LayerTypeError("A layer type idname must be a non-empty string")
        if any(ch.isspace() for ch in idname):
            raise LayerTypeError("Layer type idname {!r} may not contain spaces".format(idname))
        self.idname = idname
        self.label = label if label is not None else idname
        self.description = description
        self.icon = icon or 'NONE'
        self.color = color or 'NONE'
        self.roles = tuple(roles)
        if not self.roles:
            raise LayerTypeError("Layer type {!r} declares no role".format(idname))
        for role in self.roles:
            if role not in {'LAYER', 'EFFECT', 'MASK_ITEM'}:
                raise LayerTypeError("Layer type {!r} has an unknown role {!r}".format(idname, role))
        self.source = source
        self.filter = filter
        self.generator = generator
        # Only the correction roles read the source/filter/generator trio, so a LAYER-only type
        # may leave them at their defaults without being held to the correction rules.
        if 'EFFECT' in self.roles:
            if source not in {'IMAGE', 'CONSTANT', 'FILTER', 'GENERATOR'}:
                raise LayerTypeError(
                    "Effect layer type {!r} has an unknown source {!r}".format(idname, source))
            if source == 'FILTER' and filter in {None, 'NONE', ''}:
                raise LayerTypeError(
                    "Effect layer type {!r} uses the Filter source but declares no filter".format(idname))
            if source == 'GENERATOR' and not generator:
                raise LayerTypeError(
                    "Effect layer type {!r} uses the Generator source but declares no generator".format(
                        idname))
        if 'MASK_ITEM' in self.roles:
            if source not in {'IMAGE', 'CONSTANT', 'FILTER'}:
                raise LayerTypeError(
                    "Mask layer type {!r} has an unknown source {!r}".format(idname, source))
            if source == 'FILTER' and filter in {None, 'NONE', ''}:
                raise LayerTypeError(
                    "Mask layer type {!r} uses the Filter source but declares no filter".format(idname))
        self.parameters = tuple(parameters or ())
        seen = set()
        for param in self.parameters:
            if not isinstance(param, LayerParameter):
                raise LayerTypeError(
                    "Layer type {!r} has a parameter that is not a LayerParameter".format(idname))
            if param.name in seen:
                raise LayerTypeError(
                    "Layer type {!r} repeats the parameter {!r}".format(idname, param.name))
            seen.add(param.name)
        self.build = build
        self.update = update
        self.draw = draw
        self.draw_header = draw_header
        self.script = script or ""
        self.order = order
        self.version = int(version)
        self.migrate = migrate
        self.auto_update = bool(auto_update)

    def param(self, name):
        for param in self.parameters:
            if param.name == name:
                return param
        return None

    def __call__(self, cls):
        """Let ``@register_layer_type(...)`` decorate a class that carries the callbacks."""
        if not isinstance(cls, type):
            raise LayerTypeError("A layer type decorator must be applied to a class")
        if self.build is None:
            self.build = getattr(cls, "build", None)
        if self.update is None:
            self.update = getattr(cls, "update", None)
        if self.draw is None:
            self.draw = getattr(cls, "draw", None)
        if self.draw_header is None:
            self.draw_header = getattr(cls, "draw_header", None)
        if self.migrate is None:
            self.migrate = getattr(cls, "migrate", None)
        _TYPES[self.idname] = self
        return cls

    def __repr__(self):
        return "PaintLayerType({!r})".format(self.idname)


_TYPES: dict[str, PaintLayerType] = {}

# A registration of a newly known type asks for one migration pass. It cannot run inside
# `register_layer_type`: under `@register_layer_type(...)` the decorator call happens before the
# class body and `__call__`, so `migrate`/`build`/`update` are not bound yet and a stale row would
# be marked current without its user `migrate` ever running. A one-shot timer fires after both.
_MIGRATE_PENDING = False


def _run_pending_migrations():
    """Run the migration a registration asked for, now that the callbacks are bound."""
    global _MIGRATE_PENDING
    _MIGRATE_PENDING = False
    try:
        migrate_materials()
    except Exception as ex:
        # Enabling an add-on must not fail because one row could not be migrated.
        print("Paint layer type storage migration failed: {}".format(ex))
    return None


def _schedule_migration():
    """Ask for one migration pass from a timer, folding repeated registrations into one."""
    global _MIGRATE_PENDING
    if _MIGRATE_PENDING:
        return
    _MIGRATE_PENDING = True
    try:
        bpy.app.timers.register(_run_pending_migrations, first_interval=0.0)
    except (RuntimeError, ValueError):
        # Timers are unavailable in some states (a file load); drop the flag so a later
        # registration can ask again instead of leaving the request silently pending forever.
        _MIGRATE_PENDING = False


def register_layer_type(idname, label=None, **kwargs):
    """Register a layer type and return it.

    The same call also works as a class decorator: the returned type is callable, so a class
    defined under ``@register_layer_type(...)`` supplies any callback the call did not pass.
    Re-registering an idname replaces the previous definition, which is what an add-on reload
    needs.

    An idname is one global key, so two add-ons that register the same idname do not coexist: the
    one registered last (the last enabled or reloaded) is the active definition, and the other's
    rows now resolve to it. Unregistering the idname removes that active definition, and an
    earlier one is not restored -- register again to bring a type back.
    """
    layer_type = PaintLayerType(idname, label=label, **kwargs)
    newly_known = layer_type.idname not in _TYPES
    if not newly_known:
        # Last registration wins by policy; say so, because two add-ons fighting over one idname
        # are otherwise invisible.
        print("Paint layer type {!r} replaces an already registered type".format(layer_type.idname))
    _TYPES[layer_type.idname] = layer_type
    # A file opened before the add-on was enabled kept its flat rows because the type was unknown.
    # Now that it is known, migrate them so their parameter UI data is restored while the add-on is
    # alive. Only a newly known idname can unlock such rows; a replacement type leaves migration to
    # the caller, as before. Registration during startup has no data yet, and the pass is then empty.
    #
    # The pass is deferred to a timer on purpose: in the decorator form the class body and
    # `__call__` bind `migrate`/`build`/`update` only after this call returns. Running here would
    # bump a stale row's stored version with `migrate` still None and lose the user's migration.
    if newly_known and getattr(bpy, "data", None) is not None:
        _schedule_migration()
    return layer_type


def unregister_layer_type(idname):
    """Remove the type with ``idname``; instances keep their rows and metadata."""
    return _TYPES.pop(idname, None) is not None


def layer_types():
    """Every registered type, in menu order (``order``, then label)."""
    return tuple(sorted(_TYPES.values(), key=lambda item: (item.order, item.label.lower())))


def get_layer_type(idname):
    return _TYPES.get(idname)


# ---------------------------------------------------------------------------------------------
# Row storage.


def _group(row, create=False):
    """The group that holds the row's type keys, or None.

    On a build with the read-only ``custom_properties`` property the type keys live in a nested
    group, which only that property wraps with the UI data a parameter needs. Create it through the
    root, because a group made straight from Python has none.
    """
    if hasattr(row, "custom_properties"):
        group = row.custom_properties
        if group is not None:
            return group
        if not create:
            return None
        try:
            root = row.bl_system_properties_get(do_create=True)
        except (AttributeError, TypeError):
            return None
        if root is None:
            return None
        if GROUP_KEY not in root.keys():
            root[GROUP_KEY] = {}
        return row.custom_properties
    # A build that predates the property has no container at all: its keys are flat in the root. Keep
    # reading and writing them there so the module works with the binary before its C++ rebuild.
    try:
        return row.bl_system_properties_get(do_create=create)
    except (AttributeError, TypeError):
        return None


def _has(group, key):
    return group is not None and key in group.keys()


def _read(group, key, default=None):
    if group is None or key not in group.keys():
        return default
    try:
        value = group[key]
    except (KeyError, TypeError):
        return default
    # Arrays (`COLOR`, `VECTOR`) arrive as IDPropertyArray wrappers; the API hands out tuples.
    if not isinstance(value, (str, int, float, bool)) and hasattr(value, "__len__"):
        try:
            return tuple(value)
        except TypeError:
            pass
    return value


def _tag_update(row):
    material = getattr(row, "id_data", None)
    if material is not None:
        try:
            material.update_tag()
        except (AttributeError, RuntimeError):
            pass


def type_id(row):
    """The idname of the type the row is an instance of, or an empty string."""
    return _read(_group(row), TYPE_KEY, "")


def type_of(row):
    """The registered type of the row, or None when it is not a typed row or is missing."""
    return _TYPES.get(type_id(row))


def _adopt_flat_type_keys(row, group):
    """Carry flat legacy keys into the container before a write through it.

    `set_type` may be the first write on a row left flat because its type was not known when the
    file was opened. Copying the values first keeps them when the flat keys are dropped; a value
    already in the container wins, and a failed move is reported instead of losing the value.
    """
    if group is None or not hasattr(row, "custom_properties") or row.custom_properties is None:
        return
    try:
        root = row.bl_system_properties_get(do_create=False)
    except (AttributeError, TypeError):
        return
    if root is None:
        return
    existing = set(group.keys())
    for key in list(root.keys()):
        if key == GROUP_KEY or not key.startswith(RESERVED_PREFIX):
            continue
        if key not in existing:
            value = _read(root, key)
            # Arrays arrive as tuples; the writer takes the list `_coerce_for` also writes.
            if isinstance(value, tuple):
                value = list(value)
            try:
                group[key] = value
                existing.add(key)
            except (TypeError, RuntimeError) as ex:
                print("Paint layer type: could not move flat key {!r} on {!r}: {}".format(
                    key, getattr(row, "name", ""), ex))
        try:
            del root[key]
        except (KeyError, TypeError, RuntimeError):
            print("Paint layer type: could not drop flat key {!r} on {!r}".format(
                key, getattr(row, "name", "")))


def _drop_flat_type_keys(row):
    """Remove stale flat type keys from the root once the container holds them.

    A row written before the container existed keeps its keys flat. A later write through
    :func:`_group` goes into the container, so the old flat keys would otherwise be saved forever,
    enter the bake hash, and resurrect the type after :func:`clear_type` cleared only the container.
    Only a row that actually has a container is touched: on an older build the root is the storage.
    """
    if not hasattr(row, "custom_properties") or row.custom_properties is None:
        return
    try:
        root = row.bl_system_properties_get(do_create=False)
    except (AttributeError, TypeError):
        return
    if root is None:
        return
    for key in list(root.keys()):
        if key == GROUP_KEY or not key.startswith(RESERVED_PREFIX):
            continue
        try:
            del root[key]
        except (KeyError, TypeError, RuntimeError):
            # The move is best-effort: a key the build refuses still leaves the container correct.
            print("Paint layer type: could not drop stale flat key {!r} on {!r}".format(
                key, getattr(row, "name", "")))


def set_type(row, layer_type):
    """Mark the row as an instance of ``layer_type`` (a type or an idname)."""
    if isinstance(layer_type, PaintLayerType):
        layer_type = layer_type.idname
    if not isinstance(layer_type, str) or not layer_type:
        raise LayerTypeError("set_type needs a registered type or its idname")
    group = _group(row, create=True)
    if group is None:
        raise LayerTypeError("The row cannot take a type mark on this build")
    # A legacy flat row may be written through the container for the first time here; carry its
    # values over before defaults and the flat-key cleanup could replace or drop them.
    _adopt_flat_type_keys(row, group)
    old_type = _read(group, TYPE_KEY, "")
    # A row without a token is a fresh instance or a generated child of another one. A cleared
    # instance (no type but its own token) and a re-marked typed row keep theirs, so the children
    # they already built stay found.
    if not _has(group, TOKEN_KEY) or (not old_type and _has(group, OWNER_KEY)):
        group[TOKEN_KEY] = uuid.uuid4().hex
    group[TYPE_KEY] = layer_type
    registered = _TYPES.get(layer_type)
    group[VERSION_KEY] = registered.version if registered is not None else 1
    _tag_update(row)
    if registered is not None:
        ensure_parameters(row, registered)
        _apply_display(row, registered)
    _drop_flat_type_keys(row)


def _apply_display(row, layer_type):
    """Write the type's display hints: the icon name the Outliner reads and the row colour.

    The icon goes into the system properties so the C++ Outliner can draw it without calling into
    Python. The colour is applied only to a row that has none of its own, so re-marking a row
    never overwrites a colour the user picked.
    """
    icon = getattr(layer_type, "icon", "") or ""
    if icon and icon != 'NONE':
        group = _group(row, create=True)
        if group is not None:
            group[ICON_KEY] = icon
    color = getattr(layer_type, "color", 'NONE') or 'NONE'
    if color != 'NONE' and getattr(row, "color_tag", 'NONE') == 'NONE':
        # Only a folder row takes a colour tag; a correction or mask item refuses it, and that
        # is not an error for a type that builds one of those roles.
        try:
            row.color_tag = color
        except (TypeError, AttributeError, RuntimeError):
            pass


def clear_type(row):
    """Remove the type identity and the parameters; the built rows and the token stay.

    Keeping the instance token means a row re-marked with a type still finds the rows it built
    before, so ``update`` does not build a second set; that holds even when the type is not
    registered at the time of the clear. The bound script's name is part of the row, not of the
    type, so it also stays. The row's colour tag is left as it is: the user may have chosen it.
    """
    group = _group(row)
    if group is None:
        # A legacy row written before the container existed, or a build without the property: its
        # type keys are flat in the root, and the missing-type Remove button must still clear them.
        try:
            group = row.bl_system_properties_get(do_create=False)
        except (AttributeError, TypeError):
            group = None
    if group is None:
        return
    for key in list(group.keys()):
        if key == GROUP_KEY:
            continue
        if key == TYPE_KEY or key == VERSION_KEY or key == ICON_KEY or key.startswith(PARAM_PREFIX):
            try:
                del group[key]
            except (KeyError, TypeError):
                pass
    _tag_update(row)
    # The root may still hold a copy from before the container was introduced; clearing only the
    # container would let the flat fallback resurrect the type.
    _drop_flat_type_keys(row)


# ---------------------------------------------------------------------------------------------
# Parameters.


def _ui_update(group, key, param):
    """Give the stored value the UI data the schema asks for, best effort."""
    kwargs = {}
    if param.type in {'FLOAT', 'INT'}:
        if param.min is not None:
            kwargs["min"] = param.min
        if param.max is not None:
            kwargs["max"] = param.max
        if param.soft_min is not None:
            kwargs["soft_min"] = param.soft_min
        if param.soft_max is not None:
            kwargs["soft_max"] = param.soft_max
    if param.type == 'FLOAT':
        if param.subtype != 'NONE':
            kwargs["subtype"] = param.subtype
        kwargs["precision"] = param.precision
    if param.type == 'COLOR':
        kwargs["subtype"] = 'COLOR'
    if param.type == 'VECTOR' and param.subtype != 'NONE':
        kwargs["subtype"] = param.subtype
    if param.description:
        kwargs["description"] = param.description
    if not kwargs:
        return
    try:
        group.id_properties_ui(key).update(**kwargs)
    except (AttributeError, TypeError, ValueError, RuntimeError):
        pass


def ensure_parameters(row, layer_type):
    """Create missing parameter values with their defaults and refresh their UI data."""
    if isinstance(layer_type, str):
        layer_type = _TYPES.get(layer_type)
    if layer_type is None:
        return
    group = _group(row, create=True)
    for param in layer_type.parameters:
        key = PARAM_PREFIX + param.name
        if not _has(group, key):
            group[key] = _coerce_for(param, param.default)
        _ui_update(group, key, param)


def _coerce_for(param, value):
    if param.type == 'FLOAT':
        return float(value)
    if param.type == 'INT':
        return int(value)
    if param.type == 'BOOL':
        return bool(value)
    if param.type == 'STRING':
        return str(value)
    if param.type == 'COLOR':
        values = list(value)
        if len(values) == 3:
            values.append(1.0)
        return [float(component) for component in values[:4]]
    if param.type == 'VECTOR':
        return [float(component) for component in list(value)[:3]]
    return str(value)


class LayerParams:
    """Attribute access over one row's parameter values.

    ``LayerParams(row).scale`` reads, ``= 12.0`` writes. Reading a parameter the type declares but
    whose value is missing returns its schema default; reading or writing one the type does not
    declare raises ``AttributeError``. ``group`` is the row's system-property group for custom
    drawing.
    """

    __slots__ = ("_row",)

    def __init__(self, row):
        object.__setattr__(self, "_row", row)

    @property
    def row(self):
        return object.__getattribute__(self, "_row")

    @property
    def type(self):
        return type_of(self.row)

    @property
    def group(self):
        return _group(self.row)

    def _param(self, name):
        layer_type = self.type
        return layer_type.param(name) if layer_type is not None else None

    def __getattr__(self, name):
        if name.startswith("_"):
            raise AttributeError(name)
        param = self._param(name)
        if param is None:
            raise AttributeError("The row's type has no parameter {!r}".format(name))
        return get_param(self.row, name)

    def __setattr__(self, name, value):
        if name.startswith("_"):
            object.__setattr__(self, name, value)
            return
        if self._param(name) is None:
            raise AttributeError("The row's type has no parameter {!r}".format(name))
        set_param(self.row, name, value)

    def __getitem__(self, name):
        return get_param(self.row, name)

    def __setitem__(self, name, value):
        set_param(self.row, name, value)

    def as_dict(self):
        layer_type = self.type
        if layer_type is None:
            return {}
        return {param.name: get_param(self.row, param.name) for param in layer_type.parameters}

    def __repr__(self):
        return "LayerParams({!r})".format(self.as_dict())


def params(row):
    """A parameter proxy over ``row``."""
    return LayerParams(row)


def get_param(row, name, default=_MISSING):
    """Read a parameter; with no ``default``, fall back to the type's schema default."""
    layer_type = type_of(row)
    param = layer_type.param(name) if layer_type is not None else None
    value = _read(_group(row), PARAM_PREFIX + name, _MISSING)
    if value is not _MISSING:
        return value
    if default is not _MISSING:
        return default
    if param is not None:
        return param.default
    raise KeyError("The row has no parameter {!r}".format(name))


def set_param(row, name, value):
    """Write a parameter value, coercing it to the schema's type."""
    layer_type = type_of(row)
    param = layer_type.param(name) if layer_type is not None else None
    if param is None:
        raise KeyError("The row's type has no parameter {!r}".format(name))
    group = _group(row, create=True)
    key = PARAM_PREFIX + name
    try:
        group[key] = _coerce_for(param, value)
    except (TypeError, ValueError) as ex:
        raise LayerTypeError(
            "Parameter {!r} could not take {!r}: {}".format(name, value, ex)) from ex
    _ui_update(group, key, param)
    _tag_update(row)


def reset_params(row):
    """Restore every parameter of the row's type to its schema default."""
    layer_type = type_of(row)
    if layer_type is None:
        return
    for param in layer_type.parameters:
        set_param(row, param.name, param.default)


# ---------------------------------------------------------------------------------------------
# Ordinary kind parameters.


def kind_param(row, name):
    """The row's kind parameter with ``name``, or None."""
    for param in row.kind_params:
        if param.name == name:
            return param
    return None


def set_kind_param(row, name, value):
    """Write a kind parameter by name through its typed RNA property."""
    param = kind_param(row, name)
    if param is None:
        raise KeyError("The row's kind has no parameter {!r}".format(name))
    kind = param.type
    if kind == 'FLOAT':
        param.value = float(value)
    elif kind == 'INT':
        param.int_value = int(value)
    elif kind == 'BOOL':
        param.bool_value = bool(value)
    elif kind == 'ENUM':
        param.enum_value = str(value)
    elif kind == 'COLOR':
        param.color_value = tuple(float(component) for component in value)
    elif kind == 'VECTOR':
        param.vector_value = tuple(float(component) for component in value[:3])
    else:
        param.value = value
    return param


def get_kind_param(row, name, default=None):
    """Read a kind parameter by name."""
    param = kind_param(row, name)
    if param is None:
        return default
    kind = param.type
    if kind == 'FLOAT':
        return param.value
    if kind == 'INT':
        return param.int_value
    if kind == 'BOOL':
        return param.bool_value
    if kind == 'ENUM':
        return param.enum_value
    if kind == 'COLOR':
        return tuple(param.color_value)
    if kind == 'VECTOR':
        return tuple(param.vector_value)
    return param.value


# ---------------------------------------------------------------------------------------------
# Building a type's subtree.


def _material_of(row):
    material = getattr(row, "id_data", None)
    if material is None or not hasattr(material, "paint_layers"):
        raise LayerTypeError("The row is not part of a layered material")
    return material


def _mark_owner(row, owner):
    if row is None:
        raise LayerTypeError(
            "The stack refused the new row; see the information report for the reason")
    group = _group(row, create=True)
    group[OWNER_KEY] = str(owner.marker)
    # The token is the identity that survives a copy: every row a type builds carries its folder's
    # token, so a duplicate of the folder still finds them.
    token = _read(_group(owner), TOKEN_KEY, "")
    if token:
        group[TOKEN_KEY] = token
    return row


def add_child(row, name=None, source='STACK'):
    """Add an ordinary row inside the folder ``row`` and return it.

    ``name`` is the row's name; ``source`` one of the stack's source identifiers. The child is
    marked with the instance's marker and token, so :func:`generated_children` can find what a type
    built and a duplicate of the folder keeps finding it.
    """
    material = _material_of(row)
    child = material.paint_layers.new(
        name=name or "",
        anchor=row,
        place='INTO',
        make_active=False,
        source=source,
    )
    return _mark_owner(child, row)


def add_generator(row, generator='NOISE', name=None):
    """Add a procedural row of the given generator inside ``row``."""
    material = _material_of(row)
    child = material.paint_layers.new(
        name=name or "",
        anchor=row,
        place='INTO',
        make_active=False,
        source='GENERATOR',
        generator=generator,
    )
    return _mark_owner(child, row)


def add_fill(row, color=(0.5, 0.5, 0.5, 1.0), name=None):
    """Add a flat Fill row inside ``row``."""
    child = add_child(row, name=name, source='CONSTANT')
    try:
        child.fill_color = tuple(color)
    except (AttributeError, TypeError):
        pass
    return _mark_owner(child, row)


def add_filter(row, filter_type='INVERT', name=None):
    """Add a filter correction over ``row``'s own colour and return it."""
    try:
        effect = row.effect_add(name=name or "", source='FILTER', filter=filter_type)
    except TypeError as ex:
        # Say so instead of leaving a half-built correction: the older `filter_type` property is
        # read-only, so there is no way to patch the row up after a default filter was added.
        raise LayerTypeError(
            "This Blender's effect_add takes no filter qualifier; add the filter row manually"
        ) from ex
    return _mark_owner(effect, row)


def add_mask(row, value=1.0):
    """Give the stack row ``row`` a base mask of a constant value and return the mask item.

    Only a row of the stack takes a mask: a content correction has none, and the RNA reports the
    refusal.
    """
    return _mark_owner(row.mask_add(value=value), row)


def add_mask_filter(row, filter_type='INVERT', name=None):
    """Add a filter over ``row``'s mask and return it."""
    return _mark_owner(row.mask_filter_add(filter_type=filter_type), row)


# ---------------------------------------------------------------------------------------------
# Node-group and material definitions: rows that read a definition live.
#
# A node-group row points at a shader node tree (``kind_tree``) that lives in the file as its own
# data-block. Every row that reads it shares the same tree, not a copy, so editing the group once
# changes every instance; the row's own parameters are seeded from the tree's interface. A Material
# row likewise reads another layered material's stack live, so layers added there show here.


def _node_group_layers(row):
    """The stack of ``row``'s material, checked for the node-group authoring methods."""
    layers = _material_of(row).paint_layers
    if not hasattr(layers, "node_group_add"):
        raise LayerTypeError(
            "Node-group paint layers need a newer Blender build: "
            "MaterialPaintLayers.node_group_add is missing")
    return layers


def add_node_group_layer(row, tree=None, name=None):
    """Add a layer inside ``row`` whose content is ``tree``'s paint channels and return it.

    ``tree`` is shared live by every row that reads it; with none, the stack makes a template of
    the layer kind and the new row owns it. The row reads the definition on every evaluation, so
    editing the group changes this layer too.
    """
    child = _node_group_layers(row).node_group_add(
        kind='SOURCE_LAYER', name=name or "", anchor=row, place='INTO', tree=tree)
    return _mark_owner(child, row)


def add_node_group_filter(row, tree=None, name=None):
    """Add a filter over ``row`` whose kernel is ``tree`` and return it.

    ``tree`` is shared live (a Bevel, a Blur or any graph the user authors); with none, a filter
    template is made and the correction owns it. The filter corrects the row it hangs on.
    """
    child = _node_group_layers(row).node_group_add(
        kind='FILTER', name=name or "", anchor=row, tree=tree)
    return _mark_owner(child, row)


def add_node_group_correction(row, tree=None, name=None):
    """Add a correction on ``row`` that lays ``tree``'s outputs over it and return it.

    ``tree`` is shared live; with none, a source template is made and the correction owns it. A
    correction has no rows of its own: it reads the definition where it sits.
    """
    child = _node_group_layers(row).node_group_add(
        kind='SOURCE_CORRECTION', name=name or "", anchor=row, tree=tree)
    return _mark_owner(child, row)


def add_node_group_generator(row, tree=None, name=None):
    """Add a generator inside ``row`` whose ramp ``tree``'s ``Fac`` indexes and return it.

    ``tree`` is shared live; with none, a generator template is made and the row owns it. The
    generator's kind parameters are seeded from the tree's interface, so the panel lists them.
    """
    child = _node_group_layers(row).node_group_add(
        kind='GENERATOR', name=name or "", anchor=row, place='INTO', tree=tree)
    return _mark_owner(child, row)


def add_material_layer(row, material, name=None):
    """Add a layer inside ``row`` that reads another layered ``material``'s stack live.

    The row holds the material, not a copy: layers added to ``material`` show here on the next
    evaluation, and the row's own stack is empty. ``material`` must be layered and must not be
    (or read) the row's own material -- the stack reports a cycle.
    """
    if material is None:
        raise LayerTypeError("add_material_layer needs the material whose stack to read")
    layers = _material_of(row).paint_layers
    # The keyword only exists on a build with the Material-source RNA. Check the live signature so
    # a real argument `TypeError` (say, a non-Material object) is not mislabelled as an old build.
    func = layers.bl_rna.functions.get("new")
    if func is None or "material" not in func.parameters.keys():
        raise LayerTypeError(
            "Material-source layers need a newer Blender build: "
            "paint_layers.new takes no 'material' argument")
    child = layers.new(
        name=name or "",
        anchor=row,
        place='INTO',
        make_active=False,
        source='MATERIAL',
        material=material,
    )
    return _mark_owner(child, row)


def _walk_rows(rows):
    for item in rows:
        yield item
        yield from _walk_rows(item.children)
        yield from _walk_rows(item.effects)
        yield from _walk_rows(item.mask_items)


def generated_children(row):
    """Every descendant row that ``build`` created for the instance ``row``.

    Effects and mask items the type hung directly on the instance folder count too, not only the
    child rows inside it. The instance token is matched first, so a duplicate of the folder finds
    the children it was copied with; rows written before the token existed still match the
    instance marker they carry.
    """
    seed = tuple(row.children) + tuple(row.effects) + tuple(row.mask_items)
    token = _read(_group(row), TOKEN_KEY, "")
    if token:
        return tuple(item for item in _walk_rows(seed)
                     if _read(_group(item), TOKEN_KEY) == token)
    marker = str(row.marker)
    return tuple(item for item in _walk_rows(seed)
                 if _read(_group(item), OWNER_KEY) == marker)


def _unique_layer_name(material, base):
    """``base``, or the first free ``base.001``-style name in the material's stack."""
    existing = {row.name for row in _walk_rows(material.paint_layers)}
    if base not in existing:
        return base
    index = 1
    while "{}.{:03d}".format(base, index) in existing:
        index += 1
    return "{}.{:03d}".format(base, index)


def row_owner(material, row):
    """The row an effect or mask item hangs on; ``row`` itself for a stack row; None for None.

    ``paint_layers.active`` answers the owning row for a mask item and the correction itself for
    an effect, so callers that need the row an instance belongs to ask here instead.
    """
    if row is None:
        return None
    row_marker = str(row.marker)
    for candidate in _walk_rows(material.paint_layers):
        for item in candidate.effects:
            if str(item.marker) == row_marker:
                return candidate
        for item in candidate.mask_items:
            if str(item.marker) == row_marker:
                return candidate
    return row


def _owner_for(material, anchor):
    """The stack row an effect/mask instance should hang on, or None."""
    owner = anchor if anchor is not None else material.paint_layers.active
    return row_owner(material, owner)


def _remove_created(material, row):
    """Undo a half-built instance after ``build`` raised.

    ``remove_row`` is the general removal and also accepts corrections and mask items; on an
    older build without it a stack folder is removed through ``remove``, while a correction has
    no removal path there, so its type mark is cleared instead of leaving it claiming the type.
    """
    layers = material.paint_layers
    if hasattr(layers, "remove_row"):
        layers.remove_row(row=row)
        return
    if getattr(row, "source", "") == 'STACK':
        layers.remove(layer=row)
        return
    clear_type(row)


def create_layer(material, layer_type, context=None, anchor=None, place='ABOVE', name=None, role=None):
    """Add ``layer_type`` to ``material``'s stack and build it.

    ``role`` picks the instance kind and defaults to the first of ``LAYER``, ``EFFECT`` and
    ``MASK_ITEM`` the type declares. A ``LAYER`` instance is a ``STACK`` (folder) row placed
    relative to ``anchor`` with ``place``; ``anchor`` None means the top of the stack. An
    ``EFFECT`` or ``MASK_ITEM`` instance is a correction/mask item hung on the row ``anchor``
    resolves to (itself or, when ``anchor``/the active row is a correction, the row that owns it).
    If ``build`` raises, the new row is removed (or, on a build without ``remove_row``, unmarked)
    and the exception is re-raised.
    """
    if isinstance(layer_type, str):
        registered = _TYPES.get(layer_type)
        if registered is None:
            raise LayerTypeError("No layer type is registered as {!r}".format(layer_type))
        layer_type = registered
    if role is None:
        role = next((item for item in ('LAYER', 'EFFECT', 'MASK_ITEM') if item in layer_type.roles), None)
    if role is None:
        raise LayerTypeError(
            "Layer type {!r} builds no LAYER, EFFECT or MASK_ITEM instance".format(layer_type.idname))
    if role not in layer_type.roles:
        raise LayerTypeError(
            "Layer type {!r} does not build a {} instance".format(layer_type.idname, role))

    owner = None
    if role == 'LAYER':
        # `paint_layers.active` answers a content correction as itself, but a stack row may only
        # be anchored to another stack row; resolve the correction to the row that owns it.
        if anchor is not None:
            anchor = row_owner(material, anchor)
        row = material.paint_layers.new(
            name=name if name is not None else _unique_layer_name(material, layer_type.label),
            anchor=anchor,
            place=place,
            make_active=True,
            source='STACK',
        )
    else:
        owner = _owner_for(material, anchor)
        if owner is None:
            raise LayerTypeError(
                "Layer type {!r} needs a row to hang its {} on, and there is no active row".format(
                    layer_type.idname, role))
        if role == 'EFFECT':
            kwargs = {"name": name or "", "source": layer_type.source}
            if layer_type.source == 'FILTER':
                kwargs["filter"] = layer_type.filter
            elif layer_type.source == 'GENERATOR':
                kwargs["generator"] = layer_type.generator
            row = owner.effect_add(**kwargs)
        elif layer_type.source == 'FILTER':
            # A mask filter layers over a mask, and the mask is the row's rect: adding a typed mask
            # filter to a row with none gives it the white base mask the Add Mask menu gives too.
            if not len(owner.mask_items):
                owner.mask_add(value=1.0)
            row = owner.mask_filter_add(filter_type=layer_type.filter)
        else:
            row = owner.mask_item_add(name=name or "", source=layer_type.source)
    set_type(row, layer_type)
    if layer_type.build is not None:
        try:
            layer_type.build(context, row, LayerParams(row))
        except Exception:
            _remove_created(material, row)
            _tag_update(material)
            raise
    if layer_type.script:
        set_script(row, layer_type.script)
    _tag_update(material)
    return row


def rebuild_layer(row, context=None):
    """Run the type's ``update`` for ``row``; returns False when the type has none.

    Missing parameter values are backfilled from the type's schema first, so parameters a newer
    type version declares reach ``update`` with their defaults. A row written by an older type
    version is migrated first. A successful update records the type's version on the row.
    """
    layer_type = type_of(row)
    if layer_type is None:
        return False
    # Backfill even when the stored version is current: a type may add a parameter without bumping
    # its version, and the Update button still has to create it.
    ensure_parameters(row, layer_type)
    _migrate_row(row, layer_type, context)
    if layer_type.update is None:
        return False
    layer_type.update(context, row, LayerParams(row))
    group = _group(row, create=True)
    group[VERSION_KEY] = int(layer_type.version)
    _tag_update(row)
    return True


def _migrate_row(row, layer_type, context=None):
    """Bring one instance from its stored schema version up to the type's current one.

    Returns True when the row was migrated or given a display hint it lacked. A row already at the
    type's version, or written by a newer one (a downgraded add-on), is left alone; a row written
    before the icon key existed gets the type's icon once, without re-touching the file later.
    """
    group = _group(row, create=True)
    if group is None:
        return False
    try:
        stored = int(_read(group, VERSION_KEY, 0))
    except (TypeError, ValueError):
        stored = 0
    stale = stored < layer_type.version
    icon = getattr(layer_type, "icon", "") or ""
    missing_icon = bool(icon and icon != 'NONE' and not _has(group, ICON_KEY))
    if not stale and not missing_icon:
        return False
    ensure_parameters(row, layer_type)
    _apply_display(row, layer_type)
    if stale:
        if layer_type.migrate is not None:
            layer_type.migrate(context, row, LayerParams(row), stored)
        group[VERSION_KEY] = int(layer_type.version)
    _tag_update(row)
    return True


def _migrate_storage(row):
    """Move a row's flat type keys into the nested container; returns True when any moved.

    A file written before the container existed keeps the keys flat in the system properties. A row
    whose type is still unknown is left alone: without the type's schema its parameter UI data could
    not be restored, so moving it would only lose the ranges and labels the file holds.
    """
    if not hasattr(row, "custom_properties"):
        return False
    try:
        root = row.bl_system_properties_get(do_create=False)
    except (AttributeError, TypeError):
        return False
    if root is None:
        return False
    flat_keys = [key for key in root.keys()
                 if key.startswith(RESERVED_PREFIX) and key != GROUP_KEY]
    if not flat_keys:
        return False
    flat_type = _read(root, TYPE_KEY, "")
    if flat_type and _TYPES.get(flat_type) is None:
        return False
    container = _group(row, create=True)
    if container is None:
        return False
    moved = False
    for key in flat_keys:
        try:
            # A value already in the container wins: a partial earlier pass may have moved it.
            if key not in list(container.keys()):
                value = _read(root, key)
                # Arrays arrive as tuples; the writer takes the list `_coerce_for` also writes.
                if isinstance(value, tuple):
                    value = list(value)
                container[key] = value
            del root[key]
            moved = True
        except (KeyError, TypeError, RuntimeError) as ex:
            # A key that will not move stays flat forever; at least name the row and the key so the
            # silent half-migration can be diagnosed.
            print("Paint layer type: could not move {!r} on {!r}: {}".format(
                key, getattr(row, "name", ""), ex))
    if not moved:
        return False
    layer_type = type_of(row)
    if layer_type is not None:
        ensure_parameters(row, layer_type)
    _tag_update(row)
    return True


def migrate_materials(context=None):
    """Migrate every instance of a registered type whose stored schema is older.

    Returns the number of migrated rows. The place to call this is a ``load_post`` handler: a
    file written by an older add-on version reaches its ``update`` callbacks with parameters
    already brought up to date. A row that is not typed costs one key check and is skipped, so a
    big stack of ordinary rows stays cheap.

    Every row is first offered the storage migration, typed or not: the children a type built carry
    its owner marker and token without a type of their own, and they must move too.
    """
    migrated = 0
    for material in bpy.data.materials:
        if not getattr(material, "is_layered", False):
            continue
        claimed = False
        for row in _walk_rows(material.paint_layers):
            try:
                if _migrate_storage(row):
                    claimed = True
                    migrated += 1
            except Exception as ex:
                # A format migration must not stop the file opening or the other rows.
                print("Paint layer type storage migration failed on {!r}: {}".format(row.name, ex))
            if not _has(_group(row), TYPE_KEY):
                continue
            layer_type = type_of(row)
            if layer_type is None:
                continue
            try:
                if _migrate_row(row, layer_type, context):
                    claimed = True
                    migrated += 1
            except Exception as ex:
                # One add-on's migrate callback must not stop the file opening or the rest of the
                # pass over the other rows.
                print("Paint layer type migration failed on {!r}: {}".format(row.name, ex))
        if claimed:
            try:
                material.update_tag()
            except (AttributeError, RuntimeError):
                pass
    return migrated


# ---------------------------------------------------------------------------------------------
# Bound scripts.


def script_name(row):
    return _read(_group(row), SCRIPT_KEY, "")


def set_script(row, name):
    """Bind the Text datablock ``name`` (an empty name unbinds) to the row."""
    group = _group(row, create=True)
    if name:
        group[SCRIPT_KEY] = str(name)
    elif _has(group, SCRIPT_KEY):
        try:
            del group[SCRIPT_KEY]
        except (KeyError, TypeError):
            pass
    _tag_update(row)


# The executed namespace of each bound script, keyed by the row marker. Scripts never load on
# their own: only the Run operator fills this, so opening a .blend executes nothing.
_SCRIPT_CACHE: dict[str, dict] = {}


def script_namespace(row):
    if row is None:
        return None
    namespace = _SCRIPT_CACHE.get(str(row.marker))
    if namespace is None:
        return None
    # The cached namespace outlives an undo or a duplicate, and the row it captured may have been
    # freed with them; hand the script the live wrappers so a read of its globals cannot dangle.
    namespace["layer"] = row
    namespace["material"] = row.id_data
    namespace["params"] = LayerParams(row)
    return namespace


def _script_source(row):
    name = script_name(row)
    if not name:
        raise LayerTypeError("The row has no bound script")
    text = bpy.data.texts.get(name)
    if text is None:
        raise LayerTypeError("The Text datablock {!r} is missing".format(name))
    return name, text.as_string()


def run_script(row, context):
    """Execute the row's bound script and cache its namespace for drawing."""
    name, source = _script_source(row)
    module = sys.modules.get(__name__)
    if module is None:
        module = __import__(__name__, fromlist=["_"])
    namespace = {
        "bpy": bpy,
        "context": context,
        "layer": row,
        "material": row.id_data,
        "params": LayerParams(row),
        "plt": module,
        "__name__": "paint_layer_script_{}".format(name),
    }
    exec(compile(source, "<{}>".format(name), "exec"), namespace)
    _SCRIPT_CACHE[str(row.marker)] = namespace
    on_update = namespace.get("on_update")
    if callable(on_update):
        on_update(context, row)
    return namespace


# ---------------------------------------------------------------------------------------------
# UI helpers (classes are registered in scripts/startup).


def _context_material(context):
    """The layered material the context's panels edit, or None."""
    material = getattr(context, "material", None)
    if material is None:
        obj = getattr(context, "object", None)
        material = obj.active_material if obj is not None else None
    if material is None or not getattr(material, "is_layered", False):
        return None
    return material


def _active_row(context):
    material = _context_material(context)
    if material is None:
        return None
    return material.paint_layers.active


def active_layer(context):
    """The active stack row of the context's layered material, or None."""
    return _active_row(context)


def active_row(context):
    """The row the Layer Material tab edits, or None.

    ``paint_layers.active`` answers the owning row for a mask item and, on builds with the
    accessor, a content correction is returned as itself by ``active_effect``. Mask items are
    found through ``active_mask_item``. Falling back to ``active`` keeps an older build working.
    """
    material = _context_material(context)
    if material is None:
        return None
    layers = material.paint_layers
    effect = getattr(layers, "active_effect", None)
    if effect is not None:
        return effect
    item = getattr(layers, "active_mask_item", None)
    if item is not None:
        return item
    return layers.active


def draw_parameter(layout, row, param):
    """Draw one parameter of ``row`` with the value's own UI data."""
    group = _group(row)
    if group is None:
        layout.label(text=param.label + ": unavailable", icon='ERROR')
        return
    key = PARAM_PREFIX + param.name
    if param.type == 'ENUM':
        draw_enum_parameter(layout, row, param)
        return
    try:
        layout.prop(group, '["{}"]'.format(key), text=param.label)
    except (TypeError, RuntimeError):
        layout.label(text="{}: missing".format(param.label), icon='ERROR')


def draw_enum_parameter(layout, row, param):
    """Draw an enum parameter as a button that opens a popup over its items."""
    layer_type = type_of(row)
    if layer_type is None:
        return
    current = get_param(row, param.name)
    label = next((item[1] for item in param.items if item[0] == current), current)
    line = layout.row(align=True)
    line.label(text=param.label)
    op = line.operator("material.paint_layer_type_param_enum_menu", text=str(label), icon='DOWNARROW_HLT')
    op.type_id = layer_type.idname
    op.param = param.name
    op.marker = str(row.marker)


# The parameter values each row had when its panel was last drawn, and the rows whose rebuild is
# already queued. An IDProperty carries no RNA update callback, so a change is noticed by comparing
# the signature on the next draw instead of by the write itself. Keyed by material name and marker:
# a copied material keeps its rows' markers, so the marker alone would put two rows on one entry.
_AUTO_SEEN: dict[tuple, tuple] = {}
_AUTO_PENDING: set[tuple] = set()


def reset_runtime_caches():
    """Drop the per-session script namespaces and auto-update bookkeeping.

    A file boundary frees every row these caches name, so the ``load_post`` handler calls this: a
    stale namespace would hold wrappers of the previous file, and a timer queued before the load
    must not fire into the newly opened one.
    """
    _SCRIPT_CACHE.clear()
    _AUTO_SEEN.clear()
    _AUTO_PENDING.clear()


def _params_signature(row, layer_type):
    """The current parameter values of the row, as a hashable tuple."""
    group = _group(row)
    return tuple(_read(group, PARAM_PREFIX + param.name, None)
                 for param in layer_type.parameters)


def _auto_update_run(material_name, marker):
    """Apply the change a draw noticed, from a one-shot timer.

    A panel draw may not edit the data it shows, so it only schedules this. The timer also folds a
    burst of changes into one rebuild: a pending marker is queued once. The rebuild runs outside
    undo: a parameter undo is re-applied on the next draw for an ``auto_update`` type, so the state
    self-heals but is not a separate undo step.
    """
    key = (material_name, marker)
    # A timer queued before a file change is stale: `reset_runtime_caches` emptied the pending set,
    # so this run must not touch the newly opened file's rows.
    if key not in _AUTO_PENDING:
        return None
    _AUTO_PENDING.discard(key)
    material = bpy.data.materials.get(material_name)
    if material is None:
        _AUTO_SEEN.pop(key, None)
        return None
    try:
        row = material.paint_layers.find(marker)
    except (AttributeError, TypeError, RuntimeError):
        _AUTO_SEEN.pop(key, None)
        return None
    if row is None:
        _AUTO_SEEN.pop(key, None)
        return None
    layer_type = type_of(row)
    if layer_type is None or layer_type.update is None:
        return None
    try:
        rebuild_layer(row)
    except Exception:
        # A type's update is add-on code; a raise here must not take down the timer loop.
        traceback.print_exc()
        return None
    # An update that normalises or rewrites its parameters changes the signature; recording the
    # post-update state stops the next draw from queueing a rebuild of its own, which would loop.
    _AUTO_SEEN[key] = _params_signature(row, layer_type)
    return None


def draw_layer_type_ui(layout, context, row):
    """The Layer Material Properties section of a typed row.

    The panel calls this; it draws the type header, its parameters, the bound-script slot and
    finally the type's own ``draw`` callback. A missing type draws a warning and a way to remove
    the mark without touching the rows the type built.
    """
    layer_type = type_of(row)
    if layer_type is None:
        idname = type_id(row)
        box = layout.box()
        box.label(text="Missing layer type", icon='ERROR')
        box.label(text=idname or "The row carries no type")
        box.label(text="The built rows keep working; enable the add-on to edit the type.")
        op = box.operator("material.paint_layer_type_clear", text="Remove Type Mark", icon='X')
        op.marker = str(row.marker)
        return

    header = layout.row(align=True)
    if layer_type.draw_header is not None:
        try:
            layer_type.draw_header(context, header, row, LayerParams(row))
        except Exception as ex:
            header.label(text="Type header failed: {}".format(ex), icon='ERROR')
    else:
        header.label(text=layer_type.label, icon=layer_type.icon)
    if layer_type.update is not None:
        op = header.operator("material.paint_layer_type_update", text="Update", icon='FILE_REFRESH')
        op.marker = str(row.marker)

    if layer_type.description:
        layout.label(text=layer_type.description)

    if layer_type.update is not None and layer_type.auto_update:
        # A changed parameter shows up as a new signature on the next draw; the rebuild itself
        # runs later from a timer, because a draw may not edit the data it shows.
        material = getattr(row, "id_data", None)
        material_name = material.name if material is not None else ""
        marker = str(row.marker)
        key = (material_name, marker)
        signature = _params_signature(row, layer_type)
        seen = _AUTO_SEEN.get(key)
        if seen is None:
            # The first draw only records the state; it must not rebuild an untouched instance.
            _AUTO_SEEN[key] = signature
        elif seen != signature and key not in _AUTO_PENDING:
            _AUTO_SEEN[key] = signature
            _AUTO_PENDING.add(key)
            try:
                bpy.app.timers.register(
                    lambda: _auto_update_run(material_name, marker), first_interval=0.0)
            except (RuntimeError, ValueError):
                # Timers are unavailable in some states (a file load with the panel open); a failed
                # registration must not take down the draw. Drop the marker so a later change can
                # queue it again.
                _AUTO_PENDING.discard(key)

    if layer_type.parameters:
        column = layout.column(align=True)
        for param in layer_type.parameters:
            draw_parameter(column, row, param)

    if layer_type.draw is not None:
        try:
            layer_type.draw(context, layout, row, LayerParams(row))
        except Exception as ex:
            layout.label(text="Type draw failed: {}".format(ex), icon='ERROR')

    _draw_script_ui(layout, context, row)


def _draw_script_ui(layout, context, row):
    box = layout.box()
    line = box.row(align=True)
    name = script_name(row)
    line.label(text="Script", icon='TEXT')
    line.menu("LAYER_MT_custom_type_script", text=name or "Bind Script")
    if not name:
        return
    namespace = script_namespace(row)
    if namespace is None:
        op = box.operator("material.paint_layer_type_script_run", text="Run Script", icon='PLAY')
        op.marker = str(row.marker)
        box.label(text="Scripts never run when the file opens; run it here.", icon='INFO')
        return
    op = box.operator("material.paint_layer_type_script_run", text="Reload Script", icon='FILE_REFRESH')
    op.marker = str(row.marker)
    draw = namespace.get("draw")
    if callable(draw):
        try:
            draw(context, box, row)
        except Exception as ex:
            box.label(text="Script draw failed: {}".format(ex), icon='ERROR')
