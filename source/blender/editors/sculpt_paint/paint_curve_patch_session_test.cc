/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>

#include "testing/testing.h"

#include "BKE_gtest_base.hh"
#include "BKE_brush.hh"
#include "BKE_global.hh"
#include "BKE_image.hh"
#include "BKE_lib_id.hh"
#include "BKE_main.hh"
#include "BKE_material.hh"
#include "BKE_object_types.hh"
#include "BKE_paint_layers.hh"

#include "DNA_brush_types.h"
#include "DNA_image_types.h"
#include "DNA_material_types.h"
#include "DNA_object_types.h"

#include "IMB_imbuf.hh"
#include "IMB_imbuf_types.hh"

#include "MEM_guardedalloc.h"

#include "ED_curve_patch.hh"

#include "BLI_math_matrix.hh"
#include "BLI_math_rotation.hh"
#include "BLI_math_vector.hh"
#include "BLI_index_range.hh"
#include "BLI_set.hh"

#include "paint_curve_patch_layer.hh"
#include "paint_curve_patch_session.hh"
#include "paint_curve_patch_targets.hh"
#include "paint_image_curve_patch.hh"
#include "paint_image_written_bounds.hh"

#include "mesh/sculpt_intern.hh"

namespace blender::ed::sculpt_paint::tests {

/** Fixture: registers the CPP types and attribute providers CurvesGeometry needs. */
class paint_curve_patch_session : public bke::BlenderGTestBase {};

/* -------------------------------------------------------------------- */
/** \name Multi-object curve transform
 * \{ */

/** A two-point bezier control curve with distinct positions, handle positions and radii. */
static bke::CurvesGeometry test_control_curve()
{
  const std::array<float3, 2> positions = {float3(1.0f, 2.0f, 3.0f), float3(4.0f, 5.0f, 6.0f)};
  const std::array<float, 2> radii = {0.5f, 1.0f};
  bke::CurvesGeometry curve = curve_patch_control_curve_from_points(
      positions, radii, /*cyclic=*/false);
  /* The auto handles computed at construction are distinct from the pivots; move one so the
   * transform's handle coverage is actually exercised. */
  if (curve.attributes().contains("handle_left")) {
    curve.handle_positions_left_for_write()[0] += float3(0.25f, 0.0f, 0.0f);
  }
  return curve;
}

TEST_F(paint_curve_patch_session, curve_transform_moves_positions_and_handles)
{
  bke::CurvesGeometry curve = test_control_curve();
  ASSERT_TRUE(curve.attributes().contains("handle_left"));
  /* Copy rather than keep a span: the transform writes the position attribute, which may
   * reallocate it, leaving a span taken before the call dangling. */
  const Vector<float3> before(curve.positions().begin(), curve.positions().end());
  const float3 pivot_before = before[0];
  const float3 handle_before = curve.handle_positions_left().value()[0];

  const float4x4 translate = math::from_location<float4x4>(float3(10.0f, 0.0f, 0.0f));
  curve_patch_control_curve_transform(translate, curve);

  EXPECT_FLOAT_EQ(curve.positions()[0].x, pivot_before.x + 10.0f);
  EXPECT_FLOAT_EQ(curve.positions()[0].y, pivot_before.y);
  EXPECT_FLOAT_EQ(curve.positions()[0].z, pivot_before.z);
  EXPECT_FLOAT_EQ(curve.positions()[1].x, before[1].x + 10.0f);
  /* The handle moved by the SAME delta as its pivot: a transform that skipped the handle
   * attributes would leave the bezier distorted (the failure the anchor-seed bug produced). */
  const float3 handle_after = curve.handle_positions_left().value()[0];
  EXPECT_FLOAT_EQ(handle_after.x, handle_before.x + 10.0f);
  EXPECT_FLOAT_EQ(handle_after.y, handle_before.y);
  EXPECT_FLOAT_EQ(handle_after.z, handle_before.z);
  /* Radii are dimensionless multipliers and pass through. */
  EXPECT_FLOAT_EQ(curve.radius()[0], 0.5f);
  EXPECT_FLOAT_EQ(curve.radius()[1], 1.0f);
}

TEST_F(paint_curve_patch_session, curve_transform_composes_exactly)
{
  bke::CurvesGeometry curve = test_control_curve();
  const Vector<float3> positions_before(curve.positions().begin(), curve.positions().end());

  /* The exact composition a secondary target's mirror performs:
   * world_to_object(target) @ object_to_world(primary). */
  const float4x4 primary_to_world =
      math::from_location<float4x4>(float3(3.0f, -2.0f, 7.0f)) *
      math::from_rotation<float4x4>(math::EulerXYZ(0.3f, 0.0f, -0.6f));
  const float4x4 world_to_target =
      math::from_rotation<float4x4>(math::EulerXYZ(-0.1f, 0.2f, 0.5f)) *
      math::from_location<float4x4>(float3(-3.0f, 2.0f, -7.0f));
  curve_patch_control_curve_transform(primary_to_world, curve);
  curve_patch_control_curve_transform(world_to_target, curve);

  const float3 expected = math::transform_point(
      world_to_target, math::transform_point(primary_to_world, positions_before[0]));
  EXPECT_NEAR(curve.positions()[0].x, expected.x, 1e-5f);
  EXPECT_NEAR(curve.positions()[0].y, expected.y, 1e-5f);
  EXPECT_NEAR(curve.positions()[0].z, expected.z, 1e-5f);
}

TEST_F(paint_curve_patch_session, curve_transform_identity_keeps_curve)
{
  bke::CurvesGeometry curve = test_control_curve();
  const Vector<float3> positions_before(curve.positions().begin(), curve.positions().end());

  curve_patch_control_curve_transform(float4x4::identity(), curve);

  for (const int i : positions_before.index_range()) {
    EXPECT_FLOAT_EQ(curve.positions()[i].x, positions_before[i].x);
    EXPECT_FLOAT_EQ(curve.positions()[i].y, positions_before[i].y);
    EXPECT_FLOAT_EQ(curve.positions()[i].z, positions_before[i].z);
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/* NOTE: the target-structure tests below use fabricated `Object *` and `StrokeCache *`
 * identities. The invariant that makes that safe: NONE of the paths under test --
 * #CurvePatchSession::target_for / #items_for, #is_usable, #has_valid_target,
 * #curve_patch_session_has_commit_content (through #target_state, which only binds references the
 * test effect ignores), #curve_patch_session_remove_target, #curve_patch_target_mesh_claim (which
 * reads `ob.data` of a REAL stack object, never a fabricated one) -- may DEREFERENCE a fabricated
 * pointer; comparing, storing or binding a reference to it is fine. If a refactor makes one of
 * these paths read through the object or the cache, replace the sentinels with `MEM_new` /
 * `MEM_delete` stand-ins first.
 */

constexpr uintptr_t fake_object_a = uintptr_t(1);
constexpr uintptr_t fake_object_b = uintptr_t(2);

TEST_F(paint_curve_patch_session, primary_target_views_the_document)
{
  CurvePatchSession session;
  session.doc.patches.resize(2);
  const int64_t primary_index = session.targets.append_and_get_index_as();
  CurvePatchObjectTarget &primary = session.targets[primary_index];
  primary.ob = reinterpret_cast<Object *>(fake_object_a);
  primary.is_primary = true;
  session.owner = primary.ob;

  MutableSpan<CurvePatchItem> items = session.items_for(primary);
  ASSERT_EQ(items.size(), 2);
  /* The primary's items ARE the document's: mutating one mutates the document (no mirror copy). */
  items[0].curve_id = 42;
  EXPECT_EQ(session.doc.patches[0].curve_id, 42);
  EXPECT_EQ(session.target_for(*primary.ob), &primary);
}

TEST_F(paint_curve_patch_session, secondary_target_reads_its_mirror_index_parallel)
{
  CurvePatchSession session;
  session.doc.patches.resize(3);
  for (const int i : session.doc.patches.index_range()) {
    session.doc.patches[i].curve_id = 100 + i;
    session.doc.patches[i].name = "curve-" + std::to_string(i);
  }
  const int64_t primary_index = session.targets.append_and_get_index_as();
  session.targets[primary_index].ob = reinterpret_cast<Object *>(fake_object_a);
  session.targets[primary_index].is_primary = true;
  session.owner = session.targets[primary_index].ob;

  const int64_t secondary_index = session.targets.append_and_get_index_as();
  CurvePatchObjectTarget &secondary = session.targets[secondary_index];
  secondary.ob = reinterpret_cast<Object *>(fake_object_b);
  secondary.is_primary = false;
  secondary.mirror_items.resize(3);
  for (const int i : secondary.mirror_items.index_range()) {
    secondary.mirror_items[i].curve_id = session.doc.patches[i].curve_id;
    secondary.mirror_items[i].name = session.doc.patches[i].name;
  }
  CurvePatchObjectTarget &primary = session.targets[primary_index];

  Span<CurvePatchItem> items = session.items_for(secondary);
  ASSERT_EQ(items.size(), 3);
  for (const int i : items.index_range()) {
    /* Index-parallel to the document, identity carried. */
    EXPECT_EQ(items[i].curve_id, session.doc.patches[i].curve_id);
    EXPECT_EQ(items[i].name, session.doc.patches[i].name);
    /* And NOT the document's own storage: the secondary stamps its mirror. */
    EXPECT_NE(&items[i], &session.doc.patches[i]);
  }
  EXPECT_EQ(session.target_for(*secondary.ob), &secondary);
  EXPECT_EQ(session.target_for(*primary.ob), &primary);
}

TEST_F(paint_curve_patch_session, target_for_misses_unknown_object)
{
  CurvePatchSession session;
  const int64_t primary_index = session.targets.append_and_get_index_as();
  CurvePatchObjectTarget &primary = session.targets[primary_index];
  primary.ob = reinterpret_cast<Object *>(fake_object_a);
  primary.is_primary = true;
  session.owner = primary.ob;

  EXPECT_EQ(session.target_for(*reinterpret_cast<Object *>(fake_object_b)), nullptr);
}

/** Minimal effect used to exercise the target predicates without a sculpt session. */
class test_effect : public CurvePatchEffect {
 public:
  explicit test_effect(const bool has_content,
                       const std::optional<rcti> written = std::nullopt)
      : has_content_(has_content), written_(written)
  {
  }

  UpdateType update_type() const override
  {
    return UpdateType::Position;
  }
  int64_t element_num(Object & /*ob*/) const override
  {
    return 0;
  }
  void restore(CurvePatchTargetState & /*target*/) override {}
  void begin_restamp(const Depsgraph & /*depsgraph*/,
                     CurvePatchTargetState & /*target*/) override
  {
  }
  void apply_pass(const Depsgraph & /*depsgraph*/,
                  const Brush & /*brush*/,
                  CurvePatchTargetState & /*target*/,
                  const CurvePatchItem & /*item*/) override
  {
  }
  void end_restamp(CurvePatchTargetState & /*target*/) override {}
  bool commit_has_content(const CurvePatchTargetState & /*target*/) const override
  {
    return has_content_;
  }
  void commit_push_nodes(const Depsgraph & /*depsgraph*/,
                         CurvePatchTargetState & /*target*/) override
  {
  }
  int64_t snapshot_size() const override
  {
    return 0;
  }
  bool written_pixel_rect(rcti &r_rect) const override
  {
    if (!written_.has_value()) {
      return false;
    }
    r_rect = *written_;
    return true;
  }

 private:
  bool has_content_;
  std::optional<rcti> written_;
};

/** A non-null sentinel is enough: none of these tests dereferences the cache. */
static StrokeCache *fake_cache()
{
  return reinterpret_cast<StrokeCache *>(uintptr_t(3));
}

TEST_F(paint_curve_patch_session, usable_targets_are_skipped_individually)
{
  CurvePatchSession session;
  const int64_t primary_index = session.targets.append_and_get_index_as();
  session.targets[primary_index].ob = reinterpret_cast<Object *>(fake_object_a);
  session.targets[primary_index].cache = fake_cache();
  session.targets[primary_index].effect = std::make_unique<test_effect>(false);
  session.targets[primary_index].is_primary = true;
  session.owner = session.targets[primary_index].ob;

  const int64_t secondary_index = session.targets.append_and_get_index_as();
  session.targets[secondary_index].ob = reinterpret_cast<Object *>(fake_object_b);
  session.targets[secondary_index].cache = fake_cache();
  session.targets[secondary_index].effect = std::make_unique<test_effect>(false);
  session.targets[secondary_index].is_primary = false;

  CurvePatchObjectTarget &primary = session.targets[primary_index];
  CurvePatchObjectTarget &secondary = session.targets[secondary_index];
  EXPECT_TRUE(session.has_valid_target());
  EXPECT_TRUE(primary.is_usable());
  EXPECT_TRUE(secondary.is_usable());

  /* A broken secondary must not invalidate the primary. */
  secondary.apply.invalidated = true;
  EXPECT_TRUE(session.has_valid_target());
  EXPECT_TRUE(primary.is_usable());
  EXPECT_FALSE(secondary.is_usable());

  primary.apply.invalidated = true;
  EXPECT_FALSE(session.has_valid_target());
}

TEST_F(paint_curve_patch_session, commit_without_content_opens_no_step)
{
  CurvePatchSession session;
  CurvePatchObjectTarget &primary = session.targets[session.targets.append_and_get_index_as()];
  primary.ob = reinterpret_cast<Object *>(fake_object_a);
  primary.cache = fake_cache();
  primary.effect = std::make_unique<test_effect>(false);
  primary.is_primary = true;
  session.owner = primary.ob;

  /* This is the predicate `curve_patch_finish_commit()` checks before touching the undo stack.
   * False means it returns without calling `push_end_all_ex()` at all. */
  EXPECT_FALSE(curve_patch_session_has_commit_content(session));
  primary.effect = std::make_unique<test_effect>(true);
  EXPECT_TRUE(curve_patch_session_has_commit_content(session));
}

TEST_F(paint_curve_patch_session, session_written_rect_reads_the_primary_effect)
{
  /* The exact read the modal and mode-exit commit paths perform: the session's primary effect is
   * the only source of the final re-stamp's written rectangle. */
  CurvePatchSession session;
  CurvePatchObjectTarget &primary = session.targets[session.targets.append_and_get_index_as()];
  primary.is_primary = true;
  primary.effect = std::make_unique<test_effect>(false, rcti{10, 20, 30, 40});

  rcti rect = {0, 0, 0, 0};
  ASSERT_TRUE(curve_patch_layer_session_written_rect(session, rect));
  EXPECT_EQ(rect.xmin, 10);
  EXPECT_EQ(rect.xmax, 20);
  EXPECT_EQ(rect.ymin, 30);
  EXPECT_EQ(rect.ymax, 40);

  /* An effect that wrote nothing reports false rather than handing back a rectangle. */
  primary.effect = std::make_unique<test_effect>(false);
  EXPECT_FALSE(curve_patch_layer_session_written_rect(session, rect));
}

TEST_F(paint_curve_patch_session, shared_mesh_dedup_uses_the_data_id)
{
  Set<const ID *> taken_meshes;
  Object first = {};
  Object second = {};
  Object third = {};
  first.data = reinterpret_cast<ID *>(uintptr_t(11));
  second.data = reinterpret_cast<ID *>(uintptr_t(11));
  third.data = reinterpret_cast<ID *>(uintptr_t(12));

  EXPECT_TRUE(curve_patch_target_mesh_claim(taken_meshes, first));
  EXPECT_FALSE(curve_patch_target_mesh_claim(taken_meshes, second));
  EXPECT_TRUE(curve_patch_target_mesh_claim(taken_meshes, third));
}

TEST_F(paint_curve_patch_session, detaching_removes_only_that_secondary)
{
  Object *primary_ob = reinterpret_cast<Object *>(fake_object_a);
  Object *secondary_ob = reinterpret_cast<Object *>(fake_object_b);
  Object *other_ob = reinterpret_cast<Object *>(uintptr_t(5));

  CurvePatchSession session;
  const int64_t primary_index = session.targets.append_and_get_index_as();
  session.targets[primary_index].ob = primary_ob;
  session.targets[primary_index].is_primary = true;
  const int64_t secondary_index = session.targets.append_and_get_index_as();
  session.targets[secondary_index].ob = secondary_ob;
  const int64_t other_index = session.targets.append_and_get_index_as();
  session.targets[other_index].ob = other_ob;

  EXPECT_TRUE(curve_patch_session_remove_target(session, *secondary_ob));
  EXPECT_EQ(session.targets.size(), 2);
  EXPECT_EQ(session.target_for(*secondary_ob), nullptr);
  const CurvePatchObjectTarget *remaining_primary = session.target_for(*primary_ob);
  const CurvePatchObjectTarget *remaining_other = session.target_for(*other_ob);
  ASSERT_NE(remaining_primary, nullptr);
  ASSERT_NE(remaining_other, nullptr);
  EXPECT_EQ(remaining_primary->ob, primary_ob);
  EXPECT_EQ(remaining_other->ob, other_ob);
  EXPECT_FALSE(curve_patch_session_remove_target(session, *secondary_ob));
}

TEST_F(paint_curve_patch_session, mirror_round_trip_uses_world_scale)
{
  bke::ObjectRuntime primary_runtime;
  bke::ObjectRuntime target_runtime;
  Object primary_ob = {};
  Object target_ob = {};
  primary_ob.runtime = &primary_runtime;
  target_ob.runtime = &target_runtime;

  /* Parent transforms are already baked into the world matrices. The different uniform scales
   * make the radius conversion observable. */
  primary_runtime.object_to_world =
      math::from_location<float4x4>(float3(3.0f, -2.0f, 1.0f)) *
      math::from_rotation<float4x4>(math::EulerXYZ(0.2f, -0.1f, 0.4f)) *
      math::from_scale<float4x4>(float3(2.0f));
  target_runtime.object_to_world =
      math::from_location<float4x4>(float3(-4.0f, 1.0f, 2.0f)) *
      math::from_rotation<float4x4>(math::EulerXYZ(-0.3f, 0.25f, -0.2f)) *
      math::from_scale<float4x4>(float3(4.0f));
  primary_runtime.world_to_object = math::invert(primary_runtime.object_to_world);
  target_runtime.world_to_object = math::invert(target_runtime.object_to_world);

  CurvePatchSession session;
  session.owner = &primary_ob;
  session.doc.patches.resize(1);
  CurvePatchItem &src = session.doc.patches[0];
  src.control_curve = test_control_curve();
  src.params.radius = 2.0f;
  src.params.radius_per_size = 3.0f;
  src.params.jitter_amount = 0.5f;
  session.doc.revision = curve_patch_document_content_revision(session.doc);

  CurvePatchObjectTarget &target = session.targets[session.targets.append_and_get_index_as()];
  target.ob = &target_ob;
  target.is_primary = false;
  curve_patch_target_mirror_sync(session, target, nullptr);

  ASSERT_EQ(target.mirror_items.size(), 1);
  const CurvePatchItem &mirror = target.mirror_items[0];
  EXPECT_NEAR(mirror.params.radius, 1.0f, 1e-5f);
  EXPECT_NEAR(mirror.params.radius_per_size, 1.5f, 1e-5f);
  EXPECT_NEAR(mirror.params.jitter_amount, 0.25f, 1e-5f);

  const float3 expected = math::transform_point(
      target_runtime.world_to_object,
      math::transform_point(primary_runtime.object_to_world, src.control_curve.positions()[0]));
  EXPECT_NEAR(mirror.control_curve.positions()[0].x, expected.x, 1e-5f);
  EXPECT_NEAR(mirror.control_curve.positions()[0].y, expected.y, 1e-5f);
  EXPECT_NEAR(mirror.control_curve.positions()[0].z, expected.z, 1e-5f);
}

TEST_F(paint_curve_patch_session, document_revision_tracks_curve_and_params)
{
  CurvePatchSession session;
  session.doc.patches.resize(1);
  CurvePatchItem &item = session.doc.patches[0];
  item.control_curve = test_control_curve();

  const uint64_t initial = curve_patch_document_content_revision(session.doc);
  EXPECT_EQ(curve_patch_document_content_revision(session.doc), initial);

  item.params.radius += 0.5f;
  const uint64_t params_changed = curve_patch_document_content_revision(session.doc);
  EXPECT_NE(params_changed, initial);

  item.control_curve.positions_for_write()[0] += float3(0.25f, 0.0f, 0.0f);
  item.control_curve.tag_positions_changed();
  EXPECT_NE(curve_patch_document_content_revision(session.doc), params_changed);
}

/** \} */

TEST_F(paint_curve_patch_session, active_source_curve_maps_to_filtered_patch)
{
  CurvePatchSession session;
  session.doc.patches.resize(2);
  session.doc.patches[0].source_curve_index = 1;
  session.doc.patches[1].source_curve_index = 3;

  EXPECT_EQ(curve_patch_index_for_source_curve(session.doc, 1), 0);
  EXPECT_EQ(curve_patch_index_for_source_curve(session.doc, 3), 1);
}

TEST_F(paint_curve_patch_session, missing_source_curve_is_reported_as_unmapped)
{
  CurvePatchSession session;
  session.doc.patches.resize(2);
  session.doc.patches[0].source_curve_index = 2;
  session.doc.patches[1].source_curve_index = 4;

  EXPECT_EQ(curve_patch_index_for_source_curve(session.doc, 0), -1);
  EXPECT_EQ(curve_patch_index_for_source_curve(session.doc, 5), -1);
}

TEST_F(paint_curve_patch_session, missing_source_curve_has_no_fallback_for_empty_session)
{
  const CurvePatchSession session;
  EXPECT_EQ(curve_patch_index_for_source_curve(session.doc, 0), -1);
}

TEST_F(paint_curve_patch_session, overlay_data_is_empty_without_session)
{
  blender::CurvePatchOverlayData data;
  data.splines.append(nullptr);
  data.active_index = 4;

  blender::ED_curve_patch_overlay_data_get(static_cast<const CurvePatchSession *>(nullptr), data);

  EXPECT_TRUE(data.splines.is_empty());
  EXPECT_EQ(data.active_index, -1);
}

TEST_F(paint_curve_patch_session, overlay_data_lists_all_splines_and_marks_active)
{
  CurvePatchSession session;
  session.doc.patches.resize(2);
  session.doc.active_patch = 1;

  blender::CurvePatchOverlayData data;
  blender::ED_curve_patch_overlay_data_get(&session, data);

  ASSERT_EQ(data.splines.size(), 2);
  EXPECT_EQ(data.splines[0], &session.doc.patches[0].control_curve);
  EXPECT_EQ(data.splines[1], &session.doc.patches[1].control_curve);
  EXPECT_EQ(data.active_index, 1);
}

TEST_F(paint_curve_patch_session, overlay_data_has_no_active_on_half_built_session)
{
  CurvePatchSession session;
  session.doc.active_patch = 0;

  blender::CurvePatchOverlayData data;
  blender::ED_curve_patch_overlay_data_get(&session, data);

  EXPECT_TRUE(data.splines.is_empty());
  EXPECT_EQ(data.active_index, -1);
}

TEST_F(paint_curve_patch_session, curve_patch_stroke_target_table)
{
  Main *bmain = BKE_main_new();
  Brush *paint = BKE_brush_add(bmain, "CPStrokePaint", OB_MODE_SCULPT);
  paint->sculpt_brush_type = SCULPT_BRUSH_TYPE_PAINT;
  Brush *draw = BKE_brush_add(bmain, "CPStrokeDraw", OB_MODE_SCULPT);
  draw->sculpt_brush_type = SCULPT_BRUSH_TYPE_DRAW;
  Brush *draw_cp = BKE_brush_add(bmain, "CPStrokeDrawCP", OB_MODE_SCULPT);
  draw_cp->sculpt_brush_type = SCULPT_BRUSH_TYPE_DRAW;
  draw_cp->stroke_method = BRUSH_STROKE_CURVE_PATCH;
  Brush *mask = BKE_brush_add(bmain, "CPStrokeMask", OB_MODE_SCULPT);
  mask->sculpt_brush_type = SCULPT_BRUSH_TYPE_MASK;
  mask->mask_tool = BRUSH_MASK_SMOOTH;
  Brush *mask_draw = BKE_brush_add(bmain, "CPStrokeMaskDraw", OB_MODE_SCULPT);
  mask_draw->sculpt_brush_type = SCULPT_BRUSH_TYPE_MASK;
  mask_draw->mask_tool = BRUSH_MASK_DRAW;
  Brush *erase = BKE_brush_add(bmain, "CPStrokeErase", OB_MODE_SCULPT);
  erase->sculpt_brush_type = SCULPT_BRUSH_TYPE_ERASE;
  Brush *smear = BKE_brush_add(bmain, "CPStrokeSmear", OB_MODE_SCULPT);
  smear->sculpt_brush_type = SCULPT_BRUSH_TYPE_SMEAR;
  Brush *blur = BKE_brush_add(bmain, "CPStrokeBlur", OB_MODE_SCULPT);
  blur->sculpt_brush_type = SCULPT_BRUSH_TYPE_BLUR;
  /* Another effect's snapshot: a Paint Brush carrying the private ".CP " prefix. */
  Brush *foreign = BKE_brush_add(bmain, "CPStrokeForeign", OB_MODE_SCULPT);
  foreign->sculpt_brush_type = SCULPT_BRUSH_TYPE_PAINT;
  foreign->stroke_method = BRUSH_STROKE_CURVE_PATCH;
  BKE_libblock_rename(*bmain, foreign->id, ".CP ForeignSnapshot");
  Brush *snapshot = BKE_brush_add(bmain, "CPStrokeSnapshot", OB_MODE_SCULPT);
  ASSERT_TRUE(BKE_paint_layers_curve_patch_brush_is_assignable(*paint));
  ASSERT_FALSE(BKE_paint_layers_curve_patch_brush_is_assignable(*draw));
  ASSERT_FALSE(BKE_paint_layers_curve_patch_brush_can_stamp(*mask));
  /* The two-level rule: a Mask Draw brush can stamp a patch but is not a Paint Brush, so it is
   * never offered nor taken; the map writers (Erase, Smear, Blur) cannot stamp a patch at all; and
   * a snapshot is private to its row. */
  ASSERT_TRUE(BKE_paint_layers_curve_patch_brush_can_stamp(*mask_draw));
  ASSERT_FALSE(BKE_paint_layers_curve_patch_brush_is_assignable(*mask_draw));
  ASSERT_FALSE(BKE_paint_layers_curve_patch_brush_can_stamp(*erase));
  ASSERT_FALSE(BKE_paint_layers_curve_patch_brush_can_stamp(*smear));
  ASSERT_FALSE(BKE_paint_layers_curve_patch_brush_can_stamp(*blur));
  ASSERT_FALSE(BKE_paint_layers_curve_patch_brush_is_assignable(*foreign));

  MaterialPaintLayer row;
  MaterialPaintLayerCurvePatch payload;
  row.source = MA_PAINT_LAYER_SOURCE_CURVE_PATCH;
  row.curve_patch = &payload;

  /* Anything that is not a Curve Patch effect is painted as usual. */
  MaterialPaintLayer plain;
  EXPECT_EQ(curve_patch_layer_stroke_target(plain, paint, false), CurvePatchStrokeTarget::Allow);
  EXPECT_EQ(curve_patch_layer_stroke_target(plain, nullptr, false), CurvePatchStrokeTarget::Allow);

  /* No snapshot: a usable Paint Brush seeds one; a mask brush (Draw or Smooth) writes no maps but
   * edits the mask itself, so it is allowed like any other non-map brush. */
  payload.brush = nullptr;
  EXPECT_EQ(curve_patch_layer_stroke_target(row, paint, false), CurvePatchStrokeTarget::Adopt);
  EXPECT_EQ(curve_patch_layer_stroke_target(row, mask, false), CurvePatchStrokeTarget::Allow);

  /* The row's snapshot in hand: the live session owns the stroke; without one the tool is entered
   * so a stray press cannot start a patch the row does not keep. */
  payload.brush = snapshot;
  EXPECT_EQ(curve_patch_layer_stroke_target(row, snapshot, true), CurvePatchStrokeTarget::Allow);
  EXPECT_EQ(curve_patch_layer_stroke_target(row, snapshot, false),
            CurvePatchStrokeTarget::Redirect);

  /* Another brush: a usable Paint Brush enters the effect's tool, an unusable one is refused. A
   * mask brush is never taken as the effect's brush but still sculpts the mask. */
  EXPECT_EQ(curve_patch_layer_stroke_target(row, paint, false), CurvePatchStrokeTarget::Redirect);
  EXPECT_EQ(curve_patch_layer_stroke_target(row, mask, false), CurvePatchStrokeTarget::Allow);

  /* A geometry brush keeps sculpting on an active effect row, and is never adopted as its brush;
   * with the Curve Patch stroke method it would start a free patch, so it is refused. */
  EXPECT_EQ(curve_patch_layer_stroke_target(row, draw, false), CurvePatchStrokeTarget::Allow);
  EXPECT_EQ(curve_patch_layer_stroke_target(row, draw_cp, false), CurvePatchStrokeTarget::Refuse);
  payload.brush = nullptr;
  EXPECT_EQ(curve_patch_layer_stroke_target(row, draw, false), CurvePatchStrokeTarget::Allow);
  EXPECT_EQ(curve_patch_layer_stroke_target(row, draw_cp, false), CurvePatchStrokeTarget::Refuse);

  /* Without a snapshot: the map writers are not Paint Brushes, so none of them seeds one; a Mask
   * Draw brush sculpts the mask instead of writing the maps (allowed), unless it carries the Curve
   * Patch stroke method (it would start a patch outside the effect); and a snapshot is never
   * adopted from another row. */
  EXPECT_EQ(curve_patch_layer_stroke_target(row, erase, false), CurvePatchStrokeTarget::Refuse);
  EXPECT_EQ(curve_patch_layer_stroke_target(row, smear, false), CurvePatchStrokeTarget::Refuse);
  EXPECT_EQ(curve_patch_layer_stroke_target(row, blur, false), CurvePatchStrokeTarget::Refuse);
  EXPECT_EQ(curve_patch_layer_stroke_target(row, foreign, false), CurvePatchStrokeTarget::Refuse);
  EXPECT_EQ(curve_patch_layer_stroke_target(row, mask_draw, false), CurvePatchStrokeTarget::Allow);
  mask_draw->stroke_method = BRUSH_STROKE_CURVE_PATCH;
  EXPECT_EQ(curve_patch_layer_stroke_target(row, mask_draw, false), CurvePatchStrokeTarget::Refuse);

  /* With the row's snapshot in hand, the same edge brushes are refused instead of taken: entering
   * the tool is reserved for a Paint Brush in hand. */
  payload.brush = snapshot;
  EXPECT_EQ(curve_patch_layer_stroke_target(row, erase, false), CurvePatchStrokeTarget::Refuse);
  EXPECT_EQ(curve_patch_layer_stroke_target(row, smear, false), CurvePatchStrokeTarget::Refuse);
  EXPECT_EQ(curve_patch_layer_stroke_target(row, blur, false), CurvePatchStrokeTarget::Refuse);
  EXPECT_EQ(curve_patch_layer_stroke_target(row, foreign, false), CurvePatchStrokeTarget::Refuse);

  BKE_main_free(bmain);
}

/* -------------------------------------------------------------------- */
/** \name Cropped row lifecycle
 *
 * The helpers below build the smallest real material a Curve Patch row needs: a generated map
 * whose pixels record their own coordinate, so a moved or re-cropped map is checked pixel by
 * pixel. The lifecycle functions under test only need the material and the row -- no object, no
 * sculpt session.
 * \{ */

namespace {

Image *add_lifecycle_image(Main &bmain, const char *name, const int side)
{
  const float clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  Image *image = BKE_image_add_generated(
      &bmain, side, side, name, 32, false, IMA_GENTYPE_BLANK, clear, false, true, false);
  if (image == nullptr) {
    return nullptr;
  }
  void *lock = nullptr;
  ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
  if (ibuf == nullptr) {
    return nullptr;
  }
  uchar *pixels = ibuf->byte_data_for_write();
  for (const int y : IndexRange(ibuf->y)) {
    for (const int x : IndexRange(ibuf->x)) {
      const int64_t i = (int64_t(y) * ibuf->x + x) * 4;
      pixels[i + 0] = uchar(x % 251);
      pixels[i + 1] = uchar(y % 251);
      pixels[i + 2] = 128;
      pixels[i + 3] = 255;
    }
  }
  BKE_image_release_ibuf(image, ibuf, lock);
  return image;
}

/** The production shape of a row map: a generated UDIM image with only the base tile 1001, as
 * #BKE_paint_layers_target_ensure_writable creates every paint-layer map. */
Image *add_lifecycle_tiled_image(Main &bmain, const char *name, const int side)
{
  const float clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  Image *image = BKE_image_add_generated(
      &bmain, side, side, name, 32, false, IMA_GENTYPE_BLANK, clear, false, true, /*tiled=*/true);
  if (image == nullptr) {
    return nullptr;
  }
  ImageUser iuser;
  BKE_imageuser_default(&iuser);
  iuser.tile = 1001;
  void *lock = nullptr;
  ImBuf *ibuf = BKE_image_acquire_ibuf(image, &iuser, &lock);
  if (ibuf == nullptr) {
    return nullptr;
  }
  uchar *pixels = ibuf->byte_data_for_write();
  for (const int y : IndexRange(ibuf->y)) {
    for (const int x : IndexRange(ibuf->x)) {
      const int64_t i = (int64_t(y) * ibuf->x + x) * 4;
      pixels[i + 0] = uchar(x % 251);
      pixels[i + 1] = uchar(y % 251);
      pixels[i + 2] = 128;
      pixels[i + 3] = 255;
    }
  }
  BKE_image_release_ibuf(image, ibuf, lock);
  return image;
}

/** A Curve Patch row with one enabled Base Color map. */
MaterialPaintLayer *add_lifecycle_row(Main &bmain, Material &ma, Image &image)
{
  MaterialPaintLayer *owner = BKE_paint_layers_add(ma, "Owner", nullptr, PaintLayerPlace::Above);
  if (owner == nullptr) {
    return nullptr;
  }
  MaterialPaintLayer *row = BKE_paint_layers_curve_patch_effect_add(
      ma, owner, "Patch", bmain);
  if (row == nullptr) {
    return nullptr;
  }
  if (!BKE_paint_layers_channel_set_image(ma, row, PAINT_MATERIAL_CHANNEL_BASE_COLOR, &image)) {
    return nullptr;
  }
  return row;
}

void read_lifecycle_pixel(Image &image, const int x, const int y, uchar r_rgba[4])
{
  void *lock = nullptr;
  ImBuf *ibuf = BKE_image_acquire_ibuf(&image, nullptr, &lock);
  ASSERT_NE(ibuf, nullptr);
  const uchar *pixels = ibuf->byte_data();
  ASSERT_NE(pixels, nullptr);
  const int64_t i = (int64_t(y) * ibuf->x + x) * 4;
  for (const int channel : IndexRange(4)) {
    r_rgba[channel] = pixels[i + channel];
  }
  BKE_image_release_ibuf(&image, ibuf, lock);
}

/** Write a distinguishable pattern into the exclusive pixel rectangle of \a image. */
void stamp_lifecycle_rect(Image &image, const rcti &rect)
{
  void *lock = nullptr;
  ImBuf *ibuf = BKE_image_acquire_ibuf(&image, nullptr, &lock);
  ASSERT_NE(ibuf, nullptr);
  uchar *pixels = ibuf->byte_data_for_write();
  ASSERT_NE(pixels, nullptr);
  for (int y = rect.ymin; y < rect.ymax; y++) {
    for (int x = rect.xmin; x < rect.xmax; x++) {
      const int64_t i = (int64_t(y) * ibuf->x + x) * 4;
      pixels[i + 0] = uchar(x % 251);
      pixels[i + 1] = uchar(y % 251);
      pixels[i + 2] = 77;
      pixels[i + 3] = 255;
    }
  }
  BKE_image_release_ibuf(&image, ibuf, lock);
}

/** Crop \a row's full map to the \a side square at (\a x0, \a y0), recording the matching rect. */
bool crop_lifecycle_row(Material &ma,
                        MaterialPaintLayer &row,
                        const int map_side,
                        const int x0,
                        const int y0,
                        const int side)
{
  if (!BKE_paint_layers_content_maps_resize(ma,
                                            row,
                                            int2(side, side),
                                            int2(x0, y0),
                                            int2(0, 0),
                                            int2(side, side),
                                            float4(0.0f)))
  {
    return false;
  }
  const float rect[4] = {float(x0) / float(map_side),
                         float(y0) / float(map_side),
                         float(x0 + side) / float(map_side),
                         float(y0 + side) / float(map_side)};
  BKE_paint_layers_content_rect_set(ma, row, rect);
  float check[4];
  return BKE_paint_layers_content_rect_get(ma, row, check);
}

}  // namespace

class paint_curve_patch_content_lifecycle : public bke::BlenderGTestBase {
 public:
  Main *bmain = nullptr;

  void SetUp() override
  {
    bmain = BKE_main_new();
    G_MAIN = bmain;
  }
  void TearDown() override
  {
    G_MAIN = nullptr;
    BKE_main_free(bmain);
  }
};

TEST_F(paint_curve_patch_content_lifecycle, entry_expands_a_cropped_row)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "CropLifecycle");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "CropLifecycleMap", map_side);
  ASSERT_NE(image, nullptr);
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(crop_lifecycle_row(*ma, *row, map_side, 256, 256, 512));

