/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * Tests for the curvature level ladder: the half-resolution copies beside a Curvature atlas,
 * their sizes, their pixels, their format and their lifecycle.
 */

#include "testing/testing.h"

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
        bmain, size, size, "Curvature Atlas", 32, true, IMA_GENTYPE_BLANK, black, false, true, true);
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

  static void fill_checkerboard(Image &atlas)
  {
    ImageUser iuser;
    ImageUser *iuser_p = nullptr;
    if (atlas.source == IMA_SRC_TILED) {
      BKE_imageuser_default(&iuser);
      iuser.tile = 1001;
      iuser_p = &iuser;
    }
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(&atlas, iuser_p, &lock);
    ASSERT_NE(ibuf, nullptr);
    float *pixels = ibuf->float_data_for_write();
    ASSERT_NE(pixels, nullptr);
    for (const int y : IndexRange(ibuf->y)) {
      for (const int x : IndexRange(ibuf->x)) {
        const int64_t index = (int64_t(y) * ibuf->x + x) * 4;
        const float value = ((x + y) & 1) ? 1.0f : 0.0f;
        pixels[index + 0] = value;
        pixels[index + 1] = value;
        pixels[index + 2] = value;
        pixels[index + 3] = 1.0f;
      }
    }
    BKE_image_mark_dirty(&atlas, ibuf);
    BKE_image_release_ibuf(&atlas, ibuf, lock);
  }

  /** Write one R value (and opaque alpha) to every texel, tiled or plain. */
  static void fill_red(Image &image, const float value)
  {
    ImageUser iuser;
    ImageUser *iuser_p = nullptr;
    if (image.source == IMA_SRC_TILED) {
      BKE_imageuser_default(&iuser);
      iuser.tile = 1001;
      iuser_p = &iuser;
    }
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(&image, iuser_p, &lock);
    ASSERT_NE(ibuf, nullptr);
    float *pixels = ibuf->float_data_for_write();
    ASSERT_NE(pixels, nullptr);
    for (const int64_t i : IndexRange(int64_t(ibuf->x) * ibuf->y)) {
      pixels[i * 4 + 0] = value;
      pixels[i * 4 + 1] = value;
      pixels[i * 4 + 2] = value;
      pixels[i * 4 + 3] = 1.0f;
    }
    BKE_image_mark_dirty(&image, ibuf);
    BKE_image_release_ibuf(&image, ibuf, lock);
  }

  static unsigned char read_red(Image &image, const int x, const int y)
  {
    ImageUser iuser;
    ImageUser *iuser_p = nullptr;
    if (image.source == IMA_SRC_TILED) {
      BKE_imageuser_default(&iuser);
      iuser.tile = 1001;
      iuser_p = &iuser;
    }
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(&image, iuser_p, &lock);
    EXPECT_NE(ibuf, nullptr);
    unsigned char value = 0;
    if (ibuf != nullptr) {
      const unsigned char *pixels = ibuf->byte_data();
      EXPECT_NE(pixels, nullptr);
      if (pixels != nullptr) {
        value = pixels[(int64_t(y) * ibuf->x + x) * 4];
      }
    }
    BKE_image_release_ibuf(&image, ibuf, lock);
    return value;
  }
};

TEST_F(MeshMapsCurvatureLevelsTest, levels_halve_and_floor)
{
  Image *atlas = add_atlas(64);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set_slot(*slot, atlas));

  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*bmain, *ma, *slot));

  EXPECT_EQ(image_side(BKE_mesh_maps_curvature_level_image(*slot, 1)), 32);
  EXPECT_EQ(image_side(BKE_mesh_maps_curvature_level_image(*slot, 2)), 16);
  EXPECT_EQ(image_side(BKE_mesh_maps_curvature_level_image(*slot, 3)), 8);
  EXPECT_EQ(image_side(BKE_mesh_maps_curvature_level_image(*slot, 4)), 4);
  EXPECT_EQ(image_side(BKE_mesh_maps_curvature_level_image(*slot, 5)), 4);
  EXPECT_EQ(image_side(BKE_mesh_maps_curvature_level_image(*slot, 7)), 4);
  EXPECT_EQ(BKE_mesh_maps_curvature_level_image(*slot, 0), atlas);
  EXPECT_EQ(BKE_mesh_maps_curvature_level_image(*slot, 8), nullptr);
  EXPECT_TRUE(BKE_mesh_maps_curvature_levels_valid(*slot));

  /* The slot owns exactly one user of every level: the image's birth reference was released when
   * the ladder took it, so #clear alone can make the image an orphan. */
  for (int level = 1; level <= 7; level++) {
    EXPECT_EQ(BKE_mesh_maps_curvature_level_image(*slot, level)->id.us, 1);
  }
}

