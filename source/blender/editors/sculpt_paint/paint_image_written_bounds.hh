/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/** \file
 * \ingroup editors
 *
 * The union of the pixels a paint writer actually stored, in the exclusive convention of the
 * partial-update log: #WrittenBounds::as_exclusive_rcti gives `[xmin, xmax) x [ymin, ymax)`,
 * ready for #BKE_image_partial_update_mark_region and for an undo-tile capture. Every pixel writer
 * accumulates into one of these -- per thread where the write is parallel -- and merges it with
 * #WrittenBounds::merge, so no caller converts an inclusive min/max by hand and no mark can be one
 * texel short of what the blend stored.
 */

#include <algorithm>

#include "BLI_map.hh"
#include "BLI_rect.h"
#include "BLI_utildefines.h"
#include "BLI_vector.hh"

namespace blender::ed::sculpt_paint {

/** A union of written texels, empty until the first #add, in the log's exclusive convention. */
struct WrittenBounds {
  bool empty = true;
  /** `[xmin, xmax) x [ymin, ymax)`, meaningful only while #empty is false. */
  int xmin = 0, xmax = 0, ymin = 0, ymax = 0;

  /** Add the single texel `(x, y)` to the union. */
  void add(const int x, const int y)
  {
    if (empty) {
      xmin = x;
      xmax = x + 1;
      ymin = y;
      ymax = y + 1;
      empty = false;
      return;
    }
    xmin = std::min(xmin, x);
    xmax = std::max(xmax, x + 1);
    ymin = std::min(ymin, y);
    ymax = std::max(ymax, y + 1);
  }

  /** Add the horizontal run `[x0, x1)` on row \a y. An empty run changes nothing. */
  void add_span(const int x0, const int x1, const int y)
  {
    if (x1 <= x0) {
      return;
    }
    add(x0, y);
    add(x1 - 1, y);
  }

  /** Fold another union into this one; an empty \a other changes nothing. */
  void merge(const WrittenBounds &other)
  {
    if (other.empty) {
      return;
    }
    if (empty) {
      *this = other;
      return;
    }
    xmin = std::min(xmin, other.xmin);
    xmax = std::max(xmax, other.xmax);
    ymin = std::min(ymin, other.ymin);
    ymax = std::max(ymax, other.ymax);
  }

  bool is_empty() const
  {
    return empty;
  }

  /** The union as the exclusive rectangle the partial-update log and the undo tiles take. */
  rcti as_exclusive_rcti() const
  {
    BLI_assert(!empty);
    return rcti{xmin, xmax, ymin, ymax};
  }
};

/**
 * Append every non-empty bound of \a bounds to \a r_rects as an exclusive pixel rectangle: the
 * shape the content-layout lifecycle consumes (one island source per patch). Empty bounds carry no
 * pixel and are skipped, so a map with a tracked-but-empty patch yields no rectangle.
 */
inline void written_bounds_rects_append(const Map<int, WrittenBounds> &bounds,
                                        Vector<rcti> &r_rects)
{
  for (const WrittenBounds &written : bounds.values()) {
    if (!written.is_empty()) {
      r_rects.append(written.as_exclusive_rcti());
    }
  }
}

/**
 * Add the run of accepted pixels `[first_local, last_local]` of one image row to \a bounds.
 *
 * \a row_start_x is the image x of local 0 and \a abs_y the row's image y. The accepted pixels of
 * a chunk are produced in ascending `local` order, so the span between the first and the last one
 * is exactly the union of every accepted texel: adding the span is equivalent to adding each texel
 * and keeps the loop free of a per-pixel bounds update. An empty run (`last_local < first_local`)
 * changes nothing.
 */
inline void add_accepted_run(WrittenBounds &bounds,
                             const int row_start_x,
                             const int abs_y,
                             const int first_local,
                             const int last_local)
{
  if (last_local < first_local) {
    return;
  }
  bounds.add_span(row_start_x + first_local, row_start_x + last_local + 1, abs_y);
}

/**
 * Add the run of accepted pixels `[first_local, last_local]` of one image row to both the overall
 * union \a all and the union of patch \a patch_key, creating that patch's entry on first write.
 *
 * The crop lifecycle needs the islands of written pixels, not only their union: a row belongs to
 * exactly one patch, so it is written to that patch's accumulator beside the overall one. Keying is
 * the caller's decision (a stable source identity), because the accumulators only fold rectangles.
 */
inline void add_accepted_run_to_patch(WrittenBounds &all,
                                      Map<int, WrittenBounds> &per_patch,
                                      const int patch_key,
                                      const int row_start_x,
                                      const int abs_y,
                                      const int first_local,
                                      const int last_local)
{
  if (last_local < first_local) {
    return;
  }
  add_accepted_run(all, row_start_x, abs_y, first_local, last_local);
  add_accepted_run(
      per_patch.lookup_or_add_default(patch_key), row_start_x, abs_y, first_local, last_local);
}

/**
 * Add the run a pixel-copy group writes to \a bounds.
 *
 * `copy_pixels` applies one delta before each write, so the texels a group stores are
 * `[start_x + 1, start_x + num_deltas + 1)` on row \a y: one texel past its destination start,
 * spanning \a num_deltas texels. The seam-bleed fold that records them is the only reader; keeping
 * the shift here pins the convention with a test instead of with a comment at the call site.
 */
inline void add_copy_group_run(WrittenBounds &bounds,
                               const int start_x,
                               const int num_deltas,
                               const int y)
{
  if (num_deltas <= 0) {
    return;
  }
  bounds.add_span(start_x + 1, start_x + num_deltas + 1, y);
}

}  // namespace blender::ed::sculpt_paint
