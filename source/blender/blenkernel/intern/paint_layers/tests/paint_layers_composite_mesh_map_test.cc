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

#include <algorithm>
#include <cmath>
#include <string>

#include "BLI_function_ref.hh"
#include "BLI_index_range.hh"
#include "BLI_listbase.h"
#include "BLI_math_base.h"
#include "BLI_math_vector.h"
#include "BLI_utildefines.h"
#include "BLI_vector.hh"

#include "BKE_gtest_base.hh"
#include "BKE_idprop.hh"
#include "BKE_image.hh"
#include "BKE_main.hh"
#include "BKE_material.hh"
#include "BKE_mesh_maps.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_composite.hh"
#include "BKE_paint_layers_edit.hh"
#include "BKE_paint_layers_generator.hh"
#include "BKE_paint_material_composite.hh"

#include "DNA_image_types.h"
#include "DNA_material_types.h"
#include "DNA_vec_types.h"

#include "IMB_imbuf.hh"
#include "IMB_imbuf_types.hh"

#include "paint_layers_test_util.hh"

#include "../paint_layers_content_pack.hh"
#include "../paint_layers_generator_registry_intern.hh"
#include "../paint_layers_kind.hh"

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
        BKE_image_mark_dirty(image, ibuf);
      }
      BKE_image_release_ibuf(image, ibuf, lock);
    }
  }
  return image;
}

