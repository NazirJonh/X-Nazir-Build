/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** The pure geometry of the multi-rect content layout: which patches form one island, the merge
 * after rounding, the K cap, the shelf packer and the choice between FULL, SINGLE and ATLAS. No
 * material, no image and no payload is involved: every case is plain pixel rectangles. */

#include "testing/testing.h"

#include <cmath>

#include "BLI_math_vector_types.hh"
#include "BLI_vector.hh"

#include "BKE_paint_layers.hh"

#include "DNA_material_types.h"
#include "DNA_vec_types.h"

#include "../paint_layers_content_pack.hh"

namespace blender {

using namespace bke::paint_layers;

TEST(paint_layers_content_pack, disjoint_patches_become_separate_islands)
{
  const Vector<rcti> patches = {rcti{0, 64, 0, 64}, rcti{512, 576, 512, 576}};
  const Vector<rcti> islands = content_atlas::islands_from_patches(patches, 1024, 0);
  ASSERT_EQ(islands.size(), 2);
  EXPECT_EQ(islands[0], rcti(0, 64, 0, 64));
  EXPECT_EQ(islands[1], rcti(512, 576, 512, 576));
}

TEST(paint_layers_content_pack, bbox_overlap_closes_transitively)
{
  const Vector<rcti> patches = {
      rcti{0, 100, 0, 100}, rcti{80, 180, 0, 100}, rcti{160, 260, 0, 100}};
  const Vector<rcti> islands = content_atlas::islands_from_patches(patches, 512, 0);
  ASSERT_EQ(islands.size(), 1);
  EXPECT_EQ(islands[0], rcti(0, 320, 0, 128));
}

TEST(paint_layers_content_pack, rounding_overlap_is_merged_after_rounding)
{
  const Vector<rcti> islands = {rcti{0, 64, 0, 64}, rcti{32, 96, 0, 64}};
  const Vector<rcti> merged = content_atlas::islands_post_merge(islands);
  ASSERT_EQ(merged.size(), 1);
  EXPECT_EQ(merged[0], rcti(0, 96, 0, 64));
}

TEST(paint_layers_content_pack, touching_edges_are_not_an_intersection)
{
  const Vector<rcti> islands = {rcti{0, 64, 0, 64}, rcti{64, 128, 0, 64}};
  EXPECT_EQ(content_atlas::islands_post_merge(islands).size(), 2);
}

TEST(paint_layers_content_pack, more_than_eight_islands_are_capped)
{
  Vector<rcti> patches;
  for (int i = 0; i < 10; i++) {
    patches.append(rcti{i * 100, i * 100 + 32, 0, 32});
  }
  EXPECT_EQ(content_atlas::islands_from_patches(patches, 4096, 0).size(), 8);
}

TEST(paint_layers_content_pack, shelf_pack_keeps_two_long_strips_rectangular)
{
  const Vector<int2> sizes = {int2(32, 512), int2(32, 512)};
  Vector<int2> positions;
  int2 size;
  ASSERT_TRUE(content_atlas::shelf_pack(sizes, 4, 1024, 1024, positions, size));
  EXPECT_EQ(size, int2(128, 516));
  ASSERT_EQ(positions.size(), 2);
  EXPECT_EQ(positions[0], int2(0, 0));
  EXPECT_EQ(positions[1], int2(36, 0));
}

TEST(paint_layers_content_pack, shelf_pack_reports_positions_in_input_order)
{
  const Vector<int2> sizes = {int2(64, 64), int2(64, 128)};
  Vector<int2> positions;
  int2 size;
  ASSERT_TRUE(content_atlas::shelf_pack(sizes, 4, 1024, 1024, positions, size));
  ASSERT_EQ(positions.size(), 2);
  /* The taller island is shelved first, but both keep their input slot. */
  EXPECT_EQ(positions[1], int2(0, 0));
  EXPECT_EQ(positions[0], int2(0, 132));
}

TEST(paint_layers_content_pack, shelf_pack_refuses_a_bin_that_cannot_hold_an_island)
{
  const Vector<int2> sizes = {int2(2048, 64)};
  Vector<int2> positions;
  int2 size;
  EXPECT_FALSE(content_atlas::shelf_pack(sizes, 4, 1024, 1024, positions, size));
}

TEST(paint_layers_content_pack, shelf_pack_refuses_no_islands)
{
  const Vector<int2> sizes;
  Vector<int2> positions;
  int2 size(0);
  EXPECT_FALSE(content_atlas::shelf_pack(sizes, 4, 1024, 1024, positions, size));
  EXPECT_TRUE(positions.is_empty());
  EXPECT_EQ(size, int2(0));
}

TEST(paint_layers_content_pack, shelf_pack_tie_prefers_the_narrower_bin)
{
  /* Both shapes fit this taller bin and have exactly the same area: 64x1032 and 128x516. The
   * plan's tie-break has to pick the narrower one. */
  const Vector<int2> sizes = {int2(32, 512), int2(32, 512)};
  Vector<int2> positions;
  int2 size;
  ASSERT_TRUE(content_atlas::shelf_pack(sizes, 4, 1024, 2048, positions, size));
  EXPECT_EQ(size, int2(64, 1032));
  ASSERT_EQ(positions.size(), 2);
  EXPECT_EQ(positions[0], int2(0, 0));
  EXPECT_EQ(positions[1], int2(0, 516));
}

TEST(paint_layers_content_pack, one_small_patch_is_single_and_not_square)
{
  const Vector<rcti> patches = {rcti{10, 110, 20, 70}};
  PaintLayerContentRegions regions;
  ASSERT_TRUE(content_atlas::layout_build(patches, 1024, regions));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_SINGLE);
  EXPECT_EQ(regions.region_num, 1);
  EXPECT_EQ(regions.atlas_size, int2(128, 64));
  EXPECT_EQ(regions.logical_footprint, int2(100, 50));
}

