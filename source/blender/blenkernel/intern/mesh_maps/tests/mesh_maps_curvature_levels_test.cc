/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * Tests for the curvature level ladder: the blur radii and coarsen steps beside a Curvature
 * atlas, the response encoding, the coverage padding, their format and their lifecycle.
 */

#include "testing/testing.h"

#include <algorithm>
#include <cmath>

#include "BLI_index_range.hh"
#include "BLI_listbase.h"
#include "BLI_math_vector.h"

#include "BKE_global.hh"
#include "BKE_gtest_base.hh"
#include "BKE_image.hh"
#include "BKE_lib_id.hh"
#include "BKE_main.hh"
#include "BKE_material.hh"
#include "BKE_mesh_maps.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_generate.hh"

#include "IMB_imbuf_types.hh"

#include "DNA_image_types.h"
#include "DNA_material_types.h"

namespace blender::bke::tests {

class MeshMapsCurvatureLevelsTest : public bke::BlenderGTestBase {
 public:
  Main *bmain = nullptr;
  Material *ma = nullptr;
  MaterialMeshMapSlot *slot = nullptr;

  void SetUp() override
  {
    bmain = BKE_main_new();
    G_MAIN = bmain;
    ma = BKE_material_add(bmain, "MapsMat");
    slot = BKE_mesh_maps_slot_ensure(*ma, MA_MESH_MAP_CURVATURE);
    ASSERT_NE(slot, nullptr);
  }

  void TearDown() override
  {
    BKE_main_free(bmain);
    G_MAIN = nullptr;
  }

  /** A tiled float atlas of \a size, the shape the bake creates for a curvature slot. */
  Image *add_atlas(const int size)
  {
    const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    return BKE_image_add_generated(
        bmain, size, size, "Curvature Atlas", 32, true, IMA_GENTYPE_BLANK, black, false, true,
        true);
  }

  /** A plain float atlas of \a size, as a hand-made non-tiled slot holds. */
  Image *add_plain_atlas(const int size)
  {
    const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    return BKE_image_add_generated(
        bmain, size, size, "Plain Curvature Atlas", 32, true, IMA_GENTYPE_BLANK, black, false, true,
        false);
  }

  static int image_side(Image *image)
  {
    int width = 0;
    int height = 0;
    BKE_image_get_size(image, nullptr, &width, &height);
    EXPECT_EQ(width, height);
    return width;
  }

  static ImageTile *add_tile(Image &image, const int tile_number)
  {
    BKE_image_sort_tiles(&image);
    ImageTile *base = static_cast<ImageTile *>(image.tiles.first);
    ImageTile *tile = BKE_image_add_tile(&image, tile_number, nullptr);
    if (tile == nullptr || base == nullptr) {
      return nullptr;
    }
    tile->gen_x = base->gen_x;
    tile->gen_y = base->gen_y;
    tile->gen_type = base->gen_type;
    tile->gen_flag = base->gen_flag;
    tile->gen_depth = base->gen_depth;
    copy_v4_v4(tile->gen_color, base->gen_color);
    if (!BKE_image_fill_tile(&image, tile)) {
      return nullptr;
    }
    return tile;
  }

  static ImageUser *tile_user(ImageUser &iuser, const int tile_number)
  {
    if (tile_number < 0) {
      return nullptr;
    }
    BKE_imageuser_default(&iuser);
    iuser.tile = tile_number;
    return &iuser;
  }

  /** Write one red value and alpha to every texel of a tile; a negative tile reads the only one. */
  static void fill_tile(Image &image,
                        const int tile_number,
                        const float red,
                        const float alpha)
  {
    ImageUser iuser;
    ImageUser *iuser_p = tile_user(iuser, tile_number);
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(&image, iuser_p, &lock);
    ASSERT_NE(ibuf, nullptr);
    if (float *pixels = ibuf->float_data_for_write()) {
      for (const int64_t i : IndexRange(int64_t(ibuf->x) * ibuf->y)) {
        pixels[i * 4 + 0] = red;
        pixels[i * 4 + 1] = red;
        pixels[i * 4 + 2] = red;
        pixels[i * 4 + 3] = alpha;
      }
    }
    else if (unsigned char *pixels = ibuf->byte_data_for_write()) {
      const unsigned char red_byte = static_cast<unsigned char>(
          std::lround(std::clamp(red, 0.0f, 1.0f) * 255.0f));
      const unsigned char alpha_byte = static_cast<unsigned char>(
          std::lround(std::clamp(alpha, 0.0f, 1.0f) * 255.0f));
      for (const int64_t i : IndexRange(int64_t(ibuf->x) * ibuf->y)) {
        pixels[i * 4 + 0] = red_byte;
        pixels[i * 4 + 1] = red_byte;
        pixels[i * 4 + 2] = red_byte;
        pixels[i * 4 + 3] = alpha_byte;
      }
    }
    BKE_image_mark_dirty(&image, ibuf);
    BKE_image_release_ibuf(&image, ibuf, lock);
  }

