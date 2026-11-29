/* SPDX-FileCopyrightText: 2025 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "testing/testing.h"

#include "BKE_brush.hh"
#include "BKE_brush_mask_correction.hh"
#include "BKE_brush_material_correction.hh"
#include "BKE_colortools.hh"
#include "BKE_gtest_base.hh"
#include "BKE_idtype.hh"
#include "BKE_lib_id.hh"
#include "BKE_lib_remap.hh"
#include "BKE_main.hh"
#include "BKE_main_namemap.hh"
#include "BKE_paint.hh"

#include "BLI_ghash.h"
#include "BLI_listbase.h"

#include "MEM_guardedalloc.h"

#include "IMB_imbuf.hh"
#include "IMB_imbuf_types.hh"

#include "DNA_ID.h"
#include "DNA_brush_types.h"
#include "DNA_material_types.h"
#include "DNA_node_types.h"
#include "DNA_texture_types.h"

namespace blender {

class BrushTest : public bke::BlenderGTestBase {
 public:
  Main *bmain = nullptr;

  void SetUp() override
  {
    bmain = BKE_main_new();
  }

  void TearDown() override
  {
    BKE_main_free(bmain);
  }
};

static void check_id_and_name(const ID *a, const ID *b)
{
  EXPECT_NE(a, b) << "ID " << a->name << " and " << b->name << "should be different pointers";
  EXPECT_EQ(a->us, 1) << "ID " << a->name << " should have 1 user";
  EXPECT_EQ(b->us, 1) << "ID " << b->name << " should have 1 user";
  EXPECT_STRNE(a->name, b->name);
}

static void check_embedded_copy(const ID *a, const ID *b)
{
  EXPECT_NE(a, b) << "ID " << a->name << " and " << b->name << "should be different pointers";
  EXPECT_EQ(a->us, 0) << "ID " << a->name << " should have 0 users";
  EXPECT_EQ(b->us, 0) << "ID " << b->name << " should have 0 users";
  EXPECT_TRUE(a->flag & ID_FLAG_EMBEDDED_DATA);
  EXPECT_TRUE(b->flag & ID_FLAG_EMBEDDED_DATA);
}

TEST_F(BrushTest, deep_copy)
{
  Brush *brush = BKE_brush_add(bmain, "UnitTestBrush", OB_MODE_SCULPT);
  /* TODO: Ideally this shouldn't be needed, but BKE_brush_add generates an extra user. Remove this
   * once that has been fixed. */
  id_us_min(&brush->id);

  /* Normal Linked Data */
  brush->paint_curve = static_cast<PaintCurve *>(BKE_id_new(bmain, ID_PC, "UnitTestPaintCurve"));
  brush->mtex.tex = static_cast<Tex *>(BKE_id_new(bmain, ID_TE, "UnitTestTexture"));
  brush->mtex.tex->ima = static_cast<Image *>(BKE_id_new(bmain, ID_IM, "UnitTestImage"));

  /* Embedded Data */
  brush->mtex.tex->nodetree = BKE_id_new_nomain<bNodeTree>("UnitTestNodeTree");
  brush->mtex.tex->nodetree->id.flag |= ID_FLAG_EMBEDDED_DATA;

  Brush *duplicated_brush = BKE_brush_duplicate(
      bmain, brush, USER_DUP_OBDATA | USER_DUP_LINKED_ID, LIB_ID_DUPLICATE_IS_ROOT_ID);

  check_id_and_name(&brush->id, &duplicated_brush->id);
  check_id_and_name(&brush->paint_curve->id, &duplicated_brush->paint_curve->id);
  check_id_and_name(&brush->mtex.tex->id, &duplicated_brush->mtex.tex->id);
  check_id_and_name(&brush->mtex.tex->ima->id, &duplicated_brush->mtex.tex->ima->id);

  check_embedded_copy(&brush->mtex.tex->nodetree->id, &duplicated_brush->mtex.tex->nodetree->id);

  EXPECT_TRUE(bmain->nodetrees.is_empty());
}

