/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * Ownership and edit-guard tests for the frozen stack snapshot: the flag, ensure/clear, the copy
 * contract, tag suppression, the refusal of edits while frozen, the object-dependence predicate
 * that picks between a shared and a per-object snapshot, and the frozen tree builder's interface
 * and image-node shape.
 */

#include "paint_layers_generate_test_fixture.hh"

#include <functional>
#include <string>
#include <vector>

#include "BKE_attribute.hh"
#include "BKE_appdir.hh"
#include "BKE_paint.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_composite.hh"
#include "BKE_paint_layers_edit.hh"
#include "BKE_paint_layers_frozen.hh"
#include "BKE_paint_layers_generate.hh"
#include "BKE_paint_layers_generator.hh"
#include "BKE_paint_layers_target.hh"
#include "BKE_paint_layers_tile.hh"

#include "BKE_lib_id.hh"
#include "BKE_library.hh"
#include "BKE_curve.hh"
#include "BKE_material.hh"
#include "BKE_mesh.hh"
#include "BKE_node.hh"
#include "BKE_node_runtime.hh"
#include "BKE_object.hh"
#include "BKE_paint_layers_object_mask.hh"

#include "DNA_image_types.h"
#include "DNA_object_enums.h"#include "DNA_curve_types.h"
#include "DNA_material_types.h"
#include "DNA_node_tree_interface_types.h"
#include "DNA_node_types.h"

#include "BLI_index_range.hh"
#include "BLI_listbase.h"
#include "BLI_math_vector_types.hh"
#include "BLI_set.hh"
#include "BLI_span.hh"
#include "BLI_string.h"
#include "BLI_path_utils.hh"
#include "BLI_fileops.h"

#include "BLO_readfile.hh"
#include "BLO_writefile.hh"

#include "IMB_imbuf.hh"
#include "IMB_imbuf_types.hh"

#include "MEM_guardedalloc.h"

#include "../paint_layers_intern.hh"

namespace blender::bke::tests {

/* The stack tests need a real generated tree and source graph, which the generator fixture builds
 * on a fresh #Main; the ownership tests below only use its `ma` and `bmain`. */
class PaintLayersFrozenTest : public PaintLayersGenerateTest {
 public:
  /**
   * Mark the fixture's material frozen and fill its snapshot with one image per channel the live
   * generator would route into the Principled, at \a size. Returns the snapshot for the tests that
   * damage one part of it.
   */
  MaterialPaintLayerFrozen *make_frozen_snapshot(const int size = 8)
  {
    /* The live tree and instance are the frozen tree's interface and render path. Build them
     * first, while the material is still live, or the snapshot cannot validate. */
    EXPECT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

    MaterialPaintLayerFrozen *frozen = BKE_paint_layers_frozen_ensure(*ma);
    frozen->size = int16_t(size);
    frozen->size_y = int16_t(size);
    const Vector<int> wired_channels = paint_layers::paint_layers_wired_channels(*ma);
    const uint64_t stack_hash = paint_layers::paint_layers_root_topology_hash(*ma, wired_channels);
    frozen->stack_hash[0] = uint32_t(stack_hash & 0xFFFFFFFFu);
    frozen->stack_hash[1] = uint32_t(stack_hash >> 32);
    int index = 0;
    for (const int channel : wired_channels) {
      if (channel == PAINT_MATERIAL_CHANNEL_CUSTOM || channel == PAINT_MATERIAL_CHANNEL_AO) {
        continue;
      }
      char name[64];
      BLI_snprintf(name, sizeof(name), "FrozenChannel%d", index++);
      frozen->channels[channel].image = add_image(name);
      frozen->channels[channel].size = size;
      frozen->channels[channel].size_y = size;
    }
    frozen->tree = BKE_paint_layers_frozen_tree_build(*bmain, *ma, *frozen);
    EXPECT_NE(frozen->tree, nullptr);
    if (frozen->tree != nullptr) {
      BKE_paint_layers_frozen_instance_bind(*ma, *frozen->tree);
    }
    ma->paint_layers_flag |= MA_PAINT_LAYERS_FROZEN;
    return frozen;
  }

  /**
   * The source material of a Material-row test: an RGB graph into Base Color, so the row has a
   * graph to render and the source has a non-zero content hash.
   */
  Material *add_material_source(const char *name)
  {
    Material *source = BKE_material_add(bmain, name);
    bNodeTree &tree = *source->nodetree;
    bNode *principled = principled_with_output_add(tree);
    bNode *rgb = bke::node_add_static_node(nullptr, tree, SH_NODE_RGB);
    bke::node_add_link(tree,
                       *rgb,
                       *bke::node_find_socket(*rgb, SOCK_OUT, "Color"_ustr),
                       *principled,
                       *bke::node_find_socket(*principled, SOCK_IN, "Base Color"_ustr));
    return source;
  }

  /** A Material row of \a source on the fixture's stack, Canvas when \a canvas. */
  MaterialPaintLayer *add_material_row(Material &source, const bool canvas)
  {
    PaintLayerAddParams params;
    params.kind = PaintLayerAddKind::Material;
    params.source = &source;
    MaterialPaintLayer *row = BKE_paint_layers_add_with_policy(*ma, params);
    EXPECT_NE(row, nullptr);
    if (row != nullptr && canvas) {
      row->material_canvas_mode = MA_PAINT_LAYER_CANVAS_MODE_CANVAS;
    }
    return row;
  }

  /** Play the editor's render of \a row: hand its Base Color and coverage maps over and land them. */
  void render_material_row_map(MaterialPaintLayer &row)
  {
    int channels[] = {PAINT_MATERIAL_CHANNEL_BASE_COLOR, PAINT_MATERIAL_CHANNEL_ALPHA};
    Image *images[] = {add_image("MaterialRowMap"), add_image("MaterialRowCoverage")};
    BKE_paint_layers_material_bake_apply(
        *bmain, *ma, row, 8, Span<int>(channels, 2), Span<Image *>(images, 2));
    /* Stamp after the maps are applied: the apply record is what the landing compares against, and
     * its size is part of the structural hash. */
    uint32_t hash[2], source_hash[2];
    BKE_paint_layers_material_bake_stamp_get(*ma, row, hash, source_hash);
    EXPECT_TRUE(BKE_paint_layers_material_bake_land(*ma, row.marker, hash, source_hash, true, 0));
  }

  /**
   * A mesh object shaded by \a material (the fixture's by default), with an empty mesh so every UV
   * question falls back to the base tile: enough for block placement and property writes.
   */
  Object *add_material_object(const char *name, Material *material = nullptr)
  {
    Object *object = BKE_object_add_only_object(bmain, OB_MESH, name);
    Mesh *mesh = BKE_mesh_add(bmain, name);
    object->data = &mesh->id;
    id_us_plus(&mesh->id);
    BKE_object_material_assign(
        bmain, object, material != nullptr ? material : ma, 1, BKE_MAT_ASSIGN_OBDATA);
    return object;
  }

  /**
   * A mesh object shaded by the fixture's material whose UVs span two UDIM tiles: one quad in
   * [0.1, 0.9]^2 (tile 1001) and one in [1.1, 1.9] x [0.1, 0.9] (tile 1002). Every triangle's
   * centroid sits inside one tile, which is how the block placement reads them.
   */
  Object *add_material_object_spanning_two_uv_tiles(const char *name)
  {
    Object *object = BKE_object_add_only_object(bmain, OB_MESH, name);
    Mesh *mesh = BKE_mesh_add(bmain, name);
    object->data = &mesh->id;
    id_us_plus(&mesh->id);

    Mesh *source = BKE_mesh_new_nomain(8, 0, 2, 8);
    MutableSpan<float3> positions = source->vert_positions_for_write();
    positions[0] = float3(0.0f, 0.0f, 0.0f);
    positions[1] = float3(2.0f, 0.0f, 0.0f);
    positions[2] = float3(2.0f, 2.0f, 0.0f);
    positions[3] = float3(0.0f, 2.0f, 0.0f);
    positions[4] = float3(3.0f, 0.0f, 0.0f);
    positions[5] = float3(5.0f, 0.0f, 0.0f);
    positions[6] = float3(5.0f, 2.0f, 0.0f);
    positions[7] = float3(3.0f, 2.0f, 0.0f);
    MutableSpan<int> offsets = source->face_offsets_for_write();
    offsets[0] = 0;
    offsets[1] = 4;
    offsets[2] = 8;
    MutableSpan<int> corners = source->corner_verts_for_write();
    for (const int i : IndexRange(8)) {
      corners[i] = i;
    }
    bke::SpanAttributeWriter<float2> uvs =
        source->attributes_for_write().lookup_or_add_for_write_span<float2>(
            "UVMap", bke::AttrDomain::Corner);
    uvs.span[0] = float2(0.1f, 0.1f);
    uvs.span[1] = float2(0.9f, 0.1f);
    uvs.span[2] = float2(0.9f, 0.9f);
    uvs.span[3] = float2(0.1f, 0.9f);
    uvs.span[4] = float2(1.1f, 0.1f);
    uvs.span[5] = float2(1.9f, 0.1f);
    uvs.span[6] = float2(1.9f, 0.9f);
    uvs.span[7] = float2(1.1f, 0.9f);
    uvs.finish();
    source->tag_topology_changed();
    source->tag_positions_changed();
    BKE_mesh_nomain_to_mesh(source, mesh, object);
    mesh_ensure_default_uv_map(*mesh);

    BKE_object_material_assign(bmain, object, ma, 1, BKE_MAT_ASSIGN_OBDATA);
    return object;
  }

  /**
   * A solid byte map at the fixture's 8x8 size: the content the composite comparison lays. The
   * fixture's plain #add_image is blank, which would make a two-row stack compare two identical
   * black results.
   */
  Image *add_solid_image(const char *name,
                         const uchar r,
                         const uchar g,
                         const uchar b,
                         const uchar a = 255)
  {
    /* The fixture's own map, at its fixed 8x8 size: only the pixels are replaced. */
    const int size = 8;
    Image *image = add_image(name);
    image->alpha_mode = IMA_ALPHA_STRAIGHT;
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
    uchar *pixels = ibuf->byte_data_for_write();
    for (const int64_t i : IndexRange(int64_t(size) * size)) {
      pixels[i * 4 + 0] = r;
      pixels[i * 4 + 1] = g;
      pixels[i * 4 + 2] = b;
      pixels[i * 4 + 3] = a;
    }
    BKE_image_release_ibuf(image, ibuf, lock);
    return image;
  }

  /**
   * A solid byte map of \a size, minted the way the stack mints its own maps. Unlike
   * #add_solid_image this leaves the fixture's fixed 8x8 canvas: the tests that need a composite
   * split into bands author a source bigger than one band.
   */
  Image *add_solid_image_at(const char *name,
                            const int size,
                            const uchar r,
                            const uchar g,
                            const uchar b,
                            const uchar a = 255)
  {
    const float color[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    Image *image = BKE_image_add_generated(
        bmain, size, size, name, 32, false, IMA_GENTYPE_BLANK, color, false, false, false);
    EXPECT_NE(image, nullptr);
    if (image == nullptr) {
      return nullptr;
    }
    image->alpha_mode = IMA_ALPHA_STRAIGHT;
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
    EXPECT_NE(ibuf, nullptr);
    if (ibuf != nullptr) {
      uchar *pixels = ibuf->byte_data_for_write();
      EXPECT_NE(pixels, nullptr);
      if (pixels != nullptr) {
        for (const int64_t i : IndexRange(int64_t(size) * size)) {
          pixels[i * 4 + 0] = r;
          pixels[i * 4 + 1] = g;
          pixels[i * 4 + 2] = b;
          pixels[i * 4 + 3] = a;
        }
      }
      BKE_image_release_ibuf(image, ibuf, lock);
    }
    return image;
  }

  /** A tiled image of \a size x \a size with \a tiles UDIM tiles in its first row. */
  Image *add_tiled_image(const char *name, const int size, const int tiles)
  {
    const float color[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    Image *image = BKE_image_add_generated(
        bmain, size, size, name, 32, false, IMA_GENTYPE_BLANK, color, false, false, true);
    EXPECT_NE(image, nullptr);
    for (int i = 1; i < tiles; i++) {
      EXPECT_TRUE(BKE_paint_layers_map_coverage_tile_ensure(*image, 1001 + i, size, size));
    }
    return image;
  }

  /**
   * The first component (the channel's scalar) of \a image's first texel, read from whichever buffer
   * the channel storage uses. Negative when the image has no readable buffer.
   */
  float read_first_component(Image *image)
  {
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
    EXPECT_NE(ibuf, nullptr);
    if (ibuf == nullptr) {
      return -1.0f;
    }
    float value = -1.0f;
    if (ibuf->float_buffer.data != nullptr) {
      value = ibuf->float_buffer.data[0];
    }
    else if (ibuf->byte_data() != nullptr) {
      value = float(ibuf->byte_data()[0]) / 255.0f;
    }
    BKE_image_release_ibuf(image, ibuf, lock);
    return value;
  }

  /** The object property named \a path, or null. */
  static IDProperty *object_property(Object &object, const char *path)
  {
    IDProperty *properties = IDP_GetProperties(&object.id);
    return properties != nullptr ? IDP_GetPropertyFromGroup(properties, path) : nullptr;
  }
};

TEST_F(PaintLayersFrozenTest, ensure_allocates_and_is_frozen_reads_the_flag)
{
  EXPECT_FALSE(BKE_paint_layers_is_frozen(*ma));
  ma->paint_layers_flag |= MA_PAINT_LAYERS_FROZEN;
  EXPECT_TRUE(BKE_paint_layers_is_frozen(*ma));
}

TEST_F(PaintLayersFrozenTest, ensure_is_idempotent_and_clear_frees_the_snapshot)
{
  MaterialPaintLayerFrozen *frozen = BKE_paint_layers_frozen_ensure(*ma);
  ASSERT_NE(frozen, nullptr);
  EXPECT_EQ(BKE_paint_layers_frozen_ensure(*ma), frozen);
  BKE_paint_layers_frozen_clear(*bmain, *ma);
  EXPECT_EQ(ma->paint_layers_frozen, nullptr);
}

TEST_F(PaintLayersFrozenTest, copy_does_not_alias_the_snapshot)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  MaterialPaintLayerFrozen *frozen = make_frozen_snapshot();
  ASSERT_NE(frozen->tree, nullptr);
  const std::string tree_name = frozen->tree->id.name + 2;
  Image *source_image = frozen->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].image;
  ASSERT_NE(source_image, nullptr);
  const std::string image_name = source_image->id.name + 2;

  Material *copy = id_cast<Material *>(BKE_id_copy(bmain, &ma->id));
  ASSERT_NE(copy, nullptr);
  ASSERT_NE(copy->paint_layers_frozen, frozen);
  EXPECT_TRUE(BKE_paint_layers_is_frozen(*copy));
  ASSERT_NE(copy->paint_layers_frozen->tree, nullptr);
  EXPECT_NE(copy->paint_layers_frozen->tree, frozen->tree);
  EXPECT_NE(copy->paint_layers_frozen->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].image,
            source_image);

  /* The copy owns its images and tree, but the source must still own its own. */
  EXPECT_NE(BKE_libblock_find_name(bmain, ID_NT, tree_name.c_str()), nullptr);
  EXPECT_NE(BKE_libblock_find_name(bmain, ID_IM, image_name.c_str()), nullptr);
  EXPECT_EQ(ma->paint_layers_frozen, frozen);
  BKE_id_free(bmain, copy);
}

TEST_F(PaintLayersFrozenTest, copy_per_object_drops_the_snapshot_without_freeing_the_source)
{  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  MaterialPaintLayerFrozen *frozen = make_frozen_snapshot();
  ASSERT_NE(frozen->tree, nullptr);
  frozen->scope = PAINT_LAYERS_FROZEN_SCOPE_PER_OBJECT;
  const std::string tree_name = frozen->tree->id.name + 2;
  Image *source_image = frozen->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].image;
  ASSERT_NE(source_image, nullptr);
  const std::string image_name = source_image->id.name + 2;

  Material *copy = id_cast<Material *>(BKE_id_copy(bmain, &ma->id));
  ASSERT_NE(copy, nullptr);
  /* The copy is live; it must not carry the source's per-object keys or free its IDs. */
  EXPECT_EQ(copy->paint_layers_frozen, nullptr);
  EXPECT_FALSE(BKE_paint_layers_is_frozen(*copy));
  EXPECT_NE(BKE_libblock_find_name(bmain, ID_NT, tree_name.c_str()), nullptr);
  EXPECT_NE(BKE_libblock_find_name(bmain, ID_IM, image_name.c_str()), nullptr);
  EXPECT_EQ(ma->paint_layers_frozen, frozen);
  EXPECT_TRUE(BKE_paint_layers_is_frozen(*ma));
  BKE_id_free(bmain, copy);
}

