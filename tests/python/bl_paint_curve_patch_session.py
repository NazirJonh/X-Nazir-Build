# SPDX-FileCopyrightText: 2026 Nazir Galimov
#
# SPDX-License-Identifier: Apache-2.0

# ./blender.bin --background --python tests/python/bl_paint_curve_patch_session.py -- --verbose
#
# The live Curve Patch session this file tests only exists while a modal Curve Patch edit runs, and
# `--background` cannot produce one: the session is published by an anchor stroke drawn in the 3D
# viewport (`ob.runtime->sculpt_session->curve_patch_session`), which needs a window, a view and an
# event loop. Under ctest -- which runs `--background` -- every test below therefore reports a
# SKIP, not a pass: the skip message says what a manual run needs.
#
# GUI run: start Blender normally, open this file in the Text editor and press Run Script. With no
# live session the script prepares a sculptable mesh and waits for one; draw an anchor stroke with
# a Curve Patch brush in the 3D viewport and the tests start by themselves. With a session already
# running they start immediately. The test suite consumes the session at the end (the stale-handle
# test discards it), so use a scratch scene. Running the file again after drawing a stroke also
# works -- the wait is only a convenience.

__all__ = (
    "main",
)

import unittest

import bpy


def active_object_get():
    """`bpy.context.active_object` is a screen-context member and is absent in `--background`."""
    return bpy.context.view_layer.objects.active


def active_object_set(ob):
    bpy.context.view_layer.objects.active = ob


def live_session_find():
    """The object publishing a live Curve Patch session, or `(None, None)` when none runs.

    The active object is asked first -- that is where a session drawn in the viewport sits -- then
    the rest of the scene, so a secondary target does not hide the session. Reading the published
    pointer needs no guarding: `ob.curve_patch_session` answers None when nothing runs, and the
    stale-handle getters answer their null-ish defaults without dereferencing.
    """
    ob = active_object_get()
    candidates = ([ob] if ob is not None else []) + [
        other for other in bpy.context.scene.objects if other is not ob
    ]
    for candidate in candidates:
        session = candidate.curve_patch_session
        # A live patch always holds at least the two points a stroke needs; a count of zero is
        # what a dead session answers, and is not editable through the RNA surface anyway.
        if session is not None and session.point_count > 0:
            return candidate, session
    return None, None


def live_session_or_skip(test):
    """Find the live session a manual run provides, or skip with the instructions for one."""
    ob, session = live_session_find()
    if session is None:
        test.skipTest(
            "no live Curve Patch session: this needs a windowed Blender in Sculpt Mode with a "
            "Curve Patch anchor stroke drawn (session up), running this file from the Text editor "
            "-- the ctest run is `--background` and cannot open a modal session"
        )
    return ob, session


