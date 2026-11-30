/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** The ownership contract of a Curve Patch effect's payload (T4/T5): the Add creates the container
 * with the effect as its single user (brush-less: the snapshot comes from the explicit assign), a
 * duplication of the owning layer copies the payload IDs, a Material copy copies them, and a
 * removal leaves an ID that someone else still uses alive. */

#include "testing/testing.h"

#include <cmath>
#include <cstring>

#include "MEM_guardedalloc.h"

#include "BKE_brush.hh"
#include "BKE_curves.hh"
#include "BKE_appdir.hh"
#include "BKE_blender.hh"
#include "BKE_global.hh"
#include "BKE_gtest_base.hh"
#include "BKE_image.hh"
#include "BKE_lib_id.hh"
#include "BKE_main.hh"
#include "BKE_material.hh"
#include "BKE_object.hh"
#include "BKE_paint.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_curve_patch_object.hh"
#include "BKE_paint_layers_edit.hh"
#include "BKE_paint_layers_generate.hh"
#include "BKE_paint_vector.hh"
#include "BKE_scene.hh"
#include "BKE_texture.h"

#include "../paint_layers_content_pack.hh"
#include "../paint_layers_intern.hh"

#include "BLI_fileops.h"
#include "BLI_index_range.hh"
#include "BLI_listbase.h"
#include "BLI_math_vector_types.hh"
#include "BLI_path_utils.hh"
#include "BLI_string.h"
#include "BLI_utildefines.h"
#include "BLI_uuid.h"

#include "BLO_readfile.hh"
#include "BLO_writefile.hh"

#include "DNA_ID.h"
#include "DNA_brush_types.h"
#include "DNA_curves_types.h"
#include "DNA_image_types.h"
#include "DNA_material_types.h"
#include "DNA_object_enums.h"
#include "DNA_scene_types.h"
#include "DNA_texture_types.h"

#include "IMB_imbuf.hh"

namespace blender::bke::tests {

class PaintLayersCurvePatch : public bke::BlenderGTestBase {
 public:
  Main *bmain = nullptr;

  void SetUp() override
  {
    bmain = BKE_main_new();
    /* The save/load test needs the same globals the other paint-layer round-trip fixtures set:
     * the file reader resolves `G_MAIN` and the session temp directory while loading. */
    BKE_blender_globals_main_replace(bmain);
    BKE_tempdir_init(nullptr);
  }
  void TearDown() override
  {
    G_MAIN = nullptr;
    BKE_main_free(bmain);
    BKE_tempdir_session_purge();
  }

  /** A plain Paint layer for the effect to hang on. */
  MaterialPaintLayer *add_layer(Material &ma)
  {
    PaintLayerAddParams params;
    params.kind = PaintLayerAddKind::Paint;
    return BKE_paint_layers_add_with_policy(ma, params);
  }

  /** The Add path the Outliner drives: the effect is created brush-less unless the caller passes
   * a brush candidate, which the policy validates itself. */
  MaterialPaintLayer *add_effect(Material &ma,
                                 MaterialPaintLayer &layer,
                                 const Brush *brush = nullptr)
  {
    PaintLayerAddParams params;
    params.kind = PaintLayerAddKind::CurvePatchEffect;
    params.anchor = &layer;
    params.bmain = bmain;
    params.curve_patch_brush = brush;
    return BKE_paint_layers_add_with_policy(ma, params);
  }

  /** The mask Add: one Base Color map over the layer's base mask. */
  MaterialPaintLayer *add_mask_effect(Material &ma,
                                      MaterialPaintLayer &layer,
                                      const Brush *brush = nullptr)
  {
    PaintLayerAddParams params;
    params.kind = PaintLayerAddKind::MaskCurvePatch;
    params.anchor = &layer;
    params.bmain = bmain;
    params.curve_patch_brush = brush;
    return BKE_paint_layers_add_with_policy(ma, params);
  }

  /** The assign path the Curve Patch panel drives: a snapshot duplicated from the source brush. */
  Brush *assign_brush(Material &ma, MaterialPaintLayer &effect, Brush &brush)
  {
    EXPECT_TRUE(BKE_paint_layers_curve_patch_brush_set(ma, *bmain, effect, brush));
    return effect.curve_patch->brush;
  }