  /** A tile split at \a split_x: covered left values, uncovered right values. */
  static void fill_tile_split(Image &image,
                              const int tile_number,
                              const int split_x,
                              const float left_red,
                              const float left_alpha,
                              const float right_red,
                              const float right_alpha)
  {
    ImageUser iuser;
    ImageUser *iuser_p = tile_user(iuser, tile_number);
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(&image, iuser_p, &lock);
    ASSERT_NE(ibuf, nullptr);
    float *pixels = ibuf->float_data_for_write();
    ASSERT_NE(pixels, nullptr);
    for (const int y : IndexRange(ibuf->y)) {
      for (const int x : IndexRange(ibuf->x)) {
        const bool left = x < split_x;
        const float red = left ? left_red : right_red;
        const float alpha = left ? left_alpha : right_alpha;
        const int64_t index = (int64_t(y) * ibuf->x + x) * 4;
        pixels[index + 0] = red;
        pixels[index + 1] = red;
        pixels[index + 2] = red;
        pixels[index + 3] = alpha;
      }
    }
    BKE_image_mark_dirty(&image, ibuf);
    BKE_image_release_ibuf(&image, ibuf, lock);
  }

  static unsigned char read_channel(Image &image,
                                    const int tile_number,
                                    const int x,
                                    const int y,
                                    const int channel)
  {
    ImageUser iuser;
    ImageUser *iuser_p = tile_user(iuser, tile_number);
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(&image, iuser_p, &lock);
    EXPECT_NE(ibuf, nullptr);
    unsigned char value = 0;
    if (ibuf != nullptr) {
      const unsigned char *pixels = ibuf->byte_data();
      EXPECT_NE(pixels, nullptr);
      if (pixels != nullptr) {
        value = pixels[(int64_t(y) * ibuf->x + x) * 4 + channel];
      }
    }
    BKE_image_release_ibuf(&image, ibuf, lock);
    return value;
  }

  static unsigned char read_red(Image &image, const int tile_number, const int x, const int y)
  {
    return read_channel(image, tile_number, x, y, 0);
  }

  /** The stored byte of `0.5 + 0.5 * clamp(deviation * 2*sqrt(2) * size_2k, -1, 1)`. */
  static int expected_response(const float deviation, const int size_2k)
  {
    const double response = std::clamp(
        double(deviation) * 2.0 * std::sqrt(2.0) * double(size_2k), -1.0, 1.0);
    return int(std::lround((0.5 + 0.5 * response) * 255.0));
  }
};

TEST_F(MeshMapsCurvatureLevelsTest, levels_follow_blur_radii_and_encode_response)
{
  Image *atlas = add_atlas(512);
  ASSERT_NE(atlas, nullptr);
  const float deviation = 0.51f - 0.5f;
  fill_tile(*atlas, 1001, 0.51f, 1.0f);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set_slot(*slot, atlas));

  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*bmain, *ma, *slot));

  /* A 512 tile scales the 2K radii by 1/4: design radii 1,2,4,8,16,32,64 give steps
   * 1,1,1,1,2,4,8 and therefore sides 512,512,512,512,256,128,64. */
  const int expected_sides[7] = {512, 512, 512, 512, 256, 128, 64};
  const int sizes_2k[7] = {1, 2, 4, 8, 16, 32, 64};
  for (int level = 1; level <= 7; level++) {
    Image *image = BKE_mesh_maps_curvature_level_image(*slot, level);
    ASSERT_NE(image, nullptr) << "level " << level;
    EXPECT_EQ(image_side(image), expected_sides[level - 1]) << "level " << level;
  }
  EXPECT_TRUE(BKE_mesh_maps_curvature_levels_valid(*slot));

  /* A constant deviation survives the blur unchanged, so every level stores its gained and
   * clamped response: half is neutral, one is a full positive response. */
  for (int level = 1; level <= 7; level++) {
    Image *image = BKE_mesh_maps_curvature_level_image(*slot, level);
    const int side = image_side(image);
    const int center = side / 2;
    EXPECT_NEAR(read_red(*image, 1001, center, center),
                expected_response(deviation, sizes_2k[level - 1]),
                1)
        << "level " << level;
  }
}