class LiveCurvePatchSessionTest(unittest.TestCase):
    """Point mutation of the ACTIVE patch through the published session pointer.

    Every assertion reads back through `session.positions`, the one RNA surface that observes the
    session's own storage. The patch drawn for a manual run is left as it was found: each test
    restores what it moved, and `tearDown` re-writes the snapshot when the point count still
    matches (a test that changed the topology restores it itself).
    """

    def setUp(self):
        self.ob, self.session = live_session_or_skip(self)
        # The state every test restores: one flat XYZ triple per point, in the patch's storage
        # order. `point_count` and `positions` are read from the same live handle.
        self.point_count_orig = self.session.point_count
        self.positions_orig = [tuple(p.vector) for p in self.session.positions]
        self.positions_orig_flat = [c for pos in self.positions_orig for c in pos]

    def tearDown(self):
        ob = getattr(self, "ob", None)
        session = getattr(self, "session", None)
        if session is None or ob is None:
            return
        # Re-resolve: the handle a finished session left behind would refuse the restore, and the
        # refusal must not mask the assertion that actually failed.
        session_now = ob.curve_patch_session
        if session_now is None:
            return
        if session_now.point_count == self.point_count_orig:
            session_now.points_set(self.positions_orig_flat)
        try:
            active_object_set(ob)
        except (ReferenceError, RuntimeError):
            pass

    def test_point_set_moves_the_point(self):
        # Position AND radius are required arguments; the move lands in the session's own storage,
        # which `positions` reads straight from the patch.
        old = self.positions_orig[0]
        new = (old[0] + 0.25, old[1], old[2])
        self.assertTrue(self.session.point_set(0, position=new, radius=1.0))
        self.assertAlmostEqual(new[0], self.session.positions[0].vector[0])
        self.assertAlmostEqual(new[1], self.session.positions[0].vector[1])

    def test_point_set_rejects_an_out_of_range_index(self):
        with self.assertRaises(RuntimeError):
            self.session.point_set(99999, position=(0.0, 0.0, 0.0), radius=1.0)
        self.assertEqual(
            self.positions_orig_flat,
            [c for pos in self.session.positions for c in pos.vector],
            "a refused edit must not move anything",
        )

    def test_point_insert_returns_the_new_index_and_grows_the_curve(self):
        before = self.session.point_count
        new = (0.125, 0.25, 0.375)
        index = self.session.point_insert(1, position=new, radius=0.5)
        self.assertEqual(1, index)
        self.assertEqual(before + 1, self.session.point_count)
        self.assertAlmostEqual(new[0], self.session.positions[1].vector[0])
        self.assertAlmostEqual(new[1], self.session.positions[1].vector[1])
        self.assertAlmostEqual(new[2], self.session.positions[1].vector[2])
        # Restored here rather than in tearDown: the removal needs the grown curve (a patch keeps
        # at least two points), which only exists inside this test.
        self.assertTrue(self.session.point_remove(1))
        self.assertEqual(before, self.session.point_count)

    def test_point_remove_shrinks_the_curve(self):
        count = self.session.point_count
        if count < 3:
            # A two-point patch cannot give up a point; grow it first, exactly as a user would,
            # then take the grown point back out so the fixture's original points all survive.
            self.session.point_insert(count, position=(0.5, 0.5, 0.5), radius=1.0)
            self.assertTrue(self.session.point_remove(count))
            self.assertEqual(self.point_count_orig, self.session.point_count)
            return
        removed = tuple(self.session.positions[count - 1].vector)
        self.assertTrue(self.session.point_remove(count - 1))
        self.assertEqual(count - 1, self.session.point_count)
        # Grown back onto the same global index: an index past the end appends, which for the last
        # point is the same slot it was removed from.
        self.assertEqual(count - 1, self.session.point_insert(count - 1, position=removed,
                                                              radius=1.0))
        self.assertEqual(count, self.session.point_count)

    def test_points_set_rewrites_every_point_in_one_call(self):
        # The batch counterpart of point_set: ONE call covers the whole patch, one re-stamp and
        # one session undo step for all of it.
        count = self.session.point_count
        new_flat = []
        for i, pos in enumerate(self.positions_orig):
            new_flat += [pos[0], pos[1] + 0.125 * (i + 1), pos[2]]
        self.assertTrue(self.session.points_set(new_flat))
        self.assertEqual(count, self.session.point_count)
        for i in range(count):
            self.assertAlmostEqual(new_flat[3 * i], self.session.positions[i].vector[0])
            self.assertAlmostEqual(new_flat[3 * i + 1], self.session.positions[i].vector[1])

    def test_points_set_rejects_a_mismatched_position_count(self):
        with self.assertRaises(RuntimeError):
            self.session.points_set(self.positions_orig_flat + [0.0, 0.0, 0.0])
        self.assertEqual(
            self.positions_orig_flat,
            [c for pos in self.session.positions for c in pos.vector],
            "a refused batch must not move anything",
        )

    def test_record_undo_false_runs_without_an_undo_step(self):
        # The session undo stack is not exposed to Python, so what is asserted is that the edit
        # lands and the call completes: the flag's failure mode is a crash or an unrecorded step,
        # not an exception. `restamp` stays default -- the change must still reach the surface.
        old = self.positions_orig[0]
        new = (old[0], old[1] + 0.25, old[2])
        self.assertTrue(self.session.point_set(0, position=new, radius=1.0, record_undo=False))
        self.assertAlmostEqual(new[1], self.session.positions[0].vector[1])