TEST_F(PaintLayersFrozenTest, copy_drops_a_stray_snapshot_when_the_source_is_live)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  MaterialPaintLayerFrozen *frozen = make_frozen_snapshot();
  ASSERT_NE(frozen, nullptr);
  /* The snapshot is a leftover of an interrupted build: the flag says the stack is live. */
  ma->paint_layers_flag &= ~MA_PAINT_LAYERS_FROZEN;

  Material *copy = id_cast<Material *>(BKE_id_copy(bmain, &ma->id));
  ASSERT_NE(copy, nullptr);
  EXPECT_EQ(copy->paint_layers_frozen, nullptr)
      << "a live copy must not inherit a snapshot the source does not render";
  EXPECT_FALSE(BKE_paint_layers_is_frozen(*copy));
  BKE_id_free(bmain, copy);
}

TEST_F(PaintLayersFrozenTest, copy_of_frozen_material_without_a_snapshot_is_live)
{
  /* A damaged file can carry the flag with no snapshot at all. A copy must not stay Frozen with
   * nothing to render. */
  ma->paint_layers_flag |= MA_PAINT_LAYERS_FROZEN;
  EXPECT_EQ(ma->paint_layers_frozen, nullptr);

  Material *copy = id_cast<Material *>(BKE_id_copy(bmain, &ma->id));
  ASSERT_NE(copy, nullptr);
  EXPECT_EQ(copy->paint_layers_frozen, nullptr);
  EXPECT_FALSE(BKE_paint_layers_is_frozen(*copy));
  BKE_id_free(bmain, copy);
}

TEST_F(PaintLayersFrozenTest, tag_edited_is_a_noop_while_frozen)
{
  ma->paint_layers_flag |= MA_PAINT_LAYERS_FROZEN;
  const eMaterialPaintLayersFlag before = ma->paint_layers_flag;
  BKE_paint_layers_tag_edited(*ma);
  EXPECT_EQ(ma->paint_layers_flag, before);
}

TEST_F(PaintLayersFrozenTest, tag_value_edited_is_a_noop_while_frozen)
{
  ma->paint_layers_flag |= MA_PAINT_LAYERS_FROZEN;
  const eMaterialPaintLayersFlag before = ma->paint_layers_flag;
  BKE_paint_layers_tag_value_edited(*ma);
  EXPECT_EQ(ma->paint_layers_flag, before);
}

TEST_F(PaintLayersFrozenTest, edit_guard_refuses_a_frozen_material)
{
  ma->paint_layers_flag |= MA_PAINT_LAYERS_FROZEN;
  EXPECT_FALSE(BKE_paint_layers_edit_allowed(*ma));
  EXPECT_FALSE(BKE_paint_layers_edit_guard(*ma, nullptr));
}

TEST_F(PaintLayersFrozenTest, freezing_lock_refuses_edits_tags_and_regeneration)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  bNodeTree *live_tree = ma->paint_layers_tree;
  ASSERT_NE(live_tree, nullptr);

  ma->paint_layers_flag |= MA_PAINT_LAYERS_FREEZING;
  EXPECT_TRUE(BKE_paint_layers_is_freezing(*ma));
  EXPECT_FALSE(BKE_paint_layers_edit_allowed(*ma));
  EXPECT_FALSE(BKE_paint_layers_edit_guard(*ma, nullptr));
  EXPECT_EQ(BKE_paint_layers_add(*ma, "FreezingAdd", nullptr, PaintLayerPlace::Above), nullptr);

  const eMaterialPaintLayersFlag before_tag = ma->paint_layers_flag;
  BKE_paint_layers_tag_edited(*ma);
  BKE_paint_layers_tag_value_edited(*ma);
  EXPECT_EQ(ma->paint_layers_flag, before_tag) << "a freeze job owns the stack while it runs";

  EXPECT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  EXPECT_EQ(ma->paint_layers_tree, live_tree) << "the tree the job reads is not rebuilt";

  ma->paint_layers_flag &= ~MA_PAINT_LAYERS_FREEZING;
  EXPECT_TRUE(BKE_paint_layers_edit_allowed(*ma));
}

TEST_F(PaintLayersFrozenTest, paint_target_resolution_refuses_a_frozen_stack)
{
  MaterialPaintLayer *layer = add_paint_layer("Paint", add_image("PaintMap"));
  ASSERT_NE(layer, nullptr);
  BKE_paint_layers_active_set(*ma, layer->marker);
  ASSERT_TRUE(BKE_paint_layers_channel_set_mask_set(
      *ma, uint32_t(1) << PAINT_MATERIAL_CHANNEL_BASE_COLOR));
  ma->paint_layers_flag |= MA_PAINT_LAYERS_FROZEN;

  PaintLayersTarget target;
  /* A marker the resolver must not overwrite: the frozen refusal precedes the row. */
  target.channel = -1;
  EXPECT_EQ(BKE_paint_layers_target_resolve(*ma,
                                            PAINT_MATERIAL_CHANNEL_BASE_COLOR,
                                            PaintLayersTargetMode::Content,
                                            target),
            PaintLayersTargetStatus::Frozen);
  EXPECT_EQ(target.material, nullptr) << "a frozen refusal does not fill a target";
  EXPECT_EQ(target.layer, nullptr);
  EXPECT_EQ(target.channel, -1);

  EXPECT_FALSE(
      BKE_paint_layers_target_get(*ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, target))
      << "the boolean overload collapses Frozen into no target";

  /* Unfreezing resolves the same stack again. */
  ma->paint_layers_flag &= ~MA_PAINT_LAYERS_FROZEN;
  EXPECT_EQ(BKE_paint_layers_target_resolve(*ma,
                                            PAINT_MATERIAL_CHANNEL_BASE_COLOR,
                                            PaintLayersTargetMode::Content,
                                            target),
            PaintLayersTargetStatus::Ok);
  EXPECT_EQ(target.material, ma);
}

TEST_F(PaintLayersFrozenTest, every_stack_row_mutation_returns_the_frozen_refusal)
{
  MaterialPaintLayer *bottom = add_paint_layer("Bottom", add_image("BottomMap"));
  ASSERT_NE(bottom, nullptr);
  MaterialPaintLayer *top = add_paint_layer("Top", add_image("TopMap"));
  ASSERT_NE(top, nullptr);
  const float opacity_before = bottom->opacity;

  ma->paint_layers_flag |= MA_PAINT_LAYERS_FROZEN;

  /* The representative row mutations the Outliner and Python call: add, remove, move, duplicate
   * and a row value all refuse before touching the description. */
  EXPECT_EQ(BKE_paint_layers_add(*ma, "Frozen Add", nullptr, PaintLayerPlace::Above), nullptr);
  EXPECT_FALSE(BKE_paint_layers_remove(*ma, bottom));
  EXPECT_FALSE(BKE_paint_layers_move(*ma, top, bottom, PaintLayerPlace::Above));
  EXPECT_EQ(BKE_paint_layers_duplicate(*bmain, *ma, bottom), nullptr);
  EXPECT_FALSE(BKE_paint_layers_set_opacity(*ma, bottom, 0.0f));
  EXPECT_FLOAT_EQ(bottom->opacity, opacity_before);

  /* Both rows are still in the description, in their original places. */
  EXPECT_EQ(BKE_paint_layers_find(*ma, bottom->marker), bottom);
  EXPECT_EQ(BKE_paint_layers_find(*ma, top->marker), top);
}

/* -------------------------------------------------------------------- */
/** \name End to end: Frozen renders what the live composite renders
 * \{ */

TEST_F(PaintLayersFrozenTest, frozen_channel_matches_the_live_composite)
{
  /* A two-row UV stack: a red bottom and a half-covering green top, so both rows contribute and the
   * result is a blend neither row holds alone. Nothing in it reads the object, which is what makes
   * the snapshot shared and lets it be compared against one composite. */
  Image *bottom_map = add_solid_image("FrozenBottomMap", 255, 0, 0);
  Image *top_map = add_solid_image("FrozenTopMap", 0, 255, 0);
  MaterialPaintLayer *bottom = add_paint_layer("Bottom", bottom_map);
  MaterialPaintLayer *top = add_paint_layer("Top", top_map);
  ASSERT_NE(bottom, nullptr);
  ASSERT_NE(top, nullptr);
  ASSERT_TRUE(BKE_paint_layers_set_opacity(*ma, top, 0.5f));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  /* The reference: the same public composite the Image Editor and the bake read. Base Color is a
   * byte channel, which is also the storage freeze allocates for it (the channel is neither
   * map_float nor bake_float), so the two buffers are written by the same code path. */
  ImBuf *reference = IMB_allocImBuf(8, 8, ImBufFlags::ByteData);
  ASSERT_NE(reference, nullptr);
  reference->channels = 4;
  ASSERT_TRUE(
      BKE_paint_layers_composite_channel(*ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, *reference));
  const uchar *reference_pixels = reference->byte_data();
  ASSERT_NE(reference_pixels, nullptr);

  ASSERT_TRUE(BKE_paint_layers_freeze(*bmain, *ma, nullptr));

  MaterialPaintLayerFrozen *frozen = ma->paint_layers_frozen;
  ASSERT_NE(frozen, nullptr);
  EXPECT_EQ(frozen->scope, PAINT_LAYERS_FROZEN_SCOPE_SHARED);
  Image *frozen_image = frozen->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].image;
  ASSERT_NE(frozen_image, nullptr);
  EXPECT_EQ(frozen->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].size, 8);
  EXPECT_EQ(frozen->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].size_y, 8);

  void *lock = nullptr;
  ImBuf *frozen_ibuf = BKE_image_acquire_ibuf(frozen_image, nullptr, &lock);
  ASSERT_NE(frozen_ibuf, nullptr);
  ASSERT_EQ(frozen_ibuf->x, reference->x);
  ASSERT_EQ(frozen_ibuf->y, reference->y);
  /* The frozen image must carry the byte buffer the reference holds: a float buffer here would
   * make the comparison read a different encoding rather than test the picture. */
  EXPECT_EQ(frozen_ibuf->float_buffer.data, nullptr)
      << "Base Color is frozen into the same byte storage the composite baseline writes";
  const uchar *frozen_pixels = frozen_ibuf->byte_data();
  ASSERT_NE(frozen_pixels, nullptr);

  for (const int64_t i : IndexRange(int64_t(reference->x) * reference->y)) {
    for (const int component : IndexRange(4)) {
      EXPECT_NEAR(int(frozen_pixels[i * 4 + component]),
                  int(reference_pixels[i * 4 + component]),
                  1)
          << "texel " << i << ", component " << component;
    }
  }

  /* The comparison is only meaningful when the stack is not flat: the top's half cover leaves a
   * blend of both rows, and freeze keeps it. */
  EXPECT_GT(reference_pixels[0], 0) << "the bottom red contributes";
  EXPECT_GT(reference_pixels[1], 0) << "the top green contributes";
  EXPECT_EQ(reference_pixels[2], 0);
  EXPECT_GT(frozen_pixels[0], 0);
  EXPECT_GT(frozen_pixels[1], 0);
  EXPECT_EQ(frozen_pixels[2], 0);

  BKE_image_release_ibuf(frozen_image, frozen_ibuf, lock);
  IMB_freeImBuf(reference);
}

TEST_F(PaintLayersFrozenTest, banded_composite_of_a_large_channel_writes_every_row)
{
  /* Larger than the freeze pipeline's band height (256 rows): each band is a partial-region
   * composite of the destination. A region built with the wrong `rcti` member order made every
   * band an empty no-op, so the snapshot stayed transparent while the freeze reported success. */
  const int size = 512;
  Image *map = add_solid_image_at("BigPaintMap", size, 255, 0, 0);
  ASSERT_NE(map, nullptr);
  ASSERT_NE(add_paint_layer("Paint", map), nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  ASSERT_TRUE(BKE_paint_layers_freeze(*bmain, *ma, nullptr));

  MaterialPaintLayerFrozen *frozen = ma->paint_layers_frozen;
  ASSERT_NE(frozen, nullptr);
  Image *frozen_image = frozen->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].image;
  ASSERT_NE(frozen_image, nullptr);
  void *lock = nullptr;
  ImBuf *frozen_ibuf = BKE_image_acquire_ibuf(frozen_image, nullptr, &lock);
  ASSERT_NE(frozen_ibuf, nullptr);
  ASSERT_EQ(frozen_ibuf->x, size);
  ASSERT_EQ(frozen_ibuf->y, size);
  const uchar *pixels = frozen_ibuf->byte_data();
  ASSERT_NE(pixels, nullptr);

  /* The first row of the first band and the last row of the last band are both written. The bug
   * left the whole image blank, so a single-band sample would not have caught it either. */
  for (const int row : {0, size - 1}) {
    const int64_t texel = int64_t(row) * size;
    EXPECT_GT(pixels[texel * 4 + 0], 0) << "row " << row;
    EXPECT_EQ(pixels[texel * 4 + 1], 0) << "row " << row;
  }
  BKE_image_release_ibuf(frozen_image, frozen_ibuf, lock);
}

TEST_F(PaintLayersFrozenTest, constant_only_stack_freezes_at_the_material_canvas)
{
  /* A Fill/constant row carries no map, so its channel describes no dimensions of its own: the
   * snapshot has to composite it at the material's canvas size instead of refusing the freeze. */
  MaterialPaintLayer *row = BKE_paint_layers_add(*ma, "Fill", nullptr, PaintLayerPlace::Above);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(BKE_paint_layers_set_source(*ma, row, MA_PAINT_LAYER_SOURCE_CONSTANT));
  ASSERT_NE(BKE_paint_layers_channel_add(*ma, row, PAINT_MATERIAL_CHANNEL_BASE_COLOR), nullptr);
  const float red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
  ASSERT_TRUE(
      BKE_paint_layers_channel_set_value(*ma, row, PAINT_MATERIAL_CHANNEL_BASE_COLOR, red));
  ma->paint_layers_image_size = 64;
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  ASSERT_TRUE(BKE_paint_layers_freeze(*bmain, *ma, nullptr));
  MaterialPaintLayerFrozen *frozen = ma->paint_layers_frozen;
  ASSERT_NE(frozen, nullptr);
  Image *frozen_image = frozen->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].image;
  ASSERT_NE(frozen_image, nullptr);
  EXPECT_EQ(frozen->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].size, 64)
      << "a map-less channel freezes at the material's canvas size";

  void *lock = nullptr;
  ImBuf *frozen_ibuf = BKE_image_acquire_ibuf(frozen_image, nullptr, &lock);
  ASSERT_NE(frozen_ibuf, nullptr);
  const uchar *pixels = frozen_ibuf->byte_data();
  ASSERT_NE(pixels, nullptr);
  const int64_t center = (int64_t(64) / 2 * 64 + 64 / 2) * 4;
  EXPECT_GT(pixels[center + 0], 0) << "the Fill row's red is in the snapshot";
  EXPECT_EQ(pixels[center + 1], 0);
  EXPECT_EQ(pixels[center + 3], 255);
  BKE_image_release_ibuf(frozen_image, frozen_ibuf, lock);
}

TEST_F(PaintLayersFrozenTest, shader_backend_prepares_images_and_waits_for_the_bake)
{
  /* One layered channel is enough: the shader backend must create its image and tile exactly like
   * the CPU path, but leave the pixels to the bake. */
  ASSERT_NE(add_paint_layer("Paint", add_solid_image("ShaderBakeMap", 255, 0, 0)), nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  PaintLayersFreezeState *state = BKE_paint_layers_freeze_state_create(
      *bmain, *ma, PaintLayersFreezeBackend::ShaderBake);
  ASSERT_NE(state, nullptr);
  EXPECT_FALSE(BKE_paint_layers_freeze_state_finished(*state));
  EXPECT_TRUE(BKE_paint_layers_freeze_state_bake_pending(*state));
  EXPECT_FALSE(BKE_paint_layers_freeze_state_composites_done(*state));
  EXPECT_FLOAT_EQ(BKE_paint_layers_freeze_state_progress(*state), 0.0f);

  const int size = BKE_paint_layers_freeze_state_size(*state);
  EXPECT_GT(size, 0);
  const Span<const PaintLayersFreezeTarget> targets =
      BKE_paint_layers_freeze_state_targets(*state);
  ASSERT_FALSE(targets.is_empty());
  for (const PaintLayersFreezeTarget &target : targets) {
    ASSERT_NE(target.image, nullptr);
    EXPECT_EQ(target.size, size);
    /* Prepare writes no pixel: the image still holds the fill it was created with. A layered
     * channel starts transparent, which is the neutral value the fixture's Base Color channel
     * stores; read the channel's own default rather than assuming zero for every channel. */
    const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
        eMaterialPaintChannel(target.channel));
    EXPECT_FLOAT_EQ(read_first_component(target.image),
                    BKE_paint_material_channel_default_value(info.channel));
  }

  BKE_paint_layers_freeze_state_abort(*state);
  EXPECT_TRUE(BKE_paint_layers_freeze_state_finished(*state));
  EXPECT_FALSE(BKE_paint_layers_freeze_state_succeeded(*state));
  BKE_paint_layers_freeze_state_free(*state);
}

