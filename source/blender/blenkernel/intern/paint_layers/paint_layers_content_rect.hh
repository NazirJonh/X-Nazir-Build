/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * The geometry rules a Curve Patch content rectangle has to satisfy, shared by the stage-A setter
 * and the multi-region validator: one predicate apiece, so the A facade cannot record a rectangle
 * the region reader would refuse (or vice versa). The rules are about the rectangle alone; neither
 * the payload nor the maps are inspected here.
 */

#pragma once

#include <cmath>

namespace blender {

/** Slack for UV rectangles that are meant to sit exactly on [0,1] or on a shared edge. */
constexpr float PAINT_LAYERS_CONTENT_RECT_EPSILON = 1e-5f;

/** Whether \a rect is finite and has a positive area. A null rectangle is refused. */
inline bool paint_layers_content_rect_has_area(const float rect[4])
{
  if (rect == nullptr) {
    return false;
  }
  for (int i = 0; i < 4; i++) {
    if (!std::isfinite(rect[i])) {
      return false;
    }
  }
  return rect[2] > rect[0] && rect[3] > rect[1];
}

/** Whether \a rect has a positive area and lies inside the unit square, within the shared slack.
 */
inline bool paint_layers_content_rect_in_unit_square(const float rect[4])
{
  if (!paint_layers_content_rect_has_area(rect)) {
    return false;
  }
  return rect[0] >= -PAINT_LAYERS_CONTENT_RECT_EPSILON &&
         rect[1] >= -PAINT_LAYERS_CONTENT_RECT_EPSILON &&
         rect[2] <= 1.0f + PAINT_LAYERS_CONTENT_RECT_EPSILON &&
         rect[3] <= 1.0f + PAINT_LAYERS_CONTENT_RECT_EPSILON;
}

}  // namespace blender
