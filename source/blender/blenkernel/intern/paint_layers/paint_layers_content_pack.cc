/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * Island detection, post-rounding merge, K cap and shelf packing for the multi-rect content
 * layout of a Curve Patch row. Pure integer geometry: see the header for the rules.
 */

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "BLI_math_base.h"
#include "BLI_math_vector_types.hh"
#include "BLI_span.hh"
#include "BLI_utildefines.h"
#include "BLI_vector.hh"

#include "BKE_paint_layers.hh"

#include "DNA_material_types.h"
#include "DNA_vec_types.h"

#include "paint_layers_content_pack.hh"

namespace blender {

namespace bke::paint_layers::content_atlas {

namespace {

/** The pixel side everything is rounded to, as in a stage-A crop. */
constexpr int CONTENT_ALIGN = 64;

/** Round \a value up to a multiple of 64, as a stage-A crop does. */
int round_up_64(const int value)
{
  return (value + CONTENT_ALIGN - 1) & ~(CONTENT_ALIGN - 1);
}

int rect_width(const rcti &rect)
{
  return rect.xmax - rect.xmin;
}

int rect_height(const rcti &rect)
{
  return rect.ymax - rect.ymin;
}

int64_t rect_area(const rcti &rect)
{
  return int64_t(rect_width(rect)) * int64_t(rect_height(rect));
}

bool rect_has_area(const rcti &rect)
{
  return rect.xmax > rect.xmin && rect.ymax > rect.ymin;
}

/** Whether the two rectangles share at least one pixel. Touching edges do not count. */
bool rects_intersect(const rcti &a, const rcti &b)
{
  return a.xmin < b.xmax && b.xmin < a.xmax && a.ymin < b.ymax && b.ymin < a.ymax;
}

rcti rect_union(const rcti &a, const rcti &b)
{
  return rcti{std::min(a.xmin, b.xmin),
              std::max(a.xmax, b.xmax),
              std::min(a.ymin, b.ymin),
              std::max(a.ymax, b.ymax)};
}

/**
 * Round a component's union bounds into a stage-A rectangle: up to 64 px, at least 64 px (or the
 * whole map when it is smaller), then shifted back inside the map when the rounding pushed its far
 * edge past the side. The origin is deliberately not aligned, exactly like the stage-A crop.
 */
rcti rect_rounded_to_map(const rcti &raw, const int map_side)
{
  int width = std::min(round_up_64(rect_width(raw)), map_side);
  int height = std::min(round_up_64(rect_height(raw)), map_side);
  width = std::max(width, std::min(CONTENT_ALIGN, map_side));
  height = std::max(height, std::min(CONTENT_ALIGN, map_side));
  const int x0 = std::clamp(raw.xmin, 0, map_side - width);
  const int y0 = std::clamp(raw.ymin, 0, map_side - height);
  return rcti{x0, x0 + width, y0, y0 + height};
}

/** Disjoint-set over patch indices, always rooting at the smallest index for determinism. */
class UnionFind {
 public:
  explicit UnionFind(const int count) : parent_(count, 0)
  {
    for (int i = 0; i < count; i++) {
      parent_[i] = i;
    }
  }

  int find(int index)
  {
    while (parent_[index] != index) {
      parent_[index] = parent_[parent_[index]];
      index = parent_[index];
    }
    return index;
  }

  void unite(const int a, const int b)
  {
    const int root_a = find(a);
    const int root_b = find(b);
    if (root_a != root_b) {
      parent_[std::max(root_a, root_b)] = std::min(root_a, root_b);
    }
  }