TEST_F(MeshMapsCurvatureLevelsTest, levels_use_the_two_k_radii_at_two_k)
{
  Image *atlas = add_atlas(2048);
  ASSERT_NE(atlas, nullptr);
  fill_tile(*atlas, 1001, 0.5f, 1.0f);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set_slot(*slot, atlas));

  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*bmain, *ma, *slot));

  /* At 2K the radii are exactly 1,2,4,8,16,32,64: steps 1,1,2,4,8,16,32 and the sides below. */
  const int expected_sides[7] = {2048, 2048, 1024, 512, 256, 128, 64};
  for (int level = 1; level <= 7; level++) {
    Image *image = BKE_mesh_maps_curvature_level_image(*slot, level);
    ASSERT_NE(image, nullptr) << "level " << level;
    EXPECT_EQ(image_side(image), expected_sides[level - 1]) << "level " << level;
  }
  EXPECT_TRUE(BKE_mesh_maps_curvature_levels_valid(*slot));
}

TEST_F(MeshMapsCurvatureLevelsTest, saturated_edges_keep_their_strength_when_coarsened)
{
  Image *atlas = add_atlas(512);
  ASSERT_NE(atlas, nullptr);
  /* A saturated half (deviation +0.5) beside a flat half (deviation 0). */
  fill_tile_split(*atlas, 1001, 256, 1.0f, 1.0f, 0.5f, 1.0f);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set_slot(*slot, atlas));

  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*bmain, *ma, *slot));

  /* L7 at 512 blurs with radius 16 and coarsens by 8. This cell straddles the edge: its texels
   * average to a response of ~1.57, so clamping after the coarsen keeps it at full white. Clamping
   * before the coarsen would average 1 and 0 down to ~0.83 (233/255) instead. */
  Image *level = BKE_mesh_maps_curvature_level_image(*slot, 7);
  ASSERT_NE(level, nullptr);
  EXPECT_EQ(image_side(level), 64);
  EXPECT_EQ(read_red(*level, 1001, 292, 4), 255);
}

TEST_F(MeshMapsCurvatureLevelsTest, uncovered_texels_are_padded_from_their_tile)
{
  Image *atlas = add_atlas(512);
  ASSERT_NE(atlas, nullptr);
  /* The left half is covered with deviation +0.05; the right half is empty and reads red 0 so a
   * builder that ignored alpha would pull the edge toward -0.5. */
  fill_tile_split(*atlas, 1001, 256, 0.55f, 1.0f, 0.0f, 0.0f);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set_slot(*slot, atlas));

  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*bmain, *ma, *slot));

  Image *level = BKE_mesh_maps_curvature_level_image(*slot, 1);
  ASSERT_NE(level, nullptr);
  const int expected = expected_response(0.55f - 0.5f, 1);
  /* Well inside the empty half: the padding gave it the island's deviation, not flat. */
  EXPECT_NEAR(read_red(*level, 1001, 450, 100), expected, 1);
  EXPECT_NEAR(read_red(*level, 1001, 50, 100), expected, 1);
}

TEST_F(MeshMapsCurvatureLevelsTest, an_empty_tile_stays_neutral)
{
  Image *atlas = add_atlas(512);
  ASSERT_NE(atlas, nullptr);
  /* No covered texel at all: padding has no source, so the deviation is zero everywhere. */
  fill_tile(*atlas, 1001, 0.9f, 0.0f);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set_slot(*slot, atlas));

  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*bmain, *ma, *slot));

  for (const int level : {1, 4, 7}) {
    Image *image = BKE_mesh_maps_curvature_level_image(*slot, level);
    ASSERT_NE(image, nullptr);
    const int center = image_side(image) / 2;
    EXPECT_EQ(read_red(*image, 1001, center, center), 128) << "level " << level;
  }
}

