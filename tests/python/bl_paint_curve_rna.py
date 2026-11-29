# SPDX-FileCopyrightText: 2026 Nazir Galimov
#
# SPDX-License-Identifier: GPL-2.0-or-later

# ./blender.bin --background --python tests/python/bl_paint_curve_rna.py -- --verbose

import unittest

import bpy


class PaintCurveRNATest(unittest.TestCase):
    """Python access to a #PaintCurve's control points, splines and attributes."""

    def setUp(self):
        self.pc = bpy.data.paint_curves.new("TestCurve")

    def tearDown(self):
        try:
            bpy.data.paint_curves.remove(self.pc)
        except (ReferenceError, RuntimeError):
            pass

    def test_new_curve_is_empty(self):
        self.assertEqual(0, len(self.pc.points))
        self.assertEqual(0, len(self.pc.curves))

    def test_add_point_reports_index_and_grows_collections(self):
        self.assertEqual(0, self.pc.add_point((0.0, 0.0, 0.0)))
        self.assertEqual(1, self.pc.add_point((1.0, 0.0, 0.0)))
        self.assertEqual(2, self.pc.add_point((2.0, 1.0, 0.0)))
        self.assertEqual(3, len(self.pc.points))
        self.assertEqual(1, len(self.pc.curves))
        self.assertEqual(3, self.pc.curves[0].points_length)
        self.assertEqual(0, self.pc.curves[0].first_point_index)

    def test_points_keep_the_order_they_were_added_in(self):
        self.pc.add_point((0.0, 0.0, 0.0))
        self.pc.add_point((1.0, 0.0, 0.0))
        self.assertAlmostEqual(0.0, self.pc.points[0].position[0])
        self.assertAlmostEqual(1.0, self.pc.points[1].position[0])

    def test_radius_default_is_one_not_the_hair_default(self):
        # `bke::CurvesGeometry::radius()` falls back to 0.01 with no attribute, which would make a
        # Curve Patch ribbon a hundred times narrower than intended.
        self.pc.add_point((0.0, 0.0, 0.0))
        self.assertAlmostEqual(1.0, self.pc.points[0].radius)

    def test_radius_is_writable(self):
        self.pc.add_point((0.0, 0.0, 0.0), radius=0.25)
        self.assertAlmostEqual(0.25, self.pc.points[0].radius)
        self.pc.points[0].radius = 2.0
        self.assertAlmostEqual(2.0, self.pc.points[0].radius)

    def test_position_is_writable(self):
        self.pc.add_point((0.0, 0.0, 0.0))
        self.pc.add_point((1.0, 0.0, 0.0))
        self.pc.points[0].position = (0.0, 2.0, 0.0)
        self.assertAlmostEqual(2.0, self.pc.points[0].position[1])

    def test_moving_a_point_carries_its_bezier_handles(self):
        # Handle positions are absolute. Left behind at the old location they would bend the curve
        # around a point that is no longer there, and every consumer -- the Curve Patch ribbon above
        # all -- would follow the stale shape.
        self.pc.add_point((0.0, 0.0, 0.0))
        self.pc.add_point((1.0, 0.0, 0.0))
        self.pc.add_point((2.0, 0.0, 0.0))
        self.pc.points[1].position = (1.0, 5.0, 0.0)

        def distance_squared(a, b):
            return sum((a[i] - b[i]) ** 2 for i in range(3))

        handle = tuple(self.pc.attributes["handle_right"].data[1].vector)
        # The handle followed the point rather than staying at the old location.
        self.assertLess(
            distance_squared(handle, (1.0, 5.0, 0.0)),
            distance_squared(handle, (1.0, 0.0, 0.0)),
        )

    def test_added_points_get_auto_handles_off_the_point(self):
        # A handle left sitting on its own control point makes the segment straight, so a curve
        # built from a script would be a polyline no matter where its points are.
        self.pc.add_point((0.0, 0.0, 0.0))
        self.pc.add_point((1.0, 1.0, 0.0))
        self.pc.add_point((2.0, 0.0, 0.0))
        handle = tuple(self.pc.attributes["handle_right"].data[1].vector)
        point = tuple(self.pc.points[1].position)
        self.assertNotAlmostEqual(0.0, sum((handle[i] - point[i]) ** 2 for i in range(3)))

    def test_attributes_expose_the_geometry(self):
        self.pc.add_point((0.0, 0.0, 0.0))
        self.assertIn("position", self.pc.attributes)
        self.pc.attributes.new("weight", 'FLOAT', 'POINT')
        self.assertEqual(1, len(self.pc.attributes["weight"].data))
        self.pc.attributes["weight"].data[0].value = 0.5
        self.assertAlmostEqual(0.5, self.pc.attributes["weight"].data[0].value)

    def test_positions_cannot_be_removed(self):
        self.pc.add_point((0.0, 0.0, 0.0))
        with self.assertRaises(RuntimeError):
            self.pc.attributes.remove(self.pc.attributes["position"])

    def test_active_curve_is_clamped_to_the_spline_count(self):
        self.pc.add_point((0.0, 0.0, 0.0))
        self.pc.active_curve = 9999
        self.assertEqual(0, self.pc.active_curve)

    def test_clear_empties_the_curve(self):
        self.pc.add_point((0.0, 0.0, 0.0))
        self.pc.add_point((1.0, 0.0, 0.0))
        self.pc.clear()
        self.assertEqual(0, len(self.pc.points))
        self.assertEqual(0, len(self.pc.curves))

    def test_points_set_builds_the_whole_curve(self):
        self.pc.points_set((0.0, 0.0, 0.0, 1.0, 1.0, 0.0, 2.0, 0.0, 0.0))
        self.assertEqual(3, len(self.pc.points))
        self.assertEqual(1, len(self.pc.curves))
        self.assertAlmostEqual(1.0, self.pc.points[1].position[0])
        self.assertAlmostEqual(1.0, self.pc.points[1].position[1])

    def test_points_set_defaults_the_radius_to_one(self):
        # Not 0.01: `bke::CurvesGeometry::radius()`'s hair default would make the ribbon a hundred
        # times narrower than intended.
        self.pc.points_set((0.0, 0.0, 0.0, 1.0, 0.0, 0.0))
        for point in self.pc.points:
            self.assertAlmostEqual(1.0, point.radius)

    def test_points_set_takes_a_radius_per_point(self):
        self.pc.points_set((0.0, 0.0, 0.0, 1.0, 0.0, 0.0), radii=(0.25, 0.75))
        self.assertAlmostEqual(0.25, self.pc.points[0].radius)
        self.assertAlmostEqual(0.75, self.pc.points[1].radius)

    def test_points_set_can_close_the_spline(self):
        self.pc.points_set((0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 1.0, 1.0, 0.0), cyclic=True)
        self.assertTrue(self.pc.attributes["cyclic"].data[0].value)

    def test_points_set_rejects_a_mismatched_radius_count(self):
        # Refusing beats filling the gap with a default: a caller that miscounted would otherwise
        # get a curve whose tail is silently full-width.
        with self.assertRaises(RuntimeError):
            self.pc.points_set((0.0, 0.0, 0.0, 1.0, 0.0, 0.0), radii=(0.5,))

    def test_points_set_replaces_rather_than_appends(self):
        self.pc.add_point((5.0, 5.0, 5.0))
        self.pc.points_set((0.0, 0.0, 0.0, 1.0, 0.0, 0.0))
        self.assertEqual(2, len(self.pc.points))
        self.assertEqual(1, len(self.pc.curves))
        self.assertAlmostEqual(0.0, self.pc.points[0].position[0])

    def test_points_set_gives_auto_handles_off_the_point(self):
        # The one-call recompute has to do what the per-point path does; without it the curve would
        # be a polyline whatever its points say.
        self.pc.points_set((0.0, 0.0, 0.0, 1.0, 1.0, 0.0, 2.0, 0.0, 0.0))
        handle = tuple(self.pc.attributes["handle_right"].data[1].vector)
        point = tuple(self.pc.points[1].position)
        self.assertNotAlmostEqual(0.0, sum((handle[i] - point[i]) ** 2 for i in range(3)))

    def test_point_insert_lands_at_the_index_it_names(self):
        # A mid-curve insert lands on the point's own spline at the index the caller named: the
        # return value is the new point's GLOBAL index -- the same index space add_point() answers
        # in -- and every point at or after it shifts by one.
        self.pc.points_set((0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 2.0, 0.0, 0.0))
        self.assertEqual(1, self.pc.point_insert(1, (0.5, 1.0, 0.0)))
        self.assertEqual(4, len(self.pc.points))
        self.assertAlmostEqual(0.5, self.pc.points[1].position[0])
        self.assertAlmostEqual(1.0, self.pc.points[1].position[1])
        # The tail shifted by one rather than being overwritten.
        self.assertAlmostEqual(1.0, self.pc.points[2].position[0])
        self.assertAlmostEqual(2.0, self.pc.points[3].position[0])

    def test_point_insert_past_the_end_appends(self):
        # The documented extreme of the same clamp: an index at or past the end appends to the
        # active spline instead of refusing or wrapping.
        self.pc.points_set((0.0, 0.0, 0.0, 1.0, 0.0, 0.0))
        self.assertEqual(2, self.pc.point_insert(99, (2.0, 0.0, 0.0)))
        self.assertEqual(3, len(self.pc.points))
        self.assertAlmostEqual(2.0, self.pc.points[2].position[0])

    def test_points_radius_reads_the_paint_curve_default_without_an_attribute(self):
        # Only "position" is a required attribute on a PaintCurve, so RNA can construct the
        # absent-attribute state directly. It reads as the paint-curve default (1.0 = full brush
        # size), NOT CurvesGeometry::radius()'s hair-oriented 0.01 and NOT zero.
        self.pc.points_set((0.0, 0.0, 0.0, 1.0, 0.0, 0.0))
        self.pc.attributes.remove(self.pc.attributes["radius"])
        for i in range(2):
            self.assertAlmostEqual(1.0, self.pc.points[i].radius)

    def test_points_radius_set_materializes_the_paint_curve_default(self):
        # Writing one point's radius on a curve without a radius attribute must not zero the
        # other points: the attribute is materialized with the paint-curve default.
        self.pc.points_set((0.0, 0.0, 0.0, 1.0, 0.0, 0.0))
        self.pc.attributes.remove(self.pc.attributes["radius"])
        self.pc.points[0].radius = 0.5
        self.assertAlmostEqual(0.5, self.pc.points[0].radius)
        self.assertAlmostEqual(1.0, self.pc.points[1].radius)

    def test_point_remove_keeps_a_two_point_curve_intact(self):
        # A curve that cannot give up a point and still describe a stroke is refused, not
        # truncated -- the same floor the interactive Delete enforces.
        self.pc.points_set((0.0, 0.0, 0.0, 1.0, 0.0, 0.0))
        with self.assertRaises(RuntimeError):
            self.pc.point_remove(0)
        self.assertEqual(2, len(self.pc.points))

    def test_point_write_without_a_required_argument_raises_type_error(self):
        self.pc.add_point((0.0, 0.0, 0.0))
        # `position` is PARM_REQUIRED: the RNA call layer refuses before the C wrapper runs.
        with self.assertRaises(TypeError):
            self.pc.point_insert(0)

    def test_point_writes_raise_on_an_out_of_range_index(self):
        # The setters refuse a typo'd index instead of answering a silent False; the getters stay
        # on the "callers may query freely" side of the contract and answer their defaults.
        self.pc.add_point((0.0, 0.0, 0.0))
        with self.assertRaises(RuntimeError):
            self.pc.point_opacity_set(7, 0.5)
        with self.assertRaises(RuntimeError):
            self.pc.point_remove(7)
        self.assertAlmostEqual(1.0, self.pc.point_opacity_get(7))

    def test_position_data_reads_the_same_values_as_points(self):
        self.pc.points_set((0.0, 0.0, 0.0, 1.0, 2.0, 3.0))
        flat = [0.0] * (len(self.pc.points) * 3)
        self.pc.position_data.foreach_get("vector", flat)
        self.assertEqual([0.0, 0.0, 0.0, 1.0, 2.0, 3.0], flat)

    def test_position_data_writes_and_recomputes_handles_once(self):
        # The batch counterpart of `points[i].position`: `pyrna` runs the collection's update at the
        # end of a `foreach_set` rather than per element, so N points cost one handle recompute
        # instead of N.
        self.pc.points_set((0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 2.0, 0.0, 0.0))
        self.pc.position_data.foreach_set("vector", [0.0, 0.0, 0.0, 1.0, 5.0, 0.0, 2.0, 0.0, 0.0])
        self.assertAlmostEqual(5.0, self.pc.points[1].position[1])

        handle = tuple(self.pc.attributes["handle_right"].data[1].vector)
        point = tuple(self.pc.points[1].position)
        # An AUTO handle derived from the new neighbours, not one left at the old shape.
        self.assertNotAlmostEqual(0.0, sum((handle[i] - point[i]) ** 2 for i in range(3)))
        self.assertAlmostEqual(5.0, handle[1], places=3)

    def test_rna_edits_are_covered_by_the_global_undo(self):
        # Deliberately NOT a paint-curve undo step: RNA property writes do not push undo in Blender,
        # and a `PaintCurve` is an ID the memfile undo already covers. Guards that the write is
        # reversible at all, which is what a user actually needs.
        name = self.pc.name
        self.pc.points_set((0.0, 0.0, 0.0, 1.0, 0.0, 0.0))
        bpy.ops.ed.undo_push()

        self.pc.position_data.foreach_set("vector", [0.0, 0.0, 0.0, 1.0, 9.0, 0.0])
        self.assertAlmostEqual(9.0, self.pc.points[1].position[1])
        bpy.ops.ed.undo_push()
        bpy.ops.ed.undo()

        # A memfile undo reallocates every ID, so the curve has to be looked up again by name.
        self.pc = bpy.data.paint_curves[name]
        self.assertAlmostEqual(0.0, self.pc.points[1].position[1])

    def test_hair_curves_position_data_still_works(self):
        # `position_data` is shared with `Curves` down to the callbacks; only the update differs.
        curves = bpy.data.hair_curves.new("TestHairPositions")
        try:
            curves.add_curves((2,))
            curves.position_data.foreach_set("vector", [0.0, 0.0, 0.0, 1.0, 2.0, 3.0])
            flat = [0.0] * 6
            curves.position_data.foreach_get("vector", flat)
            self.assertEqual([0.0, 0.0, 0.0, 1.0, 2.0, 3.0], flat)
        finally:
            bpy.data.hair_curves.remove(curves)

    def test_hair_curves_still_work(self):
        # The point and spline RNA structs are shared with `Curves`; this is the regression guard
        # for that generalization.
        curves = bpy.data.hair_curves.new("TestHair")
        try:
            self.assertEqual(0, len(curves.points))
            self.assertEqual(0, len(curves.curves))
            self.assertIn("position", curves.attributes)
        finally:
            bpy.data.hair_curves.remove(curves)


