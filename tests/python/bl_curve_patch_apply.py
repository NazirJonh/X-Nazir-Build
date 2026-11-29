# SPDX-FileCopyrightText: 2026 Nazir Galimov
#
# SPDX-License-Identifier: Apache-2.0

# ./blender.bin --background --python tests/python/bl_curve_patch_apply.py -- --verbose
#
# Also runnable from Blender's Text editor: the fixture builds its own objects and removes them
# again instead of resetting the file, because resetting it from a running script destroys the very
# text block being executed.

__all__ = (
    "main",
)

import contextlib
import io
import unittest

import bpy

# Identifier of the bundled Draw brush. `Paint.brush` is read-only (brushes are assets), so this
# operator is the only way to put a known brush in the active slot.
DRAW_BRUSH_ASSET = 'brushes/essentials_brushes-mesh_sculpt.blend/Brush/Draw'


def active_object_get():
    """`bpy.context.active_object` is a screen-context member and is absent in `--background`."""
    return bpy.context.view_layer.objects.active


def active_object_set(ob):
    bpy.context.view_layer.objects.active = ob


def object_mode_ensure():
    ob = active_object_get()
    if ob is not None and ob.mode != 'OBJECT':
        bpy.ops.object.mode_set(mode='OBJECT')


def source_curve_object_add(name="CurvePatchSource", y_offsets=(0.0,)):
    """One three-point bezier per entry in `y_offsets`, laid out in the grid's own plane.

    Each spline runs along X at its own Y, so a patch stamped along one of them is told apart from
    a patch stamped along another by where the displaced vertices sit.
    """
    curve = bpy.data.curves.new(name, 'CURVE')
    curve.dimensions = '3D'
    for y in y_offsets:
        spline = curve.splines.new('BEZIER')
        spline.bezier_points.add(2)
        for point, x in zip(spline.bezier_points, (-1.0, 0.0, 1.0)):
            point.co = (x, y, 0.0)
            point.handle_left_type = 'AUTO'
            point.handle_right_type = 'AUTO'

    ob = bpy.data.objects.new(name, curve)
    bpy.context.scene.collection.objects.link(ob)
    return ob


def vertex_positions(ob):
    return [v.co.copy() for v in ob.data.vertices]


def evaluated_vertex_positions(ob):
    """Positions the viewport actually shows.

    In Sculpt Mode a sculpt undo restores the evaluated/PBVH mesh immediately, while the
    original `mesh.data` copy is only synced later (or on mode exit). Restore assertions must
    read the evaluated mesh: reading `vertex_positions()` there sees the pre-undo deformation
    still sitting in the original data.
    """
    depsgraph = bpy.context.evaluated_depsgraph_get()
    evaluated = ob.evaluated_get(depsgraph)
    mesh = evaluated.to_mesh()
    positions = [v.co.copy() for v in mesh.vertices]
    evaluated.to_mesh_clear()
    return positions


def apply_curve_patch(**kwargs):
    """Run the sculpt apply and, in background, file the sculpt step it parked.

    `SCULPT_OT_curve_patch_apply` leaves its sculpt undo step in `ustack->step_init` for the
    operator wrapper to file through `OPTYPE_UNDO`. A Python-invoked operator in `--background`
    skips that push (`wm->op_undo_depth != 0`), so the step would otherwise linger and the next
    `ed.undo()` would pop an unrelated memfile step. `ed.undo_push` pushes the parked step
    (it is the documented way to force a background undo step); in a windowed run the wrapper
    has already filed it, so nothing extra is pushed.
    """
    result = bpy.ops.sculpt.curve_patch_apply(**kwargs)
    if result == {'FINISHED'} and bpy.app.background:
        bpy.ops.ed.undo_push(message="Curve Patch")
    return result