class StaleCurvePatchSessionTest(unittest.TestCase):
    """A session handle held across the session's end.

    The live session is ended from the test itself -- `SCULPT_OT_curve_patch_edit_confirm` with
    `action='DISCARD'`, the same programmatic route the interrupted-session dialog takes -- so the
    handle this class holds outlives the session it names. The DISCARD drops the patch without
    committing anything, which is what a test wants; the manual session this consumes is the price
    of testing a stale pointer at all.
    """

    # Class-level, not per-test: the first method to run ends the one live session, and the
    # session cannot be re-created from a script. Both methods exercise the SAME stale handle.
    stale = None
    stale_ob = None

    def setUp(self):
        cls = type(self)
        if cls.stale is None:
            ob, session = live_session_or_skip(self)
            active_object_set(ob)
            cls.stale_ob = ob
            cls.stale = session
            self.assertEqual(
                {'FINISHED'},
                bpy.ops.sculpt.curve_patch_edit_confirm(action='DISCARD'),
                "discarding the live patch is what ends the session",
            )
        self.session = cls.stale
        self.ob = cls.stale_ob

    def test_a_stale_handle_refuses_every_mutation(self):
        # Every mutating method shares one gate: a dead or missing session is refused with the
        # same report, since the stale pointer names freed memory and must not be dereferenced.
        with self.assertRaises(RuntimeError) as caught:
            self.session.point_set(0, position=(0.0, 0.0, 0.0), radius=1.0)
        self.assertIn("session ended", str(caught.exception))

        with self.assertRaises(RuntimeError) as caught:
            self.session.point_insert(0, position=(0.0, 0.0, 0.0), radius=1.0)
        self.assertIn("session ended", str(caught.exception))

        with self.assertRaises(RuntimeError) as caught:
            self.session.point_remove(0)
        self.assertIn("session ended", str(caught.exception))

        with self.assertRaises(RuntimeError) as caught:
            self.session.points_set((0.0, 0.0, 0.0, 1.0, 0.0, 0.0))
        self.assertIn("session ended", str(caught.exception))

    def test_a_stale_handle_answers_null_ish_values(self):
        # The reads take the same gate and answer the value a null session would -- the same
        # contract `ob.curve_patch_session` has for "no session at all".
        self.assertEqual(0, self.session.point_count)
        self.assertEqual(-1, self.session.active_point)
        self.assertFalse(self.session.is_cyclic)
        self.assertAlmostEqual(0.0, self.session.radius)
        self.assertEqual(0, len(self.session.positions))
        # And the owner publishes nothing anymore.
        self.assertIsNone(self.ob.curve_patch_session)


def run_suite():
    """Run both test classes and report the result without exiting Blender."""
    loader = unittest.TestLoader()
    suite = unittest.TestSuite(
        (
            loader.loadTestsFromTestCase(LiveCurvePatchSessionTest),
            loader.loadTestsFromTestCase(StaleCurvePatchSessionTest),
        )
    )
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    return result.wasSuccessful()


def gui_prepare_scene():
    """Make it easy to draw the anchor stroke: a mesh in Sculpt Mode with the Draw brush.

    Everything here is best-effort: a context the Text editor cannot provide (a 3D viewport for
    the primitive operators) only means the user sets the scene up by hand, exactly as before.
    """
    try:
        ob = active_object_get()
        if ob is None or ob.type != 'MESH':
            bpy.ops.mesh.primitive_grid_add(x_subdivisions=16, y_subdivisions=16, size=4.0)
            ob = active_object_get()
        if ob is not None:
            active_object_set(ob)
            if bpy.context.mode != 'SCULPT':
                bpy.ops.object.mode_set(mode='SCULPT')
            activated = bpy.ops.brush.asset_activate(
                asset_library_type='ESSENTIALS',
                relative_asset_identifier='brushes/essentials_brushes-mesh_sculpt.blend/Brush/Draw',
            )
            if activated != {'FINISHED'}:
                print(
                    "Curve Patch GUI check: the Draw brush could not be activated automatically "
                    "(asset library still loading?). Pick a Curve Patch-capable brush in the "
                    "viewport header, then draw the anchor stroke."
                )
    except (RuntimeError, AttributeError) as ex:
        print(f"Curve Patch GUI check: automatic scene setup was refused ({ex}); set it up by hand.")


def gui_wait_for_session():
    """`bpy.app.timers` callback: start the suite once an anchor stroke publishes a session."""
    _ob, session = live_session_find()
    if session is None:
        return 0.5
    print("Curve Patch GUI check: live session found, running tests.")
    run_suite()
    # Returning None unregisters this timer.
    return None


def main_gui():
    """Interactive runner: existing session -> run now, otherwise prepare and wait for one."""
    _ob, session = live_session_find()
    if session is not None:
        run_suite()
        return
    print("Curve Patch GUI check: no live session yet.")
    gui_prepare_scene()
    print(
        "Draw an anchor stroke in the 3D viewport with a Curve Patch brush; "
        "the tests start automatically when the session appears. "
        "The stale-handle test discards the session at the end."
    )
    bpy.app.timers.register(gui_wait_for_session, first_interval=0.5)


def main():
    if not bpy.app.background:
        main_gui()
        return
    # `exit=True` is what turns a failure into a non-zero return code for ctest; from the Text
    # editor it would instead tear the whole session down on the first failure.
    unittest.main(exit=True)


if __name__ == '__main__':
    import sys
    sys.argv = [__file__] + (sys.argv[sys.argv.index("--") + 1:] if "--" in sys.argv else [])
    main()
