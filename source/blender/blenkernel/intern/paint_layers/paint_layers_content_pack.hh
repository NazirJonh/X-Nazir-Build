/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * Building the multi-rect content layout of a Curve Patch row from the pixels that were actually
 * written: which patches belong to one independent island, how the islands are packed into one
 * atlas, and whether the atlas, the stage-A union rectangle or the full map is the smaller store.
 *
 * The whole module is pure geometry: it takes pixel rectangles and returns pixel rectangles. It
 * never reads or writes an image and never touches a payload, so the lifecycle can decide what to
 * record from the result and the tests can check the packing on plain integers.
 *
 * Three rules matter for correctness:
 * - Patches whose bounds intersect (after the caller's seam margin) are one island: a bounding-box
 *   overlap is the conservative proof that their pixels may blend, so they must share a region.
 * - Rounding an island up to 64 px can make two neighbours overlap even though their content does
 *   not, so the rounded rects are merged again until none intersects. Touching edges are allowed.
 * - The atlas is only chosen when it is strictly smaller than both the stage-A union rectangle and
 *   the full map: stage C must never cost more memory than stage A already did.
 */

#pragma once

#include "BLI_math_vector_types.hh"
#include "BLI_span.hh"
#include "BLI_vector.hh"

#include "DNA_vec_types.h"

namespace blender {

struct PaintLayerContentRegions;
struct PaintLayerContentBuildInfo;

namespace bke::paint_layers::content_atlas {

/** The transparent gap kept between packed islands, in pixels. Compensates bilinear filtering and
 * mip generation reaching over a storage edge; the padding stays in the atlas and is never read.
 */
inline constexpr int GUTTER = 4;

/**
 * The independent islands of \a patch_px, in the pixels of a map of side \a map_side.
 *
 * Each patch is first expanded by \a margin and clamped to the map. Patches whose expanded bounds
 * intersect (touching edges do not count) are merged transitively into one component, whose union
 * bounds are then rounded up to 64 px, given a minimum side of 64 px and shifted back inside the
 * map exactly like a stage-A crop. The rounded rects are merged again while any two intersect, and
 * the result is capped at #MA_CURVE_PATCH_CONTENT_REGION_MAX by merging the pair with the smallest
 * area increase. The islands come back sorted by `(ymin, xmin)`.
 *
 * An empty or degenerate patch is ignored; a non-positive \a map_side, or no usable patch at all,
 * yields no islands. \a r_island_num, when given, receives the number of islands after the
 * post-rounding merge and *before* the cap, so a caller can tell "the cap merged some" apart.
 */
Vector<rcti> islands_from_patches(Span<rcti> patch_px,
                                  int map_side,
                                  int margin,
                                  int *r_island_num = nullptr);

/**
 * Merge the rectangles of \a islands that intersect, repeating until none does. Touching edges do
 * not count as an intersection, so two regions that merely share a border stay separate. The
 * output keeps the input order except that a merged rectangle takes the slot of the lower index.
 */
Vector<rcti> islands_post_merge(Span<rcti> islands);

/**
 * Pack \a sizes (the pixel sizes of the islands, without gutter) into a rectangular bin of at most
 * \a max_width x \a max_height using shelf first-fit. The gutter is added here: an item reserves
 * \a gutter pixels to its right and below, so two neighbours are exactly \a gutter pixels apart
 * and the bin carries the same padding on its far edges; the leading edge starts at zero.
 *
 * Every candidate bin width is a multiple of 64, from the rounded-up width of the widest island
 * (gutter included) to `min(max_width, max(widest, ceil(sqrt(total_area)) + 64))`; the layout with
 * the smallest area wins, ties going to the narrower bin and then to the shorter one, so two long
 * strips keep a strip-shaped bin instead of being blown up into a square. Sizes are packed tallest
 * first (ties by input index), and \a r_positions receives one position per input size, in input
 * order. \a r_size is the chosen `width x height` of the bin, gutter included on the far edges.
 *
 * Returns false when \a sizes is empty (there is no bin to report, and a zero-sized bin must never
 * reach a divisor), when an island is not positive, the bin cannot hold the layout, or none of the
 * candidate widths fits \a max_height. Nothing is written then.
 */
bool shelf_pack(Span<int2> sizes,
                int gutter,
                int max_width,
                int max_height,
                Vector<int2> &r_positions,
                int2 &r_size);

/**
 * Choose and fill the content layout of a row whose written pixels are \a patch_px at a logical
 * side of \a map_side: FULL when there is nothing to crop, SINGLE for one island (or when the
 * stage-A union rectangle is the better store), ATLAS when the packed islands are strictly smaller
 * than both the union rectangle and the full map. SINGLE always stores the stage-A union
 * rectangle, so it is byte-for-byte the store A would have made -- even when the post-rounding
 * merge of two tiny patches into one island yields a wider rectangle than the union of the same
 * pixels.
 *
 * \a patch_px are the raw written bounds and \a margin is the seam margin the caller wants
 * applied: the lifecycle passes `image->seam_margin + 2`, the same value stage A grows its crop
 * by, so the caller must not pre-expand the patches. The margin also grows the stage-A candidate
 * rectangle and #PaintLayerContentRegions::logical_footprint, so a layout built here matches the
 * crop A would have stored for the same pixels.
 *
 * \a r_regions.logical_footprint is the union of the grown patch rectangles in pixels, clamped to
 * the map; a FULL layout reports `{map_side, map_side}`, the density of a full canvas, exactly as
 * #content_regions_fill_full does. It describes the content, not the size of the stored map.
 *
 * Returns false only for a non-positive \a map_side; otherwise \a r_regions always holds a usable
 * layout, FULL being the fallback that is never wrong. \a r_info, when given, receives the island
 * count before the cap and whether the cap merged any, for the caller's diagnostic line.
 */
bool layout_build(Span<rcti> patch_px,
                  int map_side,
                  PaintLayerContentRegions &r_regions,
                  int margin = 0,
                  PaintLayerContentBuildInfo *r_info = nullptr);

}  // namespace bke::paint_layers::content_atlas
}  // namespace blender