TEST_F(PaintLayersFrozenTest, a_failed_shader_bake_leaves_the_material_live)
{
  ASSERT_NE(add_paint_layer("Paint", add_solid_image("FailedBakeMap", 255, 0, 0)), nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  PaintLayersFreezeState *state = BKE_paint_layers_freeze_state_create(
      *bmain, *ma, PaintLayersFreezeBackend::ShaderBake);
  ASSERT_NE(state, nullptr);
  ASSERT_TRUE(BKE_paint_layers_freeze_state_bake_pending(*state));

  BKE_paint_layers_freeze_state_bake_finish(*state, false);
  EXPECT_TRUE(BKE_paint_layers_freeze_state_finished(*state));
  EXPECT_FALSE(BKE_paint_layers_freeze_state_succeeded(*state));
  EXPECT_FALSE(BKE_paint_layers_freeze_state_bake_pending(*state));
  EXPECT_FALSE(BKE_paint_layers_is_frozen(*ma));
  EXPECT_EQ(ma->paint_layers_frozen, nullptr);
  /* The runtime freeze lock must be released too, or every later edit would be refused. */
  EXPECT_FALSE(BKE_paint_layers_is_freezing(*ma));

  BKE_paint_layers_freeze_state_free(*state);
}

TEST_F(PaintLayersFrozenTest, shader_backend_refuses_channels_at_different_sizes)
{
  /* The snapshot records one square size for every channel, so a bake into images of two sizes
   * cannot land. The fixture's maps mint their own canvases, so the sizes are easy to differ. */
  ASSERT_NE(add_paint_layer("Base", add_solid_image("SmallBaseMap", 255, 0, 0)), nullptr);
  ASSERT_NE(add_paint_layer("Rough",
                            add_solid_image_at("LargeRoughMap", 16, 0, 255, 0),
                            PAINT_MATERIAL_CHANNEL_ROUGHNESS),
            nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  PaintLayersFreezeState *state = BKE_paint_layers_freeze_state_create(
      *bmain, *ma, PaintLayersFreezeBackend::ShaderBake);
  ASSERT_NE(state, nullptr);
  EXPECT_TRUE(BKE_paint_layers_freeze_state_finished(*state));
  EXPECT_FALSE(BKE_paint_layers_freeze_state_succeeded(*state));
  EXPECT_FALSE(BKE_paint_layers_freeze_state_bake_pending(*state));
  EXPECT_FALSE(BKE_paint_layers_is_frozen(*ma));
  EXPECT_EQ(ma->paint_layers_frozen, nullptr);

  BKE_paint_layers_freeze_state_free(*state);
}

TEST_F(PaintLayersFrozenTest, a_neutral_channel_does_not_size_the_shader_bake)
{
  /* A node-group generator row wires Base Color, but with no shader-bake backend its description
   * is empty: the channel only gets the material canvas as its neutral fill. Base Color comes
   * first in the channel table and in `paint_layers_wired_channels` (it is wired by its row before
   * the set-only pass), so the snapshot fallback is seeded at 64 while the only baked channel,
   * Roughness, is 8. Pre-fix this refused Roughness; the bake size must be the Roughness map's. */
  ma->paint_layers_image_size = 64;
  MaterialPaintLayer *generator = BKE_paint_layers_generator_add(
      *ma, MA_PAINT_LAYER_GENERATOR_NODE_GROUP, "NG", nullptr, PaintLayerPlace::Above);
  ASSERT_NE(generator, nullptr);
  bNodeTree *generator_tree = make_tree("NeutralGeneratorTree");
  ASSERT_NE(generator_tree, nullptr);
  generator_tree->tree_interface.add_socket(
      "Coordinate", "", "NodeSocketVector", NODE_INTERFACE_SOCKET_INPUT, nullptr);
  generator_tree->tree_interface.add_socket(
      "Fac", "", "NodeSocketFloat", NODE_INTERFACE_SOCKET_OUTPUT, nullptr);
  ASSERT_TRUE(BKE_paint_layers_kind_tree_set(*ma, generator, generator_tree));
  ASSERT_NE(add_paint_layer("Rough",
                            add_solid_image("NeutralRoughMap", 0, 255, 0),
                            PAINT_MATERIAL_CHANNEL_ROUGHNESS),
            nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  /* The premise, checked rather than assumed: Base Color is wired before Roughness, and it has no
   * composite layers of its own even though it is wired. */
  const Vector<int> wired = paint_layers::paint_layers_wired_channels(*ma);
  const int64_t base_index = wired.first_index_of_try(PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  const int64_t rough_index = wired.first_index_of_try(PAINT_MATERIAL_CHANNEL_ROUGHNESS);
  ASSERT_GE(base_index, 0) << "the generator row wires Base Color";
  ASSERT_GE(rough_index, 0) << "the Roughness row wires Roughness";
  ASSERT_LT(base_index, rough_index) << "the neutral channel seeds the snapshot size first";
  Vector<PaintMaterialCompositeImageLayer> base_layers;
  ASSERT_FALSE(BKE_paint_layers_composite_image_layers(
      *ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, base_layers, /*describe_only=*/true))
      << "the generator has no bake backend, so Base Color stays neutral";

  PaintLayersFreezeState *state = BKE_paint_layers_freeze_state_create(
      *bmain, *ma, PaintLayersFreezeBackend::ShaderBake);
  ASSERT_NE(state, nullptr);
  EXPECT_FALSE(BKE_paint_layers_freeze_state_finished(*state));
  EXPECT_TRUE(BKE_paint_layers_freeze_state_bake_pending(*state));
  EXPECT_EQ(BKE_paint_layers_freeze_state_size(*state), 8)
      << "the bake size is the layered map's, not the neutral channel's canvas";
  const Span<const PaintLayersFreezeTarget> targets =
      BKE_paint_layers_freeze_state_targets(*state);
  ASSERT_EQ(targets.size(), 1);
  EXPECT_EQ(targets.first().channel, PAINT_MATERIAL_CHANNEL_ROUGHNESS);
  /* The snapshot still holds the neutral Base Color image at the canvas: it is not a bake target
   * and must not have refused the 8-pixel Roughness bake. */
  ASSERT_NE(ma->paint_layers_frozen, nullptr);
  EXPECT_NE(ma->paint_layers_frozen->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].image, nullptr);
  EXPECT_EQ(ma->paint_layers_frozen->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].size, 64);

  BKE_paint_layers_freeze_state_abort(*state);
  BKE_paint_layers_freeze_state_free(*state);
}

TEST_F(PaintLayersFrozenTest, shader_backend_refuses_a_stack_with_nothing_to_bake)
{
  /* Only an unlinked source-graph channel is wired: it stays the neutral constant and no row has
   * layers, so a shader bake would wait for pixels nobody can write. */
  ASSERT_TRUE(BKE_paint_layers_channel_set_mask_set(
      *ma, uint32_t(1) << PAINT_MATERIAL_CHANNEL_METALLIC));
  BKE_paint_layers_source_graph_set(*ma, true);
  ma->paint_layers_image_size = 8;
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  ma->paint_layers_flag &= ~MA_PAINT_LAYERS_SOURCE_STALE;

  PaintLayersFreezeState *state = BKE_paint_layers_freeze_state_create(
      *bmain, *ma, PaintLayersFreezeBackend::ShaderBake);
  ASSERT_NE(state, nullptr);
  EXPECT_TRUE(BKE_paint_layers_freeze_state_finished(*state));
  EXPECT_FALSE(BKE_paint_layers_freeze_state_succeeded(*state));
  EXPECT_FALSE(BKE_paint_layers_freeze_state_bake_pending(*state));
  EXPECT_EQ(BKE_paint_layers_freeze_state_size(*state), 0);
  EXPECT_TRUE(BKE_paint_layers_freeze_state_targets(*state).is_empty());
  EXPECT_FALSE(BKE_paint_layers_is_frozen(*ma));
  EXPECT_EQ(ma->paint_layers_frozen, nullptr);

  BKE_paint_layers_freeze_state_free(*state);
}

TEST_F(PaintLayersFrozenTest, every_public_stack_mutation_refuses_while_frozen)
{
  /* One live target of each shape the mutations need: plain rows to add/remove/move/reorder, rows
   * to fold, a row that already has a mask, a row that has none, and a row that already owns an
   * effect. Everything is authored before Frozen, so a refusal cannot come from a bad target. */
  MaterialPaintLayer *bottom = add_paint_layer("Bottom", add_image("BottomMap"));
  MaterialPaintLayer *middle = add_paint_layer("Middle", add_image("MiddleMap"));
  MaterialPaintLayer *top = add_paint_layer("Top", add_image("TopMap"));
  MaterialPaintLayer *group_a = add_paint_layer("GroupA", add_image("GroupAMap"));
  MaterialPaintLayer *group_b = add_paint_layer("GroupB", add_image("GroupBMap"));
  MaterialPaintLayer *masked = add_paint_layer("Masked", add_image("MaskedMap"));
  MaterialPaintLayer *mask_target = add_paint_layer("MaskTarget", add_image("MaskTargetMap"));
  MaterialPaintLayer *effect_owner = add_paint_layer("EffectOwner", add_image("EffectOwnerMap"));
  ASSERT_NE(bottom, nullptr);
  ASSERT_NE(middle, nullptr);
  ASSERT_NE(top, nullptr);
  ASSERT_NE(group_a, nullptr);
  ASSERT_NE(group_b, nullptr);
  ASSERT_NE(masked, nullptr);
  ASSERT_NE(mask_target, nullptr);
  ASSERT_NE(effect_owner, nullptr);

  MaterialPaintLayer *group_members[2] = {group_a, group_b};
  MaterialPaintLayer *folder = BKE_paint_layers_group(
      *ma, Span<MaterialPaintLayer *>(group_members, 2));
  ASSERT_NE(folder, nullptr);
  ASSERT_NE(BKE_paint_layers_mask_add(*ma, masked, 0.5f), nullptr);
  MaterialPaintLayer *effect = BKE_paint_layers_correction_add(*ma, effect_owner, "ExistingEffect");
  ASSERT_NE(effect, nullptr);
  Image *replacement_map = add_image("ReplacementMap");
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  ma->paint_layers_flag |= MA_PAINT_LAYERS_FROZEN;

  /* Every entry returns whether the mutation was accepted. A distinct return type is compared to
   * its own null/false inside its lambda, so the loop never hides what the call answers. */
  struct Mutation {
    const char *name;
    std::function<bool()> accepted;
  };
  std::vector<Mutation> mutations;

  mutations.push_back({"add", [&]() {
                         return BKE_paint_layers_add(
                                    *ma, "Frozen Add", nullptr, PaintLayerPlace::Above) !=
                                nullptr;
                       }});
  mutations.push_back({"remove", [&]() { return BKE_paint_layers_remove(*ma, middle); }});
  mutations.push_back({"move", [&]() {
                         return BKE_paint_layers_move(
                             *ma, top, bottom, PaintLayerPlace::Above);
                       }});
  mutations.push_back({"reorder", [&]() { return BKE_paint_layers_reorder(*ma, top, 0); }});
  mutations.push_back({"duplicate", [&]() {
                         return BKE_paint_layers_duplicate(*bmain, *ma, bottom) != nullptr;
                       }});
  mutations.push_back({"group", [&]() {
                         MaterialPaintLayer *members[2] = {group_a, group_b};
                         return BKE_paint_layers_group(
                                    *ma, Span<MaterialPaintLayer *>(members, 2)) != nullptr;
                       }});
  mutations.push_back({"ungroup", [&]() { return BKE_paint_layers_ungroup(*ma, folder); }});
  mutations.push_back({"set_source", [&]() {
                         return BKE_paint_layers_set_source(
                             *ma, bottom, MA_PAINT_LAYER_SOURCE_CONSTANT);
                       }});
  mutations.push_back({"channel_set_value", [&]() {
                         const float value[4] = {1.0f, 0.0f, 0.0f, 1.0f};
                         return BKE_paint_layers_channel_set_value(
                             *ma, bottom, PAINT_MATERIAL_CHANNEL_BASE_COLOR, value);
                       }});
  mutations.push_back({"channel_set_image", [&]() {
                         return BKE_paint_layers_channel_set_image(
                             *ma, top, PAINT_MATERIAL_CHANNEL_BASE_COLOR, replacement_map);
                       }});
  mutations.push_back({"channel_add", [&]() {
                         return BKE_paint_layers_channel_add(
                                    *ma, bottom, PAINT_MATERIAL_CHANNEL_ROUGHNESS) != nullptr;
                       }});
  mutations.push_back({"channel_remove", [&]() {
                         return BKE_paint_layers_channel_remove(
                             *ma, top, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
                       }});
  mutations.push_back({"mask_add", [&]() {
                         return BKE_paint_layers_mask_add(*ma, mask_target, 1.0f) != nullptr;
                       }});
  mutations.push_back({"mask_remove", [&]() {
                         return BKE_paint_layers_mask_remove(*ma, masked);
                       }});
  mutations.push_back({"effect_add", [&]() {
                         return BKE_paint_layers_correction_add(
                                    *ma, effect_owner, "NewEffect") != nullptr;
                       }});
  mutations.push_back({"effect_remove", [&]() {
                         return BKE_paint_layers_correction_remove(*ma, effect);
                       }});
  mutations.push_back({"bump_strength_set", [&]() {
                         return BKE_paint_layers_bump_strength_set(*ma, 0.5f);
                       }});
  mutations.push_back({"bump_distance_set", [&]() {
                         return BKE_paint_layers_bump_distance_set(*ma, 4.0f);
                       }});
  mutations.push_back({"normal_strength_set", [&]() {
                         return BKE_paint_layers_normal_strength_set(*ma, 0.5f);
                       }});
  mutations.push_back({"set_opacity", [&]() {
                         return BKE_paint_layers_set_opacity(*ma, bottom, 0.0f);
                       }});
  mutations.push_back({"set_enabled", [&]() {
                         return BKE_paint_layers_set_enabled(*ma, bottom, false);
                       }});
  mutations.push_back({"rename", [&]() {
                         return BKE_paint_layers_rename(*ma, bottom, "Renamed");
                       }});

  for (const Mutation &mutation : mutations) {
    EXPECT_FALSE(mutation.accepted()) << mutation.name << " must refuse on a frozen material";
  }

  /* The refused calls changed nothing: the rows are where they were, the folder is still a folder,
   * the masks and effects are still there, and the value mutations were not applied. */
  EXPECT_EQ(BKE_paint_layers_find(*ma, bottom->marker), bottom);
  EXPECT_EQ(BKE_paint_layers_find(*ma, middle->marker), middle);
  EXPECT_EQ(BKE_paint_layers_find(*ma, top->marker), top);
  EXPECT_TRUE(BKE_paint_layers_is_folder(*folder));
  EXPECT_EQ(BKE_paint_layers_owner_list(*ma, *group_a), BKE_paint_layers_owner_list(*ma, *group_b))
      << "the group was not folded a second time";
  EXPECT_NE(BKE_paint_layers_mask_base(*masked), nullptr);
  EXPECT_EQ(BKE_paint_layers_mask_base(*mask_target), nullptr);
  EXPECT_NE(BKE_paint_layers_correction_owner(*ma, *effect), nullptr);
  EXPECT_FLOAT_EQ(BKE_paint_layers_bump_strength(*ma), 1.0f)
      << "the response values are still the frozen ones";
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Snapshot validation, collection and size
 * \{ */

TEST_F(PaintLayersFrozenTest, validate_rejects_a_missing_channel_image)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  MaterialPaintLayerFrozen *frozen = make_frozen_snapshot();
  ASSERT_TRUE(BKE_paint_layers_frozen_validate(*ma));

  /* Drop the image of the one channel the stack wires: the snapshot would sample an empty map. */
  int channel = PAINT_MATERIAL_CHANNEL_BASE_COLOR;
  for (const int wired : paint_layers::paint_layers_wired_channels(*ma)) {
    if (wired != PAINT_MATERIAL_CHANNEL_CUSTOM && wired != PAINT_MATERIAL_CHANNEL_AO) {
      channel = wired;
      break;
    }
  }
  ASSERT_NE(frozen->channels[channel].image, nullptr);
  frozen->channels[channel].image = nullptr;
  EXPECT_FALSE(BKE_paint_layers_frozen_validate(*ma));
}

TEST_F(PaintLayersFrozenTest, validate_rejects_two_channels_aliasing_one_image)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  ASSERT_NE(add_paint_layer("Rough", add_image("RoughMap"), PAINT_MATERIAL_CHANNEL_ROUGHNESS),
            nullptr);
  MaterialPaintLayerFrozen *frozen = make_frozen_snapshot();
  ASSERT_TRUE(BKE_paint_layers_frozen_validate(*ma));

  Image *base_image = frozen->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].image;
  ASSERT_NE(base_image, nullptr);
  ASSERT_NE(frozen->channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].image, nullptr);
  /* A damaged file can name one image from two channels. Unfreeze frees the channel images, so an
   * alias would free the same ID twice. */
  frozen->channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].image = base_image;
  EXPECT_FALSE(BKE_paint_layers_frozen_validate(*ma));

  /* The clear path still has to survive such a snapshot: it frees the aliased ID exactly once. */
  BKE_paint_layers_frozen_clear(*bmain, *ma);
  EXPECT_EQ(ma->paint_layers_frozen, nullptr);
}