TEST_F(BrushTest, deep_copy_grease_pencil_brush)
{
  /* Grease pencil brushes potentially have more ID linked to them, hence a separate test */

  Brush *brush = BKE_brush_add(bmain, "UnitTestBrush", OB_MODE_PAINT_GREASE_PENCIL);
  /* TODO: Ideally this shouldn't be needed, but #BKE_brush_add generates an extra user.
   * Remove this once that has been fixed. */
  id_us_min(&brush->id);

  /* Normal Linked Data */
  brush->paint_curve = static_cast<PaintCurve *>(BKE_id_new(bmain, ID_PC, "UnitTestPaintCurve"));
  brush->gpencil_settings->material = static_cast<Material *>(
      BKE_id_new(bmain, ID_MA, "UnitTestMaterial"));
  brush->gpencil_settings->material_alt = static_cast<Material *>(
      BKE_id_new(bmain, ID_MA, "UnitTestMaterialAlt"));

  Brush *duplicated_brush = BKE_brush_duplicate(
      bmain, brush, USER_DUP_OBDATA | USER_DUP_LINKED_ID, LIB_ID_DUPLICATE_IS_ROOT_ID);

  check_id_and_name(&brush->id, &duplicated_brush->id);
  check_id_and_name(&brush->paint_curve->id, &duplicated_brush->paint_curve->id);
  check_id_and_name(&brush->gpencil_settings->material->id,
                    &duplicated_brush->gpencil_settings->material->id);
  check_id_and_name(&brush->gpencil_settings->material_alt->id,
                    &duplicated_brush->gpencil_settings->material_alt->id);

  check_embedded_copy(&brush->gpencil_settings->material->nodetree->id,
                      &duplicated_brush->gpencil_settings->material->nodetree->id);
  check_embedded_copy(&brush->gpencil_settings->material_alt->nodetree->id,
                      &duplicated_brush->gpencil_settings->material_alt->nodetree->id);

  EXPECT_TRUE(bmain->nodetrees.is_empty());
}

/**
 * Production change that fails this test: decrementing `texture_active_index` for every removal,
 * including a slot after the active one (the bug in `BKE_brush_curve_patch_texture_slot_remove`).
 */
TEST_F(BrushTest, curve_patch_texture_slot_remove_keeps_active_when_later_slot_removed)
{
  Brush *brush = BKE_brush_add(bmain, "UnitTestBrush", OB_MODE_SCULPT);
  id_us_min(&brush->id);

  BKE_brush_curve_patch_texture_slot_add(*brush);
  BKE_brush_curve_patch_texture_slot_add(*brush);
  BKE_brush_curve_patch_texture_slot_add(*brush);
  BKE_brush_curve_patch_texture_slot_add(*brush);
  BrushCurvePatchTextureSlot *later = BKE_brush_curve_patch_texture_slot_add(*brush);

  brush->curve_patch.texture_active_index = 2;
  ASSERT_TRUE(BKE_brush_curve_patch_texture_slot_remove(*brush, *later));
  EXPECT_EQ(brush->curve_patch.texture_active_index, 2);
  EXPECT_EQ(brush->curve_patch.texture_slots.count(), 4);
}

TEST_F(BrushTest, curve_patch_texture_slot_remove_decrements_active_when_earlier_slot_removed)
{
  Brush *brush = BKE_brush_add(bmain, "UnitTestBrush", OB_MODE_SCULPT);
  id_us_min(&brush->id);

  BrushCurvePatchTextureSlot *earlier = BKE_brush_curve_patch_texture_slot_add(*brush);
  BKE_brush_curve_patch_texture_slot_add(*brush);
  BKE_brush_curve_patch_texture_slot_add(*brush);

  brush->curve_patch.texture_active_index = 2;
  ASSERT_TRUE(BKE_brush_curve_patch_texture_slot_remove(*brush, *earlier));
  EXPECT_EQ(brush->curve_patch.texture_active_index, 1);
  EXPECT_EQ(brush->curve_patch.texture_slots.count(), 2);
}

TEST_F(BrushTest, curve_patch_texture_slot_remove_clamps_active_when_last_slot_was_active)
{
  Brush *brush = BKE_brush_add(bmain, "UnitTestBrush", OB_MODE_SCULPT);
  id_us_min(&brush->id);

  BKE_brush_curve_patch_texture_slot_add(*brush);
  BKE_brush_curve_patch_texture_slot_add(*brush);
  BrushCurvePatchTextureSlot *last = BKE_brush_curve_patch_texture_slot_add(*brush);

  ASSERT_EQ(brush->curve_patch.texture_active_index, 2);
  ASSERT_TRUE(BKE_brush_curve_patch_texture_slot_remove(*brush, *last));
  EXPECT_EQ(brush->curve_patch.texture_active_index, 1);
  EXPECT_EQ(brush->curve_patch.texture_slots.count(), 2);
}

