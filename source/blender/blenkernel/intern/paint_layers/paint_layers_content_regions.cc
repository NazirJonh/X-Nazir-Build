/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * The multi-rect content layout of a Curve Patch row: reading, recording and clearing the list of
 * independent UV regions the row's maps actually store.
 *
 * Stage A kept one cropped rectangle per row; stage C describes the stored content as a list of
 * regions (`logical_rect` in the content UV, `storage_rect` inside the stored map), so several
 * separated islands can share one atlas per channel. This file is only the data model and its
 * validation: it never computes regions and never writes image pixels. An older file has no layout
 * field and reads as FULL, or as SINGLE when its stage-A `CROPPED` flag is set; both read paths go
 * through the stage-A validator, so a stale rectangle is still never trusted.
 *
 * An ATLAS payload deliberately writes *no* stage-A state: `CROPPED`, `content_rect` and
 * `content_map_size` are left zero. Stage-A readers therefore read the stored atlas as a full map
 * instead of building a crop mapping and sampling it wrongly, and the stage-A sync has nothing to
 * erase. The persisted density lives in #MaterialPaintLayerCurvePatch::content_logical_side.
 */

#include <algorithm>
#include <cmath>

/* Completes #ListBaseTIterator, which the range-for over a row's effects below needs. */
#include "BLI_listbase_iterator.hh"
#include "BLI_math_base.h"
#include "BLI_math_vector_types.hh"
#include "BLI_utildefines.h"

#include "BKE_image.hh"
#include "BKE_main.hh"
#include "BKE_paint_layers.hh"

#include "IMB_imbuf_types.hh"

#include "DNA_image_types.h"
#include "DNA_material_types.h"

#include "paint_layers_content_pack.hh"
#include "paint_layers_content_rect.hh"