TEST_F(PaintLayersFrozenTest, validate_rejects_a_missing_tree)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  MaterialPaintLayerFrozen *frozen = make_frozen_snapshot();
  ASSERT_TRUE(BKE_paint_layers_frozen_validate(*ma));

  /* Without the generated tree the instance has nothing to point at. */
  frozen->tree = nullptr;
  EXPECT_FALSE(BKE_paint_layers_frozen_validate(*ma));
}

TEST_F(PaintLayersFrozenTest, validate_rejects_a_moved_stack_description)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  MaterialPaintLayerFrozen *frozen = make_frozen_snapshot();
  ASSERT_TRUE(BKE_paint_layers_frozen_validate(*ma));

  /* The snapshot names the description its pixels came from; a moved hash means the stack no
   * longer matches the image set. */
  frozen->stack_hash[0] ^= 1;
  EXPECT_FALSE(BKE_paint_layers_frozen_validate(*ma));
}

TEST_F(PaintLayersFrozenTest, validate_accepts_a_complete_shared_snapshot)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  ASSERT_NE(add_paint_layer("Rough", add_image("RoughMap"), PAINT_MATERIAL_CHANNEL_ROUGHNESS),
            nullptr);
  MaterialPaintLayerFrozen *frozen = make_frozen_snapshot();

  EXPECT_EQ(frozen->scope, 0);
  EXPECT_NE(frozen->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].image, nullptr);
  EXPECT_NE(frozen->channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].image, nullptr);
  /* Custom and AO are not wired by the live generator, so the snapshot does not carry them. */
  EXPECT_EQ(frozen->channels[PAINT_MATERIAL_CHANNEL_CUSTOM].image, nullptr);
  EXPECT_EQ(frozen->channels[PAINT_MATERIAL_CHANNEL_AO].image, nullptr);
  EXPECT_TRUE(BKE_paint_layers_frozen_validate(*ma));
}

TEST_F(PaintLayersFrozenTest, validate_checks_per_object_tile_blocks)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  MaterialPaintLayerFrozen *frozen = make_frozen_snapshot();

  /* A per-object snapshot names a UDIM block per object; the channel images have to carry it. */
  frozen->scope = 1;
  auto *record = MEM_new<MaterialPaintLayerFrozenObject>(__func__);
  record->tile[0] = 0;
  record->tile[1] = 0;
  record->object = add_material_object("FrozenBlockObject");
  BLI_addtail(&frozen->objects, record);

  /* The channel images the helper made are not tiled: their grid cannot hold a block. */
  EXPECT_FALSE(BKE_paint_layers_frozen_validate(*ma));

  for (MaterialPaintLayerFrozenChannel &channel : frozen->channels) {
    if (channel.image == nullptr) {
      continue;
    }
    /* Every image already owns tile 1001; the source decides whether the tile is a UDIM grid. */
    channel.image->source = IMA_SRC_TILED;
    BKE_image_add_tile(channel.image, 1001, nullptr);
  }
  /* The block origin is now in every image's grid. */
  EXPECT_TRUE(BKE_paint_layers_frozen_validate(*ma));

  /* A block the images do not hold is refused. */
  record->tile[0] = 1;
  EXPECT_FALSE(BKE_paint_layers_frozen_validate(*ma));
}

TEST_F(PaintLayersFrozenTest, after_load_clears_a_snapshot_with_a_missing_image)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  MaterialPaintLayerFrozen *frozen = make_frozen_snapshot();
  ASSERT_TRUE(BKE_paint_layers_frozen_validate(*ma));

  /* One channel image did not survive the save: the shader would sample an empty map. */
  frozen->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].image = nullptr;

  BKE_paint_layers_frozen_after_load(*ma);

  EXPECT_EQ(ma->paint_layers_frozen, nullptr) << "a snapshot that cannot render is released";
  EXPECT_FALSE(BKE_paint_layers_is_frozen(*ma));
  EXPECT_TRUE((ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN) != 0)
      << "the live stack is scheduled for its rebuild";
}

TEST_F(PaintLayersFrozenTest, after_load_keeps_a_valid_snapshot)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  MaterialPaintLayerFrozen *frozen = make_frozen_snapshot();
  Image *base_color_image = frozen->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].image;
  bNodeTree *frozen_tree = frozen->tree;
  ASSERT_NE(base_color_image, nullptr);
  ASSERT_NE(frozen_tree, nullptr);
  ASSERT_TRUE(BKE_paint_layers_frozen_validate(*ma));

  BKE_paint_layers_frozen_after_load(*ma);

  EXPECT_EQ(ma->paint_layers_frozen, frozen) << "a valid snapshot is not rebuilt or dropped";
  EXPECT_TRUE(BKE_paint_layers_is_frozen(*ma));
  EXPECT_EQ(frozen->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].image, base_color_image);
  EXPECT_EQ(frozen->tree, frozen_tree);
  EXPECT_TRUE(BKE_paint_layers_frozen_validate(*ma));
}

TEST_F(PaintLayersFrozenTest, a_cpu_snapshot_still_validates_and_loads)
{
  /* The synchronous freeze is the CPU backend the background scripts use. Its snapshot must be
   * accepted both by the render check and by the load-time repair, exactly like a shader one. */
  ASSERT_NE(add_paint_layer("Paint", add_solid_image("CpuReloadMap", 255, 0, 0)), nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  ASSERT_TRUE(BKE_paint_layers_freeze(*bmain, *ma, nullptr));

  MaterialPaintLayerFrozen *saved = ma->paint_layers_frozen;
  ASSERT_NE(saved, nullptr);
  ASSERT_TRUE(BKE_paint_layers_frozen_validate(*ma));

  BKE_paint_layers_frozen_after_load(*ma);

  EXPECT_EQ(ma->paint_layers_frozen, saved) << "a complete CPU snapshot survives a load";
  EXPECT_TRUE(BKE_paint_layers_is_frozen(*ma));
  EXPECT_TRUE(BKE_paint_layers_frozen_validate(*ma));

  ASSERT_TRUE(BKE_paint_layers_unfreeze(*bmain, *ma, nullptr));
}

TEST_F(PaintLayersFrozenTest, a_shader_snapshot_has_the_same_dna_and_validates)
{
  /* No GPU in this test: the bake's "landed" answer only gates the commit, and the snapshot the
   * commit builds is the same DNA a real bake would fill. So this exercises the shared path the
   * shader freeze ends on, not the pixels. It is an in-memory DNA test: no .blend is written, so
   * shader-snapshot file persistence rests on this shape plus the same commit path, and the
   * UI/GPU harness (`bl_paint_layers_frozen_shader.py`) is the only real shader freeze. */
  ASSERT_NE(add_paint_layer("Paint", add_solid_image("ShaderReloadMap", 255, 0, 0)), nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  PaintLayersFreezeState *state = BKE_paint_layers_freeze_state_create(
      *bmain, *ma, PaintLayersFreezeBackend::ShaderBake);
  if (state == nullptr) {
    ADD_FAILURE() << "the shader freeze state was not created";
    return;
  }
  /* The fixture's TearDown frees Main, not a live freeze state: a fatal assertion between create
   * and the explicit free would leak the state's runtime work/arrays, so own it until then. */
  struct FreezeStateGuard {
    PaintLayersFreezeState *state;
    ~FreezeStateGuard()
    {
      if (state != nullptr) {
        BKE_paint_layers_freeze_state_free(*state);
      }
    }
  } state_guard{state};

  ASSERT_TRUE(BKE_paint_layers_freeze_state_bake_pending(*state));
  const int baked_size = BKE_paint_layers_freeze_state_size(*state);
  ASSERT_GT(baked_size, 0);

  BKE_paint_layers_freeze_state_bake_finish(*state, true);
  ASSERT_TRUE(BKE_paint_layers_freeze_state_composites_done(*state));
  BKE_paint_layers_freeze_state_commit(*state);
  ASSERT_TRUE(BKE_paint_layers_freeze_state_succeeded(*state));
  BKE_paint_layers_freeze_state_free(*state);
  state_guard.state = nullptr;

  ASSERT_TRUE(BKE_paint_layers_is_frozen(*ma));
  MaterialPaintLayerFrozen *frozen = ma->paint_layers_frozen;
  ASSERT_NE(frozen, nullptr);
  ASSERT_NE(frozen->tree, nullptr);
  ASSERT_TRUE(BKE_paint_layers_frozen_validate(*ma));

  /* The shape a CPU snapshot of the same stack has to reproduce: shared scope, the bake's square
   * size, one image per wired channel and the same frozen-tree interface. */
  const int8_t shader_scope = frozen->scope;
  const int16_t shader_size = frozen->size;
  const int16_t shader_size_y = frozen->size_y;
  EXPECT_EQ(shader_scope, PAINT_LAYERS_FROZEN_SCOPE_SHARED);
  EXPECT_EQ(shader_size, baked_size);
  EXPECT_EQ(shader_size_y, baked_size);
  EXPECT_GT(BKE_paint_layers_frozen_size_bytes(*ma), 0);
  Vector<int> shader_channel_sizes;
  for (const MaterialPaintLayerFrozenChannel &channel : frozen->channels) {
    shader_channel_sizes.append(channel.image != nullptr ? channel.size : -1);
  }
  frozen->tree->ensure_interface_cache();
  Vector<std::string> shader_outputs;
  for (const bNodeTreeInterfaceSocket *socket : frozen->tree->interface_outputs()) {
    shader_outputs.append(socket->name != nullptr ? socket->name : "");
  }

  /* The shader snapshot goes through the same backend-agnostic load path. */
  BKE_paint_layers_frozen_after_load(*ma);
  EXPECT_TRUE(BKE_paint_layers_is_frozen(*ma));
  EXPECT_TRUE(BKE_paint_layers_frozen_validate(*ma));
  ASSERT_FALSE(shader_outputs.is_empty()) << "the frozen tree carries the channel outputs";

  /* A CPU composite of the very same stack has to leave the same snapshot shape. */
  ASSERT_TRUE(BKE_paint_layers_unfreeze(*bmain, *ma, nullptr));
  ASSERT_TRUE(BKE_paint_layers_freeze(*bmain, *ma, nullptr));
  MaterialPaintLayerFrozen *cpu = ma->paint_layers_frozen;
  ASSERT_NE(cpu, nullptr);
  ASSERT_NE(cpu->tree, nullptr);
  EXPECT_EQ(cpu->scope, shader_scope);
  EXPECT_EQ(cpu->size, shader_size);
  EXPECT_EQ(cpu->size_y, shader_size_y);
  EXPECT_TRUE(BKE_paint_layers_frozen_validate(*ma));
  for (const int channel : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
    const MaterialPaintLayerFrozenChannel &cpu_channel = cpu->channels[channel];
    const int cpu_channel_size = cpu_channel.image != nullptr ? cpu_channel.size : -1;
    EXPECT_EQ(cpu_channel_size, shader_channel_sizes[channel]) << "channel " << channel;
  }
  cpu->tree->ensure_interface_cache();
  const Span<bNodeTreeInterfaceSocket *> cpu_outputs = cpu->tree->interface_outputs();
  ASSERT_EQ(cpu_outputs.size(), shader_outputs.size());
  for (const int i : cpu_outputs.index_range()) {
    EXPECT_STREQ(cpu_outputs[i]->name, shader_outputs[i].c_str()) << "output " << i;
  }

  ASSERT_TRUE(BKE_paint_layers_unfreeze(*bmain, *ma, nullptr));
}

TEST_F(PaintLayersFrozenTest, after_load_drops_a_record_whose_object_is_gone)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  MaterialPaintLayerFrozen *frozen = make_frozen_snapshot();
  frozen->scope = PAINT_LAYERS_FROZEN_SCOPE_PER_OBJECT;
  /* Every block check reads the UDIM grid: the generated test images own tile 1001 already. */
  for (MaterialPaintLayerFrozenChannel &channel : frozen->channels) {
    if (channel.image != nullptr) {
      channel.image->source = IMA_SRC_TILED;
    }
  }

  Object *kept_object = add_material_object("KeptFrozenObject");
  Object *gone_object = add_material_object("GoneFrozenObject");
  Material *other_material = BKE_material_add(bmain, "OtherMaterial");
  Object *reassigned_object = add_material_object("ReassignedFrozenObject", other_material);

  auto *kept_record = MEM_new<MaterialPaintLayerFrozenObject>(__func__);
  kept_record->object = kept_object;
  BLI_addtail(&frozen->objects, kept_record);
  auto *gone_record = MEM_new<MaterialPaintLayerFrozenObject>(__func__);
  gone_record->object = gone_object;
  BLI_addtail(&frozen->objects, gone_record);
  auto *reassigned_record = MEM_new<MaterialPaintLayerFrozenObject>(__func__);
  reassigned_record->object = reassigned_object;
  BLI_addtail(&frozen->objects, reassigned_record);
  ASSERT_EQ(BLI_listbase_count(&frozen->objects), 3);
  ASSERT_TRUE(BKE_paint_layers_frozen_validate(*ma));

  /* What a load leaves behind: an object that was removed nulls its pointer, and an object that
   * was assigned another material keeps a pointer that no longer names this snapshot's material. */
  gone_record->object = nullptr;

  BKE_paint_layers_frozen_after_load(*ma);

  ASSERT_EQ(ma->paint_layers_frozen, frozen) << "the remaining records still render";
  EXPECT_TRUE(BKE_paint_layers_is_frozen(*ma));
  EXPECT_EQ(BLI_listbase_count(&frozen->objects), 1);
  EXPECT_EQ(static_cast<MaterialPaintLayerFrozenObject *>(frozen->objects.first)->object,
            kept_object);
  EXPECT_EQ(static_cast<MaterialPaintLayerFrozenObject *>(frozen->objects.first), kept_record);
  EXPECT_TRUE(BKE_paint_layers_frozen_validate(*ma));
}

TEST_F(PaintLayersFrozenTest, internal_images_collect_includes_frozen_maps)
{
  Image *row_map = add_image("RowMap");
  ASSERT_NE(add_paint_layer("Paint", row_map), nullptr);
  MaterialPaintLayerFrozen *frozen = make_frozen_snapshot();
  Image *frozen_map = frozen->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].image;
  ASSERT_NE(frozen_map, nullptr);
  ASSERT_NE(frozen_map, row_map);

  Set<const Image *> internal_images;
  BKE_paint_layers_internal_images_collect(*bmain, internal_images);
  EXPECT_TRUE(internal_images.contains(row_map));
  EXPECT_TRUE(internal_images.contains(frozen_map));

  /* Both are generated and unpainted: the pack embeds each once, and a second save finds nothing
   * left to do. */
  EXPECT_EQ(BKE_paint_layers_pack_maps(*bmain, false, nullptr), 2);
  EXPECT_EQ(BKE_paint_layers_pack_maps(*bmain, false, nullptr), 0);
}

TEST_F(PaintLayersFrozenTest, size_bytes_counts_channel_tiles)
{
  MaterialPaintLayerFrozen *frozen = BKE_paint_layers_frozen_ensure(*ma);
  frozen->size = 4;
  frozen->size_y = 4;
  /* The channel's own size is unset, so the snapshot's size stands in for it. */
  frozen->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].image = add_tiled_image("FrozenBase", 4, 2);
  frozen->channels[PAINT_MATERIAL_CHANNEL_METALLIC].image = add_tiled_image(
      "FrozenMetallic", 4, 1);
  /* A channel with no image contributes nothing. */

  /* Base Color and Metallic are the channels the estimate looks at: Base Color is a byte colour
   * channel and Metallic a float factor channel, so a Metallic tile takes four byte tiles' worth.
   * The estimate follows the tiles each image owns, not the number of object records. */
  const uint64_t one_tile = uint64_t(4) * 4 * 4;
  const uint64_t metallic_tile = one_tile * 4;
  EXPECT_EQ(BKE_paint_layers_frozen_size_bytes(*ma), one_tile * 2 + metallic_tile);

  /* Object records do not add bytes on their own: the per-object blocks are already tiles of the
   * channel images. */
  frozen->scope = PAINT_LAYERS_FROZEN_SCOPE_PER_OBJECT;
  auto *record = MEM_new<MaterialPaintLayerFrozenObject>(__func__);
  BLI_addtail(&frozen->objects, record);
  EXPECT_EQ(BKE_paint_layers_frozen_size_bytes(*ma), one_tile * 2 + metallic_tile);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Object dependence of the stack
 * \{ */

TEST_F(PaintLayersFrozenTest, uv_stack_is_not_object_dependent)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  EXPECT_FALSE(BKE_paint_layers_stack_object_dependent(*ma));
}