TEST_F(MeshMapsCurvatureLevelsTest, levels_are_internal_noncolor_and_eight_bit)
{
  Image *atlas = add_atlas(64);
  ASSERT_NE(atlas, nullptr);
  fill_tile(*atlas, 1001, 0.75f, 1.0f);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set_slot(*slot, atlas));
  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*bmain, *ma, *slot));

  Image *level = BKE_mesh_maps_curvature_level_image(*slot, 1);
  ASSERT_NE(level, nullptr);
  EXPECT_TRUE((level->flag & IMA_PAINT_LAYER_INTERNAL_MAP) != 0);
  EXPECT_STREQ(level->colorspace_settings.name, "Non-Color");
  EXPECT_EQ(level->alpha_mode, IMA_ALPHA_STRAIGHT);
  EXPECT_EQ(level->source, IMA_SRC_TILED);

  ImageTile *tile = BKE_image_get_tile(level, 1001);
  ASSERT_NE(tile, nullptr);
  EXPECT_EQ(tile->gen_depth, 32);
  EXPECT_EQ(tile->gen_flag & IMA_GEN_FLOAT, 0);

  ImageUser iuser;
  ImageUser *iuser_p = tile_user(iuser, 1001);
  void *lock = nullptr;
  ImBuf *ibuf = BKE_image_acquire_ibuf(level, iuser_p, &lock);
  ASSERT_NE(ibuf, nullptr);
  /* Eight bit, not float: the response is stored as bytes with an opaque alpha. */
  EXPECT_EQ(ibuf->float_data(), nullptr);
  ASSERT_NE(ibuf->byte_data(), nullptr);
  EXPECT_EQ(ibuf->byte_data()[(int64_t(0) * ibuf->x + 0) * 4 + 3], 255);
  BKE_image_release_ibuf(level, ibuf, lock);
}

TEST_F(MeshMapsCurvatureLevelsTest, levels_repeat_the_atlas_tiles)
{
  Image *atlas = add_atlas(64);
  ASSERT_NE(atlas, nullptr);
  EXPECT_EQ(BKE_image_get_tile(atlas, 1001), atlas->tiles.first);
  ASSERT_NE(add_tile(*atlas, 1002), nullptr);
  fill_tile(*atlas, 1001, 0.6f, 1.0f);
  fill_tile(*atlas, 1002, 0.7f, 1.0f);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set_slot(*slot, atlas));
  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*bmain, *ma, *slot));

  for (int level = 1; level <= 7; level++) {
    Image *image = BKE_mesh_maps_curvature_level_image(*slot, level);
    ASSERT_NE(image, nullptr);
    EXPECT_NE(BKE_image_get_tile(image, 1001), nullptr) << "level " << level;
    EXPECT_NE(BKE_image_get_tile(image, 1002), nullptr) << "level " << level;
  }

  /* Every tile keeps its own deviation: 0.6 -> +0.1 and 0.7 -> +0.2 at level 1. */
  Image *level = BKE_mesh_maps_curvature_level_image(*slot, 1);
  EXPECT_NEAR(read_red(*level, 1001, 10, 10), expected_response(0.6f - 0.5f, 1), 1);
  EXPECT_NEAR(read_red(*level, 1002, 10, 10), expected_response(0.7f - 0.5f, 1), 1);
}

TEST_F(MeshMapsCurvatureLevelsTest, levels_support_a_non_tiled_atlas)
{
  Image *atlas = add_plain_atlas(64);
  ASSERT_NE(atlas, nullptr);
  ASSERT_EQ(atlas->source, IMA_SRC_GENERATED);
  fill_tile(*atlas, -1, 0.75f, 1.0f);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set_slot(*slot, atlas));

  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*bmain, *ma, *slot));

  Image *level = BKE_mesh_maps_curvature_level_image(*slot, 1);
  ASSERT_NE(level, nullptr);
  EXPECT_EQ(image_side(level), 64);
  EXPECT_EQ(level->source, IMA_SRC_GENERATED);
  EXPECT_NEAR(read_red(*level, -1, 32, 32), expected_response(0.75f - 0.5f, 1), 1);
  EXPECT_TRUE(BKE_mesh_maps_curvature_levels_valid(*slot));
}

TEST_F(MeshMapsCurvatureLevelsTest, levels_refuse_a_non_square_atlas)
{
  const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *atlas = BKE_image_add_generated(
      bmain, 64, 32, "Wide Curvature Atlas", 32, true, IMA_GENTYPE_BLANK, black, false, true, true);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set_slot(*slot, atlas));

  /* The ladder repeats one square side, so a wide atlas is refused outright: the bands read level
   * zero alone rather than a partly wrong ladder. */
  EXPECT_FALSE(BKE_mesh_maps_curvature_levels_ensure(*bmain, *ma, *slot));
  EXPECT_FALSE(BKE_mesh_maps_curvature_levels_valid(*slot));
  EXPECT_EQ(BKE_mesh_maps_curvature_level_image(*slot, 1), nullptr);
  EXPECT_EQ(BKE_mesh_maps_curvature_level_image(*slot, 7), nullptr);

  /* The refusal is remembered for this atlas version: the next ensure does not retry the build. */
  EXPECT_FALSE(BKE_mesh_maps_curvature_levels_ensure(*bmain, *ma, *slot));
  EXPECT_EQ(BKE_mesh_maps_curvature_level_image(*slot, 1), nullptr);
}