/** The R of \a image's float texel at (x, y), the atlas value the factor reads. */
static float float_red(Image &image, const int x, const int y)
{
  void *lock = nullptr;
  ImBuf *ibuf = BKE_image_acquire_ibuf(&image, nullptr, &lock);
  float value = 0.0f;
  if (ibuf != nullptr && ibuf->float_data() != nullptr) {
    value = ibuf->float_data()[(int64_t(y) * ibuf->x + x) * 4];
  }
  else if (ibuf != nullptr && ibuf->byte_data() != nullptr) {
    value = float(ibuf->byte_data()[(int64_t(y) * ibuf->x + x) * 4]) / 255.0f;
  }
  if (ibuf != nullptr) {
    BKE_image_release_ibuf(&image, ibuf, lock);
  }
  return value;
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

/**
 * A material of \a side's canvas whose only content is a Curve Patch effect of \a effect_map on
 * Base Color: the owner row's own map is removed, so the effect's map -- and the logical canvas it
 * is a crop of -- is what sizes the stack. \a rect is the content rectangle recorded on the effect
 * row, or null for a full-size map.
 */
Material *add_curve_patch_only_material(Main &bmain,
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
  MaterialPaintLayer *owner = add_paint_row(
      *ma, "OnlyOwner", add_byte_map(bmain, "OnlyOwnerMap", 4, 0, 0, 0, 0));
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
  /* The owner carries no map of its own: it is the empty base the effect lays over, so the stack is
   * sized by the effect's crop (and its logical canvas), not by a full-size owner map. */
  if (!BKE_paint_layers_channel_remove(*ma, owner, PAINT_MATERIAL_CHANNEL_BASE_COLOR)) {
    return nullptr;
  }
  return ma;
}

/** A `w` x `h` Non-Color byte map whose texels \a fill writes (row-major, bottom to top). */
Image *add_pattern_byte_map_rect(Main &bmain,
                                 const char *name,
                                 const int w,
                                 const int h,
                                 const FunctionRef<void(uchar *p, int x, int y)> fill)
{
  const float color[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *image = BKE_image_add_generated(
      &bmain, w, h, name, 32, false, IMA_GENTYPE_BLANK, color, false, true, false);
  if (image != nullptr) {
    image->alpha_mode = IMA_ALPHA_STRAIGHT;
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
    if (ibuf != nullptr) {
      uchar *pixels = ibuf->byte_data_for_write();
      for (const int y : IndexRange(h)) {
        for (const int x : IndexRange(w)) {
          fill(pixels + (int64_t(y) * w + x) * 4, x, y);
        }
      }
      BKE_image_release_ibuf(image, ibuf, lock);
    }
  }
  return image;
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

/**
 * Two materials over the same Curve Patch content, one stored as a full map and one packed as an
 * ATLAS: the islands 64x64 at (0, 0) and (960, 960) of a 1024 canvas. Both maps hold the very same
 * logical pattern; the packed one goes through the production repack, so its atlas pixels are the
 * ones `BKE_paint_layers_content_regions_apply` made, not a hand-copied approximation.
 */
struct IslandMaterials {
  Material *full = nullptr;
  Material *atlas = nullptr;
  Image *atlas_map = nullptr;
};

static IslandMaterials make_island_materials(
    Main &bmain, const char *prefix, const int side, Span<rcti> patches, const bool tiled = false)
{
  const auto fill = [&](uchar *p, const int x, const int y) {
    for (const rcti &patch : patches) {
      if (x >= patch.xmin && x < patch.xmax && y >= patch.ymin && y < patch.ymax) {
        curve_patch_pattern_texel(p, x, y);
        return;
      }
    }
    p[0] = p[1] = p[2] = p[3] = 0;
  };
  IslandMaterials out;
  const std::string full_name = std::string(prefix) + "Full";
  const std::string atlas_name = std::string(prefix) + "Atlas";
  Image *full_map = add_pattern_byte_map(bmain, full_name.c_str(), side, fill, tiled);
  out.atlas_map = add_pattern_byte_map(bmain, atlas_name.c_str(), side, fill, tiled);
  if (full_map == nullptr || out.atlas_map == nullptr) {
    return out;
  }
  const std::string full_mat = std::string(prefix) + "FullMat";
  const std::string atlas_mat = std::string(prefix) + "AtlasMat";
  out.full = add_curve_patch_material(bmain, full_mat.c_str(), side, full_map, nullptr);
  out.atlas = add_curve_patch_material(bmain, atlas_mat.c_str(), side, out.atlas_map, nullptr);
  if (out.full == nullptr || out.atlas == nullptr) {
    return out;
  }

  PaintLayerContentRegions regions;
  if (!paint_layers::content_atlas::layout_build(patches, side, regions) ||
      regions.layout != MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS)
  {
    ADD_FAILURE() << "the patches do not describe an ATLAS";
    return out;
  }
  MaterialPaintLayer *owner = static_cast<MaterialPaintLayer *>(out.atlas->paint_layers.first);
  MaterialPaintLayer *effect = nullptr;
  if (owner != nullptr) {
    effect = static_cast<MaterialPaintLayer *>(owner->effects.first);
  }
  if (effect == nullptr || !BKE_paint_layers_content_regions_apply(*out.atlas, *effect, regions)) {
    ADD_FAILURE() << "the atlas could not be packed";
    return out;
  }
  return out;
}

/**
 * The ATLAS composite of \a side must equal the same content stored whole, texel for texel. \a
 * tiled builds the production map shape: a tiled image holding only the base tile 1001.
 */
static void expect_atlas_composites_like_the_full_map(Main &bmain,
                                                      const char *prefix,
                                                      const bool tiled)
{
  const int side = 1024;
  const Vector<rcti> patches = {rcti{0, 64, 0, 64}, rcti{960, 1024, 960, 1024}};
  const IslandMaterials materials = make_island_materials(bmain, prefix, side, patches, tiled);
  ASSERT_NE(materials.full, nullptr);
  ASSERT_NE(materials.atlas, nullptr);

  Vector<float> full_pixels;
  Vector<float> atlas_pixels;
  int full_width = 0;
  int full_height = 0;
  int atlas_width = 0;
  int atlas_height = 0;
  ASSERT_TRUE(render_channel(
      *materials.full, PAINT_MATERIAL_CHANNEL_BASE_COLOR, full_pixels, full_width, full_height));
  ASSERT_TRUE(render_channel(*materials.atlas,
                             PAINT_MATERIAL_CHANNEL_BASE_COLOR,
                             atlas_pixels,
                             atlas_width,
                             atlas_height));
  ASSERT_EQ(full_width, side);
  ASSERT_EQ(atlas_width, full_width);
  ASSERT_EQ(atlas_height, full_height);
  ASSERT_EQ(full_pixels.size(), atlas_pixels.size());
  float max_diff = 0.0f;
  int64_t max_diff_index = 0;
  for (const int64_t i : full_pixels.index_range()) {
    const float diff = std::abs(atlas_pixels[i] - full_pixels[i]);
    if (diff > max_diff) {
      max_diff = diff;
      max_diff_index = i;
    }
  }
  EXPECT_LE(max_diff, 1.0f / 255.0f)
      << "component " << max_diff_index << " differs between the atlas and the full map";
}

TEST_F(PaintLayersTestBase, atlas_composite_equals_the_full_map)
{
  expect_atlas_composites_like_the_full_map(*bmain, "AtlasParity", false);
}

/** The production shape: full and packed maps are both tiled images holding only tile 1001. */
TEST_F(PaintLayersTestBase, a_tiled_atlas_composites_like_the_full_tiled_map)
{
  expect_atlas_composites_like_the_full_map(*bmain, "AtlasTiledParity", true);
}

TEST_F(PaintLayersTestBase, atlas_composite_is_transparent_outside_every_island)
{
  const int side = 1024;
  const Vector<rcti> patches = {rcti{0, 64, 0, 64}, rcti{960, 1024, 960, 1024}};
  const IslandMaterials materials = make_island_materials(*bmain, "AtlasOutside", side, patches);
  ASSERT_NE(materials.atlas, nullptr);

  Vector<PaintMaterialCompositeImageLayer> layers;
  ASSERT_TRUE(BKE_paint_layers_composite_image_layers(
      *materials.atlas, PAINT_MATERIAL_CHANNEL_BASE_COLOR, layers));
  int width = 0;
  int height = 0;
  ASSERT_TRUE(BKE_paint_material_composite_stack_dimensions(layers, width, height));
  ASSERT_EQ(width, side);
  Vector<float> pixels(int64_t(width) * height * 4);
  const float transparent_bottom[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  ASSERT_TRUE(BKE_paint_material_composite_eval_images_linear(
      layers,
      PaintMaterialCompositeLinearTarget::frame(pixels, width),
      nullptr,
      nullptr,
      transparent_bottom));

  /* Between the islands nothing covers the transparent bottom. */
  const float *outside = linear_pixel(pixels, width, 512, 512);
  EXPECT_FLOAT_EQ(outside[3], 0.0f);
  EXPECT_FLOAT_EQ(outside[0], 0.0f);
  /* And each island still paints. */
  for (const rcti &patch : patches) {
    const float *inside = linear_pixel(pixels, width, patch.xmin + 32, patch.ymin + 32);
    EXPECT_GT(inside[3], 0.5f) << "island at " << patch.xmin << "," << patch.ymin;
  }
}

TEST_F(PaintLayersTestBase, atlas_description_names_two_islands)
{
  const int side = 1024;
  const Vector<rcti> patches = {rcti{0, 64, 0, 64}, rcti{960, 1024, 960, 1024}};
  const IslandMaterials materials = make_island_materials(*bmain, "AtlasDescribe", side, patches);
  ASSERT_NE(materials.atlas, nullptr);

  Vector<PaintMaterialCompositeImageLayer> layers;
  ASSERT_TRUE(BKE_paint_layers_composite_image_layers(
      *materials.atlas, PAINT_MATERIAL_CHANNEL_BASE_COLOR, layers));
  const PaintMaterialCompositeCorrection *correction = correction_for_image(layers,
                                                                            *materials.atlas_map);
  ASSERT_NE(correction, nullptr);
  EXPECT_EQ(correction->content_islands.size(), 2);
  /* The whole-map crop Mapping is not described: each island carries its own. */
  EXPECT_FALSE(correction->mapping.enabled);
  for (const PaintMaterialCompositeIsland &island : correction->content_islands) {
    EXPECT_TRUE(island.mapping.enabled);
    EXPECT_EQ(island.mapping.wrap, MA_PAINT_LAYER_MAPPING_WRAP_CLIP);
    EXPECT_FLOAT_EQ(island.mapping.rotation, 0.0f);
  }
}

TEST_F(PaintLayersTestBase, atlas_island_layout_moves_the_stack_hash)
{
  const int side = 1024;
  const Vector<rcti> patches = {rcti{0, 64, 0, 64}, rcti{960, 1024, 960, 1024}};
  const IslandMaterials materials = make_island_materials(*bmain, "AtlasHash", side, patches);
  ASSERT_NE(materials.atlas, nullptr);

  Vector<PaintMaterialCompositeImageLayer> layers;
  ASSERT_TRUE(BKE_paint_layers_composite_image_layers(
      *materials.atlas, PAINT_MATERIAL_CHANNEL_BASE_COLOR, layers));
  const uint64_t base_hash = BKE_paint_material_composite_stack_hash(layers);

  /* Moving an island is a layout edit: it must retire the cached composite. */
  Vector<PaintMaterialCompositeImageLayer> moved = layers;
  bool moved_island = false;
  for (PaintMaterialCompositeImageLayer &layer : moved) {
    for (PaintMaterialCompositeCorrection &correction : layer.content_corrections) {
      if (!correction.content_islands.is_empty()) {
        correction.content_islands[0].logical_rect[2] += 0.01f;
        moved_island = true;
      }
    }
  }
  ASSERT_TRUE(moved_island);
  EXPECT_NE(BKE_paint_material_composite_stack_hash(moved), base_hash);

  /* A value-only edit -- different stored pixels, the same image and layout -- must not move it:
   * the pixel version is the cache's subscription, not the hash's business. */
  void *lock = nullptr;
  ImBuf *ibuf = BKE_image_acquire_ibuf(materials.atlas_map, nullptr, &lock);
  ASSERT_NE(ibuf, nullptr);
  uchar *pixels = ibuf->byte_data_for_write();
  ASSERT_NE(pixels, nullptr);
  pixels[0] = uchar(pixels[0] ^ 0x5A);
  BKE_image_release_ibuf(materials.atlas_map, ibuf, lock);

  Vector<PaintMaterialCompositeImageLayer> repainted;
  ASSERT_TRUE(BKE_paint_layers_composite_image_layers(
      *materials.atlas, PAINT_MATERIAL_CHANNEL_BASE_COLOR, repainted));
  EXPECT_EQ(BKE_paint_material_composite_stack_hash(repainted), base_hash);
}

/** A Curve Patch ATLAS is laid one island per region, which no GPU pass has: the whole stack must
 * fall back to the CPU composite rather than sample the atlas at its own UV across the preview. */
TEST_F(PaintLayersTestBase, a_curve_patch_island_layout_is_not_laid_by_the_gpu_path)
{
  /* A plain map row the GPU path lays, as the control. */
  ASSERT_NE(add_paint_row(*ma, "GpuRow", add_byte_map(*bmain, "GpuRowMap", 4, 30, 60, 90)),
            nullptr);
  Vector<PaintMaterialCompositeImageLayer> layers;
  ASSERT_TRUE(BKE_paint_layers_composite_image_layers(
      *ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, layers));
  ASSERT_EQ(layers.size(), 1);
  ASSERT_EQ(BKE_paint_layers_gpu_unsupported_reason(layers[0]), nullptr);

  PaintMaterialCompositeIsland island;
  island.mapping.enabled = true;
  layers[0].content_islands.append(island);
  EXPECT_NE(BKE_paint_layers_gpu_unsupported_reason(layers[0]), nullptr)
      << "an island row has no GPU branch";

  /* The correction form: the ATLAS is described as a content correction of its owner row. */
  const int side = 1024;
  const Vector<rcti> patches = {rcti{0, 64, 0, 64}, rcti{960, 1024, 960, 1024}};
  const IslandMaterials materials = make_island_materials(*bmain, "AtlasGpu", side, patches);
  ASSERT_NE(materials.atlas, nullptr);
  Vector<PaintMaterialCompositeImageLayer> atlas_layers;
  ASSERT_TRUE(BKE_paint_layers_composite_image_layers(
      *materials.atlas, PAINT_MATERIAL_CHANNEL_BASE_COLOR, atlas_layers));
  ASSERT_EQ(atlas_layers.size(), 1);
  ASSERT_EQ(atlas_layers[0].content_corrections.size(), 1);
  EXPECT_FALSE(atlas_layers[0].content_corrections[0].content_islands.is_empty());
  EXPECT_NE(BKE_paint_layers_gpu_unsupported_reason(atlas_layers[0]), nullptr)
      << "an island correction has no GPU branch";
}

/** A cropped SINGLE map as the stack's only content is a crop of the logical canvas, not a canvas
 * of its own: the description carries the logical side, and the stack sizes itself by it. */
TEST_F(PaintLayersTestBase, a_cropped_single_map_sizes_the_logical_canvas)
{
  const int side = 4096;
  const int crop_w = 512;
  const int crop_h = 704;
  const float rect[4] = {0.0f, 0.0f, float(crop_w) / float(side), float(crop_h) / float(side)};
  Image *cropped = add_pattern_byte_map_rect(
      *bmain, "CropCanvasMap", crop_w, crop_h, [](uchar *p, const int x, const int y) {
        curve_patch_pattern_texel(p, x, y);
      });
  ASSERT_NE(cropped, nullptr);
  Material *ma_crop = add_curve_patch_only_material(
      *bmain, "CropCanvasMat", side, cropped, rect);
  ASSERT_NE(ma_crop, nullptr);

  Vector<PaintMaterialCompositeImageLayer> layers;
  ASSERT_TRUE(BKE_paint_layers_composite_image_layers(
      *ma_crop, PAINT_MATERIAL_CHANNEL_BASE_COLOR, layers));
  ASSERT_EQ(layers.size(), 1);
  ASSERT_EQ(layers[0].content_corrections.size(), 1);
  /* The crop's stored map is 512x704; its canvas is the 4096 the rectangle was cut from. */
  EXPECT_EQ(layers[0].content_corrections[0].content_logical_side, side);
  EXPECT_EQ(layers[0].content_logical_side, 0) << "the owner row carries no crop itself";
  int width = 0;
  int height = 0;
  ASSERT_TRUE(BKE_paint_material_composite_stack_dimensions(layers, width, height));
  EXPECT_EQ(width, side);
  EXPECT_EQ(height, side);
}

/** The crop's pixels land where they were cut from on the logical canvas: the composite matches the
 * same content stored whole in a full-size map, rather than stretching the crop over a small
 * canvas. */
TEST_F(PaintLayersTestBase, a_cropped_single_bottom_row_composites_unstretched)
{
  const int side = 1024;
  const int crop_w = 128;
  const int crop_h = 176;
  const float rect[4] = {0.0f, 0.0f, float(crop_w) / float(side), float(crop_h) / float(side)};

  Image *full = add_pattern_byte_map(
      *bmain, "CropCanvasFull", side, [&](uchar *p, const int x, const int y) {
        if (x < crop_w && y < crop_h) {
          curve_patch_pattern_texel(p, x, y);
        }
        else {
          p[0] = p[1] = p[2] = p[3] = 0;
        }
      });
  Image *cropped = add_pattern_byte_map_rect(
      *bmain, "CropCanvasPart", crop_w, crop_h, [](uchar *p, const int x, const int y) {
        curve_patch_pattern_texel(p, x, y);
      });
  ASSERT_NE(full, nullptr);
  ASSERT_NE(cropped, nullptr);

  Material *full_ma = add_curve_patch_only_material(
      *bmain, "CropCanvasFullMat", side, full, nullptr);
  Material *cropped_ma = add_curve_patch_only_material(
      *bmain, "CropCanvasPartMat", side, cropped, rect);
  ASSERT_NE(full_ma, nullptr);
  ASSERT_NE(cropped_ma, nullptr);

  Vector<float> full_pixels;
  Vector<float> cropped_pixels;
  int full_width = 0;
  int full_height = 0;
  int cropped_width = 0;
  int cropped_height = 0;
  ASSERT_TRUE(render_channel(
      *full_ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, full_pixels, full_width, full_height));
  ASSERT_TRUE(render_channel(*cropped_ma,
                             PAINT_MATERIAL_CHANNEL_BASE_COLOR,
                             cropped_pixels,
                             cropped_width,
                             cropped_height));
  ASSERT_EQ(full_width, side);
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
}

/** A generator mask item lays only once its bake stands: the CPU describe leaves an unbaked
 * Curvature out of the mask -- the stack reads as the base alone, the rule the graph's mask walk
 * asks through #paint_layer_generator_lays -- and lays it once the slot takes the atlas. */
TEST_F(PaintLayersTestBase, generator_mask_item_in_the_cpu_mask_waits_for_its_bake)
{
  const int ref = 4;
  float bottom[4];
  BKE_paint_layers_channel_bottom_color(PAINT_MATERIAL_CHANNEL_BASE_COLOR, bottom);
  auto mix = [&](const float *base, const float *top, const float t, const int k) {
    return base[k] + (top[k] - base[k]) * t;
  };

  Image *bottom_map = add_byte_map(*bmain, "OwnerMap", ref, 200, 40, 10);
  MaterialPaintLayer *owner = add_paint_row(*ma, "Owner", bottom_map);
  ASSERT_NE(owner, nullptr);
  /* The owner alone: the read every masked one below is held against. */
  Vector<float> baseline;
  int width = 0;
  int height = 0;
  ASSERT_TRUE(render_channel(*ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, baseline, width, height));
  ASSERT_EQ(width, ref);

  /* The base mask first: a mask item sits over one, and the Add refuses one without. */
  ASSERT_NE(BKE_paint_layers_mask_add(*ma, owner, 0.5f), nullptr);
  MaterialPaintLayer *item = BKE_paint_layers_mask_item_add(
      *ma, owner, MA_PAINT_LAYER_SOURCE_GENERATOR, "Mask Curvature");
  ASSERT_NE(item, nullptr);
  EXPECT_TRUE(BKE_paint_layers_generator_kind_set(*ma, *item, MA_PAINT_LAYER_GENERATOR_CURVATURE));

  /* No bake in the slot: the item lays nothing, so the mask is the base's half alone. */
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

  /* The bake lands: the item's grey joins the mask. The Edges mode maps a curvature above the
   * half to `(v - 0.5) * 2`, and the fresh ramp reads it linearly, so a rise of the atlas grey
   * along x keeps the coverage rising -- a masked read the base alone cannot produce. */
  Image *atlas = add_float_atlas(
      *bmain, "CurvatureAtlas", ref, ref, [](float *p, const int x, const int /*y*/) {
        p[0] = 0.7f + 0.05f * x;
        p[1] = 0.0f;
        p[2] = 0.0f;
        p[3] = 0.0f;
      });
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*ma, MA_MESH_MAP_CURVATURE, atlas));
  EXPECT_NEAR(float_red(*atlas, 1, 0), 0.75f, 1e-5f);

  /* A generator mask item is laid by the combined GPU mask pass: the pass evaluates the pattern
   * with its own port of the CPU factor and samples the atlas image directly, so the stack no
   * longer has to fall back to the CPU composite. */
  Vector<PaintMaterialCompositeImageLayer> described;
  ASSERT_TRUE(BKE_paint_layers_composite_image_layers(
      *ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, described));
  ASSERT_FALSE(described.is_empty());
  EXPECT_EQ(BKE_paint_layers_gpu_unsupported_reason(described[0]), nullptr)
      << "a Curvature generator mask item is laid by the GPU combined mask pass";

  Vector<float> baked;
  ASSERT_TRUE(render_channel(*ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, baked, width, height));
  ASSERT_EQ(baked.size(), pixels.size());
  bool moved = false;
  for (const int64_t i : baked.index_range()) {
    if (fabsf(baked[i] - pixels[i]) > 1e-4f) {
      moved = true;
      break;
    }
  }
  EXPECT_TRUE(moved) << "the laid Curvature item changed no texel of the CPU mask";
}

/** The composite's description of \a ma's Base Color stack, or the empty payload when the stack
 * does not describe. */
static PaintMaterialCompositeGradient describe_base_color(Material &ma)
{
  Vector<PaintMaterialCompositeImageLayer> layers;
  if (!BKE_paint_layers_composite_image_layers(ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, layers) ||
      layers.is_empty())
  {
    return {};
  }
  return layers[0].gradient;
}

/** A Curvature row over the material's baked atlas, for the factor tests below. */
static MaterialPaintLayer *add_curvature_row(Material &ma)
{
  MaterialPaintLayer *row = BKE_paint_layers_generator_add(
      ma, MA_PAINT_LAYER_GENERATOR_CURVATURE, "Curvature", nullptr, PaintLayerPlace::Above);
  EXPECT_NE(row, nullptr);
  return row;
}

/** An Ambient Occlusion generator row over the material's baked atlas, for the local-tail tests. */
static MaterialPaintLayer *add_ao_row(Material &ma)
{
  MaterialPaintLayer *row = BKE_paint_layers_generator_add(
      ma, MA_PAINT_LAYER_GENERATOR_AMBIENT_OCCLUSION, "AO", nullptr, PaintLayerPlace::Above);
  EXPECT_NE(row, nullptr);
  return row;
}

/**
 * The AO local tail in SP order: the 9-tap local blur first, then the balance/contrast range
 * remap. The reference averages the neutral factor at the nine blur taps and remaps the mean, so
 * a remap applied before the blur would land elsewhere.
 */
TEST_F(PaintLayersTestBase, ao_local_blur_balance_contrast_order)
{
  const int side = 16;
  const float center_u = 0.52f;
  const float center_v = 0.47f;
  ASSERT_NE(add_ao_row(*ma), nullptr);
  Image *atlas = add_float_atlas(
      *bmain, "AOAtlas", side, side, [](float *p, const int x, const int y) {
        p[0] = 0.1f + 0.8f * float((x * 5 + y * 11) % 7) / 6.0f;
        p[1] = 0.0f;
        p[2] = 0.0f;
        p[3] = 0.0f;
      });
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*ma, MA_MESH_MAP_AO, atlas));

  const PaintMaterialCompositeGradient described = describe_base_color(*ma);
  ASSERT_TRUE(described.enabled);
  PaintMaterialCompositeGradient neutral = described;
  neutral.params[PAINT_LAYER_GEN_MESH_MAP_BLUR] = 0.0f;
  neutral.params[PAINT_LAYER_GEN_MESH_MAP_BALANCE] = 0.5f;
  neutral.params[PAINT_LAYER_GEN_MESH_MAP_CONTRAST] = 0.0f;
  neutral.params[PAINT_LAYER_GEN_MESH_MAP_INVERT] = 0.0f;

  PaintMaterialCompositeGradient tailed = neutral;
  tailed.params[PAINT_LAYER_GEN_MESH_MAP_BLUR] = 1.0f;
  tailed.params[PAINT_LAYER_GEN_MESH_MAP_BALANCE] = 0.7f;
  tailed.params[PAINT_LAYER_GEN_MESH_MAP_CONTRAST] = 0.4f;

  const float step = paint_layer_generator_local_blur_radius(1.0f) * 0.5f;
  float sum = 0.0f;
  for (const int dy : {-1, 0, 1}) {
    for (const int dx : {-1, 0, 1}) {
      sum += paint_layer_generator_ambient_occlusion_cpu_factor(
          neutral,
          float3(center_u + float(dx) * step, center_v + float(dy) * step, 0.0f));
    }
  }
  const float expected = paint_layer_generator_curvature_range_remap(
      sum / 9.0f, paint_layer_generator_balance01_to_remap(0.7f), 0.4f);
  EXPECT_NEAR(paint_layer_generator_ambient_occlusion_cpu_factor(
                  tailed, float3(center_u, center_v, 0.0f)),
              expected,
              1e-5f);
}