TEST_F(PaintLayersFrozenTest, projected_row_is_object_dependent)
{
  /* A Fill reading a map is the one row shape that supports a projection. */
  MaterialPaintLayer *fill = BKE_paint_layers_add(*ma, "Fill", nullptr, PaintLayerPlace::Above);
  ASSERT_NE(fill, nullptr);
  ASSERT_TRUE(BKE_paint_layers_set_source(*ma, fill, MA_PAINT_LAYER_SOURCE_CONSTANT));
  add_channel(*fill, PAINT_MATERIAL_CHANNEL_BASE_COLOR, add_image("FillMap"));
  ASSERT_TRUE(BKE_paint_layers_projection_supported(*ma, *fill));
  ASSERT_TRUE(
      BKE_paint_layers_projection_set_space(*ma, fill, MA_PAINT_LAYER_MAPPING_SPACE_PLANAR));
  ASSERT_TRUE(BKE_paint_layers_projection_applies(*ma, *fill));

  EXPECT_TRUE(BKE_paint_layers_stack_object_dependent(*ma));

  /* The same stack with the projection switched off reads every object the same way. */
  ASSERT_TRUE(BKE_paint_layers_projection_set_space(*ma, fill, MA_PAINT_LAYER_MAPPING_SPACE_UV));
  ASSERT_FALSE(BKE_paint_layers_projection_applies(*ma, *fill));
  EXPECT_FALSE(BKE_paint_layers_stack_object_dependent(*ma));
}

TEST_F(PaintLayersFrozenTest, mesh_map_row_is_object_dependent)
{
  MaterialPaintLayer *row = add_paint_layer("Mesh Map", add_image("MeshMap"));
  ASSERT_NE(row, nullptr);
  row->source = MA_PAINT_LAYER_SOURCE_MESH_MAP;
  row->mesh_map_type = MA_MESH_MAP_AO;
  EXPECT_TRUE(BKE_paint_layers_stack_object_dependent(*ma));

  /* A painted row reads its own map at the UV, whatever object it is shaded on. */
  row->source = MA_PAINT_LAYER_SOURCE_IMAGE;
  EXPECT_FALSE(BKE_paint_layers_stack_object_dependent(*ma));
}

TEST_F(PaintLayersFrozenTest, source_graph_with_texcoord_is_object_dependent)
{
  /* The stack alone is a plain UV row: no dependence before the graph feeds it. */
  MaterialPaintLayer *first_row = add_paint_layer("Paint", add_image("PaintMap"));
  (void)first_row;
  ASSERT_NE(first_row, nullptr);
  ASSERT_FALSE(BKE_paint_layers_stack_object_dependent(*ma));

  bNodeTree &tree = *ma->nodetree;
  bNode *principled = principled_with_output_add(tree);
  bNode *texcoord = bke::node_add_static_node(nullptr, tree, SH_NODE_TEX_COORD);
  ASSERT_NE(principled, nullptr);
  ASSERT_NE(texcoord, nullptr);
  bNodeSocket *base_color = bke::node_find_socket(*principled, SOCK_IN, "Base Color"_ustr);
  bNodeSocket *from = bke::node_find_socket(*texcoord, SOCK_OUT, "UV"_ustr);
  ASSERT_NE(base_color, nullptr);
  ASSERT_NE(from, nullptr);
  bke::node_add_link(tree, *texcoord, *from, *principled, *base_color);

  ASSERT_TRUE(
      BKE_paint_layers_channel_set_mask_set(*ma, uint32_t(1) << PAINT_MATERIAL_CHANNEL_BASE_COLOR));
  BKE_paint_layers_source_graph_set(*ma, true);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  ASSERT_TRUE(BKE_paint_layers_source_graph_object_dependent(*ma));

  EXPECT_TRUE(BKE_paint_layers_stack_object_dependent(*ma));

  /* A graph that feeds the same channel from a plain image is not object-dependent. */
  Material *plain = BKE_material_add(bmain, "Plain");
  plain->paint_layers_flag |= MA_PAINT_LAYERED;
  bNodeTree &plain_tree = *plain->nodetree;
  bNode *plain_principled = principled_with_output_add(plain_tree);
  bNode *image = bke::node_add_static_node(nullptr, plain_tree, SH_NODE_TEX_IMAGE);
  ASSERT_NE(plain_principled, nullptr);
  ASSERT_NE(image, nullptr);
  bNodeSocket *image_color = bke::node_find_socket(*image, SOCK_OUT, "Color"_ustr);
  bNodeSocket *plain_base = bke::node_find_socket(
      *plain_principled, SOCK_IN, "Base Color"_ustr);
  ASSERT_NE(image_color, nullptr);
  ASSERT_NE(plain_base, nullptr);
  bke::node_add_link(plain_tree, *image, *image_color, *plain_principled, *plain_base);
  ASSERT_TRUE(BKE_paint_layers_channel_set_mask_set(
      *plain, uint32_t(1) << PAINT_MATERIAL_CHANNEL_BASE_COLOR));
  BKE_paint_layers_source_graph_set(*plain, true);
  MaterialPaintLayer *plain_row = BKE_paint_layers_add(
      *plain, "Paint", nullptr, PaintLayerPlace::Above);
  ASSERT_NE(plain_row, nullptr);
  /* The fixture's add_channel is bound to the test's material; this row belongs to `plain`. */
  ASSERT_NE(BKE_paint_layers_channel_add(*plain, plain_row, PAINT_MATERIAL_CHANNEL_BASE_COLOR),
            nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *plain, plain_row, PAINT_MATERIAL_CHANNEL_BASE_COLOR, add_image("PlainMap")));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *plain));
  ASSERT_FALSE(BKE_paint_layers_source_graph_object_dependent(*plain));
  EXPECT_FALSE(BKE_paint_layers_stack_object_dependent(*plain));
}

TEST_F(PaintLayersFrozenTest, canvas_material_row_is_object_dependent)
{
  Material *source = BKE_material_add(bmain, "CanvasSource");
  PaintLayerAddParams params;
  params.kind = PaintLayerAddKind::Material;
  params.source = source;
  MaterialPaintLayer *row = BKE_paint_layers_add_with_policy(*ma, params);
  ASSERT_NE(row, nullptr);

  /* A full-scope Live row shows the source graph at the row's UV. */
  ASSERT_FALSE(BKE_paint_layers_material_row_reads_render(*row));
  EXPECT_FALSE(BKE_paint_layers_stack_object_dependent(*ma));

  /* A Canvas row renders the source through the object's surface. */
  row->material_canvas_mode = MA_PAINT_LAYER_CANVAS_MODE_CANVAS;
  ASSERT_TRUE(BKE_paint_layers_material_row_is_canvas(*row));
  ASSERT_TRUE(BKE_paint_layers_material_row_reads_render(*row));
  EXPECT_TRUE(BKE_paint_layers_stack_object_dependent(*ma));

  row->material_canvas_mode = MA_PAINT_LAYER_CANVAS_MODE_LIVE;
  EXPECT_FALSE(BKE_paint_layers_stack_object_dependent(*ma));
}

TEST_F(PaintLayersFrozenTest, material_rows_need_maps_ignores_a_live_row)
{
  /* The fixture's set is narrowed to Base Color so the render checks only that channel. */
  ASSERT_TRUE(BKE_paint_layers_channel_set_mask_set(
      *ma, uint32_t(1) << PAINT_MATERIAL_CHANNEL_BASE_COLOR));
  Material *source = add_material_source("LiveSource");
  MaterialPaintLayer *row = add_material_row(*source, false);
  ASSERT_NE(row, nullptr);
  ASSERT_FALSE(BKE_paint_layers_material_row_reads_render(*row));
  ASSERT_TRUE(BKE_paint_layers_material_row_needs_render(*ma, *row));

  /* With no rendered map the CPU composite is not ready, but the shader bake evaluates the live
   * row's source graph itself and must not wait for one. */
  ASSERT_FALSE(BKE_paint_layers_frozen_material_rows_ready(*ma));
  EXPECT_FALSE(BKE_paint_layers_frozen_material_rows_need_maps(*ma));
}

TEST_F(PaintLayersFrozenTest, material_rows_need_maps_waits_for_a_canvas_row)
{
  ASSERT_TRUE(BKE_paint_layers_channel_set_mask_set(
      *ma, uint32_t(1) << PAINT_MATERIAL_CHANNEL_BASE_COLOR));
  Material *source = add_material_source("CanvasSource");
  MaterialPaintLayer *row = add_material_row(*source, true);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(BKE_paint_layers_material_row_reads_render(*row));

  /* A Canvas row lays its rendered map, so a freeze that evaluates the shader has to wait for it
   * just like the CPU composite does. */
  EXPECT_TRUE(BKE_paint_layers_frozen_material_rows_need_maps(*ma));
  EXPECT_FALSE(BKE_paint_layers_frozen_material_rows_ready(*ma));

  /* Once the render lands, the row's map is current and neither backend waits. */
  render_material_row_map(*row);
  EXPECT_FALSE(BKE_paint_layers_frozen_material_rows_need_maps(*ma));
  EXPECT_TRUE(BKE_paint_layers_frozen_material_rows_ready(*ma));
}

TEST_F(PaintLayersFrozenTest, live_row_without_maps_still_prepares_the_shader_bake)
{
  /* The Task 9 split: a Live Material row reads no rendered map for the shader bake but the CPU
   * composite does. This is the backend-level counterpart of the predicate tests above, so a
   * regression that made the shader preparation wait for the missing map (or the CPU one stop
   * waiting) fails here too. */
  ASSERT_TRUE(BKE_paint_layers_channel_set_mask_set(
      *ma, uint32_t(1) << PAINT_MATERIAL_CHANNEL_BASE_COLOR));
  Material *source = add_material_source("ShaderLiveSource");
  MaterialPaintLayer *row = add_material_row(*source, false);
  ASSERT_NE(row, nullptr);
  ASSERT_FALSE(BKE_paint_layers_material_row_reads_render(*row));
  ASSERT_TRUE(BKE_paint_layers_material_row_needs_render(*ma, *row));
  ASSERT_FALSE(BKE_paint_layers_frozen_material_rows_ready(*ma));
  ASSERT_FALSE(BKE_paint_layers_frozen_material_rows_need_maps(*ma));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  PaintLayersFreezeState *shader_state = BKE_paint_layers_freeze_state_create(
      *bmain, *ma, PaintLayersFreezeBackend::ShaderBake);
  ASSERT_NE(shader_state, nullptr);
  EXPECT_FALSE(BKE_paint_layers_freeze_state_finished(*shader_state))
      << "the shader bake evaluates the Live row's source graph itself";
  EXPECT_TRUE(BKE_paint_layers_freeze_state_bake_pending(*shader_state));
  BKE_paint_layers_freeze_state_abort(*shader_state);
  BKE_paint_layers_freeze_state_free(*shader_state);

  PaintLayersFreezeState *cpu_state = BKE_paint_layers_freeze_state_create(
      *bmain, *ma, PaintLayersFreezeBackend::CpuComposite);
  ASSERT_NE(cpu_state, nullptr);
  EXPECT_TRUE(BKE_paint_layers_freeze_state_finished(*cpu_state))
      << "the CPU composite reads the Live row's rendered map";
  EXPECT_FALSE(BKE_paint_layers_freeze_state_succeeded(*cpu_state));
  EXPECT_FALSE(BKE_paint_layers_freeze_state_bake_pending(*cpu_state));
  BKE_paint_layers_freeze_state_abort(*cpu_state);
  BKE_paint_layers_freeze_state_free(*cpu_state);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Frozen tree builder
 * \{ */

namespace {

/** The number of channels of \a ma the live generator wires into the Principled. */
int wired_result_count(const Material &ma)
{
  int count = 0;
  for (const int channel : paint_layers::paint_layers_wired_channels(ma)) {
    if (channel == PAINT_MATERIAL_CHANNEL_CUSTOM || channel == PAINT_MATERIAL_CHANNEL_AO) {
      continue;
    }
    count++;
  }
  return count;
}

}  // namespace

TEST_F(PaintLayersFrozenTest, frozen_tree_has_one_image_node_per_wired_channel)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  ASSERT_NE(add_paint_layer("Rough", add_image("RoughMap"), PAINT_MATERIAL_CHANNEL_ROUGHNESS),
            nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  ASSERT_NE(ma->paint_layers_tree, nullptr);
  MaterialPaintLayerFrozen *frozen = make_frozen_snapshot();

  bNodeTree *tree = BKE_paint_layers_frozen_tree_build(*bmain, *ma, *frozen);
  ASSERT_NE(tree, nullptr);

  const int expected = wired_result_count(*ma);
  ASSERT_EQ(expected, 2) << "Base Color and Roughness are the two wired channels here";
  EXPECT_EQ(count_type(*tree, SH_NODE_TEX_IMAGE), expected);

  /* No row, blend, mask or filter node: the snapshot is sampled directly, not mixed under a stack.
   * A group node would be the row wrapper the live root uses, so none may be present either. */
  EXPECT_EQ(count_type(*tree, SH_NODE_MIX), 0);
  EXPECT_EQ(count_type(*tree, SH_NODE_MIX_SHADER), 0);
  EXPECT_EQ(count_type(*tree, SH_NODE_RGBTOBW), 0);
  EXPECT_EQ(count_type(*tree, SH_NODE_MATH), 0);
  int group_nodes = 0;
  bNode *group_output = nullptr;
  for (bNode &node : tree->nodes) {
    if (node.is_group()) {
      group_nodes++;
    }
    if (node.is_group_output()) {
      group_output = &node;
    }
  }
  EXPECT_EQ(group_nodes, 0);
  ASSERT_NE(group_output, nullptr);

  tree->ensure_topology_cache();
  Set<const Image *> sampled;
  for (bNode &node : tree->nodes) {
    if (node.type_legacy != SH_NODE_TEX_IMAGE) {
      continue;
    }
    /* Each image node samples one snapshot channel image, and its Color (which carries the channel
     * alpha in the fourth component) reaches exactly one Group Output socket: a node without that
     * link would be dead, and would point at a wrong socket identifier. */
    ASSERT_NE(node.id, nullptr);
    sampled.add(reinterpret_cast<const Image *>(node.id));
    bNodeSocket *color = bke::node_find_socket(node, SOCK_OUT, "Color"_ustr);
    ASSERT_NE(color, nullptr);
    ASSERT_EQ(color->directly_linked_links().size(), 1);
    const bNodeLink *link = color->directly_linked_links().first();
    ASSERT_NE(link, nullptr);
    EXPECT_EQ(link->tonode, group_output);
  }
  EXPECT_EQ(sampled.size(), expected);

  /* Every wired channel is exposed by its own image, once. */
  for (const int channel : paint_layers::paint_layers_wired_channels(*ma)) {
    if (channel == PAINT_MATERIAL_CHANNEL_CUSTOM || channel == PAINT_MATERIAL_CHANNEL_AO) {
      continue;
    }
    Image *image = frozen->channels[channel].image;
    ASSERT_NE(image, nullptr);
    EXPECT_TRUE(sampled.contains(image));
  }

  /* Every wired `Result <channel>` output is fed; only `Result Mask` stays unlinked. */
  int linked_outputs = 0;
  for (const bNodeSocket &socket : group_output->inputs) {
    linked_outputs += socket.directly_linked_links().size() == 1 ? 1 : 0;
  }
  EXPECT_EQ(linked_outputs, expected);
}

TEST_F(PaintLayersFrozenTest, frozen_tree_interface_matches_the_live_tree)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  ASSERT_NE(add_paint_layer("Rough", add_image("RoughMap"), PAINT_MATERIAL_CHANNEL_ROUGHNESS),
            nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  ASSERT_NE(ma->paint_layers_tree, nullptr);
  MaterialPaintLayerFrozen *frozen = make_frozen_snapshot();

  bNodeTree *tree = BKE_paint_layers_frozen_tree_build(*bmain, *ma, *frozen);
  ASSERT_NE(tree, nullptr);

  bNodeTree &live = *ma->paint_layers_tree;
  const bNodeTree &frozen_tree = *tree;
  live.ensure_interface_cache();
  frozen_tree.ensure_interface_cache();

  const auto compare = [](const Span<const bNodeTreeInterfaceSocket *> live_sockets,
                          const Span<const bNodeTreeInterfaceSocket *> frozen_sockets) {
    ASSERT_EQ(live_sockets.size(), frozen_sockets.size());
    for (const int i : live_sockets.index_range()) {
      const bNodeTreeInterfaceSocket &live_socket = *live_sockets[i];
      const bNodeTreeInterfaceSocket &frozen_socket = *frozen_sockets[i];
      ASSERT_NE(live_socket.name, nullptr);
      ASSERT_NE(live_socket.identifier, nullptr);
      ASSERT_NE(frozen_socket.name, nullptr);
      ASSERT_NE(frozen_socket.identifier, nullptr);
      EXPECT_STREQ(frozen_socket.name, live_socket.name);
      /* The identifier is what the instance swap links by; a changed one would silently drop the
       * Principled or a source-graph feed. */
      EXPECT_STREQ(frozen_socket.identifier, live_socket.identifier);
      EXPECT_STREQ(frozen_socket.socket_type, live_socket.socket_type);
    }
  };
  compare(live.interface_inputs(), frozen_tree.interface_inputs());
  compare(live.interface_outputs(), frozen_tree.interface_outputs());

  /* The mask output travels with the interface even though the frozen body has nothing to feed it. */
  EXPECT_TRUE(interface_has_socket(*tree, "Result Mask", true));
  EXPECT_TRUE(interface_has_socket(*tree, "Result Base Color", true));
  EXPECT_TRUE(interface_has_socket(*tree, "Result Roughness", true));
}

TEST_F(PaintLayersFrozenTest, shared_frozen_tree_has_no_tile_shift_nodes)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  ASSERT_NE(ma->paint_layers_tree, nullptr);
  MaterialPaintLayerFrozen *frozen = make_frozen_snapshot();
  ASSERT_EQ(frozen->scope, 0) << "the fixture's snapshot is the shared one";

  bNodeTree *tree = BKE_paint_layers_frozen_tree_build(*bmain, *ma, *frozen);
  ASSERT_NE(tree, nullptr);

  /* The per-object tile shift is a pair of Attribute nodes, a Coordinate node and Vector math; a
   * shared snapshot samples the active UV, so none of them may appear. */
  EXPECT_EQ(count_type(*tree, SH_NODE_ATTRIBUTE), 0);
  EXPECT_EQ(count_type(*tree, SH_NODE_TEX_COORD), 0);
  EXPECT_EQ(count_type(*tree, SH_NODE_SEPXYZ), 0);
  EXPECT_EQ(count_type(*tree, SH_NODE_COMBXYZ), 0);
  EXPECT_EQ(count_type(*tree, SH_NODE_MATH), 0);

  tree->ensure_topology_cache();
  int images = 0;
  for (bNode &node : tree->nodes) {
    if (node.type_legacy != SH_NODE_TEX_IMAGE) {
      continue;
    }
    images++;
    bNodeSocket *vector = bke::node_find_socket(node, SOCK_IN, "Vector"_ustr);
    ASSERT_NE(vector, nullptr);
    EXPECT_EQ(vector->directly_linked_links().size(), 0)
        << "an open Vector samples the active UV in shared scope";
  }
  EXPECT_EQ(images, 1);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Freeze and unfreeze pipeline
 * \{ */

TEST_F(PaintLayersFrozenTest, freeze_sets_the_flag_and_points_the_instance_at_the_frozen_tree)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  ASSERT_NE(ma->paint_layers_tree, nullptr);
  bNode *instance = paint_layers::instance_find(*ma, ma->paint_layers_owner_uid);
  ASSERT_NE(instance, nullptr);
  ASSERT_EQ(instance->id, &ma->paint_layers_tree->id);

  ASSERT_TRUE(BKE_paint_layers_freeze(*bmain, *ma, nullptr));

  EXPECT_TRUE(BKE_paint_layers_is_frozen(*ma));
  MaterialPaintLayerFrozen *frozen = ma->paint_layers_frozen;
  ASSERT_NE(frozen, nullptr);
  ASSERT_NE(frozen->tree, nullptr);
  EXPECT_EQ(instance->id, &frozen->tree->id);
  EXPECT_EQ(frozen->scope, 0) << "the shared snapshot is the one this pipeline makes";
  EXPECT_EQ(frozen->size, 8) << "the row's own map is the stack size here";
  EXPECT_EQ(frozen->size_y, 8);

  for (const int channel : paint_layers::paint_layers_wired_channels(*ma)) {
    if (channel == PAINT_MATERIAL_CHANNEL_CUSTOM || channel == PAINT_MATERIAL_CHANNEL_AO) {
      continue;
    }
    ASSERT_NE(frozen->channels[channel].image, nullptr) << "every wired channel was written";
    EXPECT_EQ(frozen->channels[channel].size, 8);
    EXPECT_EQ(frozen->channels[channel].size_y, 8);
  }
  /* The snapshot is complete enough to render from, which is what unfreeze/load validation asks. */
  EXPECT_TRUE(BKE_paint_layers_frozen_validate(*ma));
}

TEST_F(PaintLayersFrozenTest, freeze_disarms_the_alpha_checker_and_frozen_refuses_it)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  BKE_paint_layers_alpha_checker_set(bmain, *ma, true);
  ASSERT_TRUE(BKE_paint_layers_alpha_checker_get(*ma));

  ASSERT_TRUE(BKE_paint_layers_freeze(*bmain, *ma, nullptr));
  EXPECT_FALSE(BKE_paint_layers_alpha_checker_get(*ma))
      << "the snapshot must not contain the painting aid";

  /* Sculpt Mode arms the checker on entry; a frozen material must ignore it. */
  BKE_paint_layers_alpha_checker_set(bmain, *ma, true);
  EXPECT_FALSE(BKE_paint_layers_alpha_checker_get(*ma));

  ASSERT_TRUE(BKE_paint_layers_unfreeze(*bmain, *ma, nullptr));
  EXPECT_FALSE(BKE_paint_layers_alpha_checker_get(*ma))
      << "no object of the test is in Sculpt Mode, so nothing re-arms it";
}

TEST_F(PaintLayersFrozenTest, unfreeze_rearms_the_alpha_checker_for_a_sculpt_object)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  Object *object = add_material_object("SculptCheckerUser");
  ASSERT_NE(object, nullptr);
  object->mode |= OB_MODE_SCULPT;
  BKE_paint_layers_alpha_checker_set(bmain, *ma, true);
  ASSERT_TRUE(BKE_paint_layers_alpha_checker_get(*ma));

  ASSERT_TRUE(BKE_paint_layers_freeze(*bmain, *ma, nullptr));
  EXPECT_FALSE(BKE_paint_layers_alpha_checker_get(*ma));
  ASSERT_TRUE(BKE_paint_layers_unfreeze(*bmain, *ma, nullptr));
  EXPECT_TRUE(BKE_paint_layers_alpha_checker_get(*ma))
      << "the live stack returns to an object still painting";
}