  /** A square map the tests can attach to a channel, as the map creation path makes one. */
  Image *add_map(int side, const char *name)
  {
    const float color[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    return BKE_image_add_generated(
        bmain, side, side, name, 32, false, IMA_GENTYPE_BLANK, color, false, false, false);
  }

  /** Paint a coordinate pattern into a byte map: texel `(x, y)` encodes its own coordinates, so a
   * copy can be followed. Asserts before writing that the map has a writable byte buffer. */
  static void write_pattern_map(Image &image)
  {
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(&image, nullptr, &lock);
    uchar *pixels = (ibuf != nullptr) ? ibuf->byte_data_for_write() : nullptr;
    EXPECT_NE(pixels, nullptr) << "the pattern map must have a writable byte buffer";
    if (pixels != nullptr) {
      for (int y = 0; y < ibuf->y; y++) {
        for (int x = 0; x < ibuf->x; x++) {
          const int64_t i = (int64_t(y) * ibuf->x + x) * 4;
          pixels[i + 0] = uchar(x & 0xFF);
          pixels[i + 1] = uchar(y & 0xFF);
          pixels[i + 2] = uchar(((x >> 8) & 0x0F) | (((y >> 8) & 0x0F) << 4));
          pixels[i + 3] = 255;
        }
      }
    }
    if (ibuf != nullptr) {
      BKE_image_release_ibuf(&image, ibuf, lock);
    }
  }

  /** An 8-bit map painted with #write_pattern_map. */
  Image *make_pattern_map(int width, int height)
  {
    const float color[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    Image *image = BKE_image_add_generated(bmain,
                                           width,
                                           height,
                                           "CPPattern",
                                           32,
                                           false,
                                           IMA_GENTYPE_BLANK,
                                           color,
                                           false,
                                           false,
                                           false);
    if (image == nullptr) {
      return nullptr;
    }
    write_pattern_map(*image);
    return image;
  }

  /** One texel of a byte map. */
  static uchar4 pixel_at_image(const Image &image, int x, int y)
  {
    Image &image_mutable = const_cast<Image &>(image);
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(&image_mutable, nullptr, &lock);
    uchar4 value(0);
    if (ibuf != nullptr) {
      const uchar *pixels = ibuf->byte_data();
      if (pixels != nullptr) {
        const int64_t i = (int64_t(y) * ibuf->x + x) * 4;
        value = uchar4(pixels[i + 0], pixels[i + 1], pixels[i + 2], pixels[i + 3]);
      }
      BKE_image_release_ibuf(&image_mutable, ibuf, lock);
    }
    return value;
  }

  /** The first stored map of \a row, or null. */
  static Image *row_map(MaterialPaintLayer &row)
  {
    for (int i = 0; i < row.channels_num; i++) {
      if (row.channels[i].image != nullptr) {
        return row.channels[i].image;
      }
    }
    return nullptr;
  }

  /** One texel of \a row's first stored map. */
  static uchar4 pixel_at(const MaterialPaintLayer &row, int x, int y)
  {
    for (int i = 0; i < row.channels_num; i++) {
      if (row.channels[i].image != nullptr) {
        return pixel_at_image(*row.channels[i].image, x, y);
      }
    }
    return uchar4(0);
  }

  /** The texel of \a row's map that holds logical texel `(x, y)` of \a region. */
  static uchar4 pixel_at_storage(const MaterialPaintLayer &row,
                                 const PaintLayerContentRegions &regions,
                                 int region,
                                 int x,
                                 int y)
  {
    const float *logical_rect = regions.regions[region].logical_rect;
    const float *storage_rect = regions.regions[region].storage_rect;
    const int logical_x0 = int(std::lround(logical_rect[0] * float(regions.logical_side)));
    const int logical_y0 = int(std::lround(logical_rect[1] * float(regions.logical_side)));
    const int storage_x0 = int(std::lround(storage_rect[0] * float(regions.atlas_size.x)));
    const int storage_y0 = int(std::lround(storage_rect[1] * float(regions.atlas_size.y)));
    return pixel_at(row, storage_x0 + (x - logical_x0), storage_y0 + (y - logical_y0));
  }

  /** A material with the logical map side the crop and region helpers record. */
  Material *make_test_material(const char *name, int map_size)
  {
    Material *ma = BKE_material_add(bmain, name);
    ma->paint_layers_image_size = map_size;
    return ma;
  }

  /** A Curve Patch effect on its own layer with one Base Color map of \a map_side. */
  MaterialPaintLayer *add_effect_with_map(Material &ma, int map_side)
  {
    MaterialPaintLayer *layer = add_layer(ma);
    if (layer == nullptr) {
      return nullptr;
    }
    MaterialPaintLayer *effect = add_effect(ma, *layer);
    if (effect == nullptr) {
      return nullptr;
    }
    Image *map = add_map(map_side, effect->name);
    if (map == nullptr) {
      return nullptr;
    }
    if (!BKE_paint_layers_channel_set_image(ma, effect, PAINT_MATERIAL_CHANNEL_BASE_COLOR, map)) {
      return nullptr;
    }
    return effect;
  }

  /** Resize every stored map of \a row to \a size, keeping the top-left corner. */
  bool resize_row_maps(Material &ma, MaterialPaintLayer &row, int2 size)
  {
    const float4 clear{0.0f, 0.0f, 0.0f, 0.0f};
    return BKE_paint_layers_content_maps_resize(ma, row, size, int2(0), int2(0), size, clear);
  }

  /** Make every map of \a row unreadable, the way a failed load leaves one: the buffer is gone and
   * every size query answers with the 256 fallback. */
  void record_unreadable_map(MaterialPaintLayer &row)
  {
    for (int i = 0; i < row.channels_num; i++) {
      Image *image = row.channels[i].image;
      if (image == nullptr) {
        continue;
      }
      BKE_image_free_buffers(image);
      image->source = IMA_SRC_VIEWER;
      image->type = IMA_TYPE_R_RESULT;
    }
  }

  /** The two-region atlas the helpers below record: 128x128 logical islands in a 512x256 atlas. */
  static PaintLayerContentRegions make_two_region_atlas()
  {
    PaintLayerContentRegions atlas{};
    atlas.layout = MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS;
    atlas.region_num = 2;
    atlas.logical_side = 1024;
    atlas.atlas_size = int2(512, 256);
    atlas.regions[0] = {{0.0f, 0.0f, 0.25f, 0.125f}, {0.0f, 0.0f, 0.5f, 0.5f}};
    atlas.regions[1] = {{0.5f, 0.5f, 0.75f, 0.625f}, {0.5f, 0.5f, 1.0f, 1.0f}};
    return atlas;
  }

  /** Compare every field two content layouts expose, so a rejected write is proven unchanged. */
  static void expect_regions_equal(const PaintLayerContentRegions &expected,
                                   const PaintLayerContentRegions &actual)
  {
    EXPECT_EQ(actual.layout, expected.layout);
    EXPECT_EQ(actual.region_num, expected.region_num);
    EXPECT_EQ(actual.atlas_size, expected.atlas_size);
    EXPECT_EQ(actual.logical_side, expected.logical_side);
    EXPECT_EQ(actual.logical_footprint, expected.logical_footprint);
    for (int i = 0; i < expected.region_num; i++) {
      for (int j = 0; j < 4; j++) {
        EXPECT_FLOAT_EQ(actual.regions[i].logical_rect[j], expected.regions[i].logical_rect[j]);
        EXPECT_FLOAT_EQ(actual.regions[i].storage_rect[j], expected.regions[i].storage_rect[j]);
      }
    }
  }
};

/** The payload keeps its DNA shape: the region arrays are eight entries and the layout tail is
 * padded to an 8 byte multiple, so a save writes the 328 bytes every reader of the struct expects.
 * A field that silently grows the payload past its padding fails here instead of in the file
 * format. */
TEST_F(PaintLayersCurvePatch, PayloadKeepsItsDnaSize)
{
  EXPECT_EQ(sizeof(MaterialPaintLayerCurvePatch), 328);
  EXPECT_EQ(sizeof(MaterialPaintLayerCurvePatch) % 8, 0);
}

TEST_F(PaintLayersCurvePatch, AddCreatesOwnedPayload)
{
  Material *ma = BKE_material_add(bmain, "CPMat");
  MaterialPaintLayer *layer = add_layer(*ma);
  ASSERT_NE(layer, nullptr);

  MaterialPaintLayer *effect = add_effect(*ma, *layer);
  ASSERT_NE(effect, nullptr);
  ASSERT_NE(effect->curve_patch, nullptr);
  EXPECT_EQ(effect->role, MA_PAINT_LAYER_ROLE_EFFECT);
  EXPECT_EQ(effect->source, MA_PAINT_LAYER_SOURCE_CURVE_PATCH);
  EXPECT_GT(effect->channels_num, 0) << "the default channel set, like a Paint row";

  PaintVector *vectors = effect->curve_patch->vectors;
  ASSERT_NE(vectors, nullptr);
  /* The payload ID is the effect's alone. The brush is NOT created with the effect: the Add hands
   * none out, so no Sculpt brush can slip into a row that runs on a Paint Brush. */
  EXPECT_EQ(vectors->id.us, 1);
  EXPECT_EQ(effect->curve_patch->brush, nullptr);
  /* A container the Add created starts empty; the editors wrapper seeds the first curve. */
  EXPECT_EQ(vectors->items_num, 0);

  /* The explicit assign is what gives the row its snapshot: a full copy of the source, not the
   * source itself, named after it. The source is a Paint Brush, the one rule the assign enforces. */
  Brush *brush = BKE_brush_add(bmain, "CPBrush", OB_MODE_SCULPT);
  brush->sculpt_brush_type = SCULPT_BRUSH_TYPE_PAINT;
  Brush *snapshot = assign_brush(*ma, *effect, *brush);
  ASSERT_NE(snapshot, nullptr);
  EXPECT_EQ(snapshot->id.us, 1);
  EXPECT_NE(snapshot, brush);
  EXPECT_EQ(std::strncmp(snapshot->id.name + 2, ".CP ", 4), 0);

  /* The removal lets both IDs go: no user left. */
  PaintVector *payload_vectors = effect->curve_patch->vectors;
  Brush *payload_brush = effect->curve_patch->brush;
  ASSERT_TRUE(BKE_paint_layers_correction_remove(*ma, effect));
  EXPECT_EQ(payload_vectors->id.us, 0);
  EXPECT_EQ(payload_brush->id.us, 0);
}

TEST_F(PaintLayersCurvePatch, ObjectSetIsRefusedWhileFrozen)
{
  Material *ma = BKE_material_add(bmain, "CPFrozenMat");
  MaterialPaintLayer *layer = add_layer(*ma);
  ASSERT_NE(layer, nullptr);
  MaterialPaintLayer *effect = add_effect(*ma, *layer);
  ASSERT_NE(effect, nullptr);
  ASSERT_NE(effect->curve_patch, nullptr);
  PaintVector &vectors = *effect->curve_patch->vectors;
  PaintVectorItem &item = BKE_paint_vector_item_add(vectors);
  item.type = PAINT_VECTOR_ITEM_CURVE_PATCH;

  Object *object = BKE_object_add_only_object(bmain, OB_CURVES, "CPFrozenCurves");
  Curves *curves = BKE_curves_add(bmain, "CPFrozenCurves");
  object->data = &curves->id;
  id_us_plus(&curves->id);

  ma->paint_layers_flag |= MA_PAINT_LAYERS_FROZEN;
  /* The precondition does not check the material; only the setter applies the edit lock. */
  EXPECT_EQ(BKE_paint_layers_curve_patch_item_object_validate(*bmain, vectors, 0, object, 0),
            CurvePatchObjectSetResult::Ok);
  EXPECT_EQ(BKE_paint_layers_curve_patch_item_object_set(*bmain, vectors, 0, object, 0),
            CurvePatchObjectSetResult::NotEditable);
  EXPECT_EQ(item.curve_object, nullptr) << "a refused set leaves the curve unchanged";

  ma->paint_layers_flag &= ~MA_PAINT_LAYERS_FROZEN;
  EXPECT_EQ(BKE_paint_layers_curve_patch_item_object_set(*bmain, vectors, 0, object, 0),
            CurvePatchObjectSetResult::Ok);
  EXPECT_EQ(item.curve_object, object);
}

TEST_F(PaintLayersCurvePatch, AddMaskCorrectionCreatesOneBaseColorMap)
{
  Material *ma = BKE_material_add(bmain, "CPMaskMat");
  MaterialPaintLayer *layer = add_layer(*ma);
  ASSERT_NE(layer, nullptr);
  ASSERT_EQ(BKE_paint_layers_mask_base(*layer), nullptr);
  ASSERT_EQ(BLI_listbase_count(&layer->mask_stack), 0);

  MaterialPaintLayer *item = add_mask_effect(*ma, *layer);
  ASSERT_NE(item, nullptr);
  EXPECT_EQ(item->role, MA_PAINT_LAYER_ROLE_MASK_ITEM);
  EXPECT_EQ(item->source, MA_PAINT_LAYER_SOURCE_CURVE_PATCH);
  EXPECT_EQ(item->kind_subtype, MA_PAINT_LAYER_CURVE_PATCH_MASK);
  ASSERT_NE(BKE_paint_layers_mask_base(*layer), nullptr);
  ASSERT_EQ(BLI_listbase_count(&layer->mask_stack), 2);
  ASSERT_NE(item->curve_patch, nullptr);
  EXPECT_NE(item->curve_patch->vectors, nullptr);
  EXPECT_EQ(item->curve_patch->brush, nullptr);
  EXPECT_EQ(item->channels_num, 1);
  ASSERT_NE(item->channels, nullptr);
  EXPECT_EQ(item->channels[0].channel, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  EXPECT_EQ(item->channels[0].image, nullptr);

  /* The payload lookup and the brush assign both reach a mask item, not only a content effect. */
  EXPECT_EQ(BKE_paint_layers_curve_patch_row_find(*ma, *item->curve_patch), item);
  Brush *brush = BKE_brush_add(bmain, "CPMaskBrush", OB_MODE_SCULPT);
  brush->sculpt_brush_type = SCULPT_BRUSH_TYPE_PAINT;
  Brush *snapshot = assign_brush(*ma, *item, *brush);
  ASSERT_NE(snapshot, nullptr);
  ASSERT_NE(snapshot->material_paint, nullptr);
  EXPECT_EQ(snapshot->material_paint->mask_source, BRUSH_MATERIAL_PAINT_MASK_SOURCE_BASE_COLOR);

  PaintVector *payload_vectors = item->curve_patch->vectors;
  Brush *payload_brush = item->curve_patch->brush;
  ASSERT_TRUE(BKE_paint_layers_mask_item_remove(*ma, item));
  EXPECT_EQ(payload_vectors->id.us, 0);
  EXPECT_EQ(payload_brush->id.us, 0);
}

TEST_F(PaintLayersCurvePatch, AddWithoutDatabaseIsRefused)
{
  Material *ma = BKE_material_add(bmain, "CPNoMain");
  MaterialPaintLayer *layer = add_layer(*ma);
  ASSERT_NE(layer, nullptr);

  PaintLayerAddParams params;
  params.kind = PaintLayerAddKind::CurvePatchEffect;
  params.anchor = layer;
  EXPECT_EQ(BKE_paint_layers_add_with_policy(*ma, params), nullptr);
  EXPECT_EQ(BLI_listbase_count(&layer->effects), 0) << "a refusal leaves nothing behind";
}

TEST_F(PaintLayersCurvePatch, AddTakesUsableBrushCandidate)
{
  Material *ma = BKE_material_add(bmain, "CPAddBrush");
  MaterialPaintLayer *layer = add_layer(*ma);
  ASSERT_NE(layer, nullptr);

  /* The typical Add: a usable brush in hand gives the effect its snapshot at once, so the tool can
   * open without a separate assign step. The snapshot is still a private copy. */
  Brush *brush = BKE_brush_add(bmain, "CPAddBrushSrc", OB_MODE_SCULPT);
  brush->sculpt_brush_type = SCULPT_BRUSH_TYPE_PAINT;
  ASSERT_TRUE(BKE_paint_layers_curve_patch_brush_is_assignable(*brush));
  MaterialPaintLayer *effect = add_effect(*ma, *layer, brush);
  ASSERT_NE(effect, nullptr);
  ASSERT_NE(effect->curve_patch, nullptr);
  ASSERT_NE(effect->curve_patch->brush, nullptr);
  EXPECT_NE(effect->curve_patch->brush, brush);
  EXPECT_EQ(effect->curve_patch->brush->id.us, 1);
  EXPECT_EQ(std::strncmp(effect->curve_patch->brush->id.name + 2, ".CP ", 4), 0);

  /* An unusable candidate leaves the row brush-less rather than duplicating it. */
  MaterialPaintLayer *second = add_effect(*ma, *layer);
  ASSERT_NE(second, nullptr);
  Brush *mask = BKE_brush_add(bmain, "CPAddMask", OB_MODE_SCULPT);
  mask->sculpt_brush_type = SCULPT_BRUSH_TYPE_MASK;
  mask->mask_tool = BRUSH_MASK_SMOOTH;
  ASSERT_FALSE(BKE_paint_layers_curve_patch_brush_can_stamp(*mask));
  MaterialPaintLayer *third = add_effect(*ma, *layer, mask);
  ASSERT_NE(third, nullptr);
  EXPECT_EQ(third->curve_patch->brush, nullptr);

  /* A geometry brush can stamp a patch, but the effect is a Paint Brush effect: the Add must not
   * pick up the Sculpt brush in hand (the original defect of an Add that captured the active
   * brush). Assigning it explicitly stays possible. */
  Brush *draw = BKE_brush_add(bmain, "CPAddDraw", OB_MODE_SCULPT);
  draw->sculpt_brush_type = SCULPT_BRUSH_TYPE_DRAW;
  ASSERT_TRUE(BKE_paint_layers_curve_patch_brush_can_stamp(*draw));
  ASSERT_FALSE(BKE_paint_layers_curve_patch_brush_is_assignable(*draw));
  MaterialPaintLayer *fourth = add_effect(*ma, *layer, draw);
  ASSERT_NE(fourth, nullptr);
  EXPECT_EQ(fourth->curve_patch->brush, nullptr);
}

TEST_F(PaintLayersCurvePatch, DuplicateLayerCopiesPayload)
{
  Material *ma = BKE_material_add(bmain, "CPDup");
  Brush *brush = BKE_brush_add(bmain, "CPBrush", OB_MODE_SCULPT);
  brush->sculpt_brush_type = SCULPT_BRUSH_TYPE_PAINT;
  MaterialPaintLayer *layer = add_layer(*ma);
  ASSERT_NE(layer, nullptr);
  MaterialPaintLayer *effect = add_effect(*ma, *layer);
  ASSERT_NE(effect, nullptr);
  ASSERT_NE(assign_brush(*ma, *effect, *brush), nullptr);
  PaintVector *original_vectors = effect->curve_patch->vectors;
  Brush *original_brush = effect->curve_patch->brush;

  MaterialPaintLayer *copy = BKE_paint_layers_duplicate(*bmain, *ma, layer);
  ASSERT_NE(copy, nullptr);
  ASSERT_EQ(BLI_listbase_count(&copy->effects), 1);
  const MaterialPaintLayer *copy_effect = static_cast<const MaterialPaintLayer *>(
      copy->effects.first);
  ASSERT_NE(copy_effect->curve_patch, nullptr);
  /* Deep copy: the two effects edit two containers and two snapshots. */
  EXPECT_NE(copy_effect->curve_patch->vectors, original_vectors);
  EXPECT_NE(copy_effect->curve_patch->brush, original_brush);
  EXPECT_EQ(copy_effect->curve_patch->vectors->id.us, 1);
  EXPECT_EQ(copy_effect->curve_patch->brush->id.us, 1);
  EXPECT_EQ(original_vectors->id.us, 1);
  EXPECT_EQ(original_brush->id.us, 1);

  /* The materials first: their free pass walks the payload pointers and drops the users, so
   * freeing the payload IDs afterwards is the plain end of their life. */
  PaintVector *copy_vectors = copy_effect->curve_patch->vectors;
  Brush *copy_brush = copy_effect->curve_patch->brush;
  BKE_id_free(bmain, &ma->id);
  BKE_id_free(bmain, &original_vectors->id);
  BKE_id_free(bmain, &original_brush->id);
  BKE_id_free(bmain, &copy_vectors->id);
  BKE_id_free(bmain, &copy_brush->id);
}

TEST_F(PaintLayersCurvePatch, MaterialCopyCopiesPayload)
{
  Material *ma = BKE_material_add(bmain, "CPCopyMat");
  Brush *brush = BKE_brush_add(bmain, "CPBrush", OB_MODE_SCULPT);
  brush->sculpt_brush_type = SCULPT_BRUSH_TYPE_PAINT;
  MaterialPaintLayer *layer = add_layer(*ma);
  ASSERT_NE(layer, nullptr);
  MaterialPaintLayer *effect = add_effect(*ma, *layer);
  ASSERT_NE(effect, nullptr);
  ASSERT_NE(assign_brush(*ma, *effect, *brush), nullptr);
  PaintVector *original_vectors = effect->curve_patch->vectors;
  Brush *original_brush = effect->curve_patch->brush;

  Material *copy_ma = id_cast<Material *>(
      BKE_id_copy_ex(bmain, &ma->id, nullptr, LIB_ID_COPY_DEFAULT));
  ASSERT_NE(copy_ma, nullptr);
  const MaterialPaintLayer *copy_layer = static_cast<const MaterialPaintLayer *>(
      copy_ma->paint_layers.first);
  ASSERT_NE(copy_layer, nullptr);
  const MaterialPaintLayer *copy_effect = static_cast<const MaterialPaintLayer *>(
      copy_layer->effects.first);
  ASSERT_NE(copy_effect, nullptr);
  ASSERT_NE(copy_effect->curve_patch, nullptr);
  /* The copy owns duplicates, each with exactly the copy effect's reference as its user: the
   * construction user was dropped, the generic copy pass added the effect's. */
  EXPECT_NE(copy_effect->curve_patch->vectors, original_vectors);
  EXPECT_NE(copy_effect->curve_patch->brush, original_brush);
  EXPECT_EQ(copy_effect->curve_patch->vectors->id.us, 1);
  EXPECT_EQ(copy_effect->curve_patch->brush->id.us, 1);

  /* The materials first: their free pass walks the payload pointers and drops the users. */
  PaintVector *copy_vectors = copy_effect->curve_patch->vectors;
  Brush *copy_brush = copy_effect->curve_patch->brush;
  BKE_id_free(bmain, &copy_ma->id);
  BKE_id_free(bmain, &ma->id);
  BKE_id_free(bmain, &original_vectors->id);
  BKE_id_free(bmain, &original_brush->id);
  BKE_id_free(bmain, &copy_vectors->id);
  BKE_id_free(bmain, &copy_brush->id);
}

TEST_F(PaintLayersCurvePatch, RemovalSurvivesExternalUser)
{
  Material *ma = BKE_material_add(bmain, "CPShared");
  MaterialPaintLayer *layer = add_layer(*ma);
  ASSERT_NE(layer, nullptr);
  MaterialPaintLayer *effect = add_effect(*ma, *layer);
  ASSERT_NE(effect, nullptr);
  PaintVector *vectors = effect->curve_patch->vectors;

  /* A second user of the same container (the legacy manual save path links one this way). */
  id_us_plus(&vectors->id);
  ASSERT_TRUE(BKE_paint_layers_correction_remove(*ma, effect));
  /* The effect let go of its user; the external one keeps the container alive. */
  EXPECT_EQ(vectors->id.us, 1);
}

TEST_F(PaintLayersCurvePatch, BrushSetRefusesUnusableSource)
{
  Material *ma = BKE_material_add(bmain, "CPRefuse");
  MaterialPaintLayer *layer = add_layer(*ma);
  ASSERT_NE(layer, nullptr);
  MaterialPaintLayer *effect = add_effect(*ma, *layer);
  ASSERT_NE(effect, nullptr);

  /* Mask Smooth has no Curve Patch equivalent: its type cannot stamp a patch. */
  Brush *mask = BKE_brush_add(bmain, "CPMask", OB_MODE_SCULPT);
  mask->sculpt_brush_type = SCULPT_BRUSH_TYPE_MASK;
  mask->mask_tool = BRUSH_MASK_SMOOTH;
  ASSERT_FALSE(BKE_paint_layers_curve_patch_brush_can_stamp(*mask));
  EXPECT_FALSE(BKE_paint_layers_curve_patch_brush_set(*ma, *bmain, *effect, *mask));
  EXPECT_EQ(effect->curve_patch->brush, nullptr) << "a refused source leaves the row brush-less";

  /* A snapshot is private to its row and must not seed another one. */
  Brush *brush = BKE_brush_add(bmain, "CPBrush", OB_MODE_SCULPT);
  brush->sculpt_brush_type = SCULPT_BRUSH_TYPE_PAINT;
  Brush *snapshot = assign_brush(*ma, *effect, *brush);
  ASSERT_NE(snapshot, nullptr);
  ASSERT_FALSE(BKE_paint_layers_curve_patch_brush_can_stamp(*snapshot));
  EXPECT_FALSE(BKE_paint_layers_curve_patch_brush_set(*ma, *bmain, *effect, *snapshot));
  EXPECT_EQ(effect->curve_patch->brush, snapshot) << "the row keeps the snapshot it had";
}

TEST_F(PaintLayersCurvePatch, SnapshotOwnsItsTextures)
{
  Material *ma = BKE_material_add(bmain, "CPTexMat");
  MaterialPaintLayer *layer = add_layer(*ma);
  ASSERT_NE(layer, nullptr);
  MaterialPaintLayer *effect = add_effect(*ma, *layer);
  ASSERT_NE(effect, nullptr);

  Brush *source = BKE_brush_add(bmain, "CPTexSrc", OB_MODE_SCULPT);
  source->sculpt_brush_type = SCULPT_BRUSH_TYPE_PAINT;
  BKE_brush_material_paint_ensure(source);
  Image *image = static_cast<Image *>(BKE_id_new(bmain, ID_IM, "CPTexImage"));
  Tex *brush_tex = BKE_texture_add(bmain, "CPTexBrush");
  brush_tex->type = TEX_IMAGE;
  brush_tex->ima = image;
  id_us_plus(&image->id);
  source->mtex.tex = brush_tex;
  Tex *channel_tex = BKE_texture_add(bmain, "CPTexChannel");
  channel_tex->type = TEX_IMAGE;
  channel_tex->ima = image;
  id_us_plus(&image->id);
  BrushMaterialPaintChannel &source_channel =
      source->material_paint->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR];
  source_channel.source_mtex.tex = channel_tex;

  Brush *snapshot = assign_brush(*ma, *effect, *source);
  ASSERT_NE(snapshot, nullptr);

  /* The snapshot is a private duplicate: no Tex is shared with the source, so editing one of them
   * (another image, a cleared slot) can never change the source or a second effect. */
  EXPECT_NE(snapshot->mtex.tex, nullptr);
  EXPECT_NE(snapshot->mtex.tex, brush_tex);
  EXPECT_EQ(source->mtex.tex, brush_tex);
  EXPECT_EQ(brush_tex->ima, image);
  EXPECT_EQ(snapshot->mtex.tex->ima, image) << "the Image itself stays shared";
  BrushMaterialPaintChannel &snapshot_channel =
      snapshot->material_paint->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR];
  EXPECT_NE(snapshot_channel.source_mtex.tex, nullptr);
  EXPECT_NE(snapshot_channel.source_mtex.tex, channel_tex);
  EXPECT_EQ(source_channel.source_mtex.tex, channel_tex);
  EXPECT_EQ(ID_REAL_USERS(&brush_tex->id), 1);
  EXPECT_EQ(ID_REAL_USERS(&channel_tex->id), 1);
}

TEST_F(PaintLayersCurvePatch, PresetsSkipBrushSnapshots)
{
  Scene *scene = BKE_scene_add(bmain, "CPPresetScene");
  ASSERT_NE(scene, nullptr);
  Material *ma = BKE_material_add(bmain, "CPPreset");
  MaterialPaintLayer *layer = add_layer(*ma);
  ASSERT_NE(layer, nullptr);
  MaterialPaintLayer *effect = add_effect(*ma, *layer);
  ASSERT_NE(effect, nullptr);
  Brush *brush = BKE_brush_add(bmain, "CPBrush", OB_MODE_SCULPT);
  brush->sculpt_brush_type = SCULPT_BRUSH_TYPE_PAINT;
  Brush *snapshot = assign_brush(*ma, *effect, *brush);
  ASSERT_NE(snapshot, nullptr);

  auto &presets = scene->toolsettings->paint_mode.material_paint_brush_presets;
  /* A snapshot's channels are its private state, kept in the snapshot: a preset keyed by its name
   * would outlive the row and come back on a reused name with another effect's textures. */
  BKE_paint_material_brush_preset_snapshot(*scene, *snapshot);
  EXPECT_EQ(BLI_listbase_count(&presets), 0) << "a snapshot writes no preset";

  /* A normal brush still does, so the check is not skipping everything. */
  BKE_brush_material_paint_ensure(brush);
  BKE_paint_material_brush_preset_snapshot(*scene, *brush);
  EXPECT_EQ(BLI_listbase_count(&presets), 1);

  /* A preset an older build keyed by a snapshot name is stale by construction and is purged. The
   * name is the live snapshot's, so only the prefix rule can drop it (not the orphan check). */
  PaintMaterialBrushPreset *stale = MEM_new<PaintMaterialBrushPreset>(__func__);
  stale->asset_ref = nullptr;
  stale->local_name = BLI_strdup(snapshot->id.name + 2);
  stale->material_paint = BKE_brush_material_paint_create_default();
  BLI_addtail(&presets, stale);
  ASSERT_EQ(BLI_listbase_count(&presets), 2);

  BKE_paint_material_brush_presets_prepare_for_save(bmain);
  EXPECT_EQ(BLI_listbase_count(&presets), 1) << "only the real brush's preset survives";
}

/** The crop state of a Curve Patch row: the flag, the UV rectangle and the logical map side. The
 * validator must read an uncropped row as full-size, report a rectangle that matches the stored
 * maps, and drop back to full-size the moment the maps no longer match it. */
TEST_F(PaintLayersCurvePatch, ContentRectRoundTripAndValidation)
{
  Material *ma = BKE_material_add(bmain, "CPRectMat");
  ma->paint_layers_image_size = 1024;
  MaterialPaintLayer *layer = add_layer(*ma);
  ASSERT_NE(layer, nullptr);
  MaterialPaintLayer *effect = add_effect(*ma, *layer);
  ASSERT_NE(effect, nullptr);
  ASSERT_NE(effect->curve_patch, nullptr);

  float rect[4] = {-1.0f, -1.0f, -1.0f, -1.0f};
  BKE_paint_layers_content_rect_clear(*ma, *effect);
  EXPECT_FALSE(BKE_paint_layers_content_rect_get(*ma, *effect, rect))
      << "an uncropped row reads as full-size";
  EXPECT_EQ(effect->curve_patch->content_flag & MA_CURVE_PATCH_CONTENT_CROPPED, 0);
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *effect), int2(0, 0))
      << "a row without maps has no stored pixel size";