TEST(paint_layers_content_pack, far_patches_choose_atlas_smaller_than_union_bbox)
{
  const Vector<rcti> patches = {rcti{0, 64, 0, 64}, rcti{960, 1024, 960, 1024}};
  PaintLayerContentRegions regions;
  ASSERT_TRUE(content_atlas::layout_build(patches, 1024, regions));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  EXPECT_EQ(regions.region_num, 2);
  /* Two 64 px islands 4 px apart, in a bin exactly wide enough for one per shelf. */
  EXPECT_EQ(regions.atlas_size, int2(128, 136));
  /* Both the union bbox of the patches and the full map are 1024 x 1024 here. */
  EXPECT_LT(regions.atlas_size.x * regions.atlas_size.y, 1024 * 1024);
}

TEST(paint_layers_content_pack, layout_build_storage_gap_is_exactly_one_gutter)
{
  const Vector<rcti> patches = {rcti{0, 64, 0, 64}, rcti{960, 1024, 960, 1024}};
  PaintLayerContentRegions regions;
  ASSERT_TRUE(content_atlas::layout_build(patches, 1024, regions));
  ASSERT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  ASSERT_EQ(regions.region_num, 2);

  const auto pixel_x0 = [&](int i) {
    return int(std::lround(regions.regions[i].storage_rect[0] * regions.atlas_size.x));
  };
  const auto pixel_y0 = [&](int i) {
    return int(std::lround(regions.regions[i].storage_rect[1] * regions.atlas_size.y));
  };
  const auto pixel_x1 = [&](int i) {
    return int(std::lround(regions.regions[i].storage_rect[2] * regions.atlas_size.x));
  };
  const auto pixel_y1 = [&](int i) {
    return int(std::lround(regions.regions[i].storage_rect[3] * regions.atlas_size.y));
  };

  /* The second island sits on the next shelf: the gap is one gutter, not two. */
  EXPECT_EQ(pixel_y0(1) - pixel_y1(0), content_atlas::GUTTER);
  /* The bin carries the same gutter past the last island on its far edge. */
  EXPECT_EQ(regions.atlas_size.y - pixel_y1(1), content_atlas::GUTTER);
  /* The leading edge starts at zero. */
  EXPECT_EQ(pixel_x0(0), 0);
  EXPECT_EQ(pixel_y0(0), 0);
  /* And every island is stored at its logical size. */
  EXPECT_EQ(pixel_x1(0) - pixel_x0(0), 64);
  EXPECT_EQ(pixel_y1(1) - pixel_y0(1), 64);
}

TEST(paint_layers_content_pack, layout_build_single_fallback_is_the_rounded_a_rectangle)
{
  /* Two islands whose rounded union is 137 px wide: a union of the rounded islands would be
   * 137x64, while stage A stores 128x64. C must pick the stage-A rectangle. */
  const Vector<rcti> patches = {rcti{0, 10, 0, 10}, rcti{73, 83, 0, 10}};
  PaintLayerContentRegions regions;
  ASSERT_TRUE(content_atlas::layout_build(patches, 1024, regions));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_SINGLE);
  EXPECT_EQ(regions.region_num, 1);
  EXPECT_EQ(regions.atlas_size, int2(128, 64));
  EXPECT_EQ(regions.logical_footprint, int2(83, 10));
  EXPECT_EQ(regions.regions[0].logical_rect[0], 0.0f);
  EXPECT_EQ(regions.regions[0].logical_rect[1], 0.0f);
  EXPECT_EQ(regions.regions[0].logical_rect[2], 128.0f / 1024.0f);
  EXPECT_EQ(regions.regions[0].logical_rect[3], 64.0f / 1024.0f);
}