TEST_F(PaintLayersFrozenTest, unfreeze_restores_the_live_tree_and_clears_the_snapshot)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  bNodeTree *live_tree = ma->paint_layers_tree;
  ASSERT_NE(live_tree, nullptr);
  ASSERT_TRUE(BKE_paint_layers_freeze(*bmain, *ma, nullptr));
  bNode *instance = paint_layers::instance_find(*ma, ma->paint_layers_owner_uid);
  ASSERT_NE(instance, nullptr);
  MaterialPaintLayerFrozen *snapshot = ma->paint_layers_frozen;
  ASSERT_NE(snapshot, nullptr);
  bNodeTree *frozen_tree = snapshot->tree;
  ASSERT_NE(frozen_tree, nullptr);
  ASSERT_EQ(instance->id, &frozen_tree->id);

  ASSERT_TRUE(BKE_paint_layers_unfreeze(*bmain, *ma, nullptr));

  EXPECT_FALSE(BKE_paint_layers_is_frozen(*ma));
  EXPECT_EQ(ma->paint_layers_frozen, nullptr);
  ASSERT_NE(ma->paint_layers_tree, nullptr);
  EXPECT_EQ(ma->paint_layers_tree, live_tree) << "unfreeze points back at the live tree";
  EXPECT_EQ(instance->id, &live_tree->id);
  EXPECT_NE(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0)
      << "the live stack is rebuilt on the next regeneration point";
}

TEST_F(PaintLayersFrozenTest, regenerate_while_frozen_keeps_the_frozen_instance)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  bNodeTree *live_tree = ma->paint_layers_tree;
  ASSERT_NE(live_tree, nullptr);
  ASSERT_TRUE(BKE_paint_layers_freeze(*bmain, *ma, nullptr));
  bNode *instance = paint_layers::instance_find(*ma, ma->paint_layers_owner_uid);
  ASSERT_NE(instance, nullptr);
  MaterialPaintLayerFrozen *snapshot = ma->paint_layers_frozen;
  ASSERT_NE(snapshot, nullptr);
  bNodeTree *frozen_tree = snapshot->tree;
  ASSERT_NE(frozen_tree, nullptr);

  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  EXPECT_TRUE(BKE_paint_layers_is_frozen(*ma));
  EXPECT_EQ(ma->paint_layers_frozen, snapshot) << "the snapshot itself is untouched";
  EXPECT_EQ(ma->paint_layers_tree, live_tree) << "the live tree is not rebuilt while frozen";
  EXPECT_EQ(instance->id, &frozen_tree->id)
      << "regeneration must not repoint the instance away from the snapshot";
}

TEST_F(PaintLayersFrozenTest, freeze_refuses_a_material_without_principled)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  ChannelUnavailableReason reason = ChannelUnavailableReason::None;
  const bNode *principled = BKE_paint_material_principled_find(*ma, reason);
  ASSERT_NE(principled, nullptr);
  bke::node_remove_node(bmain, *ma->nodetree, *const_cast<bNode *>(principled), true);
  ASSERT_EQ(BKE_paint_material_principled_find(*ma, reason), nullptr);

  EXPECT_FALSE(BKE_paint_layers_freeze(*bmain, *ma, nullptr));

  EXPECT_FALSE(BKE_paint_layers_is_frozen(*ma));
  EXPECT_EQ(ma->paint_layers_frozen, nullptr) << "a refused freeze leaves no snapshot behind";
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Per-object scope, tile properties and pending objects
 * \{ */

TEST_F(PaintLayersFrozenTest, objects_collect_finds_every_referencing_object)
{
  Material *other = BKE_material_add(bmain, "Other");
  Object *first = add_material_object("FrozenCollectA");
  Object *second = add_material_object("FrozenCollectB");
  Object *foreign = add_material_object("FrozenCollectOther", other);
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);
  ASSERT_NE(foreign, nullptr);

  Vector<Object *> found;
  BKE_paint_layers_frozen_objects_collect(*bmain, *ma, found);

  EXPECT_EQ(found.size(), 2);
  EXPECT_TRUE(found.contains(first));
  EXPECT_TRUE(found.contains(second));
  EXPECT_FALSE(found.contains(foreign)) << "an object without a slot naming the material is out";
}

TEST_F(PaintLayersFrozenTest, per_object_freeze_writes_a_distinct_tile_property_per_object)
{
  MaterialPaintLayer *row = add_paint_layer("Paint", add_image("PaintMap"));
  ASSERT_NE(row, nullptr);
  Object *first = add_material_object("FrozenTileA");
  Object *second = add_material_object("FrozenTileB");
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);
  /* A per-object mask record makes the stack object-dependent even though its rows are UV-only. */
  ASSERT_TRUE(BKE_paint_layer_object_mask_visible_set(*bmain, *second, *ma, *row, false));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  ASSERT_TRUE(BKE_paint_layers_freeze(*bmain, *ma, nullptr));

  MaterialPaintLayerFrozen *frozen = ma->paint_layers_frozen;
  ASSERT_NE(frozen, nullptr);
  EXPECT_EQ(frozen->scope, PAINT_LAYERS_FROZEN_SCOPE_PER_OBJECT);
  ASSERT_EQ(BLI_listbase_count(&frozen->objects), 2);

  const std::string path = BKE_paint_layers_frozen_tile_attribute_path(*ma);
  const std::string row_path = BKE_paint_layers_frozen_tile_row_attribute_path(*ma);
  IDProperty *first_property = object_property(*first, path.c_str());
  IDProperty *second_property = object_property(*second, path.c_str());
  ASSERT_NE(first_property, nullptr) << "every collected object carries the frozen shift";
  ASSERT_NE(second_property, nullptr);
  EXPECT_EQ(first_property->type, IDP_INT);
  EXPECT_EQ(second_property->type, IDP_INT);
  /* The two objects sit in different blocks, so their column shifts differ. */
  EXPECT_NE(IDP_int_get(first_property), IDP_int_get(second_property));
  EXPECT_NE(object_property(*first, row_path.c_str()), nullptr);

  /* The snapshot records only real object pointers, one per placed object. */
  Set<const Object *> recorded;
  for (const MaterialPaintLayerFrozenObject &record : frozen->objects) {
    ASSERT_NE(record.object, nullptr);
    recorded.add(record.object);
  }
  EXPECT_TRUE(recorded.contains(first));
  EXPECT_TRUE(recorded.contains(second));
  EXPECT_TRUE(BKE_paint_layers_frozen_validate(*ma));
}

TEST_F(PaintLayersFrozenTest, freeze_refuses_linked_and_override_materials)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  Library *library = BKE_id_new<Library>(bmain, "FrozenTestLibrary");
  ASSERT_NE(library, nullptr);
  ma->id.lib = library;
  ma->id.tag |= ID_TAG_EXTERN;
  EXPECT_FALSE(BKE_paint_layers_freeze(*bmain, *ma, nullptr));
  EXPECT_FALSE(BKE_paint_layers_is_frozen(*ma));
  EXPECT_EQ(ma->paint_layers_frozen, nullptr);

  /* A virtual override is not editable either, even without a library pointer. */
  ma->id.lib = nullptr;
  ma->id.tag &= ~ID_TAG_EXTERN;
  ma->id.flag |= ID_FLAG_EMBEDDED_DATA_LIB_OVERRIDE;
  EXPECT_FALSE(BKE_paint_layers_freeze(*bmain, *ma, nullptr));
  EXPECT_FALSE(BKE_paint_layers_is_frozen(*ma));
  EXPECT_EQ(ma->paint_layers_frozen, nullptr);
}