namespace blender {

static_assert(MA_CURVE_PATCH_CONTENT_REGION_MAX == 8,
              "The content region arrays of MaterialPaintLayerCurvePatch are sized 8");
static_assert(sizeof(MaterialPaintLayerCurvePatch) % 8 == 0,
              "The Curve Patch payload must stay an 8 byte DNA multiple");

namespace {

/** The map side used when neither the payload nor the material names one. */
constexpr int CONTENT_REGIONS_DEFAULT_MAP_SIDE = 4096;

/**
 * The logical side the region rects are measured against, never zero. A layout carries its own
 * side; only a stage-A payload has none and falls back to the side recorded with its crop.
 */
int content_regions_logical_side(const Material &ma, const MaterialPaintLayerCurvePatch &payload)
{
  if (payload.content_logical_side > 0) {
    return payload.content_logical_side;
  }
  if (payload.content_layout == MA_CURVE_PATCH_CONTENT_LAYOUT_FULL &&
      (payload.content_flag & MA_CURVE_PATCH_CONTENT_CROPPED) != 0 && payload.content_map_size > 0)
  {
    return payload.content_map_size;
  }
  if (ma.paint_layers_image_size > 0) {
    return ma.paint_layers_image_size;
  }
  return CONTENT_REGIONS_DEFAULT_MAP_SIDE;
}

/** The side a map created right now would get, without a payload hint. */
int content_regions_current_side(const Material &ma)
{
  if (ma.paint_layers_image_size > 0) {
    return ma.paint_layers_image_size;
  }
  return CONTENT_REGIONS_DEFAULT_MAP_SIDE;
}

/** A rectangle rounded to pixels of a map of \a size. */
struct ContentRegionPixelRect {
  int x0, y0, x1, y1;
};

ContentRegionPixelRect content_regions_pixel_rect(const float rect[4], int2 size)
{
  return {round_fl_to_int(rect[0] * float(size.x)),
          round_fl_to_int(rect[1] * float(size.y)),
          round_fl_to_int(rect[2] * float(size.x)),
          round_fl_to_int(rect[3] * float(size.y))};
}

bool content_regions_pixel_rect_has_area(const ContentRegionPixelRect &rect)
{
  return rect.x1 > rect.x0 && rect.y1 > rect.y0;
}

/** Whether two pixel rectangles share at least one pixel. Touching edges do not count. */
bool content_regions_pixel_rects_intersect(const ContentRegionPixelRect &a,
                                           const ContentRegionPixelRect &b)
{
  return a.x0 < b.x1 && b.x0 < a.x1 && a.y0 < b.y1 && b.y0 < a.y1;
}

int content_regions_pixel_rect_width(const ContentRegionPixelRect &rect)
{
  return rect.x1 - rect.x0;
}

int content_regions_pixel_rect_height(const ContentRegionPixelRect &rect)
{
  return rect.y1 - rect.y0;
}

/**
 * Whether \a regions is a well-formed atlas layout at \a logical_side: 2..8 regions, positive
 * areas inside the unit square, non-intersecting rects after rounding (both in content pixels and
 * in atlas pixels), and logical and storage pixel sizes within one texel. Neither the maps nor the
 * mapping are inspected here.
 */
bool content_regions_atlas_shape_valid(const PaintLayerContentRegions &regions, int logical_side)
{
  if (regions.region_num < 2 || regions.region_num > MA_CURVE_PATCH_CONTENT_REGION_MAX) {
    return false;
  }
  if (logical_side <= 0 || regions.atlas_size.x <= 0 || regions.atlas_size.y <= 0) {
    return false;
  }
  /* The atlas is a packing of the row's own canvas: a store larger than the logical side can never
   * describe pixels of these maps, so it is not a legal layout (whatever wrote it). */
  if (regions.atlas_size.x > logical_side || regions.atlas_size.y > logical_side) {
    return false;
  }

  ContentRegionPixelRect logical[MA_CURVE_PATCH_CONTENT_REGION_MAX];
  ContentRegionPixelRect storage[MA_CURVE_PATCH_CONTENT_REGION_MAX];
  for (int i = 0; i < regions.region_num; i++) {
    const PaintLayerContentRegion &region = regions.regions[i];
    if (!paint_layers_content_rect_in_unit_square(region.logical_rect) ||
        !paint_layers_content_rect_in_unit_square(region.storage_rect))
    {
      return false;
    }
    logical[i] = content_regions_pixel_rect(region.logical_rect, int2(logical_side));
    storage[i] = content_regions_pixel_rect(region.storage_rect, regions.atlas_size);
    if (!content_regions_pixel_rect_has_area(logical[i]) ||
        !content_regions_pixel_rect_has_area(storage[i]))
    {
      return false;
    }
    if (std::abs(content_regions_pixel_rect_width(logical[i]) -
                 content_regions_pixel_rect_width(storage[i])) > 1 ||
        std::abs(content_regions_pixel_rect_height(logical[i]) -
                 content_regions_pixel_rect_height(storage[i])) > 1)
    {
      return false;
    }
  }

  for (int i = 0; i < regions.region_num; i++) {
    for (int j = i + 1; j < regions.region_num; j++) {
      if (content_regions_pixel_rects_intersect(logical[i], logical[j]) ||
          content_regions_pixel_rects_intersect(storage[i], storage[j]))
      {
        return false;
      }
    }
  }
  return true;
}

/** The bounding box of all logical rects in content pixels. */
int2 content_regions_logical_footprint(const PaintLayerContentRegions &regions, int logical_side)
{
  ContentRegionPixelRect union_rect = content_regions_pixel_rect(regions.regions[0].logical_rect,
                                                                 int2(logical_side));
  for (int i = 1; i < regions.region_num; i++) {
    const ContentRegionPixelRect rect = content_regions_pixel_rect(regions.regions[i].logical_rect,
                                                                   int2(logical_side));
    union_rect.x0 = std::min(union_rect.x0, rect.x0);
    union_rect.y0 = std::min(union_rect.y0, rect.y0);
    union_rect.x1 = std::max(union_rect.x1, rect.x1);
    union_rect.y1 = std::max(union_rect.y1, rect.y1);
  }
  return int2(content_regions_pixel_rect_width(union_rect),
              content_regions_pixel_rect_height(union_rect));
}

/** The stored pixel size of \a image, or false when it has none. Acquires the buffer. */
bool content_regions_image_size(const Image &image, int r_size[2])
{
  Image &image_mutable = const_cast<Image &>(image);
  void *lock = nullptr;
  ImBuf *ibuf = BKE_image_acquire_ibuf(&image_mutable, nullptr, &lock);
  const bool readable = ibuf != nullptr && ibuf->x > 0 && ibuf->y > 0;
  if (readable) {
    r_size[0] = ibuf->x;
    r_size[1] = ibuf->y;
  }
  BKE_image_release_ibuf(&image_mutable, ibuf, lock);
  return readable;
}

/**
 * Whether every stored map of \a row has the atlas size within one texel, and at least one map
 * exists. An unreadable map fails: nothing can be validated then.
 */
bool content_regions_maps_match(const MaterialPaintLayer &row, int2 atlas_size)
{
  bool found_map = false;
  for (int i = 0; i < row.channels_num; i++) {
    const Image *image = row.channels[i].image;
    if (image == nullptr) {
      continue;
    }
    int size[2];
    if (!content_regions_image_size(*image, size)) {
      return false;
    }
    found_map = true;
    if (std::abs(size[0] - atlas_size.x) > 1 || std::abs(size[1] - atlas_size.y) > 1) {
      return false;
    }
  }
  return found_map;
}

/** Fill \a r_regions from the ATLAS arrays of \a payload; false when the shape is invalid.
 * Declared here because the storage check below judges an ATLAS payload before the reader's body.
 */
bool content_regions_read_atlas(const MaterialPaintLayerCurvePatch &payload,
                                PaintLayerContentRegions &r_regions,
                                int logical_side);

/** What the stored maps say about a payload's layout. */
enum class ContentRegionsStorage {
  /** The layout describes the maps exactly. */
  Valid,
  /** A readable map contradicts the layout, or the layout itself is unusable. */
  Invalid,
  /** At least one map has no readable buffer, so nothing can be concluded about it. */
  Unreadable,
  /** A layout number this code does not know (a future version): leave it alone. */
  Unknown,
};

/**
 * The verdict #content_regions_maps_check reached on \a row for an expected map size: a readable
 * map of another size is decisive (`Invalid`), an unreadable one defers to a later sync
 * (`Unreadable`), and a row with no maps at all cannot hold a layout (`Invalid`). Unlike
 * #content_regions_maps_match this distinguishes "wrong" from "cannot read", which the sync needs
 * to keep a payload whose map merely failed to load.
 */
ContentRegionsStorage content_regions_maps_check(const MaterialPaintLayer &row, int2 expected)
{
  bool found_map = false;
  bool unreadable = false;
  bool mismatch = false;
  int reference_w = 0;
  int reference_h = 0;
  for (int i = 0; i < row.channels_num; i++) {
    const Image *image = row.channels[i].image;
    if (image == nullptr) {
      continue;
    }
    int size[2];
    if (!content_regions_image_size(*image, size)) {
      unreadable = true;
      continue;
    }
    if (!found_map) {
      found_map = true;
      reference_w = size[0];
      reference_h = size[1];
    }
    if (std::abs(size[0] - expected.x) > 1 || std::abs(size[1] - expected.y) > 1) {
      mismatch = true;
    }
    if (std::abs(size[0] - reference_w) > 1 || std::abs(size[1] - reference_h) > 1) {
      mismatch = true;
    }
  }
  if (mismatch) {
    return ContentRegionsStorage::Invalid;
  }
  if (unreadable) {
    return ContentRegionsStorage::Unreadable;
  }
  if (!found_map) {
    return ContentRegionsStorage::Invalid;
  }
  return ContentRegionsStorage::Valid;
}

/**
 * Judge \a row's claimed layout against its stored maps without the mapping-remap guard (a
 * remapping row keeps its layout for the day the mapping is removed). Fills \a r_regions for
 * ATLAS.
 */
ContentRegionsStorage content_regions_storage_check(const Material &ma,
                                                    const MaterialPaintLayer &row,
                                                    PaintLayerContentRegions &r_regions)
{
  if (row.source != MA_PAINT_LAYER_SOURCE_CURVE_PATCH || row.curve_patch == nullptr) {
    return ContentRegionsStorage::Invalid;
  }
  const MaterialPaintLayerCurvePatch &payload = *row.curve_patch;
  const int logical_side = content_regions_logical_side(ma, payload);

  if (payload.content_layout == MA_CURVE_PATCH_CONTENT_LAYOUT_SINGLE ||
      (payload.content_layout == MA_CURVE_PATCH_CONTENT_LAYOUT_FULL &&
       (payload.content_flag & MA_CURVE_PATCH_CONTENT_CROPPED) != 0))
  {
    /* The stage-A view: an explicit SINGLE or a file written before the layout existed. The
     * rectangle is measured against the recorded side, exactly as the stage-A reader does. */
    if (payload.content_layout == MA_CURVE_PATCH_CONTENT_LAYOUT_SINGLE &&
        payload.content_region_num != 1)
    {
      return ContentRegionsStorage::Invalid;
    }
    if ((payload.content_flag & MA_CURVE_PATCH_CONTENT_CROPPED) == 0 ||
        !paint_layers_content_rect_has_area(payload.content_rect))
    {
      return ContentRegionsStorage::Invalid;
    }
    const int expected_w = round_fl_to_int((payload.content_rect[2] - payload.content_rect[0]) *
                                           float(logical_side));
    const int expected_h = round_fl_to_int((payload.content_rect[3] - payload.content_rect[1]) *
                                           float(logical_side));
    if (expected_w <= 0 || expected_h <= 0) {
      return ContentRegionsStorage::Invalid;
    }
    return content_regions_maps_check(row, int2(expected_w, expected_h));
  }

  if (payload.content_layout == MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS) {
    if (!content_regions_read_atlas(payload, r_regions, logical_side)) {
      return ContentRegionsStorage::Invalid;
    }
    return content_regions_maps_check(row, r_regions.atlas_size);
  }

  return ContentRegionsStorage::Unknown;
}

/** Whether \a candidate reads any channel map of \a row. */
bool content_regions_row_uses_any_map(const MaterialPaintLayer &candidate,
                                      const MaterialPaintLayer &row)
{
  for (int i = 0; i < candidate.channels_num; i++) {
    const Image *image = candidate.channels[i].image;
    if (image == nullptr) {
      continue;
    }
    for (int j = 0; j < row.channels_num; j++) {
      if (row.channels[j].image == image) {
        return true;
      }
    }
  }
  return false;
}

/** Whether \a layer's branch (the row, its effects, its mask items) reads a map of \a row. \a row
 * itself never counts. */
bool content_regions_branch_shares_map(const MaterialPaintLayer &layer,
                                       const MaterialPaintLayer &row)
{
  if (&layer != &row && content_regions_row_uses_any_map(layer, row)) {
    return true;
  }
  for (const MaterialPaintLayer &effect : layer.effects) {
    if (&effect != &row && content_regions_row_uses_any_map(effect, row)) {
      return true;
    }
  }
  for (const MaterialPaintLayer &item : layer.mask_stack) {
    if (&item != &row && content_regions_row_uses_any_map(item, row)) {
      return true;
    }
  }
  return false;
}

/** Fill \a r_regions with the FULL layout: the maps cover the whole logical canvas. */
void content_regions_fill_full(PaintLayerContentRegions &r_regions, int logical_side)
{
  r_regions.layout = MA_CURVE_PATCH_CONTENT_LAYOUT_FULL;
  r_regions.region_num = 0;
  r_regions.atlas_size = int2(logical_side, logical_side);
  r_regions.logical_side = logical_side;
  r_regions.logical_footprint = int2(logical_side, logical_side);
}

/** Fill \a r_regions with a SINGLE layout whose one region is \a rect. */
void content_regions_fill_single(PaintLayerContentRegions &r_regions,
                                 const float rect[4],
                                 int logical_side)
{
  const int2 size(round_fl_to_int((rect[2] - rect[0]) * float(logical_side)),
                  round_fl_to_int((rect[3] - rect[1]) * float(logical_side)));
  r_regions.layout = MA_CURVE_PATCH_CONTENT_LAYOUT_SINGLE;
  r_regions.region_num = 1;
  r_regions.atlas_size = size;
  r_regions.logical_side = logical_side;
  r_regions.logical_footprint = size;
  for (int i = 0; i < 4; i++) {
    r_regions.regions[0].logical_rect[i] = rect[i];
  }
  r_regions.regions[0].storage_rect[0] = 0.0f;
  r_regions.regions[0].storage_rect[1] = 0.0f;
  r_regions.regions[0].storage_rect[2] = 1.0f;
  r_regions.regions[0].storage_rect[3] = 1.0f;
}

/** Fill \a r_regions from the ATLAS arrays of \a payload; false when the shape is invalid. */
bool content_regions_read_atlas(const MaterialPaintLayerCurvePatch &payload,
                                PaintLayerContentRegions &r_regions,
                                int logical_side)
{
  r_regions.layout = MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS;
  r_regions.region_num = payload.content_region_num;
  r_regions.atlas_size = int2(payload.content_atlas_size[0], payload.content_atlas_size[1]);
  r_regions.logical_side = logical_side;
  r_regions.logical_footprint = int2(0);
  for (int i = 0; i < MA_CURVE_PATCH_CONTENT_REGION_MAX; i++) {
    for (int j = 0; j < 4; j++) {
      r_regions.regions[i].logical_rect[j] = payload.content_logical_rect[i][j];
      r_regions.regions[i].storage_rect[j] = payload.content_storage_rect[i][j];
    }
  }
  if (!content_regions_atlas_shape_valid(r_regions, logical_side)) {
    return false;
  }
  r_regions.logical_footprint = content_regions_logical_footprint(r_regions, logical_side);
  return true;
}

/** Forget every field of the layout of \a row, without tagging the material. */
void content_regions_forget(MaterialPaintLayer &row)
{
  MaterialPaintLayerCurvePatch &payload = *row.curve_patch;
  payload.content_layout = MA_CURVE_PATCH_CONTENT_LAYOUT_FULL;
  payload.content_region_num = 0;
  for (int i = 0; i < MA_CURVE_PATCH_CONTENT_REGION_MAX; i++) {
    for (int j = 0; j < 4; j++) {
      payload.content_logical_rect[i][j] = 0.0f;
      payload.content_storage_rect[i][j] = 0.0f;
    }
  }
  payload.content_atlas_size[0] = 0;
  payload.content_atlas_size[1] = 0;
  payload.content_logical_side = 0;
  for (int i = 0; i < 4; i++) {
    payload.content_rect[i] = 0.0f;
  }
  payload.content_flag &= ~MA_CURVE_PATCH_CONTENT_CROPPED;
  payload.content_map_size = 0;
}

/**
 * The one read path of both readers: \a read_maps acquires the stored maps and validates their
 * size, while the unchecked caller validates only the payload and its geometry.
 */
bool content_regions_read(const Material &ma,
                          const MaterialPaintLayer &row,
                          PaintLayerContentRegions &r_regions,
                          bool read_maps)
{
  if (row.source != MA_PAINT_LAYER_SOURCE_CURVE_PATCH || row.curve_patch == nullptr) {
    return false;
  }
  const MaterialPaintLayerCurvePatch &payload = *row.curve_patch;
  const int logical_side = content_regions_logical_side(ma, payload);
  const bool legacy_crop = payload.content_layout == MA_CURVE_PATCH_CONTENT_LAYOUT_FULL &&
                           (payload.content_flag & MA_CURVE_PATCH_CONTENT_CROPPED) != 0;

  if (payload.content_layout == MA_CURVE_PATCH_CONTENT_LAYOUT_FULL && !legacy_crop) {
    content_regions_fill_full(r_regions, logical_side);
    return true;
  }

  /* A crop is read in the raw content UV, so a mapping that remaps the row must not apply. */
  if (BKE_paint_layers_mapping_remaps(ma, row)) {
    return false;
  }

  if (payload.content_layout == MA_CURVE_PATCH_CONTENT_LAYOUT_FULL) {
    /* A file written by stage A: the stage-A reader validates the rectangle against the stored
     * maps, and its verdict is the one every stage-A consumer already trusts. */
    float rect[4];
    if (read_maps) {
      if (!BKE_paint_layers_content_rect_get(ma, row, rect)) {
        return false;
      }
    }
    else {
      if (!paint_layers_content_rect_has_area(payload.content_rect)) {
        return false;
      }
      for (int i = 0; i < 4; i++) {
        rect[i] = payload.content_rect[i];
      }
    }
    content_regions_fill_single(r_regions, rect, logical_side);
    return true;
  }

  if (payload.content_layout == MA_CURVE_PATCH_CONTENT_LAYOUT_SINGLE) {
    if (payload.content_region_num != 1) {
      return false;
    }
    float rect[4];
    if (read_maps) {
      if (!BKE_paint_layers_content_rect_get(ma, row, rect)) {
        return false;
      }
    }
    else {
      if ((payload.content_flag & MA_CURVE_PATCH_CONTENT_CROPPED) == 0 ||
          !paint_layers_content_rect_in_unit_square(payload.content_rect))
      {
        return false;
      }
      for (int i = 0; i < 4; i++) {
        rect[i] = payload.content_rect[i];
      }
    }
    if (!paint_layers_content_rect_in_unit_square(rect)) {
      return false;
    }
    content_regions_fill_single(r_regions, rect, logical_side);
    return true;
  }

  if (payload.content_layout == MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS) {
    if (!content_regions_read_atlas(payload, r_regions, logical_side)) {
      return false;
    }
    if (read_maps && !content_regions_maps_match(row, r_regions.atlas_size)) {
      return false;
    }
    return true;
  }

  return false;
}

/**
 * The copies that crop a full logical map into \a regions: each region's pixels move from their
 * logical pixel place to their storage pixel place (SINGLE stores at the origin). False when the
 * layout cannot describe such a move; the caller has already checked the map-independent shape.
 */
bool content_regions_apply_copies(const PaintLayerContentRegions &regions,
                                  int logical_side,
                                  Vector<PaintLayerContentCopy> &r_copies)
{
  const int2 logical_map(logical_side, logical_side);
  if (regions.layout == MA_CURVE_PATCH_CONTENT_LAYOUT_SINGLE) {
    if (regions.region_num != 1) {
      return false;
    }
    const float *rect = regions.regions[0].logical_rect;
    if (!paint_layers_content_rect_in_unit_square(rect)) {
      return false;
    }
    const ContentRegionPixelRect logical = content_regions_pixel_rect(rect, logical_map);
    if (!content_regions_pixel_rect_has_area(logical)) {
      return false;
    }
    const int2 size(content_regions_pixel_rect_width(logical),
                    content_regions_pixel_rect_height(logical));
    /* The stored map of a SINGLE layout *is* the region, so its recorded size has to agree. */
    if (size != regions.atlas_size) {
      return false;
    }
    r_copies.append({{logical.x0, logical.y0}, {0, 0}, size});
    return true;
  }

  if (regions.layout == MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS) {
    if (!content_regions_atlas_shape_valid(regions, logical_side)) {
      return false;
    }
    for (int i = 0; i < regions.region_num; i++) {
      const ContentRegionPixelRect logical = content_regions_pixel_rect(
          regions.regions[i].logical_rect, logical_map);
      const ContentRegionPixelRect storage = content_regions_pixel_rect(
          regions.regions[i].storage_rect, regions.atlas_size);
      r_copies.append({{logical.x0, logical.y0},
                       {storage.x0, storage.y0},
                       {content_regions_pixel_rect_width(logical),
                        content_regions_pixel_rect_height(logical)}});
    }
    return true;
  }

  return false;
}

/**
 * The copies that expand \a regions back onto the full logical canvas: each region's pixels move
 * from their storage pixel place to their logical pixel place. False when the layout cannot
 * describe such a move.
 */
bool content_regions_expand_copies(const PaintLayerContentRegions &regions,
                                   int logical_side,
                                   Vector<PaintLayerContentCopy> &r_copies)
{
  const int2 logical_map(logical_side, logical_side);
  if (regions.layout == MA_CURVE_PATCH_CONTENT_LAYOUT_SINGLE) {
    if (regions.region_num != 1) {
      return false;
    }
    const ContentRegionPixelRect logical = content_regions_pixel_rect(
        regions.regions[0].logical_rect, logical_map);
    if (!content_regions_pixel_rect_has_area(logical) || regions.atlas_size.x <= 0 ||
        regions.atlas_size.y <= 0)
    {
      return false;
    }
    r_copies.append({{0, 0}, {logical.x0, logical.y0}, regions.atlas_size});
    return true;
  }

  if (regions.layout == MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS) {
    if (!content_regions_atlas_shape_valid(regions, logical_side)) {
      return false;
    }
    for (int i = 0; i < regions.region_num; i++) {
      const ContentRegionPixelRect logical = content_regions_pixel_rect(
          regions.regions[i].logical_rect, logical_map);
      const ContentRegionPixelRect storage = content_regions_pixel_rect(
          regions.regions[i].storage_rect, regions.atlas_size);
      r_copies.append({{storage.x0, storage.y0},
                       {logical.x0, logical.y0},
                       {content_regions_pixel_rect_width(logical),
                        content_regions_pixel_rect_height(logical)}});
    }
    return true;
  }

  return false;
}

}  // namespace

bool BKE_paint_layers_content_regions_get(const Material &ma,
                                          const MaterialPaintLayer &row,
                                          PaintLayerContentRegions &r_regions)
{
  return content_regions_read(ma, row, r_regions, true);
}

bool BKE_paint_layers_content_regions_get_unchecked(const Material &ma,
                                                    const MaterialPaintLayer &row,
                                                    PaintLayerContentRegions &r_regions)
{
  return content_regions_read(ma, row, r_regions, false);
}

void BKE_paint_layers_content_regions_sync(Material &ma)
{
  const auto sync_row = [&](MaterialPaintLayer &row) -> bool {
    if (row.curve_patch == nullptr) {
      return false;
    }
    const MaterialPaintLayerCurvePatch &payload = *row.curve_patch;
    const bool legacy_crop = payload.content_layout == MA_CURVE_PATCH_CONTENT_LAYOUT_FULL &&
                             (payload.content_flag & MA_CURVE_PATCH_CONTENT_CROPPED) != 0;
    if (payload.content_layout == MA_CURVE_PATCH_CONTENT_LAYOUT_FULL && !legacy_crop) {
      return false;
    }
    /* A payload that claims a layout is checked against the maps actually stored. The material's
     * current map size is deliberately not compared (changing it does not resize existing maps),
     * and the remap guard is not applied (a remapping row keeps its layout for the day the mapping
     * is removed). A Valid or Unreadable verdict keeps it; only a readable map of another size, or
     * a layout that cannot be true at all, clears it. Unreadable is not evidence of a stale
     * layout: a file map that failed to load must not lose its layout permanently. */
    PaintLayerContentRegions regions;
    const ContentRegionsStorage storage = content_regions_storage_check(ma, row, regions);
    if (storage != ContentRegionsStorage::Invalid) {
      return false;
    }
    content_regions_forget(row);
    return true;
  };

  bool changed = false;
  BKE_paint_layers_foreach(
      ma, [&](MaterialPaintLayer &layer, MaterialPaintLayer * /*parent*/) -> bool {
        changed |= sync_row(layer);
        for (MaterialPaintLayer &effect : layer.effects) {
          changed |= sync_row(effect);
        }
        for (MaterialPaintLayer &item : layer.mask_stack) {
          changed |= sync_row(item);
        }
        return true;
      });
  if (changed) {
    BKE_paint_layers_tag_edited(ma);
  }
}

bool BKE_paint_layers_content_maps_shared(Main *bmain,
                                          const Material &ma,
                                          const MaterialPaintLayer &row)
{
  bool row_has_map = false;
  for (int i = 0; i < row.channels_num; i++) {
    if (row.channels[i].image != nullptr) {
      row_has_map = true;
      break;
    }
  }
  if (!row_has_map) {
    return false;
  }

  bool shared = false;
  const auto scan_material = [&](const Material &candidate) {
    BKE_paint_layers_foreach(
        candidate,
        [&](const MaterialPaintLayer &layer, const MaterialPaintLayer * /*parent*/) -> bool {
          if (content_regions_branch_shares_map(layer, row)) {
            shared = true;
            return false;
          }
          return true;
        });
  };

  scan_material(ma);
  if (shared) {
    return true;
  }
  if (bmain == nullptr) {
    return false;
  }
  for (const Material &other : bmain->materials) {
    if (&other == &ma || !BKE_paint_layers_is_layered(other)) {
      continue;
    }
    scan_material(other);
    if (shared) {
      return true;
    }
  }
  return false;
}

void BKE_paint_layers_content_regions_set(Material &ma,
                                          MaterialPaintLayer &row,
                                          const PaintLayerContentRegions &regions)
{
  if (row.source != MA_PAINT_LAYER_SOURCE_CURVE_PATCH || row.curve_patch == nullptr) {
    return;
  }
  if (BKE_paint_layers_mapping_remaps(ma, row)) {
    return;
  }
  if (regions.layout == MA_CURVE_PATCH_CONTENT_LAYOUT_FULL) {
    BKE_paint_layers_content_regions_clear(ma, row);
    return;
  }

  MaterialPaintLayerCurvePatch &payload = *row.curve_patch;
  const int logical_side = regions.logical_side > 0 ? regions.logical_side :
                                                      content_regions_current_side(ma);

  if (regions.layout == MA_CURVE_PATCH_CONTENT_LAYOUT_SINGLE) {
    if (regions.region_num != 1 ||
        !paint_layers_content_rect_in_unit_square(regions.regions[0].logical_rect))
    {
      return;
    }
    const float *rect = regions.regions[0].logical_rect;
    for (int i = 0; i < 4; i++) {
      payload.content_rect[i] = rect[i];
    }
    payload.content_map_size = logical_side;
    payload.content_flag |= MA_CURVE_PATCH_CONTENT_CROPPED;
    payload.content_layout = MA_CURVE_PATCH_CONTENT_LAYOUT_SINGLE;
    payload.content_region_num = 1;
    payload.content_logical_side = logical_side;
    for (int i = 0; i < 4; i++) {
      payload.content_logical_rect[0][i] = rect[i];
    }
    payload.content_storage_rect[0][0] = 0.0f;
    payload.content_storage_rect[0][1] = 0.0f;
    payload.content_storage_rect[0][2] = 1.0f;
    payload.content_storage_rect[0][3] = 1.0f;
    for (int i = 1; i < MA_CURVE_PATCH_CONTENT_REGION_MAX; i++) {
      for (int j = 0; j < 4; j++) {
        payload.content_logical_rect[i][j] = 0.0f;
        payload.content_storage_rect[i][j] = 0.0f;
      }
    }
    payload.content_atlas_size[0] = round_fl_to_int((rect[2] - rect[0]) * float(logical_side));
    payload.content_atlas_size[1] = round_fl_to_int((rect[3] - rect[1]) * float(logical_side));
  }
  else if (regions.layout == MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS) {
    if (!content_regions_atlas_shape_valid(regions, logical_side)) {
      return;
    }
    payload.content_layout = MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS;
    payload.content_region_num = regions.region_num;
    for (int i = 0; i < MA_CURVE_PATCH_CONTENT_REGION_MAX; i++) {
      for (int j = 0; j < 4; j++) {
        payload.content_logical_rect[i][j] = i < regions.region_num ?
                                                 regions.regions[i].logical_rect[j] :
                                                 0.0f;
        payload.content_storage_rect[i][j] = i < regions.region_num ?
                                                 regions.regions[i].storage_rect[j] :
                                                 0.0f;
      }
    }
    payload.content_atlas_size[0] = regions.atlas_size.x;
    payload.content_atlas_size[1] = regions.atlas_size.y;
    payload.content_logical_side = logical_side;
    /* An ATLAS is not a stage-A crop: leave every stage-A field zero so an old reader reads the
     * stored atlas as a full map and the stage-A sync has nothing to erase. */
    payload.content_flag &= ~MA_CURVE_PATCH_CONTENT_CROPPED;
    for (int i = 0; i < 4; i++) {
      payload.content_rect[i] = 0.0f;
    }
    payload.content_map_size = 0;
  }
  else {
    return;
  }

  BKE_paint_layers_tag_edited(ma);
}

void BKE_paint_layers_content_regions_clear(Material &ma, MaterialPaintLayer &row)
{
  if (row.source != MA_PAINT_LAYER_SOURCE_CURVE_PATCH || row.curve_patch == nullptr) {
    return;
  }
  content_regions_forget(row);
  BKE_paint_layers_tag_edited(ma);
}

bool BKE_paint_layers_content_regions_build(const int map_side,
                                            const Span<rcti> patch_px,
                                            const int margin,
                                            PaintLayerContentRegions &r_regions,
                                            PaintLayerContentBuildInfo *r_info)
{
  return bke::paint_layers::content_atlas::layout_build(
      patch_px, map_side, r_regions, margin, r_info);
}

bool BKE_paint_layers_content_regions_apply(Material &ma,
                                            MaterialPaintLayer &row,
                                            const PaintLayerContentRegions &regions)
{
  if (row.source != MA_PAINT_LAYER_SOURCE_CURVE_PATCH || row.curve_patch == nullptr) {
    return false;
  }
  if (regions.layout == MA_CURVE_PATCH_CONTENT_LAYOUT_FULL) {
    return true;
  }
  if (BKE_paint_layers_mapping_remaps(ma, row)) {
    return false;
  }
  /* The side and map size the recording step will use: keep the pixel moves and the payload in
   * agreement instead of letting #BKE_paint_layers_content_regions_set fall back differently. */
  const int logical_side = regions.logical_side > 0 ? regions.logical_side :
                                                      content_regions_current_side(ma);
  if (logical_side <= 0 || regions.atlas_size.x <= 0 || regions.atlas_size.y <= 0) {
    return false;
  }

  /* The copies are in logical pixels, so the source maps must still be the full logical canvas. */
  PaintLayerContentRegions current;
  if (!BKE_paint_layers_content_regions_get(ma, row, current) ||
      current.layout != MA_CURVE_PATCH_CONTENT_LAYOUT_FULL ||
      !content_regions_maps_match(row, int2(logical_side, logical_side)))
  {
    return false;
  }

  Vector<PaintLayerContentCopy> copies;
  if (!content_regions_apply_copies(regions, logical_side, copies)) {
    return false;
  }

  const float4 clear{0.0f, 0.0f, 0.0f, 0.0f};
  if (!BKE_paint_layers_content_maps_repack(ma, row, regions.atlas_size, copies, clear)) {
    return false;
  }
  BKE_paint_layers_content_regions_set(ma, row, regions);
  return true;
}

bool BKE_paint_layers_content_regions_expand(Material &ma, MaterialPaintLayer &row)
{
  if (row.source != MA_PAINT_LAYER_SOURCE_CURVE_PATCH || row.curve_patch == nullptr) {
    return false;
  }

  PaintLayerContentRegions regions;
  if (!BKE_paint_layers_content_regions_get(ma, row, regions)) {
    return false;
  }
  if (regions.layout == MA_CURVE_PATCH_CONTENT_LAYOUT_FULL) {
    return true;
  }

  const int logical_side = regions.logical_side > 0 ?
                               regions.logical_side :
                               content_regions_logical_side(ma, *row.curve_patch);
  if (logical_side <= 0) {
    return false;
  }

  Vector<PaintLayerContentCopy> copies;
  if (!content_regions_expand_copies(regions, logical_side, copies)) {
    return false;
  }

  const float4 clear{0.0f, 0.0f, 0.0f, 0.0f};
  if (!BKE_paint_layers_content_maps_repack(
          ma, row, int2(logical_side, logical_side), copies, clear))
  {
    return false;
  }
  BKE_paint_layers_content_regions_clear(ma, row);
  return true;
}

}  // namespace blender
