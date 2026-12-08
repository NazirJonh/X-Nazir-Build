/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "testing/testing.h"

#include "BKE_gtest_base.hh"
#include "BKE_attribute.hh"
#include "BKE_global.hh"
#include "BKE_idprop.hh"
#include "BKE_image.hh"
#include "BKE_lib_id.hh"
#include "BKE_main.hh"
#include "BKE_material.hh"
#include "BKE_mesh.hh"
#include "BKE_mesh_maps.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BKE_object.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_frozen.hh"
#include "BKE_paint_layers_generate.hh"

#include "ED_material_bake.hh"
#include "ED_material_combined.hh"
#include "ED_paint_layers_bake.hh"

#include "paint_layers_shader_bake_backend_intern.hh"
#include "paint_material_combined_effects.hh"
#include "render_material_bake_intern.hh"

#include "BLI_index_range.hh"
#include "BLI_listbase.h"
#include "BLI_math_matrix.hh"
#include "BLI_math_vector.h"
#include "BLI_math_vector_types.hh"
#include "BLI_span.hh"
#include "BLI_string.h"
#include "BLI_string_ref.hh"
#include "BLI_timer.h"
#include "BLI_ustring.hh"
#include "BLI_vector.hh"

#include "DNA_image_types.h"
#include "DNA_material_types.h"
#include "DNA_node_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"

#include "IMB_colormanagement.hh"
#include "IMB_imbuf.hh"
#include "IMB_imbuf_types.hh"

#include <cmath>
#include <cstdint>

namespace blender::ed::material_bake::tests {


/**
 * The material-to-images bake of a plain Principled material: a constant channel is filled
 * synchronously, with no render.
 */
class MaterialBakeTest : public bke::BlenderGTestBase {
 public:
  Main *bmain = nullptr;
  Material *material = nullptr;

  void SetUp() override
  {
    bmain = BKE_main_new();
    G_MAIN = bmain;
    material = add_material_with_principled("Material");
  }

  void TearDown() override
  {
    /* #BLI_timer_unregister only tags a registration for removal; the block is freed by
     * #BLI_timer_execute, which a test process never runs. Free the tagged entries so the
     * debounce timers these tests armed do not report as leaks. */
    BLI_timer_free();
    BKE_main_free(bmain);
    G_MAIN = nullptr;
  }

  Material *add_material_with_principled(const char *name)
  {
    Material *ma = BKE_material_add(bmain, name);
    bNodeTree &tree = *ma->nodetree;
    bNode *principled = bke::node_add_static_node(nullptr, tree, SH_NODE_BSDF_PRINCIPLED);
    bNode *output = bke::node_add_static_node(nullptr, tree, SH_NODE_OUTPUT_MATERIAL);
    bke::node_add_link(tree,
                       *principled,
                       *bke::node_find_socket(*principled, SOCK_OUT, "BSDF"_ustr),
                       *output,
                       *bke::node_find_socket(*output, SOCK_IN, "Surface"_ustr));
    return ma;
  }