/** The AO global tail: the finished local factor through the 0.5-neutral range remap and invert. */
TEST_F(PaintLayersTestBase, ao_global_range_remap_and_invert)
{
  const int side = 16;
  ASSERT_NE(add_ao_row(*ma), nullptr);
  Image *atlas = add_float_atlas(
      *bmain, "AOAtlas", side, side, [side](float *p, const int x, const int y) {
        p[0] = 0.05f + 0.9f * float(x + 2 * y) / float(3 * (side - 1));
        p[1] = 0.0f;
        p[2] = 0.0f;
        p[3] = 0.0f;
      });
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*ma, MA_MESH_MAP_AO, atlas));

  const PaintMaterialCompositeGradient described = describe_base_color(*ma);
  ASSERT_TRUE(described.enabled);
  PaintMaterialCompositeGradient plain = described;
  plain.params[PAINT_LAYER_GEN_MESH_MAP_GLOBAL_BLUR] = 0.0f;
  plain.params[PAINT_LAYER_GEN_MESH_MAP_GLOBAL_BALANCE] = 0.5f;
  plain.params[PAINT_LAYER_GEN_MESH_MAP_GLOBAL_CONTRAST] = 0.0f;
  plain.params[PAINT_LAYER_GEN_MESH_MAP_GLOBAL_INVERT] = 0.0f;

  PaintMaterialCompositeGradient shaped = plain;
  shaped.params[PAINT_LAYER_GEN_MESH_MAP_GLOBAL_BALANCE] = 0.75f;
  shaped.params[PAINT_LAYER_GEN_MESH_MAP_GLOBAL_CONTRAST] = 0.5f;
  shaped.params[PAINT_LAYER_GEN_MESH_MAP_GLOBAL_INVERT] = 1.0f;

  /* The global tail lives in the sampler around the kind's raw factor, not inside the factor
   * function itself. Drop the ramp so the sampler answers the factor as a grey (the identity band
   * this test wants), then compare the wrapped shaped factor with the wrapped plain one. */
  plain.color_ramp_valid = false;
  shaped.color_ramp_valid = false;

  for (const int t : IndexRange(7)) {
    const float u = (float(t) + 0.5f) / 7.0f;
    const float v = (float((t * 3) % 7) + 0.5f) / 7.0f;
    float base_rgba[4];
    float shaped_rgba[4];
    ASSERT_TRUE(BKE_paint_material_generator_sample_coordinate(
        plain, float3(u, v, 0.0f), base_rgba));
    ASSERT_TRUE(BKE_paint_material_generator_sample_coordinate(
        shaped, float3(u, v, 0.0f), shaped_rgba));
    const float expected = paint_layer_generator_global_apply(base_rgba[0], 0.75f, 0.5f, true);
    EXPECT_NEAR(shaped_rgba[0], expected, 1e-5f);
  }
}