TEST_F(PaintLayersFrozenTest, per_object_snapshot_round_trips_through_a_blend)
{
  MaterialPaintLayer *row = add_paint_layer("Paint", add_image("PaintMap"));
  ASSERT_NE(row, nullptr);
  Object *first = add_material_object("FrozenRoundTripA");
  Object *second = add_material_object("FrozenRoundTripB");
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);
  ASSERT_TRUE(BKE_paint_layer_object_mask_visible_set(*bmain, *second, *ma, *row, false));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  ASSERT_TRUE(BKE_paint_layers_freeze(*bmain, *ma, nullptr));

  MaterialPaintLayerFrozen *frozen = ma->paint_layers_frozen;
  ASSERT_NE(frozen, nullptr);
  ASSERT_EQ(frozen->scope, PAINT_LAYERS_FROZEN_SCOPE_PER_OBJECT);
  ASSERT_EQ(BLI_listbase_count(&frozen->objects), 2);

  const std::string tile_path = BKE_paint_layers_frozen_tile_attribute_path(*ma);
  IDProperty *first_shift_before = object_property(*first, tile_path.c_str());
  IDProperty *second_shift_before = object_property(*second, tile_path.c_str());
  ASSERT_NE(first_shift_before, nullptr);
  ASSERT_NE(second_shift_before, nullptr);
  const int first_shift = IDP_int_get(first_shift_before);
  const int second_shift = IDP_int_get(second_shift_before);
  const std::string material_name = ma->id.name;
  const std::string first_name = first->id.name;
  const std::string second_name = second->id.name;
  /* Unlinked fixture objects have no users; the file writer would drop them, and the snapshot's
   * per-object records with them. */
  id_fake_user_set(&first->id);
  id_fake_user_set(&second->id);
  /* The freeze lock is runtime-only: a file must not bring it back. */
  ma->paint_layers_flag |= MA_PAINT_LAYERS_FREEZING;

  char filepath[FILE_MAX];
  BLI_path_join(filepath,
                sizeof(filepath),
                BKE_tempdir_session(),
                "paint_layers_frozen_round_trip.blend");
  BlendFileWriteParams write_params{};
  ASSERT_TRUE(BLO_write_file(bmain, filepath, 0, &write_params, nullptr));

  BlendFileReadReport read_report{};
  BlendFileData *bfd = BLO_read_from_file(filepath, BLO_READ_SKIP_NONE, &read_report);
  ASSERT_NE(bfd, nullptr);

  Material *reloaded = nullptr;
  for (Material &candidate : bfd->main->materials) {
    if (STREQ(candidate.id.name, material_name.c_str())) {
      reloaded = &candidate;
      break;
    }
  }
  Object *reloaded_first = nullptr;
  Object *reloaded_second = nullptr;
  for (Object &candidate : bfd->main->objects) {
    if (STREQ(candidate.id.name, first_name.c_str())) {
      reloaded_first = &candidate;
    }
    else if (STREQ(candidate.id.name, second_name.c_str())) {
      reloaded_second = &candidate;
    }
  }
  ASSERT_NE(reloaded, nullptr);
  ASSERT_NE(reloaded_first, nullptr);
  ASSERT_NE(reloaded_second, nullptr);
  EXPECT_TRUE(BKE_paint_layers_is_frozen(*reloaded));
  EXPECT_FALSE((reloaded->paint_layers_flag & MA_PAINT_LAYERS_FREEZING) != 0)
      << "the runtime freeze lock is not a saved property";
  MaterialPaintLayerFrozen *reloaded_frozen = reloaded->paint_layers_frozen;
  ASSERT_NE(reloaded_frozen, nullptr);
  EXPECT_EQ(reloaded_frozen->scope, PAINT_LAYERS_FROZEN_SCOPE_PER_OBJECT);
  ASSERT_EQ(BLI_listbase_count(&reloaded_frozen->objects), 2);
  EXPECT_TRUE(BKE_paint_layers_frozen_validate(*reloaded));

  Set<const Object *> recorded;
  for (const MaterialPaintLayerFrozenObject &record : reloaded_frozen->objects) {
    ASSERT_NE(record.object, nullptr);
    recorded.add(record.object);
  }
  EXPECT_TRUE(recorded.contains(reloaded_first));
  EXPECT_TRUE(recorded.contains(reloaded_second));

  bNode *instance = paint_layers::instance_find(*reloaded, reloaded->paint_layers_owner_uid);
  ASSERT_NE(instance, nullptr);
  ASSERT_NE(reloaded_frozen->tree, nullptr);
  EXPECT_EQ(instance->id, &reloaded_frozen->tree->id);

  IDProperty *first_shift_after = object_property(*reloaded_first, tile_path.c_str());
  IDProperty *second_shift_after = object_property(*reloaded_second, tile_path.c_str());
  ASSERT_NE(first_shift_after, nullptr);
  ASSERT_NE(second_shift_after, nullptr);
  EXPECT_EQ(IDP_int_get(first_shift_after), first_shift);
  EXPECT_EQ(IDP_int_get(second_shift_after), second_shift);

  BLO_blendfiledata_free(bfd);
  BLI_delete(filepath, false, false);
}

TEST_F(PaintLayersFrozenTest, per_object_shader_targets_write_each_object_block)
{
  /* Two objects, one tile each: the blocks start at column one, so the target list names tile 1002
   * for the first object and 1003 for the second. */
  MaterialPaintLayer *row = add_paint_layer("Paint",
                                            add_solid_image("PerObjectShaderMap", 255, 0, 0));
  ASSERT_NE(row, nullptr);
  Object *first = add_material_object("FrozenShaderA");
  Object *second = add_material_object("FrozenShaderB");
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);
  ASSERT_TRUE(BKE_paint_layer_object_mask_visible_set(*bmain, *second, *ma, *row, false));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  PaintLayersFreezeState *state = BKE_paint_layers_freeze_state_create(
      *bmain, *ma, PaintLayersFreezeBackend::ShaderBake);
  ASSERT_NE(state, nullptr);
  ASSERT_FALSE(BKE_paint_layers_freeze_state_finished(*state));
  ASSERT_TRUE(BKE_paint_layers_freeze_state_per_object(*state));

  const Span<const PaintLayersFreezeObjectTarget> targets =
      BKE_paint_layers_freeze_state_object_targets(*state);
  ASSERT_EQ(targets.size(), 2);
  for (const PaintLayersFreezeObjectTarget &target : targets) {
    EXPECT_EQ(target.uv_tile, PAINT_TILE_NUMBER_BASE);
    if (target.object == first) {
      EXPECT_EQ(target.image_tile, PAINT_TILE_NUMBER_BASE + 1)
          << "the first object's block is the first tile beside the reserved fallback";
    }
    else {
      ASSERT_EQ(target.object, second);
      EXPECT_EQ(target.image_tile, PAINT_TILE_NUMBER_BASE + 2);
    }
    ASSERT_NE(target.uv_map_name, nullptr);
  }

  BKE_paint_layers_freeze_state_abort(*state);
  BKE_paint_layers_freeze_state_free(*state);
}

TEST_F(PaintLayersFrozenTest, per_object_shader_targets_cover_each_uv_tile_of_one_object)
{
  /* One object whose UVs span two tiles: the object's block is two tiles wide, so the target list
   * has one render per (object, UV tile), not one per object. A single object's block starts at
   * 1001, so the two renders land in 1001 and 1002. */
  MaterialPaintLayer *row = add_paint_layer("Paint",
                                            add_solid_image("SpanningShaderMap", 0, 255, 0));
  ASSERT_NE(row, nullptr);
  Object *object = add_material_object_spanning_two_uv_tiles("FrozenShaderSpan");
  ASSERT_NE(object, nullptr);
  ASSERT_TRUE(BKE_paint_layer_object_mask_visible_set(*bmain, *object, *ma, *row, false));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  PaintLayersFreezeState *state = BKE_paint_layers_freeze_state_create(
      *bmain, *ma, PaintLayersFreezeBackend::ShaderBake);
  ASSERT_NE(state, nullptr);
  ASSERT_FALSE(BKE_paint_layers_freeze_state_finished(*state));
  ASSERT_TRUE(BKE_paint_layers_freeze_state_per_object(*state));

  const Span<const PaintLayersFreezeObjectTarget> targets =
      BKE_paint_layers_freeze_state_object_targets(*state);
  ASSERT_EQ(targets.size(), 2);
  EXPECT_EQ(targets[0].object, object);
  EXPECT_EQ(targets[0].uv_tile, PAINT_TILE_NUMBER_BASE);
  EXPECT_EQ(targets[0].image_tile, PAINT_TILE_NUMBER_BASE);
  EXPECT_EQ(targets[1].object, object);
  EXPECT_EQ(targets[1].uv_tile, PAINT_TILE_NUMBER_BASE + 1);
  EXPECT_EQ(targets[1].image_tile, PAINT_TILE_NUMBER_BASE + 1);

  BKE_paint_layers_freeze_state_abort(*state);
  BKE_paint_layers_freeze_state_free(*state);
}

TEST_F(PaintLayersFrozenTest, frozen_tile_property_does_not_clobber_the_row_bake_property)
{
  MaterialPaintLayer *row = add_paint_layer("Paint", add_image("PaintMap"));
  ASSERT_NE(row, nullptr);
  Object *object = add_material_object("FrozenRowBake");
  ASSERT_NE(object, nullptr);
  ASSERT_TRUE(BKE_paint_layer_object_mask_visible_set(*bmain, *object, *ma, *row, false));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  /* The ordinary row bake's shift, as a bake would have left it. */
  const std::string bake_path = paint_layers_bake_tile_attribute_path(*ma);
  const std::string frozen_path = BKE_paint_layers_frozen_tile_attribute_path(*ma);
  ASSERT_NE(bake_path, frozen_path);
  ASSERT_EQ(frozen_path.find(bake_path), std::string::npos)
      << "the frozen key is not a child of the row-bake key";
  IDProperty *properties = IDP_EnsureProperties(&object->id);
  IDP_AddToGroup(properties, IDP_NewInt(7, bake_path.c_str()));

  ASSERT_TRUE(BKE_paint_layers_freeze(*bmain, *ma, nullptr));

  IDProperty *bake_property = object_property(*object, bake_path.c_str());
  ASSERT_NE(bake_property, nullptr);
  EXPECT_EQ(IDP_int_get(bake_property), 7) << "freezing does not touch the row-bake shift";
  EXPECT_NE(object_property(*object, frozen_path.c_str()), nullptr)
      << "the frozen shift is written under its own key";

  ASSERT_TRUE(BKE_paint_layers_unfreeze(*bmain, *ma, nullptr));

  bake_property = object_property(*object, bake_path.c_str());
  ASSERT_NE(bake_property, nullptr);
  EXPECT_EQ(IDP_int_get(bake_property), 7) << "unfreezing does not remove the row-bake shift";
  EXPECT_EQ(object_property(*object, frozen_path.c_str()), nullptr)
      << "unfreezing removes only the frozen shift";
}

TEST_F(PaintLayersFrozenTest, per_object_freeze_refuses_over_the_tile_cap)
{
  MaterialPaintLayer *row = add_paint_layer("Paint", add_image("PaintMap"));
  ASSERT_NE(row, nullptr);
  /* One object past the hundred-tile cap: every empty mesh takes a one-tile block. */
  Vector<Object *> objects;
  for (const int index : IndexRange(101)) {
    char name[64];
    SNPRINTF(name, "FrozenCap%03d", index);
    Object *object = add_material_object(name);
    ASSERT_NE(object, nullptr);
    objects.append(object);
  }
  ASSERT_TRUE(BKE_paint_layer_object_mask_visible_set(*bmain, *objects.first(), *ma, *row, false));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  EXPECT_FALSE(BKE_paint_layers_freeze(*bmain, *ma, nullptr));

  EXPECT_FALSE(BKE_paint_layers_is_frozen(*ma));
  EXPECT_EQ(ma->paint_layers_frozen, nullptr)
      << "over the cap the freeze refuses instead of downgrading to shared";
  const std::string path = BKE_paint_layers_frozen_tile_attribute_path(*ma);
  for (Object *object : objects) {
    EXPECT_EQ(object_property(*object, path.c_str()), nullptr)
        << "a refused freeze leaves no partial shift behind";
  }
}

TEST_F(PaintLayersFrozenTest, per_object_freeze_refuses_a_non_mesh_referencing_object)
{
  MaterialPaintLayer *row = add_paint_layer("Paint", add_image("PaintMap"));
  ASSERT_NE(row, nullptr);
  Object *mesh = add_material_object("FrozenMesh");
  ASSERT_NE(mesh, nullptr);
  /* A curve references the material but has no mesh to place a UDIM block for. */
  Object *curve_object = BKE_object_add_only_object(bmain, OB_CURVES_LEGACY, "FrozenCurve");
  Curve *curve = BKE_curve_add(bmain, "FrozenCurve", OB_CURVES_LEGACY);
  ASSERT_NE(curve_object, nullptr);
  ASSERT_NE(curve, nullptr);
  curve_object->data = &curve->id;
  id_us_plus(&curve->id);
  BKE_object_material_assign(bmain, curve_object, ma, 1, BKE_MAT_ASSIGN_OBDATA);
  ASSERT_TRUE(BKE_paint_layer_object_mask_visible_set(*bmain, *mesh, *ma, *row, false));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  EXPECT_FALSE(BKE_paint_layers_freeze(*bmain, *ma, nullptr))
      << "an object with no UV surface must refuse a per-object freeze, not be skipped";

  EXPECT_FALSE(BKE_paint_layers_is_frozen(*ma));
  EXPECT_EQ(ma->paint_layers_frozen, nullptr);
  EXPECT_EQ(object_property(*mesh, BKE_paint_layers_frozen_tile_attribute_path(*ma).c_str()),
            nullptr)
      << "a refused freeze leaves no partial shift behind";
}

TEST_F(PaintLayersFrozenTest, per_object_frozen_tree_shifts_every_image_vector)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  ASSERT_NE(add_paint_layer("Rough", add_image("RoughMap"), PAINT_MATERIAL_CHANNEL_ROUGHNESS),
            nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  MaterialPaintLayerFrozen *frozen = make_frozen_snapshot();
  frozen->scope = PAINT_LAYERS_FROZEN_SCOPE_PER_OBJECT;

  bNodeTree *tree = BKE_paint_layers_frozen_tree_build(*bmain, *ma, *frozen);
  ASSERT_NE(tree, nullptr);

  const std::string path = BKE_paint_layers_frozen_tile_attribute_path(*ma);
  const std::string row_path = BKE_paint_layers_frozen_tile_row_attribute_path(*ma);
  Vector<std::string> attribute_names;
  bNode *combine = nullptr;
  for (bNode &node : tree->nodes) {
    if (node.type_legacy == SH_NODE_ATTRIBUTE) {
      auto *storage = static_cast<NodeShaderAttribute *>(node.storage);
      attribute_names.append(std::string(storage->name));
    }
    if (node.type_legacy == SH_NODE_COMBXYZ) {
      combine = &node;
    }
  }
  ASSERT_NE(combine, nullptr);
  EXPECT_TRUE(attribute_names.contains(path));
  EXPECT_TRUE(attribute_names.contains(row_path));

  /* Every Image Texture samples the shifted UV; none is left on the raw active UV. */
  tree->ensure_topology_cache();
  int images = 0;
  for (bNode &node : tree->nodes) {
    if (node.type_legacy != SH_NODE_TEX_IMAGE) {
      continue;
    }
    images++;
    bNodeSocket *vector = bke::node_find_socket(node, SOCK_IN, "Vector"_ustr);
    ASSERT_NE(vector, nullptr);
    ASSERT_EQ(vector->directly_linked_links().size(), 1);
    EXPECT_EQ(vector->directly_linked_links().first()->fromnode, combine);
  }
  EXPECT_EQ(images, 2);
}

TEST_F(PaintLayersFrozenTest, per_object_pending_predicate_tracks_a_missing_record)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  MaterialPaintLayerFrozen *frozen = make_frozen_snapshot();
  ASSERT_NE(frozen, nullptr);
  frozen->scope = PAINT_LAYERS_FROZEN_SCOPE_PER_OBJECT;
  /* A per-object snapshot needs at least one valid record and a UDIM grid that holds it. The filler
   * sits in tile 1100, leaving the first free origin at (1, 0), beside the reserved tile 1001. */
  for (MaterialPaintLayerFrozenChannel &channel : frozen->channels) {
    if (channel.image == nullptr) {
      continue;
    }
    channel.image->source = IMA_SRC_TILED;
    if (BKE_image_get_tile(channel.image, PAINT_TILE_NUMBER_BASE + 99) == nullptr) {
      ASSERT_TRUE(BKE_paint_layers_map_coverage_tile_ensure(
          *channel.image, PAINT_TILE_NUMBER_BASE + 99, 8, 8));
    }
  }
  Object *filler = add_material_object("FrozenFillerObject");
  ASSERT_NE(filler, nullptr);
  auto *filler_record = MEM_new<MaterialPaintLayerFrozenObject>(__func__);
  filler_record->object = filler;
  filler_record->tile[0] = 9;
  filler_record->tile[1] = 9;
  filler_record->block_size[0] = 1;
  filler_record->block_size[1] = 1;
  BLI_addtail(&frozen->objects, filler_record);
  ASSERT_TRUE(BKE_paint_layers_frozen_validate(*ma));

  Object *object = add_material_object("FrozenPendingObject");
  ASSERT_NE(object, nullptr);

  EXPECT_TRUE(BKE_paint_layers_frozen_object_pending(*object));
  EXPECT_TRUE(BKE_paint_layers_frozen_object_pending_for(*ma, *object));
  EXPECT_EQ(BKE_paint_layers_frozen_pending_objects_count(*bmain, *ma), 1);

  ASSERT_TRUE(BKE_paint_layers_frozen_freeze_object(*bmain, *ma, *object, nullptr));

  EXPECT_FALSE(BKE_paint_layers_frozen_object_pending(*object));
  EXPECT_FALSE(BKE_paint_layers_frozen_object_pending_for(*ma, *object));
  EXPECT_EQ(BKE_paint_layers_frozen_pending_objects_count(*bmain, *ma), 0);
  ASSERT_EQ(BLI_listbase_count(&frozen->objects), 2);
  const MaterialPaintLayerFrozenObject *record = nullptr;
  for (const MaterialPaintLayerFrozenObject &candidate : frozen->objects) {
    if (candidate.object == object) {
      record = &candidate;
      break;
    }
  }
  ASSERT_NE(record, nullptr);
  EXPECT_EQ(record->tile[0], 1) << "the first free column after the reserved tile 1001";
  EXPECT_EQ(record->tile[1], 0);
  EXPECT_EQ(record->block_size[0], 1);
  EXPECT_EQ(record->block_size[1], 1);
  EXPECT_NE(object_property(*object, BKE_paint_layers_frozen_tile_attribute_path(*ma).c_str()),
            nullptr);
  EXPECT_TRUE(BKE_paint_layers_frozen_validate(*ma));
}