TEST_F(MeshMapsCurvatureLevelsTest, levels_refuse_tiles_of_different_sizes)
{
  Image *atlas = add_atlas(16);
  ASSERT_NE(atlas, nullptr);
  ImageTile *second = add_tile(*atlas, 1002);
  ASSERT_NE(second, nullptr);
  /* Half the base tile: one shared level side cannot stand for both, so the ladder is refused. */
  second->gen_x = 8;
  second->gen_y = 8;
  ASSERT_TRUE(BKE_image_fill_tile(atlas, second));
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set_slot(*slot, atlas));

  EXPECT_FALSE(BKE_mesh_maps_curvature_levels_ensure(*bmain, *ma, *slot));
  EXPECT_FALSE(BKE_mesh_maps_curvature_levels_valid(*slot));
  EXPECT_EQ(BKE_mesh_maps_curvature_level_image(*slot, 1), nullptr);
}

TEST_F(MeshMapsCurvatureLevelsTest, levels_are_idempotent)
{
  Image *atlas = add_atlas(64);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set_slot(*slot, atlas));
  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*bmain, *ma, *slot));

  Image *first = BKE_mesh_maps_curvature_level_image(*slot, 1);
  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*bmain, *ma, *slot));
  EXPECT_EQ(BKE_mesh_maps_curvature_level_image(*slot, 1), first);
  EXPECT_EQ(first->id.us, 1);
  EXPECT_TRUE(BKE_mesh_maps_curvature_levels_valid(*slot));
}

TEST_F(MeshMapsCurvatureLevelsTest, levels_clear_when_the_atlas_is_replaced)
{
  Image *atlas = add_atlas(64);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set_slot(*slot, atlas));
  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*bmain, *ma, *slot));
  Image *first_level = BKE_mesh_maps_curvature_level_image(*slot, 1);
  ASSERT_NE(first_level, nullptr);
  EXPECT_EQ(first_level->id.us, 1);
  ASSERT_EQ(BLI_listbase_count(&bmain->images), 8);

  Image *second = add_atlas(64);
  ASSERT_NE(second, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set_slot(*slot, second));

  EXPECT_FALSE(BKE_mesh_maps_curvature_levels_valid(*slot));
  EXPECT_EQ(BKE_mesh_maps_curvature_level_image(*slot, 1), nullptr);
  EXPECT_EQ(BKE_mesh_maps_curvature_level_image(*slot, 7), nullptr);
  /* The slot was the levels' only user, so replacing the atlas freed them instead of leaving
   * seven orphans behind. */
  EXPECT_EQ(BLI_listbase_count(&bmain->images), 2);
}

TEST_F(MeshMapsCurvatureLevelsTest, clear_frees_the_levels_the_slot_owns)
{
  Image *atlas = add_atlas(64);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set_slot(*slot, atlas));
  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*bmain, *ma, *slot));
  ASSERT_EQ(BLI_listbase_count(&bmain->images), 8);

  BKE_mesh_maps_curvature_levels_clear(bmain, *slot);

  EXPECT_FALSE(BKE_mesh_maps_curvature_levels_valid(*slot));
  EXPECT_EQ(BKE_mesh_maps_curvature_level_image(*slot, 1), nullptr);
  EXPECT_EQ(BKE_mesh_maps_curvature_level_image(*slot, 7), nullptr);
  /* The atlas stays; the seven levels the slot alone owned leave the database with their pixels,
   * so a repeated rebuild does not grow it by seven images each time. */
  EXPECT_EQ(BLI_listbase_count(&bmain->images), 1);
}

