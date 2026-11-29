/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * The one convention of a written-pixel rectangle: #WrittenBounds accumulates the texels a writer
 * stored and reports them exclusive, as the partial-update log and the undo tiles take them.
 */

#include "../paint_image_written_bounds.hh"
#include "../paint_curve_patch_effect.hh"

#include <memory>

#include "BLI_map.hh"

#include "testing/testing.h"

namespace blender::ed::sculpt_paint::tests {

TEST(paint_image_written_bounds, an_empty_union_has_no_rectangle)
{
  const WrittenBounds bounds;
  EXPECT_TRUE(bounds.is_empty());
}

TEST(paint_image_written_bounds, one_texel_is_a_one_by_one_exclusive_rectangle)
{
  WrittenBounds bounds;
  bounds.add(3, 5);
  ASSERT_FALSE(bounds.is_empty());
  const rcti rect = bounds.as_exclusive_rcti();
  EXPECT_EQ(rect.xmin, 3);
  EXPECT_EQ(rect.xmax, 4);
  EXPECT_EQ(rect.ymin, 5);
  EXPECT_EQ(rect.ymax, 6);
}

TEST(paint_image_written_bounds, adjacent_texels_share_the_shared_edge)
{
  WrittenBounds bounds;
  bounds.add(0, 0);
  bounds.add(1, 0);
  const rcti rect = bounds.as_exclusive_rcti();
  EXPECT_EQ(rect.xmin, 0);
  EXPECT_EQ(rect.xmax, 2) << "the second texel is [1, 2), so the union's max is exclusive";
  EXPECT_EQ(rect.ymin, 0);
  EXPECT_EQ(rect.ymax, 1);
}

TEST(paint_image_written_bounds, a_span_is_an_exclusive_run_on_one_row)
{
  WrittenBounds bounds;
  bounds.add_span(3, 7, 4);
  ASSERT_FALSE(bounds.is_empty());
  const rcti rect = bounds.as_exclusive_rcti();
  EXPECT_EQ(rect.xmin, 3);
  EXPECT_EQ(rect.xmax, 7);
  EXPECT_EQ(rect.ymin, 4);
  EXPECT_EQ(rect.ymax, 5);
}

TEST(paint_image_written_bounds, an_empty_span_changes_nothing)
{
  WrittenBounds bounds;
  bounds.add_span(5, 5, 2);
  EXPECT_TRUE(bounds.is_empty());
  bounds.add_span(8, 3, 2);
  EXPECT_TRUE(bounds.is_empty());
}

TEST(paint_image_written_bounds, an_accepted_run_matches_adding_each_texel)
{
  /* A run with gaps: the accepted pixels are 3, 5 and 8, but the span union is [3, 9). */
  WrittenBounds run;
  add_accepted_run(run, 100, 7, 3, 8);
  WrittenBounds texels;
  for (const int local : {3, 5, 8}) {
    texels.add(100 + local, 7);
  }
  const rcti run_rect = run.as_exclusive_rcti();
  const rcti texel_rect = texels.as_exclusive_rcti();
  EXPECT_EQ(run_rect.xmin, texel_rect.xmin);
  EXPECT_EQ(run_rect.xmax, texel_rect.xmax);
  EXPECT_EQ(run_rect.ymin, texel_rect.ymin);
  EXPECT_EQ(run_rect.ymax, texel_rect.ymax);

  /* A contiguous run is the same case with no gap. */
  WrittenBounds contiguous;
  add_accepted_run(contiguous, 10, 2, 4, 6);
  WrittenBounds single_texels;
  for (const int local : {4, 5, 6}) {
    single_texels.add(10 + local, 2);
  }
  const rcti contiguous_rect = contiguous.as_exclusive_rcti();
  const rcti single_rect = single_texels.as_exclusive_rcti();
  EXPECT_EQ(contiguous_rect.xmin, single_rect.xmin);
  EXPECT_EQ(contiguous_rect.xmax, single_rect.xmax);
  EXPECT_EQ(contiguous_rect.ymin, single_rect.ymin);
  EXPECT_EQ(contiguous_rect.ymax, single_rect.ymax);
}

TEST(paint_image_written_bounds, an_inverted_accepted_run_changes_nothing)
{
  WrittenBounds bounds;
  add_accepted_run(bounds, 0, 0, 5, 4);
  EXPECT_TRUE(bounds.is_empty());
}

TEST(paint_image_written_bounds, a_copy_group_run_starts_one_texel_past_its_destination)
{
  /* The seam-bleed shift convention: a group writes `[start + 1, start + num_deltas + 1)`. */
  WrittenBounds bounds;
  add_copy_group_run(bounds, 10, 4, 6);
  ASSERT_FALSE(bounds.is_empty());
  const rcti rect = bounds.as_exclusive_rcti();
  EXPECT_EQ(rect.xmin, 11);
  EXPECT_EQ(rect.xmax, 15);
  EXPECT_EQ(rect.ymin, 6);
  EXPECT_EQ(rect.ymax, 7);

  WrittenBounds empty;
  add_copy_group_run(empty, 10, 0, 6);
  EXPECT_TRUE(empty.is_empty());
}

TEST(paint_image_written_bounds, per_patch_runs_stay_in_their_patch)
{
  WrittenBounds all;
  Map<int, WrittenBounds> per_patch;
  add_accepted_run_to_patch(all, per_patch, 7, 100, 10, 2, 5);
  add_accepted_run_to_patch(all, per_patch, 7, 100, 11, 0, 1);
  add_accepted_run_to_patch(all, per_patch, 9, 500, 600, 4, 5);
  ASSERT_EQ(per_patch.size(), 2);
  EXPECT_EQ(per_patch.lookup(7).as_exclusive_rcti(), rcti(100, 106, 10, 12));
  EXPECT_EQ(per_patch.lookup(9).as_exclusive_rcti(), rcti(504, 506, 600, 601));
  EXPECT_EQ(all.as_exclusive_rcti(), rcti(100, 506, 10, 601));
}

TEST(paint_image_written_bounds, an_inverted_per_patch_run_creates_no_entry)
{
  /* "Nothing accepted" must not leave an empty island behind: the map stays untouched and the
   * overall union stays empty. */
  WrittenBounds all;
  Map<int, WrittenBounds> per_patch;
  add_accepted_run_to_patch(all, per_patch, 3, 10, 20, 5, 4);
  EXPECT_TRUE(per_patch.is_empty());
  EXPECT_TRUE(all.is_empty());
}

TEST(paint_image_written_bounds, a_non_image_effect_has_no_per_patch_bounds)
{
  /* Through the BASE interface, which is all Task 6 can see: the default says "no per-patch data"
   * with a null pointer, distinct from an empty map. */
  const std::unique_ptr<CurvePatchEffect> effect = curve_patch_effect_mask_create();
  ASSERT_TRUE(effect);
  const CurvePatchEffect &base = *effect;
  EXPECT_EQ(base.patch_bounds(), nullptr);
}

TEST(paint_image_written_bounds, merging_two_unions_keeps_the_far_corners)
{
  WrittenBounds first;
  first.add(2, 3);
  first.add(4, 6);
  WrittenBounds second;
  second.add(1, 8);
  second.add(7, 1);

  first.merge(second);
  const rcti rect = first.as_exclusive_rcti();
  EXPECT_EQ(rect.xmin, 1);
  EXPECT_EQ(rect.xmax, 8);
  EXPECT_EQ(rect.ymin, 1);
  EXPECT_EQ(rect.ymax, 9);
}

TEST(paint_image_written_bounds, merging_an_empty_union_changes_nothing)
{
  WrittenBounds bounds;
  bounds.add(5, 7);
  const WrittenBounds empty;
  bounds.merge(empty);
  ASSERT_FALSE(bounds.is_empty());
  const rcti rect = bounds.as_exclusive_rcti();
  EXPECT_EQ(rect.xmin, 5);
  EXPECT_EQ(rect.xmax, 6);
  EXPECT_EQ(rect.ymin, 7);
  EXPECT_EQ(rect.ymax, 8);
}

TEST(paint_image_written_bounds, merging_into_an_empty_union_takes_the_other)
{
  WrittenBounds bounds;
  WrittenBounds other;
  other.add(9, 2);
  bounds.merge(other);
  ASSERT_FALSE(bounds.is_empty());
  const rcti rect = bounds.as_exclusive_rcti();
  EXPECT_EQ(rect.xmin, 9);
  EXPECT_EQ(rect.xmax, 10);
  EXPECT_EQ(rect.ymin, 2);
  EXPECT_EQ(rect.ymax, 3);
}

}  // namespace blender::ed::sculpt_paint::tests