  /* Entry: the stored rect moves its pixels to their UV place and clears the flag. */
  curve_patch_layer_content_expand(*ma, *row);

  float rect[4];
  EXPECT_FALSE(BKE_paint_layers_content_rect_get(*ma, *row, rect));
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(map_side));

  uchar pixel[4];
  read_lifecycle_pixel(*image, 0, 0, pixel);
  EXPECT_EQ(pixel[0], 0) << "outside the stored rect is transparent fill";
  EXPECT_EQ(pixel[1], 0);
  EXPECT_EQ(pixel[2], 0);
  EXPECT_EQ(pixel[3], 0);
}

TEST_F(paint_curve_patch_content_lifecycle, tiled_production_map_runs_the_whole_crop_lifecycle)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "CropTiled");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_tiled_image(*bmain, "CropTiledMap", map_side);
  ASSERT_NE(image, nullptr);
  image->seam_margin = 8;
  ASSERT_EQ(image->source, IMA_SRC_TILED)
      << "production rows create their maps through the tiled path";
  ASSERT_TRUE(BKE_paint_layers_content_image_is_single_tile(*image));
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);

  /* Crop a tiled map: the storage helper must resize tile 1001 in place, not refuse it. */
  ASSERT_TRUE(crop_lifecycle_row(*ma, *row, map_side, 256, 256, 512));
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(512));
  float rect[4];
  ASSERT_TRUE(BKE_paint_layers_content_rect_get(*ma, *row, rect));
  int width = 0;
  int height = 0;
  BKE_image_get_size(image, nullptr, &width, &height);
  EXPECT_EQ(width, 512);
  EXPECT_EQ(height, 512);

  /* Entry expands what the session will paint; the commit crops the final written bounds. */
  bool was_cropped = false;
  rcti entry_px = {0, 0, 0, 0};
  ASSERT_TRUE(image_curve_patch_content_entry(*ma, *row, was_cropped, entry_px));
  EXPECT_TRUE(was_cropped);
  EXPECT_EQ(entry_px.xmin, 256);
  EXPECT_EQ(entry_px.xmax, 768);
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(map_side));
  EXPECT_FALSE(BKE_paint_layers_content_rect_get(*ma, *row, rect));

  const rcti written{300, 600, 300, 600};
  curve_patch_layer_content_crop_after_session(ma, row->marker, &written, true);

  ASSERT_TRUE(BKE_paint_layers_content_rect_get(*ma, *row, rect));
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(320));
  BKE_image_get_size(image, nullptr, &width, &height);
  EXPECT_EQ(width, 320);
  EXPECT_EQ(height, 320);

  uchar pixel[4];
  read_lifecycle_pixel(*image, 0, 0, pixel);
  EXPECT_EQ(pixel[0], uchar(290 % 251)) << "the crop starts at the expanded map's (290,290)";
  EXPECT_EQ(pixel[1], uchar(290 % 251));
  EXPECT_EQ(pixel[2], 128);
  EXPECT_EQ(pixel[3], 255);
}