TEST_F(MeshMapsCurvatureLevelsTest, clear_defers_a_level_the_graph_still_reads)
{
  Image *atlas = add_atlas(16);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set_slot(*slot, atlas));
  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*bmain, *ma, *slot));
  Image *level = BKE_mesh_maps_curvature_level_image(*slot, 1);
  ASSERT_NE(level, nullptr);
  /* A generated graph's Image Texture node takes a user of every level it reads. */
  id_us_plus(&level->id);

  BKE_mesh_maps_curvature_levels_clear(bmain, *slot);
  /* The levels nothing else read went now; the one the graph still reads waits. */
  EXPECT_EQ(BLI_listbase_count(&bmain->images), 2);
  BKE_mesh_maps_curvature_levels_purge(*bmain);
  EXPECT_EQ(BLI_listbase_count(&bmain->images), 2);

  /* The rebuilt graph drops the node, so the next purge frees the level. */
  id_us_min(&level->id);
  BKE_mesh_maps_curvature_levels_purge(*bmain);
  EXPECT_EQ(BLI_listbase_count(&bmain->images), 1);
}

TEST_F(MeshMapsCurvatureLevelsTest, levels_are_invalid_when_the_atlas_pixel_version_moves)
{
  Image *atlas = add_atlas(64);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set_slot(*slot, atlas));
  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*bmain, *ma, *slot));
  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_valid(*slot));
  Image *first = BKE_mesh_maps_curvature_level_image(*slot, 1);
  ASSERT_NE(first, nullptr);
  const uint64_t first_uid = first->id.session_uid;

  /* An in-place rebake keeps the same image and the same sizes; the pixel version is what moves. */
  BKE_image_partial_update_mark_full_update(atlas);
  EXPECT_FALSE(BKE_mesh_maps_curvature_levels_valid(*slot));

  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*bmain, *ma, *slot));
  EXPECT_TRUE(BKE_mesh_maps_curvature_levels_valid(*slot));
  /* The stale level was freed and rebuilt as a new data-block, not leaked beside the fresh one. */
  EXPECT_NE(BKE_mesh_maps_curvature_level_image(*slot, 1)->id.session_uid, first_uid);
}

TEST_F(MeshMapsCurvatureLevelsTest, levels_rebuild_after_a_session_key_change)
{
  Image *atlas = add_atlas(64);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set_slot(*slot, atlas));
  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*bmain, *ma, *slot));
  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_valid(*slot));
  ASSERT_NE(atlas->id.session_uid, 0u);
  EXPECT_EQ(slot->curvature_levels_source_uid, uint64_t(atlas->id.session_uid));

  /* A load gives the atlas a new session uid: the key no longer names it and the ladder rebuilds
   * from the atlas rather than trusting the sizes the previous session left. */
  slot->curvature_levels_source_uid = 0;
  EXPECT_FALSE(BKE_mesh_maps_curvature_levels_valid(*slot));

  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*bmain, *ma, *slot));
  EXPECT_TRUE(BKE_mesh_maps_curvature_levels_valid(*slot));
  EXPECT_EQ(slot->curvature_levels_source_uid, uint64_t(atlas->id.session_uid));
}

TEST_F(MeshMapsCurvatureLevelsTest, ensure_material_walks_every_curvature_slot)
{
  MaterialMeshMapSlot *copy = BKE_mesh_maps_slot_new(*ma, MA_MESH_MAP_CURVATURE, "Copy");
  ASSERT_NE(copy, nullptr);
  Image *atlas = add_atlas(16);
  Image *copy_atlas = add_atlas(16);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set_slot(*slot, atlas));
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set_slot(*copy, copy_atlas));

  BKE_mesh_maps_curvature_levels_ensure_material(*bmain, *ma);

  EXPECT_TRUE(BKE_mesh_maps_curvature_levels_valid(*slot));
  EXPECT_TRUE(BKE_mesh_maps_curvature_levels_valid(*copy));
}

/**
 * A regeneration builds the ladder before it hashes the material's topology, so a curvature atlas
 * that arrived without its levels still gets them on the first pass. The bake and the manual
 * assignment paths build them earlier; this covers the material that reached the stack some other
 * way (an old file, a copy) and asks for a rebuild.
 */
TEST_F(MeshMapsCurvatureLevelsTest, regen_builds_the_ladder_before_the_hash)
{
  Image *atlas = add_atlas(64);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set_slot(*slot, atlas));
  ASSERT_FALSE(BKE_mesh_maps_curvature_levels_valid(*slot));

  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  EXPECT_TRUE(BKE_mesh_maps_curvature_levels_valid(*slot));
  EXPECT_NE(BKE_mesh_maps_curvature_level_image(*slot, 1), nullptr);
}

}  // namespace blender::bke::tests
