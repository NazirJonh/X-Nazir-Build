/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * The curvature level ladder beside a Curvature atlas: L1..L7 are the atlas's deviation from flat
 * (R - 0.5) blurred at the detail radii [1, 2, 4, 8, 16, 32, 64] texels at 2K, scaled to the
 * atlas tile's resolution, padded across uncovered texels and stored as an eight-bit response.
 * The generators read them as one ladder, so this file only builds, validates and releases them;
 * it never renders and never touches a node tree.
 *
 * A level stores `clamp(response, -1, 1)` in R=G=B as `0.5 + 0.5 * response` with an opaque
 * alpha, where `response = blurred_deviation * 2*sqrt(2) * size_2k`. The gained response is
 * averaged `step x step` before the clamp: a cell holding both saturated and weak texels keeps its
 * strength instead of averaging one and zero down to half. Clamping before storing still keeps the
 * eight-bit noise of the deviation from being multiplied by the gain (up to 90 at size 32), but
 * only after the coarsen has done its averaging.
 */

#include "BKE_mesh_maps.hh"

#include <algorithm>
#include <array>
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

/** The radii of L1..L7 in texels at 2K; a level's texel radius scales from the atlas tile side. */
constexpr std::array<int, PAINT_LAYERS_CURVATURE_LEVELS_NUM> CURVATURE_LEVEL_SIZES_2K = {
    1, 2, 4, 8, 16, 32, 64};
/** Level 0 is the atlas itself, so the copies are 1..N. */
constexpr int CURVATURE_LEVELS_NUM = PAINT_LAYERS_CURVATURE_LEVELS_NUM;
/** Three box passes per axis approximate the Gaussian tail of the reference blur. */
constexpr int CURVATURE_BLUR_BOX_PASSES = 3;
/** The empirical gain that keeps a wide blur's flattened deviation visible. */
constexpr double CURVATURE_RESPONSE_GAIN = 2.0 * 1.41421356237309504880;

/** Why an atlas cannot yield a ladder. The stored level repeats one side for every tile, so both
 * a non-square atlas and UDIM tiles of different sizes have no single well-defined level side. */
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
  /* Unequal UDIM tiles would need a per-tile radius and step inside one level image. The levels
   * are uniform per tile for now, so such an atlas is refused. */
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
              "Curvature atlas '%s' is not square: the level ladder repeats one side, so the "
              "bands read the atlas alone",
              atlas.id.name + 2);
  }
  else {
    CLOG_WARN(&LOG,
              "Curvature atlas '%s' has UDIM tiles of different sizes: the level ladder is built "
              "per tile from one shared side, so the bands read the atlas alone",
              atlas.id.name + 2);
  }
}

/** \a value rounded up to a power of two (1 stays 1). */
int next_power_of_two(const int value)
{
  int result = 1;
  while (result < value) {
    result <<= 1;
  }
  return result;
}

/** The level's blur radius in texels of a tile \a tile_size wide: the 2K radius scaled down. */
int curvature_level_radius(const int size_2k, const int tile_size)
{
  return std::max(int(std::lround(double(size_2k) * double(tile_size) / 2048.0)), 1);
}

/** How many texels one stored texel of the level spans; a power of two dividing the tile. */
int curvature_level_step(const int radius, const int tile_width, const int tile_height)
{
  int step = next_power_of_two(std::max(radius / 2, 1));
  while (step > 1 && ((tile_width % step) != 0 || (tile_height % step) != 0)) {
    step /= 2;
  }
  return step;
}

/** The side of a stored level tile: the tile side coarsened by \a step. */
int curvature_level_side(const int tile_size, const int step)
{
  return (tile_size + step - 1) / step;
}

/** A tile read from the atlas: deviations from flat plus the alpha coverage. */
struct TileDeviation {
  Vector<float> values;
  Vector<uint8_t> covered;
};

/** Read \a tile_number's R channel as a deviation from 0.5 and its alpha as coverage; a negative
 * \a tile_number reads a non-tiled image's single buffer. */
bool read_tile_deviation(Image &image,
                         const int tile_number,
                         const int expected_size,
                         TileDeviation &tile)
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
    tile.values.resize(count);
    tile.covered.resize(count);
    if (const float *float_pixels = ibuf->float_data()) {
      for (const int64_t i : IndexRange(count)) {
        tile.values[i] = float_pixels[i * 4] - 0.5f;
        tile.covered[i] = float_pixels[i * 4 + 3] >= 0.5f ? 1 : 0;
      }
      ok = true;
    }
    else if (const unsigned char *byte_pixels = ibuf->byte_data()) {
      const float scale = 1.0f / 255.0f;
      for (const int64_t i : IndexRange(count)) {
        tile.values[i] = float(byte_pixels[i * 4]) * scale - 0.5f;
        tile.covered[i] = float(byte_pixels[i * 4 + 3]) * scale >= 0.5f ? 1 : 0;
      }
      ok = true;
    }
  }
  BKE_image_release_ibuf(&image, ibuf, lock);
  return ok;
}

/** Give every uncovered texel the deviation of its nearest covered texel inside the same tile,
 * expanding through the uncovered region; a tile with no covered texel flattens to zero. */