TEST_F(paint_curve_patch_content_lifecycle, entry_preserves_the_cropped_pixels)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "CropPreserve");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "CropPreserveMap", map_side);
  ASSERT_NE(image, nullptr);
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(crop_lifecycle_row(*ma, *row, map_side, 256, 256, 512));

  curve_patch_layer_content_expand(*ma, *row);

  uchar pixel[4];
  read_lifecycle_pixel(*image, 256, 256, pixel);
  EXPECT_EQ(pixel[0], uchar(256 % 251)) << "the old map's (0,0) now sits at (256,256)";
  EXPECT_EQ(pixel[1], uchar(256 % 251));
  EXPECT_EQ(pixel[2], 128);
  EXPECT_EQ(pixel[3], 255);
}

TEST_F(paint_curve_patch_content_lifecycle, commit_crops_to_the_written_rectangle)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "CropCommit");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "CropCommitMap", map_side);
  ASSERT_NE(image, nullptr);
  image->seam_margin = 8;
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(crop_lifecycle_row(*ma, *row, map_side, 256, 256, 512));
  /* Entry expands the row; the commit then crops the pixels the final re-stamp wrote. */
  curve_patch_layer_content_expand(*ma, *row);

  /* 300x300 written area + 8 seam texels + 2 more = 310, rounded up to 320. */
  const rcti written{300, 600, 300, 600};
  ASSERT_TRUE(curve_patch_layer_content_crop(*ma, *row, written));

  float rect[4];
  ASSERT_TRUE(BKE_paint_layers_content_rect_get(*ma, *row, rect));
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(320));
  EXPECT_NEAR(rect[0], 290.0f / float(map_side), 1e-6f);
  EXPECT_NEAR(rect[1], 290.0f / float(map_side), 1e-6f);
  EXPECT_NEAR(rect[2], 610.0f / float(map_side), 1e-6f);
  EXPECT_NEAR(rect[3], 610.0f / float(map_side), 1e-6f);

  uchar pixel[4];
  read_lifecycle_pixel(*image, 0, 0, pixel);
  EXPECT_EQ(pixel[0], uchar(290 % 251)) << "the cropped map starts at the expanded map's (290,290)";
  EXPECT_EQ(pixel[1], uchar(290 % 251));
  EXPECT_EQ(pixel[2], 128);
  EXPECT_EQ(pixel[3], 255);
}