 private:
  Vector<int> parent_;
};

/** Zero every region slot of \a r_regions, so only [0, region_num) carries data. */
void regions_forget_slots(PaintLayerContentRegions &r_regions)
{
  for (int i = 0; i < MA_CURVE_PATCH_CONTENT_REGION_MAX; i++) {
    for (int j = 0; j < 4; j++) {
      r_regions.regions[i].logical_rect[j] = 0.0f;
      r_regions.regions[i].storage_rect[j] = 0.0f;
    }
  }
}

/** Fill \a r_regions as FULL: the maps cover the whole logical canvas, so the content density is
 * the full canvas too -- exactly what #content_regions_fill_full reports for the same layout. */
void layout_fill_full(PaintLayerContentRegions &r_regions, const int map_side)
{
  regions_forget_slots(r_regions);
  r_regions.layout = MA_CURVE_PATCH_CONTENT_LAYOUT_FULL;
  r_regions.region_num = 0;
  r_regions.atlas_size = int2(map_side);
  r_regions.logical_side = map_side;
  r_regions.logical_footprint = int2(map_side, map_side);
}

/**
 * Fill \a r_regions as SINGLE whose one region is the rounded pixel rectangle \a rect: the map is
 * the region and its storage rectangle covers the whole map.
 */
void layout_fill_single(PaintLayerContentRegions &r_regions, const rcti &rect, const int map_side)
{
  regions_forget_slots(r_regions);
  r_regions.layout = MA_CURVE_PATCH_CONTENT_LAYOUT_SINGLE;
  r_regions.region_num = 1;
  r_regions.atlas_size = int2(rect_width(rect), rect_height(rect));
  r_regions.logical_side = map_side;
  PaintLayerContentRegion &region = r_regions.regions[0];
  region.logical_rect[0] = float(rect.xmin) / float(map_side);
  region.logical_rect[1] = float(rect.ymin) / float(map_side);
  region.logical_rect[2] = float(rect.xmax) / float(map_side);
  region.logical_rect[3] = float(rect.ymax) / float(map_side);
  region.storage_rect[0] = 0.0f;
  region.storage_rect[1] = 0.0f;
  region.storage_rect[2] = 1.0f;
  region.storage_rect[3] = 1.0f;
}

/** Merge the pair of islands with the smallest area increase, ties going to the smaller indices.
 */
void islands_cap(Vector<rcti> &islands)
{
  while (islands.size() > MA_CURVE_PATCH_CONTENT_REGION_MAX) {
    int best_a = 0;
    int best_b = 1;
    int64_t best_gain = 0;
    bool first = true;
    for (int i = 0; i < islands.size(); i++) {
      for (int j = i + 1; j < islands.size(); j++) {
        const int64_t gain = rect_area(rect_union(islands[i], islands[j])) -
                             rect_area(islands[i]) - rect_area(islands[j]);
        if (first || gain < best_gain) {
          first = false;
          best_gain = gain;
          best_a = i;
          best_b = j;
        }
      }
    }
    islands[best_a] = rect_union(islands[best_a], islands[best_b]);
    islands.remove(best_b);
  }
}

/** Sort islands by `(ymin, xmin)`, the deterministic region order every consumer relies on. */
void islands_sort(Vector<rcti> &islands)
{
  std::sort(islands.begin(), islands.end(), [](const rcti &a, const rcti &b) {
    if (a.ymin != b.ymin) {
      return a.ymin < b.ymin;
    }
    return a.xmin < b.xmin;
  });
}

/** One placement of the shelf packer: the bin width it used and the height it needed. */
struct ShelfLayout {
  bool valid = false;
  int width = 0;
  int height = 0;
  /** Position per input size, in input order. */
  Vector<int2> positions;
};

/** Shelf first-fit packing of \a items (already gutter-expanded, in pack order) into \a width. */
bool shelf_try(const Span<int2> items,
               const int width,
               const int max_height,
               ShelfLayout &r_layout)
{
  r_layout.positions.clear();
  r_layout.positions.resize(int64_t(items.size()));
  int cursor_x = 0;
  int cursor_y = 0;
  int shelf_height = 0;
  int used_height = 0;
  for (int i = 0; i < int(items.size()); i++) {
    const int2 &item = items[i];
    if (item.x > width) {
      return false;
    }
    if (cursor_x + item.x > width) {
      cursor_y += shelf_height;
      cursor_x = 0;
      shelf_height = 0;
    }
    r_layout.positions[i] = int2(cursor_x, cursor_y);
    cursor_x += item.x;
    shelf_height = std::max(shelf_height, item.y);
    used_height = std::max(used_height, cursor_y + item.y);
  }
  if (used_height > max_height) {
    return false;
  }
  r_layout.width = width;
  r_layout.height = used_height;
  r_layout.valid = true;
  return true;
}

}  // namespace

Vector<rcti> islands_from_patches(const Span<rcti> patch_px,
                                  const int map_side,
                                  const int margin,
                                  int *r_island_num)
{
  Vector<rcti> islands;
  if (r_island_num != nullptr) {
    *r_island_num = 0;
  }
  if (map_side <= 0) {
    return islands;
  }

  /* The bounds the union-find works on: the written pixels grown by the seam margin and kept
   * inside the map. A patch that is empty or entirely outside contributes nothing. */
  Vector<rcti> expanded;
  for (const rcti &patch : patch_px) {
    if (!rect_has_area(patch)) {
      continue;
    }
    const rcti grown{std::max(0, patch.xmin - margin),
                     std::min(map_side, patch.xmax + margin),
                     std::max(0, patch.ymin - margin),
                     std::min(map_side, patch.ymax + margin)};
    if (rect_has_area(grown)) {
      expanded.append(grown);
    }
  }
  const int count = int(expanded.size());
  if (count == 0) {
    return islands;
  }

  UnionFind components(count);
  for (int i = 0; i < count; i++) {
    for (int j = i + 1; j < count; j++) {
      if (rects_intersect(expanded[i], expanded[j])) {
        components.unite(i, j);
      }
    }
  }

  /* The union bounds of every component, then rounded like a stage-A crop. */
  Vector<int> root_slot(count, -1);
  Vector<rcti> rounded;
  for (int i = 0; i < count; i++) {
    const int root = components.find(i);
    if (root_slot[root] < 0) {
      root_slot[root] = int(rounded.size());
      rounded.append(expanded[i]);
    }
    else {
      rounded[root_slot[root]] = rect_union(rounded[root_slot[root]], expanded[i]);
    }
  }
  for (rcti &rect : rounded) {
    rect = rect_rounded_to_map(rect, map_side);
  }

  /* Rounding can make two neighbours overlap even though their content does not, so merge again;
   * a cap merge can do the same, hence the second pass afterwards. */
  islands = islands_post_merge(rounded);
  if (r_island_num != nullptr) {
    *r_island_num = int(islands.size());
  }
  islands_cap(islands);
  islands = islands_post_merge(islands);
  islands_sort(islands);
  return islands;
}

Vector<rcti> islands_post_merge(const Span<rcti> islands)
{
  Vector<rcti> merged;
  merged.reserve(int64_t(islands.size()));
  for (const rcti &island : islands) {
    merged.append(island);
  }
  bool changed = true;
  while (changed) {
    changed = false;
    for (int i = 0; i < merged.size() && !changed; i++) {
      for (int j = i + 1; j < merged.size(); j++) {
        if (!rects_intersect(merged[i], merged[j])) {
          continue;
        }
        merged[i] = rect_union(merged[i], merged[j]);
        merged.remove(j);
        changed = true;
        break;
      }
    }
  }
  return merged;
}

bool shelf_pack(const Span<int2> sizes,
                const int gutter,
                const int max_width,
                const int max_height,
                Vector<int2> &r_positions,
                int2 &r_size)
{
  r_positions.clear();
  r_size = int2(0);
  if (gutter < 0 || max_width <= 0 || max_height <= 0) {
    return false;
  }
  const int count = int(sizes.size());
  if (count == 0) {
    /* No caller can divide a layout by a zero-sized bin, and there is nothing to pack. */
    return false;
  }

  /* Tallest first, ties by input index: shelves stay balanced and the order is deterministic. */
  Vector<int> order(count);
  for (int i = 0; i < count; i++) {
    order[i] = i;
  }
  std::sort(order.begin(), order.end(), [&](const int a, const int b) {
    if (sizes[a].y != sizes[b].y) {
      return sizes[a].y > sizes[b].y;
    }
    return a < b;
  });

  /* The gutter is reserved to the right and below each item, so an item's footprint is its size
   * plus the gutter on the two far axes: two neighbours are exactly \a gutter pixels apart, and
   * the bin carries the same padding on its far edges (the leading edge starts at zero). */
  Vector<int2> items(count);
  int64_t total_area = 0;
  int widest = 0;
  for (int i = 0; i < count; i++) {
    if (sizes[i].x <= 0 || sizes[i].y <= 0) {
      return false;
    }
    const int2 item(sizes[i].x + gutter, sizes[i].y + gutter);
    items[i] = item;
    total_area += int64_t(item.x) * int64_t(item.y);
    widest = std::max(widest, item.x);
  }

  const int square_side = int(std::ceil(std::sqrt(double(total_area))));
  const int first_width = round_up_64(widest);
  int last_width = std::min(max_width, std::max(widest, square_side + CONTENT_ALIGN));
  if (first_width > max_width) {
    return false;
  }
  last_width = std::max(last_width, first_width);

  /* Pack in the tallest-first order, then report the positions in the caller's order. */
  Vector<int2> pack_items(count);
  for (int i = 0; i < count; i++) {
    pack_items[i] = items[order[i]];
  }

  ShelfLayout best;
  for (int width = first_width; width <= last_width; width += CONTENT_ALIGN) {
    ShelfLayout layout;
    if (!shelf_try(pack_items, width, max_height, layout)) {
      continue;
    }
    const int64_t area = int64_t(layout.width) * int64_t(layout.height);
    const int64_t best_area = int64_t(best.width) * int64_t(best.height);
    /* Smallest area; on a tie the narrower bin, then the shorter one. */
    const bool better = !best.valid || area < best_area ||
                        (area == best_area &&
                         (layout.width < best.width ||
                          (layout.width == best.width && layout.height < best.height)));
    if (better) {
      best = layout;
    }
  }
  if (!best.valid) {
    return false;
  }

  r_positions.resize(count);
  for (int i = 0; i < count; i++) {
    r_positions[order[i]] = best.positions[i];
  }
  r_size = int2(best.width, best.height);
  return true;
}

bool layout_build(const Span<rcti> patch_px,
                  const int map_side,
                  PaintLayerContentRegions &r_regions,
                  const int margin,
                  PaintLayerContentBuildInfo *r_info)
{
  if (r_info != nullptr) {
    *r_info = {};
  }
  if (map_side <= 0) {
    return false;
  }
  layout_fill_full(r_regions, map_side);

  /* The stage-A candidate: the union bounds of the written pixels grown by the seam margin and
   * kept inside the map, rounded exactly as a stage-A crop would round it. The content density the
   * consumers need is measured from the same grown bounds: the atlas side says nothing about how
   * much of the UV canvas is actually covered. */
  bool has_patch = false;
  rcti union_grown{0, 0, 0, 0};
  for (const rcti &patch : patch_px) {
    if (!rect_has_area(patch)) {
      continue;
    }
    const rcti grown{std::max(0, patch.xmin - margin),
                     std::min(map_side, patch.xmax + margin),
                     std::max(0, patch.ymin - margin),
                     std::min(map_side, patch.ymax + margin)};
    if (!rect_has_area(grown)) {
      continue;
    }
    union_grown = has_patch ? rect_union(union_grown, grown) : grown;
    has_patch = true;
  }
  if (!has_patch) {
    /* Nothing inside the map: FULL, whose footprint is the whole canvas. */
    return true;
  }
  const int2 footprint(rect_width(union_grown), rect_height(union_grown));
  const rcti a_rect = rect_rounded_to_map(union_grown, map_side);
  const int64_t a_area = rect_area(a_rect);
  const int64_t map_area = int64_t(map_side) * int64_t(map_side);

  int uncapped_num = 0;
  const Vector<rcti> islands = islands_from_patches(patch_px, map_side, margin, &uncapped_num);
  if (r_info != nullptr) {
    r_info->island_num = uncapped_num;
    r_info->capped = uncapped_num > MA_CURVE_PATCH_CONTENT_REGION_MAX;
  }
  if (islands.is_empty()) {
    return true;
  }

  if (islands.size() == 1) {
    /* One island is a stage-A crop: the map is the region, and it need not be square. The island
     * is not always the stage-A rectangle, though: the post-rounding merge joins two tiny
     * components into their bounding box, which can be larger than the union rectangle stage A
     * stores for the same pixels. Store #a_rect instead, so this branch is never worse than A; for
     * a genuine single component the two rectangles are identical and nothing changes. A rectangle
     * that fills the map saves nothing, which is the stage-A "not smaller" guard. */
    if (rect_width(a_rect) >= map_side && rect_height(a_rect) >= map_side) {
      return true;
    }
    layout_fill_single(r_regions, a_rect, map_side);
    r_regions.logical_footprint = footprint;
    return true;
  }

  /* The packer adds the gutter to the raw island sizes itself. */
  Vector<int2> sizes;
  for (const rcti &island : islands) {
    sizes.append(int2(rect_width(island), rect_height(island)));
  }
  Vector<int2> positions;
  int2 atlas_size(0);
  const bool packed = shelf_pack(sizes, GUTTER, map_side, map_side, positions, atlas_size);

  const int64_t atlas_area = int64_t(atlas_size.x) * int64_t(atlas_size.y);

  /* ATLAS only when it is strictly smaller than both the stage-A union rectangle and the full
   * map: stage C must never cost more memory than stage A already did. */
  if (packed && atlas_area < a_area && atlas_area < map_area) {
    regions_forget_slots(r_regions);
    r_regions.layout = MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS;
    r_regions.region_num = int(islands.size());
    r_regions.atlas_size = atlas_size;
    r_regions.logical_side = map_side;
    r_regions.logical_footprint = footprint;
    for (int i = 0; i < int(islands.size()); i++) {
      const rcti &island = islands[i];
      const int2 position = positions[i];
      PaintLayerContentRegion &region = r_regions.regions[i];
      region.logical_rect[0] = float(island.xmin) / float(map_side);
      region.logical_rect[1] = float(island.ymin) / float(map_side);
      region.logical_rect[2] = float(island.xmax) / float(map_side);
      region.logical_rect[3] = float(island.ymax) / float(map_side);
      region.storage_rect[0] = float(position.x) / float(atlas_size.x);
      region.storage_rect[1] = float(position.y) / float(atlas_size.y);
      region.storage_rect[2] = float(position.x + rect_width(island)) / float(atlas_size.x);
      region.storage_rect[3] = float(position.y + rect_height(island)) / float(atlas_size.y);
    }
    return true;
  }

  /* No atlas: fall back to the stage-A rectangle itself (so C is byte-for-byte the same store as
   * A), or to the full map when even that does not save memory. */
  if (a_area < map_area) {
    layout_fill_single(r_regions, a_rect, map_side);
    r_regions.logical_footprint = footprint;
  }
  /* Otherwise the FULL layout #layout_fill_full already wrote is the answer. */
  return true;
}

}  // namespace bke::paint_layers::content_atlas
}  // namespace blender
