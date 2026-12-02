/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * The curvature level ladder beside a Curvature atlas: L1..L7 are half-resolution copies of L0
 * (the atlas) down to four texels, generated from the atlas's own tiles. The generators and the
 * blur read them as one ladder, so this file only builds, validates and releases them; it never
 * renders and never touches a node tree.
 */

#include "BKE_mesh_maps.hh"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <utility>

#include "BLI_index_range.hh"
#include "BLI_listbase.h"
#include "BLI_listbase_iterator.hh"
#include "BLI_math_vector.h"
#include "BLI_set.hh"
#include "BLI_span.hh"
#include "BLI_string.h"
#include "BLI_utildefines.h"
#include "BLI_vector.hh"

#include "CLG_log.h"

#include "BKE_image.hh"
#include "BKE_lib_id.hh"
#include "BKE_main.hh"
#include "BKE_paint_layers.hh"

#include "IMB_imbuf_types.hh"

#include "DNA_image_types.h"
#include "DNA_material_types.h"

namespace blender {

namespace {

static CLG_LogRef LOG = {"bke.mesh_maps"};

/** The side the ladder stops shrinking at. */
constexpr int CURVATURE_LEVEL_MIN_SIZE = 4;
/** Level 0 is the atlas itself, so the copies are 1..N. */
constexpr int CURVATURE_LEVELS_NUM = PAINT_LAYERS_CURVATURE_LEVELS_NUM;

/** Why an atlas cannot yield a ladder. The ladder shrinks one square side, so both a non-square
 * atlas and UDIM tiles of different sizes have no well-defined half-resolution copy. */
enum class CurvatureLevelsRefusal {
  None,
  NotSquare,
  TileSizesDiffer,
};

/** Why \a atlas cannot build a ladder, or #None when it can. Reads sizes only; the pixels are the
 * builder's concern. */
CurvatureLevelsRefusal curvature_levels_refusal(const Image &atlas)
{
  /* The image API reads through a mutable handle; the query itself never writes the image. */
  Image *mutable_atlas = const_cast<Image *>(&atlas);
  int width = 0;
  int height = 0;
  BKE_image_get_size(mutable_atlas, nullptr, &width, &height);
  if (width <= 0 || width != height) {
    return CurvatureLevelsRefusal::NotSquare;
  }
  if (atlas.source != IMA_SRC_TILED) {
    return CurvatureLevelsRefusal::None;
  }
  for (const ImageTile &tile : atlas.tiles) {
    ImageUser iuser;
    BKE_imageuser_default(&iuser);
    iuser.tile = tile.tile_number;
    int tile_width = 0;
    int tile_height = 0;
    BKE_image_get_size(mutable_atlas, &iuser, &tile_width, &tile_height);
    if (tile_width != width || tile_height != height) {
      return CurvatureLevelsRefusal::TileSizesDiffer;
    }
  }
  return CurvatureLevelsRefusal::None;
}

/** The atlas versions whose refusal was already said out loud, so a regen does not repeat it. */
Set<std::pair<uint64_t, uint64_t>> &curvature_levels_refused_atlases()
{
  static Set<std::pair<uint64_t, uint64_t>> refused;
  return refused;
}

std::mutex &curvature_levels_refused_mutex()
{
  static std::mutex mutex;
  return mutex;
}

std::pair<uint64_t, uint64_t> curvature_levels_atlas_key(const Image &atlas)
{
  const uint64_t pixel_version = (atlas.runtime != nullptr) ?
                                     atlas.runtime->pixel_version.load(std::memory_order_relaxed) :
                                     0;
  return {atlas.id.session_uid, pixel_version};
}

void curvature_levels_refusal_report(const Image &atlas, const CurvatureLevelsRefusal refusal)
{
  {
    std::lock_guard<std::mutex> lock(curvature_levels_refused_mutex());
    /* Set::add answers false when the key was already there: one message per atlas version. */
    if (!curvature_levels_refused_atlases().add(curvature_levels_atlas_key(atlas))) {
      return;
    }
  }
  if (refusal == CurvatureLevelsRefusal::NotSquare) {
    CLOG_WARN(&LOG,
              "Curvature atlas '%s' is not square: the level ladder cannot repeat one side, so "
              "the bands read the atlas alone",
              atlas.id.name + 2);
  }
  else {
    CLOG_WARN(&LOG,
              "Curvature atlas '%s' has UDIM tiles of different sizes: the level ladder cannot "
              "repeat the base tile's side, so the bands read the atlas alone",
              atlas.id.name + 2);
  }
}

/** The side level \a level of an atlas with side \a atlas_size has. */
int curvature_level_size(const int atlas_size, const int level)
{
  return std::max(CURVATURE_LEVEL_MIN_SIZE, atlas_size >> level);
}

/** Read \a tile_number's R channel as [0, 1] floats; \a expected_size is the tile's side.
 * A negative \a tile_number reads a non-tiled image's single buffer. */
bool read_tile_red(Image &image,
                   const int tile_number,
                   const int expected_size,
                   MutableSpan<float> r_values)
{
  ImageUser iuser;
  ImageUser *iuser_p = nullptr;
  if (tile_number >= 0) {
    BKE_imageuser_default(&iuser);
    iuser.tile = tile_number;
    iuser_p = &iuser;
  }

  void *lock = nullptr;
  ImBuf *ibuf = BKE_image_acquire_ibuf(&image, iuser_p, &lock);
  bool ok = false;
  if (ibuf != nullptr && ibuf->x == expected_size && ibuf->y == expected_size) {
    const int64_t count = int64_t(expected_size) * expected_size;
    if (const float *float_pixels = ibuf->float_data()) {
      for (const int64_t i : IndexRange(count)) {
        r_values[i] = float_pixels[i * 4];
      }
      ok = true;
    }
    else if (const unsigned char *byte_pixels = ibuf->byte_data()) {
      for (const int64_t i : IndexRange(count)) {
        r_values[i] = float(byte_pixels[i * 4]) / 255.0f;
      }
      ok = true;
    }
  }
  BKE_image_release_ibuf(&image, ibuf, lock);
  return ok;
}

/**
 * Box-filter \a source's R channel into \a dest's byte R=G=B with an opaque alpha. A tile whose
 * side did not halve exactly (the atlas side is not a power of two) samples the source box it
 * covers, so the last texel never falls off the edge.
 */
bool write_level_tile(Image &source,
                      Image &dest,
                      const int tile_number,
                      const int source_size,
                      const int dest_size)
{
  Vector<float> source_values(int64_t(source_size) * source_size);
  if (!read_tile_red(source, tile_number, source_size, source_values)) {
    return false;
  }

  ImageUser iuser;
  ImageUser *iuser_p = nullptr;
  if (tile_number >= 0) {
    BKE_imageuser_default(&iuser);
    iuser.tile = tile_number;
    iuser_p = &iuser;
  }

  void *lock = nullptr;
  ImBuf *ibuf = BKE_image_acquire_ibuf(&dest, iuser_p, &lock);
  bool ok = ibuf != nullptr && ibuf->x == dest_size && ibuf->y == dest_size;
  if (ok) {
    unsigned char *pixels = ibuf->byte_data_for_write();
    ok = pixels != nullptr;
    for (int y = 0; ok && y < dest_size; y++) {
      const int sy0 = int((int64_t(y) * source_size) / dest_size);
      const int sy1 = std::max(sy0 + 1, int((int64_t(y + 1) * source_size) / dest_size));
      for (int x = 0; x < dest_size; x++) {
        const int sx0 = int((int64_t(x) * source_size) / dest_size);
        const int sx1 = std::max(sx0 + 1, int((int64_t(x + 1) * source_size) / dest_size));
        float sum = 0.0f;
        for (int sy = sy0; sy < sy1; sy++) {
          for (int sx = sx0; sx < sx1; sx++) {
            sum += source_values[int64_t(sy) * source_size + sx];
          }
        }
        const float average = sum / float((sx1 - sx0) * (sy1 - sy0));
        const unsigned char value = static_cast<unsigned char>(
            std::clamp(std::lround(average * 255.0f), 0L, 255L));
        const int64_t index = (int64_t(y) * dest_size + x) * 4;
        pixels[index + 0] = value;
        pixels[index + 1] = value;
        pixels[index + 2] = value;
        pixels[index + 3] = 255;
      }
    }
    if (ok) {
      BKE_image_mark_dirty(&dest, ibuf);
    }
  }
  BKE_image_release_ibuf(&dest, ibuf, lock);
  return ok;
}

/** Add \a tile_number to \a image, generated like its base tile. */
bool level_tile_ensure(Image &image, const int tile_number)
{
  if (BKE_image_get_tile(&image, tile_number) != nullptr) {
    return true;
  }
  ImageTile *base = static_cast<ImageTile *>(image.tiles.first);
  if (base == nullptr) {
    return false;
  }
  /* #BKE_image_add_tile keeps the list sorted only when it already is. */
  BKE_image_sort_tiles(&image);
  ImageTile *tile = BKE_image_add_tile(&image, tile_number, nullptr);
  if (tile == nullptr) {
    return false;
  }
  tile->gen_x = base->gen_x;
  tile->gen_y = base->gen_y;
  tile->gen_type = base->gen_type;
  tile->gen_flag = base->gen_flag;
  tile->gen_depth = base->gen_depth;
  copy_v4_v4(tile->gen_color, base->gen_color);
  if (!BKE_image_fill_tile(&image, tile)) {
    BKE_image_remove_tile(&image, tile);
    return false;
  }
  return true;
}

/** A fresh level image: an eight-bit, Non-Color data map the stack owns, tiled like its source. */
Image *level_image_create(Main &bmain,
                          const Material &ma,
                          const int level,
                          const int size,
                          const bool tiled)
{
  char name[64];
  SNPRINTF(name, "%s Curvature L%d", ma.id.name + 2, level);
  const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *image = BKE_image_add_generated(&bmain,
                                         unsigned(size),
                                         unsigned(size),
                                         name,
                                         /*depth*/ 32,
                                         /*floatbuf*/ false,
                                         IMA_GENTYPE_BLANK,
                                         black,
                                         /*stereo3d*/ false,
                                         /*is_data*/ true,
                                         tiled);
  if (image == nullptr) {
    return nullptr;
  }
  image->alpha_mode = IMA_ALPHA_STRAIGHT;
  /* A curvature ladder entry is a data map: its value is the texel, not a colour. */
  STRNCPY(image->colorspace_settings.name, "Non-Color");
  BKE_paint_layers_image_mark_internal(*image);
  return image;
}

/** Build one level from \a source, or free it and return null when a tile cannot be written. */
Image *level_build(Main &bmain, const Material &ma, Image &source, const int level)
{
  int source_size_x = 0;
  int source_size_y = 0;
  BKE_image_get_size(&source, nullptr, &source_size_x, &source_size_y);
  if (source_size_x <= 0 || source_size_x != source_size_y) {
    return nullptr;
  }
  const bool tiled = source.source == IMA_SRC_TILED;
  const int dest_size = curvature_level_size(source_size_x, level);
  Image *dest = level_image_create(bmain, ma, level, dest_size, tiled);
  if (dest == nullptr) {
    return nullptr;
  }

  if (!tiled) {
    /* A plain image has one buffer, so its ladder is one buffer too. */
    if (!write_level_tile(source, *dest, -1, source_size_x, dest_size)) {
      BKE_id_free(&bmain, &dest->id);
      return nullptr;
    }
    BKE_image_partial_update_mark_full_update(dest);
    return dest;
  }

  for (const ImageTile &source_tile : source.tiles) {
    if (!level_tile_ensure(*dest, source_tile.tile_number) ||
        !write_level_tile(source, *dest, source_tile.tile_number, source_size_x, dest_size))
    {
      BKE_id_free(&bmain, &dest->id);
      return nullptr;
    }
  }
  BKE_image_partial_update_mark_full_update(dest);
  return dest;
}

/** A level the slot let go while another user -- the generated graph's Image Texture node -- still
 * held it. It is freed by #BKE_mesh_maps_curvature_levels_purge once that user goes. */
struct PendingLevelFree {
  uint64_t session_uid;
};

/** The levels waiting for their last user to go, and the guard of the table. */
Vector<PendingLevelFree> &pending_level_frees()
{
  static Vector<PendingLevelFree> pending;
  return pending;
}

std::mutex &pending_level_frees_mutex()
{
  static std::mutex mutex;
  return mutex;
}

/** Whether \a image is held by nothing at all: no user, no fake user, not linked. */
bool level_is_unused(const Image &image)
{
  return image.id.us <= 0 && ID_FAKE_USERS(&image.id) == 0 && !ID_IS_LINKED(&image.id);
}

}  // namespace

bool BKE_mesh_maps_curvature_levels_ensure(Main &bmain,
                                           Material &ma,
                                           MaterialMeshMapSlot &slot)
{
  if (slot.type != MA_MESH_MAP_CURVATURE || slot.image == nullptr) {
    return false;
  }
  if (BKE_mesh_maps_curvature_levels_valid(slot)) {
    return true;
  }

  BKE_mesh_maps_curvature_levels_clear(&bmain, slot);
  const CurvatureLevelsRefusal refusal = curvature_levels_refusal(*slot.image);
  if (refusal != CurvatureLevelsRefusal::None) {
    curvature_levels_refusal_report(*slot.image, refusal);
    return false;
  }
  /* Every level is a copy of the atlas itself at its own half-resolution side; chaining one level
   * off the previous one would apply the halving twice and drift from the atlas' pixels. */
  for (int level = 1; level <= CURVATURE_LEVELS_NUM; level++) {
    Image *image = level_build(bmain, ma, *slot.image, level);
    if (image == nullptr) {
      BKE_mesh_maps_curvature_levels_clear(&bmain, slot);
      return false;
    }
    slot.curvature_levels[level - 1] = image;
    id_us_plus(&image->id);
    /* The image was born with a user and #id_us_plus added the slot's: release the birth
     * reference, so the slot owns exactly one user and #clear can free the image when nothing
     * else shares it. */
    id_us_min(&image->id);
  }
  /* The identity of the atlas the ladder was built from: derived state, so a load with a new
   * session uid or a rewritable atlas' moved pixel version rebuilds instead of trusting sizes. */
  slot.curvature_levels_source_uid = slot.image->id.session_uid;
  slot.curvature_levels_source_pixel_version = (slot.image->runtime != nullptr) ?
                                                   slot.image->runtime->pixel_version.load(
                                                       std::memory_order_relaxed) :
                                                   0;
  return true;
}

void BKE_mesh_maps_curvature_levels_clear(Main *bmain, MaterialMeshMapSlot &slot)
{
  /* Detach the whole ladder before any free: while an Image's ID is going the slot must not name
   * it, nor the levels still waiting to be freed. */
  Image *released[CURVATURE_LEVELS_NUM] = {};
  int released_num = 0;
  for (Image *&image : slot.curvature_levels) {
    if (image != nullptr) {
      Image *detached = image;
      image = nullptr;
      id_us_min(&detached->id);
      released[released_num++] = detached;
    }
  }
  slot.curvature_levels_source_uid = 0;
  slot.curvature_levels_source_pixel_version = 0;
  if (bmain == nullptr) {
    /* Without a database the caller only drops the users; the database that owns the images frees
     * them with itself. */
    return;
  }
  Vector<PendingLevelFree> deferred;
  for (const int i : IndexRange(released_num)) {
    Image *image = released[i];
    if (!BKE_id_is_in_main(bmain, &image->id)) {
      /* Another database owns it and frees it with itself. */
      continue;
    }
    /* A level the slot alone owned goes now. A level the generated graph still reads keeps its
     * user until that pass rebuilds the tree; the purge at the end of the pass frees it then. */
    if (level_is_unused(*image)) {
      BKE_id_free(bmain, &image->id);
      continue;
    }
    /* A linked or fake-user image is kept on purpose, so it needs no wait list. */
    if (!ID_IS_LINKED(&image->id) && ID_FAKE_USERS(&image->id) == 0) {
      deferred.append({image->id.session_uid});
    }
  }
  if (!deferred.is_empty()) {
    std::lock_guard<std::mutex> lock(pending_level_frees_mutex());
    pending_level_frees().extend(deferred);
  }
}

void BKE_mesh_maps_curvature_levels_purge(Main &bmain)
{
  std::lock_guard<std::mutex> lock(pending_level_frees_mutex());
  Vector<PendingLevelFree> &pending = pending_level_frees();
  if (pending.is_empty()) {
    return;
  }

  Set<uint64_t> wanted;
  for (const PendingLevelFree &entry : pending) {
    wanted.add(entry.session_uid);
  }
  Vector<Image *> to_free;
  Set<uint64_t> found;
  Set<uint64_t> freed;
  for (Image &image : bmain.images) {
    const uint64_t session_uid = image.id.session_uid;
    if (!wanted.contains(session_uid)) {
      continue;
    }
    found.add(session_uid);
    if (level_is_unused(image)) {
      to_free.append(&image);
      freed.add(session_uid);
    }
  }
  for (Image *image : to_free) {
    BKE_id_free(&bmain, &image->id);
  }

  /* A freed entry is done; a level still in \a bmain keeps waiting for the user that holds it; one
   * no longer there was freed by another path or belongs to another database, and its owner frees
   * it with itself. */
  Vector<PendingLevelFree> kept;
  for (const PendingLevelFree &entry : pending) {
    if (!freed.contains(entry.session_uid) && found.contains(entry.session_uid)) {
      kept.append(entry);
    }
  }
  pending.clear();
  pending.extend(kept);
}

Image *BKE_mesh_maps_curvature_level_image(const MaterialMeshMapSlot &slot, const int level)
{
  if (level == 0) {
    return slot.image;
  }
  if (level < 1 || level > CURVATURE_LEVELS_NUM) {
    return nullptr;
  }
  return slot.curvature_levels[level - 1];
}

bool BKE_mesh_maps_curvature_levels_valid(const MaterialMeshMapSlot &slot)
{
  Image *atlas = slot.image;
  if (atlas == nullptr) {
    return false;
  }
  /* The identity key, not only the sizes: a rail that a load blanked or an in-place rebake left
   * behind still measures right, so the atlas it was derived from has to match too. */
  if (slot.curvature_levels_source_uid != atlas->id.session_uid) {
    return false;
  }
  const uint64_t atlas_pixel_version = (atlas->runtime != nullptr) ?
                                           atlas->runtime->pixel_version.load(
                                               std::memory_order_relaxed) :
                                           0;
  if (slot.curvature_levels_source_pixel_version != atlas_pixel_version) {
    return false;
  }
  int atlas_w = 0;
  int atlas_h = 0;
  BKE_image_get_size(atlas, nullptr, &atlas_w, &atlas_h);
  if (atlas_w <= 0 || atlas_w != atlas_h) {
    return false;
  }
  const bool atlas_tiled = atlas->source == IMA_SRC_TILED;
  const int atlas_tiles_num = BLI_listbase_count(&atlas->tiles);
  for (int level = 1; level <= CURVATURE_LEVELS_NUM; level++) {
    Image *image = slot.curvature_levels[level - 1];
    if (image == nullptr) {
      return false;
    }
    int width = 0;
    int height = 0;
    BKE_image_get_size(image, nullptr, &width, &height);
    const int expected = curvature_level_size(atlas_w, level);
    if (width != expected || height != expected) {
      return false;
    }
    /* A level is a data map the stack owns, with the atlas' tiling and its exact tile set: a
     * user's image or one rebuilt from another layout cannot pass for the ladder. */
    if ((image->flag & IMA_PAINT_LAYER_INTERNAL_MAP) == 0) {
      return false;
    }
    if (!STREQ(image->colorspace_settings.name, "Non-Color")) {
      return false;
    }
    if ((image->source == IMA_SRC_TILED) != atlas_tiled) {
      return false;
    }
    int image_tiles_num = 0;
    for (const ImageTile &atlas_tile : atlas->tiles) {
      if (BKE_image_get_tile(image, atlas_tile.tile_number) == nullptr) {
        return false;
      }
      image_tiles_num++;
    }
    if (image_tiles_num != atlas_tiles_num) {
      return false;
    }
  }
  return true;
}

void BKE_mesh_maps_curvature_levels_ensure_material(Main &bmain, Material &ma)
{
  for (MaterialMeshMapSlot &slot : ma.mesh_map_slots) {
    if (slot.type != MA_MESH_MAP_CURVATURE || slot.image == nullptr) {
      continue;
    }
    BKE_mesh_maps_curvature_levels_ensure(bmain, ma, slot);
  }
}

}  // namespace blender