TEST_F(paint_curve_patch_content_lifecycle, crop_never_shrinks_twice)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "CropTwice");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "CropTwiceMap", map_side);
  ASSERT_NE(image, nullptr);
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(crop_lifecycle_row(*ma, *row, map_side, 256, 256, 512));
  curve_patch_layer_content_expand(*ma, *row);

  const rcti written{300, 600, 300, 600};
  ASSERT_TRUE(curve_patch_layer_content_crop(*ma, *row, written));
  const int2 first_size = BKE_paint_layers_content_pixel_size(*ma, *row);

  /* A second crop of the same row is a no-op: the stored rect keeps describing the first one. */
  EXPECT_FALSE(curve_patch_layer_content_crop(*ma, *row, written));
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), first_size);
}

TEST_F(paint_curve_patch_content_lifecycle, empty_written_rectangle_keeps_the_row_full)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "CropEmpty");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "CropEmptyMap", map_side);
  ASSERT_NE(image, nullptr);
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);

  EXPECT_FALSE(curve_patch_layer_content_crop(*ma, *row, rcti{0, 0, 0, 0}));
  float rect[4];
  EXPECT_FALSE(BKE_paint_layers_content_rect_get(*ma, *row, rect));
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(map_side));
}

TEST_F(paint_curve_patch_content_lifecycle, cropped_row_session_end_crops_after_the_free)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "CropSessionEnd");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "CropSessionEndMap", map_side);
  ASSERT_NE(image, nullptr);
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);

  /* The state the session leaves behind when it ends: the row was cropped at entry, expanded for
   * the edit, and the final re-stamp wrote inside the expanded map. This calls the same function
   * both commit paths call AFTER `curve_patch_session_free`. */
  ASSERT_TRUE(crop_lifecycle_row(*ma, *row, map_side, 256, 256, 512));
  curve_patch_layer_content_expand(*ma, *row);

  const rcti written{300, 600, 300, 600};
  curve_patch_layer_content_crop_after_session(ma, row->marker, &written, true);

  float rect[4];
  ASSERT_TRUE(BKE_paint_layers_content_rect_get(*ma, *row, rect));
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(320));
  EXPECT_NEAR(rect[0], 290.0f / float(map_side), 1e-6f);

  uchar pixel[4];
  read_lifecycle_pixel(*image, 0, 0, pixel);
  EXPECT_EQ(pixel[0], uchar(290 % 251)) << "crop starts at the expanded map's (290,290)";
  EXPECT_EQ(pixel[1], uchar(290 % 251));
  EXPECT_EQ(pixel[2], 128);
  EXPECT_EQ(pixel[3], 255);
}