TEST(paint_layers_content_pack, one_merged_island_stores_the_stage_a_rectangle)
{
  /* Two 1 px patches whose 2 px margins stay apart, so they start as two components. Rounding each
   * up to 64 px makes their rects overlap, the post-rounding merge joins them into [0,189] -- and
   * the K == 1 branch would store 189^2 where stage A stores the union's 128^2 for the same
   * pixels, 2.18x worse than A. The single branch has to keep the stage-A rectangle. */
  const Vector<rcti> patches = {rcti{0, 1, 0, 1}, rcti{63, 124, 63, 124}};
  const Vector<rcti> islands = content_atlas::islands_from_patches(patches, 256, 2);
  ASSERT_EQ(islands.size(), 1);
  const int64_t merged_area = int64_t(islands[0].xmax - islands[0].xmin) *
                              int64_t(islands[0].ymax - islands[0].ymin);
  /* The grown union is [0,126], rounded to 128: the stage-A store for the same patches. */
  const int64_t a_area = 128 * 128;
  EXPECT_GT(merged_area, a_area) << "the constructed case must be worse than stage A";

  PaintLayerContentRegions regions;
  ASSERT_TRUE(content_atlas::layout_build(patches, 256, regions, 2));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_SINGLE);
  EXPECT_EQ(regions.region_num, 1);
  EXPECT_EQ(regions.atlas_size, int2(128, 128));
  EXPECT_EQ(regions.logical_footprint, int2(126, 126));
  const int64_t atlas_area = int64_t(regions.atlas_size.x) * int64_t(regions.atlas_size.y);
  EXPECT_LE(atlas_area, a_area) << "C must never cost more than the stage-A crop";
  EXPECT_LT(atlas_area, 256 * 256);
}

TEST(paint_layers_content_pack, layout_build_margin_grows_the_region_like_stage_a)
{
  const Vector<rcti> patches = {rcti{10, 110, 20, 70}};
  PaintLayerContentRegions regions;
  ASSERT_TRUE(content_atlas::layout_build(patches, 1024, regions, 10));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_SINGLE);
  /* Grown by 10, then rounded: 120x70 -> 128x128 at (0, 10). */
  EXPECT_EQ(regions.atlas_size, int2(128, 128));
  EXPECT_EQ(regions.logical_footprint, int2(120, 70));
  EXPECT_EQ(regions.regions[0].logical_rect[0], 0.0f);
  EXPECT_EQ(regions.regions[0].logical_rect[1], 10.0f / 1024.0f);
}

TEST(paint_layers_content_pack, layout_build_one_island_filling_the_map_is_full)
{
  const Vector<rcti> patches = {rcti{0, 1024, 0, 1024}};
  PaintLayerContentRegions regions;
  ASSERT_TRUE(content_atlas::layout_build(patches, 1024, regions));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_FULL);
  EXPECT_EQ(regions.region_num, 0);
  EXPECT_EQ(regions.atlas_size, int2(1024));
  EXPECT_EQ(regions.logical_footprint, int2(1024));
}

TEST(paint_layers_content_pack, patches_outside_the_map_are_full)
{
  const Vector<rcti> patches = {rcti{2000, 2100, 0, 100}};
  PaintLayerContentRegions regions;
  ASSERT_TRUE(content_atlas::layout_build(patches, 1024, regions));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_FULL);
  EXPECT_EQ(regions.logical_footprint, int2(1024));
}

TEST(paint_layers_content_pack, empty_patches_are_full)
{
  const Vector<rcti> patches;
  PaintLayerContentRegions regions;
  ASSERT_TRUE(content_atlas::layout_build(patches, 1024, regions));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_FULL);
  EXPECT_EQ(regions.region_num, 0);
  EXPECT_EQ(regions.atlas_size, int2(1024));
  EXPECT_EQ(regions.logical_footprint, int2(1024));
}

TEST(paint_layers_content_pack, layout_build_refuses_an_invalid_map_side)
{
  const Vector<rcti> patches = {rcti{0, 64, 0, 64}};
  PaintLayerContentRegions regions;
  EXPECT_FALSE(content_atlas::layout_build(patches, 0, regions));
}

TEST(paint_layers_content_pack, atlases_have_disjoint_logical_and_storage_rects)
{
  const Vector<rcti> patches = {
      rcti{0, 64, 0, 64}, rcti{960, 1024, 960, 1024}, rcti{0, 64, 960, 1024}};
  PaintLayerContentRegions regions;
  ASSERT_TRUE(content_atlas::layout_build(patches, 1024, regions));
  ASSERT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  for (int i = 0; i < regions.region_num; i++) {
    const PaintLayerContentRegion &a = regions.regions[i];
    EXPECT_LT(a.logical_rect[0], a.logical_rect[2]);
    EXPECT_LT(a.logical_rect[1], a.logical_rect[3]);
    EXPECT_LT(a.storage_rect[0], a.storage_rect[2]);
    EXPECT_LT(a.storage_rect[1], a.storage_rect[3]);
    for (int j = i + 1; j < regions.region_num; j++) {
      const PaintLayerContentRegion &b = regions.regions[j];
      EXPECT_FALSE(a.logical_rect[0] < b.logical_rect[2] &&
                   b.logical_rect[0] < a.logical_rect[2] &&
                   a.logical_rect[1] < b.logical_rect[3] && b.logical_rect[1] < a.logical_rect[3]);
      EXPECT_FALSE(a.storage_rect[0] < b.storage_rect[2] &&
                   b.storage_rect[0] < a.storage_rect[2] &&
                   a.storage_rect[1] < b.storage_rect[3] && b.storage_rect[1] < a.storage_rect[3]);
    }
  }
}

}  // namespace blender
