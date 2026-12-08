# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

"""
./blender.bin --background --factory-startup --python tests/python/bl_appdir_test.py

Paths of user directories must not depend on which version directory was looked up before.
A build can have its own version directory next to the stock one (for example `5.2_XBLEND`
beside `5.2`), and the two must stay distinct no matter the query order.
"""

import unittest

import bpy


def _version(major, minor):
    return {'major': major, 'minor': minor}


class UserPathTest(unittest.TestCase):
    def test_stock_lookup_does_not_change_user_path(self) -> None:
        """Looking up stock directories must not redirect later user-directory lookups."""
        user_path = bpy.utils.resource_path('USER')
        major, minor = bpy.app.version[:2]

        # Query older versions too: they used to shift the cache to another version.
        bpy.utils.resource_path('USER', **_version(major, minor - 1), stock=True)
        bpy.utils.resource_path('USER', **_version(major, minor), stock=True)

        self.assertEqual(bpy.utils.resource_path('USER'), user_path)

    def test_stock_and_user_paths_are_stable(self) -> None:
        """Every lookup returns the same path for the same arguments, in any order."""
        major, minor = bpy.app.version[:2]
        stock_first = bpy.utils.resource_path('USER', **_version(major, minor), stock=True)
        user_after_stock = bpy.utils.resource_path('USER')
        stock_again = bpy.utils.resource_path('USER', **_version(major, minor), stock=True)
        user_again = bpy.utils.resource_path('USER')

        self.assertEqual(stock_again, stock_first)
        self.assertEqual(user_again, user_after_stock)


if __name__ == "__main__":
    unittest.main(argv=[__file__])