TEST_F(paint_curve_patch_content_lifecycle, esc_on_a_layer_effect_still_commits_and_crops)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "CropEscApplies");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "CropEscAppliesMap", map_side);
  ASSERT_NE(image, nullptr);
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(crop_lifecycle_row(*ma, *row, map_side, 256, 256, 512));
  curve_patch_layer_content_expand(*ma, *row);

  /* The exact predicate `curve_patch_edit_session_finish` uses: a Stack Layers row has no Cancel,
   * so Esc takes the commit branch (`committed` becomes true) and the crop below must run. */
  CurvePatchSession session;
  session.layer_material = ma;
  session.layer_row_marker = row->marker;
  session.layer_content_was_cropped = true;

  const bool is_cancel = true;
  const bool cancel_patch = curve_patch_session_cancel_applies(session, is_cancel);
  EXPECT_FALSE(cancel_patch) << "Esc applies on a layer effect, it does not cancel";
  const bool committed = !cancel_patch;
  ASSERT_TRUE(committed);

  const rcti written{300, 600, 300, 600};
  curve_patch_layer_content_crop_after_session(
      ma, session.layer_row_marker, &written, session.layer_content_was_cropped);

  float rect[4];
  ASSERT_TRUE(BKE_paint_layers_content_rect_get(*ma, *row, rect));
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(320));
  EXPECT_NEAR(rect[0], 290.0f / float(map_side), 1e-6f);
}

TEST_F(paint_curve_patch_content_lifecycle, full_row_commit_bootstraps_the_crop)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "CropFullRow");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "CropFullRowMap", map_side);
  ASSERT_NE(image, nullptr);
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);

  /* A row that entered full is cropped by its first commit: the crop of a fresh effect is the
   * bootstrap of the optimization, not a storage change reserved for already-cropped rows. */
  const rcti written{100, 400, 100, 400};
  curve_patch_layer_content_crop_after_session(ma, row->marker, &written, false);
  float rect[4];
  ASSERT_TRUE(BKE_paint_layers_content_rect_get(*ma, *row, rect));
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(320));
  EXPECT_NEAR(rect[0], 90.0f / float(map_side), 1e-6f);
  EXPECT_NEAR(rect[1], 90.0f / float(map_side), 1e-6f);
}

TEST_F(paint_curve_patch_content_lifecycle, two_d_entry_expands_and_captures_the_entry_rect)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "TwoDEntry");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "TwoDEntryMap", map_side);
  ASSERT_NE(image, nullptr);
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(crop_lifecycle_row(*ma, *row, map_side, 256, 256, 512));

  /* The exact entry step of #curve_patch_layer_activate_2d: remember the stored rectangle and
   * expand to the full logical map before the session resets and stamps it. */
  bool was_cropped = false;
  rcti entry_px = {0, 0, 0, 0};
  ASSERT_TRUE(image_curve_patch_content_entry(*ma, *row, was_cropped, entry_px));

  EXPECT_TRUE(was_cropped);
  EXPECT_EQ(entry_px.xmin, 256);
  EXPECT_EQ(entry_px.xmax, 768);
  EXPECT_EQ(entry_px.ymin, 256);
  EXPECT_EQ(entry_px.ymax, 768);
  float rect[4];
  EXPECT_FALSE(BKE_paint_layers_content_rect_get(*ma, *row, rect));
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(map_side));
}

TEST_F(paint_curve_patch_content_lifecycle, two_d_commit_crops_to_the_final_raster_bounds)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "TwoDCommit");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "TwoDCommitMap", map_side);
  ASSERT_NE(image, nullptr);
  image->seam_margin = 8;
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(crop_lifecycle_row(*ma, *row, map_side, 256, 256, 512));

  bool was_cropped = false;
  rcti entry_px = {0, 0, 0, 0};
  ASSERT_TRUE(image_curve_patch_content_entry(*ma, *row, was_cropped, entry_px));
  ASSERT_TRUE(was_cropped);

  /* The final re-stamp accumulates the texels it stored into one #WrittenBounds; the commit turns
   * that into the exclusive rectangle it hands to the crop. */
  WrittenBounds bounds;
  bounds.add_span(300, 600, 300);
  bounds.add_span(300, 600, 599);
  ASSERT_FALSE(bounds.is_empty());
  const rcti written = bounds.as_exclusive_rcti();
  EXPECT_EQ(written.xmin, 300);
  EXPECT_EQ(written.xmax, 600);
  EXPECT_EQ(written.ymin, 300);
  EXPECT_EQ(written.ymax, 600);

  /* What #image_curve_patch_session_commit runs after the session (and its row pointer) is gone. */
  curve_patch_layer_content_crop_after_session(ma, row->marker, &written, was_cropped);

  float rect[4];
  ASSERT_TRUE(BKE_paint_layers_content_rect_get(*ma, *row, rect));
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(320));
  EXPECT_NEAR(rect[0], 290.0f / float(map_side), 1e-6f);
  EXPECT_NEAR(rect[1], 290.0f / float(map_side), 1e-6f);
  EXPECT_NEAR(rect[2], 610.0f / float(map_side), 1e-6f);
  EXPECT_NEAR(rect[3], 610.0f / float(map_side), 1e-6f);
}

TEST_F(paint_curve_patch_content_lifecycle, two_d_commit_without_written_pixels_keeps_the_row_full)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "TwoDNoPixels");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "TwoDNoPixelsMap", map_side);
  ASSERT_NE(image, nullptr);
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(crop_lifecycle_row(*ma, *row, map_side, 256, 256, 512));

  bool was_cropped = false;
  rcti entry_px = {0, 0, 0, 0};
  ASSERT_TRUE(image_curve_patch_content_entry(*ma, *row, was_cropped, entry_px));
  ASSERT_TRUE(was_cropped);

  /* A final re-stamp that wrote nothing hands the commit an empty rectangle (nullptr), which must
   * leave the expanded map full with the flag cleared rather than recrop it blindly. */
  curve_patch_layer_content_crop_after_session(ma, row->marker, nullptr, was_cropped);

  float rect[4];
  EXPECT_FALSE(BKE_paint_layers_content_rect_get(*ma, *row, rect));
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(map_side));
}

TEST_F(paint_curve_patch_content_lifecycle, two_d_commit_epilogue_crops_after_its_session_free)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "TwoDEpilogue");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "TwoDEpilogueMap", map_side);
  ASSERT_NE(image, nullptr);
  image->seam_margin = 8;
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(crop_lifecycle_row(*ma, *row, map_side, 256, 256, 512));

  bool was_cropped = false;
  rcti entry_px = {0, 0, 0, 0};
  ASSERT_TRUE(image_curve_patch_content_entry(*ma, *row, was_cropped, entry_px));
  ASSERT_TRUE(was_cropped);

  /* The exact tail of #image_curve_patch_session_commit, driven without a bContext: the session
   * carries only the row address and the crop state, and the written bounds the final re-stamp
   * would have accumulated. The session is owned by the call, so reading it afterwards is not an
   * option -- the crop has to come from the state captured before the free. */
  WrittenBounds bounds;
  bounds.add_span(300, 600, 300);
  bounds.add_span(300, 600, 599);
  ASSERT_FALSE(bounds.is_empty());
  ImageCurvePatchSession *session = MEM_new<ImageCurvePatchSession>(__func__);
  session->image = image;
  session->layer_material = ma;
  session->layer_row_marker = row->marker;
  session->layer_content_was_cropped = was_cropped;
  /* Two far islands: the per-patch span the final re-stamp would also hand over. Their union is
   * almost the whole map, so only an ATLAS can store them smaller -- the epilogue must take the
   * span path, not the single-rect fallback. */
  Vector<rcti> patch_px = {rcti{20, 84, 20, 84}, rcti{940, 1004, 940, 1004}};
  image_curve_patch_session_commit_epilogue(session, bounds, nullptr, patch_px);

  EXPECT_FALSE(image_curve_patch_session_active()) << "the epilogue releases the session slot";
  PaintLayerContentRegions regions;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, regions));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  EXPECT_EQ(regions.region_num, 2);
  EXPECT_LT(regions.atlas_size.x * regions.atlas_size.y, map_side * map_side);
}