/** A zero local blur is the identity: the factor reads the atlas texel through the neutral tail. */
TEST_F(PaintLayersTestBase, mesh_map_local_blur_zero_is_identity)
{
  const int side = 8;
  ASSERT_NE(add_ao_row(*ma), nullptr);
  Image *atlas = add_float_atlas(
      *bmain, "AOAtlas", side, side, [](float *p, const int /*x*/, const int /*y*/) {
        p[0] = 0.3f;
        p[1] = 0.0f;
        p[2] = 0.0f;
        p[3] = 0.0f;
      });
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*ma, MA_MESH_MAP_AO, atlas));

  const PaintMaterialCompositeGradient gradient = describe_base_color(*ma);
  ASSERT_TRUE(gradient.enabled);
  EXPECT_FLOAT_EQ(gradient.params[PAINT_LAYER_GEN_MESH_MAP_BLUR], 0.0f);
  EXPECT_NEAR(paint_layer_generator_ambient_occlusion_cpu_factor(
                  gradient, float3(0.5f, 0.5f, 0.0f)),
              0.3f,
              1e-5f);
}

/**
 * A Curvature row written before the SP Global block stored `global_balance` in -1..1 with zero
 * neutral. The migration maps it to the 0..1/0.5-neutral slider, and `global_invert` marks the row
 * as already migrated so a later read never converts the new value again.
 */