class CurvePatchResultTest(unittest.TestCase):
    """Reading a Curve Patch back out as geometry, without stamping anything."""

    # `Paint.brush` is read-only (brushes are assets), so this operator is the only way to put a
    # known brush in the active slot.
    DRAW_BRUSH_ASSET = 'brushes/essentials_brushes-mesh_sculpt.blend/Brush/Draw'

    def setUp(self):
        # `--background` leaves `wmWindowManager::undo_stack` null and mode switching pushes undo
        # steps; see the note in `bl_curve_patch_apply.py`.
        bpy.ops.ed.undo_push()

        bpy.ops.mesh.primitive_grid_add(x_subdivisions=16, y_subdivisions=16, size=4.0)
        self.target = bpy.context.view_layer.objects.active

        bpy.ops.object.mode_set(mode='SCULPT')
        self.assertEqual(
            {'FINISHED'},
            bpy.ops.brush.asset_activate(
                asset_library_type='ESSENTIALS',
                relative_asset_identifier=self.DRAW_BRUSH_ASSET,
            ),
        )
        self.brush = bpy.context.tool_settings.sculpt.brush
        # Properties of a shared brush ASSET, not of this fixture: restored in tearDown so one test
        # cannot leak a Curve Patch setting into the next.
        self.stamp_mode_orig = self.brush.curve_patch.stamp_mode
        self.stamp_texture_source_orig = self.brush.curve_patch.stamp_texture_source
        self.texture_slot_num_orig = len(self.brush.curve_patch.texture_slots)

        self.pc = bpy.data.paint_curves.new("ResultCurve")
        for x in (-1.0, 0.0, 1.0):
            self.pc.add_point((x, 0.0, 0.0))

    def tearDown(self):
        try:
            self.brush.curve_patch.stamp_mode = self.stamp_mode_orig
            self.brush.curve_patch.stamp_texture_source = self.stamp_texture_source_orig
            # Only the slots a test added, so a brush that shipped with its own keeps them.
            slots = self.brush.curve_patch.texture_slots
            while len(slots) > self.texture_slot_num_orig:
                slots.remove(slots[-1])
        except (ReferenceError, AttributeError):
            pass
        if bpy.context.view_layer.objects.active is not None:
            if bpy.context.view_layer.objects.active.mode != 'OBJECT':
                bpy.ops.object.mode_set(mode='OBJECT')

    def test_to_mesh_builds_a_ribbon_with_uvs(self):
        mesh = self.pc.curve_patch_to_mesh(self.brush)
        self.assertIsNotNone(mesh)
        self.assertGreater(len(mesh.vertices), 0)
        self.assertGreater(len(mesh.polygons), 0)
        self.assertIn("UVMap", mesh.uv_layers)
        self.assertEqual(len(mesh.loops), len(mesh.uv_layers["UVMap"].data))

    def test_to_mesh_of_a_single_point_curve_is_none(self):
        pc = bpy.data.paint_curves.new("Degenerate")
        pc.add_point((0.0, 0.0, 0.0))
        self.assertIsNone(pc.curve_patch_to_mesh(self.brush))
        bpy.data.paint_curves.remove(pc)

    def test_stamps_are_none_in_ribbon_mode(self):
        self.brush.curve_patch.stamp_mode = 'RIBBON'
        self.assertIsNone(self.pc.curve_patch_stamps(self.brush))

    def test_stamp_layout_defaults_to_fill_and_writes(self):
        # Old files read back as FILL without versioning because the DNA default is 0.
        cp = self.brush.curve_patch
        self.assertEqual(cp.stamp_layout, 'FILL')
        self.assertFalse(cp.show_point_radius_handles)
        self.assertFalse(cp.show_point_strength_handles)
        try:
            cp.stamp_layout = 'POINTS'
            self.assertEqual(cp.stamp_layout, 'POINTS')
            cp.show_point_radius_handles = True
            cp.show_point_strength_handles = True
            self.assertTrue(cp.show_point_radius_handles)
            self.assertTrue(cp.show_point_strength_handles)
        finally:
            cp.stamp_layout = 'FILL'
            cp.show_point_radius_handles = False
            cp.show_point_strength_handles = False

    def test_stamps_carry_their_layout_in_stamps_mode(self):
        self.brush.curve_patch.stamp_mode = 'STAMPS'
        points = self.pc.curve_patch_stamps(self.brush)
        self.assertIsNotNone(points)
        self.assertGreater(len(points.points), 0)
        for name in ("radius", "rotation", "strength", "texture_index"):
            self.assertIn(name, points.attributes)
        # SINGLE texture source: every stamp samples the brush's own texture.
        self.assertEqual(-1, points.attributes["texture_index"].data[0].value)

    def test_points_layout_puts_a_stamp_on_every_control_point(self):
        # The fixture curve holds three points a unit apart on X; the POINTS layout centers one
        # stamp on each of them, so the layout ignores Spacing entirely.
        cp = self.brush.curve_patch
        cp.stamp_mode = 'STAMPS'
        try:
            cp.stamp_layout = 'POINTS'
            points = self.pc.curve_patch_stamps(self.brush)
            self.assertIsNotNone(points)
            self.assertEqual(3, len(points.points))
            self.assertEqual(3, len(points.attributes["strength"].data))
            # Nothing randomizes by default and every control radius is 1.0, so the per-stamp
            # values sit at their identity: strength 1.0 and equal radii.
            for i in range(3):
                self.assertAlmostEqual(
                    1.0, points.attributes["strength"].data[i].value, places=5)
            radii = [points.attributes["radius"].data[i].value for i in range(3)]
            self.assertAlmostEqual(radii[0], radii[1], places=5)
            self.assertAlmostEqual(radii[1], radii[2], places=5)
        finally:
            cp.stamp_layout = 'FILL'

    def test_target_lays_the_ribbon_onto_the_surface(self):
        # The grid sits in Z = 0, and the curve with it, so a plane-built ribbon and a
        # surface-built one differ only by the shrinkwrap -- what is checked is that passing a
        # target is accepted and still produces a ribbon over the same span.
        flat = self.pc.curve_patch_to_mesh(self.brush)
        wrapped = self.pc.curve_patch_to_mesh(self.brush, target=self.target)
        self.assertIsNotNone(wrapped)
        self.assertEqual(len(flat.vertices), len(wrapped.vertices))

    def test_curve_patch_session_is_none_outside_a_patch(self):
        # The live session is what a running modal publishes; nothing is running here, and a script
        # must be able to ask without guarding.
        self.assertIsNone(self.target.curve_patch_session)

    def test_point_image_is_an_image_property(self):
        # Not a Texture: the browser assigns the picked Image directly, and a Texture target would
        # make it wrap-and-retarget the point's shared slot texture.
        prop = bpy.types.BrushCurvePatchSettings.bl_rna.properties["point_image"]
        self.assertIsNotNone(prop.fixed_type)
        self.assertEqual("Image", prop.fixed_type.identifier)

    def test_point_image_reads_none_and_write_is_safe_without_a_session(self):
        # With no live Curve Patch session the hooks answer null / refuse the write; neither must
        # crash a script that touches the property.
        self.assertIsNone(self.brush.curve_patch.point_image)
        image = bpy.data.images.new("PointImageTest", 4, 4)
        try:
            self.brush.curve_patch.point_image = image
            self.assertIsNone(self.brush.curve_patch.point_image)
        finally:
            bpy.data.images.remove(image)

    def test_spline_index_defaults_to_the_active_spline(self):
        # On a single-spline curve every way of naming the spline has to land on the same one.
        default = self.pc.curve_patch_to_mesh(self.brush)
        explicit = self.pc.curve_patch_to_mesh(self.brush, spline_index=0)
        clamped = self.pc.curve_patch_to_mesh(self.brush, spline_index=99)
        try:
            self.assertEqual(len(default.vertices), len(explicit.vertices))
            self.assertEqual(len(default.vertices), len(clamped.vertices))
        finally:
            for mesh in (default, explicit, clamped):
                bpy.data.meshes.remove(mesh)

    def test_radius_survives_the_spline_slice(self):
        # The build reads `radius` off the SLICED spline, not off the paint curve. A slice that
        # dropped the attribute would fall back to a uniform 1.0 and both ribbons would come out
        # the same width -- which is exactly what this asserts does not happen.
        def ribbon_width():
            mesh = self.pc.curve_patch_to_mesh(self.brush)
            try:
                return max(v.co.y for v in mesh.vertices) - min(v.co.y for v in mesh.vertices)
            finally:
                bpy.data.meshes.remove(mesh)

        for point in self.pc.points:
            point.radius = 1.0
        wide = ribbon_width()
        for point in self.pc.points:
            point.radius = 0.25
        narrow = ribbon_width()
        self.assertLess(narrow, wide)

    def test_reading_does_not_modify_the_curve(self):
        before = [tuple(p.position) for p in self.pc.points]
        self.pc.curve_patch_to_mesh(self.brush)
        after = [tuple(p.position) for p in self.pc.points]
        self.assertEqual(before, after)

    def test_use_evaluated_false_follows_the_original_mesh(self):
        # The displace pushes the evaluated surface off Z = 0 while the original stays flat, so the
        # two snapshots the ribbon is shrinkwrapped onto no longer agree.
        #
        # A texture-less Displace moves by strength * 0.5. The core shrinkwrap deliberately only
        # pulls samples within the brush radius (`params.radius`, half the brush's unprojected
        # size -- ~0.07 with the Essentials Draw brush) and leaves anything farther alone rather
        # than snapping the ribbon onto distant geometry. The default strength 1.0 moves the grid
        # by 0.5, which is far outside that reach; keep the displacement well inside it so the
        # evaluated/original snapshots actually differ.
        displace = self.target.modifiers.new("Displace", 'DISPLACE')
        displace.strength = 0.01
        bpy.context.view_layer.update()

        evaluated = self.pc.curve_patch_to_mesh(self.brush, target=self.target)
        original = self.pc.curve_patch_to_mesh(
            self.brush, target=self.target, use_evaluated=False)
        try:
            self.assertIsNotNone(evaluated)
            self.assertIsNotNone(original)
            evaluated_z = [v.co.z for v in evaluated.vertices]
            original_z = [v.co.z for v in original.vertices]
            self.assertNotEqual(evaluated_z, original_z,
                                "use_evaluated made no difference under a Displace modifier")
        finally:
            for mesh in (evaluated, original):
                if mesh is not None:
                    bpy.data.meshes.remove(mesh)

    def test_multi_texture_slots_reach_the_stamp_layout(self):
        # The weight table is resolved from the brush's slot list and handed to the core build. Read
        # back without it, every stamp reports -1 ("the brush's own texture"); the slots need no
        # actual texture for that, since only the weights decide which index a stamp draws.
        #
        # Sampled over several reads rather than one: the stamp seed is rolled fresh on every call
        # and a short curve lays out few stamps, so one read can legitimately draw the same slot
        # throughout. A lost weight table shows up in EVERY read, which is what this separates.
        self.brush.curve_patch.stamp_mode = 'STAMPS'
        self.brush.curve_patch.stamp_texture_source = 'MULTI'
        for _ in range(2):
            self.brush.curve_patch.texture_slots.new()

        indices = set()
        for _ in range(12):
            points = self.pc.curve_patch_stamps(self.brush)
            self.assertIsNotNone(points)
            try:
                indices.update(p.value for p in points.attributes["texture_index"].data)
            finally:
                bpy.data.pointclouds.remove(points)
            if len(indices) > 1:
                break

        self.assertNotIn(-1, indices, "the stamps fell back to the brush's own texture")
        self.assertGreater(len(indices), 1,
                           "every stamp drew the same slot: the weight table was lost")


def main():
    import sys
    argv = [__file__] + (sys.argv[sys.argv.index("--") + 1:] if "--" in sys.argv else [])
    unittest.main(argv=argv)


if __name__ == "__main__":
    main()