  /* The maps of the row are the cropped ones: half the logical 1024 side. */
  Image *map = add_map(512, "CPRectMap");
  ASSERT_NE(map, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, effect, PAINT_MATERIAL_CHANNEL_BASE_COLOR, map));
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *effect), int2(512, 512));

  const float stored[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  BKE_paint_layers_content_rect_set(*ma, *effect, stored);
  ASSERT_TRUE(BKE_paint_layers_content_rect_get(*ma, *effect, rect));
  for (int i = 0; i < 4; i++) {
    EXPECT_FLOAT_EQ(rect[i], stored[i]);
  }
  EXPECT_EQ(effect->curve_patch->content_map_size, 1024)
      << "the logical side is recorded at crop time";

  /* A full-size map where the rectangle expects a half-side crop: the stale flag must not be
   * trusted, or the crop would silently stretch. */
  Image *full = add_map(1024, "CPRectFullMap");
  ASSERT_NE(full, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, effect, PAINT_MATERIAL_CHANNEL_BASE_COLOR, full));
  EXPECT_FALSE(BKE_paint_layers_content_rect_get(*ma, *effect, rect));
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *effect), int2(1024, 1024));

  /* The maps agreeing with the rectangle again is what validates, not a consumed flag. */
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, effect, PAINT_MATERIAL_CHANNEL_BASE_COLOR, map));
  EXPECT_TRUE(BKE_paint_layers_content_rect_get(*ma, *effect, rect));

  /* Clearing forgets the rectangle without touching the maps. */
  BKE_paint_layers_content_rect_clear(*ma, *effect);
  EXPECT_FALSE(BKE_paint_layers_content_rect_get(*ma, *effect, rect));
  EXPECT_EQ(effect->curve_patch->content_map_size, 0);
  for (int i = 0; i < 4; i++) {
    EXPECT_FLOAT_EQ(effect->curve_patch->content_rect[i], 0.0f);
  }
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *effect), int2(512, 512));
}

/** The rectangle is one invariant over the row's maps: a channel stored at another side means the
 * flag no longer describes the row, so every reader falls back to full-size maps. */
TEST_F(PaintLayersCurvePatch, ContentRectRequiresOneMapSide)
{
  Material *ma = BKE_material_add(bmain, "CPRectChannels");
  ma->paint_layers_image_size = 1024;
  MaterialPaintLayer *layer = add_layer(*ma);
  ASSERT_NE(layer, nullptr);
  MaterialPaintLayer *effect = add_effect(*ma, *layer);
  ASSERT_NE(effect, nullptr);

  Image *color = add_map(512, "CPRectColor");
  Image *metallic = add_map(512, "CPRectMetallic");
  ASSERT_NE(color, nullptr);
  ASSERT_NE(metallic, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, effect, PAINT_MATERIAL_CHANNEL_BASE_COLOR, color));
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, effect, PAINT_MATERIAL_CHANNEL_METALLIC, metallic));

  const float stored[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  BKE_paint_layers_content_rect_set(*ma, *effect, stored);
  float rect[4];
  ASSERT_TRUE(BKE_paint_layers_content_rect_get(*ma, *effect, rect));

  /* One channel left at the full side: the row as a whole is no longer the cropped rectangle. */
  Image *full = add_map(1024, "CPRectMetallicFull");
  ASSERT_NE(full, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, effect, PAINT_MATERIAL_CHANNEL_METALLIC, full));
  EXPECT_FALSE(BKE_paint_layers_content_rect_get(*ma, *effect, rect));
}