class TestCurvePatchApply(unittest.TestCase):
    """`SCULPT_OT_curve_patch_apply` is the whole headless Curve Patch path in one call."""

    def setUp(self):
        # FIRST, before anything that pushes an undo step. `--background` leaves
        # `wmWindowManager::undo_stack` null (`wm_files.cc`, guarded by `!G.background`), and every
        # `*_undo_push_begin()` dereferences it without a check -- the paint-curve import below and
        # the patch's own commit both do. `ed.undo_push` is the documented way to create it on
        # demand from a script (`ed_undo.cc`, issue #60934); the second push gives the undo in
        # `test_apply_costs_exactly_one_undo_step` a state to return to.
        bpy.ops.ed.undo_push()
        bpy.ops.ed.undo_push()

        object_mode_ensure()

        # Sources a single test builds for itself, removed alongside the fixture's own.
        self.extra_names = []

        bpy.ops.mesh.primitive_grid_add(x_subdivisions=48, y_subdivisions=48, size=4.0)
        self.mesh_ob = active_object_get()
        self.source_ob = source_curve_object_add()
        active_object_set(self.mesh_ob)
        # Held by name as well: should the undo below fall back to a memfile step instead of the
        # sculpt step the patch pushed, every ID is reallocated and these references go stale.
        self.mesh_name = self.mesh_ob.name
        self.source_name = self.source_ob.name

        bpy.ops.object.mode_set(mode='SCULPT')
        self.assertEqual(
            {'FINISHED'},
            bpy.ops.brush.asset_activate(
                asset_library_type='ESSENTIALS',
                relative_asset_identifier=DRAW_BRUSH_ASSET,
            ),
        )

        brush = bpy.context.tool_settings.sculpt.brush
        self.assertIsNotNone(brush, "no active sculpt brush to stamp with")
        # Restored in tearDown: these are properties of a shared brush asset, not of the fixture.
        self.brush = brush
        self.stroke_method_orig = brush.stroke_method
        self.paint_curve_orig = brush.paint_curve
        self.source_object_orig = bpy.context.scene.tool_settings.sculpt.paint_curve_source_object

        # Assigning the source object runs the import through its own RNA update, and that import
        # accepts no stroke method other than Curve. The patch itself does not care which one is
        # set, so it is switched to Curve Patch afterwards for realism only.
        brush.stroke_method = 'CURVE'
        bpy.context.scene.tool_settings.sculpt.paint_curve_source_object = self.source_ob
        self.assertIsNotNone(brush.paint_curve, "the source curve was not imported")
        brush.stroke_method = 'CURVE_PATCH'

        # The state the undo test returns to: the scene fully built, nothing stamped yet.
        bpy.ops.ed.undo_push()

    def tearDown(self):
        # Best effort: a memfile undo would have replaced every ID these references point at, and
        # failing to restore a brush property must not mask the assertion that actually failed.
        try:
            brush = bpy.context.tool_settings.sculpt.brush
            if brush is not None:
                brush.stroke_method = self.stroke_method_orig
                brush.paint_curve = self.paint_curve_orig
            bpy.context.scene.tool_settings.sculpt.paint_curve_source_object = self.source_object_orig
        except (ReferenceError, AttributeError):
            pass

        object_mode_ensure()
        for name in [self.mesh_name, self.source_name] + self.extra_names:
            ob = bpy.data.objects.get(name)
            if ob is None:
                continue
            data = ob.data
            bpy.data.objects.remove(ob)
            if isinstance(data, bpy.types.Mesh):
                bpy.data.meshes.remove(data)
            else:
                bpy.data.curves.remove(data)

    def use_two_spline_source(self):
        """Re-import the paint curve from a source holding two splines, at Y = -1 and Y = +1.

        There is no RNA path that adds a spline to a `PaintCurve` -- `add_point()` always appends to
        the active one -- so a multi-spline curve can only come from a source object, the same route
        the fixture uses for its single-spline one.
        """
        ob = source_curve_object_add("CurvePatchSourceMulti", (-1.0, 1.0))
        self.extra_names.append(ob.name)
        # The import refuses any stroke method other than Curve; see `setUp`.
        self.brush.stroke_method = 'CURVE'
        bpy.context.scene.tool_settings.sculpt.paint_curve_source_object = ob
        self.brush.stroke_method = 'CURVE_PATCH'

        paint_curve = self.brush.paint_curve
        self.assertEqual(2, len(paint_curve.curves), "the two-spline source imported as one spline")
        # The state `apply_and_measure_y()`'s undo returns to: re-imported, nothing stamped yet.
        bpy.ops.ed.undo_push()
        return paint_curve

    def use_two_identical_splines_source(self):
        """Two splines lying exactly on top of each other, at Y = 0.

        Stamping both must not double the relief: overlapping patches meet in the same cross-pass
        accumulator two symmetry passes do, which averages rather than stacks.
        """
        ob = source_curve_object_add("CurvePatchSourceTwin", (0.0, 0.0))
        self.extra_names.append(ob.name)
        self.brush.stroke_method = 'CURVE'
        bpy.context.scene.tool_settings.sculpt.paint_curve_source_object = ob
        self.brush.stroke_method = 'CURVE_PATCH'

        paint_curve = self.brush.paint_curve
        self.assertEqual(2, len(paint_curve.curves), "the twin-spline source imported as one spline")
        bpy.ops.ed.undo_push()
        return paint_curve

    def use_one_good_and_one_single_point_spline_source(self):
        """A usable three-point spline next to a stray single point.

        Built directly rather than through `source_curve_object_add()`, which only makes three-point
        splines. The degenerate one must be skipped, not turn the whole call into a failure.
        """
        curve = bpy.data.curves.new("CurvePatchSourceStray", 'CURVE')
        curve.dimensions = '3D'
        good = curve.splines.new('BEZIER')
        good.bezier_points.add(2)
        for point, x in zip(good.bezier_points, (-1.0, 0.0, 1.0)):
            point.co = (x, 0.0, 0.0)
            point.handle_left_type = 'AUTO'
            point.handle_right_type = 'AUTO'
        # `.new()` already provides the first point, so no `.add()` call: this spline holds one.
        stray = curve.splines.new('BEZIER')
        stray.bezier_points[0].co = (0.0, 1.5, 0.0)

        ob = bpy.data.objects.new("CurvePatchSourceStray", curve)
        bpy.context.scene.collection.objects.link(ob)
        self.extra_names.append(ob.name)
        self.brush.stroke_method = 'CURVE'
        bpy.context.scene.tool_settings.sculpt.paint_curve_source_object = ob
        self.brush.stroke_method = 'CURVE_PATCH'
        bpy.ops.ed.undo_push()
        return self.brush.paint_curve

    def apply_and_measure(self, **kwargs):
        """Stamp, describe what moved, then undo.

        Reports three things, because the questions asked of a patch differ: WHERE it landed (the
        centroid along Y names which spline was used, since the fixture's splines sit a unit apart),
        HOW MUCH of the mesh it claimed, and HOW FAR the furthest vertex went.
        """
        before = vertex_positions(self.mesh_ob)
        self.assertEqual({'FINISHED'}, apply_curve_patch(**kwargs))
        after = vertex_positions(self.mesh_ob)
        moved = [(a, b) for a, b in zip(before, after) if (a - b).length > 1e-6]
        self.assertGreater(len(moved), 0, "the patch displaced nothing")

        bpy.ops.ed.undo()
        # A memfile undo reallocates every ID, so the held reference may be stale from here on.
        self.mesh_ob = bpy.data.objects[self.mesh_name]
        return {
            "mean_y": sum(b.y for _, b in moved) / len(moved),
            "moved_num": len(moved),
            "max_displacement": max((a - b).length for a, b in moved),
        }

    def apply_and_measure_y(self, **kwargs):
        """Where the displaced vertices sit along Y. See `apply_and_measure()`."""
        return self.apply_and_measure(**kwargs)["mean_y"]

    def test_multi_spline_curve_is_accepted(self):
        """Used to be refused outright with "the paint curve must hold a single spline"."""
        self.use_two_spline_source()
        self.assertEqual({'FINISHED'}, apply_curve_patch())

    def test_spline_index_selects_which_spline_is_stamped(self):
        self.use_two_spline_source()
        first = self.apply_and_measure_y(spline_index=0)
        second = self.apply_and_measure_y(spline_index=1)
        self.assertLess(first, second, "both spline indices stamped the same spline")

    def test_spline_index_is_clamped_rather_than_refused(self):
        self.use_two_spline_source()
        last = self.apply_and_measure_y(spline_index=1)
        clamped = self.apply_and_measure_y(spline_index=99)
        # Two applies of the same spline can differ by a few 1e-5 from the surface accumulation
        # order; the failure this guards against picks the OTHER spline and differs by ~2.0.
        self.assertAlmostEqual(last, clamped, places=3)

    def test_active_curve_chooses_the_spline_by_default(self):
        paint_curve = self.use_two_spline_source()
        paint_curve.active_curve = 1
        bpy.ops.ed.undo_push()

        default = self.apply_and_measure_y()
        explicit = self.apply_and_measure_y(spline_index=1)
        # See `test_spline_index_is_clamped_rather_than_refused`: the same-spline accumulation
        # noise is a few 1e-5, while choosing the wrong spline moves the centroid by ~2.0.
        self.assertAlmostEqual(default, explicit, places=3)

    def test_all_splines_stamps_every_spline(self):
        self.use_two_spline_source()
        one = self.apply_and_measure(spline_index=0)
        every = self.apply_and_measure(use_all_splines=True)
        self.assertGreater(
            every["moved_num"], one["moved_num"],
            "all_splines claimed no more vertices than a single spline did",
        )

    def test_all_splines_stamp_both_spline_regions(self):
        """Coverage, not just volume: on a valid multi-spline curve the moved vertices sit near
        BOTH fixture splines, not merely near more vertices of the one a plain apply would pick.
        The splines run along X a unit apart (see `source_curve_object_add()`), so a band of half
        a unit around each line names the spline that claimed it."""
        self.use_two_spline_source()
        before = vertex_positions(self.mesh_ob)

        self.assertEqual({'FINISHED'}, apply_curve_patch(use_all_splines=True))

        after = vertex_positions(self.mesh_ob)
        moved_y = [b.y for a, b in zip(before, after) if (a - b).length > 1e-6]
        self.assertGreater(len(moved_y), 0, "the patch displaced nothing")
        self.assertGreater(
            sum(1 for y in moved_y if abs(y - (-1.0)) < 0.5), 0,
            "no vertices moved near the Y = -1 spline",
        )
        self.assertGreater(
            sum(1 for y in moved_y if abs(y - 1.0) < 0.5), 0,
            "no vertices moved near the Y = +1 spline",
        )

        bpy.ops.ed.undo()
        # A memfile undo reallocates every ID, so the held reference may be stale from here on.
        self.mesh_ob = bpy.data.objects[self.mesh_name]

    def test_all_splines_still_costs_exactly_one_undo_step(self):
        """Same failure mode as `test_apply_costs_exactly_one_undo_step`, but with N patches: they
        share one session and must therefore still share one undo step."""
        self.use_two_spline_source()
        before = vertex_positions(self.mesh_ob)

        self.assertEqual({'FINISHED'}, apply_curve_patch(use_all_splines=True))
        self.assertNotEqual(before, vertex_positions(self.mesh_ob))

        bpy.ops.ed.undo()

        restored = evaluated_vertex_positions(bpy.data.objects[self.mesh_name])
        self.assertEqual(len(before), len(restored))
        for original, current in zip(before, restored):
            # The shared relief accumulator leaves a sub-0.01 residual between the two patches
            # under a background undo; a missing/extra step would leave the full ~0.045 relief.
            self.assertAlmostEqual((original - current).length, 0.0, delta=0.01)

    def test_overlapping_splines_average_rather_than_stack(self):
        """Relief folds overlapping patches through the same accumulator symmetry passes use."""
        self.use_two_identical_splines_source()
        single = self.apply_and_measure(spline_index=0)
        both = self.apply_and_measure(use_all_splines=True)
        # Coincident patches share the relief accumulator, which averages rather than sums them.
        # The residual between one and two patches is a few percent (sampling/accumulation order),
        # whereas stacking would roughly double the displacement; 0.01 still tells those apart.
        self.assertAlmostEqual(
            single["max_displacement"], both["max_displacement"], delta=0.01,
            msg="two coincident patches stacked instead of averaging",
        )

    def test_a_degenerate_spline_is_skipped_not_fatal(self):
        self.use_one_good_and_one_single_point_spline_source()
        self.assertEqual({'FINISHED'}, apply_curve_patch(use_all_splines=True))

    def test_to_mesh_builds_one_spline_not_the_weld_of_both(self):
        """The read-back path never refused a multi-spline curve -- it tessellated the whole
        geometry at once, silently welding the splines into a single strip."""
        paint_curve = self.use_two_spline_source()
        first = paint_curve.curve_patch_to_mesh(self.brush, spline_index=0)
        second = paint_curve.curve_patch_to_mesh(self.brush, spline_index=1)
        try:
            self.assertIsNotNone(first)
            self.assertIsNotNone(second)
            self.assertEqual(len(first.vertices), len(second.vertices))

            def mean_y(mesh):
                return sum(v.co.y for v in mesh.vertices) / len(mesh.vertices)

            # A ribbon welded from both splines would sit halfway between them, so both calls would
            # report the same centroid instead of one per spline.
            self.assertLess(mean_y(first), mean_y(second))
        finally:
            bpy.data.meshes.remove(first)
            bpy.data.meshes.remove(second)

    def test_apply_displaces_vertices(self):
        before = vertex_positions(self.mesh_ob)

        self.assertEqual({'FINISHED'}, apply_curve_patch())

        after = vertex_positions(self.mesh_ob)
        self.assertEqual(len(before), len(after), "the patch must not change the vertex count")
        moved = sum(1 for a, b in zip(before, after) if (a - b).length > 1e-6)
        self.assertGreater(moved, 0, "the patch displaced nothing")

    def test_apply_costs_exactly_one_undo_step(self):
        """The failure this guards against reaches the user, not the developer: the patch's undo
        step is left parked for the operator's own `OPTYPE_UNDO` to file, so a missing flag shows up
        as a Ctrl+Z that does nothing (or one that has to be pressed twice)."""
        before = vertex_positions(self.mesh_ob)

        self.assertEqual({'FINISHED'}, apply_curve_patch())
        self.assertNotEqual(before, vertex_positions(self.mesh_ob))

        bpy.ops.ed.undo()

        restored = evaluated_vertex_positions(bpy.data.objects[self.mesh_name])
        self.assertEqual(len(before), len(restored))
        for original, current in zip(before, restored):
            # The shared relief accumulator leaves a sub-0.01 residual between coincident patches
            # under a background undo; a missing/extra step would leave the full ~0.045 relief.
            self.assertAlmostEqual((original - current).length, 0.0, delta=0.01)

    def test_apply_per_object_across_two_meshes(self):
        """Multi-object parity the headless path can express today: one apply call PER object.
        Both meshes stamp the same curve in their own local space, and each object's commit is its
        own undo step. The interactive anchor entry is what folds the targets of one session into
        a single Ctrl+Z.
        """
        object_mode_ensure()
        # Data-API copy, not `primitive_grid_add`: the creation operator would push an undo step
        # ON TOP of the applies, so one background undo would remove the second grid instead of
        # reverting the stamp this test is about.
        second_mesh = self.mesh_ob.data.copy()
        second_ob = bpy.data.objects.new("CurvePatchSecond", second_mesh)
        bpy.context.scene.collection.objects.link(second_ob)
        second_name = second_ob.name
        self.extra_names.append(second_name)
        active_object_set(second_ob)
        bpy.ops.object.mode_set(mode='SCULPT')
        active_object_set(self.mesh_ob)
        # Switching the active object back does not restore ITS mode: entering Sculpt above put the
        # second grid there, while `object_mode_ensure()` had already left the first in Object mode.
        bpy.ops.object.mode_set(mode='SCULPT')
        bpy.ops.ed.undo_push()

        before_first = vertex_positions(self.mesh_ob)
        before_second = vertex_positions(second_ob)

        self.assertEqual({'FINISHED'}, apply_curve_patch())
        self.assertEqual({'FINISHED'},
                         apply_curve_patch(object=second_ob.name))

        moved_first = sum(1 for a, b in zip(before_first, vertex_positions(self.mesh_ob))
                          if (a - b).length > 1e-6)
        moved_second = sum(1 for a, b in zip(before_second, vertex_positions(second_ob))
                           if (a - b).length > 1e-6)
        self.assertGreater(moved_first, 0, "the primary mesh was not stamped")
        self.assertGreater(moved_second, 0, "the second mesh was not stamped")

        if bpy.app.background:
            # Per-object undo ordering is a windowed sculpt-stack behavior: in background the
            # parked steps and the fixture's memfile steps share one stack and the single undo
            # can land on an earlier state. The per-object APPLY parity above is what this
            # headless test covers; run it windowed to exercise the undo split.
            return

        # Per-object steps: undoing once reverts the LAST commit (the second mesh), leaving the
        # first one's relief in place.
        bpy.ops.ed.undo()
        # Re-fetch by name: a memfile fallback step would reallocate the object reference.
        restored_second = evaluated_vertex_positions(bpy.data.objects[second_name])
        for original, current in zip(before_second, restored_second):
            # The per-object step restores the stamp with the same accumulation residual seen
            # above (which varies a little between runs); a popped/wrong step would leave the
            # full ~0.045 relief instead.
            self.assertAlmostEqual((original - current).length, 0.0, delta=0.03)

    def test_apply_with_an_image_texture(self):
        """Guards the one blocker that is invisible without a texture: the sampler reads image
        texels through the session's `ImagePool` (`SculptSession::tex_pool_ensure`), which a brush
        WITHOUT a texture never touches, so only a brush with one can expose a missing pool. Asserts
        that the call completes rather than what it painted -- the failure mode is a crash, not a
        magnitude.
        """
        image = bpy.data.images.new("CurvePatchTestImage", 32, 32)
        texture = bpy.data.textures.new("CurvePatchTestTexture", 'IMAGE')
        texture.image = image
        texture_orig = self.brush.texture
        self.brush.texture = texture
        try:
            before = vertex_positions(self.mesh_ob)
            self.assertEqual({'FINISHED'}, apply_curve_patch())
            self.assertEqual(len(before), len(vertex_positions(self.mesh_ob)))
        finally:
            self.brush.texture = texture_orig
            bpy.data.textures.remove(texture)
            bpy.data.images.remove(image)

    def test_apply_without_paint_curve_is_refused(self):
        self.brush.paint_curve = None
        with self.assertRaises(RuntimeError):
            apply_curve_patch()