TEST_F(PaintLayersTestBase, legacy_curvature_global_balance_migrates)
{
  MaterialPaintLayer *row = add_curvature_row(*ma);
  ASSERT_NE(row, nullptr);
  IDProperty *group = row->system_properties;
  ASSERT_NE(group, nullptr);
  IDProperty *invert = IDP_GetPropertyFromGroup(group, "global_invert");
  ASSERT_NE(invert, nullptr);
  IDP_FreeFromGroup(group, invert);

  ASSERT_TRUE(paint_layer_kind_param_set(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE, 0.0f));
  BKE_paint_layers_generator_global_params_migrate(*row);
  EXPECT_FLOAT_EQ(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE),
                  0.5f);
  EXPECT_NE(IDP_GetPropertyFromGroup(group, "global_invert"), nullptr);

  /* Idempotent: the new value is not converted a second time. */
  ASSERT_TRUE(paint_layer_kind_param_set(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE, 0.25f));
  BKE_paint_layers_generator_global_params_migrate(*row);
  EXPECT_FLOAT_EQ(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE),
                  0.25f);
}

/**
 * The map family's old local tail was additive `brightness` plus `contrast` around the half (one
 * neutral). The migration turns their defaults into the neutral SP pair and marks the row with
 * `global_invert`.
 */
TEST_F(PaintLayersTestBase, legacy_map_levels_migrate_to_the_sp_tail)
{
  MaterialPaintLayer *row = add_ao_row(*ma);
  ASSERT_NE(row, nullptr);
  IDProperty *group = row->system_properties;
  ASSERT_NE(group, nullptr);
  IDProperty *invert = IDP_GetPropertyFromGroup(group, "global_invert");
  ASSERT_NE(invert, nullptr);
  IDP_FreeFromGroup(group, invert);

  /* The old schema's brightness key, which the current schema no longer carries. */
  IDProperty *brightness = bke::idprop::create("brightness", 0.0f).release();
  IDP_AddToGroup(group, brightness);
  ASSERT_TRUE(paint_layer_kind_param_set(*row, PAINT_LAYER_GEN_MESH_MAP_CONTRAST, 1.0f));

  BKE_paint_layers_generator_global_params_migrate(*row);
  EXPECT_FLOAT_EQ(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_MESH_MAP_BALANCE), 0.5f);
  EXPECT_FLOAT_EQ(paint_layer_kind_param_get(*row, PAINT_LAYER_GEN_MESH_MAP_CONTRAST), 0.0f);
  EXPECT_NE(IDP_GetPropertyFromGroup(group, "global_invert"), nullptr);
}

/**
 * The Curvature factor without a ladder: every size answers the atlas's own response, accumulated
 * by the default weights and read through the mode. The one formula the row's defaults stand for.
 */
TEST_F(PaintLayersTestBase, curvature_cpu_accumulates_the_atlas_response)
{
  const int side = 16;
  /* The row first: its Add creates the bake maps, and a generated atlas written before that setup
   * can be regenerated from its blank colour. */
  ASSERT_NE(add_curvature_row(*ma), nullptr);
  Image *atlas = add_float_atlas(
      *bmain, "CurvatureAtlas", side, side, [](float *p, const int x, const int /*y*/) {
        p[0] = 0.2f + 0.6f * float(x) / 15.0f;
        p[1] = 0.0f;
        p[2] = 0.0f;
        p[3] = 0.0f;
      });
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*ma, MA_MESH_MAP_CURVATURE, atlas));
  /* A blank atlas would make the expected value below an empty formula. */
  EXPECT_NEAR(float_red(*atlas, 1, 2), 0.2f + 0.6f * 1.0f / 15.0f, 1e-5f);

  const PaintMaterialCompositeGradient gradient = describe_base_color(*ma);
  ASSERT_TRUE(gradient.enabled);
  for (const int i : IndexRange(PAINT_LAYERS_CURVATURE_LEVELS_NUM)) {
    EXPECT_EQ(gradient.mesh_map_levels[i].atlas, nullptr) << "level " << i + 1;
  }

  /* A texel centre: the bilinear read returns that texel exactly, so the expected value is the
   * atlas's own R through the pure formula and the one shared tail. */
  const float u = 1.5f / float(side);
  const float v = 2.5f / float(side);
  const float atlas_value = float_red(*atlas, 1, 2);
  float responses[PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM];
  const float response = paint_layer_generator_curvature_response_atlas(atlas_value);
  for (float &r : responses) {
    r = response;
  }
  float weights[PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM];
  for (const int i : IndexRange(PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM)) {
    weights[i] = gradient.params[PAINT_LAYER_GEN_CURVATURE_SHARP + i];
  }
  const float expected = paint_layer_generator_global_apply(
      paint_layer_generator_levels_apply(
          paint_layer_generator_curvature_factor(
              responses, weights, int(gradient.params[PAINT_LAYER_GEN_CURVATURE_MODE])),
          gradient.params[PAINT_LAYER_GEN_CURVATURE_BRIGHTNESS],
          gradient.params[PAINT_LAYER_GEN_CURVATURE_CONTRAST],
          gradient.params[PAINT_LAYER_GEN_CURVATURE_INVERT] != 0.0f),
      gradient.params[PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE],
      gradient.params[PAINT_LAYER_GEN_CURVATURE_GLOBAL_CONTRAST],
      gradient.params[PAINT_LAYER_GEN_CURVATURE_GLOBAL_INVERT] != 0.0f);
  const float factor = paint_layer_generator_curvature_cpu_factor(gradient, float3(u, v, 0.0f));
  EXPECT_NEAR(factor, expected, 1e-5f);
}