/** A disabled channel record keeps its map, so the flag must describe it as well as the enabled
 * ones: a disabled record at the cropped side still validates, and a full-size map in it must
 * invalidate the crop. */
TEST_F(PaintLayersCurvePatch, ContentRectValidatesDisabledChannelMaps)
{
  Material *ma = BKE_material_add(bmain, "CPRectDisabled");
  ma->paint_layers_image_size = 1024;
  MaterialPaintLayer *layer = add_layer(*ma);
  ASSERT_NE(layer, nullptr);
  MaterialPaintLayer *effect = add_effect(*ma, *layer);
  ASSERT_NE(effect, nullptr);

  Image *color = add_map(512, "CPRectDisabledColor");
  Image *metallic = add_map(512, "CPRectDisabledMetallic");
  ASSERT_NE(color, nullptr);
  ASSERT_NE(metallic, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, effect, PAINT_MATERIAL_CHANNEL_BASE_COLOR, color));
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, effect, PAINT_MATERIAL_CHANNEL_METALLIC, metallic));

  MaterialPaintLayerChannel *metallic_record = nullptr;
  for (int i = 0; i < effect->channels_num; i++) {
    if (effect->channels[i].channel == PAINT_MATERIAL_CHANNEL_METALLIC) {
      metallic_record = &effect->channels[i];
    }
  }
  ASSERT_NE(metallic_record, nullptr);
  metallic_record->state = MA_PAINT_LAYER_CHANNEL_DISABLED;

  const float stored[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  BKE_paint_layers_content_rect_set(*ma, *effect, stored);
  float rect[4];
  ASSERT_TRUE(BKE_paint_layers_content_rect_get(*ma, *effect, rect))
      << "a disabled record at the cropped side still matches";

  /* The disabled record's map is still stored; a full-size one must invalidate the flag. */
  Image *full = add_map(1024, "CPRectDisabledFull");
  ASSERT_NE(full, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, effect, PAINT_MATERIAL_CHANNEL_METALLIC, full));
  EXPECT_EQ(metallic_record->state, MA_PAINT_LAYER_CHANNEL_DISABLED)
      << "assigning an image does not re-enable the record";
  EXPECT_FALSE(BKE_paint_layers_content_rect_get(*ma, *effect, rect));
}

/** Only a Curve Patch row with a payload can be cropped: a plain Paint row never reports one. */
TEST_F(PaintLayersCurvePatch, ContentRectIgnoresOtherRows)
{
  Material *ma = BKE_material_add(bmain, "CPRectPaint");
  ma->paint_layers_image_size = 1024;
  MaterialPaintLayer *layer = add_layer(*ma);
  ASSERT_NE(layer, nullptr);
  Image *map = add_map(512, "CPRectPaintMap");
  ASSERT_NE(map, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, layer, PAINT_MATERIAL_CHANNEL_BASE_COLOR, map));

  const float stored[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  BKE_paint_layers_content_rect_set(*ma, *layer, stored);
  float rect[4];
  EXPECT_FALSE(BKE_paint_layers_content_rect_get(*ma, *layer, rect));
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *layer), int2(512, 512))
      << "the stored size is readable for any row, the rectangle is not";
}

/** A rectangle with no area describes no stored pixels: it is refused and never becomes valid. */
TEST_F(PaintLayersCurvePatch, ContentRectRejectsDegenerateRect)
{
  Material *ma = BKE_material_add(bmain, "CPRectDegenerate");
  ma->paint_layers_image_size = 1024;
  MaterialPaintLayer *layer = add_layer(*ma);
  ASSERT_NE(layer, nullptr);
  MaterialPaintLayer *effect = add_effect(*ma, *layer);
  ASSERT_NE(effect, nullptr);
  Image *map = add_map(512, "CPRectDegenerateMap");
  ASSERT_NE(map, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, effect, PAINT_MATERIAL_CHANNEL_BASE_COLOR, map));

  const float flat_u[4] = {0.5f, 0.25f, 0.5f, 0.75f};
  BKE_paint_layers_content_rect_set(*ma, *effect, flat_u);
  float rect[4];
  EXPECT_FALSE(BKE_paint_layers_content_rect_get(*ma, *effect, rect));
  EXPECT_EQ(effect->curve_patch->content_flag & MA_CURVE_PATCH_CONTENT_CROPPED, 0)
      << "a refused rectangle leaves the payload uncropped";

  const float flat_v[4] = {0.25f, 0.5f, 0.75f, 0.5f};
  BKE_paint_layers_content_rect_set(*ma, *effect, flat_v);
  EXPECT_FALSE(BKE_paint_layers_content_rect_get(*ma, *effect, rect));
  EXPECT_EQ(effect->curve_patch->content_flag & MA_CURVE_PATCH_CONTENT_CROPPED, 0);
}

/** A rectangle that still matches the row's maps survives a sync untouched. */
TEST_F(PaintLayersCurvePatch, ContentRectSyncKeepsValidCrop)
{
  Material *ma = BKE_material_add(bmain, "CPRectSyncKeep");
  ma->paint_layers_image_size = 1024;
  MaterialPaintLayer *layer = add_layer(*ma);
  ASSERT_NE(layer, nullptr);
  MaterialPaintLayer *effect = add_effect(*ma, *layer);
  ASSERT_NE(effect, nullptr);

  Image *map = add_map(512, "CPRectSyncKeepMap");
  ASSERT_NE(map, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, effect, PAINT_MATERIAL_CHANNEL_BASE_COLOR, map));

  const float stored[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  BKE_paint_layers_content_rect_set(*ma, *effect, stored);

  /* The set itself tags a rebuild; the sync must not add another one for a healthy crop. */
  ma->paint_layers_flag &= ~MA_PAINT_LAYERS_REGEN;
  BKE_paint_layers_content_rect_sync(*ma);

  float rect[4];
  ASSERT_TRUE(BKE_paint_layers_content_rect_get(*ma, *effect, rect));
  for (int i = 0; i < 4; i++) {
    EXPECT_FLOAT_EQ(rect[i], stored[i]);
  }
  EXPECT_NE(effect->curve_patch->content_flag & MA_CURVE_PATCH_CONTENT_CROPPED, 0);
  EXPECT_EQ(effect->curve_patch->content_map_size, 1024);
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *effect), int2(512, 512))
      << "sync never resizes or replaces a map";
  EXPECT_EQ(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0)
      << "a crop that still matches must not schedule a rebuild";
}

/** An undo that restored a full-size buffer behind the flag: sync clears the stored rectangle. */
TEST_F(PaintLayersCurvePatch, ContentRectSyncClearsStaleFlag)
{
  Material *ma = BKE_material_add(bmain, "CPRectSyncClear");
  ma->paint_layers_image_size = 1024;
  MaterialPaintLayer *layer = add_layer(*ma);
  ASSERT_NE(layer, nullptr);
  MaterialPaintLayer *effect = add_effect(*ma, *layer);
  ASSERT_NE(effect, nullptr);

  Image *cropped = add_map(512, "CPRectSyncClearCropped");
  ASSERT_NE(cropped, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, effect, PAINT_MATERIAL_CHANNEL_BASE_COLOR, cropped));
  const float stored[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  BKE_paint_layers_content_rect_set(*ma, *effect, stored);

  /* The map the flag describes is gone, replaced by a full-size one, as after an expand. */
  Image *full = add_map(1024, "CPRectSyncClearFull");
  ASSERT_NE(full, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, effect, PAINT_MATERIAL_CHANNEL_BASE_COLOR, full));
  float stale[4];
  ASSERT_FALSE(BKE_paint_layers_content_rect_get(*ma, *effect, stale));

  BKE_paint_layers_content_rect_sync(*ma);

  EXPECT_EQ(effect->curve_patch->content_flag & MA_CURVE_PATCH_CONTENT_CROPPED, 0)
      << "the file no longer claims a crop";
  EXPECT_EQ(effect->curve_patch->content_map_size, 0);
  for (int i = 0; i < 4; i++) {
    EXPECT_FLOAT_EQ(effect->curve_patch->content_rect[i], 0.0f);
  }
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *effect), int2(1024, 1024));
}

/** A rectangle recorded against a side that no longer describes the stored maps is dropped. */
TEST_F(PaintLayersCurvePatch, ContentRectSyncClearsDifferentSide)
{
  Material *ma = BKE_material_add(bmain, "CPRectSyncSide");
  ma->paint_layers_image_size = 1024;
  MaterialPaintLayer *layer = add_layer(*ma);
  ASSERT_NE(layer, nullptr);
  MaterialPaintLayer *effect = add_effect(*ma, *layer);
  ASSERT_NE(effect, nullptr);

  Image *map = add_map(512, "CPRectSyncSideMap");
  ASSERT_NE(map, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, effect, PAINT_MATERIAL_CHANNEL_BASE_COLOR, map));
  const float stored[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  BKE_paint_layers_content_rect_set(*ma, *effect, stored);
  ASSERT_EQ(effect->curve_patch->content_map_size, 1024);

  /* A payload whose recorded side expects a 1024 map while the stored map is 512: the rectangle
   * no longer describes the pixels, whatever the material's current size. */
  effect->curve_patch->content_map_size = 2048;
  BKE_paint_layers_content_rect_sync(*ma);

  EXPECT_EQ(effect->curve_patch->content_flag & MA_CURVE_PATCH_CONTENT_CROPPED, 0);
  EXPECT_EQ(effect->curve_patch->content_map_size, 0);
  float rect[4];
  EXPECT_FALSE(BKE_paint_layers_content_rect_get(*ma, *effect, rect));
}

/** A material size change (1K -> 2K) does not resize the existing maps, so the crop they describe
 * stays valid: sync keeps it and readers keep using it. */
TEST_F(PaintLayersCurvePatch, ContentRectSyncKeepsCropAfterSizeChange)
{
  Material *ma = BKE_material_add(bmain, "CPRectSyncResize");
  ma->paint_layers_image_size = 1024;
  MaterialPaintLayer *layer = add_layer(*ma);
  ASSERT_NE(layer, nullptr);
  MaterialPaintLayer *effect = add_effect(*ma, *layer);
  ASSERT_NE(effect, nullptr);

  Image *map = add_map(512, "CPRectSyncResizeMap");
  ASSERT_NE(map, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, effect, PAINT_MATERIAL_CHANNEL_BASE_COLOR, map));
  const float stored[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  BKE_paint_layers_content_rect_set(*ma, *effect, stored);
  float before[4];
  ASSERT_TRUE(BKE_paint_layers_content_rect_get(*ma, *effect, before));

  ma->paint_layers_flag &= ~MA_PAINT_LAYERS_REGEN;
  ma->paint_layers_image_size = 2048;
  BKE_paint_layers_content_rect_sync(*ma);

  EXPECT_NE(effect->curve_patch->content_flag & MA_CURVE_PATCH_CONTENT_CROPPED, 0)
      << "the stored maps were not replaced, so the crop still describes them";
  EXPECT_EQ(effect->curve_patch->content_map_size, 1024)
      << "the side the crop was measured against travels with the payload";
  float rect[4];
  ASSERT_TRUE(BKE_paint_layers_content_rect_get(*ma, *effect, rect));
  for (int i = 0; i < 4; i++) {
    EXPECT_FLOAT_EQ(rect[i], stored[i]);
  }
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *effect), int2(512, 512));
  EXPECT_EQ(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0)
      << "a still-valid crop must not schedule a rebuild";
}

/** An old file has no rectangle at all: it reads as full-size and sync leaves it alone. */
TEST_F(PaintLayersCurvePatch, ContentRectSyncLeavesOldFileAlone)
{
  Material *ma = BKE_material_add(bmain, "CPRectSyncOld");
  ma->paint_layers_image_size = 1024;
  MaterialPaintLayer *layer = add_layer(*ma);
  ASSERT_NE(layer, nullptr);
  MaterialPaintLayer *effect = add_effect(*ma, *layer);
  ASSERT_NE(effect, nullptr);

  Image *map = add_map(1024, "CPRectSyncOldMap");
  ASSERT_NE(map, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, effect, PAINT_MATERIAL_CHANNEL_BASE_COLOR, map));

  /* The DNA an old file loads: every content field zeroed. */
  effect->curve_patch->content_flag = 0;
  effect->curve_patch->content_map_size = 0;
  for (int i = 0; i < 4; i++) {
    effect->curve_patch->content_rect[i] = 0.0f;
  }
  float rect[4];
  EXPECT_FALSE(BKE_paint_layers_content_rect_get(*ma, *effect, rect));

  BKE_paint_layers_content_rect_sync(*ma);

  EXPECT_EQ(effect->curve_patch->content_flag, 0) << "sync writes nothing on an uncropped row";
  EXPECT_EQ(effect->curve_patch->content_map_size, 0);
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *effect), int2(1024, 1024));
}