TEST_F(paint_curve_patch_content_lifecycle, two_d_commit_keeps_the_row_full_on_a_swapped_map)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "TwoDSwap");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "TwoDSwapMap", map_side);
  ASSERT_NE(image, nullptr);
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);

  /* A second channel map: the crop resizes and measures EVERY map of the row, so the guard has to
   * cover every one of them, not only the reference (the first) map. */
  Image *roughness = add_lifecycle_image(*bmain, "TwoDSwapRoughness", map_side);
  ASSERT_NE(roughness, nullptr);
  ASSERT_NE(BKE_paint_layers_channel_add(*ma, row, PAINT_MATERIAL_CHANNEL_ROUGHNESS), nullptr);
  ASSERT_TRUE(
      BKE_paint_layers_channel_set_image(*ma, row, PAINT_MATERIAL_CHANNEL_ROUGHNESS, roughness));
  ASSERT_TRUE(crop_lifecycle_row(*ma, *row, map_side, 256, 256, 512));

  bool was_cropped = false;
  rcti entry_px = {0, 0, 0, 0};
  ASSERT_TRUE(image_curve_patch_content_entry(*ma, *row, was_cropped, entry_px));
  ASSERT_TRUE(was_cropped);
  /* The session's reference image is the row's first map; both maps are the full side now. */
  ASSERT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(map_side));

  /* Mid-session replacement of the non-first channel with a map of another size. The written
   * rectangle is still measured in the reference map's pixels, so cropping every map to it would
   * place this channel's window in the wrong UV spot -- and, once all maps were the same size, the
   * validator would no longer be able to notice. The row must stay full instead. */
  Image *swapped = add_lifecycle_image(*bmain, "TwoDSwapReplaced", 700);
  ASSERT_NE(swapped, nullptr);
  ASSERT_TRUE(
      BKE_paint_layers_channel_set_image(*ma, row, PAINT_MATERIAL_CHANNEL_ROUGHNESS, swapped));
  ASSERT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(map_side))
      << "the reference (first) map still has the reference size";

  WrittenBounds bounds;
  bounds.add_span(300, 600, 300);
  bounds.add_span(300, 600, 599);
  ImageCurvePatchSession *session = MEM_new<ImageCurvePatchSession>(__func__);
  session->image = image;
  session->layer_material = ma;
  session->layer_row_marker = row->marker;
  session->layer_content_was_cropped = was_cropped;
  image_curve_patch_session_commit_epilogue(session, bounds);

  float rect[4];
  EXPECT_FALSE(BKE_paint_layers_content_rect_get(*ma, *row, rect))
      << "the flag is cleared, so the row is read as full-size";
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(map_side));
  void *lock = nullptr;
  ImBuf *swapped_ibuf = BKE_image_acquire_ibuf(swapped, nullptr, &lock);
  ASSERT_NE(swapped_ibuf, nullptr);
  EXPECT_EQ(swapped_ibuf->x, 700) << "no map was cropped";
  EXPECT_EQ(swapped_ibuf->y, 700);
  BKE_image_release_ibuf(swapped, swapped_ibuf, lock);
}

TEST_F(paint_curve_patch_content_lifecycle, two_d_entry_refuses_when_a_cropped_row_cannot_expand)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "TwoDNoExpand");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "TwoDNoExpandMap", map_side);
  ASSERT_NE(image, nullptr);
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(crop_lifecycle_row(*ma, *row, map_side, 256, 256, 512));

  /* A paint-layer map must be a File or Generated image with the Image (or legacy UV_TEST) type;
   * any other type makes `BKE_paint_layers_content_maps_resize` refuse while the stored rectangle
   * still validates (the buffer stays readable), which is exactly the "cropped but cannot expand"
   * state the entry must not stamp through. */
  image->type = IMA_TYPE_COMPOSITE;

  bool was_cropped = false;
  rcti entry_px = {0, 0, 0, 0};
  EXPECT_FALSE(image_curve_patch_content_entry(*ma, *row, was_cropped, entry_px));
  EXPECT_TRUE(was_cropped);
  EXPECT_TRUE(BLI_rcti_is_empty(&entry_px));

  /* The row is still cropped: the failed expand left the storage and the flag exactly as they
   * were, so the entry refuses without corrupting the description. */
  float rect[4];
  EXPECT_TRUE(BKE_paint_layers_content_rect_get(*ma, *row, rect));
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(512));
}

TEST_F(paint_curve_patch_content_lifecycle, two_d_cancel_restores_the_entry_crop)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "TwoDCancel");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "TwoDCancelMap", map_side);
  ASSERT_NE(image, nullptr);
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(crop_lifecycle_row(*ma, *row, map_side, 256, 256, 512));

  bool was_cropped = false;
  rcti entry_px = {0, 0, 0, 0};
  ASSERT_TRUE(image_curve_patch_content_entry(*ma, *row, was_cropped, entry_px));
  ASSERT_TRUE(was_cropped);

  /* The cancel restores the pristine pixels -- which the entry expanded to a full map -- and then
   * re-crops to the exact rectangle the session opened with (no seam margin, no rounding), so
   * cancel changes no storage at all. */
  curve_patch_layer_content_crop_after_session(
      ma, row->marker, &entry_px, was_cropped, /*exact=*/true);

  float rect[4];
  ASSERT_TRUE(BKE_paint_layers_content_rect_get(*ma, *row, rect));
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(512));
  EXPECT_NEAR(rect[0], 256.0f / float(map_side), 1e-6f);
  EXPECT_NEAR(rect[1], 256.0f / float(map_side), 1e-6f);
  EXPECT_NEAR(rect[2], 768.0f / float(map_side), 1e-6f);
  EXPECT_NEAR(rect[3], 768.0f / float(map_side), 1e-6f);

  /* A second cancel restores the same rectangle: the exact mode does not grow the storage the way
   * the seam-margin crop of the same rectangle would. */
  bool second_was_cropped = false;
  rcti second_entry_px = {0, 0, 0, 0};
  ASSERT_TRUE(image_curve_patch_content_entry(*ma, *row, second_was_cropped, second_entry_px));
  ASSERT_TRUE(second_was_cropped);
  ASSERT_FALSE(BLI_rcti_is_empty(&second_entry_px));
  curve_patch_layer_content_crop_after_session(
      ma, row->marker, &second_entry_px, second_was_cropped, /*exact=*/true);
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(512));
}

TEST_F(paint_curve_patch_content_lifecycle, two_d_commit_packs_per_patch_and_cancel_restores_entry)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "TwoDAtlasEntry");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "TwoDAtlasEntryMap", map_side);
  ASSERT_NE(image, nullptr);
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(crop_lifecycle_row(*ma, *row, map_side, 256, 256, 512));

  /* The entry captures the layout it opens with before the expand clears it, so a cancel can
   * re-apply that exact layout instead of one freshly measured union rectangle. */
  PaintLayerContentRegions entry;
  bool was_cropped = false;
  rcti entry_px{0, 0, 0, 0};
  ASSERT_TRUE(image_curve_patch_content_entry(*ma, *row, was_cropped, entry_px, &entry));
  EXPECT_TRUE(was_cropped);
  EXPECT_EQ(entry.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_SINGLE);

  /* The commit stores the islands the final re-stamp wrote: two far patches only fit an atlas. */
  ASSERT_TRUE(curve_patch_layer_content_crop_patches(
      *ma, *row, {rcti{0, 64, 0, 64}, rcti{960, 1024, 960, 1024}}));
  PaintLayerContentRegions packed;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, packed));
  EXPECT_EQ(packed.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);

  /* Cancel: undo restores the full map, then the entry layout is applied exactly. */
  ASSERT_TRUE(BKE_paint_layers_content_regions_expand(*ma, *row));
  ASSERT_TRUE(curve_patch_layer_content_crop_patches(*ma, *row, {}, &entry));
  PaintLayerContentRegions restored;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, restored));
  EXPECT_EQ(restored.layout, entry.layout);
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(512));
}

TEST_F(paint_curve_patch_content_lifecycle, two_d_entry_captures_an_atlas_and_expands_it)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "TwoDAtlasEntryCapture");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "TwoDAtlasEntryCaptureMap", map_side);
  ASSERT_NE(image, nullptr);
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);

  ASSERT_TRUE(curve_patch_layer_content_crop_patches(
      *ma, *row, {rcti{0, 64, 0, 64}, rcti{960, 1024, 960, 1024}}));
  PaintLayerContentRegions packed;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, packed));
  ASSERT_EQ(packed.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  const int2 entry_atlas = packed.atlas_size;

  /* An ATLAS row has no stage-A rectangle: was_cropped has to come from the regions, and the
   * single entry rectangle stays empty while the regions carry the cancel's restore. */
  PaintLayerContentRegions entry;
  bool was_cropped = false;
  rcti entry_px{1, 2, 3, 4};
  ASSERT_TRUE(image_curve_patch_content_entry(*ma, *row, was_cropped, entry_px, &entry));
  EXPECT_TRUE(was_cropped);
  EXPECT_EQ(entry.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  EXPECT_EQ(entry.region_num, packed.region_num);
  EXPECT_EQ(entry.atlas_size.x, entry_atlas.x);
  EXPECT_EQ(entry.atlas_size.y, entry_atlas.y);
  EXPECT_TRUE(BLI_rcti_is_empty(&entry_px));

  /* The multi-region expand materialized the full logical map and cleared the payload. */
  PaintLayerContentRegions expanded;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, expanded));
  EXPECT_EQ(expanded.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_FULL);
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(map_side));
}

TEST_F(paint_curve_patch_content_lifecycle, two_d_cancel_restores_the_entry_atlas)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "TwoDAtlasCancel");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "TwoDAtlasCancelMap", map_side);
  ASSERT_NE(image, nullptr);
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);

  ASSERT_TRUE(curve_patch_layer_content_crop_patches(
      *ma, *row, {rcti{0, 64, 0, 64}, rcti{960, 1024, 960, 1024}}));
  PaintLayerContentRegions packed;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, packed));
  ASSERT_EQ(packed.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  const int2 entry_atlas = packed.atlas_size;

  PaintLayerContentRegions entry;
  bool was_cropped = false;
  rcti entry_px{0, 0, 0, 0};
  ASSERT_TRUE(image_curve_patch_content_entry(*ma, *row, was_cropped, entry_px, &entry));
  ASSERT_TRUE(was_cropped);
  ASSERT_EQ(entry.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);

  /* The cancel's exact re-apply (what #image_curve_patch_session_cancel calls with
   * `layer_entry_regions`): the same atlas, not one freshly measured union rectangle. */
  curve_patch_layer_content_crop_after_session_patches(
      ma, row->marker, {}, &entry, nullptr, bmain);

  PaintLayerContentRegions restored;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, restored));
  EXPECT_EQ(restored.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  EXPECT_EQ(restored.region_num, entry.region_num);
  EXPECT_EQ(restored.atlas_size.x, entry_atlas.x);
  EXPECT_EQ(restored.atlas_size.y, entry_atlas.y);
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), entry_atlas);
}