/** The global blur averages the finished factor over a 3x3 grid one radius/2 apart: the CPU
 * factor at a texel is the mean of the unblurred factor at the nine tap coordinates. */
TEST_F(PaintLayersTestBase, curvature_cpu_blur_averages_nine_taps)
{
  const int side = 32;
  /* The row first: its Add creates the bake maps, and a generated atlas written before that setup
   * can be regenerated from its blank colour. */
  ASSERT_NE(add_curvature_row(*ma), nullptr);
  Image *atlas = add_float_atlas(
      *bmain, "CurvatureAtlas", side, side, [](float *p, const int x, const int y) {
        p[0] = 0.2f + 0.6f * float((x * 7 + y * 13) % 9) / 8.0f;
        p[1] = 0.0f;
        p[2] = 0.0f;
        p[3] = 0.0f;
      });
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*ma, MA_MESH_MAP_CURVATURE, atlas));
  EXPECT_NEAR(float_red(*atlas, 1, 1), 0.35f, 1e-5f);
  const PaintMaterialCompositeGradient described = describe_base_color(*ma);
  ASSERT_TRUE(described.enabled);

  PaintMaterialCompositeGradient plain = described;
  plain.params[PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR] = 0.0f;
  plain.params[PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE] = 0.5f;
  plain.params[PAINT_LAYER_GEN_CURVATURE_GLOBAL_CONTRAST] = 0.0f;
  PaintMaterialCompositeGradient blurred = plain;
  blurred.params[PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR] = 1.0f;

  /* The radius/2 spacing the taps use, as the CPU blur computes it. */
  const float step = paint_layer_generator_curvature_blur_radius(1.0f) * 0.5f;
  bool moved = false;
  for (const float3 &center : {float3(0.52f, 0.52f, 0.0f), float3(0.31f, 0.73f, 0.0f)}) {
    float sum = 0.0f;
    for (const int dy : {-1, 0, 1}) {
      for (const int dx : {-1, 0, 1}) {
        sum += paint_layer_generator_curvature_cpu_factor(
            plain, center + float3(float(dx) * step, float(dy) * step, 0.0f));
      }
    }
    const float expected = sum / 9.0f;
    const float actual = paint_layer_generator_curvature_cpu_factor(blurred, center);
    EXPECT_NEAR(actual, expected, 1e-6f);
    if (fabsf(actual - paint_layer_generator_curvature_cpu_factor(plain, center)) > 1e-4f) {
      moved = true;
    }
  }
  EXPECT_TRUE(moved) << "the blur averaged the same value the unblurred factor reads";
}

TEST_F(PaintLayersTestBase, curvature_cpu_reads_the_built_levels)
{
  const int side = 16;
  /* The row first: its Add creates the bake maps, and a generated atlas written before that setup
   * can be regenerated from its blank colour. */
  ASSERT_NE(add_curvature_row(*ma), nullptr);
  Image *atlas = add_float_atlas(
      *bmain, "CurvatureAtlas", side, side, [](float *p, const int x, const int y) {
        p[0] = 0.05f + 0.85f * float(x + y) / float(2 * (side - 1));
        p[1] = 0.0f;
        p[2] = 0.0f;
        p[3] = 0.0f;
      });
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*ma, MA_MESH_MAP_CURVATURE, atlas));
  EXPECT_NEAR(float_red(*atlas, 1, 1), 0.05f + 0.85f * 2.0f / 30.0f, 1e-5f);
  MaterialMeshMapSlot *slot = BKE_mesh_maps_slot_find(*ma, MA_MESH_MAP_CURVATURE);
  ASSERT_NE(slot, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_curvature_levels_ensure(*bmain, *ma, *slot));

  const PaintMaterialCompositeGradient described = describe_base_color(*ma);
  ASSERT_TRUE(described.enabled);
  for (const int i : IndexRange(PAINT_LAYERS_CURVATURE_LEVELS_NUM)) {
    EXPECT_NE(described.mesh_map_levels[i].atlas, nullptr) << "level " << i + 1;
  }

  PaintMaterialCompositeGradient atlas_only = described;
  for (PaintMaterialMeshMapAtlasRef &level : atlas_only.mesh_map_levels) {
    level = {};
  }

  bool moved = false;
  for (const int t : IndexRange(5)) {
    const float u = (float(t) + 0.5f) / 8.0f;
    const float v = (float(t) + 0.5f) / 8.0f;
    const float with_levels = paint_layer_generator_curvature_cpu_factor(
        described, float3(u, v, 0.0f));
    const float without_levels = paint_layer_generator_curvature_cpu_factor(
        atlas_only, float3(u, v, 0.0f));
    if (fabsf(with_levels - without_levels) > 1e-4f) {
      moved = true;
    }
  }
  EXPECT_TRUE(moved) << "the built levels did not move the CPU factor";
}

/** The preview's description of a Curvature row follows a re-bake of its atlas: the stack hash is
 * what the composite cache and the row bake are keyed on, so a re-bake in place has to move it or
 * the Image Editor keeps the pixels of the old bake. */
TEST_F(PaintLayersTestBase, curvature_preview_hash_follows_the_atlas_pixel_version)
{
  ASSERT_NE(add_curvature_row(*ma), nullptr);
  Image *atlas = add_float_atlas(
      *bmain, "CurvatureAtlas", 16, 16, [](float *p, const int x, const int /*y*/) {
        p[0] = 0.1f + 0.8f * float(x) / 15.0f;
        p[1] = 0.0f;
        p[2] = 0.0f;
        p[3] = 0.0f;
      });
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*ma, MA_MESH_MAP_CURVATURE, atlas));

  Vector<PaintMaterialCompositeImageLayer> before;
  ASSERT_TRUE(BKE_paint_layers_composite_image_layers(
      *ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, before, /*describe_only=*/true));
  const uint64_t before_hash = BKE_paint_material_composite_stack_hash(before);

  /* The bake commit's mark: the atlas' pixels move, its Image does not. */
  BKE_image_partial_update_mark_full_update(atlas);

  Vector<PaintMaterialCompositeImageLayer> after;
  ASSERT_TRUE(BKE_paint_layers_composite_image_layers(
      *ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, after, /*describe_only=*/true));
  EXPECT_NE(BKE_paint_material_composite_stack_hash(after), before_hash)
      << "the preview still describes the old bake";
}