void pad_tile_deviation(Vector<float> &values, Vector<uint8_t> &covered, const int size)
{
  const int64_t count = int64_t(size) * size;
  int64_t covered_count = 0;
  for (const int64_t i : IndexRange(count)) {
    covered_count += covered[i];
  }
  if (covered_count == 0) {
    for (float &value : values) {
      value = 0.0f;
    }
    return;
  }
  if (covered_count == count) {
    return;
  }

  /* Seed from the covered texels that touch an uncovered one; expanding only through the uncovered
   * region keeps the queue near the island borders instead of copying the whole covered plate. */
  Vector<int64_t> queue;
  const auto has_uncovered_neighbor = [&](const int64_t index) {
    const int x = int(index % size);
    const int y = int(index / size);
    return (x > 0 && !covered[index - 1]) || (x + 1 < size && !covered[index + 1]) ||
           (y > 0 && !covered[index - size]) || (y + 1 < size && !covered[index + size]);
  };
  for (const int64_t i : IndexRange(count)) {
    if (covered[i] && has_uncovered_neighbor(i)) {
      queue.append(i);
    }
  }

  const auto visit = [&](const int64_t neighbor, const float value) {
    if (covered[neighbor]) {
      return;
    }
    covered[neighbor] = 1;
    values[neighbor] = value;
    queue.append(neighbor);
  };
  for (int64_t head = 0; head < queue.size(); head++) {
    const int64_t index = queue[head];
    const int x = int(index % size);
    const int y = int(index / size);
    const float value = values[index];
    if (x > 0) {
      visit(index - 1, value);
    }
    if (x + 1 < size) {
      visit(index + 1, value);
    }
    if (y > 0) {
      visit(index - size, value);
    }
    if (y + 1 < size) {
      visit(index + size, value);
    }
  }
}

/** One horizontal box pass; texels outside the tile read as zero (the edge normalization later
 * divides by the share of the window that fell inside). */
void box_blur_pass_x(const Vector<float> &source,
                     Vector<float> &destination,
                     const int size,
                     const int radius)
{
  const float divisor = float(2 * radius + 1);
  for (int y = 0; y < size; y++) {
    const float *row = source.data() + int64_t(y) * size;
    float *out = destination.data() + int64_t(y) * size;
    float sum = 0.0f;
    const int last_first = std::min(radius + 1, size);
    for (int x = 0; x < last_first; x++) {
      sum += row[x];
    }
    for (int x = 0; x < size; x++) {
      out[x] = sum / divisor;
      const int next = x + radius + 1;
      if (next < size) {
        sum += row[next];
      }
      const int remove = x - radius;
      if (remove >= 0) {
        sum -= row[remove];
      }
    }
  }
}

/** One vertical box pass; texels outside the tile read as zero. */
void box_blur_pass_y(const Vector<float> &source,
                     Vector<float> &destination,
                     const int size,
                     const int radius)
{
  const float divisor = float(2 * radius + 1);
  for (int x = 0; x < size; x++) {
    float sum = 0.0f;
    const int last_first = std::min(radius + 1, size);
    for (int first_y = 0; first_y < last_first; first_y++) {
      sum += source[int64_t(first_y) * size + x];
    }
    for (int y = 0; y < size; y++) {
      destination[int64_t(y) * size + x] = sum / divisor;
      const int next = y + radius + 1;
      if (next < size) {
        sum += source[int64_t(next) * size + x];
      }
      const int remove = y - radius;
      if (remove >= 0) {
        sum -= source[int64_t(remove) * size + x];
      }
    }
  }
}

/** The share of the repeated box window at each texel that falls inside a line \a length long:
 * one from three radii in. Dividing the zero-padded blur by it keeps the tile edge at full
 * value. */
Vector<double> window_inside(const int length, const int radius)
{
  const double window = double(2 * radius + 1);
  Vector<double> weights;
  weights.resize(length);
  for (double &weight : weights) {
    weight = 1.0;
  }
  Vector<double> prefix;
  prefix.resize(length + 1);
  for (int pass = 0; pass < CURVATURE_BLUR_BOX_PASSES; pass++) {
    prefix[0] = 0.0;
    for (int i = 0; i < length; i++) {
      prefix[i + 1] = prefix[i] + weights[i];
    }
    const auto total_at = [&](const int end) {
      return prefix[std::clamp(end, 0, length)];
    };
    for (int texel = 0; texel < length; texel++) {
      const int first = std::max(texel - radius, 0);
      weights[texel] = (total_at(texel + radius + 1) - total_at(first)) / window;
    }
  }
  return weights;
}

/** Three box passes per axis and the edge normalization, in place. */
void blur_tile(Vector<float> &values, const int size, const int radius)
{
  Vector<float> scratch;
  scratch.resize(values.size());
  for (int pass = 0; pass < CURVATURE_BLUR_BOX_PASSES; pass++) {
    box_blur_pass_x(values, scratch, size, radius);
    std::swap(values, scratch);
  }
  for (int pass = 0; pass < CURVATURE_BLUR_BOX_PASSES; pass++) {
    box_blur_pass_y(values, scratch, size, radius);
    std::swap(values, scratch);
  }

  const Vector<double> weights = window_inside(size, radius);
  for (int y = 0; y < size; y++) {
    for (int x = 0; x < size; x++) {
      values[int64_t(y) * size + x] /= float(weights[x] * weights[y]);
    }
  }
}