TEST_F(paint_curve_patch_content_lifecycle, two_d_entry_refuses_an_atlas_it_cannot_read)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "TwoDAtlasUnreadable");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "TwoDAtlasUnreadableMap", map_side);
  ASSERT_NE(image, nullptr);
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);
  Image *roughness = add_lifecycle_image(*bmain, "TwoDAtlasUnreadableRoughness", map_side);
  ASSERT_NE(roughness, nullptr);
  ASSERT_NE(BKE_paint_layers_channel_add(*ma, row, PAINT_MATERIAL_CHANNEL_ROUGHNESS), nullptr);
  ASSERT_TRUE(
      BKE_paint_layers_channel_set_image(*ma, row, PAINT_MATERIAL_CHANNEL_ROUGHNESS, roughness));

  ASSERT_TRUE(curve_patch_layer_content_crop_patches(
      *ma, *row, {rcti{0, 64, 0, 64}, rcti{960, 1024, 960, 1024}}));
  PaintLayerContentRegions packed;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, packed));
  ASSERT_EQ(packed.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  const int2 entry_atlas = packed.atlas_size;

  /* A differently sized channel makes the CHECKED read fail, while the payload still claims
   * ATLAS. Treating that as FULL would stamp full-UV into atlas storage, so the entry refuses. */
  Image *swapped = add_lifecycle_image(*bmain, "TwoDAtlasUnreadableSwapped", 700);
  ASSERT_NE(swapped, nullptr);
  ASSERT_TRUE(
      BKE_paint_layers_channel_set_image(*ma, row, PAINT_MATERIAL_CHANNEL_ROUGHNESS, swapped));
  PaintLayerContentRegions checked;
  EXPECT_FALSE(BKE_paint_layers_content_regions_get(*ma, *row, checked));
  PaintLayerContentRegions claimed;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get_unchecked(*ma, *row, claimed));
  ASSERT_EQ(claimed.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);

  PaintLayerContentRegions entry;
  bool was_cropped = true;
  rcti entry_px{1, 2, 3, 4};
  EXPECT_FALSE(image_curve_patch_content_entry(*ma, *row, was_cropped, entry_px, &entry));
  EXPECT_FALSE(was_cropped);
  EXPECT_TRUE(BLI_rcti_is_empty(&entry_px));
  EXPECT_EQ(entry.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_FULL);

  /* Nothing was expanded or rewritten: the payload still claims the atlas and the reference map
   * keeps the atlas storage. */
  PaintLayerContentRegions still;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get_unchecked(*ma, *row, still));
  EXPECT_EQ(still.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), entry_atlas);
}

TEST_F(paint_curve_patch_content_lifecycle, two_d_full_row_commit_bootstraps_the_crop)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "TwoDFull");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "TwoDFullMap", map_side);
  ASSERT_NE(image, nullptr);
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);

  bool was_cropped = true;
  rcti entry_px = {1, 2, 3, 4};
  ASSERT_TRUE(image_curve_patch_content_entry(*ma, *row, was_cropped, entry_px));

  EXPECT_FALSE(was_cropped);
  EXPECT_TRUE(BLI_rcti_is_empty(&entry_px));
  float rect[4];
  EXPECT_FALSE(BKE_paint_layers_content_rect_get(*ma, *row, rect));
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(map_side));

  /* A full row is cropped by its first commit: the crop of a fresh effect is the bootstrap of the
   * optimization. (A cancel passes nullptr and leaves it full.) */
  const rcti written{100, 400, 100, 400};
  curve_patch_layer_content_crop_after_session(ma, row->marker, &written, was_cropped);
  ASSERT_TRUE(BKE_paint_layers_content_rect_get(*ma, *row, rect));
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(320));
}

TEST_F(paint_curve_patch_content_lifecycle, three_d_refused_entry_keeps_the_entry_crop)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "ThreeDRefusedEntry");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "ThreeDRefusedEntryMap", map_side);
  ASSERT_NE(image, nullptr);
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(crop_lifecycle_row(*ma, *row, map_side, 256, 256, 512));

  /* The brush switch now runs BEFORE the expand, so a refused switch returns with the storage
   * untouched: the crop still describes the 512 map. */
  float entry_rect[4];
  ASSERT_TRUE(BKE_paint_layers_content_rect_get(*ma, *row, entry_rect));
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(512));
  EXPECT_NEAR(entry_rect[0], 0.25f, 1e-6f);
  EXPECT_NEAR(entry_rect[2], 0.75f, 1e-6f);

  /* Once the switch succeeds the entry expands; a later refusal (no session) must restore the
   * exact entry rectangle, not leave the full map behind. The entry_px computation mirrors the
   * production one in `curve_patch_layer_activate`. */
  curve_patch_layer_content_expand(*ma, *row);
  ASSERT_FALSE(BKE_paint_layers_content_rect_get(*ma, *row, entry_rect));
  ASSERT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(map_side));

  const int2 map_size = BKE_paint_layers_content_pixel_size(*ma, *row);
  const rcti entry_px{int(std::lround(0.25f * float(map_size.x))),
                      int(std::lround(0.75f * float(map_size.x))),
                      int(std::lround(0.25f * float(map_size.y))),
                      int(std::lround(0.75f * float(map_size.y)))};
  curve_patch_layer_content_crop_after_session(
      ma, row->marker, &entry_px, /*was_cropped=*/true, /*exact=*/true);

  ASSERT_TRUE(BKE_paint_layers_content_rect_get(*ma, *row, entry_rect));
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(512));
  EXPECT_NEAR(entry_rect[0], 0.25f, 1e-6f);
  EXPECT_NEAR(entry_rect[1], 0.25f, 1e-6f);
  EXPECT_NEAR(entry_rect[2], 0.75f, 1e-6f);
  EXPECT_NEAR(entry_rect[3], 0.75f, 1e-6f);
}

TEST_F(paint_curve_patch_content_lifecycle, commit_packs_two_far_patches_into_atlas)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "AtlasFarPatches");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "AtlasFarPatchesMap", map_side);
  ASSERT_NE(image, nullptr);
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);

  /* Two patches in opposite corners: their union is the whole map, so only an atlas can store
   * them smaller than the stage-A crop. */
  ASSERT_TRUE(curve_patch_layer_content_crop_patches(
      *ma, *row, {rcti{0, 64, 0, 64}, rcti{960, 1024, 960, 1024}}));

  PaintLayerContentRegions regions;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, regions));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  EXPECT_EQ(regions.region_num, 2);
  EXPECT_LT(regions.atlas_size.x * regions.atlas_size.y, map_side * map_side);
}

TEST_F(paint_curve_patch_content_lifecycle, five_far_curves_shrink_the_maps)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "AtlasFiveFar");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "AtlasFiveFarMap", map_side);
  ASSERT_NE(image, nullptr);
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);

  int maps = 0;
  int2 side;
  const int64_t full = BKE_paint_layers_content_maps_memory(*ma, *row, &maps, &side);
  Vector<rcti> patches;
  for (int i = 0; i < 5; i++) {
    const int o = i * 200;
    patches.append(rcti{o, o + 64, o, o + 64});
  }
  ASSERT_TRUE(curve_patch_layer_content_crop_patches(*ma, *row, patches));
  const int64_t packed = BKE_paint_layers_content_maps_memory(*ma, *row, &maps, &side);
  EXPECT_LT(packed, full / 4);
  PaintLayerContentRegions regions;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, regions));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  EXPECT_LE(regions.region_num, 8);
}

TEST_F(paint_curve_patch_content_lifecycle, oversized_atlas_is_refused)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "AtlasOversized");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "AtlasOversizedMap", map_side);
  ASSERT_NE(image, nullptr);
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);

  /* Two valid, non-intersecting regions inside an atlas that is wider than the logical canvas.
   * No legal packer can produce it, so recording it would describe maps nothing can hold. */
  PaintLayerContentRegions regions = {};
  regions.layout = MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS;
  regions.region_num = 2;
  regions.logical_side = map_side;
  regions.atlas_size = int2(map_side * 2, map_side);
  regions.regions[0].logical_rect[0] = 0.0f;
  regions.regions[0].logical_rect[1] = 0.0f;
  regions.regions[0].logical_rect[2] = 0.25f;
  regions.regions[0].logical_rect[3] = 0.25f;
  regions.regions[0].storage_rect[0] = 0.0f;
  regions.regions[0].storage_rect[1] = 0.0f;
  regions.regions[0].storage_rect[2] = 0.125f;
  regions.regions[0].storage_rect[3] = 0.25f;
  regions.regions[1].logical_rect[0] = 0.5f;
  regions.regions[1].logical_rect[1] = 0.5f;
  regions.regions[1].logical_rect[2] = 0.75f;
  regions.regions[1].logical_rect[3] = 0.75f;
  regions.regions[1].storage_rect[0] = 0.125f;
  regions.regions[1].storage_rect[1] = 0.5f;
  regions.regions[1].storage_rect[2] = 0.25f;
  regions.regions[1].storage_rect[3] = 0.75f;

  BKE_paint_layers_content_regions_set(*ma, *row, regions);

  EXPECT_EQ(row->curve_patch->content_layout, MA_CURVE_PATCH_CONTENT_LAYOUT_FULL)
      << "an atlas larger than the logical canvas is not a legal layout";
  PaintLayerContentRegions after;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, after));
  EXPECT_EQ(after.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_FULL);
}

TEST_F(paint_curve_patch_content_lifecycle, cancel_reapplies_the_entry_regions_exactly)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "AtlasCancel");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "AtlasCancelMap", map_side);
  ASSERT_NE(image, nullptr);
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(crop_lifecycle_row(*ma, *row, map_side, 256, 256, 512));

  PaintLayerContentRegions entry;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, entry));
  ASSERT_EQ(entry.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_SINGLE);

  /* The session entry materializes the full map; the cancel restores it by re-applying exactly
   * the entry layout, not one freshly measured rectangle. */
  ASSERT_TRUE(BKE_paint_layers_content_regions_expand(*ma, *row));
  ASSERT_TRUE(curve_patch_layer_content_crop_patches(*ma, *row, {}, &entry));

  PaintLayerContentRegions after;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, after));
  EXPECT_EQ(after.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_SINGLE);
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(512));
}