/** The global balance and contrast remap the finished mask's range rather than shifting it. */
TEST_F(PaintLayersTestBase, curvature_cpu_balance_remaps_the_range)
{
  const int side = 16;
  /* The row first: its Add creates the bake maps, and a generated atlas written before that setup
   * can be regenerated from its blank colour. */
  ASSERT_NE(add_curvature_row(*ma), nullptr);
  Image *atlas = add_float_atlas(
      *bmain, "CurvatureAtlas", side, side, [](float *p, const int x, const int y) {
        p[0] = 0.05f + 0.85f * float(x + y) / float(2 * (side - 1));
        p[1] = 0.0f;
        p[2] = 0.0f;
        p[3] = 0.0f;
      });
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*ma, MA_MESH_MAP_CURVATURE, atlas));
  EXPECT_NEAR(float_red(*atlas, 1, 1), 0.05f + 0.85f * 2.0f / 30.0f, 1e-5f);
  const PaintMaterialCompositeGradient described = describe_base_color(*ma);
  ASSERT_TRUE(described.enabled);

  PaintMaterialCompositeGradient plain = described;
  plain.params[PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE] = 0.5f;
  plain.params[PAINT_LAYER_GEN_CURVATURE_GLOBAL_CONTRAST] = 0.0f;
  plain.params[PAINT_LAYER_GEN_CURVATURE_GLOBAL_INVERT] = 0.0f;
  PaintMaterialCompositeGradient balanced = plain;
  balanced.params[PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE] = 0.7f;
  PaintMaterialCompositeGradient contrasted = plain;
  contrasted.params[PAINT_LAYER_GEN_CURVATURE_GLOBAL_CONTRAST] = 0.5f;
  PaintMaterialCompositeGradient inverted = plain;
  inverted.params[PAINT_LAYER_GEN_CURVATURE_GLOBAL_INVERT] = 1.0f;

  for (const int t : IndexRange(5)) {
    const float u = (float(t) + 0.5f) / float(5);
    const float v = (float(t) + 0.5f) / float(5);
    const float plain_factor = paint_layer_generator_curvature_cpu_factor(plain,
                                                                          float3(u, v, 0.0f));
    EXPECT_NEAR(paint_layer_generator_curvature_cpu_factor(balanced, float3(u, v, 0.0f)),
                paint_layer_generator_global_apply(plain_factor, 0.7f, 0.0f, false),
                1e-5f);
    EXPECT_NEAR(paint_layer_generator_curvature_cpu_factor(contrasted, float3(u, v, 0.0f)),
                paint_layer_generator_global_apply(plain_factor, 0.5f, 0.5f, false),
                1e-5f);
    EXPECT_NEAR(paint_layer_generator_curvature_cpu_factor(inverted, float3(u, v, 0.0f)),
                paint_layer_generator_global_apply(plain_factor, 0.5f, 0.0f, true),
                1e-5f);
  }
}

/** A missing ladder is not an error: every size answers the atlas's own response, so the
 * accumulator never falls off the ladder. */
TEST_F(PaintLayersTestBase, curvature_cpu_missing_levels_fall_back_to_the_atlas)
{
  const int side = 8;
  /* The row first: its Add creates the bake maps, and a generated atlas written before that setup
   * can be regenerated from its blank colour. */
  ASSERT_NE(add_curvature_row(*ma), nullptr);
  Image *atlas = add_float_atlas(*bmain,
                                 "CurvatureAtlas",
                                 side,
                                 side,
                                 [](float *p, const int /*x*/, const int /*y*/) {
                                   p[0] = 0.5f;
                                   p[1] = 0.0f;
                                   p[2] = 0.0f;
                                   p[3] = 0.0f;
                                 });
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*ma, MA_MESH_MAP_CURVATURE, atlas));
  EXPECT_NEAR(float_red(*atlas, 0, 0), 0.5f, 1e-5f);
  /* No level is built, so every rung of the ladder is empty. */
  PaintMaterialCompositeGradient gradient = describe_base_color(*ma);
  ASSERT_TRUE(gradient.enabled);
  for (const int i : IndexRange(PAINT_LAYERS_CURVATURE_LEVELS_NUM)) {
    EXPECT_EQ(gradient.mesh_map_levels[i].atlas, nullptr) << "level " << i + 1;
  }

  /* A neutral atlas and no ladder: both sides stay empty, so Edges is black and Unprocessed is
   * the neutral half. */
  gradient.params[PAINT_LAYER_GEN_CURVATURE_MODE] = float(PAINT_LAYER_GEN_CURVATURE_MODE_EDGES);
  EXPECT_NEAR(paint_layer_generator_curvature_cpu_factor(gradient, float3(0.5f, 0.5f, 0.0f)),
              0.0f,
              1e-5f);
  gradient.params[PAINT_LAYER_GEN_CURVATURE_MODE] = float(
      PAINT_LAYER_GEN_CURVATURE_MODE_UNPROCESSED);
  EXPECT_NEAR(paint_layer_generator_curvature_cpu_factor(gradient, float3(0.5f, 0.5f, 0.0f)),
              0.5f,
              1e-5f);
}

/** A tiled atlas of two tiles, the base filled \a base grey and the second \a second grey, float
 * like the bake writes its atlases. */
static Image *add_tiled_atlas(Main &bmain, const char *name, const float base, const float second)
{
  const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *image = BKE_image_add_generated(
      &bmain, 4, 4, name, 32, true, IMA_GENTYPE_BLANK, black, false, true, true);
  if (image != nullptr) {
    image->alpha_mode = IMA_ALPHA_STRAIGHT;
    if (BKE_image_get_tile(image, PAINT_TILE_NUMBER_BASE) == nullptr) {
      EXPECT_NE(BKE_image_add_tile(image, PAINT_TILE_NUMBER_BASE, nullptr), nullptr);
    }
    EXPECT_NE(BKE_image_add_tile(image, PAINT_TILE_NUMBER_BASE + 1, nullptr), nullptr);
    /* A tile added to a generated image is not generated on its own: it takes the base tile's
     * generation settings and is filled, as the paint target's tile creation does, or the
     * acquisition would try to load it from a file that does not exist. */
    if (ImageTile *second_tile = BKE_image_get_tile(image, PAINT_TILE_NUMBER_BASE + 1)) {
      const ImageTile *base_tile = static_cast<const ImageTile *>(image->tiles.first);
      second_tile->gen_x = base_tile->gen_x;
      second_tile->gen_y = base_tile->gen_y;
      second_tile->gen_type = base_tile->gen_type;
      second_tile->gen_flag = base_tile->gen_flag;
      second_tile->gen_depth = base_tile->gen_depth;
      copy_v4_v4(second_tile->gen_color, base_tile->gen_color);
      EXPECT_TRUE(BKE_image_fill_tile(image, second_tile));
    }
    for (const int tile_number : {PAINT_TILE_NUMBER_BASE, PAINT_TILE_NUMBER_BASE + 1}) {
      ImageUser iuser;
      BKE_imageuser_default(&iuser);
      iuser.tile = tile_number;
      void *lock = nullptr;
      ImBuf *ibuf = BKE_image_acquire_ibuf(image, &iuser, &lock);
      if (ibuf != nullptr) {
        if (ibuf->float_data() != nullptr) {
          float *pixels = ibuf->float_data_for_write();
          const float value = (tile_number == PAINT_TILE_NUMBER_BASE) ? base : second;
          for (const int64_t i : IndexRange(int64_t(ibuf->x) * ibuf->y)) {
            pixels[i * 4 + 0] = value;
            pixels[i * 4 + 1] = value;
            pixels[i * 4 + 2] = value;
            pixels[i * 4 + 3] = 1.0f;
          }
          BKE_image_mark_dirty(image, ibuf);
        }
        BKE_image_release_ibuf(image, ibuf, lock);
      }
    }
  }
  return image;
}