/** A row that used to be a Curve Patch and kept its payload must not keep a stale crop in the
 * file: the sync clears a payload whose row is no longer the effect. */
TEST_F(PaintLayersCurvePatch, ContentRectSyncClearsLeftoverPayloadOfNonCurveRow)
{
  Material *ma = BKE_material_add(bmain, "CPRectSyncLeftover");
  ma->paint_layers_image_size = 1024;
  MaterialPaintLayer *layer = add_layer(*ma);
  ASSERT_NE(layer, nullptr);
  MaterialPaintLayer *effect = add_effect(*ma, *layer);
  ASSERT_NE(effect, nullptr);

  Image *map = add_map(512, "CPRectSyncLeftoverMap");
  ASSERT_NE(map, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, effect, PAINT_MATERIAL_CHANNEL_BASE_COLOR, map));
  const float stored[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  BKE_paint_layers_content_rect_set(*ma, *effect, stored);

  /* The row stopped being the effect but the payload lives on: the flag describes nothing. */
  effect->source = MA_PAINT_LAYER_SOURCE_IMAGE;
  ASSERT_NE(effect->curve_patch, nullptr);

  BKE_paint_layers_content_rect_sync(*ma);

  EXPECT_EQ(effect->curve_patch->content_flag & MA_CURVE_PATCH_CONTENT_CROPPED, 0);
  EXPECT_EQ(effect->curve_patch->content_map_size, 0);
  for (int i = 0; i < 4; i++) {
    EXPECT_FLOAT_EQ(effect->curve_patch->content_rect[i], 0.0f);
  }
}

/** A map whose buffer cannot be read is not evidence of a size mismatch: the crop stays stored so
 * a temporary load failure cannot make its loss permanent, while every reader falls back to
 * full-size (a read nobody can validate). */
TEST_F(PaintLayersCurvePatch, ContentRectSyncKeepsCropOfUnreadableMap)
{
  Material *ma = BKE_material_add(bmain, "CPRectSyncUnreadable");
  ma->paint_layers_image_size = 1024;
  MaterialPaintLayer *layer = add_layer(*ma);
  ASSERT_NE(layer, nullptr);
  MaterialPaintLayer *effect = add_effect(*ma, *layer);
  ASSERT_NE(effect, nullptr);

  Image *map = add_map(512, "CPRectSyncUnreadableMap");
  ASSERT_NE(map, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, effect, PAINT_MATERIAL_CHANNEL_BASE_COLOR, map));
  const float stored[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  BKE_paint_layers_content_rect_set(*ma, *effect, stored);

  /* A render-result image with no user answers every size query with the 256 fallback: the map
   * has no readable buffer, which must not read as "the stored size changed". */
  BKE_image_free_buffers(map);
  map->source = IMA_SRC_VIEWER;
  map->type = IMA_TYPE_R_RESULT;

  float rect[4];
  EXPECT_FALSE(BKE_paint_layers_content_rect_get(*ma, *effect, rect))
      << "nothing can be validated against an unreadable map";

  BKE_paint_layers_content_rect_sync(*ma);

  EXPECT_NE(effect->curve_patch->content_flag & MA_CURVE_PATCH_CONTENT_CROPPED, 0)
      << "an unreadable map must not wipe the crop";
  EXPECT_EQ(effect->curve_patch->content_map_size, 1024);
  EXPECT_FLOAT_EQ(effect->curve_patch->content_rect[0], 0.25f);
}

/** A mapping on a Curve Patch row never remaps (its kind owns no mappable map), so it neither
 * invalidates the crop nor makes the sync drop it. The sync validating storage rather than
 * `rect_get` is what keeps a remapping row's crop for the day the mapping is removed; on today's
 * Curve Patch rows that branch is unreachable, which this test records. */
TEST_F(PaintLayersCurvePatch, ContentRectSyncKeepsCropOfUnsupportedMapping)
{
  Material *ma = BKE_material_add(bmain, "CPRectSyncMapping");
  ma->paint_layers_image_size = 1024;
  MaterialPaintLayer *layer = add_layer(*ma);
  ASSERT_NE(layer, nullptr);
  MaterialPaintLayer *effect = add_effect(*ma, *layer);
  ASSERT_NE(effect, nullptr);

  Image *map = add_map(512, "CPRectSyncMappingMap");
  ASSERT_NE(map, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, effect, PAINT_MATERIAL_CHANNEL_BASE_COLOR, map));
  const float stored[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  BKE_paint_layers_content_rect_set(*ma, *effect, stored);

  effect->mapping.offset[0] = 0.5f;
  ASSERT_TRUE(BKE_paint_layers_mapping_enabled_get(*effect));
  ASSERT_FALSE(BKE_paint_layers_mapping_remaps(*ma, *effect))
      << "a Curve Patch row cannot carry a remapping today";

  float rect[4];
  ASSERT_TRUE(BKE_paint_layers_content_rect_get(*ma, *effect, rect));

  BKE_paint_layers_content_rect_sync(*ma);

  EXPECT_NE(effect->curve_patch->content_flag & MA_CURVE_PATCH_CONTENT_CROPPED, 0);
  EXPECT_EQ(effect->curve_patch->content_map_size, 1024);
}

/** The hook the editor and the loader rely on: a tagged update runs the sync before the tree is
 * brought current, so a stale crop is dropped and the material rebuilt in the same pass. */
TEST_F(PaintLayersCurvePatch, RegenerateTaggedSyncsStaleContentRect)
{
  Material *ma = BKE_material_add(bmain, "CPRectTagged");
  ma->paint_layers_image_size = 1024;
  MaterialPaintLayer *layer = add_layer(*ma);
  ASSERT_NE(layer, nullptr);
  MaterialPaintLayer *effect = add_effect(*ma, *layer);
  ASSERT_NE(effect, nullptr);

  Image *cropped = add_map(512, "CPRectTaggedCropped");
  ASSERT_NE(cropped, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, effect, PAINT_MATERIAL_CHANNEL_BASE_COLOR, cropped));
  const float stored[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  BKE_paint_layers_content_rect_set(*ma, *effect, stored);

  /* The stale state a load or an undo leaves: the flag still claims a crop, the map is full. */
  Image *full = add_map(1024, "CPRectTaggedFull");
  ASSERT_NE(full, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, effect, PAINT_MATERIAL_CHANNEL_BASE_COLOR, full));
  ASSERT_NE(effect->curve_patch->content_flag & MA_CURVE_PATCH_CONTENT_CROPPED, 0);
  ASSERT_EQ(ma->paint_layers_tree, nullptr);

  Main *previous_main = G_MAIN;
  G_MAIN = bmain;
  BKE_paint_layers_regenerate_tagged(*bmain);
  G_MAIN = previous_main;

  EXPECT_EQ(effect->curve_patch->content_flag & MA_CURVE_PATCH_CONTENT_CROPPED, 0)
      << "the hook cleared the stale crop";
  EXPECT_EQ(effect->curve_patch->content_map_size, 0);
  EXPECT_NE(ma->paint_layers_tree, nullptr)
      << "dropping the crop tagged the rebuild, so the tree was made in this pass";
  EXPECT_EQ(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0);
}

/** A plain redraw (no rebuild scheduled, tree already present) must not acquire every cropped
 * row's maps to re-validate them. The self-heal still runs on the next real validation event, a
 * scheduled rebuild here. */
TEST_F(PaintLayersCurvePatch, RegenerateTaggedSkipsContentRectSyncWithoutAValidationEvent)
{
  Material *ma = BKE_material_add(bmain, "CPRectTaggedGate");
  ma->paint_layers_image_size = 1024;
  MaterialPaintLayer *layer = add_layer(*ma);
  ASSERT_NE(layer, nullptr);
  MaterialPaintLayer *effect = add_effect(*ma, *layer);
  ASSERT_NE(effect, nullptr);

  Image *cropped = add_map(512, "CPRectTaggedGateCropped");
  ASSERT_NE(cropped, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, effect, PAINT_MATERIAL_CHANNEL_BASE_COLOR, cropped));
  float stored[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  BKE_paint_layers_content_rect_set(*ma, *effect, stored);

  Main *previous_main = G_MAIN;
  G_MAIN = bmain;
  /* A load's first pass: no tree yet, so the crop is validated and the tree is built. */
  BKE_paint_layers_regenerate_tagged(*bmain);
  ASSERT_TRUE(BKE_paint_layers_content_rect_get(*ma, *effect, stored));
  ASSERT_NE(ma->paint_layers_tree, nullptr);
  const int regen_flag = ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN;
  ASSERT_EQ(regen_flag, 0) << "the validated crop did not schedule another rebuild";

  /* The stale state a map swap leaves behind, with no structural edit pending: a redraw (pan/zoom)
   * reaches the hook but must not touch the maps. */
  Image *full = add_map(1024, "CPRectTaggedGateFull");
  ASSERT_NE(full, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, effect, PAINT_MATERIAL_CHANNEL_BASE_COLOR, full));
  ma->paint_layers_flag &= ~(MA_PAINT_LAYERS_REGEN | MA_PAINT_LAYERS_BLEND_SYNC);

  BKE_paint_layers_regenerate_tagged(*bmain);
  EXPECT_NE(effect->curve_patch->content_flag & MA_CURVE_PATCH_CONTENT_CROPPED, 0)
      << "no validation event: the sync must not acquire the maps";
  EXPECT_FALSE(BKE_paint_layers_content_rect_get(*ma, *effect, stored));

  /* A real validation event (a scheduled rebuild) self-heals the stale rectangle as before. */
  ma->paint_layers_flag |= MA_PAINT_LAYERS_REGEN;
  BKE_paint_layers_regenerate_tagged(*bmain);
  G_MAIN = previous_main;

  EXPECT_EQ(effect->curve_patch->content_flag & MA_CURVE_PATCH_CONTENT_CROPPED, 0)
      << "the validation event cleared the stale crop";
  EXPECT_EQ(effect->curve_patch->content_map_size, 0);
}

/** Save/load: the rectangle, the flag and the recorded side are DNA and must come back exactly,
 * with the loaded row still reading the stored (cropped) map size. */
TEST_F(PaintLayersCurvePatch, ContentRectSurvivesSaveLoad)
{
  Material *ma = BKE_material_add(bmain, "CPRectSaveLoad");
  ma->paint_layers_image_size = 1024;
  MaterialPaintLayer *layer = add_layer(*ma);
  ASSERT_NE(layer, nullptr);
  MaterialPaintLayer *effect = add_effect(*ma, *layer);
  ASSERT_NE(effect, nullptr);
  ASSERT_NE(effect->curve_patch, nullptr);

  Image *map = add_map(512, "CPRectSaveLoadMap");
  ASSERT_NE(map, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, effect, PAINT_MATERIAL_CHANNEL_BASE_COLOR, map));
  const float stored[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  BKE_paint_layers_content_rect_set(*ma, *effect, stored);
  const bUUID effect_marker = effect->marker;

  char filepath[FILE_MAX];
  BLI_path_join(
      filepath, sizeof(filepath), BKE_tempdir_session(), "paint_layers_content_rect.blend");
  BlendFileWriteParams write_params{};
  ASSERT_TRUE(BLO_write_file(bmain, filepath, 0, &write_params, nullptr));

  BlendFileReadReport read_report{};
  BlendFileData *bfd = BLO_read_from_file(filepath, BLO_READ_SKIP_NONE, &read_report);
  ASSERT_NE(bfd, nullptr);

  Material *reloaded = nullptr;
  for (Material &candidate : bfd->main->materials) {
    if (STREQ(candidate.id.name + 2, "CPRectSaveLoad")) {
      reloaded = &candidate;
      break;
    }
  }
  ASSERT_NE(reloaded, nullptr);
  MaterialPaintLayer *reloaded_row = BKE_paint_layers_find(*reloaded, effect_marker);
  ASSERT_NE(reloaded_row, nullptr);
  ASSERT_NE(reloaded_row->curve_patch, nullptr);

  EXPECT_EQ(reloaded_row->curve_patch->content_map_size, 1024)
      << "the side the crop was measured against travels with the payload";
  EXPECT_NE(reloaded_row->curve_patch->content_flag & MA_CURVE_PATCH_CONTENT_CROPPED, 0);
  for (int i = 0; i < 4; i++) {
    EXPECT_FLOAT_EQ(reloaded_row->curve_patch->content_rect[i], stored[i]);
  }

  float rect[4];
  ASSERT_TRUE(BKE_paint_layers_content_rect_get(*reloaded, *reloaded_row, rect));
  for (int i = 0; i < 4; i++) {
    EXPECT_FLOAT_EQ(rect[i], stored[i]);
  }

  BLO_blendfiledata_free(bfd);
  BLI_delete(filepath, false, false);
}

/** The multi-rect content layout: an uncropped row is FULL, an A crop reads as SINGLE, an explicit
 * atlas reads back its regions, and a map that no longer matches the atlas invalidates it. */