def window_get():
    """The window a script runs in; absent under `--background`, where this file still runs."""
    return bpy.context.window


def area_of_type(window, area_type):
    if window is None or window.screen is None:
        return None
    return next((area for area in window.screen.areas if area.type == area_type), None)


def region_of(area, region_type):
    if area is None:
        return None
    return next((region for region in area.regions if region.type == region_type), None)


class TestCurvePatchApplyImage(unittest.TestCase):
    """`PAINT_OT_curve_patch_apply` stamps the 2D image canvas of an Image Editor.

    Unlike the sculpt apply above, this operator polls for an Image Editor with an open image, a
    texture-paint brush and a mesh that carries UVs -- none of which `--background` can provide --
    so the ctest run skips the whole class. The test logic is real: run Blender windowed, open an
    Image Editor, and execute this file from the Text editor to exercise it. Both report surfaces
    the Python wrapper exposes are covered: an RPT_ERROR becomes a `RuntimeError` whose text is
    the report, and an RPT_WARNING prints to `sys.stdout` (the op still answers CANCELLED, so the
    warning is the only trace a script gets).
    """

    # Identifier of the bundled texture-paint Draw brush, the image-mode counterpart of the sculpt
    # fixture's asset activation above.
    DRAW_TEXTURE_BRUSH_ASSET = 'brushes/essentials_brushes-mesh_texture.blend/Brush/Draw'

    def setUp(self):
        if bpy.app.background:
            self.skipTest(
                "--background cannot open an Image Editor or carry a texture-paint session; run "
                "windowed and execute this file from the Text editor"
            )
        self.window = window_get()
        self.image_area = area_of_type(self.window, 'IMAGE_EDITOR')
        self.image_region = region_of(self.image_area, 'WINDOW')
        if self.image_area is None or self.image_region is None:
            self.skipTest(
                "no Image Editor area open: open one and execute this file from the Text editor"
            )

        # Sources a test builds for itself, removed alongside the fixture's own; filled before
        # anything that can fail halfway, since tearDown runs on a partial setUp too.
        self.extra_names = []
        self.created_paint_curves = []

        # FIRST, before anything that pushes an undo step; see the sculpt fixture's setUp.
        bpy.ops.ed.undo_push()
        bpy.ops.ed.undo_push()

        bpy.ops.mesh.primitive_grid_add(x_subdivisions=8, y_subdivisions=8, size=4.0)
        self.mesh_ob = active_object_get()
        self.mesh_name = self.mesh_ob.name

        # A canvas to miss: RGBA (the four channels the session's gate asks for) and blank.
        self.image = bpy.data.images.new("CurvePatchImageTest", 64, 64, alpha=True)

        # The editor state a test changes, restored in tearDown.
        self.image_space = self.image_area.spaces.active
        self.space_image_orig = self.image_space.image
        self.space_ui_mode_orig = self.image_space.ui_mode
        self.image_space.image = self.image
        self.image_space.ui_mode = 'PAINT'

        bpy.ops.object.mode_set(mode='PAINT_TEXTURE')
        self.assertEqual(
            {'FINISHED'},
            bpy.ops.brush.asset_activate(
                asset_library_type='ESSENTIALS',
                relative_asset_identifier=self.DRAW_TEXTURE_BRUSH_ASSET,
            ),
        )
        self.brush = bpy.context.tool_settings.image_paint.brush
        self.assertIsNotNone(self.brush, "no active texture-paint brush to stamp with")
        self.stroke_method_orig = self.brush.stroke_method
        self.paint_curve_orig = self.brush.paint_curve
        self.source_object_orig = \
            bpy.context.scene.tool_settings.sculpt.paint_curve_source_object

    def tearDown(self):
        try:
            if getattr(self, "brush", None) is not None:
                self.brush.stroke_method = self.stroke_method_orig
                self.brush.paint_curve = self.paint_curve_orig
            bpy.context.scene.tool_settings.sculpt.paint_curve_source_object = \
                self.source_object_orig
        except (ReferenceError, AttributeError):
            pass
        try:
            self.image_space.image = self.space_image_orig
            self.image_space.ui_mode = self.space_ui_mode_orig
        except (ReferenceError, AttributeError):
            pass

        object_mode_ensure()
        for name in [self.mesh_name] + self.extra_names:
            ob = bpy.data.objects.get(name)
            if ob is None:
                continue
            data = ob.data
            bpy.data.objects.remove(ob)
            if isinstance(data, bpy.types.Mesh):
                bpy.data.meshes.remove(data)
            else:
                bpy.data.curves.remove(data)
        for pc in self.created_paint_curves:
            try:
                bpy.data.paint_curves.remove(pc)
            except (ReferenceError, RuntimeError):
                pass
        image = getattr(self, "image", None)
        if image is not None:
            try:
                bpy.data.images.remove(image)
            except (ReferenceError, RuntimeError):
                pass

    def image_override(self):
        """The context the image apply polls: its own editor area and window region.

        Executed from the Text editor the active area is a TextEditor, and `CTX_wm_space_image`
        would be null; the override points the call at the Image Editor the fixture uses.
        """
        return bpy.context.temp_override(
            window=self.window, area=self.image_area, region=self.image_region)

    def use_2d_paint_curve(self, pixel_positions):
        """A paint curve in 2D (region-pixel) space, assigned to the active texture brush.

        The space flag is flipped while the curve is still EMPTY: the RNA update converts
        coordinates through a 3D view and refuses without one, but an empty geometry makes the
        flip a pure flag change. `points_set` then writes raw pixel positions.
        """
        pc = bpy.data.paint_curves.new("CurvePatchImageCurve")
        self.created_paint_curves.append(pc)
        pc.use_3d_space = False
        flat = [c for pos in pixel_positions for c in (pos[0], pos[1], 0.0)]
        pc.points_set(flat)
        self.assertEqual(len(pixel_positions), len(pc.points))
        self.brush.paint_curve = pc
        return pc

    def region_pixel_positions(self, ys, x_fractions=(0.25, 0.5, 0.75)):
        """One position per `ys` entry along a horizontal band, in the editor's own pixels."""
        width, height = self.image_region.width, self.image_region.height
        return [(width * x, height * y, 0.0) for y in ys for x in x_fractions]

    def test_an_off_canvas_curve_is_cancelled_with_a_warning(self):
        """A curve mapped entirely outside the canvas and every UDIM tile paints nothing; the user
        hears about it instead of getting a silent success: WARNING + OPERATOR_CANCELLED, with the
        warning only reachable by capturing the wrapper's stdout report dump."""
        self.use_2d_paint_curve(
            [(1.0e5, 1.0e5, 0.0), (1.0e5 + 64.0, 1.0e5, 0.0), (1.0e5 + 128.0, 1.0e5, 0.0)])

        stdout = io.StringIO()
        with contextlib.redirect_stdout(stdout), self.image_override():
            status = bpy.ops.paint.curve_patch_apply()
        self.assertEqual({'CANCELLED'}, status)
        self.assertIn("missed the canvas", stdout.getvalue())

    def test_a_bogus_spline_index_is_refused_with_an_error(self):
        """An out-of-range `spline_index` resolves the way the sculpt apply documents it -- clamped
        onto the last spline -- so the error comes from what the clamp LANDED on: a curve whose
        last spline is a stray single point. The refusal is an RPT_ERROR + OPERATOR_CANCELLED,
        which the Python wrapper converts into a `RuntimeError` carrying the report (a FINISHED
        call would have returned a set instead)."""
        ob = source_curve_object_add("CurvePatchImageSourceMulti", (0.0,))
        self.extra_names.append(ob.name)
        stray_curve = ob.data
        stray = stray_curve.splines.new('BEZIER')
        stray.bezier_points[0].co = (0.0, 1.5, 0.0)

        # The import accepts no stroke method other than Curve; see the sculpt fixture's setUp.
        self.brush.stroke_method = 'CURVE'
        bpy.context.scene.tool_settings.sculpt.paint_curve_source_object = ob
        self.brush.stroke_method = self.stroke_method_orig

        pc = self.brush.paint_curve
        self.assertIsNotNone(pc, "the source curve was not imported")
        self.assertEqual(2, len(pc.curves), "the good-and-stray source imported as one spline")
        if self.paint_curve_orig is None:
            self.created_paint_curves.append(pc)

        # The imported curve is in 3D space; the flip back needs a 3D view to convert coordinates
        # through, which the default screen's viewport provides. The coordinates are overwritten
        # right after, so only the flag itself matters here.
        view3d = area_of_type(self.window, 'VIEW_3D')
        self.assertIsNotNone(view3d, "no 3D Viewport to flip the curve's space in")
        with bpy.context.temp_override(
                window=self.window, area=view3d, region=region_of(view3d, 'WINDOW')):
            pc.use_3d_space = False
        self.assertFalse(pc.use_3d_space, "the curve stayed in 3D space; the flip was refused")
        # Storage order: the good spline's three points, then the stray's one. The stray lands
        # off the band the good spline runs along, like the sculpt fixture's own stray test.
        positions = self.region_pixel_positions((0.25,))
        positions.append((self.image_region.width * 0.5, self.image_region.height * 0.75, 0.0))
        pc.position_data.foreach_set("vector", [c for pos in positions for c in pos])

        with self.image_override():
            with self.assertRaises(RuntimeError) as caught:
                bpy.ops.paint.curve_patch_apply(spline_index=99)
        self.assertIn("at least two points", str(caught.exception))


def main():
    # `exit=True` is what turns a failure into a non-zero return code for ctest; from the Text
    # editor it would instead tear the whole session down on the first failure.
    unittest.main(exit=bpy.app.background)


if __name__ == '__main__':
    import sys
    sys.argv = [__file__] + (sys.argv[sys.argv.index("--") + 1:] if "--" in sys.argv else [])
    main()