TEST_F(BrushTest, curve_patch_texture_slot_remove_resets_active_when_list_empties)
{
  Brush *brush = BKE_brush_add(bmain, "UnitTestBrush", OB_MODE_SCULPT);
  id_us_min(&brush->id);

  BrushCurvePatchTextureSlot *only = BKE_brush_curve_patch_texture_slot_add(*brush);
  ASSERT_TRUE(BKE_brush_curve_patch_texture_slot_remove(*brush, *only));
  EXPECT_EQ(brush->curve_patch.texture_active_index, 0);
  EXPECT_EQ(brush->curve_patch.texture_slots.count(), 0);
}

/* -------------------------------------------------------------------- */
/** \name Stale PBR Paint ID Backstop
 *
 * #BKE_brush_material_paint_stale_ids_clear compares addresses only, so these tests point the
 * brush at IDs living in a second #Main rather than at freed memory: absent from the #Main being
 * cleaned is exactly the state an undo step leaves behind, and nothing is ever dereferenced.
 * \{ */

class BrushStaleIDsTest : public BrushTest {
 public:
  Main *other_bmain = nullptr;

  void SetUp() override
  {
    BrushTest::SetUp();
    other_bmain = BKE_main_new();
  }

  void TearDown() override
  {
    BKE_main_free(other_bmain);
    BrushTest::TearDown();
  }

  /** A brush with an allocated #BrushMaterialPaint and no extra user from #BKE_brush_add. */
  Brush *brush_with_material_paint_add()
  {
    Brush *brush = BKE_brush_add(bmain, "UnitTestBrush", OB_MODE_SCULPT);
    id_us_min(&brush->id);
    BKE_brush_material_paint_ensure(brush);
    return brush;
  }
};

TEST_F(BrushStaleIDsTest, source_material_missing_from_main_is_cleared)
{
  Brush *brush = brush_with_material_paint_add();
  /* Deliberately no #id_us_plus: this stands in for a pointer an undo step left behind, whose
   * user count no longer exists. */
  brush->material_paint->source_material = static_cast<Material *>(
      BKE_id_new(other_bmain, ID_MA, "UnitTestMaterial"));

  EXPECT_EQ(BKE_brush_material_paint_stale_ids_clear(*bmain), 1);
  EXPECT_EQ(brush->material_paint->source_material, nullptr);
}

TEST_F(BrushStaleIDsTest, source_material_present_in_main_is_kept)
{
  Brush *brush = brush_with_material_paint_add();
  Material *ma = static_cast<Material *>(BKE_id_new(bmain, ID_MA, "UnitTestMaterial"));
  brush->material_paint->source_material = ma;
  id_us_plus(&ma->id);

  EXPECT_EQ(BKE_brush_material_paint_stale_ids_clear(*bmain), 0);
  EXPECT_EQ(brush->material_paint->source_material, ma);
}

TEST_F(BrushStaleIDsTest, source_layer_owner_missing_from_main_is_cleared)
{
  Brush *brush = brush_with_material_paint_add();
  brush->material_paint->source_layer_owner = static_cast<Material *>(
      BKE_id_new(other_bmain, ID_MA, "UnitTestLayerMaterial"));

  EXPECT_EQ(BKE_brush_material_paint_stale_ids_clear(*bmain), 1);
  EXPECT_EQ(brush->material_paint->source_layer_owner, nullptr);
}

TEST_F(BrushStaleIDsTest, channel_texture_missing_from_main_is_cleared)
{
  Brush *brush = brush_with_material_paint_add();
  brush->material_paint->channels[0].source_mtex.tex = static_cast<Tex *>(
      BKE_id_new(other_bmain, ID_TE, "UnitTestTexture"));

  EXPECT_EQ(BKE_brush_material_paint_stale_ids_clear(*bmain), 1);
  EXPECT_EQ(brush->material_paint->channels[0].source_mtex.tex, nullptr);
}