TEST_F(PaintLayersFrozenTest, blocked_non_mesh_object_is_reported_separately)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  MaterialPaintLayerFrozen *frozen = make_frozen_snapshot();
  ASSERT_NE(frozen, nullptr);
  frozen->scope = PAINT_LAYERS_FROZEN_SCOPE_PER_OBJECT;

  Object *blocked = BKE_object_add_only_object(bmain, OB_CURVES_LEGACY, "FrozenCurveUser");
  Curve *curve = BKE_curve_add(bmain, "FrozenCurveUser", OB_CURVES_LEGACY);
  ASSERT_NE(blocked, nullptr);
  ASSERT_NE(curve, nullptr);
  blocked->data = &curve->id;
  id_us_plus(&curve->id);
  BKE_object_material_assign(bmain, blocked, ma, 1, BKE_MAT_ASSIGN_OBDATA);

  EXPECT_TRUE(BKE_paint_layers_frozen_object_pending_for(*ma, *blocked));
  EXPECT_FALSE(BKE_paint_layers_frozen_object_can_receive(*blocked));
  EXPECT_EQ(BKE_paint_layers_frozen_pending_objects_count(*bmain, *ma), 1);
  EXPECT_EQ(BKE_paint_layers_frozen_blocked_objects_count(*bmain, *ma), 1);
}

TEST_F(PaintLayersFrozenTest, per_object_freeze_object_refuses_when_the_grid_is_full)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  MaterialPaintLayerFrozen *frozen = make_frozen_snapshot();
  ASSERT_NE(frozen, nullptr);
  frozen->scope = PAINT_LAYERS_FROZEN_SCOPE_PER_OBJECT;
  for (MaterialPaintLayerFrozenChannel &channel : frozen->channels) {
    if (channel.image == nullptr) {
      continue;
    }
    channel.image->source = IMA_SRC_TILED;
    for (const int index : IndexRange(100)) {
      const int tile_number = PAINT_TILE_NUMBER_BASE + index;
      if (BKE_image_get_tile(channel.image, tile_number) == nullptr) {
        ASSERT_TRUE(
            BKE_paint_layers_map_coverage_tile_ensure(*channel.image, tile_number, 8, 8));
      }
    }
  }

  /* Two fabricated records cover the whole ten by ten grid: nine columns from column zero, the
   * last column as its own one-wide strip. Their objects are real so validation accepts them. */
  Object *filler_a = add_material_object("FrozenFillA");
  Object *filler_b = add_material_object("FrozenFillB");
  ASSERT_NE(filler_a, nullptr);
  ASSERT_NE(filler_b, nullptr);
  auto *record_a = MEM_new<MaterialPaintLayerFrozenObject>(__func__);
  record_a->object = filler_a;
  record_a->tile[0] = 0;
  record_a->tile[1] = 0;
  record_a->block_size[0] = 9;
  record_a->block_size[1] = 10;
  BLI_addtail(&frozen->objects, record_a);
  auto *record_b = MEM_new<MaterialPaintLayerFrozenObject>(__func__);
  record_b->object = filler_b;
  record_b->tile[0] = 9;
  record_b->tile[1] = 0;
  record_b->block_size[0] = 1;
  record_b->block_size[1] = 10;
  BLI_addtail(&frozen->objects, record_b);
  ASSERT_TRUE(BKE_paint_layers_frozen_validate(*ma));

  Object *object = add_material_object("FrozenNoSpace");
  ASSERT_NE(object, nullptr);
  const std::string path = BKE_paint_layers_frozen_tile_attribute_path(*ma);
  EXPECT_FALSE(BKE_paint_layers_frozen_freeze_object(*bmain, *ma, *object, nullptr));
  EXPECT_TRUE(BKE_paint_layers_frozen_object_pending(*object))
      << "a refused placement leaves the object pending";
  EXPECT_EQ(BLI_listbase_count(&frozen->objects), 2) << "no record was added";
  EXPECT_EQ(object_property(*object, path.c_str()), nullptr) << "no shift was written";
}

TEST_F(PaintLayersFrozenTest, cancelled_freeze_leaves_the_material_live)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  ASSERT_NE(add_paint_layer("Rough", add_image("RoughMap"), PAINT_MATERIAL_CHANNEL_ROUGHNESS),
            nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  bNodeTree *live_tree = ma->paint_layers_tree;
  ASSERT_NE(live_tree, nullptr);
  bNode *instance = paint_layers::instance_find(*ma, ma->paint_layers_owner_uid);
  ASSERT_NE(instance, nullptr);
  ASSERT_EQ(instance->id, &live_tree->id);
  const int pass_before = BKE_paint_layers_view_pass_get(*ma);

  PaintLayersFreezeState *state = BKE_paint_layers_freeze_state_create(*bmain, *ma);
  ASSERT_NE(state, nullptr);
  ASSERT_FALSE(BKE_paint_layers_freeze_state_finished(*state));
  /* Two wired channels queue at least two composites: one step cannot commit the whole snapshot,
   * so the abort below cancels a partly written one. */
  BKE_paint_layers_freeze_state_step(*state);
  ASSERT_FALSE(BKE_paint_layers_freeze_state_finished(*state));
  BKE_paint_layers_freeze_state_abort(*state);
  EXPECT_TRUE(BKE_paint_layers_freeze_state_finished(*state));
  EXPECT_FALSE(BKE_paint_layers_freeze_state_succeeded(*state));
  BKE_paint_layers_freeze_state_free(*state);

  EXPECT_FALSE(BKE_paint_layers_is_frozen(*ma));
  EXPECT_EQ(ma->paint_layers_frozen, nullptr) << "the half-built snapshot is released";
  EXPECT_EQ(instance->id, &live_tree->id) << "the instance is back on the live tree";
  EXPECT_EQ(BKE_paint_layers_view_pass_get(*ma), pass_before)
      << "the remembered pass is restored";
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Source-graph readiness, response fold and view pass
 * \{ */

namespace {

/** An Image Texture feeding \a principled's Base Color: the shape a source-graph material starts
 * from. */
bNode *frozen_base_color_image_add(bNodeTree &tree, bNode &principled)
{
  bNode *image = bke::node_add_static_node(nullptr, tree, SH_NODE_TEX_IMAGE);
  if (image == nullptr) {
    return nullptr;
  }
  bke::node_add_link(tree,
                     *image,
                     *bke::node_find_socket(*image, SOCK_OUT, "Color"_ustr),
                     principled,
                     *bke::node_find_socket(principled, SOCK_IN, "Base Color"_ustr));
  return image;
}

/** Convert the fixture's material into a source-graph stack that feeds Base Color by link and
 * carries one row plus its generated tree. */
void frozen_source_graph_material_convert(PaintLayersFrozenTest &fixture)
{
  bNodeTree &tree = *fixture.ma->nodetree;
  bNode *principled = PaintLayersFrozenTest::principled_with_output_add(tree);
  ASSERT_NE(principled, nullptr);
  bNode *image = frozen_base_color_image_add(tree, *principled);
  ASSERT_NE(image, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_mask_set(
      *fixture.ma, uint32_t(1) << PAINT_MATERIAL_CHANNEL_BASE_COLOR));
  BKE_paint_layers_source_graph_set(*fixture.ma, true);
  ASSERT_NE(fixture.add_paint_layer("Paint", fixture.add_image("Paint")), nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*fixture.bmain, *fixture.ma));
}

/** The float \a name input of \a node, or zero when the socket is missing. */
float frozen_float_socket_value(const bNode &node, const char *name)
{
  const bNodeSocket *socket = bke::node_find_socket(
      node, SOCK_IN, UString::from_ptr_noinline(name));
  if (socket == nullptr || socket->default_value == nullptr) {
    return 0.0f;
  }
  return static_cast<const bNodeSocketValueFloat *>(socket->default_value)->value;
}

/** The first node of \a type in \a ma's own tree, or null. */
bNode *frozen_response_node(const Material &ma, const int type)
{
  if (ma.nodetree == nullptr) {
    return nullptr;
  }
  for (bNode &node : ma.nodetree->nodes) {
    if (node.type_legacy == type) {
      return &node;
    }
  }
  return nullptr;
}

/** A view pass other than Combined that \a ma's preview can show, or -1. */
int frozen_available_channel_pass(const Material &ma)
{
  for (const int pass : BKE_paint_layers_view_passes()) {
    if (pass != PAINT_LAYER_PASS_COMBINED && BKE_paint_layers_view_pass_available(ma, pass)) {
      return pass;
    }
  }
  return -1;
}

}  // namespace

TEST_F(PaintLayersFrozenTest, freeze_refuses_a_stale_source_cache)
{
  frozen_source_graph_material_convert(*this);
  ASSERT_TRUE(BKE_paint_layers_source_graph_get(*ma));

  /* A landed cache at the live graph: the stack has everything a freeze captures. */
  Image *cache = add_image("Cache");
  ASSERT_NE(cache, nullptr);
  ma->paint_layers_source_images[PAINT_MATERIAL_CHANNEL_BASE_COLOR] = cache;
  ma->paint_layers_source_hash = BKE_paint_layers_source_channel_graph_hash(*ma);
  ma->paint_layers_flag &= ~MA_PAINT_LAYERS_SOURCE_STALE;
  ASSERT_TRUE(BKE_paint_layers_frozen_source_ready(*ma));

  const int pass_before = BKE_paint_layers_view_pass_get(*ma);

  /* Stale pixels are served as the chain's bottom, so the composite cannot detect them: freeze
   * refuses before it allocates or moves the view pass. */
  ma->paint_layers_flag |= MA_PAINT_LAYERS_SOURCE_STALE;
  EXPECT_FALSE(BKE_paint_layers_frozen_source_ready(*ma));
  EXPECT_FALSE(BKE_paint_layers_freeze(*bmain, *ma, nullptr));
  EXPECT_FALSE(BKE_paint_layers_is_frozen(*ma));
  EXPECT_EQ(ma->paint_layers_frozen, nullptr) << "a source refusal allocates no snapshot";
  EXPECT_EQ(BKE_paint_layers_view_pass_get(*ma), pass_before);

  /* Fresh again, but the fed channel lost its cache: still not ready. */
  ma->paint_layers_flag &= ~MA_PAINT_LAYERS_SOURCE_STALE;
  ma->paint_layers_source_images[PAINT_MATERIAL_CHANNEL_BASE_COLOR] = nullptr;
  EXPECT_FALSE(BKE_paint_layers_frozen_source_ready(*ma));
  EXPECT_FALSE(BKE_paint_layers_freeze(*bmain, *ma, nullptr));
  EXPECT_EQ(ma->paint_layers_frozen, nullptr);
}

TEST_F(PaintLayersFrozenTest, freeze_folds_the_response_deltas_into_the_nodes)
{
  ASSERT_TRUE(BKE_paint_layers_channel_set_mask_set(
      *ma, BKE_paint_layers_new_material_channel_set()));
  MaterialPaintLayer *layer = add_paint_layer("Paint", add_image("PaintMap"));
  ASSERT_NE(layer, nullptr);
  add_channel(*layer, PAINT_MATERIAL_CHANNEL_HEIGHT, add_image("HeightMap"));
  add_channel(*layer, PAINT_MATERIAL_CHANNEL_NORMAL, add_image("NormalMap"));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  ASSERT_TRUE(BKE_paint_layers_has_bump(*ma));
  ASSERT_TRUE(BKE_paint_layers_has_normal_map(*ma));

  ASSERT_TRUE(BKE_paint_layers_bump_strength_set(*ma, 0.5f));
  ASSERT_TRUE(BKE_paint_layers_bump_distance_set(*ma, 4.0f));
  ASSERT_TRUE(BKE_paint_layers_normal_strength_set(*ma, 0.25f));
  bNode *bump = frozen_response_node(*ma, SH_NODE_BUMP);
  bNode *normal_map = frozen_response_node(*ma, SH_NODE_NORMAL_MAP);
  ASSERT_NE(bump, nullptr);
  ASSERT_NE(normal_map, nullptr);
  ASSERT_FLOAT_EQ(frozen_float_socket_value(*bump, "Strength"), 0.5f);

  ASSERT_TRUE(BKE_paint_layers_freeze(*bmain, *ma, nullptr));

  MaterialPaintLayerFrozen *frozen = ma->paint_layers_frozen;
  ASSERT_NE(frozen, nullptr);
  EXPECT_EQ(frozen->response_folded, 1);
  EXPECT_FLOAT_EQ(frozen->response_bump_strength, 0.5f);
  EXPECT_FLOAT_EQ(frozen->response_bump_distance, 4.0f);
  EXPECT_FLOAT_EQ(frozen->response_normal_strength, 0.25f);
  /* The deltas are neutral while Frozen; the snapshot's values are what the nodes hold. */
  EXPECT_FLOAT_EQ(ma->paint_layers_bump_strength_delta, 0.0f);
  EXPECT_FLOAT_EQ(ma->paint_layers_bump_distance_delta, 0.0f);
  EXPECT_FLOAT_EQ(ma->paint_layers_normal_strength_delta, 0.0f);
  EXPECT_FLOAT_EQ(frozen_float_socket_value(*bump, "Strength"), 0.5f);
  EXPECT_FLOAT_EQ(frozen_float_socket_value(*bump, "Distance"), 4.0f);
  EXPECT_FLOAT_EQ(frozen_float_socket_value(*normal_map, "Strength"), 0.25f);

  /* The evaluation's value sync may run on a frozen copy; it must not move the locked nodes. */
  BKE_paint_layers_values_sync(*ma);
  EXPECT_FLOAT_EQ(frozen_float_socket_value(*bump, "Strength"), 0.5f);
  EXPECT_FLOAT_EQ(frozen_float_socket_value(*normal_map, "Strength"), 0.25f);

  /* The response setters are stack edits while Frozen. */
  EXPECT_FALSE(BKE_paint_layers_bump_strength_set(*ma, 0.75f));
  EXPECT_FLOAT_EQ(frozen_float_socket_value(*bump, "Strength"), 0.5f);

  /* Unfreeze writes the snapshot's values back as deltas, and a second restore is a no-op. */
  ASSERT_TRUE(BKE_paint_layers_unfreeze(*bmain, *ma, nullptr));
  EXPECT_FLOAT_EQ(BKE_paint_layers_bump_strength(*ma), 0.5f);
  EXPECT_FLOAT_EQ(BKE_paint_layers_bump_distance(*ma), 4.0f);
  EXPECT_FLOAT_EQ(BKE_paint_layers_normal_strength(*ma), 0.25f);
  BKE_paint_layers_frozen_response_restore(*ma);
  EXPECT_FLOAT_EQ(BKE_paint_layers_bump_strength(*ma), 0.5f);
}

TEST_F(PaintLayersFrozenTest, freeze_forces_the_combined_view_pass)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  const int pass = frozen_available_channel_pass(*ma);
  ASSERT_NE(pass, -1);
  ASSERT_TRUE(BKE_paint_layers_view_pass_set(*ma, pass));
  ASSERT_TRUE(BKE_paint_layers_view_pass_sync(bmain, *ma));
  ASSERT_EQ(BKE_paint_layers_view_pass_get(*ma), pass);

  ASSERT_TRUE(BKE_paint_layers_freeze(*bmain, *ma, nullptr));

  EXPECT_EQ(BKE_paint_layers_view_pass_get(*ma), PAINT_LAYER_PASS_COMBINED);
  MaterialPaintLayerFrozen *frozen = ma->paint_layers_frozen;
  ASSERT_NE(frozen, nullptr);
  EXPECT_EQ(frozen->view_pass_prev, pass);

  /* Pass switching is disabled while Frozen. */
  EXPECT_FALSE(BKE_paint_layers_view_pass_set(*ma, pass));
  EXPECT_EQ(BKE_paint_layers_view_pass_get(*ma), PAINT_LAYER_PASS_COMBINED);

  /* A second freeze is refused before it can overwrite the remembered pass. */
  EXPECT_FALSE(BKE_paint_layers_freeze(*bmain, *ma, nullptr));
  EXPECT_EQ(frozen->view_pass_prev, pass);
}

TEST_F(PaintLayersFrozenTest, unfreeze_restores_the_remembered_view_pass)
{
  ASSERT_NE(add_paint_layer("Paint", add_image("PaintMap")), nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  const int pass = frozen_available_channel_pass(*ma);
  ASSERT_NE(pass, -1);
  ASSERT_TRUE(BKE_paint_layers_view_pass_set(*ma, pass));
  ASSERT_TRUE(BKE_paint_layers_view_pass_sync(bmain, *ma));

  ASSERT_TRUE(BKE_paint_layers_freeze(*bmain, *ma, nullptr));
  ASSERT_EQ(BKE_paint_layers_view_pass_get(*ma), PAINT_LAYER_PASS_COMBINED);

  ASSERT_TRUE(BKE_paint_layers_unfreeze(*bmain, *ma, nullptr));
  EXPECT_EQ(BKE_paint_layers_view_pass_get(*ma), pass);
}

/** \} */

}  // namespace blender::bke::tests
