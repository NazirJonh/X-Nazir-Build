# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Frozen mode of a layered material: the read-only RNA the Layer Material tab draws and the
Freeze / Unfreeze toggle operator. These drive the real RNA and operators, not the DNA or the BKE
pipeline directly (the pipeline itself is covered by the C++ paint-layer tests).

The save/load regression here uses the window-less operator path, which is the CPU composite
backend. Shader-freeze persistence (a snapshot committed by a real bake and then written to a
.blend) is not exercised by this file: it needs a UI window and a GPU, so this module only shows
that the committed snapshot's DNA survives a file round trip. The shader freeze itself is covered
by ``bl_paint_layers_frozen_shader.py`` (UI/GPU-gated) and the C++ snapshot tests; neither writes a
file with a shader-produced snapshot, and this test does not claim to."""

import os
import sys
import tempfile
import unittest

import bpy


class PaintLayersFrozenRnaTest(unittest.TestCase):
    def setUp(self):
        bpy.ops.wm.read_factory_settings(use_empty=True)

    @staticmethod
    def make_layered(name, size='SIZE_256'):
        ma = bpy.data.materials.new(name)
        ma.use_nodes = True
        # Small maps keep the integration toggle below cheap; the snapshot follows the stack size.
        ma.paint_layers_image_size = size
        # A row without maps takes part in no channel, so freeze would correctly refuse it: a
        # paintable stack owns at least one map.
        ma.paint_layers.new(source='IMAGE', name="Layer", create_maps=True)
        return ma

    def test_properties_exist_and_are_read_only(self):
        expected = {
            "paint_layers_frozen": 'BOOLEAN',
            "paint_layers_frozen_scope": 'ENUM',
            "paint_layers_frozen_size": 'INT',
            "paint_layers_frozen_pending_objects": 'INT',
            "paint_layers_frozen_blocked_objects": 'INT',
        }
        for name, prop_type in expected.items():
            prop = bpy.types.Material.bl_rna.properties[name]
            self.assertEqual(prop.type, prop_type, name)
            self.assertTrue(prop.is_readonly, name)
        size_prop = bpy.types.Material.bl_rna.properties["paint_layers_frozen_size"]
        self.assertEqual(size_prop.hard_min, 0)
        pending_prop = bpy.types.Material.bl_rna.properties[
            "paint_layers_frozen_pending_objects"]
        self.assertEqual(pending_prop.hard_min, 0)
        blocked_prop = bpy.types.Material.bl_rna.properties[
            "paint_layers_frozen_blocked_objects"]
        self.assertEqual(blocked_prop.hard_min, 0)

    def test_object_pending_property_is_read_only(self):
        prop = bpy.types.Object.bl_rna.properties["paint_layers_frozen_pending"]
        self.assertEqual(prop.type, 'BOOLEAN')
        self.assertTrue(prop.is_readonly)
        ob = bpy.data.objects.new("PendingObject", None)
        self.assertFalse(ob.paint_layers_frozen_pending)
        with self.assertRaises(AttributeError):
            ob.paint_layers_frozen_pending = True

    def test_default_values_while_live(self):
        ma = self.make_layered("LiveDefaults")
        self.assertFalse(ma.paint_layers_frozen)
        self.assertEqual(ma.paint_layers_frozen_scope, 'SHARED')
        # The size is zero, not stale or unset, while the material is live.
        self.assertEqual(ma.paint_layers_frozen_size, 0)
        self.assertEqual(ma.paint_layers_frozen_pending_objects, 0)
        self.assertEqual(ma.paint_layers_frozen_blocked_objects, 0)

    def test_scope_enum_items(self):
        prop = bpy.types.Material.bl_rna.properties["paint_layers_frozen_scope"]
        self.assertEqual([item.identifier for item in prop.enum_items],
                         ['SHARED', 'OBJECTS'])
        self.assertEqual([item.name for item in prop.enum_items],
                         ['Shared', 'Per Object'])

    def test_operator_is_registered(self):
        self.assertEqual(bpy.ops.paint.paint_layers_freeze_toggle.idname(),
                         "PAINT_OT_paint_layers_freeze_toggle")

    def test_poll_refuses_a_non_layered_material(self):
        plain = bpy.data.materials.new("Plain")
        plain.use_nodes = True
        with bpy.context.temp_override(material=plain):
            self.assertFalse(bpy.ops.paint.paint_layers_freeze_toggle.poll())

    def test_poll_refuses_a_layered_material_without_principled(self):
        ma = self.make_layered("NoPrincipled")
        principled = next(node for node in ma.node_tree.nodes
                          if node.type == 'BSDF_PRINCIPLED')
        ma.node_tree.nodes.remove(principled)
        with bpy.context.temp_override(material=ma):
            self.assertFalse(bpy.ops.paint.paint_layers_freeze_toggle.poll())

    def test_poll_accepts_a_layered_material(self):
        ma = self.make_layered("PollAccept")
        with bpy.context.temp_override(material=ma):
            self.assertTrue(bpy.ops.paint.paint_layers_freeze_toggle.poll())

    def test_toggle_freezes_and_unfreezes(self):
        ma = self.make_layered("Toggle")
        # A freeze snapshots the generated stack; the depsgraph update is the scheduling point
        # that rebuilds a stack edited through RNA (the same one a background script gets).
        bpy.context.view_layer.update()

        # The window-less override forces the synchronous pipeline: with a window the operator
        # starts a background job and returns before the snapshot exists.
        with bpy.context.temp_override(material=ma, window=None):
            self.assertEqual(bpy.ops.paint.paint_layers_freeze_toggle(), {'FINISHED'})
        self.assertTrue(ma.paint_layers_frozen)
        self.assertIn(ma.paint_layers_frozen_scope, {'SHARED', 'OBJECTS'})
        self.assertGreater(ma.paint_layers_frozen_size, 0)

        # The snapshot is read-only RNA: Python cannot pretend the material is frozen.
        with self.assertRaises(AttributeError):
            ma.paint_layers_frozen = False

        with bpy.context.temp_override(material=ma, window=None):
            self.assertEqual(bpy.ops.paint.paint_layers_freeze_toggle(), {'FINISHED'})
        self.assertFalse(ma.paint_layers_frozen)
        self.assertEqual(ma.paint_layers_frozen_size, 0)

    def test_toggle_freezes_a_fill_only_stack(self):
        # A Fill row has no map, so its channel describes no dimensions of its own. The snapshot
        # still has to freeze it, at the material's channel image size.
        ma = bpy.data.materials.new("FillOnly")
        ma.use_nodes = True
        ma.paint_layers_image_size = 'SIZE_256'
        ma.paint_layers.new(source='CONSTANT', name="Fill", create_maps=False)
        bpy.context.view_layer.update()

        with bpy.context.temp_override(material=ma, window=None):
            self.assertEqual(bpy.ops.paint.paint_layers_freeze_toggle(), {'FINISHED'})
        self.assertTrue(ma.paint_layers_frozen)
        self.assertGreater(ma.paint_layers_frozen_size, 0)

    def test_freeze_survives_save_and_reload(self):
        # The snapshot is pure DNA plus image IDs, so a round trip through a .blend must keep the
        # material Frozen and leave every channel image packed and readable. This is the headless
        # (CPU) regression for the load path: a missing image or tree would make Frozen clear
        # itself at load and the test would see a live material instead. It does not exercise a
        # shader-produced snapshot; see the module docstring for that coverage boundary.
        ma = self.make_layered("SaveLoad")
        # A material with no user is not written to the file at all, so the load would raise
        # instead of testing the snapshot repair. Put it on a real object, like any painted
        # material in a scene, so the save records it.
        mesh = bpy.data.meshes.new("SaveLoadMesh")
        mesh.materials.append(ma)
        ob = bpy.data.objects.new("SaveLoadObject", mesh)
        bpy.context.scene.collection.objects.link(ob)
        self.assertGreater(ma.users, 0, "the save must record the material")
        bpy.context.view_layer.update()
        with bpy.context.temp_override(material=ma, window=None):
            self.assertEqual(bpy.ops.paint.paint_layers_freeze_toggle(), {'FINISHED'})
        self.assertTrue(ma.paint_layers_frozen)
        frozen_size = ma.paint_layers_frozen_size
        self.assertGreater(frozen_size, 0)

        frozen_image_names = {
            image.name for image in bpy.data.images if image.name.startswith("Frozen ")
        }
        self.assertTrue(frozen_image_names, "the freeze created channel images")

        # The directory owns every file the save creates, including the `.blend1` backup that
        # `save_as_mainfile` writes over an existing path.
        with tempfile.TemporaryDirectory(prefix="paint_layers_frozen_") as tmpdir:
            path = os.path.join(tmpdir, "frozen_save_load.blend")
            self.assertEqual(bpy.ops.wm.save_as_mainfile(filepath=path), {'FINISHED'})
            self.assertEqual(bpy.ops.wm.open_mainfile(filepath=path), {'FINISHED'})

            ma = bpy.data.materials["SaveLoad"]
            self.assertTrue(ma.paint_layers_frozen)
            self.assertEqual(ma.paint_layers_frozen_size, frozen_size)

            # The save embeds the stack's internal maps, so the reloaded snapshot samples packed
            # data rather than regenerated blank canvases.
            reloaded = {image.name: image for image in bpy.data.images
                        if image.name in frozen_image_names}
            self.assertEqual(set(reloaded), frozen_image_names)
            for image in reloaded.values():
                self.assertIsNotNone(image.packed_file, image.name)
                self.assertGreater(image.size[0], 0, image.name)

            # Belt and braces, not the primary check: the assertions above prove the snapshot and
            # its maps survived. The load-time repair clears a damaged snapshot silently, so a
            # "corrupt" report would name a second failure mode this scan can still catch.
            try:
                reports = bpy.context.window_manager.reports
            except AttributeError:
                reports = ()
            for report in reports:
                self.assertNotIn("corrupt", report.message.lower(), report.message)

    def test_freeze_survives_undo_and_redo(self):
        # The operator pushes its own memfile step on both paths, including the window-less one;
        # the baseline below additionally makes the pre-freeze state an explicit step. Freeze, then
        # undo/redo and check the flag and size come back with the memfile state rather than being
        # dropped as a damaged snapshot.
        ma = self.make_layered("UndoFreeze")
        bpy.context.view_layer.update()
        try:
            if not bpy.ops.ed.undo_push.poll():
                self.skipTest("this background session has no undo stack")
            bpy.ops.ed.undo_push(message="Live stack before freeze")
        except RuntimeError:
            self.skipTest("undo is not available in this background session")

        with bpy.context.temp_override(material=ma, window=None):
            self.assertEqual(bpy.ops.paint.paint_layers_freeze_toggle(), {'FINISHED'})
        self.assertTrue(ma.paint_layers_frozen)
        frozen_size = ma.paint_layers_frozen_size
        self.assertGreater(frozen_size, 0)

        self.assertEqual(bpy.ops.ed.undo(), {'FINISHED'})
        ma = bpy.data.materials["UndoFreeze"]
        self.assertFalse(ma.paint_layers_frozen)
        self.assertEqual(ma.paint_layers_frozen_size, 0)

        self.assertEqual(bpy.ops.ed.redo(), {'FINISHED'})
        ma = bpy.data.materials["UndoFreeze"]
        self.assertTrue(ma.paint_layers_frozen)
        self.assertEqual(ma.paint_layers_frozen_size, frozen_size)


class PaintLayersFrozenUiTest(unittest.TestCase):
    """The Material tab's Frozen panel and the widget lock the Layer Material tab is built from."""

    def setUp(self):
        bpy.ops.wm.read_factory_settings(use_empty=True)

    def test_frozen_panel_is_registered(self):
        # The class alone is not enough: a class missing from `classes` is never drawn. The Freeze
        # action lives in the headerless `MATERIAL_PT_frozen`, in the Material tab above its panels;
        # the size and snapshot details fold behind its chevron.
        self.assertIn('MATERIAL_PT_frozen', dir(bpy.types))

    def test_frozen_panel_only_polls_for_a_layered_material(self):
        from bl_ui.properties_material import MATERIAL_PT_frozen

        plain = bpy.data.materials.new("PlainPanel")
        with bpy.context.temp_override(material=plain):
            self.assertFalse(MATERIAL_PT_frozen.poll(bpy.context))
        layered = PaintLayersFrozenRnaTest.make_layered("LayeredPanel")
        with bpy.context.temp_override(material=layered):
            self.assertTrue(MATERIAL_PT_frozen.poll(bpy.context))

    def test_size_text_switches_units(self):
        from bl_ui.properties_material import MATERIAL_PT_frozen

        text = MATERIAL_PT_frozen._frozen_size_text
        self.assertEqual(text(0), "0 B")
        self.assertEqual(text(512), "512 B")
        self.assertEqual(text(1536), "1.5 KiB")
        self.assertEqual(text(3 * 1024 * 1024), "3.0 MiB")

    def test_frozen_owner_disables_the_editing_widgets(self):
        from types import SimpleNamespace
        from bl_ui.properties_material_paint_layers import LayerMaterialButtonsPanel

        class _Layout:
            enabled = True

        live = SimpleNamespace(paint_layers_frozen=False)
        frozen = SimpleNamespace(paint_layers_frozen=True)
        layout = _Layout()
        LayerMaterialButtonsPanel._disable_editing_if_frozen(layout, live)
        self.assertTrue(layout.enabled)
        LayerMaterialButtonsPanel._disable_editing_if_frozen(layout, frozen)
        self.assertFalse(layout.enabled)
        # A panel with no owner keeps its widgets: there is nothing frozen to guard.
        layout = _Layout()
        LayerMaterialButtonsPanel._disable_editing_if_frozen(layout, None)
        self.assertTrue(layout.enabled)


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]] + (sys.argv[sys.argv.index("--") + 1:] if "--" in sys.argv else []))
