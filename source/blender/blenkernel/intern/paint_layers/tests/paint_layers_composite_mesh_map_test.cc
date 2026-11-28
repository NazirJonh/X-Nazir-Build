/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * Mesh Map rows, content corrections and mask items seen through the CPU composite (the Image
 * Editor's 2D preview): the atlas is the row's colour, resampled with Extend and no Mapping, its
 * R spread across the RGB when the map is scalar, and its alpha data rather than coverage. The
 * structural rules live in `paint_layers_description_test.cc`; this file compares pixels.
 */

#include "testing/testing.h"

#include <cmath>

#include "BLI_function_ref.hh"
#include "BLI_index_range.hh"
#include "BLI_listbase.h"
#include "BLI_math_base.h"
#include "BLI_utildefines.h"
#include "BLI_vector.hh"

#include "BKE_gtest_base.hh"
#include "BKE_image.hh"
#include "BKE_main.hh"
#include "BKE_material.hh"
#include "BKE_mesh_maps.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_composite.hh"
#include "BKE_paint_layers_edit.hh"
#include "BKE_paint_material_composite.hh"

#include "DNA_image_types.h"
#include "DNA_material_types.h"

#include "IMB_imbuf.hh"
#include "IMB_imbuf_types.hh"

#include "paint_layers_test_util.hh"

namespace blender::bke::tests {

namespace {

/** A material of its own, layered, for a test that needs more than one stack. */
Material *add_layered_material(Main &bmain, const char *name)
{
  Material *ma = BKE_material_add(&bmain, name);
  if (ma != nullptr) {
    ma->paint_layers_flag |= MA_PAINT_LAYERED;
  }
  return ma;
}

/** A solid `size` square Non-Color byte map, so the composite reads raw bytes over 255. */
Image *add_byte_map(Main &bmain,
                    const char *name,
                    const int size,
                    const uchar r,
                    const uchar g,
                    const uchar b,
                    const uchar a = 255)
{
  const float color[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *image = BKE_image_add_generated(
      &bmain, size, size, name, 32, false, IMA_GENTYPE_BLANK, color, false, true, false);
  if (image != nullptr) {
    image->alpha_mode = IMA_ALPHA_STRAIGHT;
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
    if (ibuf != nullptr) {
      uchar *pixels = ibuf->byte_data_for_write();
      for (const int64_t i : IndexRange(int64_t(size) * size)) {
        pixels[i * 4 + 0] = r;
        pixels[i * 4 + 1] = g;
        pixels[i * 4 + 2] = b;
        pixels[i * 4 + 3] = a;
      }
      BKE_image_release_ibuf(image, ibuf, lock);
    }
  }
  return image;
}

/** A `w` x `h` Non-Color float atlas filled by \a fill (row-major, bottom to top). */
Image *add_float_atlas(Main &bmain,
                       const char *name,
                       const int w,
                       const int h,
                       const FunctionRef<void(float *p, int x, int y)> fill)
{
  const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *image = BKE_image_add_generated(
      &bmain, w, h, name, 32, true, IMA_GENTYPE_BLANK, black, false, true, false);
  if (image != nullptr) {
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
    if (ibuf != nullptr) {
      if (ibuf->float_data() != nullptr) {
        float *pixels = ibuf->float_data_for_write();
        for (const int y : IndexRange(h)) {
          for (const int x : IndexRange(w)) {
            fill(pixels + (int64_t(y) * w + x) * 4, x, y);
          }
        }
      }
      BKE_image_release_ibuf(image, ibuf, lock);
    }
  }
  return image;
}

/** A Paint row backed by \a image on its enabled Base Color channel, added on top. */
MaterialPaintLayer *add_paint_row(Material &ma, const char *name, Image *image)
{
  MaterialPaintLayer *layer = BKE_paint_layers_add(ma, name, nullptr, PaintLayerPlace::Above);
  if (layer != nullptr) {
    if (BKE_paint_layers_channel_add(ma, layer, PAINT_MATERIAL_CHANNEL_BASE_COLOR) != nullptr) {
      EXPECT_TRUE(
          BKE_paint_layers_channel_set_image(ma, layer, PAINT_MATERIAL_CHANNEL_BASE_COLOR, image));
    }
  }
  return layer;
}

/** A `size` square Non-Color byte map whose texels \a fill writes (row-major, bottom to top).
 * \a tiled builds the production shape: a tiled image holding only the base tile 1001. */
Image *add_pattern_byte_map(Main &bmain,
                            const char *name,
                            const int size,
                            const FunctionRef<void(uchar *p, int x, int y)> fill,
                            const bool tiled = false)
{
  const float color[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *image = BKE_image_add_generated(
      &bmain, size, size, name, 32, false, IMA_GENTYPE_BLANK, color, false, true, tiled);
  if (image != nullptr) {
    image->alpha_mode = IMA_ALPHA_STRAIGHT;
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
    if (ibuf != nullptr) {
      uchar *pixels = ibuf->byte_data_for_write();
      for (const int y : IndexRange(size)) {
        for (const int x : IndexRange(size)) {
          fill(pixels + (int64_t(y) * size + x) * 4, x, y);
        }
      }
      BKE_image_release_ibuf(image, ibuf, lock);
    }
  }
  return image;
}

/** The test pattern at absolute texel (x, y) of the full-size content grid. */
void curve_patch_pattern_texel(uchar *p, const int x, const int y)
{
  p[0] = uchar((x * 3 + y * 5) & 0xFF);
  p[1] = uchar((x * 11 + 64) & 0xFF);
  p[2] = uchar((y * 7 + 128) & 0xFF);
  p[3] = 255;
}

/**
 * A material of \a side's canvas whose stack is one transparent Paint row carrying a Curve Patch
 * effect of \a effect_map on Base Color. \a rect is the content rectangle recorded on the effect
 * row, or null for a full-size map. The transparent owner row only sizes the canvas and lets the
 * bottom colour through outside the effect's map.
 */
Material *add_curve_patch_material(Main &bmain,
                                   const char *name,
                                   const int side,
                                   Image *effect_map,
                                   const float *rect)
{
  Material *ma = add_layered_material(bmain, name);
  if (ma == nullptr) {
    return nullptr;
  }
  ma->paint_layers_image_size = side;
  Image *owner_map = add_byte_map(bmain, "CurvePatchOwner", side, 0, 0, 0, 0);
  MaterialPaintLayer *owner = add_paint_row(*ma, "Owner", owner_map);
  if (owner == nullptr) {
    return nullptr;
  }
  PaintLayerAddParams params;
  params.kind = PaintLayerAddKind::CurvePatchEffect;
  params.anchor = owner;
  params.bmain = &bmain;
  MaterialPaintLayer *effect = BKE_paint_layers_add_with_policy(*ma, params);
  if (effect == nullptr) {
    return nullptr;
  }
  if (!BKE_paint_layers_channel_set_image(
          *ma, effect, PAINT_MATERIAL_CHANNEL_BASE_COLOR, effect_map))
  {
    return nullptr;
  }
  if (rect != nullptr) {
    BKE_paint_layers_content_rect_set(*ma, *effect, rect);
  }
  return ma;
}

/** A MESH_MAP row of the stack, reading \a atlas (which may be null: no slot image) for \a type. */
MaterialPaintLayer *add_mesh_map_row(Material &ma,
                                     const char *name,
                                     const eMaterialMeshMapType type,
                                     Image *atlas = nullptr)
{
  PaintLayerAddParams params;
  params.kind = PaintLayerAddKind::MeshMap;
  params.name = name;
  MaterialPaintLayer *row = BKE_paint_layers_add_with_policy(ma, params);
  if (row != nullptr) {
    EXPECT_TRUE(BKE_paint_layers_mesh_map_type_set(ma, row, int8_t(type)));
    if (atlas != nullptr) {
      EXPECT_TRUE(BKE_mesh_maps_slot_image_set(ma, int8_t(type), atlas));
    }
  }
  return row;
}

/**
 * A Mesh Map content correction of \a owner, or a Mesh Map mask item over it: the Paint kind the
 * Add APIs make, flipped to the Mesh Map source the kind table allows for every role. The record
 * carries no image; the atlas is the material's slot for \a type.
 */
MaterialPaintLayer *add_mesh_map_correction(Material &ma,
                                            MaterialPaintLayer &owner,
                                            const char *name,
                                            const eMaterialMeshMapType type,
                                            Image *atlas)
{
  MaterialPaintLayer *item = BKE_paint_layers_correction_add(ma, &owner, name);
  if (item != nullptr) {
    item->source = MA_PAINT_LAYER_SOURCE_MESH_MAP;
    EXPECT_TRUE(BKE_paint_layers_mesh_map_type_set(ma, item, int8_t(type)));
    EXPECT_TRUE(BKE_mesh_maps_slot_image_set(ma, int8_t(type), atlas));
  }
  return item;
}

/** The mask item twin of #add_mesh_map_correction; the row has to hold a base mask already. */
MaterialPaintLayer *add_mesh_map_mask_item(Material &ma,
                                           MaterialPaintLayer &owner,
                                           const char *name,
                                           const eMaterialMeshMapType type,
                                           Image *atlas)
{
  MaterialPaintLayer *item = BKE_paint_layers_mask_item_add(
      ma, &owner, MA_PAINT_LAYER_SOURCE_IMAGE, name);
  if (item != nullptr) {
    item->source = MA_PAINT_LAYER_SOURCE_MESH_MAP;
    EXPECT_TRUE(BKE_paint_layers_mesh_map_type_set(ma, item, int8_t(type)));
    EXPECT_TRUE(BKE_mesh_maps_slot_image_set(ma, int8_t(type), atlas));
  }
  return item;
}

/** The linear composite of \a material's \a channel, or false when it cannot be described. */
bool render_channel(Material &material,
                    const int channel,
                    Vector<float> &r_pixels,
                    int &r_width,
                    int &r_height)
{
  Vector<PaintMaterialCompositeImageLayer> layers;
  if (!BKE_paint_layers_composite_image_layers(material, channel, layers)) {
    return false;
  }
  if (!BKE_paint_material_composite_stack_dimensions(layers, r_width, r_height) || r_width <= 0 ||
      r_height <= 0)
  {
    return false;
  }
  r_pixels.resize(int64_t(r_width) * r_height * 4);
  float bottom[4];
  BKE_paint_layers_channel_bottom_color(eMaterialPaintChannel(channel), bottom);
  return BKE_paint_material_composite_eval_images_linear(
      layers,
      PaintMaterialCompositeLinearTarget::frame(r_pixels, r_width),
      nullptr,
      nullptr,
      bottom);
}

const float *linear_pixel(const Vector<float> &pixels, const int width, const int x, const int y)
{
  return pixels.data() + (int64_t(y) * width + x) * 4;
}

/** The Extend bilinear the MESH_MAP resample is specified to do, of a 2x2 atlas onto 4x4. */
float reference_resample(const float values[2][2], const int x, const int y)
{
  const float su = (float(x) + 0.5f) / 4.0f * 2.0f - 0.5f;
  const float sv = (float(y) + 0.5f) / 4.0f * 2.0f - 0.5f;
  const int x1 = int(floorf(su));
  const int y1 = int(floorf(sv));
  const float a = su - float(x1);
  const float b = sv - float(y1);
  auto clamp_texel = [](const int v) { return min_ii(max_ii(v, 0), 1); };
  const float p11 = values[clamp_texel(y1)][clamp_texel(x1)];
  const float p21 = values[clamp_texel(y1)][clamp_texel(x1 + 1)];
  const float p12 = values[clamp_texel(y1 + 1)][clamp_texel(x1)];
  const float p22 = values[clamp_texel(y1 + 1)][clamp_texel(x1 + 1)];
  return (1.0f - a) * (1.0f - b) * p11 + a * (1.0f - b) * p21 + (1.0f - a) * b * p12 +
         a * b * p22;
}

}  // namespace

/** A Mesh Map row lays its atlas: a scalar atlas' R spread across the RGB, an RGB atlas passed
 * through; the atlas alpha is data, so the row covers fully and reads back opaque. */
TEST_F(PaintLayersTestBase, mesh_map_row_lays_the_atlas_as_its_colour)
{
  const int ref = 4;
  /* The Paint map below defines the 4x4 reference grid. */
  add_paint_row(*ma, "Bottom", add_byte_map(*bmain, "BottomMap", ref, 200, 40, 10));

  /* A 4x4 atlas at the reference grid: every texel centre lands exactly on its atlas texel, so
   * the expected colour is the atlas itself. */
  Image *ao_atlas = add_float_atlas(
      *bmain, "AOAtlas", ref, ref, [](float *p, const int x, const int y) {
        p[0] = 0.05f + 0.2f * x + 0.05f * y;
        /* G, B and a zero alpha must be ignored for a scalar map. */
        p[1] = 0.9f;
        p[2] = 0.2f;
        p[3] = 0.0f;
      });
  ASSERT_NE(ao_atlas, nullptr);
  ASSERT_NE(add_mesh_map_row(*ma, "AO", MA_MESH_MAP_AO, ao_atlas), nullptr);

  Vector<float> pixels;
  int width = 0;
  int height = 0;
  ASSERT_TRUE(render_channel(*ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, pixels, width, height));
  ASSERT_EQ(width, ref);
  for (const int y : IndexRange(ref)) {
    for (const int x : IndexRange(ref)) {
      const float *got = linear_pixel(pixels, width, x, y);
      const float red = 0.05f + 0.2f * x + 0.05f * y;
      EXPECT_NEAR(got[0], red, 1e-4f) << "texel " << x << "," << y;
      EXPECT_NEAR(got[1], red, 1e-4f) << "texel " << x << "," << y;
      EXPECT_NEAR(got[2], red, 1e-4f) << "texel " << x << "," << y;
      EXPECT_NEAR(got[3], 1.0f, 1e-4f) << "texel " << x << "," << y;
    }
  }

  /* An RGB map passes its stored RGB through, spread to nothing. */
  Material *rgb_material = add_layered_material(*bmain, "MeshMapRGB");
  ASSERT_NE(rgb_material, nullptr);
  add_paint_row(*rgb_material, "Bottom", add_byte_map(*bmain, "RGBBottomMap", ref, 10, 200, 40));
  Image *normal_atlas = add_float_atlas(
      *bmain, "NormalAtlas", ref, ref, [](float *p, const int x, const int y) {
        p[0] = 0.05f + 0.2f * x;
        p[1] = 0.05f + 0.2f * y;
        p[2] = 0.5f;
        p[3] = 0.0f;
      });
  ASSERT_NE(normal_atlas, nullptr);
  ASSERT_NE(add_mesh_map_row(*rgb_material, "Normal", MA_MESH_MAP_NORMAL_WORLD, normal_atlas),
            nullptr);

  ASSERT_TRUE(
      render_channel(*rgb_material, PAINT_MATERIAL_CHANNEL_BASE_COLOR, pixels, width, height));
  ASSERT_EQ(width, ref);
  for (const int y : IndexRange(ref)) {
    for (const int x : IndexRange(ref)) {
      const float *got = linear_pixel(pixels, width, x, y);
      EXPECT_NEAR(got[0], 0.05f + 0.2f * x, 1e-4f) << "texel " << x << "," << y;
      EXPECT_NEAR(got[1], 0.05f + 0.2f * y, 1e-4f) << "texel " << x << "," << y;
      EXPECT_NEAR(got[2], 0.5f, 1e-4f) << "texel " << x << "," << y;
      EXPECT_NEAR(got[3], 1.0f, 1e-4f) << "texel " << x << "," << y;
    }
  }
}

/** A differently sized atlas is resampled onto the reference grid the way the generator's Image
 * Texture reads it, Extend-clamped, so the edges and corners agree instead of wrapping. */
TEST_F(PaintLayersTestBase, mesh_map_row_resamples_a_smaller_atlas_with_extend)
{
  const int ref = 4;
  add_paint_row(*ma, "Bottom", add_byte_map(*bmain, "BottomMap", ref, 200, 40, 10));

  /* A 2x2 scalar atlas: the outer reference texels read past the atlas edge and exercise the
   * Extend clamp. */
  const float values[2][2] = {{0.1f, 0.3f}, {0.5f, 0.7f}};
  Image *atlas = add_float_atlas(*bmain, "Atlas", 2, 2, [&](float *p, const int x, const int y) {
    p[0] = values[y][x];
    p[1] = 0.0f;
    p[2] = 0.0f;
    p[3] = 0.0f;
  });
  ASSERT_NE(atlas, nullptr);
  ASSERT_NE(add_mesh_map_row(*ma, "AO", MA_MESH_MAP_AO, atlas), nullptr);

  Vector<float> pixels;
  int width = 0;
  int height = 0;
  ASSERT_TRUE(render_channel(*ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, pixels, width, height));
  ASSERT_EQ(width, ref);
  for (const int y : IndexRange(ref)) {
    for (const int x : IndexRange(ref)) {
      const float *got = linear_pixel(pixels, width, x, y);
      const float grey = reference_resample(values, x, y);
      EXPECT_NEAR(got[0], grey, 1e-4f) << "texel " << x << "," << y;
      EXPECT_NEAR(got[1], grey, 1e-4f) << "texel " << x << "," << y;
      EXPECT_NEAR(got[2], grey, 1e-4f) << "texel " << x << "," << y;
      EXPECT_NEAR(got[3], 1.0f, 1e-4f) << "texel " << x << "," << y;
    }
  }
}

/** A Mesh Map row with no atlas assigned contributes nothing: the stack reads as if the row were
 * not there, and describing it does not fail. */
TEST_F(PaintLayersTestBase, mesh_map_row_without_an_atlas_is_neutral)
{
  const int ref = 4;
  Image *bottom = add_byte_map(*bmain, "BottomMap", ref, 200, 40, 10);
  add_paint_row(*ma, "Bottom", bottom);

  Vector<float> baseline;
  int width = 0;
  int height = 0;
  ASSERT_TRUE(render_channel(*ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, baseline, width, height));

  /* No slot image for MA_MESH_MAP_AO: the row drops out of the description. */
  ASSERT_NE(add_mesh_map_row(*ma, "AO", MA_MESH_MAP_AO), nullptr);

  Vector<PaintMaterialCompositeImageLayer> layers;
  ASSERT_TRUE(BKE_paint_layers_composite_image_layers(
      *ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, layers));
  ASSERT_EQ(layers.size(), 1) << "only the Paint row is carried";

  Vector<float> pixels;
  ASSERT_TRUE(render_channel(*ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, pixels, width, height));
  ASSERT_EQ(pixels.size(), baseline.size());
  for (const int64_t i : baseline.index_range()) {
    EXPECT_NEAR(pixels[i], baseline[i], 1e-5f) << "component " << i;
  }
}

/** A Mesh Map mask item and content correction cover by their opacity alone: the atlas' R (or its
 * mean) is the grey, and the atlas alpha is data, never the weight. */
TEST_F(PaintLayersTestBase, mesh_map_mask_item_and_correction_cover_by_opacity_alone)
{
  const int ref = 4;
  float bottom[4];
  BKE_paint_layers_channel_bottom_color(PAINT_MATERIAL_CHANNEL_BASE_COLOR, bottom);
  auto mix = [&](const float *base, const float *top, const float t, const int k) {
    return base[k] + (top[k] - base[k]) * t;
  };

  /* A scalar mask item: the grey is R (0.5), not the mean of its RGB, and the zero alpha does not
   * weight it -- the item covers by its opacity, which is one. */
  Image *bottom_map = add_byte_map(*bmain, "BottomMap", ref, 200, 40, 10);
  MaterialPaintLayer *owner = add_paint_row(*ma, "Owner", bottom_map);
  ASSERT_NE(owner, nullptr);
  /* A mask item lays over the base mask; the white base is neutral, so the baseline stands. */
  ASSERT_NE(BKE_paint_layers_mask_add(*ma, owner, 1.0f), nullptr);
  Vector<float> baseline;
  int width = 0;
  int height = 0;
  ASSERT_TRUE(render_channel(*ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, baseline, width, height));

  Image *ao_atlas = add_float_atlas(
      *bmain, "AOAtlas", ref, ref, [](float *p, const int /*x*/, const int /*y*/) {
        p[0] = 0.5f;
        p[1] = 0.9f;
        p[2] = 0.1f;
        p[3] = 0.0f;
      });
  ASSERT_NE(ao_atlas, nullptr);
  ASSERT_NE(add_mesh_map_mask_item(*ma, *owner, "AO Mask", MA_MESH_MAP_AO, ao_atlas), nullptr);

  Vector<float> pixels;
  ASSERT_TRUE(render_channel(*ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, pixels, width, height));
  ASSERT_EQ(width, ref);
  for (const int y : IndexRange(height)) {
    for (const int x : IndexRange(width)) {
      const float *got = linear_pixel(pixels, width, x, y);
      const float *base = linear_pixel(baseline, width, x, y);
      for (const int k : IndexRange(4)) {
        EXPECT_NEAR(got[k], mix(bottom, base, 0.5f, k), 1e-4f)
            << "texel " << x << "," << y << " component " << k;
      }
    }
  }

  /* A non-scalar mask item reads the mean of its RGB ((1 + 0 + 0.5) / 3 = 0.5), not its R. */
  Material *rgb_material = add_layered_material(*bmain, "MeshMapMaskRGB");
  ASSERT_NE(rgb_material, nullptr);
  MaterialPaintLayer *rgb_owner = add_paint_row(
      *rgb_material, "Owner", add_byte_map(*bmain, "RGBBottomMap", ref, 200, 40, 10));
  ASSERT_NE(rgb_owner, nullptr);
  ASSERT_NE(BKE_paint_layers_mask_add(*rgb_material, rgb_owner, 1.0f), nullptr);
  Vector<float> rgb_baseline;
  ASSERT_TRUE(
      render_channel(*rgb_material, PAINT_MATERIAL_CHANNEL_BASE_COLOR, rgb_baseline, width, height));

  Image *normal_atlas = add_float_atlas(
      *bmain, "NormalAtlas", ref, ref, [](float *p, const int /*x*/, const int /*y*/) {
        p[0] = 1.0f;
        p[1] = 0.0f;
        p[2] = 0.5f;
        p[3] = 0.0f;
      });
  ASSERT_NE(normal_atlas, nullptr);
  ASSERT_NE(add_mesh_map_mask_item(
                *rgb_material, *rgb_owner, "Normal Mask", MA_MESH_MAP_NORMAL_WORLD, normal_atlas),
            nullptr);

  Vector<float> rgb_pixels;
  ASSERT_TRUE(render_channel(
      *rgb_material, PAINT_MATERIAL_CHANNEL_BASE_COLOR, rgb_pixels, width, height));
  ASSERT_EQ(rgb_pixels.size(), rgb_baseline.size());
  for (const int64_t i : rgb_baseline.index_range()) {
    const float *base = rgb_baseline.data() + i - (i % 4);
    EXPECT_NEAR(rgb_pixels[i], mix(bottom, base, 0.5f, int(i % 4)), 1e-4f) << "component " << i;
  }

  /* A scalar content correction lays its atlas grey over the owner's colour by its opacity
   * alone: the atlas alpha is zero, and the correction still covers fully. */
  Material *corr_material = add_layered_material(*bmain, "MeshMapCorrection");
  ASSERT_NE(corr_material, nullptr);
  MaterialPaintLayer *corr_owner = add_paint_row(
      *corr_material, "Owner", add_byte_map(*bmain, "CorrBottomMap", ref, 200, 40, 10));
  ASSERT_NE(corr_owner, nullptr);
  Image *corr_atlas = add_float_atlas(
      *bmain, "CorrAtlas", ref, ref, [](float *p, const int /*x*/, const int /*y*/) {
        p[0] = 0.6f;
        p[1] = 0.1f;
        p[2] = 0.9f;
        p[3] = 0.0f;
      });
  ASSERT_NE(corr_atlas, nullptr);
  ASSERT_NE(add_mesh_map_correction(
                *corr_material, *corr_owner, "AO Correction", MA_MESH_MAP_AO, corr_atlas),
            nullptr);

  Vector<float> corr_pixels;
  ASSERT_TRUE(render_channel(
      *corr_material, PAINT_MATERIAL_CHANNEL_BASE_COLOR, corr_pixels, width, height));
  for (const int y : IndexRange(height)) {
    for (const int x : IndexRange(width)) {
      const float *got = linear_pixel(corr_pixels, width, x, y);
      EXPECT_NEAR(got[0], 0.6f, 1e-4f) << "texel " << x << "," << y;
      EXPECT_NEAR(got[1], 0.6f, 1e-4f) << "texel " << x << "," << y;
      EXPECT_NEAR(got[2], 0.6f, 1e-4f) << "texel " << x << "," << y;
      EXPECT_NEAR(got[3], 1.0f, 1e-4f) << "texel " << x << "," << y;
    }
  }
}

/**
 * A Curve Patch row's cropped content map composites like the same content in a full-size map: the
 * crop's Mapping places the 512-side map in the rectangle of the 1024-side canvas it was cut from,
 * so the evaluation agrees texel for texel, and the clip leaves the coverage transparent outside
 * the rectangle. \a tiled builds the production map shape, a tiled image with only tile 1001.
 */
static void expect_crop_composites_like_the_full_map(Main &bmain, const bool tiled)
{
  const int side = 1024;
  const int crop_side = 512;
  const float rect[4] = {0.25f, 0.25f, 0.75f, 0.75f};
  const int rect_min = 256;
  const int rect_max = 768;

  /* The reference: the same pattern laid in the rectangle of a full-size map, transparent outside
   * it, the way an uncropped row would store it. */
  Image *full = add_pattern_byte_map(
      bmain,
      tiled ? "CropFullTiled" : "CropFull",
      side,
      [&](uchar *p, const int x, const int y) {
        if (x >= rect_min && x < rect_max && y >= rect_min && y < rect_max) {
          curve_patch_pattern_texel(p, x, y);
        }
        else {
          p[0] = p[1] = p[2] = p[3] = 0;
        }
      },
      tiled);
  ASSERT_NE(full, nullptr);
  /* The cropped map: the rectangle's texels at the same resolution. */
  Image *cropped = add_pattern_byte_map(
      bmain,
      tiled ? "CropPartTiled" : "CropPart",
      crop_side,
      [&](uchar *p, const int x, const int y) {
        curve_patch_pattern_texel(p, rect_min + x, rect_min + y);
      },
      tiled);
  ASSERT_NE(cropped, nullptr);

  Material *full_ma = add_curve_patch_material(bmain, "CropFullMat", side, full, nullptr);
  ASSERT_NE(full_ma, nullptr);
  Material *cropped_ma = add_curve_patch_material(bmain, "CropPartMat", side, cropped, rect);
  ASSERT_NE(cropped_ma, nullptr);

  Vector<float> full_pixels;
  Vector<float> cropped_pixels;
  int full_width = 0;
  int full_height = 0;
  int cropped_width = 0;
  int cropped_height = 0;
  ASSERT_TRUE(render_channel(
      *full_ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, full_pixels, full_width, full_height));
  ASSERT_TRUE(render_channel(
      *cropped_ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, cropped_pixels, cropped_width,
      cropped_height));
  ASSERT_EQ(full_width, side);
  ASSERT_EQ(full_height, side);
  ASSERT_EQ(cropped_width, full_width);
  ASSERT_EQ(cropped_height, full_height);
  /* Byte maps: one LSB is the tolerance the crop's resample may spend. */
  float max_diff = 0.0f;
  int64_t max_diff_index = 0;
  for (const int64_t i : full_pixels.index_range()) {
    const float diff = std::abs(cropped_pixels[i] - full_pixels[i]);
    if (diff > max_diff) {
      max_diff = diff;
      max_diff_index = i;
    }
  }
  EXPECT_LE(max_diff, 1.0f / 255.0f)
      << "component " << max_diff_index << " differs between the cropped and the full map";

  /* The description folds the crop into the row's mapping: `uv' = 2 * uv - 0.5` with a Clip wrap.
   * The owner row's own mapping stays disabled. */
  Vector<PaintMaterialCompositeImageLayer> layers;
  ASSERT_TRUE(BKE_paint_layers_composite_image_layers(
      *cropped_ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, layers));
  ASSERT_EQ(layers.size(), 1);
  EXPECT_FALSE(layers[0].mapping.enabled);
  ASSERT_EQ(layers[0].content_corrections.size(), 1);
  const PaintMaterialCompositeMapping &mapping = layers[0].content_corrections[0].mapping;
  EXPECT_TRUE(mapping.enabled);
  EXPECT_FALSE(mapping.projection.present);
  EXPECT_NEAR(mapping.offset[0], -0.5f, 1e-6f);
  EXPECT_NEAR(mapping.offset[1], -0.5f, 1e-6f);
  EXPECT_NEAR(mapping.scale[0], 2.0f, 1e-6f);
  EXPECT_NEAR(mapping.scale[1], 2.0f, 1e-6f);
  EXPECT_FLOAT_EQ(mapping.rotation, 0.0f);
  EXPECT_EQ(mapping.wrap, MA_PAINT_LAYER_MAPPING_WRAP_CLIP);
  EXPECT_EQ(mapping.mirror_axes, 0);

  /* Outside the rectangle the crop's Clip leaves no coverage: over a transparent bottom the
   * composite's alpha is zero there and one inside. */
  Vector<float> alpha_pixels(int64_t(cropped_width) * cropped_height * 4);
  const float transparent_bottom[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  ASSERT_TRUE(BKE_paint_material_composite_eval_images_linear(
      layers,
      PaintMaterialCompositeLinearTarget::frame(alpha_pixels, cropped_width),
      nullptr,
      nullptr,
      transparent_bottom));
  for (const int y : IndexRange(cropped_height)) {
    for (const int x : IndexRange(cropped_width)) {
      const bool inside = x >= rect_min && x < rect_max && y >= rect_min && y < rect_max;
      const float alpha = alpha_pixels[(int64_t(y) * cropped_width + x) * 4 + 3];
      if (std::abs(alpha - (inside ? 1.0f : 0.0f)) > 1e-5f) {
        ADD_FAILURE() << "texel " << x << "," << y << " alpha " << alpha;
      }
    }
  }
}

TEST_F(PaintLayersTestBase, curve_patch_crop_composites_like_the_full_map)
{
  expect_crop_composites_like_the_full_map(*bmain, false);
}

/** The production shape: cropped and full maps are both tiled images holding only tile 1001. */
TEST_F(PaintLayersTestBase, a_cropped_tiled_curve_patch_map_composites_like_the_full_tiled_map)
{
  expect_crop_composites_like_the_full_map(*bmain, true);
}

/** The content correction reading \a image in \a layers, or null. */
static const PaintMaterialCompositeCorrection *correction_for_image(
    const Vector<PaintMaterialCompositeImageLayer> &layers, const Image &image)
{
  for (const PaintMaterialCompositeImageLayer &layer : layers) {
    for (const PaintMaterialCompositeCorrection &correction : layer.content_corrections) {
      if (correction.image == &image) {
        return &correction;
      }
    }
  }
  return nullptr;
}

/**
 * A cropped Curve Patch row that also carries a UV transform effect reads its map uncropped in the
 * composite, exactly as the generated graph builds it
 * (#PaintLayersTreeBuilder::content_crop_mapping_add): the transform addresses the map through
 * coordinates of its own, so the crop's rectangle no longer says where its pixels sit. The Add APIs
 * give a Curve Patch effect no transform step, so the step is hung on the row directly -- the state
 * the guard exists for.
 */
TEST_F(PaintLayersTestBase, a_transform_effect_on_a_cropped_curve_patch_row_disables_the_crop)
{
  const int side = 64;
  const int crop_side = 32;
  const float rect[4] = {0.25f, 0.25f, 0.75f, 0.75f};

  Image *patch = add_pattern_byte_map(
      *bmain, "TransformPatch", crop_side, [](uchar *p, const int x, const int y) {
        curve_patch_pattern_texel(p, 256 + x, 256 + y);
      });
  ASSERT_NE(patch, nullptr);
  Material *ma = add_curve_patch_material(*bmain, "CropTransform", side, patch, rect);
  ASSERT_NE(ma, nullptr);
  MaterialPaintLayer *owner = static_cast<MaterialPaintLayer *>(ma->paint_layers.first);
  ASSERT_NE(owner, nullptr);
  MaterialPaintLayer *effect = static_cast<MaterialPaintLayer *>(owner->effects.first);
  ASSERT_NE(effect, nullptr);
  float stored[4];
  ASSERT_TRUE(BKE_paint_layers_content_rect_get(*ma, *effect, stored));

  /* Without a transform step the crop is described. */
  Vector<PaintMaterialCompositeImageLayer> layers;
  ASSERT_TRUE(BKE_paint_layers_composite_image_layers(
      *ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, layers));
  const PaintMaterialCompositeCorrection *correction = correction_for_image(layers, *patch);
  ASSERT_NE(correction, nullptr);
  EXPECT_TRUE(correction->mapping.enabled);
  EXPECT_FALSE(correction->mapping.projection.present);
  EXPECT_FLOAT_EQ(correction->mapping.offset[0], -0.5f) << "the crop's mapping";

  /* Hang the step on the effect row: the crop must be dropped, or the CPU would move the map where
   * the graph does not. */
  MaterialPaintLayer *mirror = BKE_paint_layers_filter_add(
      *ma, owner, MA_PAINT_LAYER_FILTER_MIRROR, "Mirror");
  ASSERT_NE(mirror, nullptr);
  ASSERT_TRUE(BKE_paint_layers_mapping_set_mirror(*ma, mirror, MA_PAINT_LAYER_MAPPING_MIRROR_U));
  mirror->flag |= MA_PAINT_LAYER_ENABLED;
  BLI_remlink(&owner->effects, mirror);
  BLI_addtail(&effect->effects, mirror);
  ASSERT_FALSE(BKE_paint_layers_active_uv_transform_effects(*ma, *effect).is_empty());

  ASSERT_TRUE(BKE_paint_layers_composite_image_layers(
      *ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, layers));
  correction = correction_for_image(layers, *patch);
  ASSERT_NE(correction, nullptr);
  EXPECT_FALSE(correction->mapping.enabled) << "the composite refuses the crop, like the graph";
  EXPECT_FALSE(correction->mapping.projection.present);
  EXPECT_FLOAT_EQ(correction->mapping.offset[0], 0.0f) << "not the crop's -0.5";

  /* Put the step back where the ownership walk frees it. */
  BLI_remlink(&effect->effects, mirror);
  BLI_addtail(&owner->effects, mirror);
}

}  // namespace blender::bke::tests
