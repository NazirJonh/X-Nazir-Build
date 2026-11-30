# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""Freeze / bake harness for a layered material.

This is a smoke test, not the full feature matrix.  It keeps two representative stacks
(a painted/Fill/masked-Gradient/CPU-effect stack, and a Material row read in Live UV mode)
and checks them through the public API only:

1. **Freeze parity.** Each stack is rendered to a Combined image, frozen with
   ``PAINT_OT_paint_layers_freeze_toggle``, rendered again, and the two images are compared
   with the spec's freeze-vs-Combined tolerance (byte +1).  The freeze test needs a window:
   the window-less operator path is the legacy CPU composite, not the shader freeze this
   test is about.  It therefore skips under ``--background``, which is where CI runs it.

2. **Shader-bake smoke test.** ``IMAGE_OT_bake_from_material(blocking=True)`` bakes Base
   Color, Roughness, Normal and Height of a layered stack.  This is the cheaper check of
   the bake path and is runnable headless wherever the process has a GPU.

The out-of-scope matrix (node-group effect, Canvas, narrowed rows, UDIM, per-object
freezing) belongs to the Task 11 manual checklist.  The maps are the smallest size the
material offers (``SIZE_256``); renders and bakes are smaller still.  No fixture files are
written outside ``bpy.app.tempdir``.
"""

import os
import sys
import time
import unittest
import uuid

import bpy


# The paint layer image-size enum starts at 256; 64/128 are not offered.  Renders and the
# standalone bake use smaller sides, so only the fixture's maps are at the enum minimum.
MAP_SIZE = 256
RENDER_SIZE = 128
BAKE_SIZE = 64
BAKE_CHANNELS = ("BASE_COLOR", "ROUGHNESS", "NORMAL", "HEIGHT")
STACK_CHANNELS = {"BASE_COLOR", "ROUGHNESS", "NORMAL", "HEIGHT"}

# One 8-bit file step; the rendered live image and the frozen image are both PNG bytes, so a
# value may round to an adjacent byte ("byte +1" in the spec's freeze-vs-Combined tolerance).
BYTE_TOLERANCE = 1

# How long to let a started freeze job land before failing.  The UI-only job normally has
# landed long before this; the cap only keeps a broken job from hanging a manual run.
FREEZE_TIMEOUT = 15.0


def _gpu_backend_available():
    """Whether this process can create a GPU context, without rendering anything.

    In ``--background`` startup the GPU module has not been initialized (``WM_init_gpu`` is
    skipped), so ``gpu.platform.renderer_get()`` raises ``SystemError`` until ``gpu.init()``
    asks the backend to come up.  Probe first, initialize once if needed, then re-probe.
    """
    try:
        import gpu
    except Exception:
        return False

    for attempt in range(2):
        try:
            renderer = gpu.platform.renderer_get()
        except Exception:
            renderer = None
        if renderer:
            return True
        if attempt == 0:
            try:
                gpu.init()
            except Exception:
                return False
    return False


def gpu_render_available():
    """Whether EEVEE can be used here *and* the freeze operator gets its window path.

    The shader freeze runs as a window job.  Without a window the operator deliberately
    falls back to the CPU composite, which would make a "freeze equals the shader render"
    comparison pass for the wrong reason, so this helper requires both conditions.
    """
    return _gpu_backend_available() and getattr(bpy.context, "window", None) is not None


def _channel_record(layer, channel):
    for record in layer.channels:
        if record.channel == channel:
            return record
    return None


def _fill_image(image, color_at):
    """Fill *image* from ``color_at(x, y) -> (r, g, b, a)`` in linear floats."""
    width, height = image.size
    pixels = [0.0] * (width * height * 4)
    index = 0
    for y in range(height):
        for x in range(width):
            r, g, b, a = color_at(x, y)
            pixels[index] = r
            pixels[index + 1] = g
            pixels[index + 2] = b
            pixels[index + 3] = a
            index += 4
    image.pixels[:] = pixels


def _checker(x, y, size):
    return 0.82 if ((x // size) + (y // size)) % 2 else 0.10


class PaintLayersFrozenShaderTest(unittest.TestCase):
    """Render parity of a frozen stack and the shader bake on the same kind of stack."""

    def setUp(self):
        bpy.ops.wm.read_factory_settings(use_empty=True)
        self._materials = []
        self._setup_render_scene()

    def tearDown(self):
        # Leave no material frozen for the next test / factory reset, even when an assertion
        # failed halfway through.  Unfreeze is synchronous, so the window-less override is safe.
        for ma in self._materials:
            if ma.paint_layers_frozen:
                try:
                    with bpy.context.temp_override(material=ma, window=None):
                        bpy.ops.paint.paint_layers_freeze_toggle()
                except (AttributeError, RuntimeError):
                    pass
        bpy.ops.wm.read_factory_settings(use_empty=True)

    # ------------------------------------------------------------------
    # Fixture

    def _setup_render_scene(self):
        scene = bpy.context.scene
        scene.render.engine = 'BLENDER_EEVEE'
        scene.render.resolution_x = RENDER_SIZE
        scene.render.resolution_y = RENDER_SIZE
        scene.render.resolution_percentage = 100
        scene.render.image_settings.file_format = 'PNG'
        scene.render.image_settings.color_mode = 'RGBA'
        scene.render.image_settings.color_depth = '8'
        scene.render.film_transparent = False
        scene.render.use_file_extension = True
        scene.view_settings.view_transform = 'Standard'
        try:
            scene.view_settings.look = 'NONE'
        except TypeError:
            pass
        # One sample is enough for a flat lit plane and keeps the resolve deterministic.
        scene.eevee.taa_render_samples = 1

        world = bpy.data.worlds.new("ParityWorld")
        world.use_nodes = True
        background = next(node for node in world.node_tree.nodes if node.type == 'BACKGROUND')
        background.inputs["Color"].default_value = (0.04, 0.04, 0.04, 1.0)
        background.inputs["Strength"].default_value = 1.0
        scene.world = world

        bpy.ops.mesh.primitive_plane_add(size=2.0, location=(0.0, 0.0, 0.0))
        plane = bpy.context.active_object
        plane.name = "ParityPlane"
        plane.data.materials.append(None)

        camera_data = bpy.data.cameras.new("ParityCamera")
        camera_data.type = 'ORTHO'
        camera_data.ortho_scale = 2.0
        camera = bpy.data.objects.new("ParityCamera", camera_data)
        camera.location = (0.0, 0.0, 2.0)
        scene.collection.objects.link(camera)
        scene.camera = camera

        sun_data = bpy.data.lights.new("ParitySun", 'SUN')
        sun_data.energy = 4.0
        sun_data.angle = 0.0
        sun = bpy.data.objects.new("ParitySun", sun_data)
        sun.rotation_euler = (0.0, 0.0, 0.0)
        scene.collection.objects.link(sun)

    def _new_material(self, name):
        ma = bpy.data.materials.new(name)
        ma.use_nodes = True
        ma.paint_layers_image_size = 'SIZE_256'
        ma.paint_layers_channels = set(STACK_CHANNELS)
        self._materials.append(ma)
        return ma

    def _paint_row(self, ma, name="Paint"):
        """A painted row whose maps hold a checker, a roughness ramp and a height value."""
        row = ma.paint_layers.new(name=name, source='IMAGE', create_maps=True)
        bpy.context.view_layer.update()

        for channel in STACK_CHANNELS:
            record = _channel_record(row, channel)
            if record is None:
                continue
            image = record.image
            if image is None:
                # A channel the map creation skipped: make the map this test expects.
                image = bpy.data.images.new(f"{ma.name} {name} {channel}", MAP_SIZE, MAP_SIZE,
                                            alpha=True)
                record.image = image
            if channel == 'BASE_COLOR':
                _fill_image(image, lambda x, y: (
                    _checker(x, y, 16), _checker(y, x, 24), 1.0 - _checker(x, y, 32), 1.0))
            elif channel == 'ROUGHNESS':
                image.colorspace_settings.name = 'Non-Color'
                _fill_image(image, lambda x, y: (0.30 + 0.40 * x / MAP_SIZE,) * 3 + (1.0,))
            elif channel == 'HEIGHT':
                image.colorspace_settings.name = 'Non-Color'
                _fill_image(image, lambda x, y: (0.35 + 0.30 * y / MAP_SIZE,) * 3 + (1.0,))
            elif channel == 'NORMAL':
                image.colorspace_settings.name = 'Non-Color'
                _fill_image(image, lambda x, y: (0.5, 0.5, 1.0, 1.0))
        return row

    def _fill_row(self, ma, name="Fill"):
        row = ma.paint_layers.new(name=name, source='CONSTANT', create_maps=False)
        row.fill_color = (0.18, 0.52, 0.86, 1.0)
        for record in row.channels:
            if record.channel == 'ROUGHNESS':
                record.value_scalar = 0.72
            elif record.channel == 'HEIGHT':
                record.value_scalar = 0.28
        return row

    def _gradient_row(self, ma, name="Gradient"):
        row = ma.paint_layers.new(name=name, source='GENERATOR', generator='GRADIENT')
        row.gradient_space = 'UV'
        row.gradient_type = 'LINEAR'
        row.gradient_start = (0.0, 0.0, 0.0)
        row.gradient_end = (1.0, 1.0, 0.0)
        ramp = row.gradient_ramp
        elements = ramp.elements
        while len(elements) > 2:
            elements.remove(elements[-1])
        while len(elements) < 2:
            elements.new(0.5)
        elements[0].position = 0.0
        elements[0].color = (0.02, 0.02, 0.02, 1.0)
        elements[1].position = 1.0
        elements[1].color = (0.95, 0.85, 0.30, 1.0)

        # A Constant black correction at half opacity over the white base mask: the row shows
        # at 50 % coverage, so the mask path is exercised without hiding it entirely.
        mask = row.mask_item_add(source='CONSTANT', name="Half Black Mask")
        mask.mask_value = 0.0
        mask.opacity = 50.0
        return row

    def _live_uv_row(self, ma, name="Live UV"):
        """A Material row evaluated live at the active UVs of a generated image texture.

        The texture has no Vector link, so the source reads the active UV (the condition the
        Live UV mode is for).  A generated image is also what the row can show without a
        source render, which keeps the freeze from deferring onto a bake.
        """
        source = bpy.data.materials.new(f"{ma.name} Source")
        source.use_nodes = True
        nodes = source.node_tree.nodes
        principled = next(node for node in nodes if node.type == 'BSDF_PRINCIPLED')
        image = bpy.data.images.new(f"{ma.name} Live Texture", 16, 16, alpha=True)
        _fill_image(image, lambda x, y: (
            _checker(x, y, 4), _checker(y, x, 4), 0.65, 1.0))
        texture = nodes.new('ShaderNodeTexImage')
        texture.image = image
        texture.interpolation = 'Closest'
        source.node_tree.links.new(texture.outputs["Color"], principled.inputs["Base Color"])

        row = ma.paint_layers.new(name=name, source='MATERIAL', material=source)
        # Live UV is the default; set it explicitly so the fixture states its intent.
        if hasattr(row, "material_canvas_mode"):
            row.material_canvas_mode = 'LIVE'
        return row

    def _paint_stack(self, name):
        """Paint + Fill + a half-masked Gradient + a CPU effect, with all four channels."""
        ma = self._new_material(name)
        paint = self._paint_row(ma)
        self._fill_row(ma)
        self._gradient_row(ma)
        effect = paint.effect_add(name="CPU Invert", source='FILTER', filter='INVERT')
        effect.opacity = 35.0
        bpy.context.view_layer.update()
        return ma

    def _live_uv_stack(self, name):
        """A Live UV Material row over a Fill; exercises the live source-group path."""
        ma = self._new_material(name)
        self._paint_row(ma)
        self._live_uv_row(ma)
        self._fill_row(ma)
        bpy.context.view_layer.update()
        return ma

    # ------------------------------------------------------------------
    # Rendering / freeze helpers

    def _render_combined(self, ma, size=RENDER_SIZE):
        scene = bpy.context.scene
        scene.render.resolution_x = size
        scene.render.resolution_y = size
        plane = bpy.data.objects["ParityPlane"]
        plane.material_slots[0].material = ma
        bpy.context.view_layer.update()

        path = os.path.join(bpy.app.tempdir, f"paint_layers_parity_{uuid.uuid4().hex}.png")
        scene.render.filepath = path
        try:
            result = bpy.ops.render.render(write_still=True)
            self.assertEqual(result, {'FINISHED'})
            image = bpy.data.images.load(path, check_existing=False)
            try:
                return list(image.pixels)
            finally:
                bpy.data.images.remove(image)
        finally:
            try:
                os.remove(path)
            except OSError:
                pass

    @staticmethod
    def _freeze_deferral_reason(ma):
        """The operator's "will freeze when the source lands" state, or None.

        A deferral is the one non-environment reason a freeze test may skip: the operator
        accepted the press but owes a Material row's source render first.  Read the reports
        the operator left behind, and fall back to the row status for a silent deferral.
        """
        try:
            reports = bpy.context.window_manager.reports
        except AttributeError:
            reports = ()
        for report in reports:
            message = report.message
            if "will freeze when it lands" in message or "Baking the Material layer" in message:
                return message
        for row in ma.paint_layers:
            if row.source == 'MATERIAL' and row.source_status in {'UPDATING', 'STALE'}:
                return (f"Material row '{row.name}' is still rendering its source "
                        f"(status {row.source_status})")
        return None

    def _freeze(self, ma):
        """Run the real toggle and wait for the window job to land.

        Only the environment gates skip.  Once the fixture material reached the operator, a
        refusal or a job that never lands is a failure: skipping there could hide a broken
        freeze job.
        """
        if not _gpu_backend_available():
            self.skipTest("EEVEE needs a GPU backend and this process has none")
        if getattr(bpy.context, "window", None) is None:
            self.skipTest(
                "the freeze parity test needs a UI window: without one the operator uses "
                "the legacy CPU composite, not the shader freeze this test is about. "
                "CI runs Blender with --background, so this is expected there")

        with bpy.context.temp_override(material=ma):
            if not bpy.ops.paint.paint_layers_freeze_toggle.poll():
                self.fail("the freeze operator refuses the fixture material in this context")
            result = bpy.ops.paint.paint_layers_freeze_toggle()
        if result != {'FINISHED'}:
            self.fail(f"the freeze operator did not start on the fixture material; "
                      f"result {result!r}")

        # A deferral returns FINISHED before any job exists.  This is the only non-environment
        # skip allowed; the message names the source render that is still owed.
        if not ma.paint_layers_frozen:
            deferred = self._freeze_deferral_reason(ma)
            if deferred:
                self.skipTest(
                    "the freeze operator deferred the stack until its source render lands: "
                    f"{deferred}")

        # The window path starts a WM job and returns before the snapshot is committed.  A plain
        # `--python` script blocks the main loop, so this can only make progress when the caller
        # is driving the event loop (the UI test harness does).
        deadline = time.monotonic() + FREEZE_TIMEOUT
        while time.monotonic() < deadline and not ma.paint_layers_frozen:
            try:
                bpy.ops.wm.redraw_timer(type='DRAW_WIN_SWAP', iterations=1)
            except RuntimeError:
                pass
            bpy.context.view_layer.update()
            time.sleep(0.05)

        if not ma.paint_layers_frozen:
            deferred = self._freeze_deferral_reason(ma)
            if deferred:
                self.skipTest(
                    "the freeze operator deferred the stack until its source render lands: "
                    f"{deferred}")
            self.fail(
                f"the freeze operator returned FINISHED but the freeze job did not land "
                f"within {FREEZE_TIMEOUT:.0f} s; the shader-freeze job or the UI event loop "
                f"it needs is broken")
        self.assertGreater(ma.paint_layers_frozen_size, 0)

    def _assert_render_has_content(self, pixels, label):
        """Reject a black or flat render before it can make both parity sides equal."""
        rgb = [value for index, value in enumerate(pixels) if index % 4 != 3]
        self.assertTrue(rgb, f"{label}: empty pixel buffer")
        low = min(rgb)
        high = max(rgb)
        self.assertGreater(high, 0.02, f"{label}: the render is black")
        self.assertGreater(
            high - low, 0.05,
            f"{label}: the render is flat (range {high - low:.4f}); the plane, camera or "
            f"light is not reaching the frame")

    def _assert_pixels_close(self, live, frozen, label):
        self.assertEqual(len(live), len(frozen), f"{label}: pixel buffer length")
        worst = 0
        worst_index = -1
        for index, (a, b) in enumerate(zip(live, frozen)):
            byte_a = round(min(1.0, max(0.0, a)) * 255)
            byte_b = round(min(1.0, max(0.0, b)) * 255)
            difference = abs(byte_a - byte_b)
            if difference > worst:
                worst = difference
                worst_index = index
        self.assertLessEqual(
            worst, BYTE_TOLERANCE,
            f"{label}: live and frozen differ by {worst} byte(s) at pixel index {worst_index} "
            f"(live={live[worst_index]:.6f}, frozen={frozen[worst_index]:.6f})")

    def _assert_freeze_matches_render(self, ma, label):
        live = self._render_combined(ma)
        # A broken fixture otherwise produces two identical black images and a false parity pass.
        self._assert_render_has_content(live, label)
        self._freeze(ma)
        frozen = self._render_combined(ma)
        self._assert_pixels_close(live, frozen, label)

    # ------------------------------------------------------------------
    # Tests

    def test_freeze_matches_the_combined_render_for_a_painted_stack(self):
        """Paint + Fill + masked Gradient + CPU effect + Roughness/Height, live vs frozen."""
        if not gpu_render_available():
            self.skipTest("EEVEE and a UI window are both needed for freeze-vs-Combined parity")
        ma = self._paint_stack("PaintStack")
        self._assert_freeze_matches_render(ma, "painted stack")

    def test_freeze_matches_the_combined_render_for_a_live_uv_material_row(self):
        """A Material row in Live UV mode, sampled at the active UV, live vs frozen."""
        if not gpu_render_available():
            self.skipTest("EEVEE and a UI window are both needed for freeze-vs-Combined parity")
        ma = self._live_uv_stack("LiveUVStack")
        self._assert_freeze_matches_render(ma, "live UV stack")

    def test_bake_from_material_produces_every_requested_map(self):
        """IMAGE_OT_bake_from_material(blocking=True) on a layered stack, Base Color..Height."""
        if not _gpu_backend_available():
            self.skipTest("EEVEE needs a GPU backend and this process has none")
        ma = self._paint_stack("BakeStack")
        maps = self._bake_channels(ma)

        self.assertEqual(set(maps), set(BAKE_CHANNELS))
        for channel, pixels in maps.items():
            self.assertGreater(len(pixels), 0, channel)
            # A map is "non-empty" when it has dimensions and at least one non-zero sample.
            self.assertTrue(
                any(abs(value) > 1.0e-6 for value in pixels),
                f"{channel}: the baked map is all zero")

    def _bake_channels(self, ma, size=BAKE_SIZE):
        """Bake the four channels, returning ``{channel: pixel floats}`` for created maps.

        The created Image data-blocks are intentionally left in the file: ``tearDown`` resets
        factory settings, which releases them together with the rest of the fixture.
        """
        layer_id = str(uuid.uuid4())
        result = bpy.ops.image.bake_from_material(
            material=ma.name,
            channels=set(BAKE_CHANNELS),
            size=size,
            layer_id=layer_id,
            blocking=True,
        )
        self.assertEqual(result, {'FINISHED'})
        maps = {}
        for image in bpy.data.images:
            if image.paint_layer_id != layer_id:
                continue
            # `material_source_channel` has no HEIGHT entry; the bake stamps the public
            # `paint_layer_channel` enum, which does (see rna_image.cc).
            channel = image.paint_layer_channel
            if channel == 'NONE':
                channel = image.material_source_channel
            if channel in BAKE_CHANNELS:
                maps[channel] = list(image.pixels)
        return maps


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]] + (sys.argv[sys.argv.index("--") + 1:] if "--" in sys.argv else []))