TEST_F(paint_curve_patch_content_lifecycle, cancel_restores_the_entry_atlas_exactly)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "AtlasEntryRoundTrip");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "AtlasEntryRoundTripMap", map_side);
  ASSERT_NE(image, nullptr);
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);

  rcti far_patches[2] = {rcti{0, 64, 0, 64}, rcti{960, 1024, 960, 1024}};
  ASSERT_TRUE(curve_patch_layer_content_crop_patches(*ma, *row, Span<rcti>(far_patches, 2)));
  PaintLayerContentRegions entry;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, entry));
  ASSERT_EQ(entry.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  ASSERT_EQ(entry.region_num, 2);
  const int2 entry_atlas = entry.atlas_size;
  float entry_logical[2][4];
  float entry_storage[2][4];
  for (int i = 0; i < 2; i++) {
    for (int j = 0; j < 4; j++) {
      entry_logical[i][j] = entry.regions[i].logical_rect[j];
      entry_storage[i][j] = entry.regions[i].storage_rect[j];
    }
  }

  /* The expanded full map is restored by the ENTRY atlas, not by a fresh union rectangle. */
  ASSERT_TRUE(BKE_paint_layers_content_regions_expand(*ma, *row));
  ASSERT_TRUE(curve_patch_layer_content_crop_patches(*ma, *row, {}, &entry));

  PaintLayerContentRegions after;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, after));
  EXPECT_EQ(after.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  EXPECT_EQ(after.region_num, 2);
  EXPECT_EQ(after.atlas_size.x, entry_atlas.x);
  EXPECT_EQ(after.atlas_size.y, entry_atlas.y);
  for (int i = 0; i < 2; i++) {
    for (int j = 0; j < 4; j++) {
      EXPECT_FLOAT_EQ(after.regions[i].logical_rect[j], entry_logical[i][j]);
      EXPECT_FLOAT_EQ(after.regions[i].storage_rect[j], entry_storage[i][j]);
    }
  }
  EXPECT_NE(BKE_paint_layers_content_pixel_size(*ma, *row), int2(map_side));
}

TEST_F(paint_curve_patch_content_lifecycle, full_entry_exact_cancel_keeps_the_row_full)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "FullEntryCancel");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "FullEntryCancelMap", map_side);
  ASSERT_NE(image, nullptr);
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);

  PaintLayerContentRegions full_entry;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, full_entry));
  ASSERT_EQ(full_entry.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_FULL);

  /* A FULL entry is already the state a cancel wants: the exact path reports success and writes
   * no layout, leaving the full map untouched. */
  EXPECT_TRUE(curve_patch_layer_content_crop_patches(*ma, *row, {}, &full_entry));
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(map_side));
  PaintLayerContentRegions after;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, after));
  EXPECT_EQ(after.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_FULL);
}

TEST_F(paint_curve_patch_content_lifecycle, session_captures_entry_regions_for_the_cancel)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "SessionEntryRegions");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "SessionEntryRegionsMap", map_side);
  ASSERT_NE(image, nullptr);
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(curve_patch_layer_content_crop_patches(
      *ma, *row, {rcti{0, 64, 0, 64}, rcti{960, 1024, 960, 1024}}));

  /* The entry capture and the cancel guard from `curve_patch_layer_activate` /
   * `curve_patch_edit_session_finish`, without the interactive context. */
  CurvePatchSession session;
  session.layer_material = ma;
  session.layer_row_marker = row->marker;
  session.layer_content_was_cropped = true;
  session.layer_entry_regions_known =
      BKE_paint_layers_content_regions_get(*ma, *row, session.layer_entry_regions);
  ASSERT_TRUE(session.layer_entry_regions_known);
  ASSERT_EQ(session.layer_entry_regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  const int2 entry_atlas = session.layer_entry_regions.atlas_size;

  ASSERT_TRUE(BKE_paint_layers_content_regions_expand(*ma, *row));
  if (session.layer_entry_regions_known) {
    curve_patch_layer_content_crop_after_session_patches(session.layer_material,
                                                         session.layer_row_marker,
                                                         {},
                                                         &session.layer_entry_regions,
                                                         nullptr,
                                                         bmain);
  }

  PaintLayerContentRegions after;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, after));
  EXPECT_EQ(after.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  EXPECT_EQ(after.atlas_size.x, entry_atlas.x);
  EXPECT_EQ(after.atlas_size.y, entry_atlas.y);
}

TEST_F(paint_curve_patch_content_lifecycle, shared_maps_refuse_the_pack)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "AtlasShared");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "AtlasSharedMap", map_side);
  ASSERT_NE(image, nullptr);
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);

  /* Link Controller shape: a second row of the same material reads the same channel image. An
   * atlas would overwrite pixels that row reads too, so the packer must refuse and stay FULL. */
  MaterialPaintLayer *sharing_row =
      BKE_paint_layers_add(*ma, "SharedMapRow", nullptr, PaintLayerPlace::Below);
  ASSERT_NE(sharing_row, nullptr);
  ASSERT_NE(
      BKE_paint_layers_channel_add(*ma, sharing_row, PAINT_MATERIAL_CHANNEL_BASE_COLOR), nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, sharing_row, PAINT_MATERIAL_CHANNEL_BASE_COLOR, image));
  ASSERT_TRUE(BKE_paint_layers_content_maps_shared(bmain, *ma, *row));

  EXPECT_FALSE(curve_patch_layer_content_crop_patches(
      *ma, *row, {rcti{0, 64, 0, 64}, rcti{960, 1024, 960, 1024}}));
  PaintLayerContentRegions regions;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, regions));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_FULL);
}

TEST_F(paint_curve_patch_content_lifecycle, cancel_refuses_to_repack_shared_maps)
{
  const int map_side = 1024;
  Material *ma = BKE_material_add(bmain, "AtlasCancelShared");
  ma->paint_layers_flag |= MA_PAINT_LAYERED;
  ma->paint_layers_image_size = map_side;
  Image *image = add_lifecycle_image(*bmain, "AtlasCancelSharedMap", map_side);
  ASSERT_NE(image, nullptr);
  MaterialPaintLayer *row = add_lifecycle_row(*bmain, *ma, *image);
  ASSERT_NE(row, nullptr);

  ASSERT_TRUE(curve_patch_layer_content_crop_patches(
      *ma, *row, {rcti{0, 64, 0, 64}, rcti{960, 1024, 960, 1024}}));
  PaintLayerContentRegions entry;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, entry));
  ASSERT_EQ(entry.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);

  /* The session expands the entry layout before it starts, so the maps are full when it ends. A row
   * added during the session then reads the same channel image: the cancel's exact re-apply would
   * repack a map another row now reads, so the exact path must refuse exactly like the ordinary
   * crop, leaving the row full instead of moving shared pixels. */
  ASSERT_TRUE(BKE_paint_layers_content_regions_expand(*ma, *row));
  MaterialPaintLayer *sharing_row =
      BKE_paint_layers_add(*ma, "CancelSharedRow", nullptr, PaintLayerPlace::Below);
  ASSERT_NE(sharing_row, nullptr);
  ASSERT_NE(
      BKE_paint_layers_channel_add(*ma, sharing_row, PAINT_MATERIAL_CHANNEL_BASE_COLOR), nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, sharing_row, PAINT_MATERIAL_CHANNEL_BASE_COLOR, image));
  ASSERT_TRUE(BKE_paint_layers_content_maps_shared(bmain, *ma, *row));

  EXPECT_FALSE(curve_patch_layer_content_crop_patches(*ma, *row, {}, &entry));

  /* No copy moved: the maps are the expanded full canvas the session left, and the payload says
   * so. The entry atlas must not have been re-applied. */
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(map_side));
  PaintLayerContentRegions after;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, after));
  EXPECT_EQ(after.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_FULL);
}

TEST_F(paint_curve_patch_content_lifecycle, passive_wrap_matches_the_full_row_result)
{
  const int map_side = 1024;
  Material *control_ma = BKE_material_add(bmain, "PassiveControl");
  control_ma->paint_layers_flag |= MA_PAINT_LAYERED;
  control_ma->paint_layers_image_size = map_side;
  Image *control_image = add_lifecycle_image(*bmain, "PassiveControlMap", map_side);
  ASSERT_NE(control_image, nullptr);
  MaterialPaintLayer *control_row = add_lifecycle_row(*bmain, *control_ma, *control_image);
  ASSERT_NE(control_row, nullptr);

  Material *test_ma = BKE_material_add(bmain, "PassiveCropped");
  test_ma->paint_layers_flag |= MA_PAINT_LAYERED;
  test_ma->paint_layers_image_size = map_side;
  Image *test_image = add_lifecycle_image(*bmain, "PassiveCroppedMap", map_side);
  ASSERT_NE(test_image, nullptr);
  MaterialPaintLayer *test_row = add_lifecycle_row(*bmain, *test_ma, *test_image);
  ASSERT_NE(test_row, nullptr);
  ASSERT_TRUE(crop_lifecycle_row(*test_ma, *test_row, map_side, 256, 256, 512));

  /* What the passive re-stamp wraps: expand -> stamp -> crop. The full row is the reference. */
  const rcti written{300, 700, 300, 700};
  stamp_lifecycle_rect(*control_image, written);

  curve_patch_layer_content_expand(*test_ma, *test_row);
  stamp_lifecycle_rect(*test_image, written);
  ASSERT_TRUE(curve_patch_layer_content_crop(*test_ma, *test_row, written));

  float rect[4];
  ASSERT_TRUE(BKE_paint_layers_content_rect_get(*test_ma, *test_row, rect));
  const int2 cropped_size = BKE_paint_layers_content_pixel_size(*test_ma, *test_row);
  ASSERT_EQ(cropped_size, int2(448)) << "400 written texels + 10 margin each side rounds to 448";
  const int x0 = int(std::lround(rect[0] * float(map_side)));
  const int y0 = int(std::lround(rect[1] * float(map_side)));

  /* Every texel the stamp wrote must equal the full row's texel of the same UV. The crop starts
   * 10 texels before the written rectangle (8 seam + 2), so offset 10 is the first written texel. */
  for (const int y : {10, 60, 160, 400}) {
    for (const int x : {10, 90, 210, 400}) {
      uchar expected[4];
      uchar actual[4];
      read_lifecycle_pixel(*control_image, x0 + x, y0 + y, expected);
      read_lifecycle_pixel(*test_image, x, y, actual);
      EXPECT_EQ(actual[0], expected[0]) << "at " << x << ", " << y;
      EXPECT_EQ(actual[1], expected[1]) << "at " << x << ", " << y;
      EXPECT_EQ(actual[2], expected[2]) << "at " << x << ", " << y;
      EXPECT_EQ(actual[3], expected[3]) << "at " << x << ", " << y;
    }
  }
}

/** \} */

}  // namespace blender::ed::sculpt_paint::tests