TEST_F(PaintLayersCurvePatch, regions_read_full_single_and_atlas)
{
  Material *ma = make_test_material("CRegions", 1024);
  MaterialPaintLayer *row = add_effect_with_map(*ma, 1024);
  ASSERT_NE(row, nullptr);

  PaintLayerContentRegions regions;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, regions));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_FULL);
  EXPECT_EQ(regions.region_num, 0);

  ASSERT_TRUE(resize_row_maps(*ma, *row, int2(512, 512)));
  const float single_rect[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  BKE_paint_layers_content_rect_set(*ma, *row, single_rect);
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, regions));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_SINGLE);
  EXPECT_EQ(regions.region_num, 1);
  EXPECT_FLOAT_EQ(regions.regions[0].logical_rect[0], 0.25f);
  EXPECT_FLOAT_EQ(regions.regions[0].storage_rect[3], 1.0f);
  EXPECT_EQ(regions.atlas_size, int2(512, 512));

  ASSERT_TRUE(resize_row_maps(*ma, *row, int2(512, 256)));
  PaintLayerContentRegions atlas;
  atlas.layout = MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS;
  atlas.region_num = 2;
  atlas.logical_side = 1024;
  atlas.atlas_size = int2(512, 256);
  atlas.regions[0] = {{0.0f, 0.0f, 0.25f, 0.125f}, {0.0f, 0.0f, 0.5f, 0.5f}};
  atlas.regions[1] = {{0.5f, 0.5f, 0.75f, 0.625f}, {0.5f, 0.5f, 1.0f, 1.0f}};
  BKE_paint_layers_content_regions_set(*ma, *row, atlas);
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, regions));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  EXPECT_EQ(regions.region_num, 2);
  EXPECT_EQ(regions.atlas_size, int2(512, 256));

  ASSERT_TRUE(resize_row_maps(*ma, *row, int2(512, 512)));
  EXPECT_FALSE(BKE_paint_layers_content_regions_get(*ma, *row, regions));
  BKE_paint_layers_content_regions_clear(*ma, *row);
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, regions));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_FULL);
}

/** The layout and both rectangle arrays are DNA: a saved atlas must come back exactly, with the
 * loaded row still validating its stored maps against the recorded atlas size. */
TEST_F(PaintLayersCurvePatch, regions_survive_save_load)
{
  /* Fixture must set G_MAIN/tempdir for BLO_read_from_file (see the A fixture fix). */
  Material *ma = make_test_material("CRegionsSave", 1024);
  MaterialPaintLayer *row = add_effect_with_map(*ma, 1024);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(resize_row_maps(*ma, *row, int2(512, 256)));
  PaintLayerContentRegions atlas;
  atlas.layout = MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS;
  atlas.region_num = 2;
  atlas.logical_side = 1024;
  atlas.atlas_size = int2(512, 256);
  atlas.regions[0] = {{0.0f, 0.0f, 0.25f, 0.125f}, {0.0f, 0.0f, 0.5f, 0.5f}};
  atlas.regions[1] = {{0.5f, 0.5f, 0.75f, 0.625f}, {0.5f, 0.5f, 1.0f, 1.0f}};
  BKE_paint_layers_content_regions_set(*ma, *row, atlas);
  const bUUID marker = row->marker;

  char filepath[FILE_MAX];
  BLI_path_join(filepath, sizeof(filepath), BKE_tempdir_session(), "c_regions.blend");
  BlendFileWriteParams write_params{};
  ASSERT_TRUE(BLO_write_file(bmain, filepath, 0, &write_params, nullptr));
  BlendFileReadReport read_report{};
  BlendFileData *bfd = BLO_read_from_file(filepath, BLO_READ_SKIP_NONE, &read_report);
  ASSERT_NE(bfd, nullptr);
  Material *reloaded = nullptr;
  for (Material &candidate : bfd->main->materials) {
    if (STREQ(candidate.id.name + 2, "CRegionsSave")) {
      reloaded = &candidate;
      break;
    }
  }
  ASSERT_NE(reloaded, nullptr);
  MaterialPaintLayer *reloaded_row = BKE_paint_layers_find(*reloaded, marker);
  ASSERT_NE(reloaded_row, nullptr);
  PaintLayerContentRegions loaded;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*reloaded, *reloaded_row, loaded));
  EXPECT_EQ(loaded.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  EXPECT_EQ(loaded.atlas_size, int2(512, 256));
  EXPECT_EQ(loaded.logical_side, 1024) << "the persisted density must survive the round-trip";
  EXPECT_EQ(loaded.logical_footprint, int2(768, 640));
  EXPECT_FLOAT_EQ(loaded.regions[1].storage_rect[2], 1.0f);
  BLO_blendfiledata_free(bfd);
  BLI_delete(filepath, false, false);
}

/** The unchecked reader is the description-only twin of the checked one: same layout, regions,
 * atlas size, logical side and footprint for all three states, without acquiring a map buffer. */
TEST_F(PaintLayersCurvePatch, regions_unchecked_matches_checked)
{
  Material *ma = make_test_material("CRegionsUnchecked", 1024);
  MaterialPaintLayer *row = add_effect_with_map(*ma, 1024);
  ASSERT_NE(row, nullptr);

  PaintLayerContentRegions checked;
  PaintLayerContentRegions unchecked;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, checked));
  ASSERT_TRUE(BKE_paint_layers_content_regions_get_unchecked(*ma, *row, unchecked));
  expect_regions_equal(checked, unchecked);
  EXPECT_EQ(unchecked.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_FULL);
  EXPECT_EQ(unchecked.atlas_size, int2(1024, 1024));
  EXPECT_EQ(unchecked.logical_footprint, int2(1024, 1024));

  ASSERT_TRUE(resize_row_maps(*ma, *row, int2(512, 512)));
  const float single_rect[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  BKE_paint_layers_content_rect_set(*ma, *row, single_rect);
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, checked));
  ASSERT_TRUE(BKE_paint_layers_content_regions_get_unchecked(*ma, *row, unchecked));
  expect_regions_equal(checked, unchecked);
  EXPECT_EQ(unchecked.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_SINGLE);
  EXPECT_EQ(unchecked.atlas_size, int2(512, 512));

  ASSERT_TRUE(resize_row_maps(*ma, *row, int2(512, 256)));
  const PaintLayerContentRegions atlas = make_two_region_atlas();
  BKE_paint_layers_content_regions_set(*ma, *row, atlas);
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, checked));
  ASSERT_TRUE(BKE_paint_layers_content_regions_get_unchecked(*ma, *row, unchecked));
  expect_regions_equal(checked, unchecked);
  EXPECT_EQ(unchecked.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  EXPECT_EQ(unchecked.logical_side, 1024);
  EXPECT_EQ(unchecked.logical_footprint, int2(768, 640));
}

/** `set` refuses every malformed shape and leaves the payload exactly as it was. A plain Paint row
 * has no content layout at all. */
TEST_F(PaintLayersCurvePatch, regions_set_rejects_invalid_payload)
{
  Material *ma = make_test_material("CRegionsReject", 1024);
  MaterialPaintLayer *row = add_effect_with_map(*ma, 1024);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(resize_row_maps(*ma, *row, int2(512, 256)));
  const PaintLayerContentRegions atlas = make_two_region_atlas();
  BKE_paint_layers_content_regions_set(*ma, *row, atlas);

  PaintLayerContentRegions before;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get_unchecked(*ma, *row, before));
  EXPECT_EQ(before.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);

  /* A single region with no area is refused. */
  PaintLayerContentRegions bad = atlas;
  bad.layout = MA_CURVE_PATCH_CONTENT_LAYOUT_SINGLE;
  bad.region_num = 1;
  bad.regions[0].logical_rect[0] = 0.5f;
  bad.regions[0].logical_rect[2] = 0.5f;
  BKE_paint_layers_content_regions_set(*ma, *row, bad);
  PaintLayerContentRegions after;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get_unchecked(*ma, *row, after));
  expect_regions_equal(before, after);

  /* An atlas needs 2..8 regions. */
  for (const int region_num : {0, 1, 9}) {
    bad = atlas;
    bad.region_num = region_num;
    BKE_paint_layers_content_regions_set(*ma, *row, bad);
    ASSERT_TRUE(BKE_paint_layers_content_regions_get_unchecked(*ma, *row, after))
        << "region_num=" << region_num << " must not write";
    expect_regions_equal(before, after);
  }

  /* An unknown layout is refused too. */
  bad = atlas;
  bad.layout = 3;
  BKE_paint_layers_content_regions_set(*ma, *row, bad);
  ASSERT_TRUE(BKE_paint_layers_content_regions_get_unchecked(*ma, *row, after));
  expect_regions_equal(before, after);

  /* A plain Paint row owns no payload: both readers are false and `set` does nothing. */
  Material *plain_ma = make_test_material("CRegionsPlain", 1024);
  MaterialPaintLayer *plain = add_layer(*plain_ma);
  ASSERT_NE(plain, nullptr);
  Image *plain_map = add_map(512, "CRegionsPlainMap");
  ASSERT_NE(plain_map, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *plain_ma, plain, PAINT_MATERIAL_CHANNEL_BASE_COLOR, plain_map));
  PaintLayerContentRegions plain_regions;
  EXPECT_FALSE(BKE_paint_layers_content_regions_get(*plain_ma, *plain, plain_regions));
  EXPECT_FALSE(BKE_paint_layers_content_regions_get_unchecked(*plain_ma, *plain, plain_regions));
  BKE_paint_layers_content_regions_set(*plain_ma, *plain, atlas);
  EXPECT_EQ(plain->curve_patch, nullptr);
}

/** The remap guard in `set`/`get` cannot be exercised from a Curve Patch row today: the kind is a
 * generator, so its mapping never remaps. This records that a mapped row still records and reads
 * an atlas, and that the guard has to wait for a row kind that can remap. */
TEST_F(PaintLayersCurvePatch, regions_set_is_unaffected_by_a_mapping_that_cannot_remap)
{
  Material *ma = make_test_material("CRegionsMapping", 1024);
  MaterialPaintLayer *row = add_effect_with_map(*ma, 1024);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(resize_row_maps(*ma, *row, int2(512, 256)));
  row->mapping.offset[0] = 0.5f;
  ASSERT_TRUE(BKE_paint_layers_mapping_enabled_get(*row));
  ASSERT_FALSE(BKE_paint_layers_mapping_remaps(*ma, *row))
      << "a Curve Patch row cannot carry a remapping today";

  const PaintLayerContentRegions atlas = make_two_region_atlas();
  BKE_paint_layers_content_regions_set(*ma, *row, atlas);
  PaintLayerContentRegions regions;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, regions));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
}

/** Clearing a layout returns every new and legacy field to zero, not only the layout number. */
TEST_F(PaintLayersCurvePatch, regions_clear_zeroes_every_field)
{
  Material *ma = make_test_material("CRegionsClear", 1024);
  MaterialPaintLayer *row = add_effect_with_map(*ma, 1024);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(resize_row_maps(*ma, *row, int2(512, 256)));
  const PaintLayerContentRegions atlas = make_two_region_atlas();
  BKE_paint_layers_content_regions_set(*ma, *row, atlas);

  BKE_paint_layers_content_regions_clear(*ma, *row);

  MaterialPaintLayerCurvePatch &payload = *row->curve_patch;
  EXPECT_EQ(payload.content_layout, MA_CURVE_PATCH_CONTENT_LAYOUT_FULL);
  EXPECT_EQ(payload.content_region_num, 0);
  EXPECT_EQ(payload.content_logical_side, 0);
  EXPECT_EQ(payload.content_atlas_size[0], 0);
  EXPECT_EQ(payload.content_atlas_size[1], 0);
  EXPECT_EQ(payload.content_map_size, 0);
  EXPECT_EQ(payload.content_flag & MA_CURVE_PATCH_CONTENT_CROPPED, 0);
  for (int i = 0; i < 4; i++) {
    EXPECT_FLOAT_EQ(payload.content_rect[i], 0.0f);
  }
  for (int i = 0; i < MA_CURVE_PATCH_CONTENT_REGION_MAX; i++) {
    for (int j = 0; j < 4; j++) {
      EXPECT_FLOAT_EQ(payload.content_logical_rect[i][j], 0.0f);
      EXPECT_FLOAT_EQ(payload.content_storage_rect[i][j], 0.0f);
    }
  }

  PaintLayerContentRegions regions;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, regions));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_FULL);
  EXPECT_EQ(regions.region_num, 0);
}

