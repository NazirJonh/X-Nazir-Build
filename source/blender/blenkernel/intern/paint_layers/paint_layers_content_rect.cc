/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * The cropped content rectangle of a Curve Patch row: recording the UV rectangle the effect
 * occupies, validating it against the maps actually stored, and reading the stored pixel size.
 *
 * A Curve Patch effect may keep its channel maps cropped to the part of the UV space it writes,
 * at the same resolution. The rectangle lives in the row's payload as DNA; every reader goes
 * through #BKE_paint_layers_content_rect_get, which checks that the flag and the rectangle still
 * describe the images in the channel records. A mismatch (an expanded map, an undo that restored a
 * full buffer) reads as "full-size map", so a stale flag can never stretch a map silently. A
 * material size change alone is not a mismatch: existing maps keep their size, and the rectangle is
 * validated against the side recorded when the crop was made. A map that cannot be read at all is
 * not a mismatch: the reader falls back to full-size, and the sync hook keeps the stored rectangle
 * rather than destroying it.
 */

#include <cmath>
#include <cstdlib>

/* Completes #ListBaseTIterator, which the range-for over the rows below needs. */
#include "BLI_listbase_iterator.hh"
#include "BLI_math_base.h"
#include "BLI_math_vector_types.hh"
#include "BLI_utildefines.h"

#include "BKE_image.hh"
#include "BKE_paint_layers.hh"

#include "IMB_imbuf_types.hh"

#include "DNA_image_types.h"
#include "DNA_material_types.h"

#include "paint_layers_content_rect.hh"