TEST_F(BrushStaleIDsTest, shared_mapping_texture_missing_from_main_is_cleared)
{
  Brush *brush = brush_with_material_paint_add();
  brush->material_paint->shared_source_mapping.tex = static_cast<Tex *>(
      BKE_id_new(other_bmain, ID_TE, "UnitTestTexture"));

  EXPECT_EQ(BKE_brush_material_paint_stale_ids_clear(*bmain), 1);
  EXPECT_EQ(brush->material_paint->shared_source_mapping.tex, nullptr);
}

TEST_F(BrushStaleIDsTest, every_stale_reference_is_counted)
{
  Brush *brush = brush_with_material_paint_add();
  brush->material_paint->source_material = static_cast<Material *>(
      BKE_id_new(other_bmain, ID_MA, "UnitTestMaterial"));
  brush->material_paint->source_layer_owner = static_cast<Material *>(
      BKE_id_new(other_bmain, ID_MA, "UnitTestLayerMaterial"));
  brush->material_paint->channels[0].source_mtex.tex = static_cast<Tex *>(
      BKE_id_new(other_bmain, ID_TE, "UnitTestTextureA"));
  brush->material_paint->shared_source_mapping.tex = static_cast<Tex *>(
      BKE_id_new(other_bmain, ID_TE, "UnitTestTextureB"));

  EXPECT_EQ(BKE_brush_material_paint_stale_ids_clear(*bmain), 4);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Source Material Localization
 *
 * #BrushMaterialPaint is allocated separately from #Brush (#MEM_new), so nothing reaches
 * #BrushMaterialPaint.source_material except the generic ID traversal in `brush_foreach_id()`.
 * These tests pin that down: if the traversal ever stops covering the field, a brush made local
 * keeps pointing at the linked material, which is both an illegal linked -> local reference and a
 * pointer that undo can leave dangling.
 * \{ */

class BrushSourceMaterialLocalTest : public BrushTest {
 public:
  /** Move \a id into \a lib, keeping the name map consistent. */
  void id_move_to_library(ID &id, Library *lib)
  {
    BKE_main_namemap_remove_id(*bmain, id);
    id.lib = lib;
    id.tag |= ID_TAG_EXTERN;
    BKE_main_namemap_get_unique_name(*bmain, id, id.name + 2);
  }
};

TEST_F(BrushSourceMaterialLocalTest, source_material_is_remapped)
{
  Brush *brush = BKE_brush_add(bmain, "UnitTestBrush", OB_MODE_SCULPT);
  id_us_min(&brush->id);
  BKE_brush_material_paint_ensure(brush);

  Material *ma_old = BKE_id_new<Material>(bmain, "UnitTestMaterialOld");
  Material *ma_new = BKE_id_new<Material>(bmain, "UnitTestMaterialNew");
  brush->material_paint->source_material = ma_old;
  id_us_plus(&ma_old->id);

  BKE_libblock_remap(bmain, ma_old, ma_new, ID_REMAP_SKIP_USER_CLEAR);

  /* The whole point: the remap has to reach a field inside the separately allocated
   * #BrushMaterialPaint, which it can only do through `brush_foreach_id()`. */
  EXPECT_EQ(brush->material_paint->source_material, ma_new);
}

TEST_F(BrushSourceMaterialLocalTest, source_layer_owner_is_remapped)
{
  Brush *brush = BKE_brush_add(bmain, "UnitTestBrush", OB_MODE_SCULPT);
  id_us_min(&brush->id);
  BKE_brush_material_paint_ensure(brush);

  Material *ma_old = BKE_id_new<Material>(bmain, "UnitTestLayerOld");
  Material *ma_new = BKE_id_new<Material>(bmain, "UnitTestLayerNew");
  brush->material_paint->source_layer_owner = ma_old;
  id_us_plus(&ma_old->id);

  BKE_libblock_remap(bmain, ma_old, ma_new, ID_REMAP_SKIP_USER_CLEAR);

  EXPECT_EQ(brush->material_paint->source_layer_owner, ma_new);
}

TEST_F(BrushSourceMaterialLocalTest, source_material_is_cleared_on_remap_to_null)
{
  Brush *brush = BKE_brush_add(bmain, "UnitTestBrush", OB_MODE_SCULPT);
  id_us_min(&brush->id);
  BKE_brush_material_paint_ensure(brush);

  Material *ma = BKE_id_new<Material>(bmain, "UnitTestMaterial");
  brush->material_paint->source_material = ma;
  id_us_plus(&ma->id);

  BKE_libblock_remap(bmain, ma, nullptr, ID_REMAP_SKIP_USER_CLEAR);

  EXPECT_EQ(brush->material_paint->source_material, nullptr);
}

TEST_F(BrushSourceMaterialLocalTest, make_local_localizes_brush_and_its_source_material)
{
  /* S3 of the spec: a linked brush whose source material is linked as well. Making the library
   * local has to localize both, and leave the brush pointing at the local copy of the material. */
  Library *lib = BKE_id_new<Library>(bmain, "UnitTestLibrary");

  Brush *brush = BKE_brush_add(bmain, "UnitTestBrush", OB_MODE_SCULPT);
  id_us_min(&brush->id);
  BKE_brush_material_paint_ensure(brush);

  Material *ma = BKE_id_new<Material>(bmain, "UnitTestMaterial");
  brush->material_paint->source_material = ma;
  id_us_plus(&ma->id);

  id_move_to_library(brush->id, lib);
  id_move_to_library(ma->id, lib);
  ASSERT_TRUE(ID_IS_LINKED(&brush->id));
  ASSERT_TRUE(ID_IS_LINKED(&ma->id));

  GHash *old_to_new_ids = BLI_ghash_ptr_new(__func__);
  BKE_library_make_local(bmain, lib, old_to_new_ids, false, false, false);

  /* #BKE_library_make_local may localize in place (the ID keeps its address and simply loses its
   * library) or through a copy recorded in the hash; accept either. */
  Brush *local_brush = static_cast<Brush *>(BLI_ghash_lookup(old_to_new_ids, brush));
  if (local_brush == nullptr) {
    local_brush = brush;
  }
  Material *local_ma = static_cast<Material *>(BLI_ghash_lookup(old_to_new_ids, ma));
  if (local_ma == nullptr) {
    local_ma = ma;
  }
  BLI_ghash_free(old_to_new_ids, nullptr, nullptr);

  ASSERT_NE(local_brush, nullptr);
  ASSERT_NE(local_brush->material_paint, nullptr);
  EXPECT_FALSE(ID_IS_LINKED(&local_brush->id));
  EXPECT_FALSE(ID_IS_LINKED(&local_ma->id));
  /* A local brush must never be left referencing the linked material. */
  EXPECT_EQ(local_brush->material_paint->source_material, local_ma);
  EXPECT_FALSE(ID_IS_LINKED(&local_brush->material_paint->source_material->id));
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Pressure floors (#Brush::size_min / #Brush::strength_min)
 * \{ */

TEST(BrushPressureFloor, zero_floor_keeps_the_curve_response)
{
  for (const float value : {-0.5f, 0.0f, 0.25f, 0.5f, 1.0f, 1.5f}) {
    EXPECT_EQ(BKE_brush_pressure_floor_apply(value, 0.0f), value);
  }
}

TEST(BrushPressureFloor, floor_is_clamped_to_the_unit_range)
{
  EXPECT_NEAR(BKE_brush_pressure_floor_apply(0.5f, -1.0f), 0.5f, 1e-6f);
  EXPECT_NEAR(BKE_brush_pressure_floor_apply(0.5f, 2.0f), 1.0f, 1e-6f);
}

TEST(BrushPressureFloor, remaps_the_response_into_floor_and_one)
{
  EXPECT_NEAR(BKE_brush_pressure_floor_apply(0.0f, 0.25f), 0.25f, 1e-6f);
  EXPECT_NEAR(BKE_brush_pressure_floor_apply(0.5f, 0.25f), 0.625f, 1e-6f);
  EXPECT_NEAR(BKE_brush_pressure_floor_apply(1.0f, 0.25f), 1.0f, 1e-6f);
  /* A floor of 1 collapses the whole response to full pressure. */
  EXPECT_EQ(BKE_brush_pressure_floor_apply(0.0f, 1.0f), 1.0f);
  EXPECT_EQ(BKE_brush_pressure_floor_apply(1.0f, 1.0f), 1.0f);
}

TEST_F(BrushTest, size_pressure_evaluate_applies_size_min)
{
  Brush *brush = BKE_brush_add(bmain, "UnitTestBrush", OB_MODE_SCULPT);
  id_us_min(&brush->id);

  /* Pressure disabled: the factor is neutral regardless of the floor. */
  brush->flag &= ~BRUSH_SIZE_PRESSURE;
  brush->size_min = 1.0f;
  EXPECT_EQ(BKE_brush_size_pressure_evaluate(*brush, 0.0f), 1.0f);

  brush->flag |= BRUSH_SIZE_PRESSURE;
  brush->size_min = 0.0f;
  EXPECT_EQ(BKE_brush_size_pressure_evaluate(*brush, 0.25f),
            BKE_curvemapping_evaluateF(brush->curve_size, 0, 0.25f));

  /* The floor lifts low pressure responses but leaves full pressure at 1. */
  brush->size_min = 0.4f;
  const float curve_low = BKE_curvemapping_evaluateF(brush->curve_size, 0, 0.1f);
  EXPECT_NEAR(BKE_brush_size_pressure_evaluate(*brush, 0.1f),
              0.4f + 0.6f * curve_low,
              1e-6f);
  EXPECT_NEAR(BKE_brush_size_pressure_evaluate(*brush, 1.0f), 1.0f, 1e-6f);
}

TEST_F(BrushTest, strength_pressure_evaluate_applies_strength_min)
{
  Brush *brush = BKE_brush_add(bmain, "UnitTestBrush", OB_MODE_SCULPT);
  id_us_min(&brush->id);

  brush->flag &= ~BRUSH_ALPHA_PRESSURE;
  brush->strength_min = 1.0f;
  EXPECT_EQ(BKE_brush_strength_pressure_evaluate(*brush, 0.0f), 1.0f);

  brush->flag |= BRUSH_ALPHA_PRESSURE;
  brush->strength_min = 0.5f;
  const float curve_low = BKE_curvemapping_evaluateF(brush->curve_strength, 0, 0.2f);
  EXPECT_NEAR(BKE_brush_strength_pressure_evaluate(*brush, 0.2f),
              0.5f + 0.5f * curve_low,
              1e-6f);
  EXPECT_NEAR(BKE_brush_strength_pressure_evaluate(*brush, 1.0f), 1.0f, 1e-6f);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Flow (#BKE_brush_flow_pressure_evaluate)
 * \{ */

TEST(BrushFlow, keeps_the_brush_flow_without_pressure_options)
{
  Brush brush{};
  brush.flow = 0.25f;
  EXPECT_FLOAT_EQ(BKE_brush_flow_pressure_evaluate(brush, 0.0f), 0.25f);
  EXPECT_FLOAT_EQ(BKE_brush_flow_pressure_evaluate(brush, 0.75f), 0.25f);
  EXPECT_FLOAT_EQ(BKE_brush_flow_pressure_evaluate(brush, 1.0f), 0.25f);
}

TEST(BrushFlow, follows_pressure_and_its_invert)
{
  Brush brush{};
  brush.flow = 0.5f;
  brush.paint_flags |= BRUSH_PAINT_FLOW_PRESSURE;
  EXPECT_NEAR(BKE_brush_flow_pressure_evaluate(brush, 0.25f), 0.125f, 1e-6f);
  EXPECT_NEAR(BKE_brush_flow_pressure_evaluate(brush, 1.0f), 0.5f, 1e-6f);

  brush.paint_flags |= BRUSH_PAINT_FLOW_PRESSURE_INVERT;
  EXPECT_NEAR(BKE_brush_flow_pressure_evaluate(brush, 0.25f), 0.375f, 1e-6f);
  EXPECT_NEAR(BKE_brush_flow_pressure_evaluate(brush, 1.0f), 0.0f, 1e-6f);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Stencil tiling wrap (#BKE_brush_stencil_wrap_coord)
 * \{ */

TEST(BrushStencilWrap, leaves_coordinates_inside_the_tile)
{
  EXPECT_FLOAT_EQ(BKE_brush_stencil_wrap_coord(10.0f, 256.0f), 10.0f);
  EXPECT_FLOAT_EQ(BKE_brush_stencil_wrap_coord(-10.0f, 256.0f), -10.0f);
  EXPECT_FLOAT_EQ(BKE_brush_stencil_wrap_coord(0.0f, 256.0f), 0.0f);
}

TEST(BrushStencilWrap, repeats_past_the_bounds_into_the_half_open_range)
{
  /* 300 is 44 past dim on one side: one wrap lands at 300 - 2 * 256. */
  EXPECT_FLOAT_EQ(BKE_brush_stencil_wrap_coord(300.0f, 256.0f), -212.0f);
  EXPECT_FLOAT_EQ(BKE_brush_stencil_wrap_coord(-300.0f, 256.0f), 212.0f);
  /* The upper bound is exclusive: exactly dim wraps down by one full span. */
  EXPECT_FLOAT_EQ(BKE_brush_stencil_wrap_coord(256.0f, 256.0f), -256.0f);
}

TEST(BrushStencilWrap, non_positive_dimension_is_not_wrapped)
{
  for (const float dim : {0.0f, -16.0f}) {
    /* No finite tile: the coordinate is returned as-is for the caller's reject rule. */
    EXPECT_FLOAT_EQ(BKE_brush_stencil_wrap_coord(300.0f, dim), 300.0f);
    EXPECT_FLOAT_EQ(BKE_brush_stencil_wrap_coord(-1.0f, dim), -1.0f);
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Preserve Aspect (#BKE_brush_get_aspect_correction_from_ibuf)
 * \{ */

TEST(BrushAspect, ibuf_ratio_only_applies_when_the_mtex_opts_in)
{
  ImBuf *ibuf = IMB_allocImBuf(100, 200, ImBufFlags::Zero);

  MTex mtex{};
  mtex.brush_map_mode = MTEX_MAP_MODE_AREA;
  /* No PRESERVE_ASPECT bit: the image ratio is ignored. */
  EXPECT_EQ(BKE_brush_get_aspect_correction_from_ibuf(&mtex, ibuf), float2(1.0f));

  mtex.mapping_flags |= MTEX_MAPPING_PRESERVE_ASPECT;
  /* Tall image: widen X so it shrinks inside the square footprint. */
  EXPECT_EQ(BKE_brush_get_aspect_correction_from_ibuf(&mtex, ibuf), float2(2.0f, 1.0f));

  IMB_freeImBuf(ibuf);
  ibuf = IMB_allocImBuf(200, 100, ImBufFlags::Zero);
  /* Wide image: widen Y instead. */
  EXPECT_EQ(BKE_brush_get_aspect_correction_from_ibuf(&mtex, ibuf), float2(1.0f, 2.0f));
  IMB_freeImBuf(ibuf);
}

TEST(BrushAspect, fixed_footprint_mappings_and_missing_buffer_are_neutral)
{
  ImBuf *ibuf = IMB_allocImBuf(100, 200, ImBufFlags::Zero);

  MTex mtex{};
  mtex.mapping_flags |= MTEX_MAPPING_PRESERVE_ASPECT;

  mtex.brush_map_mode = MTEX_MAP_MODE_STENCIL;
  EXPECT_EQ(BKE_brush_get_aspect_correction_from_ibuf(&mtex, ibuf), float2(1.0f));

  mtex.brush_map_mode = MTEX_MAP_MODE_3D;
  EXPECT_EQ(BKE_brush_get_aspect_correction_from_ibuf(&mtex, ibuf), float2(1.0f));

  EXPECT_EQ(BKE_brush_get_aspect_correction_from_ibuf(&mtex, nullptr), float2(1.0f));

  IMB_freeImBuf(ibuf);
}

/** \} */

TEST_F(BrushTest, correction_preview_slot_prefers_the_edited_system)
{
  Brush brush{};
  brush.material_paint = BKE_brush_material_paint_create_default();
  Tex mask_tex{};
  Tex roughness_tex{};
  brush.mask_mtex.tex = &mask_tex;
  brush.mask_correction = MEM_new<BrushMaskCorrection>(__func__);
  brush.mask_correction->flag = BRUSH_MASK_CORRECTION_ENABLED;

  BrushMaterialPaintChannel &roughness =
      brush.material_paint->channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS];
  roughness.use = 1;
  roughness.source_mtex.tex = &roughness_tex;
  roughness.correction = MEM_new<BrushMaterialPaintCorrection>(__func__);
  roughness.correction->flag = BRUSH_MATERIAL_PAINT_CORRECTION_ENABLED;

  MTex storage{};
  {
    const BrushCorrectionPreviewSlot slot = BKE_brush_correction_preview_slot_get(
        brush,
        OB_MODE_TEXTURE_PAINT,
        /*prefer_material=*/false,
        /*preferred_channel=*/-1,
        storage);
    EXPECT_TRUE(slot.is_mask);
    EXPECT_EQ(slot.mtex, &brush.mask_mtex);
    EXPECT_FALSE(slot.mask_invert);
  }
  {
    const BrushCorrectionPreviewSlot slot = BKE_brush_correction_preview_slot_get(
        brush,
        OB_MODE_TEXTURE_PAINT,
        /*prefer_material=*/true,
        /*preferred_channel=*/-1,
        storage);
    EXPECT_FALSE(slot.is_mask);
    EXPECT_EQ(slot.channel, PAINT_MATERIAL_CHANNEL_ROUGHNESS);
    EXPECT_EQ(slot.mtex, &storage);
  }
  /* Sculpt: the mode's legacy Mask slot (#Brush.mtex) is empty on a PBR brush, so the preview
   * must sample the Mask layer the brush paints with (#Brush.mask_mtex). */
  {
    const BrushCorrectionPreviewSlot slot = BKE_brush_correction_preview_slot_get(
        brush, OB_MODE_SCULPT, /*prefer_material=*/false, /*preferred_channel=*/-1, storage);
    EXPECT_TRUE(slot.is_mask);
    EXPECT_EQ(slot.mtex, &brush.mask_mtex);
  }
  /* Mask slot switched off by the PBR settings: the Mask is unavailable and is never substituted
   * by Material when the Mask is what the user edited. */
  brush.material_paint->mask_texture_disabled = 1;
  {
    const BrushCorrectionPreviewSlot slot = BKE_brush_correction_preview_slot_get(
        brush,
        OB_MODE_TEXTURE_PAINT,
        /*prefer_material=*/false,
        /*preferred_channel=*/-1,
        storage);
    EXPECT_EQ(slot.mtex, nullptr);
  }
  /* Editing a Material correction still previews the Material channel. */
  {
    const BrushCorrectionPreviewSlot slot = BKE_brush_correction_preview_slot_get(
        brush,
        OB_MODE_TEXTURE_PAINT,
        /*prefer_material=*/true,
        /*preferred_channel=*/-1,
        storage);
    EXPECT_FALSE(slot.is_mask);
    EXPECT_EQ(slot.channel, PAINT_MATERIAL_CHANNEL_ROUGHNESS);
  }
  /* The channel the user just edited wins over the preview order: a correction on Base Color too
   * must not shadow Roughness when Roughness is the preferred channel (nor the reverse). */
  Tex base_color_tex{};
  BrushMaterialPaintChannel &base_color =
      brush.material_paint->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR];
  base_color.use = 1;
  base_color.source_mtex.tex = &base_color_tex;
  base_color.correction = MEM_new<BrushMaterialPaintCorrection>(__func__);
  base_color.correction->flag = BRUSH_MATERIAL_PAINT_CORRECTION_ENABLED;
  {
    const BrushCorrectionPreviewSlot slot = BKE_brush_correction_preview_slot_get(
        brush,
        OB_MODE_TEXTURE_PAINT,
        /*prefer_material=*/true,
        /*preferred_channel=*/PAINT_MATERIAL_CHANNEL_ROUGHNESS,
        storage);
    EXPECT_FALSE(slot.is_mask);
    EXPECT_EQ(slot.channel, PAINT_MATERIAL_CHANNEL_ROUGHNESS);
    EXPECT_EQ(slot.mtex, &storage);
  }
  {
    const BrushCorrectionPreviewSlot slot = BKE_brush_correction_preview_slot_get(
        brush,
        OB_MODE_TEXTURE_PAINT,
        /*prefer_material=*/true,
        /*preferred_channel=*/PAINT_MATERIAL_CHANNEL_BASE_COLOR,
        storage);
    EXPECT_FALSE(slot.is_mask);
    EXPECT_EQ(slot.channel, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
    EXPECT_EQ(slot.mtex, &storage);
  }
  /* Nothing corrected -> nothing to preview. */
  BKE_brush_mask_correction_free(brush.mask_correction);
  brush.mask_correction = nullptr;
  BKE_brush_material_paint_free(brush.material_paint);
  brush.material_paint = nullptr;
  brush.mask_mtex.tex = nullptr;
  {
    const BrushCorrectionPreviewSlot slot = BKE_brush_correction_preview_slot_get(
        brush,
        OB_MODE_TEXTURE_PAINT,
        /*prefer_material=*/false,
        /*preferred_channel=*/-1,
        storage);
    EXPECT_EQ(slot.mtex, nullptr);
  }
}

}  // namespace blender