/** The atlas copy reads the tile the describe names: the bake writes one raster per UDIM tile, so
 * the base tile's copy and the second tile's copy are different buffers of different values, and
 * a UV of 1.2 -- the second tile's own range -- composites the second one. */
TEST_F(PaintLayersTestBase, mesh_map_atlas_copy_reads_the_named_tile)
{
  Image *atlas = add_tiled_atlas(*bmain, "TiledAtlas", 0.2f, 0.8f);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(
      BKE_mesh_maps_slot_image_set(*ma, MA_MESH_MAP_CURVATURE, atlas));

  PaintLayersMeshMapAtlasCache pass_cache;
  const PaintMaterialMeshMapAtlasRef base_copy = BKE_paint_material_mesh_map_atlas_get(
      *ma, MA_MESH_MAP_CURVATURE, PAINT_TILE_NUMBER_BASE, &pass_cache);
  const PaintMaterialMeshMapAtlasRef second_copy = BKE_paint_material_mesh_map_atlas_get(
      *ma, MA_MESH_MAP_CURVATURE, PAINT_TILE_NUMBER_BASE + 1, &pass_cache);
  ASSERT_NE(base_copy.atlas, nullptr);
  ASSERT_NE(second_copy.atlas, nullptr);
  EXPECT_EQ(base_copy.atlas->tile_number, PAINT_TILE_NUMBER_BASE);
  EXPECT_EQ(second_copy.atlas->tile_number, PAINT_TILE_NUMBER_BASE + 1);
  /* Two tiles of one image are two entries, not one copy served for both. */
  EXPECT_NE(base_copy.key, second_copy.key);
  ASSERT_EQ(base_copy.atlas->channels.size(), int64_t(4) * 4);
  ASSERT_EQ(second_copy.atlas->channels.size(), int64_t(4) * 4);
  EXPECT_NEAR(base_copy.atlas->channels[0], 0.2f, 1e-6f);
  EXPECT_NEAR(second_copy.atlas->channels[0], 0.8f, 1e-6f);
  /* A pass reads a tile once: the same describe again lands on the cache, not on a new copy. */
  const PaintMaterialMeshMapAtlasRef again = BKE_paint_material_mesh_map_atlas_get(
      *ma, MA_MESH_MAP_CURVATURE, PAINT_TILE_NUMBER_BASE, &pass_cache);
  EXPECT_EQ(again.key, base_copy.key);
  EXPECT_EQ(again.atlas.get(), base_copy.atlas.get());
}

/** A re-bake the pixels still look the same in still invalidates: the copy's key rides the image's
 * #ImageRuntime::pixel_version, which the bake commit marks, so the next describe reads the new
 * bake -- and a pass that holds no cache copies fresh rather than serving a stale one. */
TEST_F(PaintLayersTestBase, mesh_map_atlas_invalidates_when_the_pixel_version_moves)
{
  Image *atlas = add_tiled_atlas(*bmain, "RebakedAtlas", 0.3f, 0.3f);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*ma, MA_MESH_MAP_CURVATURE, atlas));

  PaintLayersMeshMapAtlasCache first_pass;
  const PaintMaterialMeshMapAtlasRef before = BKE_paint_material_mesh_map_atlas_get(
      *ma, MA_MESH_MAP_CURVATURE, PAINT_TILE_NUMBER_BASE, &first_pass);
  ASSERT_NE(before.atlas, nullptr);
  EXPECT_NEAR(before.atlas->channels[0], 0.3f, 1e-6f);

  /* The commit's mark: the pixels stand still, the version moves. */
  BKE_image_partial_update_mark_full_update(atlas);

  PaintLayersMeshMapAtlasCache second_pass;
  const PaintMaterialMeshMapAtlasRef after = BKE_paint_material_mesh_map_atlas_get(
      *ma, MA_MESH_MAP_CURVATURE, PAINT_TILE_NUMBER_BASE, &second_pass);
  ASSERT_NE(after.atlas, nullptr);
  EXPECT_NE(after.key, before.key);
  EXPECT_NEAR(after.atlas->channels[0], 0.3f, 1e-6f);
  /* The old pass's copy is not served again: the second pass made its own. */
  EXPECT_NE(after.atlas.get(), before.atlas.get());
}

/** The session cache serves a copy across passes: a second describe -- a pass of its own -- reads
 * the copy the first pass's payload keeps alive rather than making one, and a re-bake still makes
 * a new one, the pixel version moving the key both caches read. */
TEST_F(PaintLayersTestBase, mesh_map_atlas_main_cache_shares_between_passes)
{
  Image *atlas = add_tiled_atlas(*bmain, "MainCacheAtlas", 0.4f, 0.4f);
  ASSERT_NE(atlas, nullptr);
  ASSERT_TRUE(BKE_mesh_maps_slot_image_set(*ma, MA_MESH_MAP_CURVATURE, atlas));

  PaintLayersMeshMapAtlasCache first_pass;
  first_pass.main_owner = bmain;
  const PaintMaterialMeshMapAtlasRef first = BKE_paint_material_mesh_map_atlas_get(
      *ma, MA_MESH_MAP_CURVATURE, PAINT_TILE_NUMBER_BASE, &first_pass);
  ASSERT_NE(first.atlas, nullptr);

  /* A second pass, a cache of its own: the Main's entries answer before a copy is made. */
  PaintLayersMeshMapAtlasCache second_pass;
  second_pass.main_owner = bmain;
  const PaintMaterialMeshMapAtlasRef second = BKE_paint_material_mesh_map_atlas_get(
      *ma, MA_MESH_MAP_CURVATURE, PAINT_TILE_NUMBER_BASE, &second_pass);
  ASSERT_NE(second.atlas, nullptr);
  EXPECT_EQ(second.key, first.key);
  EXPECT_EQ(second.atlas.get(), first.atlas.get());

  /* The re-bake moves the pixel version, and with it the key: the shared entry stops matching, and
   * the next pass reads a new copy rather than the old bake. */
  BKE_image_partial_update_mark_full_update(atlas);
  PaintLayersMeshMapAtlasCache third_pass;
  third_pass.main_owner = bmain;
  const PaintMaterialMeshMapAtlasRef third = BKE_paint_material_mesh_map_atlas_get(
      *ma, MA_MESH_MAP_CURVATURE, PAINT_TILE_NUMBER_BASE, &third_pass);
  ASSERT_NE(third.atlas, nullptr);
  EXPECT_NE(third.key, first.key);
  EXPECT_NE(third.atlas.get(), first.atlas.get());
}

}  // namespace blender::bke::tests