TEST_F(MeshMapsCurvatureLevelsTest, levels_refuse_a_non_square_atlas)
{
  const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *atlas = BKE_image_add_generated(
      bmain, 64, 32, "Wide Curvature Atlas", 32, true, IMA_GENTYPE_BLANK, black, false, true, true);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set_slot(*slot, atlas));

  /* The ladder halves one square side, so a wide atlas is refused outright: the bands read level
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
  /* Half the base tile: one ladder side cannot stand for both, so the ladder is refused. */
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

TEST_F(MeshMapsCurvatureLevelsTest, levels_are_internal_noncolor_and_boxed)
{
  Image *atlas = add_atlas(64);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set_slot(*slot, atlas));

  fill_checkerboard(*atlas);
  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*bmain, *ma, *slot));

  Image *level = BKE_mesh_maps_curvature_level_image(*slot, 1);
  ASSERT_NE(level, nullptr);
  EXPECT_TRUE((level->flag & IMA_PAINT_LAYER_INTERNAL_MAP) != 0);
  EXPECT_STREQ(level->colorspace_settings.name, "Non-Color");
  EXPECT_EQ(level->alpha_mode, IMA_ALPHA_STRAIGHT);
  EXPECT_EQ(level->source, IMA_SRC_TILED);

  /* A checkerboard of zeros and ones boxes to one half, so every texel is 128. */
  EXPECT_EQ(read_red(*level, 0, 0), 128);
  EXPECT_EQ(read_red(*level, 31, 31), 128);
  /* L2 reads L1, already uniform. */
  EXPECT_EQ(read_red(*BKE_mesh_maps_curvature_level_image(*slot, 2), 5, 5), 128);
}

TEST_F(MeshMapsCurvatureLevelsTest, levels_repeat_the_atlas_tiles)
{
  Image *atlas = add_atlas(16);
  ASSERT_NE(atlas, nullptr);
  ASSERT_EQ(BKE_image_get_tile(atlas, 1001), atlas->tiles.first);
  ASSERT_NE(add_tile(*atlas, 1002), nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set_slot(*slot, atlas));
  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*bmain, *ma, *slot));

  for (int level = 1; level <= 7; level++) {
    Image *image = BKE_mesh_maps_curvature_level_image(*slot, level);
    ASSERT_NE(image, nullptr);
    EXPECT_NE(BKE_image_get_tile(image, 1001), nullptr) << "level " << level;
    EXPECT_NE(BKE_image_get_tile(image, 1002), nullptr) << "level " << level;
  }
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

TEST_F(MeshMapsCurvatureLevelsTest, levels_support_a_non_tiled_atlas)
{
  const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *atlas = BKE_image_add_generated(
      bmain, 8, 8, "Plain Curvature Atlas", 32, true, IMA_GENTYPE_BLANK, black, false, true, false);
  ASSERT_NE(atlas, nullptr);
  ASSERT_EQ(atlas->source, IMA_SRC_GENERATED);
  fill_red(*atlas, 0.25f);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set_slot(*slot, atlas));

  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*bmain, *ma, *slot));

  Image *level = BKE_mesh_maps_curvature_level_image(*slot, 1);
  ASSERT_NE(level, nullptr);
  EXPECT_EQ(image_side(level), 4);
  EXPECT_EQ(level->source, IMA_SRC_GENERATED);
  EXPECT_EQ(read_red(*level, 2, 3), 64);
  EXPECT_TRUE(BKE_mesh_maps_curvature_levels_valid(*slot));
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