namespace blender {

namespace {

/** The map side every Curve Patch map is created at when the material names no size: the scene
 * default (`Scene::toolsettings.paint_mode.new_channel_image_size`) that the map creation path
 * falls back to. */
constexpr int PAINT_LAYERS_CONTENT_DEFAULT_MAP_SIDE = 4096;

/**
 * The logical side the content rectangle is measured against: the side recorded when the crop was
 * made, or the material's current map size for a payload written without one. Never zero.
 */
int content_rect_logical_side(const Material &ma, const MaterialPaintLayerCurvePatch &payload)
{
  if (payload.content_map_size > 0) {
    return payload.content_map_size;
  }
  if (ma.paint_layers_image_size > 0) {
    return ma.paint_layers_image_size;
  }
  return PAINT_LAYERS_CONTENT_DEFAULT_MAP_SIDE;
}

/** The side of a map produced right now by the map creation path, without a payload hint. */
int content_rect_current_side(const Material &ma)
{
  if (ma.paint_layers_image_size > 0) {
    return ma.paint_layers_image_size;
  }
  return PAINT_LAYERS_CONTENT_DEFAULT_MAP_SIDE;
}

/** The stored pixel size of \a image, or false when it has none. This acquires the image's buffer
 * (as every size query does), so a file-backed map may be loaded here: only a row that claims a
 * crop ever reaches this call. */
bool content_image_size(const Image &image, int r_size[2])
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

/** Whether the payload claims anything about a content rectangle (a crop, an area, a side). */
bool content_rect_has_state(const MaterialPaintLayerCurvePatch &payload)
{
  if ((payload.content_flag & MA_CURVE_PATCH_CONTENT_CROPPED) != 0 ||
      payload.content_map_size != 0)
  {
    return true;
  }
  for (int i = 0; i < 4; i++) {
    if (payload.content_rect[i] != 0.0f) {
      return true;
    }
  }
  return false;
}

/** What the stored maps say about the payload's rectangle. */
enum class ContentRectStorage {
  /** The flag and the rectangle describe the maps exactly. */
  Valid,
  /** A readable map contradicts the rectangle, or the rectangle itself is unusable. */
  Invalid,
  /** At least one map has no readable buffer, so nothing can be concluded about it. */
  Unreadable,
};

/**
 * Whether the payload's flag and rectangle still describe the maps stored in \a row, judged without
 * the mapping-remap rule (a remapping row keeps its stored crop for the day the mapping is
 * removed). Fills \a r_rect on success.
 */
ContentRectStorage content_rect_storage_check(const Material &ma,
                                              const MaterialPaintLayer &row,
                                              float r_rect[4])
{
  if (row.source != MA_PAINT_LAYER_SOURCE_CURVE_PATCH || row.curve_patch == nullptr) {
    return ContentRectStorage::Invalid;
  }
  const MaterialPaintLayerCurvePatch &payload = *row.curve_patch;
  if (payload.content_layout == MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS) {
    /* An ATLAS is not a stage-A crop, even if a stale flag survived: a stage-A reader must read the
     * stored atlas as a full map, never sample it through a crop mapping. */
    return ContentRectStorage::Invalid;
  }
  if ((payload.content_flag & MA_CURVE_PATCH_CONTENT_CROPPED) == 0) {
    return ContentRectStorage::Invalid;
  }
  if (!paint_layers_content_rect_has_area(payload.content_rect)) {
    return ContentRectStorage::Invalid;
  }

  const int map_side = content_rect_logical_side(ma, payload);
  const int expected_w = round_fl_to_int((payload.content_rect[2] - payload.content_rect[0]) *
                                         float(map_side));
  const int expected_h = round_fl_to_int((payload.content_rect[3] - payload.content_rect[1]) *
                                         float(map_side));
  if (expected_w <= 0 || expected_h <= 0) {
    return ContentRectStorage::Invalid;
  }

  /* Every channel record that carries a map must be the cropped map, whatever its enabled state:
   * a disabled record keeps its map and may be switched back on, so the flag has to describe it
   * too. The rectangles of all channels are one invariant, and the size within one texel of the
   * rectangle. A record with no map has no pixels to place and is skipped; a row with no maps at
   * all cannot be cropped. A record whose buffer cannot be read is not a mismatch: the stored
   * size is unknown, and concluding from a failed read would wipe the crop on an I/O failure. */
  bool found_map = false;
  bool unreadable = false;
  bool mismatch = false;
  int reference_w = 0;
  int reference_h = 0;
  for (int i = 0; i < row.channels_num; i++) {
    const MaterialPaintLayerChannel &record = row.channels[i];
    if (record.image == nullptr) {
      continue;
    }
    int size[2];
    if (!content_image_size(*record.image, size)) {
      unreadable = true;
      continue;
    }
    if (!found_map) {
      found_map = true;
      reference_w = size[0];
      reference_h = size[1];
    }
    if (std::abs(size[0] - expected_w) > 1 || std::abs(size[1] - expected_h) > 1) {
      mismatch = true;
    }
    if (std::abs(size[0] - reference_w) > 1 || std::abs(size[1] - reference_h) > 1) {
      mismatch = true;
    }
  }
  if (mismatch) {
    return ContentRectStorage::Invalid;
  }
  if (unreadable) {
    return ContentRectStorage::Unreadable;
  }
  if (!found_map) {
    return ContentRectStorage::Invalid;
  }

  for (int i = 0; i < 4; i++) {
    r_rect[i] = payload.content_rect[i];
  }
  return ContentRectStorage::Valid;
}

/** Forget the content rectangle of \a row, without tagging the material.
 *
 * #content_rect is the stage-A view of the same layout stage C stores as regions, so forgetting it
 * has to return *every* field of that layout to FULL: otherwise an A clear (a crop that no longer
 * pays off, an expand) could leave a payload still claiming a SINGLE or ATLAS layout. Keep this in
 * step with `content_regions_forget` in `paint_layers_content_regions.cc`. */
void content_rect_forget(MaterialPaintLayer &row)
{
  MaterialPaintLayerCurvePatch &payload = *row.curve_patch;
  for (int i = 0; i < 4; i++) {
    payload.content_rect[i] = 0.0f;
  }
  payload.content_flag &= ~MA_CURVE_PATCH_CONTENT_CROPPED;
  payload.content_map_size = 0;
  payload.content_layout = MA_CURVE_PATCH_CONTENT_LAYOUT_FULL;
  payload.content_region_num = 0;
  payload.content_logical_side = 0;
  payload.content_atlas_size[0] = 0;
  payload.content_atlas_size[1] = 0;
  for (int i = 0; i < MA_CURVE_PATCH_CONTENT_REGION_MAX; i++) {
    for (int j = 0; j < 4; j++) {
      payload.content_logical_rect[i][j] = 0.0f;
      payload.content_storage_rect[i][j] = 0.0f;
    }
  }
}

}  // namespace

void BKE_paint_layers_content_rect_set(Material &ma,
                                       MaterialPaintLayer &row,
                                       const float rect[4])
{
  if (row.source != MA_PAINT_LAYER_SOURCE_CURVE_PATCH || row.curve_patch == nullptr) {
    return;
  }
  /* A SINGLE region has to lie inside the unit square: #BKE_paint_layers_content_regions_get
   * refuses anything else, so recording an off-canvas rectangle would store a layout no reader
   * accepts. The shared predicate keeps the A setter and the region validator on one rule. */
  if (!paint_layers_content_rect_in_unit_square(rect)) {
    return;
  }
  if (BKE_paint_layers_mapping_remaps(ma, row)) {
    return;
  }
  MaterialPaintLayerCurvePatch &payload = *row.curve_patch;
  const int logical_side = content_rect_current_side(ma);
  for (int i = 0; i < 4; i++) {
    payload.content_rect[i] = rect[i];
  }
  payload.content_map_size = logical_side;
  payload.content_flag |= MA_CURVE_PATCH_CONTENT_CROPPED;
  /* One layout, two views: the stage-A rectangle is region 0 of a SINGLE layout, so a later
   * regions_get cannot read a stale side or a leftover ATLAS. This mirrors the SINGLE branch of
   * #BKE_paint_layers_content_regions_set. */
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
  BKE_paint_layers_tag_edited(ma);
}

bool BKE_paint_layers_content_rect_get(const Material &ma,
                                       const MaterialPaintLayer &row,
                                       float r_rect[4])
{
  if (content_rect_storage_check(ma, row, r_rect) != ContentRectStorage::Valid) {
    return false;
  }
  /* A remapping row reads its maps through a user transform; the crop composition assumes the raw
   * content UV, so a crop must not apply then (see the sampling section of the design). The stored
   * crop is kept, not cleared: removing the mapping makes it apply again. */
  if (BKE_paint_layers_mapping_remaps(ma, row)) {
    return false;
  }
  return true;
}

bool BKE_paint_layers_content_rect_get_unchecked(const Material &ma,
                                                 const MaterialPaintLayer &row,
                                                 float r_rect[4])
{
  if (row.source != MA_PAINT_LAYER_SOURCE_CURVE_PATCH || row.curve_patch == nullptr) {
    return false;
  }
  const MaterialPaintLayerCurvePatch &payload = *row.curve_patch;
  if (payload.content_layout == MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS) {
    /* See #BKE_paint_layers_content_rect_get: an atlas is never a stage-A crop. */
    return false;
  }
  if ((payload.content_flag & MA_CURVE_PATCH_CONTENT_CROPPED) == 0) {
    return false;
  }
  if (!paint_layers_content_rect_has_area(payload.content_rect)) {
    return false;
  }
  /* A remapping row reads its maps through a user transform; the crop composition assumes the raw
   * content UV, so a crop must not apply then (see #BKE_paint_layers_content_rect_get). */
  if (BKE_paint_layers_mapping_remaps(ma, row)) {
    return false;
  }
  for (int i = 0; i < 4; i++) {
    r_rect[i] = payload.content_rect[i];
  }
  return true;
}

void BKE_paint_layers_content_rect_sync(Material &ma, const bool content_regions_prevalidated)
{
  const auto sync_row = [&](MaterialPaintLayer &row) -> bool {
    if (row.curve_patch == nullptr) {
      return false;
    }
    MaterialPaintLayerCurvePatch &payload = *row.curve_patch;
    if (payload.content_layout == MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS) {
      /* An ATLAS is the region sync's to judge: it is not a stage-A crop, so even a stale CROPPED
       * bit on it must not wipe the whole layout through the A path. */
      return false;
    }
    if (content_regions_prevalidated &&
        payload.content_layout != MA_CURVE_PATCH_CONTENT_LAYOUT_FULL)
    {
      /* #BKE_paint_layers_content_regions_sync runs first in
       * #BKE_paint_layers_regenerate_tagged and has already judged this SINGLE layout against the
       * stored maps, clearing a stale one to FULL. Re-checking it here would acquire every channel
       * map a second time for the same cropped row. Only a FULL payload is still this sync's own. */
      return false;
    }
    if (!content_rect_has_state(payload)) {
      return false;
    }
    /* Only a Curve Patch row can be cropped, and the rectangle has to describe the maps actually
     * stored. The material's current map size is deliberately not compared: changing it does not
     * resize existing maps, so the stored rectangle -- measured against the side recorded in the
     * payload -- stays valid until the maps themselves are replaced. A row whose stored maps no
     * longer match the rectangle reads as full-size; the stored fields are cleared so the file
     * stops claiming a crop. The maps themselves are left untouched -- a load or an undo has
     * already given them the size they have. */
    bool keep = row.source == MA_PAINT_LAYER_SOURCE_CURVE_PATCH;
    if (keep) {
      float rect[4];
      const ContentRectStorage storage = content_rect_storage_check(ma, row, rect);
      /* An unreadable map is not evidence of a stale crop: a file map that failed to load must not
       * lose its rectangle, or the next save would make the loss permanent. The next sync that can
       * read the map decides. */
      keep = storage == ContentRectStorage::Valid || storage == ContentRectStorage::Unreadable;
    }
    if (keep) {
      return false;
    }
    content_rect_forget(row);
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

void BKE_paint_layers_content_rect_clear(Material &ma, MaterialPaintLayer &row)
{
  if (row.curve_patch == nullptr) {
    return;
  }
  content_rect_forget(row);
  BKE_paint_layers_tag_edited(ma);
}

int2 BKE_paint_layers_content_pixel_size(const Material &ma, const MaterialPaintLayer &row)
{
  UNUSED_VARS(ma);
  for (int i = 0; i < row.channels_num; i++) {
    const Image *image = row.channels[i].image;
    if (image == nullptr) {
      continue;
    }
    int size[2];
    if (content_image_size(*image, size)) {
      return int2(size[0], size[1]);
    }
  }
  return int2(0);
}

}  // namespace blender