  /** A layered material with one painted row over its shared UV atlas. */
  Material *add_shared_uv_layered_material(const char *name)
  {
    Material *ma = add_material_with_principled(name);
    ma->paint_layers_flag |= MA_PAINT_LAYERED;
    MaterialPaintLayer *row = BKE_paint_layers_add(*ma, "Paint", nullptr, PaintLayerPlace::Above);
    EXPECT_NE(row, nullptr);
    if (row == nullptr) {
      return ma;
    }
    EXPECT_NE(BKE_paint_layers_channel_add(*ma, row, PAINT_MATERIAL_CHANNEL_BASE_COLOR), nullptr);
    const float color[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    Image *image = BKE_image_add_generated(
        bmain, 8, 8, "SharedUVMap", 32, false, IMA_GENTYPE_BLANK, color, false, false, false);
    EXPECT_NE(image, nullptr);
    if (image != nullptr) {
      EXPECT_TRUE(
          BKE_paint_layers_channel_set_image(*ma, row, PAINT_MATERIAL_CHANNEL_BASE_COLOR, image));
    }
    return ma;
  }

  /** Every texel of \a image equals \a color, alpha included, within the fill tolerance. */
  static void expect_image_is_solid_color(Image &image, const float color[4])
  {
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(&image, nullptr, &lock);
    ASSERT_NE(ibuf, nullptr);
    ASSERT_NE(ibuf->float_data(), nullptr);
    int64_t mismatches = 0;
    for (const int64_t texel : IndexRange(int64_t(ibuf->x) * ibuf->y)) {
      for (const int component : IndexRange(4)) {
        if (std::abs(ibuf->float_data()[texel * 4 + component] - color[component]) > 1e-3f) {
          mismatches++;
        }
      }
    }
    BKE_image_release_ibuf(&image, ibuf, lock);
    EXPECT_EQ(mismatches, 0) << "expected solid (" << color[0] << ", " << color[1] << ", "
                             << color[2] << ", " << color[3] << ")";
  }

  /** A square scene-linear buffer touching every RGB texel with the same value. */
  static ImBuf *make_rendered_buffer(const int size, const float r, const float g, const float b)
  {
    ImBuf *rendered = IMB_allocImBuf(size, size, ImBufFlags::Zero);
    EXPECT_NE(rendered, nullptr);
    if (rendered == nullptr) {
      return nullptr;
    }
    rendered->channels = 4;
    EXPECT_TRUE(IMB_alloc_float_pixels(rendered, 4, false));
    float *dst = rendered->float_data_for_write();
    for (const int64_t texel : IndexRange(int64_t(size) * size)) {
      dst[texel * 4 + 0] = r;
      dst[texel * 4 + 1] = g;
      dst[texel * 4 + 2] = b;
      dst[texel * 4 + 3] = 1.0f;
    }
    return rendered;
  }

  /** One RGBA component of \a image's byte buffer at (\a x, \a y), or -1 when it has none. */
  static int byte_component(Image &image, const int x, const int y, const int component)
  {
    int value = -1;
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(&image, nullptr, &lock);
    if (ibuf != nullptr && ibuf->byte_data() != nullptr) {
      value = int(ibuf->byte_data()[(int64_t(y) * ibuf->x + x) * 4 + component]);
    }
    BKE_image_release_ibuf(&image, ibuf, lock);
    return value;
  }
};

/**
 * Records how a bake's done callback fired, so a test can assert exactly-once and the verdict.
 */
static int g_done_calls = 0;
static bool g_done_landed = false;
static bool g_done_cancelled = false;

static void done_probe(void *, bool landed, bool cancelled)
{
  g_done_calls++;
  g_done_landed = landed;
  g_done_cancelled = cancelled;
}

/** An all-constant bake makes no job: the callback still fires, before the call returns. */
TEST_F(MaterialBakeTest, done_callback_runs_once_for_an_all_constant_bake)
{
  g_done_calls = 0;
  g_done_landed = false;
  g_done_cancelled = false;

  /* The default Base Color is a plain value, so nothing renders. */
  BakeTargetSpec spec;
  spec.channel = PAINT_MATERIAL_CHANNEL_BASE_COLOR;
  MaterialBakeToImagesParams params;
  params.material = material;
  params.targets = Span<BakeTargetSpec>(&spec, 1);
  params.size = 64;
  params.blocking = true;
  params.on_finished = done_probe;
  const MaterialBakeToImagesResult result = material_bake_to_images(*bmain, nullptr, nullptr, params);

  EXPECT_TRUE(result.ok);
  EXPECT_EQ(g_done_calls, 1);
  EXPECT_TRUE(g_done_landed);
  EXPECT_FALSE(g_done_cancelled);
}

/** A preflight refusal creates no target and makes no job, so nothing reports. */
TEST_F(MaterialBakeTest, done_callback_is_silent_when_preflight_refuses)
{
  g_done_calls = 0;
  g_done_landed = false;
  g_done_cancelled = false;

  MaterialBakeToImagesParams params;
  params.material = material;
  /* Height has no stack Bump here: the only requested channel is skipped before any target. */
  BakeTargetSpec spec;
  spec.channel = PAINT_MATERIAL_CHANNEL_HEIGHT;
  params.targets = Span<BakeTargetSpec>(&spec, 1);
  params.size = 64;
  params.blocking = true;
  params.on_finished = done_probe;
  const MaterialBakeToImagesResult result = material_bake_to_images(*bmain, nullptr, nullptr, params);

  EXPECT_FALSE(result.ok);
  EXPECT_EQ(g_done_calls, 0);
}

/** Explicit tiles replace the base-square derivation: the constant fill touches exactly them. */
TEST_F(MaterialBakeTest, explicit_tiles_replace_the_row_tile_list)
{
  const int tiles[2] = {1001, 1002};

  /* A target that already is UDIM takes the per-tile writes the explicit list asks for. */
  const uint64_t hash = material_bake_source_node_tree_hash(*material);
  Image *image = bake_target_image_create(*bmain,
                                          *material,
                                          PAINT_MATERIAL_CHANNEL_BASE_COLOR,
                                          16,
                                          "test-layer",
                                          hash,
                                          BakeTargetKind::Row,
                                          /*tiled=*/true);
  ASSERT_NE(image, nullptr);
  ASSERT_EQ(image->source, IMA_SRC_TILED);
  ASSERT_NE(BKE_image_get_tile(image, PAINT_TILE_NUMBER_BASE), nullptr);

  g_done_calls = 0;
  g_done_landed = false;
  g_done_cancelled = false;
  BakeTargetSpec spec;
  spec.channel = PAINT_MATERIAL_CHANNEL_BASE_COLOR;
  spec.existing = image;
  MaterialBakeToImagesParams params;
  params.material = material;
  params.targets = Span<BakeTargetSpec>(&spec, 1);
  params.size = 16;
  params.blocking = true;
  params.tiles = Span<const int>(tiles, 2);
  params.on_finished = done_probe;
  const MaterialBakeToImagesResult result = material_bake_to_images(*bmain, nullptr, nullptr, params);

  EXPECT_TRUE(result.ok);
  /* The second tile exists only because the explicit list named it; the base derivation would
   * have covered 1001 alone. */
  EXPECT_NE(BKE_image_get_tile(image, 1002), nullptr);
  EXPECT_EQ(g_done_calls, 1);
  EXPECT_TRUE(g_done_landed);
  EXPECT_FALSE(g_done_cancelled);
}

TEST_F(MaterialBakeTest, constant_channel_is_filled_without_a_render)
{
  const float blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
  bNode *principled = nullptr;
  for (bNode &node : material->nodetree->nodes) {
    if (node.type_legacy == SH_NODE_BSDF_PRINCIPLED) {
      principled = &node;
    }
  }
  ASSERT_NE(principled, nullptr);
  bNodeSocket *base_color = bke::node_find_socket(*principled, SOCK_IN, "Base Color"_ustr);
  ASSERT_NE(base_color, nullptr);
  copy_v4_v4(static_cast<bNodeSocketValueRGBA *>(base_color->default_value)->value, blue);

  const int images_before = BLI_listbase_count(&bmain->images);

  BakeTargetSpec spec;
  spec.channel = PAINT_MATERIAL_CHANNEL_BASE_COLOR;
  MaterialBakeToImagesParams params;
  params.material = material;
  params.targets = Span<BakeTargetSpec>(&spec, 1);
  params.size = 64;
  params.blocking = true;
  MaterialBakeToImagesResult result = material_bake_to_images(*bmain, nullptr, nullptr, params);

  EXPECT_TRUE(result.ok);
  ASSERT_EQ(result.created.size(), 1);
  ASSERT_EQ(result.created_channels.size(), 1);
  EXPECT_EQ(result.created_channels[0], PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  EXPECT_TRUE(result.skipped_unavailable.is_empty());
  EXPECT_EQ(BLI_listbase_count(&bmain->images), images_before + 1);
  expect_image_is_solid_color(*result.created[0], blue);
}

/**
 * A repeated print always fills the target again: the bake path has no "already current" gate that
 * would answer from the node-tree hash alone, so a different bake option always re-prints.
 */
TEST_F(MaterialBakeTest, a_repeated_bake_is_not_skipped_on_a_matching_hash)
{
  const float blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
  bNode *principled = nullptr;
  for (bNode &node : material->nodetree->nodes) {
    if (node.type_legacy == SH_NODE_BSDF_PRINCIPLED) {
      principled = &node;
    }
  }
  ASSERT_NE(principled, nullptr);
  bNodeSocket *base_color = bke::node_find_socket(*principled, SOCK_IN, "Base Color"_ustr);
  ASSERT_NE(base_color, nullptr);
  copy_v4_v4(static_cast<bNodeSocketValueRGBA *>(base_color->default_value)->value, blue);

  BakeTargetSpec spec;
  spec.channel = PAINT_MATERIAL_CHANNEL_BASE_COLOR;
  MaterialBakeToImagesParams params;
  params.material = material;
  params.targets = Span<BakeTargetSpec>(&spec, 1);
  params.size = 64;
  params.blocking = true;
  MaterialBakeToImagesResult first = material_bake_to_images(*bmain, nullptr, nullptr, params);
  ASSERT_TRUE(first.ok);
  ASSERT_EQ(first.created.size(), 1);
  Image *image = first.created[0];
  expect_image_is_solid_color(*image, blue);

  {
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
    ASSERT_NE(ibuf, nullptr);
    ASSERT_NE(ibuf->float_data(), nullptr);
    float *dst = ibuf->float_data_for_write();
    for (const int64_t texel : IndexRange(int64_t(ibuf->x) * ibuf->y)) {
      dst[texel * 4 + 0] = 1.0f;
      dst[texel * 4 + 1] = 0.0f;
      dst[texel * 4 + 2] = 0.0f;
    }
    BKE_image_release_ibuf(image, ibuf, lock);
  }

  params.reuse_existing = true;
  MaterialBakeToImagesResult second = material_bake_to_images(*bmain, nullptr, nullptr, params);
  EXPECT_TRUE(second.ok);
  expect_image_is_solid_color(*image, blue);
}

/* A freshly created color target, reloaded from its own colorspace (what the texture cache does
 * between the bake job starting and its completion callback) and then written with a scene-linear
 * render, must hold those scene-linear values.
 *
 * The shader path uploads a float buffer raw, so a float map is expected to be scene linear or
 * data whatever its channel (see FloatBufferCache's assertion). Declaring a color map sRGB and
 * encoding on write makes the shader read the encoded, too-light values as if they were linear.
 */
TEST_F(MaterialBakeTest, baked_color_map_stores_scene_linear_values)
{
  const uint64_t hash = material_bake_source_node_tree_hash(*material);
  Image *image = bake_target_image_create(
      *bmain, *material, PAINT_MATERIAL_CHANNEL_BASE_COLOR, 8, "test-layer", hash);
  ASSERT_NE(image, nullptr);

  /* Reload the pixels from the image's declared colorspace, as a cache eviction does. */
  BKE_image_free_buffers(image);

  ImBuf *rendered = make_rendered_buffer(8, 0.2f, 0.5f, 0.8f);
  ASSERT_NE(rendered, nullptr);
  bake_target_image_write_back(*image, *rendered);

  void *lock = nullptr;
  ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
  ASSERT_NE(ibuf, nullptr);
  ASSERT_NE(ibuf->float_data(), nullptr);
  const char *float_cs = IMB_colormanagement_get_float_colorspace(ibuf);
  EXPECT_TRUE(IMB_colormanagement_space_name_is_scene_linear(float_cs) ||
              IMB_colormanagement_space_name_is_data(float_cs))
      << "float buffer carries colorspace '" << float_cs << "'";
  EXPECT_NEAR(ibuf->float_data()[0], 0.2f, 1e-3f);
  EXPECT_NEAR(ibuf->float_data()[1], 0.5f, 1e-3f);
  EXPECT_NEAR(ibuf->float_data()[2], 0.8f, 1e-3f);
  BKE_image_release_ibuf(image, ibuf, lock);
  IMB_freeImBuf(rendered);
}

/** A data target stores its scalar unchanged, and stays in a data colorspace. */
TEST_F(MaterialBakeTest, baked_data_map_stores_the_value_unchanged)
{
  const uint64_t hash = material_bake_source_node_tree_hash(*material);
  Image *image = bake_target_image_create(
      *bmain, *material, PAINT_MATERIAL_CHANNEL_ROUGHNESS, 8, "test-layer", hash);
  ASSERT_NE(image, nullptr);

  BKE_image_free_buffers(image);

  ImBuf *rendered = make_rendered_buffer(8, 0.3f, 0.3f, 0.3f);
  ASSERT_NE(rendered, nullptr);
  bake_target_image_write_back(*image, *rendered);

  void *lock = nullptr;
  ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
  ASSERT_NE(ibuf, nullptr);
  ASSERT_NE(ibuf->float_data(), nullptr);
  EXPECT_TRUE(IMB_colormanagement_space_name_is_data(
      IMB_colormanagement_get_float_colorspace(ibuf)));
  EXPECT_NEAR(ibuf->float_data()[0], 0.3f, 1e-3f);
  BKE_image_release_ibuf(image, ibuf, lock);
  IMB_freeImBuf(rendered);
}

/**
 * A byte target takes the float render through its own colorspace: a color map encodes the
 * scene-linear pixels to sRGB bytes, a data map quantizes them unchanged.
 */
TEST_F(MaterialBakeTest, write_back_converts_a_float_render_into_a_byte_map)
{
  const float blank[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *color = BKE_image_add_generated(
      bmain, 2, 2, "ByteColor", 32, false, IMA_GENTYPE_BLANK, blank, false, false, false);
  ASSERT_NE(color, nullptr);
  Image *data = BKE_image_add_generated(
      bmain, 2, 2, "ByteData", 32, false, IMA_GENTYPE_BLANK, blank, false, true, false);
  ASSERT_NE(data, nullptr);

  ImBuf *rendered = make_rendered_buffer(2, 0.5f, 0.5f, 0.5f);
  ASSERT_NE(rendered, nullptr);
  bake_target_image_write_back(*color, *rendered);
  bake_target_image_write_back(*data, *rendered);

  {
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(color, nullptr, &lock);
    ASSERT_NE(ibuf, nullptr);
    EXPECT_EQ(ibuf->float_data(), nullptr);
    EXPECT_NE(ibuf->byte_data(), nullptr);
    BKE_image_release_ibuf(color, ibuf, lock);
  }
  /* 0.5 scene linear is about 188 in sRGB, not the 128 an unencoded copy would give. */
  EXPECT_NEAR(byte_component(*color, 0, 0, 0), 188, 2);
  EXPECT_NEAR(byte_component(*color, 1, 1, 2), 188, 2);
  EXPECT_EQ(byte_component(*color, 0, 0, 3), 255);
  /* Data stores the value unchanged. */
  EXPECT_NEAR(byte_component(*data, 0, 0, 0), 128, 1);
  EXPECT_EQ(byte_component(*data, 1, 1, 3), 255);

  IMB_freeImBuf(rendered);
}

/**
 * A detached target belongs to the caller: its pixels land, but no bake link is written, so
 * nothing in the file points back to the material it was baked from.
 */
TEST_F(MaterialBakeTest, a_detached_target_gets_pixels_but_no_bake_link)
{
  const float blank[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *image = BKE_image_add_generated(
      bmain, 16, 16, "Detached", 32, true, IMA_GENTYPE_BLANK, blank, false, true, false);
  ASSERT_NE(image, nullptr);

  /* Constant channel: no render. */
  BakeTargetSpec spec;
  spec.channel = PAINT_MATERIAL_CHANNEL_ROUGHNESS;
  spec.existing = image;
  spec.detached = true;
  MaterialBakeToImagesParams params;
  params.material = material;
  params.targets = Span<BakeTargetSpec>(&spec, 1);
  params.size = 16;
  params.blocking = true;
  const MaterialBakeToImagesResult result = material_bake_to_images(
      *bmain, nullptr, nullptr, params);

  ASSERT_TRUE(result.ok);
  ASSERT_EQ(result.created.size(), 1);
  EXPECT_EQ(result.created[0], image);
  ImageMaterialSource source;
  EXPECT_FALSE(BKE_image_material_source_get(*image, source));

  /* The constant landed in the caller's image: the blank fill was 0, Roughness defaults to 0.5. */
  void *lock = nullptr;
  ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
  ASSERT_NE(ibuf, nullptr);
  ASSERT_NE(ibuf->float_data(), nullptr);
  EXPECT_NEAR(ibuf->float_data()[0], 0.5f, 1e-3f);
  BKE_image_release_ibuf(image, ibuf, lock);
}

/**
 * The detached case for a byte map and a color channel: the constant is written into the byte
 * buffer, encoded into the image's colorspace, and still earns no bake link.
 */
TEST_F(MaterialBakeTest, a_detached_byte_color_target_is_filled_without_a_link)
{
  const float blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
  bNode *principled = nullptr;
  for (bNode &node : material->nodetree->nodes) {
    if (node.type_legacy == SH_NODE_BSDF_PRINCIPLED) {
      principled = &node;
    }
  }
  ASSERT_NE(principled, nullptr);
  bNodeSocket *base_color = bke::node_find_socket(*principled, SOCK_IN, "Base Color"_ustr);
  ASSERT_NE(base_color, nullptr);
  copy_v4_v4(static_cast<bNodeSocketValueRGBA *>(base_color->default_value)->value, blue);

  const float blank[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *image = BKE_image_add_generated(
      bmain, 16, 16, "DetachedByte", 32, false, IMA_GENTYPE_BLANK, blank, false, false, false);
  ASSERT_NE(image, nullptr);

  BakeTargetSpec spec;
  spec.channel = PAINT_MATERIAL_CHANNEL_BASE_COLOR;
  spec.existing = image;
  spec.detached = true;
  MaterialBakeToImagesParams params;
  params.material = material;
  params.targets = Span<BakeTargetSpec>(&spec, 1);
  params.size = 16;
  params.blocking = true;
  const MaterialBakeToImagesResult result = material_bake_to_images(
      *bmain, nullptr, nullptr, params);

  ASSERT_TRUE(result.ok);
  ASSERT_EQ(result.created.size(), 1);
  EXPECT_EQ(result.created[0], image);
  ImageMaterialSource source;
  EXPECT_FALSE(BKE_image_material_source_get(*image, source));

  EXPECT_EQ(byte_component(*image, 0, 0, 0), 0);
  EXPECT_NEAR(byte_component(*image, 0, 0, 2), 255, 1);
  EXPECT_EQ(byte_component(*image, 0, 0, 3), 255);
}

/**
 * A detached target drops a link it already carried: the caller may hand in a map baked earlier
 * (or one the bake created in a previous call), and "detached" must still mean the finished image
 * points back at nothing and the carry-over lookup cannot pick it up again.
 */
TEST_F(MaterialBakeTest, a_detached_target_clears_a_link_it_already_carried)
{
  const float blank[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *image = BKE_image_add_generated(
      bmain, 16, 16, "PreviouslyLinked", 32, true, IMA_GENTYPE_BLANK, blank, false, true, false);
  ASSERT_NE(image, nullptr);

  ImageMaterialSource link;
  link.material = material;
  link.channel = int(PAINT_MATERIAL_CHANNEL_ROUGHNESS);
  link.bake_size = 16;
  BKE_image_material_source_set(*image, link);
  ImageMaterialSource before;
  ASSERT_TRUE(BKE_image_material_source_get(*image, before));

  BakeTargetSpec spec;
  spec.channel = PAINT_MATERIAL_CHANNEL_ROUGHNESS;
  spec.existing = image;
  spec.detached = true;
  MaterialBakeToImagesParams params;
  params.material = material;
  params.targets = Span<BakeTargetSpec>(&spec, 1);
  params.size = 16;
  params.blocking = true;
  const MaterialBakeToImagesResult result = material_bake_to_images(
      *bmain, nullptr, nullptr, params);

  ASSERT_TRUE(result.ok);
  ASSERT_EQ(result.created.size(), 1);
  EXPECT_EQ(result.created[0], image);
  ImageMaterialSource after;
  EXPECT_FALSE(BKE_image_material_source_get(*image, after));

  /* The pixels still landed: Roughness defaults to 0.5. */
  void *lock = nullptr;
  ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
  ASSERT_NE(ibuf, nullptr);
  ASSERT_NE(ibuf->float_data(), nullptr);
  EXPECT_NEAR(ibuf->float_data()[0], 0.5f, 1e-3f);
  BKE_image_release_ibuf(image, ibuf, lock);
}

/** A detached target needs an image to write into: without one the bake creates nothing. */
TEST_F(MaterialBakeTest, a_detached_target_without_an_image_creates_nothing)
{
  const int images_before = BLI_listbase_count(&bmain->images);

  BakeTargetSpec spec;
  spec.channel = PAINT_MATERIAL_CHANNEL_ROUGHNESS;
  spec.detached = true;
  MaterialBakeToImagesParams params;
  params.material = material;
  params.targets = Span<BakeTargetSpec>(&spec, 1);
  params.size = 16;
  params.blocking = true;
  const MaterialBakeToImagesResult result = material_bake_to_images(
      *bmain, nullptr, nullptr, params);

  EXPECT_FALSE(result.ok);
  EXPECT_TRUE(result.created.is_empty());
  EXPECT_EQ(BLI_listbase_count(&bmain->images), images_before);
}


/**
 * A map baked before the scene-linear fix carries an sRGB tag and sRGB-encoded floats. Reusing it
 * must convert the pixels back to scene linear, not merely relabel the buffer.
 */
TEST_F(MaterialBakeTest, legacy_srgb_color_map_is_normalized)
{
  const uint64_t hash = material_bake_source_node_tree_hash(*material);
  Image *image = bake_target_image_create(
      *bmain, *material, PAINT_MATERIAL_CHANNEL_BASE_COLOR, 8, "test-layer", hash);
  ASSERT_NE(image, nullptr);

  const ColorSpace *srgb = IMB_colormanagement_space_get_named("sRGB");
  ASSERT_NE(srgb, nullptr);
  {
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
    ASSERT_NE(ibuf, nullptr);
    ASSERT_NE(ibuf->float_data(), nullptr);
    float *dst = ibuf->float_data_for_write();
    for (const int64_t texel : IndexRange(int64_t(ibuf->x) * ibuf->y)) {
      dst[texel * 4 + 0] = 0.2f;
      dst[texel * 4 + 1] = 0.5f;
      dst[texel * 4 + 2] = 0.8f;
      dst[texel * 4 + 3] = 1.0f;
    }
    /* Encode as the old write-back did, and declare the buffer sRGB. */
    IMB_colormanagement_scene_linear_to_colorspace(dst, ibuf->x, ibuf->y, 4, srgb);
    IMB_colormanagement_assign_float_colorspace(ibuf, "sRGB");
    BKE_image_release_ibuf(image, ibuf, lock);
  }
  STRNCPY(image->colorspace_settings.name, "sRGB");

  bake_target_image_normalize_colorspace(*image, PAINT_MATERIAL_CHANNEL_BASE_COLOR);

  void *lock = nullptr;
  ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
  ASSERT_NE(ibuf, nullptr);
  ASSERT_NE(ibuf->float_data(), nullptr);
  EXPECT_TRUE(IMB_colormanagement_space_name_is_scene_linear(
      IMB_colormanagement_get_float_colorspace(ibuf)));
  EXPECT_NEAR(ibuf->float_data()[0], 0.2f, 1e-3f);
  EXPECT_NEAR(ibuf->float_data()[1], 0.5f, 1e-3f);
  EXPECT_NEAR(ibuf->float_data()[2], 0.8f, 1e-3f);
  BKE_image_release_ibuf(image, ibuf, lock);
}

TEST_F(MaterialBakeTest, the_debounce_finds_the_materials_still_there_and_drops_the_others)
{
  Material *other = add_material_with_principled("Other");
  Material *gone = add_material_with_principled("Gone");
  const uint32_t gone_uid = gone->id.session_uid;
  BKE_id_delete(bmain, gone);

  const uint32_t pending[] = {material->id.session_uid, gone_uid};
  Vector<Material *> found;
  paint_layers_bake_debounce_resolve(*bmain, Span<uint32_t>(pending, 2), found);
  ASSERT_EQ(found.size(), 1);
  EXPECT_EQ(found[0], material);
  EXPECT_NE(found[0], other);

  found.clear();
  paint_layers_bake_debounce_resolve(*bmain, {}, found);
  EXPECT_TRUE(found.is_empty());
}

TEST_F(MaterialBakeTest, arming_marks_the_material_and_restarts_a_running_timer)
{
  paint_layers_bake_debounce_reset();
  EXPECT_FALSE(paint_layers_bake_debounce_should_replace_timer());

  paint_layers_bake_debounce_arm(*material);
  EXPECT_TRUE(BKE_paint_layers_bake_scheduled_get(*material));
  EXPECT_TRUE(paint_layers_bake_debounce_should_replace_timer())
      << "a second edit must restart the countdown, not let the first one fire";

  /* Arming again keeps exactly one timer: it is removed and registered anew. */
  paint_layers_bake_debounce_arm(*material);
  EXPECT_TRUE(paint_layers_bake_debounce_should_replace_timer());

  paint_layers_bake_debounce_reset();
  EXPECT_FALSE(paint_layers_bake_debounce_should_replace_timer())
      << "a file about to go away leaves no timer behind";
  BKE_paint_layers_bake_scheduled_set(*material, false);
}

TEST_F(MaterialBakeTest, a_mark_settles_only_once_nothing_is_left_running)
{
  EXPECT_FALSE(paint_layers_bake_scheduled_settle_clears(true));
  EXPECT_TRUE(paint_layers_bake_scheduled_settle_clears(false));

  /* A job inside its own free callback still counts as running, so it is the one excluded. */
  int owner = 0;
  int other = 0;
  constexpr int job_type = 7;
  EXPECT_TRUE(paint_layers_bake_job_is_excluded(&owner, job_type, &owner, job_type));
  EXPECT_FALSE(paint_layers_bake_job_is_excluded(&owner, job_type, &other, job_type));
  EXPECT_FALSE(paint_layers_bake_job_is_excluded(&owner, job_type, &owner, job_type + 1));
  EXPECT_FALSE(paint_layers_bake_job_is_excluded(&owner, job_type, nullptr, 0));
}

TEST_F(MaterialBakeTest, the_mesh_map_defer_keeps_the_render_owed_and_coming_back)
{
  paint_layers_bake_debounce_reset();
  EXPECT_FALSE(paint_layers_bake_debounce_pending_contains(material->id.session_uid));

  /* The defer the tick and the scene sweep make while a mesh map bake of the same material runs
   * is this arm at the defer delay: the render stays owed (the scheduled mark, which a settle
   * keeps while the entry waits), and the tick comes back for it (the pending entry), so a bake
   * ending is followed by the renders it deferred. */
  paint_layers_bake_debounce_arm(*material, 0.5);
  EXPECT_TRUE(BKE_paint_layers_bake_scheduled_get(*material));
  EXPECT_TRUE(paint_layers_bake_debounce_pending_contains(material->id.session_uid))
      << "a deferred render must keep its place in the debounce, or nothing would return for it";

  paint_layers_bake_debounce_reset();
  EXPECT_FALSE(paint_layers_bake_debounce_pending_contains(material->id.session_uid));
  BKE_paint_layers_bake_scheduled_set(*material, false);
}

TEST_F(MaterialBakeTest, gradient_preview_throttle_has_a_trailing_edge)
{
  using namespace blender::ed::material_combined;

  /* The first frame of a drag is never delayed: there is nothing on screen to keep. */
  EXPECT_TRUE(gradient_preview_refresh_due(10.0, 0.0, true));

  /* During a drag, steps closer together than the interval keep the previous preview. */
  EXPECT_FALSE(gradient_preview_refresh_due(10.05, 10.0, true));
  EXPECT_TRUE(gradient_preview_refresh_due(10.0 + GRADIENT_PREVIEW_REFRESH_SECONDS + 0.001, 10.0, true));

  /* Release always rebuilds, even one millisecond after the last interactive frame. */
  EXPECT_TRUE(gradient_preview_refresh_due(10.001, 10.0, false));
}

/** A material with no paint layer stack has no owned Bump, so a Height target is skipped as
 * unavailable rather than rendered into an empty map. */
TEST_F(MaterialBakeTest, height_target_without_a_stack_is_skipped)
{
  BakeTargetSpec spec;
  spec.channel = PAINT_MATERIAL_CHANNEL_HEIGHT;
  MaterialBakeToImagesParams params;
  params.material = material;
  params.targets = Span<BakeTargetSpec>(&spec, 1);
  params.size = 64;
  params.blocking = true;
  MaterialBakeToImagesResult result = material_bake_to_images(*bmain, nullptr, nullptr, params);

  EXPECT_FALSE(result.ok);
  EXPECT_TRUE(result.created.is_empty());
  ASSERT_EQ(result.skipped_unavailable.size(), 1);
  EXPECT_EQ(result.skipped_unavailable[0], PAINT_MATERIAL_CHANNEL_HEIGHT);
}

/** Height is skipped on its own, but does not take an available channel of the same bake down. */
TEST_F(MaterialBakeTest, height_target_is_skipped_beside_an_available_channel)
{
  BakeTargetSpec specs[2];
  specs[0].channel = PAINT_MATERIAL_CHANNEL_BASE_COLOR;
  specs[1].channel = PAINT_MATERIAL_CHANNEL_HEIGHT;
  MaterialBakeToImagesParams params;
  params.material = material;
  params.targets = Span<BakeTargetSpec>(specs, 2);
  params.size = 64;
  params.blocking = true;
  MaterialBakeToImagesResult result = material_bake_to_images(*bmain, nullptr, nullptr, params);

  EXPECT_TRUE(result.ok);
  ASSERT_EQ(result.created.size(), 1);
  ASSERT_EQ(result.created_channels.size(), 1);
  EXPECT_EQ(result.created_channels[0], PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  ASSERT_EQ(result.skipped_unavailable.size(), 1);
  EXPECT_EQ(result.skipped_unavailable[0], PAINT_MATERIAL_CHANNEL_HEIGHT);
}

/**
 * The Height request is asked for explicitly: a material whose stack owns a Bump contributes it
 * only when the caller includes Height, and the request reads that Bump's Height input.
 */
TEST_F(MaterialBakeTest, height_request_follows_include_height)
{
  Material *layered = add_material_with_principled("Layered");
  layered->paint_layers_flag = MA_PAINT_LAYERED;
  ASSERT_TRUE(BKE_paint_layers_channel_set_mask_set(
      *layered, uint16_t(uint16_t(1) << PAINT_MATERIAL_CHANNEL_HEIGHT)));
  MaterialPaintLayer *row = BKE_paint_layers_add(
      *layered, "Paint", nullptr, PaintLayerPlace::Above);
  ASSERT_NE(row, nullptr);
  BKE_paint_layers_default_channels_apply(*layered, *row);

  const float blank[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *height_image = BKE_image_add_generated(
      bmain, 8, 8, "Height", 32, false, IMA_GENTYPE_BLANK, blank, false, false, false);
  ASSERT_NE(height_image, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *layered, row, PAINT_MATERIAL_CHANNEL_HEIGHT, height_image));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *layered));
  ASSERT_TRUE(BKE_paint_layers_has_bump(*layered));

  const MaterialSourceResolve resolve = BKE_paint_material_source_resolve(layered);
  Vector<BakeSocketRequest> requests;
  Vector<int> request_channels;

  /* The stack's Bump rides on the Principled Normal, so the resolve answers Normal as Baked with or
   * without the Height map: what #include_height decides is whether the Height request joins it. */
  EXPECT_TRUE(bake_channel_requests_build(
      *layered, resolve, /*include_image_resolution=*/true, requests, request_channels, false));
  ASSERT_EQ(requests.size(), 1);
  ASSERT_EQ(request_channels.size(), 1);
  EXPECT_EQ(request_channels[0], PAINT_MATERIAL_CHANNEL_NORMAL);

  requests.clear();
  request_channels.clear();
  ASSERT_TRUE(bake_channel_requests_build(
      *layered, resolve, /*include_image_resolution=*/true, requests, request_channels, true));
  ASSERT_EQ(requests.size(), 2);
  ASSERT_EQ(request_channels.size(), 2);
  EXPECT_EQ(request_channels[1], PAINT_MATERIAL_CHANNEL_HEIGHT);
  /* The Height request reads what feeds that Bump's Height input: the generated graph composes the
   * relief before the Bump, so the socket is the one the resolver finds behind the input, not the
   * input itself. */
  const bNode *bump = BKE_paint_layers_bump_owned_find(*layered);
  ASSERT_NE(bump, nullptr);
  const bNodeSocket *bump_height = bke::node_find_socket(*bump, SOCK_IN, "Height"_ustr);
  ASSERT_NE(bump_height, nullptr);
  EXPECT_EQ(requests[1].source, BKE_paint_material_source_socket(*bump_height));
  EXPECT_TRUE(requests[1].is_color);
  EXPECT_FALSE(requests[1].encode_vector);
}

/** The Height map is data: a float buffer in a data colorspace, whatever values land in it. */
TEST_F(MaterialBakeTest, height_target_is_a_data_float_map)
{
  const uint64_t hash = material_bake_source_node_tree_hash(*material);
  Image *image = bake_target_image_create(
      *bmain, *material, PAINT_MATERIAL_CHANNEL_HEIGHT, 8, "test-layer", hash);
  ASSERT_NE(image, nullptr);

  ImBuf *rendered = make_rendered_buffer(8, 0.25f, 0.25f, 0.25f);
  ASSERT_NE(rendered, nullptr);
  bake_target_image_write_back(*image, *rendered);

  void *lock = nullptr;
  ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
  ASSERT_NE(ibuf, nullptr);
  ASSERT_NE(ibuf->float_data(), nullptr);
  EXPECT_TRUE(IMB_colormanagement_space_name_is_data(
      IMB_colormanagement_get_float_colorspace(ibuf)));
  EXPECT_NEAR(ibuf->float_data()[0], 0.25f, 1e-3f);
  BKE_image_release_ibuf(image, ibuf, lock);
  IMB_freeImBuf(rendered);
}

/**
 * The two halves of a bake, driven without the render.
 *
 * A plain material whose Base Color is a plain texture: that channel is a graph the bake has to
 * render, and its source -- the texture's Color output -- sits in the material's own tree, which is
 * the tree #bake_requests_attach adds its AOV nodes to. Reading that socket's owner after the AOV
 * was added is the read that trips `BLI_assert(topology_cache_is_available)` when the cache is not
 * refreshed in between (see #route_socket_to_root).
 *
 * NOTE: with asserts compiled out (a plain Release build, i.e. `NDEBUG`) the stale read is silent
 * and this test passes either way; it fails only in a build with asserts on -- `WITH_ASSERT_RELEASE`
 * (the Lite configuration) or a Debug one. The render is never run: a unit test binary has no GPU
 * context, which the render asserts on before it does anything.
 */
TEST_F(MaterialBakeTest, a_source_in_the_root_tree_attaches_without_an_assert)
{
  bNodeTree &tree = *material->nodetree;
  ChannelUnavailableReason reason = ChannelUnavailableReason::None;
  const bNode *principled = BKE_paint_material_principled_find(*material, reason);
  ASSERT_NE(principled, nullptr);
  bNode &principled_mutable = const_cast<bNode &>(*principled);

  const float blank[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *image = BKE_image_add_generated(
      bmain, 8, 8, "Map", 32, false, IMA_GENTYPE_BLANK, blank, false, false, false);
  ASSERT_NE(image, nullptr);
  bNode *texture = bke::node_add_static_node(nullptr, tree, SH_NODE_TEX_IMAGE);
  ASSERT_NE(texture, nullptr);
  texture->id = &image->id;
  bke::node_add_link(
      tree,
      *texture,
      *bke::node_find_socket(*texture, SOCK_OUT, "Color"_ustr),
      principled_mutable,
      *bke::node_find_socket(principled_mutable, SOCK_IN, "Base Color"_ustr));

  /* The images bake job's own call: a plain texture is an Image resolution, which this argument
   * turns into a request to render. */
  const MaterialSourceResolve resolve = BKE_paint_material_source_resolve(material);
  ASSERT_EQ(resolve.channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR], ChannelResolution::Image);
  Vector<BakeSocketRequest> requests;
  Vector<int> request_channels;
  ASSERT_TRUE(bake_channel_requests_build(
      *material, resolve, /*include_image_resolution=*/true, requests, request_channels, false));
  ASSERT_EQ(requests.size(), 1);
  EXPECT_EQ(request_channels[0], PAINT_MATERIAL_CHANNEL_BASE_COLOR);

  /* The precondition of the defect: the source is a socket of the tree the AOVs go into, not one
   * of a group nested in it. */
  tree.ensure_topology_cache();
  ASSERT_NE(requests[0].source, nullptr);
  EXPECT_EQ(requests[0].source->owner_node().type_legacy, SH_NODE_TEX_IMAGE);
  EXPECT_TRUE(requests[0].group_path.is_empty());

  ASSERT_TRUE(bake_requests_attach(*bmain, tree, requests));

  /* The attach ran to its end rather than stopping at the first request: one AOV per request. */
  int aovs = 0;
  for (const bNode &node : tree.nodes) {
    if (node.type_legacy == SH_NODE_OUTPUT_AOV) {
      aovs++;
    }
  }
  EXPECT_EQ(aovs, int(requests.size()));
}

/**
 * The material the shader-bake builds for a node-group filter wires the convention by name: the
 * definition names its sockets `Input` and `Result`, and the instance's identifiers are the
 * generated `Socket_<n>`, so the resolver has to reach the name fallback the identifier-first
 * lookup takes. The links are read off the built material -- the input image feeds the instance's
 * `Input`, and the instance's `Result` lands on the Principled's Base Color -- the real wiring,
 * not a copy of the lookup. Without the name fallback both sockets are found by nothing and the
 * ask renders the black fallback instead.
 */
TEST_F(MaterialBakeTest, node_group_filter_wires_the_convention_by_name)
{
  /* The definition the row would read: one Color `Input` and one Color `Result`, whose instance
   * identifiers are the generated `Socket_<n>`, not the names. */
  bNodeTree *tree = bke::node_tree_add_tree(bmain, "NG Filter Bake", "ShaderNodeTree");
  ASSERT_NE(tree, nullptr);
  tree->tree_interface.add_socket(
      "Input", "", "NodeSocketColor", NODE_INTERFACE_SOCKET_INPUT, nullptr);
  tree->tree_interface.add_socket(
      "Result", "", "NodeSocketColor", NODE_INTERFACE_SOCKET_OUTPUT, nullptr);

  const float blank[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *input_image = BKE_image_add_generated(
      bmain, 8, 8, "NG Filter Input", 32, false, IMA_GENTYPE_BLANK, blank, false, false, false);
  ASSERT_NE(input_image, nullptr);

  PaintLayerShaderBakeRequest request;
  request.tree = tree;
  float pixels[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  PaintLayerShaderBakeOutput output;
  output.channel = -1;
  output.pixels = pixels;
  Material *built = blender::ed::render::paint_layers_shader_bake_backend_material_build(
      *bmain, request, input_image, Span<const PaintLayerShaderBakeOutput>(&output, 1));
  ASSERT_NE(built, nullptr);
  ASSERT_NE(built->nodetree, nullptr);

  /* The instance is the only group node the temporary material carries; its sockets are the
   * definition's interface, named `Input` and `Result`, identified `Socket_<n>`. */
  bNode *instance = nullptr;
  for (bNode &node : built->nodetree->nodes) {
    if (node.is_group()) {
      instance = &node;
    }
  }
  ASSERT_NE(instance, nullptr);
  built->nodetree->ensure_topology_cache();

  const bNodeSocket *input_in = nullptr;
  for (const bNodeSocket *socket : instance->input_sockets()) {
    if (blender::StringRef(socket->name) == "Input") {
      input_in = socket;
    }
  }
  ASSERT_NE(input_in, nullptr);
  EXPECT_TRUE(input_in->is_directly_linked()) << "the input image feeds the instance's `Input`";

  const bNodeSocket *result_out = nullptr;
  for (const bNodeSocket *socket : instance->output_sockets()) {
    if (blender::StringRef(socket->name) == "Result") {
      result_out = socket;
    }
  }
  ASSERT_NE(result_out, nullptr);

  /* The one-answer contract lands `Result` on the Base Color: the ask carries no alpha, so the
   * link is the straight one, not a Compose carrier, and the black fallback stays unused. */
  const bNode *principled = nullptr;
  for (const bNode &node : built->nodetree->nodes) {
    if (node.type_legacy == SH_NODE_BSDF_PRINCIPLED) {
      principled = &node;
    }
  }
  ASSERT_NE(principled, nullptr);
  const bNodeSocket *base_color = bke::node_find_socket(*principled, SOCK_IN, "Base Color"_ustr);
  ASSERT_NE(base_color, nullptr);
  ASSERT_TRUE(base_color->is_directly_linked()) << "the black fallback must not be used";
  const bNodeLink &link = *base_color->directly_linked_links()[0];
  EXPECT_EQ(link.fromnode, instance);
  EXPECT_EQ(link.fromsock, result_out);

  /* The built material holds a user on the definition and on the input image; free it here so the
   * users drop before the fixture's main is freed. */
  BKE_id_free(bmain, built);
}

/**
 * The node-group generator's global tail in the bake: the CPU-preview material reads the same
 * `global_blur / global_balance / global_contrast / global_invert` the viewport graph does. With a
 * blur the ask builds nine instances (the main tap plus a 3x3 ring), averages their `Fac`, remaps
 * it and -- with the invert on -- flips it before the channel's ramp tail. With the neutral
 * defaults only the main instance is built and the tail reads its `Fac` straight.
 */
TEST_F(MaterialBakeTest, node_group_generator_applies_the_global_tail)
{
  bNodeTree *tree = bke::node_tree_add_tree(bmain, "NG Generator Bake", "ShaderNodeTree");
  ASSERT_NE(tree, nullptr);
  tree->tree_interface.add_socket(
      "Coordinate", "", "NodeSocketVector", NODE_INTERFACE_SOCKET_INPUT, nullptr);
  tree->tree_interface.add_socket(
      "Fac", "", "NodeSocketFloat", NODE_INTERFACE_SOCKET_OUTPUT, nullptr);

  const auto add_float = [](IDProperty *group, const char *name, const float value) {
    IDPropertyTemplate template_value{};
    template_value.f = value;
    IDP_AddToGroup(group, IDP_New(IDP_FLOAT, &template_value, name));
  };
  const auto add_bool = [](IDProperty *group, const char *name, const bool value) {
    IDPropertyTemplate template_value{};
    template_value.i = value ? 1 : 0;
    IDP_AddToGroup(group, IDP_New(IDP_BOOLEAN, &template_value, name));
  };
  const auto source_node = [](const bNodeSocket &socket) -> const bNode * {
    if (!socket.is_directly_linked()) {
      return nullptr;
    }
    return socket.directly_linked_links()[0]->fromnode;
  };

  IDPropertyTemplate group_template{};
  IDProperty *parameters = IDP_New(IDP_GROUP, &group_template, "parameters");
  ASSERT_NE(parameters, nullptr);
  add_float(parameters, "global_blur", 0.5f);
  add_float(parameters, "global_balance", 0.75f);
  add_float(parameters, "global_contrast", 0.5f);
  add_bool(parameters, "global_invert", true);

  float pixels[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  PaintLayerShaderBakeOutput output;
  output.channel = PAINT_MATERIAL_CHANNEL_BASE_COLOR;
  output.pixels = pixels;

  PaintLayerShaderBakeRequest request;
  request.tree = tree;
  request.parameters = parameters;
  request.generator = true;

  Material *built = blender::ed::render::paint_layers_shader_bake_backend_material_build(
      *bmain, request, nullptr, Span<const PaintLayerShaderBakeOutput>(&output, 1));
  ASSERT_NE(built, nullptr);
  ASSERT_NE(built->nodetree, nullptr);
  built->nodetree->ensure_topology_cache();

  /* Nine taps: the main instance and the eight neighbours. */
  int group_instances = 0;
  int math_add = 0;
  int math_divide = 0;
  int math_subtract = 0;
  const bNode *principled = nullptr;
  for (const bNode &node : built->nodetree->nodes) {
    if (node.is_group()) {
      group_instances++;
    }
    if (node.type_legacy == SH_NODE_BSDF_PRINCIPLED) {
      principled = &node;
    }
    if (node.type_legacy == SH_NODE_MATH) {
      if (node.custom1 == NODE_MATH_ADD) {
        math_add++;
      }
      else if (node.custom1 == NODE_MATH_DIVIDE) {
        math_divide++;
      }
      else if (node.custom1 == NODE_MATH_SUBTRACT) {
        math_subtract++;
      }
    }
  }
  EXPECT_EQ(group_instances, 9);
  EXPECT_GT(math_add, 0) << "the nine taps are summed with Math Add nodes";
  EXPECT_GT(math_divide, 0) << "the range remap divides by the span";
  EXPECT_GT(math_subtract, 0);

  ASSERT_NE(principled, nullptr);
  const bNodeSocket *base_color = bke::node_find_socket(*principled, SOCK_IN, "Base Color"_ustr);
  ASSERT_NE(base_color, nullptr);
  ASSERT_TRUE(base_color->is_directly_linked());

  /* Base Color rides the colour channel's Compose carrier, whose colour is the channel's ramp
   * tail, whose Value is the final global result: the invert is the last Math Subtract on the
   * way, not the instance's raw Fac. */
  const bNode *compose = source_node(*base_color);
  ASSERT_NE(compose, nullptr);
  ASSERT_EQ(compose->type_legacy, SH_NODE_COMPOSE_COLOR_ALPHA);
  const bNodeSocket *compose_color =
      bke::node_find_socket(*compose, SOCK_IN, "Color"_ustr);
  ASSERT_NE(compose_color, nullptr);
  const bNode *tail = source_node(*compose_color);
  ASSERT_NE(tail, nullptr);
  ASSERT_EQ(tail->type_legacy, SH_NODE_MAP_RANGE);
  const bNodeSocket *tail_value = bke::node_find_socket(*tail, SOCK_IN, "Value"_ustr);
  ASSERT_NE(tail_value, nullptr);
  const bNode *tail_source = source_node(*tail_value);
  ASSERT_NE(tail_source, nullptr);
  EXPECT_FALSE(tail_source->is_group()) << "the raw instance Fac must not feed the tail";
  ASSERT_EQ(tail_source->type_legacy, SH_NODE_MATH);
  EXPECT_EQ(tail_source->custom1, NODE_MATH_SUBTRACT) << "the final invert step";
  const bNodeSocket *invert_input = bke::node_find_socket(*tail_source, SOCK_IN, "Value"_ustr);
  ASSERT_NE(invert_input, nullptr);
  const bNode *invert_one = source_node(*invert_input);
  ASSERT_NE(invert_one, nullptr);
  ASSERT_EQ(invert_one->type_legacy, SH_NODE_VALUE);
  EXPECT_FLOAT_EQ(
      static_cast<const bNodeSocketValueFloat *>(
          bke::node_find_socket(*invert_one, SOCK_OUT, "Value"_ustr)->default_value)->value,
      1.0f);

  BKE_id_free(bmain, built);

  /* The neutral tail: only the main instance, no extra nodes, and the ramp tail reads its Fac
   * directly. */
  IDProperty *neutral = IDP_New(IDP_GROUP, &group_template, "parameters");
  ASSERT_NE(neutral, nullptr);
  add_float(neutral, "global_blur", 0.0f);
  add_float(neutral, "global_balance", 0.5f);
  add_float(neutral, "global_contrast", 0.0f);
  add_bool(neutral, "global_invert", false);
  request.parameters = neutral;

  Material *neutral_built = blender::ed::render::paint_layers_shader_bake_backend_material_build(
      *bmain, request, nullptr, Span<const PaintLayerShaderBakeOutput>(&output, 1));
  ASSERT_NE(neutral_built, nullptr);
  ASSERT_NE(neutral_built->nodetree, nullptr);
  neutral_built->nodetree->ensure_topology_cache();

  int neutral_groups = 0;
  const bNode *neutral_principled = nullptr;
  for (const bNode &node : neutral_built->nodetree->nodes) {
    if (node.is_group()) {
      neutral_groups++;
    }
    if (node.type_legacy == SH_NODE_BSDF_PRINCIPLED) {
      neutral_principled = &node;
    }
  }
  EXPECT_EQ(neutral_groups, 1) << "a neutral tail builds no blur taps";

  ASSERT_NE(neutral_principled, nullptr);
  const bNodeSocket *neutral_base = bke::node_find_socket(
      *neutral_principled, SOCK_IN, "Base Color"_ustr);
  ASSERT_NE(neutral_base, nullptr);
  ASSERT_TRUE(neutral_base->is_directly_linked());
  const bNode *neutral_compose = source_node(*neutral_base);
  ASSERT_NE(neutral_compose, nullptr);
  ASSERT_EQ(neutral_compose->type_legacy, SH_NODE_COMPOSE_COLOR_ALPHA);
  const bNodeSocket *neutral_compose_color = bke::node_find_socket(
      *neutral_compose, SOCK_IN, "Color"_ustr);
  ASSERT_NE(neutral_compose_color, nullptr);
  const bNode *neutral_tail = source_node(*neutral_compose_color);
  ASSERT_NE(neutral_tail, nullptr);
  ASSERT_EQ(neutral_tail->type_legacy, SH_NODE_MAP_RANGE);
  const bNodeSocket *neutral_tail_value = bke::node_find_socket(
      *neutral_tail, SOCK_IN, "Value"_ustr);
  ASSERT_NE(neutral_tail_value, nullptr);
  const bNode *neutral_tail_source = source_node(*neutral_tail_value);
  ASSERT_NE(neutral_tail_source, nullptr);
  EXPECT_TRUE(neutral_tail_source->is_group())
      << "the neutral tail reads the instance's Fac directly";

  BKE_id_free(bmain, neutral_built);
  IDP_FreeProperty(neutral);
  IDP_FreeProperty(parameters);
}

TEST(EffectFieldFormatTest, field_pair_is_rg32f_half_of_rgba32f)
{
  using namespace blender::ed::material_combined;
  EXPECT_EQ(effect_field_texture_format, gpu::TextureFormat::SFLOAT_32_32);
  const int field_bytes = gpu::to_bytesize(gpu::to_data_format(effect_field_texture_format));
  const int rgba_bytes = gpu::to_bytesize(
      gpu::to_data_format(gpu::TextureFormat::SFLOAT_32_32_32_32));
  EXPECT_EQ(field_bytes, 8);
  EXPECT_EQ(field_bytes * 2, rgba_bytes);

  /* The 4K accounting: a canvas of 4096 x 4096 texels, two halves a pair. */
  const int64_t canvas_texels = int64_t(4096) * 4096;
  EXPECT_EQ(canvas_texels * field_bytes * 2, int64_t(2) * 128 * 1024 * 1024);
  EXPECT_EQ(canvas_texels * rgba_bytes * 2, int64_t(2) * 256 * 1024 * 1024);
}

/**
 * The Color Match's reduction pair holds only levels 1 and up -- level 0 is the job's own input
 * texture -- so its halves are the canvas halved, not the whole canvas. A 4K reduce pair drops from
 * 2 x 256 MiB to 2 x 64 MiB. The ceil allocation keeps an odd canvas's last texel addressable; the
 * levels themselves are dispatched at the floor shift, so a 4095 canvas allocates 2048 but writes at
 * most 2047. The size is a named helper both dispatchers allocate through, so this pins what the
 * accounting there claims.
 */
TEST(EffectFieldFormatTest, reduce_pair_is_half_canvas)
{
  using namespace blender::ed::material_combined;
  const int rgba_bytes = gpu::to_bytesize(
      gpu::to_data_format(gpu::TextureFormat::SFLOAT_32_32_32_32));
  EXPECT_EQ(rgba_bytes, 16);

  /* A 4K canvas: level 1 is 2048 x 2048 texels, two halves. */
  const int2 reduce_4k = effect_reduce_texture_size(int2(4096, 4096));
  EXPECT_EQ(reduce_4k.x, 2048);
  EXPECT_EQ(reduce_4k.y, 2048);
  const int64_t reduce_4k_bytes = int64_t(reduce_4k.x) * reduce_4k.y * rgba_bytes * 2;
  EXPECT_EQ(reduce_4k_bytes, int64_t(128) * 1024 * 1024);
  /* The canvas-sized pair the reduce used to hold, for the contrast the saving is measured by. */
  const int64_t canvas_pair_bytes = int64_t(4096) * 4096 * rgba_bytes * 2;
  EXPECT_EQ(canvas_pair_bytes, int64_t(512) * 1024 * 1024);

  /* An odd canvas ceils up so its last texel is addressable, though the level dispatch floors. */
  const int2 reduce_odd = effect_reduce_texture_size(int2(4095, 4095));
  EXPECT_EQ(reduce_odd.x, 2048);
  EXPECT_EQ(reduce_odd.y, 2048);
  EXPECT_GT(reduce_odd.x, 4095 >> 1);

  /* A one-texel canvas still asks for a valid texture. */
  const int2 reduce_one = effect_reduce_texture_size(int2(1, 1));
  EXPECT_EQ(reduce_one.x, 1);
  EXPECT_EQ(reduce_one.y, 1);
}

/**
 * The shader bake fills one square set of images, which a shared UV stack can take. The decision is
 * the one #paint_layers_freeze_job_start makes before it starts the bake.
 */
TEST_F(MaterialBakeTest, freeze_can_use_shader_bake_for_a_shared_uv_stack)
{
  Material *layered = add_shared_uv_layered_material("SharedUV");
  ASSERT_NE(layered, nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *layered));
  ASSERT_FALSE(BKE_paint_layers_stack_object_dependent(*layered));

  PaintLayersFreezeState *state = BKE_paint_layers_freeze_state_create(
      *bmain, *layered, PaintLayersFreezeBackend::ShaderBake);
  ASSERT_NE(state, nullptr);
  ASSERT_FALSE(BKE_paint_layers_freeze_state_finished(*state));
  ASSERT_FALSE(BKE_paint_layers_freeze_state_per_object(*state));
  EXPECT_TRUE(paint_layers_freeze_can_use_shader_bake(*layered, *state));

  BKE_paint_layers_freeze_state_abort(*state);
  BKE_paint_layers_freeze_state_free(*state);
}

/**
 * A per-object state is filled by the shader bake too: one surface render per object tile instead of
 * one square set. The decision is still the one #paint_layers_freeze_job_start makes before it
 * starts the bake, so it only requires the state to be waiting for its bake.
 */
TEST_F(MaterialBakeTest, freeze_can_use_shader_bake_for_a_per_object_state)
{
  Material *shared = add_shared_uv_layered_material("SharedRef");
  ASSERT_NE(shared, nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *shared));
  PaintLayersFreezeState *shared_state = BKE_paint_layers_freeze_state_create(
      *bmain, *shared, PaintLayersFreezeBackend::ShaderBake);
  ASSERT_NE(shared_state, nullptr);
  ASSERT_FALSE(BKE_paint_layers_freeze_state_finished(*shared_state));
  ASSERT_FALSE(BKE_paint_layers_freeze_state_per_object(*shared_state));
  EXPECT_TRUE(paint_layers_freeze_can_use_shader_bake(*shared, *shared_state));

  /* A Mesh Map row reads the owning object's geometry atlas: the stack cannot be one shared image.
   * One mesh object uses it below, so the preparation lays a per-object block. */
  Material *per_object = add_material_with_principled("PerObject");
  per_object->paint_layers_flag |= MA_PAINT_LAYERED;
  MaterialPaintLayer *row = BKE_paint_layers_add(
      *per_object, "Mesh Map", nullptr, PaintLayerPlace::Above);
  ASSERT_NE(row, nullptr);
  row->source = MA_PAINT_LAYER_SOURCE_MESH_MAP;
  row->mesh_map_type = MA_MESH_MAP_AO;
  ASSERT_NE(BKE_paint_layers_channel_add(
                *per_object, row, PAINT_MATERIAL_CHANNEL_BASE_COLOR),
            nullptr);
  const float color[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *image = BKE_image_add_generated(
      bmain, 8, 8, "MeshMap", 32, false, IMA_GENTYPE_BLANK, color, false, false, false);
  ASSERT_NE(image, nullptr);
  ASSERT_TRUE(
      BKE_paint_layers_channel_set_image(*per_object, row, PAINT_MATERIAL_CHANNEL_BASE_COLOR, image));
  /* One mesh object uses the material so the per-object preparation has a block to lay. */
  Object *object = BKE_object_add_only_object(bmain, OB_MESH, "PerObjectMesh");
  ASSERT_NE(object, nullptr);
  Mesh *mesh = BKE_mesh_add(bmain, "PerObjectMesh");
  ASSERT_NE(mesh, nullptr);
  object->data = &mesh->id;
  id_us_plus(&mesh->id);
  BKE_object_material_assign(bmain, object, per_object, 1, BKE_MAT_ASSIGN_OBDATA);
  /* The atlas makes the row build a real image node, so the stack regenerates like a live one. */
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*per_object, MA_MESH_MAP_AO, image));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *per_object));
  ASSERT_TRUE(BKE_paint_layers_stack_object_dependent(*per_object));

  PaintLayersFreezeState *per_object_state = BKE_paint_layers_freeze_state_create(
      *bmain, *per_object, PaintLayersFreezeBackend::ShaderBake);
  ASSERT_NE(per_object_state, nullptr);
  ASSERT_FALSE(BKE_paint_layers_freeze_state_finished(*per_object_state));
  EXPECT_TRUE(BKE_paint_layers_freeze_state_per_object(*per_object_state));
  /* A prepared per-object state is a shader-bake candidate; the object targets are what the editor
   * then renders one by one. */
  EXPECT_TRUE(paint_layers_freeze_can_use_shader_bake(*per_object, *per_object_state));

  /* A state that already finished cannot take a bake. */
  BKE_paint_layers_freeze_state_abort(*per_object_state);
  ASSERT_TRUE(BKE_paint_layers_freeze_state_finished(*per_object_state));
  EXPECT_FALSE(paint_layers_freeze_can_use_shader_bake(*per_object, *per_object_state));

  BKE_paint_layers_freeze_state_free(*per_object_state);
  BKE_paint_layers_freeze_state_abort(*shared_state);
  BKE_paint_layers_freeze_state_free(*shared_state);
}

/**
 * The retarget rewires every coordinate source of a copy and leaves the material the user owns
 * alone: the copy's Texture Coordinate consumers read the proxy's attributes, the original keeps
 * its links. No render is involved.
 */
TEST_F(MaterialBakeTest, retarget_replaces_texcoord_outputs_without_touching_the_source)
{
  bNodeTree &tree = *material->nodetree;
  bNode *tex_coord = bke::node_add_static_node(nullptr, tree, SH_NODE_TEX_COORD);
  ASSERT_NE(tex_coord, nullptr);

  struct ExpectedOutput {
    const char *socket;
    const char *attribute;
  };
  const ExpectedOutput expected[] = {
      {"Object", "paint_bake_position"},
      {"Generated", "paint_bake_generated"},
      {"UV", "paint_bake_uv"},
      {"Normal", "paint_bake_normal"},
  };
  for (const ExpectedOutput &output : expected) {
    bNodeSocket *from = nullptr;
    for (bNodeSocket &socket : tex_coord->outputs) {
      if (STREQ(socket.identifier, output.socket)) {
        from = &socket;
      }
    }
    ASSERT_NE(from, nullptr) << output.socket;
    bNode *aov = bke::node_add_static_node(nullptr, tree, SH_NODE_OUTPUT_AOV);
    ASSERT_NE(aov, nullptr);
    bNodeSocket *to = bke::node_find_socket(*aov, SOCK_IN, "Color"_ustr);
    ASSERT_NE(to, nullptr);
    bke::node_add_link(tree, *tex_coord, *from, *aov, *to);
  }
  /* A second consumer of one output: the retarget has to relink both, and share one Attribute
   * node between them rather than making one per link. */
  {
    bNodeSocket *uv_out = nullptr;
    for (bNodeSocket &socket : tex_coord->outputs) {
      if (STREQ(socket.identifier, "UV")) {
        uv_out = &socket;
      }
    }
    ASSERT_NE(uv_out, nullptr);
    bNode *aov = bke::node_add_static_node(nullptr, tree, SH_NODE_OUTPUT_AOV);
    ASSERT_NE(aov, nullptr);
    bke::node_add_link(
        tree, *tex_coord, *uv_out, *aov, *bke::node_find_socket(*aov, SOCK_IN, "Color"_ustr));
  }
  /* A node whose `id` is not a node tree (a Texture Image holds an Image): the group walk must not
   * cast it. */
  const float blank[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *image = BKE_image_add_generated(
      bmain, 8, 8, "RetargetImage", 32, false, IMA_GENTYPE_BLANK, blank, false, false, false);
  ASSERT_NE(image, nullptr);
  bNode *texture = bke::node_add_static_node(nullptr, tree, SH_NODE_TEX_IMAGE);
  ASSERT_NE(texture, nullptr);
  texture->id = &image->id;

  /* Five links from the coordinate node, and no attribute node yet. */
  int tex_coord_links = 0;
  for (const bNodeLink &link : tree.links) {
    tex_coord_links += link.fromnode == tex_coord ? 1 : 0;
  }
  EXPECT_EQ(tex_coord_links, 5);

  Material *copy = id_cast<Material *>(BKE_id_copy_ex(nullptr,
                                                      &material->id,
                                                      nullptr,
                                                      LIB_ID_CREATE_LOCAL |
                                                          LIB_ID_COPY_LOCALIZE |
                                                          LIB_ID_COPY_NO_ANIMDATA));
  ASSERT_NE(copy, nullptr);
  ASSERT_NE(copy->nodetree, nullptr);
  ASSERT_TRUE(bake_surface_coordinates_retarget(*bmain, *copy));

  /* Every expected attribute exists, geometry-typed, and no link leaves a Texture Coordinate node
   * for one of the four outputs any more. */
  Vector<StringRefNull> attributes;
  for (const bNode &node : copy->nodetree->nodes) {
    if (node.type_legacy == SH_NODE_ATTRIBUTE) {
      const NodeShaderAttribute *storage = static_cast<const NodeShaderAttribute *>(node.storage);
      ASSERT_NE(storage, nullptr);
      EXPECT_EQ(storage->type, int(SHD_ATTRIBUTE_GEOMETRY));
      attributes.append(StringRefNull(storage->name));
    }
  }
  EXPECT_EQ(attributes.size(), 4);
  for (const ExpectedOutput &output : expected) {
    EXPECT_TRUE(attributes.contains(StringRefNull(output.attribute))) << output.attribute;
    bool still_linked = false;
    for (const bNodeLink &link : copy->nodetree->links) {
      if (link.fromnode != nullptr && link.fromnode->type_legacy == SH_NODE_TEX_COORD &&
          STREQ(link.fromsock->identifier, output.socket))
      {
        still_linked = true;
      }
    }
    EXPECT_FALSE(still_linked) << output.socket;
  }
  /* The consumers moved to the Attribute nodes: each AOV's Color input now starts at one, and the
   * two UV consumers share one Attribute node. */
  int rewired = 0;
  for (const bNodeLink &link : copy->nodetree->links) {
    if (link.fromnode != nullptr && link.fromnode->type_legacy == SH_NODE_ATTRIBUTE) {
      rewired++;
    }
  }
  EXPECT_EQ(rewired, 5);

  /* The user's tree is untouched: the links and the absence of attribute nodes are as built. */
  tex_coord_links = 0;
  int source_attributes = 0;
  for (const bNodeLink &link : tree.links) {
    tex_coord_links += link.fromnode == tex_coord ? 1 : 0;
  }
  for (const bNode &node : tree.nodes) {
    source_attributes += node.type_legacy == SH_NODE_ATTRIBUTE ? 1 : 0;
  }
  EXPECT_EQ(tex_coord_links, 5);
  EXPECT_EQ(source_attributes, 0);

  BKE_id_free(nullptr, &copy->id);
}

/** A linked Camera coordinate cannot be carried by the proxy: the retarget refuses, and the copy
 * it was asked to rewrite keeps its graph. */
TEST_F(MaterialBakeTest, retarget_refuses_a_camera_coordinate_and_leaves_the_copy_alone)
{
  bNodeTree &tree = *material->nodetree;
  bNode *tex_coord = bke::node_add_static_node(nullptr, tree, SH_NODE_TEX_COORD);
  ASSERT_NE(tex_coord, nullptr);
  bNodeSocket *camera = nullptr;
  for (bNodeSocket &socket : tex_coord->outputs) {
    if (STREQ(socket.identifier, "Camera")) {
      camera = &socket;
    }
  }
  ASSERT_NE(camera, nullptr);
  bNode *aov = bke::node_add_static_node(nullptr, tree, SH_NODE_OUTPUT_AOV);
  ASSERT_NE(aov, nullptr);
  bke::node_add_link(
      tree, *tex_coord, *camera, *aov, *bke::node_find_socket(*aov, SOCK_IN, "Color"_ustr));

  Material *copy = id_cast<Material *>(BKE_id_copy_ex(nullptr,
                                                      &material->id,
                                                      nullptr,
                                                      LIB_ID_CREATE_LOCAL |
                                                          LIB_ID_COPY_LOCALIZE |
                                                          LIB_ID_COPY_NO_ANIMDATA));
  ASSERT_NE(copy, nullptr);
  EXPECT_FALSE(bake_surface_coordinates_retarget(*bmain, *copy));

  int tex_links = 0;
  int attributes = 0;
  for (const bNodeLink &link : copy->nodetree->links) {
    tex_links += link.fromnode != nullptr && link.fromnode->type_legacy == SH_NODE_TEX_COORD ? 1 : 0;
  }
  for (const bNode &node : copy->nodetree->nodes) {
    attributes += node.type_legacy == SH_NODE_ATTRIBUTE ? 1 : 0;
  }
  EXPECT_EQ(tex_links, 1);
  EXPECT_EQ(attributes, 0);

  BKE_id_free(nullptr, &copy->id);
}

/** The material tree's Principled node, which the tests wire their normal chains into. */
static bNode *principled_node(bNodeTree &tree)
{
  for (bNode &node : tree.nodes) {
    if (node.type_legacy == SH_NODE_BSDF_PRINCIPLED) {
      return &node;
    }
  }
  return nullptr;
}

/** How many Attribute nodes of geometry type \a tree holds, appending their names. */
static int collect_geometry_attributes(const bNodeTree &tree, Vector<StringRefNull> &r_names)
{
  int count = 0;
  for (const bNode &node : tree.nodes) {
    if (node.type_legacy != SH_NODE_ATTRIBUTE || node.storage == nullptr) {
      continue;
    }
    const NodeShaderAttribute *storage = static_cast<const NodeShaderAttribute *>(node.storage);
    if (storage->type != SHD_ATTRIBUTE_GEOMETRY) {
      continue;
    }
    count++;
    r_names.append(StringRefNull(storage->name));
  }
  return count;
}

static int count_node_type(const bNodeTree &tree, const int type_legacy)
{
  int count = 0;
  for (const bNode &node : tree.nodes) {
    count += node.type_legacy == type_legacy ? 1 : 0;
  }
  return count;
}

/**
 * A tangent-space Normal Map is no longer a refusal: its output is the coefficients of the
 * surface's TBN frame, so each consumer is moved behind an inline `normalize(T*x + B*y + N*z)`
 * remap reading the proxy's tangent frame attributes. The source material keeps its own graph.
 */
TEST_F(MaterialBakeTest, retarget_remaps_a_tangent_space_normal_map_through_the_tbn)
{
  bNodeTree &tree = *material->nodetree;
  bNode *principled = principled_node(tree);
  ASSERT_NE(principled, nullptr);

  bNode *tex_coord = bke::node_add_static_node(nullptr, tree, SH_NODE_TEX_COORD);
  bNode *texture = bke::node_add_static_node(nullptr, tree, SH_NODE_TEX_IMAGE);
  bNode *normal_map = bke::node_add_static_node(nullptr, tree, SH_NODE_NORMAL_MAP);
  ASSERT_NE(tex_coord, nullptr);
  ASSERT_NE(texture, nullptr);
  ASSERT_NE(normal_map, nullptr);
  ASSERT_NE(normal_map->storage, nullptr);
  static_cast<NodeShaderNormalMap *>(normal_map->storage)->space = SHD_SPACE_TANGENT;

  const float blank[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *image = BKE_image_add_generated(
      bmain, 8, 8, "NormalMapImage", 32, false, IMA_GENTYPE_BLANK, blank, false, false, false);
  ASSERT_NE(image, nullptr);
  texture->id = &image->id;

  bke::node_add_link(tree,
                     *tex_coord,
                     *bke::node_find_socket(*tex_coord, SOCK_OUT, "UV"_ustr),
                     *texture,
                     *bke::node_find_socket(*texture, SOCK_IN, "Vector"_ustr));
  bke::node_add_link(tree,
                     *texture,
                     *bke::node_find_socket(*texture, SOCK_OUT, "Color"_ustr),
                     *normal_map,
                     *bke::node_find_socket(*normal_map, SOCK_IN, "Color"_ustr));
  bke::node_add_link(tree,
                     *normal_map,
                     *bke::node_find_socket(*normal_map, SOCK_OUT, "Normal"_ustr),
                     *principled,
                     *bke::node_find_socket(*principled, SOCK_IN, "Normal"_ustr));

  Material *copy = id_cast<Material *>(BKE_id_copy_ex(nullptr,
                                                      &material->id,
                                                      nullptr,
                                                      LIB_ID_CREATE_LOCAL |
                                                          LIB_ID_COPY_LOCALIZE |
                                                          LIB_ID_COPY_NO_ANIMDATA));
  ASSERT_NE(copy, nullptr);
  ASSERT_TRUE(bake_surface_coordinates_retarget(*bmain, *copy));

  bNode *copy_principled = principled_node(*copy->nodetree);
  ASSERT_NE(copy_principled, nullptr);
  const bNodeLink *to_normal = nullptr;
  for (const bNodeLink &link : copy->nodetree->links) {
    if (link.tonode == copy_principled && STREQ(link.tosock->identifier, "Normal")) {
      to_normal = &link;
    }
  }
  ASSERT_NE(to_normal, nullptr);
  ASSERT_NE(to_normal->fromnode, nullptr);
  EXPECT_EQ(to_normal->fromnode->type_legacy, SH_NODE_VECTOR_MATH);
  EXPECT_EQ(to_normal->fromnode->custom1, NODE_VECTOR_MATH_NORMALIZE);

  /* The remap reads the three TBN attributes and the coordinate rewire adds the UV one. */
  Vector<StringRefNull> attributes;
  EXPECT_EQ(collect_geometry_attributes(*copy->nodetree, attributes), 4);
  EXPECT_TRUE(attributes.contains(StringRefNull("paint_bake_tangent")));
  EXPECT_TRUE(attributes.contains(StringRefNull("paint_bake_normal")));
  EXPECT_TRUE(attributes.contains(StringRefNull("paint_bake_tangent_sign")));
  EXPECT_TRUE(attributes.contains(StringRefNull("paint_bake_uv")));
  EXPECT_EQ(count_node_type(*copy->nodetree, SH_NODE_SEPXYZ), 1);

  /* The Normal Map itself stays, feeding the remap's Separate XYZ. */
  EXPECT_EQ(count_node_type(*copy->nodetree, SH_NODE_NORMAL_MAP), 1);
  int normal_map_links = 0;
  for (const bNodeLink &link : copy->nodetree->links) {
    normal_map_links += link.fromnode != nullptr &&
                                link.fromnode->type_legacy == SH_NODE_NORMAL_MAP ?
                            1 :
                            0;
  }
  EXPECT_EQ(normal_map_links, 1);

  /* The user's tree is untouched: no remap nodes, and the Normal Map still feeds Principled. */
  Vector<StringRefNull> source_attributes;
  EXPECT_EQ(collect_geometry_attributes(tree, source_attributes), 0);
  EXPECT_EQ(count_node_type(tree, SH_NODE_VECTOR_MATH), 0);
  int source_normal_links = 0;
  for (const bNodeLink &link : tree.links) {
    source_normal_links += link.tonode == principled && STREQ(link.tosock->identifier, "Normal") ?
                              1 :
                              0;
  }
  EXPECT_EQ(source_normal_links, 1);

  BKE_id_free(nullptr, &copy->id);
}

/**
 * A Bump node goes through the same remap. Its relief strength is an approximation on the proxy
 * (the height derivatives are taken in proxy UV space, not divided by the surface's |dPdu|/|dPdv|)
 * but the direction it perturbs is the surface's own.
 */
TEST_F(MaterialBakeTest, retarget_remaps_a_bump_chain_through_the_tbn)
{
  bNodeTree &tree = *material->nodetree;
  bNode *principled = principled_node(tree);
  ASSERT_NE(principled, nullptr);
  bNode *tex_coord = bke::node_add_static_node(nullptr, tree, SH_NODE_TEX_COORD);
  bNode *texture = bke::node_add_static_node(nullptr, tree, SH_NODE_TEX_IMAGE);
  bNode *bump = bke::node_add_static_node(nullptr, tree, SH_NODE_BUMP);
  ASSERT_NE(tex_coord, nullptr);
  ASSERT_NE(texture, nullptr);
  ASSERT_NE(bump, nullptr);

  const float blank[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *image = BKE_image_add_generated(
      bmain, 8, 8, "BumpImage", 32, false, IMA_GENTYPE_BLANK, blank, false, false, false);
  ASSERT_NE(image, nullptr);
  texture->id = &image->id;

  bke::node_add_link(tree,
                     *tex_coord,
                     *bke::node_find_socket(*tex_coord, SOCK_OUT, "UV"_ustr),
                     *texture,
                     *bke::node_find_socket(*texture, SOCK_IN, "Vector"_ustr));
  bke::node_add_link(tree,
                     *texture,
                     *bke::node_find_socket(*texture, SOCK_OUT, "Color"_ustr),
                     *bump,
                     *bke::node_find_socket(*bump, SOCK_IN, "Height"_ustr));
  bke::node_add_link(tree,
                     *bump,
                     *bke::node_find_socket(*bump, SOCK_OUT, "Normal"_ustr),
                     *principled,
                     *bke::node_find_socket(*principled, SOCK_IN, "Normal"_ustr));

  Material *copy = id_cast<Material *>(BKE_id_copy_ex(nullptr,
                                                      &material->id,
                                                      nullptr,
                                                      LIB_ID_CREATE_LOCAL |
                                                          LIB_ID_COPY_LOCALIZE |
                                                          LIB_ID_COPY_NO_ANIMDATA));
  ASSERT_NE(copy, nullptr);
  ASSERT_TRUE(bake_surface_coordinates_retarget(*bmain, *copy));

  bNode *copy_principled = principled_node(*copy->nodetree);
  ASSERT_NE(copy_principled, nullptr);
  const bNodeLink *to_normal = nullptr;
  for (const bNodeLink &link : copy->nodetree->links) {
    if (link.tonode == copy_principled && STREQ(link.tosock->identifier, "Normal")) {
      to_normal = &link;
    }
  }
  ASSERT_NE(to_normal, nullptr);
  ASSERT_NE(to_normal->fromnode, nullptr);
  EXPECT_EQ(to_normal->fromnode->type_legacy, SH_NODE_VECTOR_MATH);
  EXPECT_EQ(to_normal->fromnode->custom1, NODE_VECTOR_MATH_NORMALIZE);

  Vector<StringRefNull> attributes;
  EXPECT_EQ(collect_geometry_attributes(*copy->nodetree, attributes), 4);
  EXPECT_TRUE(attributes.contains(StringRefNull("paint_bake_tangent")));
  EXPECT_TRUE(attributes.contains(StringRefNull("paint_bake_normal")));
  EXPECT_TRUE(attributes.contains(StringRefNull("paint_bake_tangent_sign")));

  EXPECT_EQ(count_node_type(*copy->nodetree, SH_NODE_BUMP), 1);
  EXPECT_EQ(count_node_type(tree, SH_NODE_VECTOR_MATH), 0);

  BKE_id_free(nullptr, &copy->id);
}

/** An Object-space Normal Map is an absolute direction the proxy's plane cannot carry: refuse the
 * whole graph and leave the copy untouched. */
TEST_F(MaterialBakeTest, retarget_refuses_an_object_space_normal_map)
{
  bNodeTree &tree = *material->nodetree;
  bNode *normal_map = bke::node_add_static_node(nullptr, tree, SH_NODE_NORMAL_MAP);
  ASSERT_NE(normal_map, nullptr);
  ASSERT_NE(normal_map->storage, nullptr);
  static_cast<NodeShaderNormalMap *>(normal_map->storage)->space = SHD_SPACE_OBJECT;
  bNode *aov = bke::node_add_static_node(nullptr, tree, SH_NODE_OUTPUT_AOV);
  ASSERT_NE(aov, nullptr);
  bke::node_add_link(tree,
                     *normal_map,
                     *bke::node_find_socket(*normal_map, SOCK_OUT, "Normal"_ustr),
                     *aov,
                     *bke::node_find_socket(*aov, SOCK_IN, "Color"_ustr));

  Material *copy = id_cast<Material *>(BKE_id_copy_ex(nullptr,
                                                      &material->id,
                                                      nullptr,
                                                      LIB_ID_CREATE_LOCAL |
                                                          LIB_ID_COPY_LOCALIZE |
                                                          LIB_ID_COPY_NO_ANIMDATA));
  ASSERT_NE(copy, nullptr);
  EXPECT_FALSE(bake_surface_coordinates_retarget(*bmain, *copy));

  Vector<StringRefNull> attributes;
  EXPECT_EQ(collect_geometry_attributes(*copy->nodetree, attributes), 0);
  EXPECT_EQ(count_node_type(*copy->nodetree, SH_NODE_VECTOR_MATH), 0);
  int normal_map_links = 0;
  for (const bNodeLink &link : copy->nodetree->links) {
    normal_map_links += link.fromnode != nullptr &&
                                link.fromnode->type_legacy == SH_NODE_NORMAL_MAP ?
                            1 :
                            0;
  }
  EXPECT_EQ(normal_map_links, 1);
  BKE_id_free(nullptr, &copy->id);
}

/**
 * A Tangent node's UV-map output is the surface's world tangent, which the proxy carries as an
 * attribute; the radial/orco mode (the node's default) is not that frame and is tested separately.
 */
TEST_F(MaterialBakeTest, retarget_moves_a_uv_map_tangent_node_to_the_proxy_attribute)
{
  bNodeTree &tree = *material->nodetree;
  bNode *tangent = bke::node_add_static_node(nullptr, tree, SH_NODE_TANGENT);
  bNode *aov = bke::node_add_static_node(nullptr, tree, SH_NODE_OUTPUT_AOV);
  ASSERT_NE(tangent, nullptr);
  ASSERT_NE(aov, nullptr);
  ASSERT_NE(tangent->storage, nullptr);
  NodeShaderTangent *tangent_storage = static_cast<NodeShaderTangent *>(tangent->storage);
  tangent_storage->direction_type = SHD_TANGENT_UVMAP;
  tangent_storage->uv_map[0] = 0;
  bke::node_add_link(tree,
                     *tangent,
                     *bke::node_find_socket(*tangent, SOCK_OUT, "Tangent"_ustr),
                     *aov,
                     *bke::node_find_socket(*aov, SOCK_IN, "Color"_ustr));

  Material *copy = id_cast<Material *>(BKE_id_copy_ex(nullptr,
                                                      &material->id,
                                                      nullptr,
                                                      LIB_ID_CREATE_LOCAL |
                                                          LIB_ID_COPY_LOCALIZE |
                                                          LIB_ID_COPY_NO_ANIMDATA));
  ASSERT_NE(copy, nullptr);
  ASSERT_TRUE(bake_surface_coordinates_retarget(*bmain, *copy));

  const bNodeLink *to_color = nullptr;
  for (const bNode &node : copy->nodetree->nodes) {
    if (node.type_legacy != SH_NODE_OUTPUT_AOV) {
      continue;
    }
    for (const bNodeLink &link : copy->nodetree->links) {
      if (link.tonode == &node && STREQ(link.tosock->identifier, "Color")) {
        to_color = &link;
      }
    }
  }
  ASSERT_NE(to_color, nullptr);
  ASSERT_NE(to_color->fromnode, nullptr);
  EXPECT_EQ(to_color->fromnode->type_legacy, SH_NODE_ATTRIBUTE);
  const NodeShaderAttribute *storage = static_cast<const NodeShaderAttribute *>(
      to_color->fromnode->storage);
  ASSERT_NE(storage, nullptr);
  EXPECT_STREQ(storage->name, "paint_bake_tangent");

  BKE_id_free(nullptr, &copy->id);
}

/**
 * The generated Normal+Height layout links a Normal Map into the Bump's Normal input. That Bump's
 * output already perturbs a world-space normal, so re-reading it as tangent-space coefficients
 * would apply the TBN twice: the whole retarget refuses, atomically, and the copy stays as built.
 */
TEST_F(MaterialBakeTest, retarget_refuses_a_bump_with_a_linked_normal_input)
{
  bNodeTree &tree = *material->nodetree;
  bNode *principled = principled_node(tree);
  ASSERT_NE(principled, nullptr);
  bNode *normal_map = bke::node_add_static_node(nullptr, tree, SH_NODE_NORMAL_MAP);
  bNode *bump = bke::node_add_static_node(nullptr, tree, SH_NODE_BUMP);
  ASSERT_NE(normal_map, nullptr);
  ASSERT_NE(bump, nullptr);
  ASSERT_NE(normal_map->storage, nullptr);
  static_cast<NodeShaderNormalMap *>(normal_map->storage)->space = SHD_SPACE_TANGENT;

  bke::node_add_link(tree,
                     *normal_map,
                     *bke::node_find_socket(*normal_map, SOCK_OUT, "Normal"_ustr),
                     *bump,
                     *bke::node_find_socket(*bump, SOCK_IN, "Normal"_ustr));
  bke::node_add_link(tree,
                     *bump,
                     *bke::node_find_socket(*bump, SOCK_OUT, "Normal"_ustr),
                     *principled,
                     *bke::node_find_socket(*principled, SOCK_IN, "Normal"_ustr));

  Material *copy = id_cast<Material *>(BKE_id_copy_ex(nullptr,
                                                      &material->id,
                                                      nullptr,
                                                      LIB_ID_CREATE_LOCAL |
                                                          LIB_ID_COPY_LOCALIZE |
                                                          LIB_ID_COPY_NO_ANIMDATA));
  ASSERT_NE(copy, nullptr);
  EXPECT_FALSE(bake_surface_coordinates_retarget(*bmain, *copy));

  Vector<StringRefNull> attributes;
  EXPECT_EQ(collect_geometry_attributes(*copy->nodetree, attributes), 0);
  EXPECT_EQ(count_node_type(*copy->nodetree, SH_NODE_VECTOR_MATH), 0);
  bNode *copy_principled = principled_node(*copy->nodetree);
  ASSERT_NE(copy_principled, nullptr);
  const bNodeLink *to_normal = nullptr;
  for (const bNodeLink &link : copy->nodetree->links) {
    if (link.tonode == copy_principled && STREQ(link.tosock->identifier, "Normal")) {
      to_normal = &link;
    }
  }
  ASSERT_NE(to_normal, nullptr);
  ASSERT_NE(to_normal->fromnode, nullptr);
  EXPECT_EQ(to_normal->fromnode->type_legacy, SH_NODE_BUMP);

  BKE_id_free(nullptr, &copy->id);
}

/** A world-space Normal Map is an absolute direction, independent of the surface, so it is left as
 * it is rather than remapped. */
TEST_F(MaterialBakeTest, retarget_keeps_a_world_space_normal_map)
{
  bNodeTree &tree = *material->nodetree;
  bNode *normal_map = bke::node_add_static_node(nullptr, tree, SH_NODE_NORMAL_MAP);
  bNode *aov = bke::node_add_static_node(nullptr, tree, SH_NODE_OUTPUT_AOV);
  ASSERT_NE(normal_map, nullptr);
  ASSERT_NE(aov, nullptr);
  ASSERT_NE(normal_map->storage, nullptr);
  static_cast<NodeShaderNormalMap *>(normal_map->storage)->space = SHD_SPACE_WORLD;
  bke::node_add_link(tree,
                     *normal_map,
                     *bke::node_find_socket(*normal_map, SOCK_OUT, "Normal"_ustr),
                     *aov,
                     *bke::node_find_socket(*aov, SOCK_IN, "Color"_ustr));

  Material *copy = id_cast<Material *>(BKE_id_copy_ex(nullptr,
                                                      &material->id,
                                                      nullptr,
                                                      LIB_ID_CREATE_LOCAL |
                                                          LIB_ID_COPY_LOCALIZE |
                                                          LIB_ID_COPY_NO_ANIMDATA));
  ASSERT_NE(copy, nullptr);
  EXPECT_TRUE(bake_surface_coordinates_retarget(*bmain, *copy));

  Vector<StringRefNull> attributes;
  EXPECT_EQ(collect_geometry_attributes(*copy->nodetree, attributes), 0);
  EXPECT_EQ(count_node_type(*copy->nodetree, SH_NODE_VECTOR_MATH), 0);
  int normal_map_links = 0;
  for (const bNodeLink &link : copy->nodetree->links) {
    normal_map_links += link.fromnode != nullptr &&
                                link.fromnode->type_legacy == SH_NODE_NORMAL_MAP ?
                            1 :
                            0;
  }
  EXPECT_EQ(normal_map_links, 1);

  BKE_id_free(nullptr, &copy->id);
}

/** The Tangent node's radial/orco mode is not the surface's UV tangent: it is a refusal, and the
 * copy keeps its link. */
TEST_F(MaterialBakeTest, retarget_refuses_a_radial_tangent_node)
{
  bNodeTree &tree = *material->nodetree;
  bNode *tangent = bke::node_add_static_node(nullptr, tree, SH_NODE_TANGENT);
  bNode *aov = bke::node_add_static_node(nullptr, tree, SH_NODE_OUTPUT_AOV);
  ASSERT_NE(tangent, nullptr);
  ASSERT_NE(aov, nullptr);
  ASSERT_NE(tangent->storage, nullptr);
  static_cast<NodeShaderTangent *>(tangent->storage)->direction_type = SHD_TANGENT_RADIAL;
  bke::node_add_link(tree,
                     *tangent,
                     *bke::node_find_socket(*tangent, SOCK_OUT, "Tangent"_ustr),
                     *aov,
                     *bke::node_find_socket(*aov, SOCK_IN, "Color"_ustr));

  Material *copy = id_cast<Material *>(BKE_id_copy_ex(nullptr,
                                                      &material->id,
                                                      nullptr,
                                                      LIB_ID_CREATE_LOCAL |
                                                          LIB_ID_COPY_LOCALIZE |
                                                          LIB_ID_COPY_NO_ANIMDATA));
  ASSERT_NE(copy, nullptr);
  EXPECT_FALSE(bake_surface_coordinates_retarget(*bmain, *copy));
  Vector<StringRefNull> attributes;
  EXPECT_EQ(collect_geometry_attributes(*copy->nodetree, attributes), 0);
  BKE_id_free(nullptr, &copy->id);
}

/** EEVEE's New Geometry Tangent is the orco-radial tangent, not the surface's UV tangent the proxy
 * carries, so a linked one is a refusal and the copy keeps its link. */
TEST_F(MaterialBakeTest, retarget_refuses_a_new_geometry_tangent)
{
  bNodeTree &tree = *material->nodetree;
  bNode *geometry = bke::node_add_static_node(nullptr, tree, SH_NODE_NEW_GEOMETRY);
  bNode *aov = bke::node_add_static_node(nullptr, tree, SH_NODE_OUTPUT_AOV);
  ASSERT_NE(geometry, nullptr);
  ASSERT_NE(aov, nullptr);
  bNodeSocket *tangent_out = bke::node_find_socket(*geometry, SOCK_OUT, "Tangent"_ustr);
  ASSERT_NE(tangent_out, nullptr);
  bNodeSocket *color_in = bke::node_find_socket(*aov, SOCK_IN, "Color"_ustr);
  ASSERT_NE(color_in, nullptr);
  bke::node_add_link(tree, *geometry, *tangent_out, *aov, *color_in);

  Material *copy = id_cast<Material *>(BKE_id_copy_ex(nullptr,
                                                      &material->id,
                                                      nullptr,
                                                      LIB_ID_CREATE_LOCAL |
                                                          LIB_ID_COPY_LOCALIZE |
                                                          LIB_ID_COPY_NO_ANIMDATA));
  ASSERT_NE(copy, nullptr);
  EXPECT_FALSE(bake_surface_coordinates_retarget(*bmain, *copy));

  Vector<StringRefNull> attributes;
  EXPECT_EQ(collect_geometry_attributes(*copy->nodetree, attributes), 0);
  EXPECT_EQ(count_node_type(*copy->nodetree, SH_NODE_VECTOR_MATH), 0);

  const bNodeLink *to_color = nullptr;
  for (const bNode &node : copy->nodetree->nodes) {
    if (node.type_legacy != SH_NODE_OUTPUT_AOV) {
      continue;
    }
    for (const bNodeLink &link : copy->nodetree->links) {
      if (link.tonode == &node && STREQ(link.tosock->identifier, "Color")) {
        to_color = &link;
      }
    }
  }
  ASSERT_NE(to_color, nullptr);
  ASSERT_NE(to_color->fromnode, nullptr);
  EXPECT_EQ(to_color->fromnode->type_legacy, SH_NODE_NEW_GEOMETRY);

  BKE_id_free(nullptr, &copy->id);
}

/** A Tangent node in UV-map mode naming a specific map reads a map the proxy does not carry, so it
 * is a refusal too. */
TEST_F(MaterialBakeTest, retarget_refuses_a_tangent_node_with_a_named_uv_map)
{
  bNodeTree &tree = *material->nodetree;
  bNode *tangent = bke::node_add_static_node(nullptr, tree, SH_NODE_TANGENT);
  bNode *aov = bke::node_add_static_node(nullptr, tree, SH_NODE_OUTPUT_AOV);
  ASSERT_NE(tangent, nullptr);
  ASSERT_NE(aov, nullptr);
  ASSERT_NE(tangent->storage, nullptr);
  NodeShaderTangent *storage = static_cast<NodeShaderTangent *>(tangent->storage);
  storage->direction_type = SHD_TANGENT_UVMAP;
  STRNCPY(storage->uv_map, "OtherUV");
  bke::node_add_link(tree,
                     *tangent,
                     *bke::node_find_socket(*tangent, SOCK_OUT, "Tangent"_ustr),
                     *aov,
                     *bke::node_find_socket(*aov, SOCK_IN, "Color"_ustr));

  Material *copy = id_cast<Material *>(BKE_id_copy_ex(nullptr,
                                                      &material->id,
                                                      nullptr,
                                                      LIB_ID_CREATE_LOCAL |
                                                          LIB_ID_COPY_LOCALIZE |
                                                          LIB_ID_COPY_NO_ANIMDATA));
  ASSERT_NE(copy, nullptr);
  EXPECT_FALSE(bake_surface_coordinates_retarget(*bmain, *copy));
  Vector<StringRefNull> attributes;
  EXPECT_EQ(collect_geometry_attributes(*copy->nodetree, attributes), 0);
  BKE_id_free(nullptr, &copy->id);
}

/** The walk descends into a group tree reached through a group node, and only through a node that
 * really holds a #bNodeTree. */
TEST_F(MaterialBakeTest, retarget_reaches_a_nested_group_tree)
{
  bNodeTree *group_tree = bke::node_tree_add_tree(bmain, "NG Retarget", "ShaderNodeTree");
  ASSERT_NE(group_tree, nullptr);
  bNode *group_tex = bke::node_add_static_node(nullptr, *group_tree, SH_NODE_TEX_COORD);
  bNode *group_math = bke::node_add_static_node(nullptr, *group_tree, SH_NODE_VECTOR_MATH);
  ASSERT_NE(group_tex, nullptr);
  ASSERT_NE(group_math, nullptr);
  bNodeSocket *object_out = nullptr;
  for (bNodeSocket &socket : group_tex->outputs) {
    if (STREQ(socket.identifier, "Object")) {
      object_out = &socket;
    }
  }
  ASSERT_NE(object_out, nullptr);
  bNodeSocket *vector_in = bke::node_find_socket(*group_math, SOCK_IN, "Vector"_ustr);
  ASSERT_NE(vector_in, nullptr);
  bke::node_add_link(*group_tree, *group_tex, *object_out, *group_math, *vector_in);

  Material *copy = id_cast<Material *>(BKE_id_copy_ex(nullptr,
                                                      &material->id,
                                                      nullptr,
                                                      LIB_ID_CREATE_LOCAL |
                                                          LIB_ID_COPY_LOCALIZE |
                                                          LIB_ID_COPY_NO_ANIMDATA));
  ASSERT_NE(copy, nullptr);
  bNode *instance = bke::node_add_node(nullptr, *copy->nodetree, "ShaderNodeGroup"_ustr);
  ASSERT_NE(instance, nullptr);
  instance->id = &group_tree->id;
  ASSERT_TRUE(bake_surface_coordinates_retarget(*bmain, *copy));

  int group_attributes = 0;
  int group_tex_links = 0;
  for (const bNode &node : group_tree->nodes) {
    group_attributes += node.type_legacy == SH_NODE_ATTRIBUTE ? 1 : 0;
  }
  for (const bNodeLink &link : group_tree->links) {
    group_tex_links += link.fromnode != nullptr && link.fromnode->type_legacy == SH_NODE_TEX_COORD ?
                           1 :
                           0;
  }
  EXPECT_EQ(group_attributes, 1);
  EXPECT_EQ(group_tex_links, 0);

  instance->id = nullptr;
  BKE_id_free(nullptr, &copy->id);
}

/** The proxy carries the surface's coordinates as point attributes over a (w+1)x(h+1) grid. */
TEST_F(MaterialBakeTest, proxy_mesh_carries_the_surface_attributes)
{
  PaintMaterialCompositeSurface surface;
  surface.width = 2;
  surface.height = 2;
  surface.tile_number = PAINT_TILE_NUMBER_BASE;
  surface.object_to_world = math::from_location<float4x4>(float3(10.0f, 0.0f, 0.0f));
  for (const int y : IndexRange(2)) {
    for (const int x : IndexRange(2)) {
      surface.positions.append(float3(float(x), float(y), 0.0f));
      surface.generated_positions.append(float3(float(x) - 0.5f, float(y) - 0.5f, 0.0f));
      surface.normals.append(float3(0.0f, 0.0f, 1.0f));
      surface.tangents.append(float4(1.0f, 0.0f, 0.0f, -1.0f));
      surface.valid.append(1);
    }
  }

  Mesh *mesh = bake_surface_proxy_mesh(*bmain, surface);
  ASSERT_NE(mesh, nullptr);
  EXPECT_EQ(mesh->verts_num, 9);
  EXPECT_EQ(mesh->faces_num, 4);

  const bke::AttributeReader<float3> normal = mesh->attributes().lookup<float3>(
      "paint_bake_normal", bke::AttrDomain::Point);
  ASSERT_TRUE(normal);
  ASSERT_EQ(normal.varray.size(), int64_t(mesh->verts_num));
  EXPECT_FLOAT_EQ(normal.varray[0].z, 1.0f);
  EXPECT_FLOAT_EQ(normal.varray[0].x, 0.0f);

  /* The tangent frame travels in its own two attributes: a vector and the bitangent sign. */
  const bke::AttributeReader<float3> tangent = mesh->attributes().lookup<float3>(
      "paint_bake_tangent", bke::AttrDomain::Point);
  ASSERT_TRUE(tangent);
  ASSERT_EQ(tangent.varray.size(), int64_t(mesh->verts_num));
  EXPECT_FLOAT_EQ(tangent.varray[0].x, 1.0f);
  EXPECT_FLOAT_EQ(tangent.varray[0].y, 0.0f);
  const bke::AttributeReader<float> tangent_sign = mesh->attributes().lookup<float>(
      "paint_bake_tangent_sign", bke::AttrDomain::Point);
  ASSERT_TRUE(tangent_sign);
  ASSERT_EQ(tangent_sign.varray.size(), int64_t(mesh->verts_num));
  EXPECT_FLOAT_EQ(tangent_sign.varray[0], -1.0f);

  const bke::AttributeReader<float3> generated = mesh->attributes().lookup<float3>(
      "paint_bake_generated", bke::AttrDomain::Point);
  ASSERT_TRUE(generated);
  /* orco -0.5 maps to generated 0.25, the surface's `* 0.5 + 0.5`. */
  EXPECT_FLOAT_EQ(generated.varray[0].x, 0.25f);

  const bke::AttributeReader<float3> world = mesh->attributes().lookup<float3>(
      "paint_bake_world_position", bke::AttrDomain::Point);
  ASSERT_TRUE(world);
  /* The surface transform is a translation of 10 on X: object 0 becomes world 10. */
  EXPECT_FLOAT_EQ(world.varray[0].x, 10.0f);

  const bke::AttributeReader<float2> uv = mesh->attributes().lookup<float2>(
      "UVMap", bke::AttrDomain::Corner);
  ASSERT_TRUE(uv);
  EXPECT_FLOAT_EQ(uv.varray[0].x, 0.0f);
  EXPECT_FLOAT_EQ(uv.varray[13].x, 1.0f);

  /* Above the cap the caller gets null and stays on the CPU path. */
  PaintMaterialCompositeSurface too_large;
  too_large.width = BAKE_SURFACE_PROXY_MAX_SIDE + 1;
  too_large.height = 1;
  EXPECT_EQ(bake_surface_proxy_mesh(*bmain, too_large), nullptr);

  /* A cell touching an invalid texel is dropped, so the island's edge is not blended with zeros.
   * In a 3x3 grid the four cells around the center texel are the ones that touch it, leaving
   * five. */
  PaintMaterialCompositeSurface partial_surface;
  partial_surface.width = 3;
  partial_surface.height = 3;
  for (const int i : IndexRange(9)) {
    partial_surface.positions.append(float3(float(i), 0.0f, 0.0f));
    partial_surface.valid.append(1);
  }
  partial_surface.valid[4] = 0;
  Mesh *partial = bake_surface_proxy_mesh(*bmain, partial_surface);
  ASSERT_NE(partial, nullptr);
  EXPECT_EQ(partial->verts_num, 16);
  EXPECT_EQ(partial->faces_num, 5);
  /* A surface built by hand without tangents still carries the attributes, zeroed with a +1
   * sign, so the retarget's TBN remap never reads an out-of-range value. */
  const bke::AttributeReader<float3> partial_tangent = partial->attributes().lookup<float3>(
      "paint_bake_tangent", bke::AttrDomain::Point);
  ASSERT_TRUE(partial_tangent);
  EXPECT_EQ(partial_tangent.varray[0], float3(0.0f));
  const bke::AttributeReader<float> partial_sign = partial->attributes().lookup<float>(
      "paint_bake_tangent_sign", bke::AttrDomain::Point);
  ASSERT_TRUE(partial_sign);
  EXPECT_FLOAT_EQ(partial_sign.varray[0], 1.0f);
}

/**
 * The per-object batch admission is a pure decision: no window, GPU or DNA. The coordinator runs
 * #paint_layers_freeze_batch_precheck before it builds any surface and #paint_layers_freeze_batch_decide
 * with the build's answer afterwards; the CPU fallback is exactly a refusal.
 */
TEST(PaintLayersFreezeBatch, accepts_a_batch_the_proxy_can_hold)
{
  const PaintLayersFreezeBatchDecision decision = paint_layers_freeze_batch_decide(
      /*target_count=*/2, /*size=*/1024, /*retarget_supported=*/true, /*surfaces_built=*/true);
  EXPECT_TRUE(decision.shader);
  EXPECT_STREQ(decision.reason, "the object tiles fit the surface proxy memory budget");
}

/**
 * The pre-check is the decision without the surface-build gate: the coordinator runs it before any
 * surface is allocated, and a build failure is still refused afterwards.
 */
TEST(PaintLayersFreezeBatch, precheck_leaves_the_surface_gate_to_the_post_build_decision)
{
  EXPECT_TRUE(paint_layers_freeze_batch_precheck(/*target_count=*/1,
                                                 /*size=*/1024,
                                                 /*retarget_supported=*/true)
                  .shader);
  EXPECT_TRUE(paint_layers_freeze_batch_decide(1, 1024, true, /*surfaces_built=*/true).shader);
  const PaintLayersFreezeBatchDecision not_built = paint_layers_freeze_batch_decide(
      1, 1024, true, /*surfaces_built=*/false);
  EXPECT_FALSE(not_built.shader);
  EXPECT_STREQ(not_built.reason, "a surface could not be built");
}

TEST(PaintLayersFreezeBatch, refuses_an_empty_batch)
{
  const PaintLayersFreezeBatchDecision decision = paint_layers_freeze_batch_decide(
      0, 1024, true, true);
  EXPECT_FALSE(decision.shader);
  EXPECT_STREQ(decision.reason, "there is no object tile to bake");
}

TEST(PaintLayersFreezeBatch, refuses_a_stack_the_proxy_cannot_retarget)
{
  const PaintLayersFreezeBatchDecision decision = paint_layers_freeze_batch_decide(
      1, 1024, /*retarget_supported=*/false, true);
  EXPECT_FALSE(decision.shader);
  EXPECT_STREQ(decision.reason,
               "the stack's coordinates cannot be retargeted to the surface proxy");
}

TEST(PaintLayersFreezeBatch, refuses_a_side_above_the_proxy_limit)
{
  const PaintLayersFreezeBatchDecision decision = paint_layers_freeze_batch_decide(
      1, BAKE_SURFACE_PROXY_MAX_SIDE + 1, true, true);
  EXPECT_FALSE(decision.shader);
  EXPECT_STREQ(decision.reason, "the surface proxy caps the bake side at 2048");
}

TEST(PaintLayersFreezeBatch, refuses_when_a_surface_could_not_be_built)
{
  const PaintLayersFreezeBatchDecision decision = paint_layers_freeze_batch_decide(
      1, 1024, true, /*surfaces_built=*/false);
  EXPECT_FALSE(decision.shader);
  EXPECT_STREQ(decision.reason, "a surface could not be built");
}

TEST(PaintLayersFreezeBatch, keeps_the_surface_budget_per_live_surface)
{
  /* The chain keeps one surface alive at a time, so the budget is per surface, not per object. */
  EXPECT_TRUE(paint_layers_freeze_batch_decide(2, 2048, true, true).shader);
  EXPECT_TRUE(
      paint_layers_freeze_batch_decide(1, BAKE_SURFACE_PROXY_MAX_SIDE, true, true).shader);
}

}  // namespace blender::ed::material_bake::tests