/** Eight is the documented maximum and must be accepted; nine is refused by the shape check. */
TEST_F(PaintLayersCurvePatch, regions_accepts_eight_regions)
{
  Material *ma = make_test_material("CRegionsEight", 1024);
  MaterialPaintLayer *row = add_effect_with_map(*ma, 1024);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(resize_row_maps(*ma, *row, int2(512, 256)));

  PaintLayerContentRegions atlas{};
  atlas.layout = MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS;
  atlas.region_num = 8;
  atlas.logical_side = 1024;
  atlas.atlas_size = int2(512, 256);
  for (int i = 0; i < 8; i++) {
    const int col = i % 4;
    const int row_index = i / 4;
    atlas.regions[i] = {{0.125f * float(col),
                         row_index == 0 ? 0.0f : 0.5f,
                         0.125f * float(col + 1),
                         (row_index == 0 ? 0.0f : 0.5f) + 0.125f},
                        {0.25f * float(col),
                         0.5f * float(row_index),
                         0.25f * float(col + 1),
                         0.5f * float(row_index + 1)}};
  }
  BKE_paint_layers_content_regions_set(*ma, *row, atlas);
  PaintLayerContentRegions regions;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, regions));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  EXPECT_EQ(regions.region_num, 8);
  EXPECT_EQ(regions.logical_footprint, int2(512, 640));
}

/** The stage-A sync runs on every regen/load and must not touch an ATLAS payload: it has no
 * stage-A crop state, and the persisted logical side is the only density an ATLAS row has. */
TEST_F(PaintLayersCurvePatch, regions_atlas_survives_content_rect_sync)
{
  Material *ma = make_test_material("CRegionsSync", 1024);
  MaterialPaintLayer *row = add_effect_with_map(*ma, 1024);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(resize_row_maps(*ma, *row, int2(512, 256)));
  const PaintLayerContentRegions atlas = make_two_region_atlas();
  BKE_paint_layers_content_regions_set(*ma, *row, atlas);

  MaterialPaintLayerCurvePatch &payload = *row->curve_patch;
  EXPECT_EQ(payload.content_flag & MA_CURVE_PATCH_CONTENT_CROPPED, 0)
      << "an ATLAS is not a stage-A crop";
  EXPECT_EQ(payload.content_map_size, 0);
  EXPECT_EQ(payload.content_logical_side, 1024);
  for (int i = 0; i < 4; i++) {
    EXPECT_FLOAT_EQ(payload.content_rect[i], 0.0f);
  }
  float legacy_rect[4];
  EXPECT_FALSE(BKE_paint_layers_content_rect_get(*ma, *row, legacy_rect))
      << "a stage-A reader must read the stored atlas as a full map, never as a crop";

  BKE_paint_layers_content_rect_sync(*ma);

  EXPECT_EQ(payload.content_layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  EXPECT_EQ(payload.content_region_num, 2);
  EXPECT_EQ(payload.content_logical_side, 1024);
  EXPECT_EQ(payload.content_atlas_size[0], 512);
  EXPECT_EQ(payload.content_atlas_size[1], 256);
  EXPECT_EQ(payload.content_flag & MA_CURVE_PATCH_CONTENT_CROPPED, 0);
  EXPECT_EQ(payload.content_map_size, 0);

  PaintLayerContentRegions regions;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, regions));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  EXPECT_EQ(regions.region_num, 2);
  EXPECT_EQ(regions.logical_side, 1024);
}

/** The A facade keeps the one layout in step: recording an A rectangle also records the SINGLE
 * region (so a later regions_get cannot read a stale side), and an A clear returns the superset
 * layout to FULL instead of leaving a payload that claims a SINGLE/ATLAS. */
TEST_F(PaintLayersCurvePatch, content_rect_set_writes_the_single_layout)
{
  Material *ma = make_test_material("CRectLayout", 1024);
  MaterialPaintLayer *row = add_effect_with_map(*ma, 1024);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(resize_row_maps(*ma, *row, int2(512, 512)));

  const float rect[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  BKE_paint_layers_content_rect_set(*ma, *row, rect);

  MaterialPaintLayerCurvePatch &payload = *row->curve_patch;
  EXPECT_EQ(payload.content_layout, MA_CURVE_PATCH_CONTENT_LAYOUT_SINGLE);
  EXPECT_EQ(payload.content_region_num, 1);
  EXPECT_EQ(payload.content_logical_side, 1024)
      << "a regions_get(SINGLE) must not fall back to a stale side";
  for (int i = 0; i < 4; i++) {
    EXPECT_FLOAT_EQ(payload.content_logical_rect[0][i], rect[i]);
  }
  EXPECT_FLOAT_EQ(payload.content_storage_rect[0][0], 0.0f);
  EXPECT_FLOAT_EQ(payload.content_storage_rect[0][1], 0.0f);
  EXPECT_FLOAT_EQ(payload.content_storage_rect[0][2], 1.0f);
  EXPECT_FLOAT_EQ(payload.content_storage_rect[0][3], 1.0f);
  EXPECT_EQ(payload.content_atlas_size[0], 512);
  EXPECT_EQ(payload.content_atlas_size[1], 512);

  PaintLayerContentRegions regions;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, regions));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_SINGLE);
  EXPECT_EQ(regions.logical_side, 1024);

  /* An ATLAS payload cleared through the A facade must not keep its layout fields. */
  ASSERT_TRUE(resize_row_maps(*ma, *row, int2(512, 256)));
  const PaintLayerContentRegions atlas = make_two_region_atlas();
  BKE_paint_layers_content_regions_set(*ma, *row, atlas);
  BKE_paint_layers_content_rect_clear(*ma, *row);

  EXPECT_EQ(payload.content_layout, MA_CURVE_PATCH_CONTENT_LAYOUT_FULL);
  EXPECT_EQ(payload.content_region_num, 0);
  EXPECT_EQ(payload.content_logical_side, 0);
  EXPECT_EQ(payload.content_atlas_size[0], 0);
  EXPECT_EQ(payload.content_atlas_size[1], 0);
  EXPECT_EQ(payload.content_flag & MA_CURVE_PATCH_CONTENT_CROPPED, 0);
  EXPECT_EQ(payload.content_map_size, 0);
  for (int i = 0; i < 4; i++) {
    EXPECT_FLOAT_EQ(payload.content_rect[i], 0.0f);
  }
  for (int i = 0; i < MA_CURVE_PATCH_CONTENT_REGION_MAX; i++) {
    for (int j = 0; j < 4; j++) {
      EXPECT_FLOAT_EQ(payload.content_logical_rect[i][j], 0.0f);
      EXPECT_FLOAT_EQ(payload.content_storage_rect[i][j], 0.0f);
    }
  }
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, regions));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_FULL);
}

/** The self-heal after a load or an undo: an atlas whose stored maps no longer have its size is
 * dropped to FULL, while a valid SINGLE crop survives. */
TEST_F(PaintLayersCurvePatch, regions_sync_drops_stale_atlas_and_keeps_a_crop)
{
  Material *ma = make_test_material("CSync", 1024);
  MaterialPaintLayer *row = add_effect_with_map(*ma, 1024);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(resize_row_maps(*ma, *row, int2(512, 256)));
  PaintLayerContentRegions atlas;
  atlas.layout = MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS;
  atlas.region_num = 2;
  atlas.logical_side = 1024;
  atlas.atlas_size = int2(512, 256);
  atlas.regions[0] = {{0.0f, 0.0f, 0.25f, 0.125f}, {0.0f, 0.0f, 0.5f, 0.5f}};
  atlas.regions[1] = {{0.5f, 0.5f, 0.75f, 0.625f}, {0.5f, 0.5f, 1.0f, 1.0f}};
  BKE_paint_layers_content_regions_set(*ma, *row, atlas);
  ASSERT_TRUE(resize_row_maps(*ma, *row, int2(1024, 1024)));
  ma->paint_layers_flag &= ~MA_PAINT_LAYERS_REGEN;
  BKE_paint_layers_content_regions_sync(*ma);
  PaintLayerContentRegions regions;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, regions));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_FULL);
  EXPECT_NE(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0)
      << "dropping a stale atlas schedules the rebuild";

  const float crop[4] = {0.25f, 0.25f, 0.75f, 0.75f};
  BKE_paint_layers_content_rect_set(*ma, *row, crop);
  ASSERT_TRUE(resize_row_maps(*ma, *row, int2(512, 512)));
  BKE_paint_layers_content_regions_sync(*ma);
  float rect[4];
  EXPECT_TRUE(BKE_paint_layers_content_rect_get(*ma, *row, rect))
      << "a valid SINGLE crop must survive the sync";
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, regions));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_SINGLE);
}

/** Stored maps that differ from each other by more than one texel are stale even when each is
 * within one texel of the rectangle: the regions sync must clear the SINGLE, matching stage A. */
TEST_F(PaintLayersCurvePatch, regions_sync_drops_a_single_with_mismatched_maps)
{
  Material *ma = make_test_material("CSyncSingleMismatch", 1024);
  MaterialPaintLayer *row = add_effect_with_map(*ma, 511);
  ASSERT_NE(row, nullptr);
  /* A half-canvas crop expects 512: 511 reads as valid, but the second map's 513 is two texels
   * away from the first, so the pair no longer describes one stored rectangle. */
  const float crop[4] = {0.25f, 0.25f, 0.75f, 0.75f};
  BKE_paint_layers_content_rect_set(*ma, *row, crop);
  Image *second = add_map(513, "CSyncSingleMismatchRough");
  ASSERT_NE(second, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, row, PAINT_MATERIAL_CHANNEL_ROUGHNESS, second));

  PaintLayerContentRegions regions;
  EXPECT_FALSE(BKE_paint_layers_content_regions_get(*ma, *row, regions))
      << "maps two texels apart must not validate as one SINGLE";
  ma->paint_layers_flag &= ~MA_PAINT_LAYERS_REGEN;
  BKE_paint_layers_content_regions_sync(*ma);
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, regions));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_FULL);
  EXPECT_NE(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0)
      << "clearing a mismatched SINGLE schedules the rebuild";
}

/** An unreadable map is not evidence of a stale layout: the sync keeps the ATLAS payload so a
 * temporary load failure cannot make its loss permanent. The checked reader cannot validate an
 * unreadable map by design, so the kept payload is read unchecked here. */
TEST_F(PaintLayersCurvePatch, regions_sync_keeps_an_unreadable_map)
{
  Material *ma = make_test_material("CSyncUnreadable", 1024);
  MaterialPaintLayer *row = add_effect_with_map(*ma, 1024);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(resize_row_maps(*ma, *row, int2(512, 256)));
  PaintLayerContentRegions atlas;
  atlas.layout = MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS;
  atlas.region_num = 2;
  atlas.logical_side = 1024;
  atlas.atlas_size = int2(512, 256);
  atlas.regions[0] = {{0.0f, 0.0f, 0.25f, 0.125f}, {0.0f, 0.0f, 0.5f, 0.5f}};
  atlas.regions[1] = {{0.5f, 0.5f, 0.75f, 0.625f}, {0.5f, 0.5f, 1.0f, 1.0f}};
  BKE_paint_layers_content_regions_set(*ma, *row, atlas);
  record_unreadable_map(*row);
  PaintLayerContentRegions checked;
  EXPECT_FALSE(BKE_paint_layers_content_regions_get(*ma, *row, checked))
      << "the checked reader cannot validate an unreadable map by design";
  BKE_paint_layers_content_regions_sync(*ma);
  PaintLayerContentRegions regions;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get_unchecked(*ma, *row, regions));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
}

/** A well-formed ATLAS whose maps still match is kept, and the keep raises no rebuild tag. */
TEST_F(PaintLayersCurvePatch, regions_sync_keeps_a_valid_atlas)
{
  Material *ma = make_test_material("CSyncKeepAtlas", 1024);
  MaterialPaintLayer *row = add_effect_with_map(*ma, 1024);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(resize_row_maps(*ma, *row, int2(512, 256)));
  const PaintLayerContentRegions atlas = make_two_region_atlas();
  BKE_paint_layers_content_regions_set(*ma, *row, atlas);
  /* The set itself tags; only a change made by the sync may tag again. */
  ma->paint_layers_flag &= ~MA_PAINT_LAYERS_REGEN;

  BKE_paint_layers_content_regions_sync(*ma);

  PaintLayerContentRegions regions;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, regions));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  EXPECT_EQ(regions.region_num, 2);
  EXPECT_EQ(regions.atlas_size, int2(512, 256));
  EXPECT_EQ(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0)
      << "a healthy atlas must not schedule a rebuild";
}

/** A layout number this code does not know (a future TILED) is left for a future reader: the sync
 * neither validates nor clears it. */
TEST_F(PaintLayersCurvePatch, regions_sync_keeps_an_unknown_layout)
{
  Material *ma = make_test_material("CSyncUnknown", 1024);
  MaterialPaintLayer *row = add_effect_with_map(*ma, 1024);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(resize_row_maps(*ma, *row, int2(512, 256)));
  const PaintLayerContentRegions atlas = make_two_region_atlas();
  BKE_paint_layers_content_regions_set(*ma, *row, atlas);
  MaterialPaintLayerCurvePatch &payload = *row->curve_patch;
  payload.content_layout = 99;
  ma->paint_layers_flag &= ~MA_PAINT_LAYERS_REGEN;

  BKE_paint_layers_content_regions_sync(*ma);

  EXPECT_EQ(payload.content_layout, 99) << "an unknown layout must not be cleared";
  EXPECT_EQ(payload.content_region_num, 2);
  EXPECT_EQ(payload.content_atlas_size[0], 512);
  EXPECT_EQ(payload.content_atlas_size[1], 256);
  EXPECT_EQ(payload.content_flag & MA_CURVE_PATCH_CONTENT_CROPPED, 0);
  EXPECT_EQ(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0);
}

