/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * Buffer-level storage changes of a cropped content row: copying a rectangle of a channel map into
 * a new buffer of another size and handing that buffer back to the image.
 *
 * The row's content rectangle lives beside this file (#paint_layers_content_rect.cc); these helpers
 * only move pixels, so a caller can expand a cropped row for a session and crop it again on commit.
 * They never replace the Image datablock: only its buffer, through #BKE_image_replace_imbuf for a
 * single-buffer image, or in place for the single UDIM tile a production row's maps carry.
 */

#include <algorithm>
#include <cstdint>

#include "BLI_index_range.hh"
#include "BLI_math_base.h"
#include "BLI_math_vector_types.hh"
#include "BLI_utildefines.h"
#include "BLI_vector.hh"

#include "BKE_image.hh"
#include "BKE_paint_layers.hh"

#include "DNA_image_types.h"
#include "DNA_material_types.h"

#include "IMB_colormanagement.hh"
#include "IMB_imbuf.hh"
#include "IMB_imbuf_types.hh"

namespace blender {

namespace {

/** The destination size and the negative copy sizes are the only arguments that can make a repack
 * meaningless; positions may be negative and are clipped away. */
bool content_repack_args_valid(const int2 new_size, Span<PaintLayerContentCopy> copies)
{
  if (new_size.x <= 0 || new_size.y <= 0) {
    return false;
  }
  for (const PaintLayerContentCopy &copy : copies) {
    if (copy.size.x < 0 || copy.size.y < 0) {
      return false;
    }
  }
  return true;
}

/**
 * Whether \a image is a kind #BKE_image_replace_imbuf can take, or a tiled image whose base tile
 * can be resized in place. A multi-tile image has no single buffer to swap and is refused rather
 * than asserted on. A generated map is of the legacy `IMA_TYPE_UV_TEST` type, which the replace call
 * asserts on; that type is swapped for the duration of the call, as the bake writer does.
 */
bool content_image_replaceable(const Image &image)
{
  return ELEM(image.source, IMA_SRC_FILE, IMA_SRC_GENERATED, IMA_SRC_TILED) &&
         ELEM(image.type, IMA_TYPE_IMAGE, IMA_TYPE_UV_TEST) &&
         BKE_paint_layers_content_image_is_single_tile(image);
}

/**
 * The part of each requested copy that lies inside both the source and the destination buffer is
 * copied. \a copies may name different source and destination rectangles of the same buffers, which
 * is what the multi-rect content layout needs: several islands out of one full map into one atlas.
 *
 * \return false when nothing is left to copy. A copy of zero area is not a failure: the caller may
 * just want a fresh, filled buffer.
 */
bool content_resize_rect_clip(const int2 src_size,
                              const int2 dst_size,
                              const int2 src_pos,
                              const int2 dst_pos,
                              const int2 copy_size,
                              int2 &r_src_pos,
                              int2 &r_dst_pos,
                              int2 &r_size)
{
  if (copy_size.x == 0 || copy_size.y == 0) {
    return false;
  }
  /* Copy-space offsets skipped at the start and the end, whichever buffer runs out first. */
  const int x0 = std::max(std::max(0, -src_pos.x), -dst_pos.x);
  const int y0 = std::max(std::max(0, -src_pos.y), -dst_pos.y);
  const int x1 = std::min(std::min(copy_size.x, src_size.x - src_pos.x), dst_size.x - dst_pos.x);
  const int y1 = std::min(std::min(copy_size.y, src_size.y - src_pos.y), dst_size.y - dst_pos.y);
  if (x1 <= x0 || y1 <= y0) {
    return false;
  }
  r_src_pos = int2(src_pos.x + x0, src_pos.y + y0);
  r_dst_pos = int2(dst_pos.x + x0, dst_pos.y + y0);
  r_size = int2(x1 - x0, y1 - y0);
  return true;
}

/** Fill every texel of the byte buffer of \a dst with \a fill, clamped to 0..1. */
void content_fill_byte(ImBuf &dst, const float4 &fill)
{
  uchar *pixels = dst.byte_data_for_write();
  if (pixels == nullptr) {
    return;
  }
  const uchar encoded[4] = {uchar(clamp_f(fill.x, 0.0f, 1.0f) * 255.0f + 0.5f),
                            uchar(clamp_f(fill.y, 0.0f, 1.0f) * 255.0f + 0.5f),
                            uchar(clamp_f(fill.z, 0.0f, 1.0f) * 255.0f + 0.5f),
                            uchar(clamp_f(fill.w, 0.0f, 1.0f) * 255.0f + 0.5f)};
  for (const int64_t i : IndexRange(int64_t(dst.x) * int64_t(dst.y))) {
    for (const int channel : IndexRange(4)) {
      pixels[i * 4 + channel] = encoded[channel];
    }
  }
}

/** Fill every texel of the float buffer of \a dst with \a fill. */
void content_fill_float(ImBuf &dst, const float4 &fill)
{
  float *pixels = dst.float_data_for_write();
  if (pixels == nullptr) {
    return;
  }
  /* Paint-layer maps are four-channel buffers; `channels` is 0 in the legacy spelling of four. */
  const int64_t channels = dst.channels == 0 ? 4 : dst.channels;
  for (const int64_t i : IndexRange(int64_t(dst.x) * int64_t(dst.y))) {
    for (const int64_t channel : IndexRange(channels)) {
      pixels[i * channels + channel] = fill[int(channel)];
    }
  }
}

/**
 * Build a new buffer of \a new_size and install it into \a image.
 *
 * For a single-buffer image the pixels are copied into a new buffer while the old one is held, and
 * the old buffer is released before the replacement: #BKE_image_replace_imbuf frees every buffer of
 * the image, so no acquisition may be held across it.
 *
 * A tiled row map (a generated UDIM map with only tile 1001) has no image-wide buffer to replace,
 * and #BKE_image_replace_imbuf refuses it. Its base tile's buffer is resized in place instead: the
 * new pixels are built as above, then the acquired tile buffer loses its old allocation, is given
 * the new size, and receives the new pixels. The tile's generation size, the image dirty flag and
 * a full partial update follow the buffer, as #BKE_image_replace_imbuf does for a generated image.
 *
 * The byte / float nature of the source is kept; a buffer carrying both gets both. Every entry of
 * \a copies is copied independently (source and destination may overlap neither the old nor the
 * new buffer's edges; each is clipped); the new buffer starts as \a fill.
 *
 * \return false when the image has no buffer, the image kind cannot be resized, or a tiled tile
 * allocation fails. A single-buffer image is untouched on failure. The tiled in-place path is
 * destructive when the allocation fails: #IMB_rect_size_set has already freed the old pixels, so
 * the tile buffer is left empty at the new size and the caller must treat false as "the map can no
 * longer be read / must not be cropped".
 */
bool content_image_repack_install(Image &image,
                                  const int2 new_size,
                                  Span<PaintLayerContentCopy> copies,
                                  const float4 &fill)
{
  if (!content_image_replaceable(image)) {
    return false;
  }

  const bool is_tiled = image.source == IMA_SRC_TILED;
  ImageUser tile_user;
  ImageUser *tile_user_ptr = nullptr;
  if (is_tiled) {
    BKE_imageuser_default(&tile_user);
    tile_user.tile = 1001;
    tile_user_ptr = &tile_user;
  }

  void *lock = nullptr;
  ImBuf *src = BKE_image_acquire_ibuf(&image, tile_user_ptr, &lock);
  if (src == nullptr) {
    return false;
  }
  const bool has_byte = src->byte_data() != nullptr;
  const bool has_float = src->float_data() != nullptr;
  if (!has_byte && !has_float) {
    BKE_image_release_ibuf(&image, src, lock);
    return false;
  }
  /* Every paint-layer map is four-channel. A buffer of another width would need a matching
   * allocation, which this storage helper deliberately does not offer. */
  if (has_float && src->channels != 0 && src->channels != 4) {
    BKE_image_release_ibuf(&image, src, lock);
    return false;
  }

  ImBufFlags flags = ImBufFlags::Zero;
  if (has_byte) {
    flags |= ImBufFlags::ByteData;
  }
  if (has_float) {
    flags |= ImBufFlags::FloatData;
  }
  ImBuf *dst = IMB_allocImBuf(uint(new_size.x), uint(new_size.y), flags);
  if (dst == nullptr) {
    BKE_image_release_ibuf(&image, src, lock);
    return false;
  }

  /* All paint-layer maps are four-channel RGBA; byte buffers always are, and the float allocation
   * is four channels wide, so neither `channels` nor the colour count is changed here. */
  dst->color_mode = src->color_mode;
  IMB_colormanagement_copy_settings(src, dst);

  if (has_byte) {
    content_fill_byte(*dst, fill);
  }
  if (has_float) {
    content_fill_float(*dst, fill);
  }

  for (const PaintLayerContentCopy &copy : copies) {
    int2 clipped_src_pos;
    int2 clipped_dst_pos;
    int2 clipped_size;
    if (content_resize_rect_clip(int2(src->x, src->y),
                                 new_size,
                                 copy.src_pos,
                                 copy.dst_pos,
                                 copy.size,
                                 clipped_src_pos,
                                 clipped_dst_pos,
                                 clipped_size))
    {
      IMB_copy_rect(dst, src, clipped_src_pos, clipped_dst_pos, clipped_size);
    }
  }

  if (is_tiled) {
    /* No image-wide buffer exists to replace: resize the acquired base tile in place. The new
     * pixels are already in `dst`; the old allocation of `src` is freed by #IMB_rect_size_set,
     * which also allocates the same byte / float kinds at the new size. A legacy buffer spelling
     * four float channels as zero is normalized first, or the allocation would be empty. */
    if (has_float && src->channels == 0) {
      src->channels = 4;
    }
    const auto *byte_colorspace = src->byte_buffer.colorspace;
    const auto *float_colorspace = src->float_buffer.colorspace;
    const uint size[2] = {uint(new_size.x), uint(new_size.y)};
    IMB_rect_size_set(src, size);
    src->byte_buffer.colorspace = byte_colorspace;
    src->float_buffer.colorspace = float_colorspace;
    /* #IMB_rect_size_set frees the old pixels and ignores a failed allocation (the overflow guard
     * in the allocator returns null). Checking here keeps a refused allocation from being recorded
     * as a crop: the caller then leaves the row full instead of describing a buffer with no pixels.
     * The old pixels are gone by now -- this is the residual cost of the in-place path.
     *
     * A kind whose allocation DID succeed is left allocated but never filled (`initialize_pixels`
     * is false and the copy below is skipped), so clear both kinds before releasing: the image then
     * has no pixels at all instead of a surviving uninitialised buffer. */
    if ((has_byte && src->byte_data() == nullptr) ||
        (has_float && src->float_data() == nullptr))
    {
      IMB_free_all_data(src);
      BKE_image_release_ibuf(&image, src, lock);
      IMB_freeImBuf(dst);
      return false;
    }
    IMB_copy_rect(src, dst, int2(0), int2(0), new_size);

    BKE_image_mark_dirty(&image, src);
    ImageTile *tile = BKE_image_get_tile(&image, 1001);
    if (tile != nullptr) {
      tile->gen_x = new_size.x;
      tile->gen_y = new_size.y;
    }
    BKE_image_release_ibuf(&image, src, lock);
    IMB_freeImBuf(dst);
    BKE_image_partial_update_mark_full_update(&image);
    /* The old buffer had a different size, so any GPU texture cached for it is stale. The
     * non-tiled path gets the same effect from #BKE_image_replace_imbuf freeing the image data. */
    BKE_image_free_gputextures(&image);
    return true;
  }

  BKE_image_release_ibuf(&image, src, lock);

  /* A generated map is a legacy `UV_TEST` image, which the replacement asserts on; the type is a
   * display hint, so swap it only around the call and put it back, as the bake writer does. */
  const auto original_type = image.type;
  if (image.type == IMA_TYPE_UV_TEST) {
    image.type = IMA_TYPE_IMAGE;
  }
  BKE_image_replace_imbuf(&image, dst);
  image.type = original_type;
  /* The image cache took its own reference to the new buffer. */
  IMB_freeImBuf(dst);

  BKE_image_partial_update_mark_full_update(&image);
  return true;
}

}  // namespace

bool BKE_paint_layers_content_image_is_single_tile(const Image &image)
{
  if (image.source != IMA_SRC_TILED) {
    /* A non-tiled generated or file image stores its whole canvas in one buffer. */
    return true;
  }
  const ImageTile *first = static_cast<const ImageTile *>(image.tiles.first);
  return first != nullptr && first->next == nullptr && first->tile_number == 1001;
}

bool BKE_paint_layers_content_image_resize(Image &image,
                                           const int2 new_size,
                                           const int2 src_pos,
                                           const int2 dst_pos,
                                           const int2 copy_size,
                                           const float4 &fill)
{
  if (copy_size.x < 0 || copy_size.y < 0) {
    return false;
  }
  const PaintLayerContentCopy copy{src_pos, dst_pos, copy_size};
  return BKE_paint_layers_content_image_repack(
      image, new_size, Span<PaintLayerContentCopy>(&copy, 1), fill);
}

bool BKE_paint_layers_content_image_repack(Image &image,
                                           const int2 new_size,
                                           Span<PaintLayerContentCopy> copies,
                                           const float4 &fill)
{
  if (!content_repack_args_valid(new_size, copies)) {
    return false;
  }
  return content_image_repack_install(image, new_size, copies, fill);
}

bool BKE_paint_layers_content_maps_resize(Material &ma,
                                          MaterialPaintLayer &row,
                                          const int2 new_size,
                                          const int2 src_pos,
                                          const int2 dst_pos,
                                          const int2 copy_size,
                                          const float4 &fill)
{
  if (copy_size.x < 0 || copy_size.y < 0) {
    return false;
  }
  const PaintLayerContentCopy copy{src_pos, dst_pos, copy_size};
  return BKE_paint_layers_content_maps_repack(
      ma, row, new_size, Span<PaintLayerContentCopy>(&copy, 1), fill);
}

bool BKE_paint_layers_content_maps_repack(Material &ma,
                                          MaterialPaintLayer &row,
                                          const int2 new_size,
                                          Span<PaintLayerContentCopy> copies,
                                          const float4 &fill)
{
  /* The material is the owner the caller tags when it records the new layout; the storage
   * change itself carries no description edit. */
  UNUSED_VARS(ma);

  if (!content_repack_args_valid(new_size, copies)) {
    return false;
  }

  /* Every channel record with a map takes part, whether it is enabled or not: a disabled record
   * keeps its map and may be switched back on, so its buffer has to keep the row's storage rule.
   * A map shared by several records is repacked once. */
  Vector<Image *> maps;
  for (const int i : IndexRange(row.channels_num)) {
    Image *image = row.channels[i].image;
    if (image == nullptr) {
      continue;
    }
    if (std::find(maps.begin(), maps.end(), image) == maps.end()) {
      maps.append(image);
    }
  }

  /* Validate every target before touching any of them, so a row with one unreadable map is left
   * as it was instead of being half repacked. */
  for (Image *image : maps) {
    if (!content_image_replaceable(*image)) {
      return false;
    }
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
    const bool readable =
        ibuf != nullptr &&
        (ibuf->byte_data() != nullptr ||
         (ibuf->float_data() != nullptr && (ibuf->channels == 0 || ibuf->channels == 4)));
    if (ibuf != nullptr) {
      BKE_image_release_ibuf(image, ibuf, lock);
    }
    if (!readable) {
      return false;
    }
  }

  for (Image *image : maps) {
    if (!content_image_repack_install(*image, new_size, copies, fill)) {
      return false;
    }
  }
  return true;
}

int64_t BKE_paint_layers_content_maps_memory(const Material &ma,
                                             const MaterialPaintLayer &row,
                                             int *r_maps_num,
                                             int2 *r_side)
{
  UNUSED_VARS(ma);
  if (r_maps_num != nullptr) {
    *r_maps_num = 0;
  }
  if (r_side != nullptr) {
    *r_side = int2(0);
  }

  int64_t bytes = 0;
  int maps_num = 0;
  int2 side(0);
  Vector<const Image *> seen;
  for (const int i : IndexRange(row.channels_num)) {
    Image *image = row.channels[i].image;
    if (image == nullptr || std::find(seen.begin(), seen.end(), image) != seen.end()) {
      continue;
    }
    seen.append(image);
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
    if (ibuf == nullptr) {
      continue;
    }
    bytes += int64_t(IMB_get_size_in_memory(ibuf));
    if (side.x == 0) {
      side = int2(ibuf->x, ibuf->y);
    }
    maps_num += 1;
    BKE_image_release_ibuf(image, ibuf, lock);
  }

  if (r_maps_num != nullptr) {
    *r_maps_num = maps_num;
  }
  if (r_side != nullptr) {
    *r_side = side;
  }
  return bytes;
}

}  // namespace blender