/** Average the gained response over \a step x step cells (clipping the last row and column), then
 * clamp to [-1, 1] and encode it as `0.5 + 0.5 * response`, so half is neutral and one is a full
 * positive response. The clamp comes after the average: a cell mixing saturated and weak texels
 * must keep its full strength, not the average of one and zero. */
void coarsen_response(const Vector<float> &blurred,
                      const int source_size,
                      const int step,
                      const int destination_size,
                      const double gain,
                      MutableSpan<unsigned char> encoded)
{
  const auto encode = [](const float response) {
    const float clamped = float(std::clamp(double(response), -1.0, 1.0));
    const double value = std::clamp(0.5 + 0.5 * double(clamped), 0.0, 1.0) * 255.0;
    return static_cast<unsigned char>(std::lround(value));
  };
  for (int cell_y = 0; cell_y < destination_size; cell_y++) {
    const int y0 = cell_y * step;
    const int y1 = std::min(y0 + step, source_size);
    for (int cell_x = 0; cell_x < destination_size; cell_x++) {
      const int x0 = cell_x * step;
      const int x1 = std::min(x0 + step, source_size);
      double sum = 0.0;
      int count = 0;
      for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
          /* The gain is applied before the average and the clamp stays out of the sum. */
          sum += double(blurred[int64_t(y) * source_size + x]) * gain;
          count++;
        }
      }
      encoded[int64_t(cell_y) * destination_size + cell_x] = encode(count > 0 ?
                                                                       float(sum / count) :
                                                                       0.0f);
    }
  }
}

/**
 * Build one level tile from \a source's \a tile_number: pad, blur, coarsen and write the encoded
 * response into \a dest's matching tile with an opaque alpha.
 */
bool write_level_tile(Image &source,
                      Image &dest,
                      const int tile_number,
                      const int source_size,
                      const int radius,
                      const int step,
                      const int size_2k,
                      const int dest_size)
{
  TileDeviation tile;
  if (!read_tile_deviation(source, tile_number, source_size, tile)) {
    return false;
  }
  pad_tile_deviation(tile.values, tile.covered, source_size);
  blur_tile(tile.values, source_size, radius);

  Vector<unsigned char> encoded;
  encoded.resize(int64_t(dest_size) * dest_size);
  coarsen_response(tile.values,
                   source_size,
                   step,
                   dest_size,
                   CURVATURE_RESPONSE_GAIN * double(size_2k),
                   encoded.as_mutable_span());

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
    for (int64_t i = 0; ok && i < int64_t(dest_size) * dest_size; i++) {
      const unsigned char value = encoded[i];
      pixels[i * 4 + 0] = value;
      pixels[i * 4 + 1] = value;
      pixels[i * 4 + 2] = value;
      pixels[i * 4 + 3] = 255;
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
  /* Half the encoded response range is positive, so flat is not black but neutral. */
  const float neutral[4] = {0.5f, 0.5f, 0.5f, 1.0f};
  Image *image = BKE_image_add_generated(&bmain,
                                         unsigned(size),
                                         unsigned(size),
                                         name,
                                         /*depth*/ 32,
                                         /*floatbuf*/ false,
                                         IMA_GENTYPE_BLANK,
                                         neutral,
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
  const int size_2k = CURVATURE_LEVEL_SIZES_2K[level - 1];
  const int radius = curvature_level_radius(size_2k, source_size_x);
  const int step = curvature_level_step(radius, source_size_x, source_size_y);
  const int dest_size = curvature_level_side(source_size_x, step);
  Image *dest = level_image_create(bmain, ma, level, dest_size, tiled);
  if (dest == nullptr) {
    return nullptr;
  }

  if (!tiled) {
    /* A plain image has one buffer, so its ladder is one buffer too. */
    if (!write_level_tile(
            source, *dest, -1, source_size_x, radius, step, size_2k, dest_size))
    {
      BKE_id_free(&bmain, &dest->id);
      return nullptr;
    }
    BKE_image_partial_update_mark_full_update(dest);
    return dest;
  }

  for (const ImageTile &source_tile : source.tiles) {
    if (!level_tile_ensure(*dest, source_tile.tile_number) ||
        !write_level_tile(source,
                          *dest,
                          source_tile.tile_number,
                          source_size_x,
                          radius,
                          step,
                          size_2k,
                          dest_size))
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
  /* Every level filters the atlas itself, chained off the previous level would blur twice. */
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
    const int size_2k = CURVATURE_LEVEL_SIZES_2K[level - 1];
    const int radius = curvature_level_radius(size_2k, atlas_w);
    const int step = curvature_level_step(radius, atlas_w, atlas_h);
    const int expected = curvature_level_side(atlas_w, step);
    int width = 0;
    int height = 0;
    BKE_image_get_size(image, nullptr, &width, &height);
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