/** A FULL row claims nothing, so the sync skips it without validating maps or tagging. */
TEST_F(PaintLayersCurvePatch, regions_sync_skips_a_full_row_without_a_tag)
{
  Material *ma = make_test_material("CSyncFull", 1024);
  MaterialPaintLayer *row = add_effect_with_map(*ma, 1024);
  ASSERT_NE(row, nullptr);
  PaintLayerContentRegions regions;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, regions));
  ASSERT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_FULL);
  ma->paint_layers_flag &= ~MA_PAINT_LAYERS_REGEN;

  BKE_paint_layers_content_regions_sync(*ma);

  MaterialPaintLayerCurvePatch &payload = *row->curve_patch;
  EXPECT_EQ(payload.content_layout, MA_CURVE_PATCH_CONTENT_LAYOUT_FULL);
  EXPECT_EQ(payload.content_region_num, 0);
  EXPECT_EQ(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0)
      << "a full row must not be touched or tagged";
}

/** An off-canvas rectangle is refused by the A setter: the region reader would refuse the SINGLE
 * it used to stamp, so the payload must stay exactly as it was. */
TEST_F(PaintLayersCurvePatch, content_rect_set_rejects_an_off_unit_rect)
{
  Material *ma = make_test_material("CRectOffUnit", 1024);
  MaterialPaintLayer *row = add_effect_with_map(*ma, 1024);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(resize_row_maps(*ma, *row, int2(512, 512)));
  const float inside[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  BKE_paint_layers_content_rect_set(*ma, *row, inside);

  MaterialPaintLayerCurvePatch &payload = *row->curve_patch;
  float rect_before[4];
  float logical_before[4];
  float storage_before[4];
  for (int i = 0; i < 4; i++) {
    rect_before[i] = payload.content_rect[i];
    logical_before[i] = payload.content_logical_rect[0][i];
    storage_before[i] = payload.content_storage_rect[0][i];
  }

  const float outside[4] = {0.25f, 0.25f, 0.75f, 1.5f};
  BKE_paint_layers_content_rect_set(*ma, *row, outside);

  EXPECT_EQ(payload.content_layout, MA_CURVE_PATCH_CONTENT_LAYOUT_SINGLE);
  EXPECT_EQ(payload.content_region_num, 1);
  EXPECT_EQ(payload.content_logical_side, 1024);
  EXPECT_EQ(payload.content_atlas_size[0], 512);
  EXPECT_EQ(payload.content_atlas_size[1], 512);
  for (int i = 0; i < 4; i++) {
    EXPECT_FLOAT_EQ(payload.content_rect[i], rect_before[i]);
    EXPECT_FLOAT_EQ(payload.content_logical_rect[0][i], logical_before[i]);
    EXPECT_FLOAT_EQ(payload.content_storage_rect[0][i], storage_before[i]);
  }

  float rect[4];
  ASSERT_TRUE(BKE_paint_layers_content_rect_get(*ma, *row, rect));
  for (int i = 0; i < 4; i++) {
    EXPECT_FLOAT_EQ(rect[i], inside[i]);
  }
  PaintLayerContentRegions regions;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, regions));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_SINGLE);
}

/** The stage-A sync deliberately does not own an ATLAS payload: a stale CROPPED bit on one must
 * not wipe the regions through the A path (the region sync judges it). */
TEST_F(PaintLayersCurvePatch, content_rect_sync_keeps_an_atlas_payload)
{
  Material *ma = make_test_material("CSyncAtlasRect", 1024);
  MaterialPaintLayer *row = add_effect_with_map(*ma, 1024);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(resize_row_maps(*ma, *row, int2(512, 256)));
  const PaintLayerContentRegions atlas = make_two_region_atlas();
  BKE_paint_layers_content_regions_set(*ma, *row, atlas);
  MaterialPaintLayerCurvePatch &payload = *row->curve_patch;
  payload.content_flag |= MA_CURVE_PATCH_CONTENT_CROPPED;

  BKE_paint_layers_content_rect_sync(*ma);

  EXPECT_EQ(payload.content_layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  EXPECT_EQ(payload.content_region_num, 2);
  EXPECT_EQ(payload.content_logical_side, 1024);
  EXPECT_EQ(payload.content_atlas_size[0], 512);
  EXPECT_EQ(payload.content_atlas_size[1], 256);
  PaintLayerContentRegions regions;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, regions));
  EXPECT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  EXPECT_EQ(regions.region_num, 2);
}

/** A packer must refuse while a channel map of the row is also read by another row: sharing is
 * reported for both sides of the copy, across materials, and the bmain-less form checks only the
 * material it is given. */
TEST_F(PaintLayersCurvePatch, shared_maps_are_reported)
{
  Material *ma = make_test_material("CShared", 512);
  MaterialPaintLayer *row = add_layer(*ma);
  ASSERT_NE(row, nullptr);
  Image *map = add_map(512, "CSharedMap");
  ASSERT_NE(map, nullptr);
  ASSERT_TRUE(
      BKE_paint_layers_channel_set_image(*ma, row, PAINT_MATERIAL_CHANNEL_BASE_COLOR, map));
  EXPECT_FALSE(BKE_paint_layers_content_maps_shared(bmain, *ma, *row));

  MaterialPaintLayer *copy = BKE_paint_layers_copy_to_material(
      *bmain, *ma, *row, nullptr, PaintLayerPlace::Below, /*share_images=*/true);
  ASSERT_NE(copy, nullptr);
  EXPECT_TRUE(BKE_paint_layers_content_maps_shared(bmain, *ma, *row));
  EXPECT_TRUE(BKE_paint_layers_content_maps_shared(bmain, *ma, *copy));

  /* Another material's copy reads the same image, so the global form still reports it while the
   * bmain-less form sees no second row of that material. */
  Material *other = make_test_material("CSharedOther", 512);
  MaterialPaintLayer *imported = BKE_paint_layers_copy_to_material(
      *bmain, *other, *row, nullptr, PaintLayerPlace::Below, /*share_images=*/true);
  ASSERT_NE(imported, nullptr);
  EXPECT_TRUE(BKE_paint_layers_content_maps_shared(bmain, *other, *imported));
  EXPECT_FALSE(BKE_paint_layers_content_maps_shared(nullptr, *other, *imported));
}

TEST_F(PaintLayersCurvePatch, image_repack_copies_every_island)
{
  Image *image = make_pattern_map(8, 8);
  ASSERT_NE(image, nullptr);
  const PaintLayerContentCopy copies[2] = {{{0, 0}, {0, 0}, {8, 8}},
                                           {{0, 0}, {8, 0}, {8, 8}}};
  ASSERT_TRUE(BKE_paint_layers_content_image_repack(
      *image, int2(16, 8), Span<PaintLayerContentCopy>(copies, 2), float4(0.0f)));
  EXPECT_EQ(pixel_at_image(*image, 0, 0).x, pixel_at_image(*image, 8, 0).x);
  EXPECT_EQ(pixel_at_image(*image, 0, 0).y, pixel_at_image(*image, 8, 0).y);
  /* Both entries of the list were applied, the second into the right half. */
  EXPECT_EQ(pixel_at_image(*image, 8, 3).x, 0);
  EXPECT_EQ(pixel_at_image(*image, 8, 3).y, 3);
}

TEST_F(PaintLayersCurvePatch, regions_apply_and_expand_round_trip)
{
  Material *ma = make_test_material("CApply", 1024);
  MaterialPaintLayer *row = add_effect_with_map(*ma, 1024);
  ASSERT_NE(row, nullptr);
  Image *map = row_map(*row);
  ASSERT_NE(map, nullptr);
  write_pattern_map(*map);

  PaintLayerContentRegions regions;
  ASSERT_TRUE(paint_layers::content_atlas::layout_build(
      {rcti{0, 64, 0, 64}, rcti{960, 1024, 960, 1024}}, 1024, regions));
  ASSERT_EQ(regions.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  ASSERT_EQ(regions.region_num, 2);

  const uchar4 near_expected = pixel_at(*row, 10, 10);
  const uchar4 far_expected = pixel_at(*row, 960, 960);
  const uchar4 outside_expected = pixel_at(*row, 500, 500);
  /* The pattern must be visible before the apply, or the equality checks below prove nothing. */
  EXPECT_NE(far_expected.x, 0) << "the far island carries the coordinate pattern";
  EXPECT_NE(outside_expected.w, 0) << "a texel outside every region is written before apply";

  ASSERT_TRUE(BKE_paint_layers_content_regions_apply(*ma, *row, regions));
  PaintLayerContentRegions stored;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, stored));
  EXPECT_EQ(stored.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  EXPECT_EQ(stored.atlas_size, regions.atlas_size);

  const uchar4 near_stored = pixel_at_storage(*row, stored, 0, 10, 10);
  EXPECT_EQ(near_stored.x, near_expected.x);
  EXPECT_EQ(near_stored.y, near_expected.y);

  /* The far island moved from logical (960, 960) to its own storage place. */
  const uchar4 far_stored = pixel_at_storage(*row, stored, 1, 960, 960);
  EXPECT_EQ(far_stored.x, far_expected.x);
  EXPECT_EQ(far_stored.y, far_expected.y);
  EXPECT_EQ(far_stored.z, far_expected.z);

  /* The atlas gutter holds nothing: a texel outside both storage rects is transparent. */
  const uchar4 atlas_outside = pixel_at(*row, stored.atlas_size.x - 1, 5);
  EXPECT_EQ(atlas_outside.x, 0);
  EXPECT_EQ(atlas_outside.y, 0);
  EXPECT_EQ(atlas_outside.z, 0);
  EXPECT_EQ(atlas_outside.w, 0);

  ASSERT_TRUE(BKE_paint_layers_content_regions_expand(*ma, *row));
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), int2(1024));

  const uchar4 near_back = pixel_at(*row, 10, 10);
  EXPECT_EQ(near_back.x, near_expected.x);
  EXPECT_EQ(near_back.y, near_expected.y);
  /* The far island is back at its logical place... */
  const uchar4 far_back = pixel_at(*row, 960, 960);
  EXPECT_EQ(far_back.x, far_expected.x);
  EXPECT_EQ(far_back.y, far_expected.y);
  EXPECT_EQ(far_back.z, far_expected.z);
  /* ...and everything outside every region is transparent again. */
  const uchar4 outside_back = pixel_at(*row, 500, 500);
  EXPECT_EQ(outside_back.x, 0);
  EXPECT_EQ(outside_back.y, 0);
  EXPECT_EQ(outside_back.z, 0);
  EXPECT_EQ(outside_back.w, 0);

  EXPECT_FALSE(BKE_paint_layers_content_regions_get(*ma, *row, stored) &&
               stored.layout == MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
}

TEST_F(PaintLayersCurvePatch, regions_apply_refuses_an_already_cropped_row)
{
  Material *ma = make_test_material("CApplyRefuse", 1024);
  MaterialPaintLayer *row = add_effect_with_map(*ma, 1024);
  ASSERT_NE(row, nullptr);
  Image *map = row_map(*row);
  ASSERT_NE(map, nullptr);
  write_pattern_map(*map);

  PaintLayerContentRegions regions;
  ASSERT_TRUE(paint_layers::content_atlas::layout_build(
      {rcti{0, 64, 0, 64}, rcti{960, 1024, 960, 1024}}, 1024, regions));
  ASSERT_TRUE(BKE_paint_layers_content_regions_apply(*ma, *row, regions));

  PaintLayerContentRegions before;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, before));
  ASSERT_EQ(before.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  const int2 atlas_size = BKE_paint_layers_content_pixel_size(*ma, *row);
  ASSERT_EQ(atlas_size, before.atlas_size);
  const uchar4 before_px = pixel_at_storage(*row, before, 1, 960, 960);

  /* The source is no longer the full logical canvas, so the second apply is refused. */
  EXPECT_FALSE(BKE_paint_layers_content_regions_apply(*ma, *row, regions));

  PaintLayerContentRegions after;
  ASSERT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, after));
  EXPECT_EQ(after.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
  EXPECT_EQ(after.atlas_size, before.atlas_size);
  EXPECT_EQ(BKE_paint_layers_content_pixel_size(*ma, *row), atlas_size);
  const uchar4 after_px = pixel_at_storage(*row, after, 1, 960, 960);
  EXPECT_EQ(after_px.x, before_px.x);
  EXPECT_EQ(after_px.y, before_px.y);
  EXPECT_EQ(after_px.z, before_px.z);
  EXPECT_EQ(after_px.w, before_px.w);
}

}  // namespace blender::bke::tests
