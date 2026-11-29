/* SPDX-FileCopyrightText: 2022 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/* Paint a color made from hash of node pointer. */
// #define DEBUG_PIXEL_NODES

#include "DNA_brush_types.h"
#include "DNA_image_types.h"
#include "DNA_material_types.h"
#include "DNA_mesh_types.h"
#include "DNA_object_types.h"
/* For #eMaterialPaintChannel, which used to arrive through `BKE_paint_material_composite.hh` --
 * dropped along with the composite tagging API this file no longer calls. */
#include "DNA_scene_types.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <utility>

#include "ED_paint.hh"
#include "ED_view3d.hh"

#include "BLI_array.hh"
#include "BLI_bit_vector.hh"
#include "BLI_bounds.hh"
#include "BLI_enumerable_thread_specific.hh"
#include "BLI_listbase.h"
#include "BLI_math_base.h"
#include "BLI_math_base.hh"
#include "BLI_math_color_blend.h"
#include "BLI_math_geom.h"
#include "BLI_math_matrix.hh"
#include "BLI_math_vector.h"
#include "BLI_math_vector.hh"
#include "BLI_rect.h"
#include "BLI_task.h"
#include "BLI_time.h"
#include "BLI_vector.hh"
#ifdef DEBUG_PIXEL_NODES
#  include "BLI_hash.h"
#endif

#include "IMB_colormanagement.hh"
#include "IMB_imbuf.hh"

#include "BKE_attribute.hh"
#include "BKE_brush.hh"
#include "BKE_brush_mask_correction.hh"
#include "BKE_image.hh"
#include "BKE_image_paint_selection.hh"
#include "BKE_image_wrappers.hh"
#include "BKE_mesh.hh"
#include "BKE_object_types.hh"
#include "BKE_paint.hh"
#include "BKE_paint_bvh.hh"
#include "BKE_paint_bvh_pixels.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_composite.hh"
#include "BKE_paint_layers_object_mask.hh"
#include "BKE_paint_layers_target.hh"

#include "mesh_brush_common.hh"
#include "paint_dab_timing.hh"
#include "paint_material_blend.hh"
#include "paint_material_source.hh"
#include "sculpt_automask.hh"
#include "sculpt_intern.hh"

namespace blender {


namespace ed::sculpt_paint::paint::image {

using namespace blender::bke::pbvh::pixels;
using namespace blender::bke::image;


ImageData::~ImageData()
{
  if (!image || !image_user) {
    return;
  }

  BLI_assert(buffers.size() <= image->tiles.count());
  for (ImBuf *buffer : buffers.values()) {
    BKE_image_release_ibuf(image, buffer, nullptr);
  }
  buffers.clear();
}

std::unique_ptr<ImageData> ImageData::from_image(Image *image, ImageUser *image_user)
{
  if (image == nullptr) {
    return nullptr;
  }
  std::unique_ptr<ImageData> image_data = std::make_unique<ImageData>();
  image_data->image = image;
  if (image_user == nullptr) {
    BKE_imageuser_default(&image_data->owned_image_user);
    image_user = &image_data->owned_image_user;
  }
  image_data->image_user = image_user;
  return image_data;
}

Vector<ImagePaintTarget> init_image_paint_targets(Object &ob,
                                                   PaintModeSettings &paint_mode_settings,
                                                   const Brush *brush,
                                                   const int visible_material_channels)
{
  Vector<ImagePaintTarget> targets;

  switch (paint_mode_settings.canvas_source) {
    case PAINT_CANVAS_SOURCE_MATERIAL: {
      const BrushMaterialPaint *brush_paint = brush ? brush->material_paint : nullptr;
      const bool mask_mode =
          BKE_paint_layers_target_mode(&paint_mode_settings) == PaintLayersTargetMode::Mask;
      const Vector<PaintMaterialImageTarget> material_targets =
          mask_mode ?
              BKE_paint_material_mask_image_targets_get(ob, paint_mode_settings) :
              BKE_paint_material_image_targets_get(
                  ob,
                  paint_mode_settings,
                  brush_paint,
                  visible_material_channels,
                  brush ? BKE_brush_curve_patch_slot_channel_mask(*brush) : 0);
      /* What the object mask hides belongs to the active row, so every channel map of the stroke
       * shares it. */
      bool object_masked = false;
      bool mask_stroke = false;
      uint32_t excluded_tiles = 0;
      const PaintLayersTargetMode target_mode = BKE_paint_layers_target_mode(&paint_mode_settings);
      PaintLayersTarget layer_target;
      if (BKE_paint_layers_target_get(
              ob, -1, PAINT_MATERIAL_CHANNEL_BASE_COLOR, target_mode, layer_target))
      {
        object_masked = layer_target.object_masked;
        excluded_tiles = layer_target.excluded_tiles;
        mask_stroke = layer_target.mode == PaintLayersTargetMode::Mask;
      }
      else if (target_mode == PaintLayersTargetMode::Content) {
        /* Base Color may be outside the material's channel set, which makes it no content target
         * but does not detach the object mask from the row: resolve the row itself. */
        Material *layered = BKE_paint_layers_active_material_get(&ob);
        if (layered != nullptr) {
          if (MaterialPaintLayer *active_row = BKE_paint_layers_active_layer_get(*layered)) {
            object_masked = !BKE_paint_layer_object_mask_visible(ob, *layered, *active_row, 0);
            excluded_tiles = BKE_paint_layer_object_mask_excluded_tiles(ob, *layered, *active_row);
          }
        }
      }
      for (const PaintMaterialImageTarget &material_target : material_targets) {
        ImagePaintTarget target;
        target.data = ImageData::from_image(material_target.image, material_target.iuser);
        if (!target.data) {
          continue;
        }
        target.data->object_masked = object_masked;
        target.data->excluded_tiles = excluded_tiles;
        target.is_color_channel = material_target.is_color_channel;
        target.is_normal_channel = material_target.is_normal_channel;
        target.is_material_channel = true;
        target.channel = material_target.channel;
        /* A mask map is the one Base Color target of a Mask-mode stroke. Its generated fill
         * records the mask's empty state; an opaque one (Black/White Mask) is what erase must
         * restore. The gate lives in the shared BKE helper, so the delete tools flag the mask
         * exactly like this engine does. */
        target.is_mask_target = BKE_paint_is_mask_target(mask_stroke, material_target.channel);
        float fill[4];
        if (target.is_mask_target && BKE_paint_mask_erase_fill_get(material_target.image, fill)) {
          target.mask_erase_fill = float4(fill);
        }
        target.channel_name = BKE_paint_material_channel_info(material_target.channel).ui_name;
        if (material_target.is_color_channel && !target.is_mask_target) {
          const float3 rgb = float3(material_target.color);
          target.color_override = float4(rgb, 1.0f);
        }
        else if (material_target.is_normal_channel) {
          /* Pack tangent into 0..1 so byte and float blend paths share one brush color. */
          float packed[3];
          BKE_pbr_normal_pack(material_target.color, false, packed);
          target.color_override = float4(packed[0], packed[1], packed[2], 1.0f);
        }
        else {
          const float v = material_target.value;
          target.color_override = float4(v, v, v, 1.0f);
        }
        targets.append(std::move(target));
      }
      break;
    }
    case PAINT_CANVAS_SOURCE_IMAGE: {
      Image *image = nullptr;
      ImageUser *image_user = nullptr;
      if (!BKE_paint_canvas_image_get(&paint_mode_settings, &ob, &image, &image_user)) {
        break;
      }
      ImagePaintTarget target;
      target.data = ImageData::from_image(image, image_user);
      if (target.data) {
        target.channel_name = image->id.name + 2;
        targets.append(std::move(target));
      }
      break;
    }
    case PAINT_CANVAS_SOURCE_COLOR_ATTRIBUTE:
    case PAINT_CANVAS_SOURCE_MATERIAL_PAINT:
      break;
  }

  return targets;
}

void fetch_image_buffers(ImageData &image_data, bke::pbvh::Node & /*node*/, PixelNode &pixel_node)
{
  PRF_scope(ProfileCategory::Editor);
  for (const UDIMTilePixels &tile : pixel_node.tiles) {
    const ImBuf *buffer = image_data.buffers.lookup_or_add_cb(tile.tile_number, [&]() {
      ImageUser tile_user = *image_data.image_user;
      tile_user.tile = tile.tile_number;

      return BKE_image_acquire_ibuf(image_data.image, &tile_user, nullptr);
    });

    if (buffer) {
      image_data.processors.lookup_or_add_cb(tile.tile_number, [&]() {
        const StringRefNull buffer_colorspace_name =
            buffer->float_data() ? IMB_colormanagement_get_float_colorspace(buffer) :
                                   IMB_colormanagement_get_byte_colorspace(buffer);

        const ColorSpace *buffer_colorspace = IMB_colormanagement_space_get_named(
            buffer_colorspace_name);
#ifdef DEBUG_PAINT_DAB_TIMING
        /* Once per tile buffer and stroke (the processor is cached): tells which maps pay the
         * colorspace conversion on read/write and which are the cheap scene-linear ones. */
        printf("[pbr-dab-timing] map: %s tile=%d %dx%d %s colorspace=%s alpha_mode=%d\n",
               image_data.image->id.name + 2,
               int(tile.tile_number),
               buffer->x,
               buffer->y,
               buffer->float_data() ? "float" : "byte",
               buffer_colorspace_name.c_str(),
               int(image_data.image->alpha_mode));
        fflush(stdout);
#endif

        TileColorspaceProcessor processor;
        if (!buffer_colorspace) {
          return processor;
        }
        ColormanageProcessor buffer_to_linear =
            ColormanageProcessor::colorspace_processor_to_scene_linear_new(*buffer_colorspace);
        if (buffer_to_linear.is_noop()) {
          return processor;
        }

        processor.buffer_to_linear_processor = std::move(buffer_to_linear);
        processor.linear_to_buffer_processor =
            ColormanageProcessor::colorspace_processor_from_scene_linear_new(*buffer_colorspace);
        processor.is_noop = false;

        return processor;
      });
    }
  }
}

float3 calc_pixel_position(const Span<float3> vert_positions,
                           const Span<int3> vert_tris,
                           const int tri_index,
                           const float2 &barycentric_weight)
{
  PRF_scope(ProfileCategory::Editor);
  const int3 &verts = vert_tris[tri_index];
  const float3 weights(barycentric_weight.x,
                       barycentric_weight.y,
                       1.0f - barycentric_weight.x - barycentric_weight.y);
  float3 result;
  interp_v3_v3v3v3(result,
                   vert_positions[verts[0]],
                   vert_positions[verts[1]],
                   vert_positions[verts[2]],
                   weights);
  return result;
}

/**
 * The affine line a #PackedPixelRow walks: texel `i` of the row sits at `r_first + r_delta * i`.
 * Shared by #calc_pixel_row_positions and #paint_row_brush_span so the two cannot disagree about
 * where a row's texels are.
 */
static void paint_row_position_line(const Span<float3> vert_positions,
                                    const Span<int3> vert_tris,
                                    const Span<int> tri_indices,
                                    const Span<float2> delta_barycentric_coords,
                                    const PackedPixelRow &pixel_row,
                                    float3 &r_first,
                                    float3 &r_delta)
{
  const int tri_index = tri_indices[pixel_row.uv_primitive_index];
  r_first = calc_pixel_position(
      vert_positions, vert_tris, tri_index, pixel_row.start_barycentric_coord);
  const float3 second = calc_pixel_position(
      vert_positions,
      vert_tris,
      tri_index,
      pixel_row.start_barycentric_coord + delta_barycentric_coords[pixel_row.uv_primitive_index]);
  r_delta = second - r_first;
}

void calc_pixel_row_positions(const Span<float3> vert_positions,
                              const Span<int3> vert_tris,
                              const Span<int> tri_indices,
                              const Span<float2> delta_barycentric_coords,
                              const PackedPixelRow &pixel_row,
                              const IndexRange range,
                              const MutableSpan<float3> positions)
{
  PRF_scope(ProfileCategory::Editor);
  BLI_assert(positions.size() == range.size());
  float3 first;
  float3 delta;
  paint_row_position_line(
      vert_positions, vert_tris, tri_indices, delta_barycentric_coords, pixel_row, first, delta);

  const float3 start = first + delta * range.start();

  for (const int i : positions.index_range()) {
    positions[i] = start + delta * i;
  }
}

static BitVector<> init_uv_primitives_brush_test(SculptSession &ss,
                                                 const Span<int3> vert_tris,
                                                 const Span<int> tri_indices,
                                                 const Span<float3> positions)
{
  PRF_scope(ProfileCategory::Editor);
  const float3 location = ss.cache ? ss.cache->location_symm : ss.cursor_location;
  const float radius = ss.cache ? ss.cache->radius : ss.cursor_radius;
  const Bounds<float3> brush_bounds(location - radius, location + radius);

  BitVector<> brush_test(tri_indices.size());
  for (const int i : tri_indices.index_range()) {
    const int3 verts = vert_tris[tri_indices[i]];

    Bounds<float3> tri_bounds(positions[verts[0]]);
    math::min_max(positions[verts[1]], tri_bounds.min, tri_bounds.max);
    math::min_max(positions[verts[2]], tri_bounds.min, tri_bounds.max);

    brush_test[i].set(
        isect_aabb_aabb_v3(brush_bounds.min, brush_bounds.max, tri_bounds.min, tri_bounds.max));
  }
  return brush_test;
}

/**
 * The part of a row's texels the brush can reach, as an index range into the row.
 *
 * Every per-texel term the factor pass computes is either the brush falloff itself or a multiplier
 * that can only reduce coverage (texture, layer mask, selection weight), so a texel outside the
 * brush radius is guaranteed to end up with a zero factor. Positions along a row are affine (see
 * #paint_row_position_line), which makes `|position_scale_normalized(pos(i) - location)| <= radius`
 * a quadratic in the texel index with at most one interval of solutions.
 *
 * That interval is what keeps a dab cheap: an image row can be hundreds of texels long while the
 * brush only reaches a few dozen of them, and the factor pass would otherwise walk the whole row,
 * for every dab of the stroke.
 *
 * Only the sphere falloff shape is trimmed. The tube shape measures its distance from a point
 * projected onto the view plane, which can be inside the radius while the texel itself is not, so
 * the sphere bound is not a superset there; a rectangle texture stamp is left alone as well.
 *
 * TODO(perf): the tube case could get the same treatment by solving the quadratic against the
 * projected point (distance to `location` within the view plane), which is still affine in the
 * texel index. Unverified: needs the view normal the distance uses, and a check that the rectangle
 * stamp cannot widen the result beyond it.
 */
static IndexRange paint_row_brush_span(const SculptSession &ss,
                                       const Brush &brush,
                                       const float3 &first,
                                       const float3 &delta,
                                       const int row_size)
{
  if (row_size <= 0 || eBrushFalloffShape(brush.falloff_shape) != PAINT_FALLOFF_SHAPE_SPHERE ||
      brush.texture_clip_shape == BRUSH_TEXTURE_CLIP_RECTANGLE)
  {
    return IndexRange(row_size);
  }
  /* #calc_brush_distances reads the rectangle-stamp setting from the stroke's brush; keep the trim
   * off if that one differs from the brush passed in. */
  if (ss.cache != nullptr && ss.cache->brush != nullptr &&
      ss.cache->brush->texture_clip_shape == BRUSH_TEXTURE_CLIP_RECTANGLE)
  {
    return IndexRange(row_size);
  }

  const float3 location = ss.cache ? ss.cache->location_symm : ss.cursor_location;
  const float radius = ss.cache ? ss.cache->radius : ss.cursor_radius;
  /* Same per-axis compensation the distance itself gets in #calc_brush_distances_squared. */
  const float3 scale = (ss.cache && ss.cache->non_uniform_scale_active) ? ss.cache->position_scale :
                                                                          float3(1.0f);

  const float3 offset = (first - location) * scale;
  const float3 step = delta * scale;

  const float a = math::dot(step, step);
  const float b = 2.0f * math::dot(offset, step);
  const float c = math::dot(offset, offset) - radius * radius;

  if (a <= 1e-18f) {
    /* The row walks no distance, so it is either entirely inside or entirely outside. */
    return (c <= 0.0f) ? IndexRange(row_size) : IndexRange(0);
  }
  const float discriminant = b * b - 4.0f * a * c;
  if (discriminant < 0.0f) {
    return IndexRange(0);
  }
  const float root = std::sqrt(discriminant);
  const float inv = 0.5f / a;
  /* Clamped in float before the integer cast: a nearly degenerate triangle makes `a` tiny, and the
   * roots then overflow `int`. */
  const float stop_0 = math::clamp((-b - root) * inv, -2.0f, float(row_size) + 2.0f);
  const float stop_1 = math::clamp((-b + root) * inv, -2.0f, float(row_size) + 2.0f);
  /* One texel of slack per side: the quadratic is solved in floats, and the texels it lets through
   * only cost one falloff evaluation that zeroes them again. */
  const int begin = std::max(0, int(std::floor(stop_0)) - 1);
  const int end = std::min(row_size, int(std::ceil(stop_1)) + 2);
  if (end <= begin) {
    return IndexRange(0);
  }
  return IndexRange(begin, end - begin);
}

/** Apply the per-pixel factor to the initial brush color. */
static void calc_brush_colors(MutableSpan<float4> buffer_colors,
                              Span<float> factors,
                              const float4 &brush_color)
{
  PRF_scope(ProfileCategory::Editor);
  BLI_assert(buffer_colors.size() == factors.size());

  for (const int i : buffer_colors.index_range()) {
    buffer_colors[i] = brush_color * factors[i];
  }
}

MutableSpan<float4> read_image_pixels(MutableSpan<float4> image_pixels,
                                      const TileColorspaceProcessor &processors,
                                      const PackedPixelRow &pixel_row,
                                      const IndexRange range,
                                      const int width)
{
  PRF_scope(ProfileCategory::Editor);
  const int start_offset = int(pixel_row.start_image_coordinate.y) * width +
                           int(pixel_row.start_image_coordinate.x) + range.start();
  MutableSpan<float4> scene_linear_pixels = image_pixels.slice(start_offset, range.size());

  if (processors.is_noop) {
    return scene_linear_pixels;
  }

  processors.buffer_to_linear_processor.apply(
      reinterpret_cast<float *>(scene_linear_pixels.data()), range.size(), 1, 4, false);

  return scene_linear_pixels;
}

/** Same formula as #rgba_uchar_to_float, walked as a contiguous 4N buffer so the compiler can
 * vectorize the byte->float scale that otherwise sits in a per-pixel call. */
static void unpack_byte_pixels_to_float(const uchar4 *src, MutableSpan<float4> dst)
{
  const uchar *in = reinterpret_cast<const uchar *>(src);
  float *out = reinterpret_cast<float *>(dst.data());
  const int64_t n = int64_t(dst.size()) * 4;
  constexpr float scale = 1.0f / 255.0f;
  for (int64_t i = 0; i < n; i++) {
    out[i] = float(in[i]) * scale;
  }
}

/** Same formula as #rgba_float_to_uchar / #unit_float_to_uchar_clamp per component. */
static void pack_float_pixels_to_byte(const Span<float4> src, uchar4 *dst)
{
  const float *in = reinterpret_cast<const float *>(src.data());
  uchar *out = reinterpret_cast<uchar *>(dst);
  const int64_t n = int64_t(src.size()) * 4;
  for (int64_t i = 0; i < n; i++) {
    out[i] = unit_float_to_uchar_clamp(in[i]);
  }
}

/**
 * Byte buffers hold straight alpha while the blend works on pre-multiplied colors (the "over" of
 * #blend_color_mix_float). Without the conversion a stroke over a transparent pixel stores its
 * pre-multiplied color as if it were straight, so a soft edge reads darker than painted -- a
 * visible rim on every stroke over a transparent map. Maps stored pre-multiplied (a mask
 * correction's coverage, IMA_ALPHA_PREMUL) skip both directions: the blend output is already in
 * storage encoding.
 */
static void straight_to_premul_pixels(MutableSpan<float4> pixels)
{
  for (float4 &pixel : pixels) {
    straight_to_premul_v4(pixel);
  }
}

static void premul_to_straight_pixels(MutableSpan<float4> pixels)
{
  for (float4 &pixel : pixels) {
    premul_to_straight_v4(pixel);
  }
}

MutableSpan<float4> read_image_pixels(Span<uchar4> image_pixels,
                                       const TileColorspaceProcessor &processors,
                                       const PackedPixelRow &pixel_row,
                                       const IndexRange range,
                                       const int width,
                                       Vector<float4> &storage,
                                       const bool premul_storage)
{
  PRF_scope(ProfileCategory::Editor);
  storage.resize(range.size());
  const int start_offset = int(pixel_row.start_image_coordinate.y) * width +
                           int(pixel_row.start_image_coordinate.x) + range.start();

  unpack_byte_pixels_to_float(image_pixels.data() + start_offset, storage);

  if (!processors.is_noop) {
    /* A pre-multiplied byte buffer (a correction's coverage map) needs the transform applied to
     * its un-multiplied colour, or a partly-covered texel's already-scaled-down RGB is pushed
     * through the curve a second time -- #ColormanageProcessor::apply's `predivide` is exactly
     * this un-multiply/transform/re-multiply, and it is a no-op wherever alpha is 1, which is why
     * a straight-stored, always-opaque channel map never showed the difference. */
    processors.buffer_to_linear_processor.apply(
        reinterpret_cast<float *>(storage.data()), range.size(), 1, 4, premul_storage);
  }
  if (!premul_storage) {
    straight_to_premul_pixels(storage);
  }

  return storage;
}

void write_image_pixels(MutableSpan<float4> scene_linear_pixels,
                        MutableSpan<uchar4> image_pixels,
                        const TileColorspaceProcessor &processors,
                        const PackedPixelRow &pixel_row,
                        const IndexRange range,
                        const int width,
                        const bool premul_storage)
{
  PRF_scope(ProfileCategory::Editor);
  if (!premul_storage) {
    premul_to_straight_pixels(scene_linear_pixels);
  }
  if (!processors.is_noop) {
    /* See the matching #read_image_pixels: `predivide` un-multiplies before the transform and
     * re-multiplies after, which is what a pre-multiplied buffer's partly-covered texels need. */
    processors.linear_to_buffer_processor.apply(
        reinterpret_cast<float *>(scene_linear_pixels.data()), range.size(), 1, 4, premul_storage);
  }

  const int start_offset = int(pixel_row.start_image_coordinate.y) * width +
                           int(pixel_row.start_image_coordinate.x) + range.start();

  pack_float_pixels_to_byte(scene_linear_pixels, image_pixels.data() + start_offset);
}

void write_image_pixels(MutableSpan<float4> scene_linear_pixels,
                        MutableSpan<float4> image_pixels,
                        const TileColorspaceProcessor &processors,
                        const PackedPixelRow &pixel_row,
                        const IndexRange range,
                        const int width)
{
  PRF_scope(ProfileCategory::Editor);
  if (!processors.is_noop) {
    processors.linear_to_buffer_processor.apply(
        reinterpret_cast<float *>(scene_linear_pixels.data()), range.size(), 1, 4, false);
  }

  const int start_offset = int(pixel_row.start_image_coordinate.y) * width +
                           int(pixel_row.start_image_coordinate.x) + range.start();

  std::copy_n(scene_linear_pixels.begin(), range.size(), image_pixels.begin() + start_offset);
}

/** Same two MIX steps as the non-fused #blend_colors path: source-alpha mix, then channel MIX. */
static void mix_paint_over_scene(float4 &paint, const float4 &scene, const float brush_alpha)
{
  blend_color_mix_float(paint, scene, paint);
  paint *= brush_alpha;
  const float t = paint[3];
  const float mt = 1.0f - t;
  paint[0] = mt * scene[0] + paint[0];
  paint[1] = mt * scene[1] + paint[1];
  paint[2] = mt * scene[2] + paint[2];
  paint[3] = mt * scene[3] + t;
}

/**
 * A single pre-multiplied "over": `scene * (1 - paint.a * brush_alpha) + paint * brush_alpha`.
 *
 * #mix_paint_over_scene lays the paint over the scene twice, which the second step only cancels
 * for an opaque scene. Over a transparent texel it counts the scene alpha twice, so every nearby
 * dab re-intensifies a soft edge already painted. A pre-multiplied map (a mask correction's
 * coverage) is transparent by design and takes this form; for an opaque scene both agree.
 */
static void mix_paint_over_transparent_scene(float4 &paint,
                                             const float4 &scene,
                                             const float brush_alpha)
{
  paint *= brush_alpha;
  const float mt = 1.0f - paint[3];
  paint[0] = mt * scene[0] + paint[0];
  paint[1] = mt * scene[1] + paint[1];
  paint[2] = mt * scene[2] + paint[2];
  paint[3] = mt * scene[3] + paint[3];
}

/**
 * Same #IMB_BLEND_NORMAL_MIX body as #blend_colors (and as `blend_color_normal_mix_*` in rectop).
 *
 * The map gains coverage with a straight-alpha "over", so a stroke on a transparent normal map
 * (a fresh layer) becomes visible. The tangent normal is mixed by `t / alpha_out`, which equals `t`
 * for an opaque map. \a scene_premul tells that \a scene and the result go through the generic
 * pre-multiplied read/write conversion (straight byte storage): a normal is data and must not be
 * scaled by alpha, so it is un-multiplied here and multiplied again on the way out.
 */
static void mix_normal_over_scene(float4 &paint,
                                  const float4 &scene,
                                  const float brush_alpha,
                                  const bool is_float_storage,
                                  const bool scene_premul)
{
  const float t = math::clamp(paint[3] * brush_alpha, 0.0f, 1.0f);
  const float alpha_out = scene[3] + t * (1.0f - scene[3]);
  const float weight = (alpha_out > 0.0f) ? t / alpha_out : 0.0f;

  float4 straight_scene = scene;
  if (scene_premul && scene[3] > 0.0f) {
    const float inv_alpha = 1.0f / scene[3];
    straight_scene[0] *= inv_alpha;
    straight_scene[1] *= inv_alpha;
    straight_scene[2] *= inv_alpha;
  }

  float target_n[3] = {paint[0] * 2.0f - 1.0f, paint[1] * 2.0f - 1.0f, paint[2] * 2.0f - 1.0f};
  float out[3];
  BKE_pbr_normal_blend_mix(straight_scene, target_n, weight, is_float_storage, out);
  const float scale = scene_premul ? alpha_out : 1.0f;
  paint[0] = out[0] * scale;
  paint[1] = out[1] * scale;
  paint[2] = out[2] * scale;
  paint[3] = alpha_out;
}

static void blend_colors(MutableSpan<float4> paint_pixels,
                         Span<float4> scene_linear_pixels,
                         const Brush &brush,
                         const IMB_BlendMode blend_mode,
                         const bool is_float_storage,
                         const bool material_blend,
                         const bool single_over = false,
                         const bool scene_premul = false)
{
  PRF_scope(ProfileCategory::Editor);
  BLI_assert(paint_pixels.size() == scene_linear_pixels.size());

  if (blend_mode == IMB_BLEND_MIX && single_over) {
    for (const int i : paint_pixels.index_range()) {
      mix_paint_over_transparent_scene(paint_pixels[i], scene_linear_pixels[i], brush.alpha);
    }
    return;
  }

  if (blend_mode == IMB_BLEND_NORMAL_MIX) {
    for (const int i : paint_pixels.index_range()) {
      mix_normal_over_scene(
          paint_pixels[i], scene_linear_pixels[i], brush.alpha, is_float_storage, scene_premul);
    }
    return;
  }

  if (blend_mode == IMB_BLEND_MIX) {
    /* The first mix below prepares the paint color with the source alpha. The second mix, which
     * applies the channel blend mode, is also MIX for scalar channels and for erasing. Keep both
     * operations in one loop to avoid traversing the range twice. */
    for (const int i : paint_pixels.index_range()) {
      mix_paint_over_scene(paint_pixels[i], scene_linear_pixels[i], brush.alpha);
    }
    return;
  }

  if (material_blend) {
    /* The blend modes expect a pre-multiplied source color, and the brush falloff is exactly that
     * alpha. Pre-mixing the paint color over the image (as the stock path below does) flattens
     * that alpha to the image's own - 1.0 for an opaque channel map - so the mode would apply at
     * full strength across the whole range, and against a color that already contains the image.
     * Only Mix survives that, because its second step compensates for it. Keeping the falloff in
     * the alpha is also what makes this agree with the vertex engine's #do_paint_color_task, which
     * paint_material_blend.hh requires the two engines to do. */
    for (const int i : paint_pixels.index_range()) {
      paint_pixels[i] *= brush.alpha;
    }
    IMB_blend_color_float(paint_pixels, scene_linear_pixels, paint_pixels, blend_mode);
    return;
  }

  /* Mix the initial image color with the paint color. */
  for (const int i : paint_pixels.index_range()) {
    blend_color_mix_float(paint_pixels[i], scene_linear_pixels[i], paint_pixels[i]);
    paint_pixels[i] *= brush.alpha;
  }

  /* Apply the blended color to the original image with the brush alpha. */
  IMB_blend_color_float(paint_pixels, scene_linear_pixels, paint_pixels, blend_mode);
}

#ifdef DEBUG_PIXEL_NODES
static void apply_debug_color(MutableSpan<float4> paint_pixels, const PackedPixelRow &pixel_row)
{
  if ((pixel_row.start_image_coordinate.y >> 3) & 1) {
    for (const int i : paint_pixels.index_range()) {
      paint_pixels[i][0] *= 0.5f;
      paint_pixels[i][1] *= 0.5f;
      paint_pixels[i][2] *= 0.5f;
    }
  }
}
#endif

struct PaintLocalData {
  Vector<float3> pixel_positions;
  Vector<float> distances;
  Vector<float> factors;
  /** Chunk-local copy of the brush factors scaled by the selection-mask weight; kept out of the
   * shared #RowFactorCache so it stays read-only across channel passes. */
  Vector<float> selection_factors;

  Vector<float4> byte_to_float_pixels;
  Vector<float4> paint_pixels;

  MutableSpan<float4> scene_linear_pixels;

  /** Undecoded Base Color source samples for one chunk, decoded to scene-linear in one batched
   * call instead of per-pixel (see #ChannelSourceSampler::color and its `decode_linear` param). */
  Vector<float3> raw_source_colors;

  Vector<float3> sampled_colors;
  /** Scalar channel gather for one chunk; splatted to #sampled_colors for the shared write path. */
  Vector<float> sampled_scalars;
  /** Layer source coverage for one chunk (see #ChannelSourceSampler::gather_source_coverage). */
  Vector<float> source_coverage;
};

/** Destination state for one channel during a shared pixel-range pass. */
struct PaintChannelRangeState {
  PaintLocalData &tls;
  MutableSpan<float4> float_buffer;
  MutableSpan<uchar4> byte_buffer;
  const TileColorspaceProcessor &processors;
  const int image_width;
  const Brush &brush;
  const IMB_BlendMode blend_mode;
  /** See #ImagePaintTarget::is_material_channel; selects the blend math in #blend_colors. */
  const bool material_blend;
  /**
   * Non-null when this range must accumulate the stroke's coverage and composite it against a
   * frozen pre-stroke color instead of blending into the live image. Set only for material
   * channels painted with a mode other than Mix - see #MaterialStrokeAccum for why.
   */
  MaterialStrokeAccum *accum;
  /** Identifies the tile buffer the accumulator's texel blocks belong to. */
  const ImBuf *accum_buffer;
  /** The byte map stores pre-multiplied coverage (IMA_ALPHA_PREMUL): skip the straight conversions. */
  const bool premul_storage;
  /**
   * The constant paint color of this target's dabs. Read only by a scalar-mode accumulator (erase)
   * to rebuild the coverage color of a Mix composite; may be null otherwise.
   */
  const float4 *erase_color = nullptr;
};

/** Prepare paint colors when no source texture is sampled for the channel. */
static void prepare_paint_range(PaintLocalData &tls,
                                const Span<float> factors,
                                const float4 &brush_color,
                                const IMB_BlendMode blend_mode)
{
  tls.paint_pixels.resize(factors.size());
  if (blend_mode == IMB_BLEND_NORMAL_MIX) {
    /* Keep packed tangent RGB intact; strength lives in alpha as mix t. */
    for (const int i : factors.index_range()) {
      tls.paint_pixels[i] = float4(brush_color[0], brush_color[1], brush_color[2], factors[i]);
    }
  }
  else {
    calc_brush_colors(tls.paint_pixels, factors, brush_color);
  }
}

/** Store sampled colors in the same paint representation as the fixed brush-color path. */
static void prepare_sampled_paint_range(PaintLocalData &tls,
                                        const Span<float> factors,
                                        const Span<float3> sampled_colors,
                                        const IMB_BlendMode blend_mode)
{
  BLI_assert(factors.size() == sampled_colors.size());
  tls.paint_pixels.resize(factors.size());
  for (const int i : factors.index_range()) {
    const float3 &rgb = sampled_colors[i];
    if (blend_mode == IMB_BLEND_NORMAL_MIX) {
      /* Keep packed tangent RGB intact; strength lives in alpha as mix t. */
      tls.paint_pixels[i] = float4(rgb[0], rgb[1], rgb[2], factors[i]);
    }
    else {
      tls.paint_pixels[i] = float4(rgb[0], rgb[1], rgb[2], 1.0f) * factors[i];
    }
  }
}

/** Read one prepared paint range from a channel image. */
static void read_paint_range(PaintChannelRangeState &state,
                             const PackedPixelRow &pixel_row,
                             const IndexRange range)
{
  PRF_scope_with_name("pbr_paint.read", ProfileCategory::Editor);
  const PaintDabTimer dab_timer(PAINT_DAB_TIMER_READ, range.size());
  if (!state.float_buffer.is_empty()) {
    state.tls.scene_linear_pixels = read_image_pixels(
        state.float_buffer, state.processors, pixel_row, range, state.image_width);
  }
  else {
    state.tls.scene_linear_pixels = read_image_pixels(state.byte_buffer,
                                                state.processors,
                                                pixel_row,
                                                range,
                                                state.image_width,
                                                state.tls.byte_to_float_pixels,
                                                state.premul_storage);
  }
}

/**
 * Composite one prepared paint range against the stroke's frozen pre-stroke color.
 *
 * Replaces #blend_colors for the modes that cannot be applied dab-by-dab against the live image.
 * The per-element math is #do_paint_color_task's, so the raster and vertex engines produce the
 * same value for the same stroke.
 */
static void accumulate_material_range(PaintChannelRangeState &state,
                                      const PackedPixelRow &pixel_row,
                                      const IndexRange range)
{
  constexpr int block_size = MaterialStrokeAccum::block_size;
  const MutableSpan<float4> paint_pixels = state.tls.paint_pixels;
  const Span<float4> scene_linear_pixels = state.tls.scene_linear_pixels;
  BLI_assert(paint_pixels.size() == scene_linear_pixels.size());

  const int y = int(pixel_row.start_image_coordinate.y);
  const int block_y = y / block_size;
  const int row_in_block = y - block_y * block_size;
  const int x_start = int(pixel_row.start_image_coordinate.x) + int(range.start());

  /* A range is one contiguous run along a row, so it spans few blocks and each is looked up once
   * rather than per texel - #block_ensure takes a lock. */
  int i = 0;
  while (i < paint_pixels.size()) {
    const int x = x_start + i;
    const int block_x = x / block_size;
    const int column_in_block = x - block_x * block_size;
    const int run = math::min(int(paint_pixels.size()) - i, block_size - column_in_block);
    MaterialStrokeAccum::Block &block = state.accum->block_ensure(
        state.accum_buffer, block_x, block_y);

    const int texel_start = row_in_block * block_size + column_in_block;
    if (block.mix_alpha) {
      /* Scalar mode: erase paints one constant color per target, so the coverage color is that
       * color times the alpha. Only the alpha is stored; ERASE_ALPHA reads nothing else and a
       * mask-fill Mix gets its color rebuilt from the fill. */
      const bool need_color = state.blend_mode != IMB_BLEND_ERASE_ALPHA && state.erase_color;
      const float4 fill = need_color ? *state.erase_color : float4(0.0f);
      const float fill_alpha_inv = fill.w > 0.0f ? 1.0f / fill.w : 0.0f;
      for (const int offset_i : IndexRange(run)) {
        const int texel = texel_start + offset_i;
        const int pixel_i = i + offset_i;
        if (!block.orig_valid[texel]) {
          block.orig[texel] = scene_linear_pixels[pixel_i];
          block.orig_valid[texel] = true;
        }
        /* Same alpha recurrence as #blend_color_mix_float. */
        float &alpha = block.mix_alpha[texel];
        const float paint_alpha = paint_pixels[pixel_i].w;
        if (paint_alpha != 0.0f) {
          alpha = (1.0f - paint_alpha) * alpha + paint_alpha;
        }
        float4 composite_mix(0.0f);
        if (need_color) {
          const float scale = alpha * fill_alpha_inv;
          composite_mix = float4(fill.x * scale, fill.y * scale, fill.z * scale, alpha);
        }
        else {
          composite_mix.w = alpha;
        }
        composite_mix = composite_mix * state.brush.alpha;
        paint_pixels[pixel_i] = material::composite_coverage(
            block.orig[texel], composite_mix, state.blend_mode);
      }
      i += run;
      continue;
    }

    for (const int offset_i : IndexRange(run)) {
      const int texel = texel_start + offset_i;
      const int pixel_i = i + offset_i;

      /* The image still holds the pre-stroke value the first time a texel is touched, because
       * every path reads a texel before writing it. */
      if (!block.orig_valid[texel]) {
        block.orig[texel] = scene_linear_pixels[pixel_i];
        block.orig_valid[texel] = true;
      }

      /* The accumulator stays unscaled so later dabs keep converging against the same value; the
       * Strength slider only caps how much of that coverage shows through the composite. */
      float4 &mix = block.mix[texel];
      blend_color_mix_float(mix, mix, paint_pixels[pixel_i]);
      const float4 composite_mix = mix * state.brush.alpha;
      paint_pixels[pixel_i] = material::composite_coverage(
          block.orig[texel], composite_mix, state.blend_mode);
    }
    i += run;
  }
}

/**
 * Whether Mix uses the single pre-multiplied "over" (#mix_paint_over_transparent_scene).
 *
 * Every material channel map is a layer that can be transparent. The double "over" raises a
 * partly covered texel's alpha even where the brush factor is zero, so each dab re-intensifies the
 * soft edges of every PBVH node it gathers and leaves straight cuts along node boundaries. For an
 * opaque scene both forms agree, so only the plain Image canvas keeps the stock form.
 * #PaintChannelRangeState::premul_storage is tied to the map's storage rather than to this
 * choice, so a straight colour map still never divides its low, byte-quantised alpha.
 */
static bool use_single_over(const PaintChannelRangeState &state)
{
  return state.material_blend || state.premul_storage;
}

/** Blend one prepared paint range for a channel. */
static void blend_paint_range(PaintChannelRangeState &state,
                              const PackedPixelRow &pixel_row,
                              const IndexRange range)
{
  PRF_scope_with_name("pbr_paint.blend", ProfileCategory::Editor);
  const PaintDabTimer dab_timer(PAINT_DAB_TIMER_BLEND, range.size());
  if (state.accum != nullptr) {
    accumulate_material_range(state, pixel_row, range);
    return;
  }
  blend_colors(state.tls.paint_pixels,
               state.tls.scene_linear_pixels,
               state.brush,
               state.blend_mode,
               !state.float_buffer.is_empty(),
               state.material_blend,
               use_single_over(state),
               state.float_buffer.is_empty() && !state.premul_storage);
}

/** Write one blended paint range to a channel image. */
static void write_paint_range(PaintChannelRangeState &state,
                              const PackedPixelRow &pixel_row,
                              const IndexRange range)
{
  PRF_scope_with_name("pbr_paint.write", ProfileCategory::Editor);
  const PaintDabTimer dab_timer(PAINT_DAB_TIMER_WRITE, range.size());
  if (!state.float_buffer.is_empty()) {
    write_image_pixels(state.tls.paint_pixels,
                       state.float_buffer,
                       state.processors,
                       pixel_row,
                       range,
                       state.image_width);
  }
  else {
    write_image_pixels(state.tls.paint_pixels,
                       state.byte_buffer,
                       state.processors,
                       pixel_row,
                       range,
                       state.image_width,
                       state.premul_storage);
  }
}

/**
 * One-pass dest write when the buffer is already in scene-linear (#is_noop) for MIX and
 * NORMAL_MIX. Same math as #read_paint_range + #blend_paint_range + #write_paint_range.
 */
static bool apply_noop_fused(PaintChannelRangeState &state,
                             const PackedPixelRow &pixel_row,
                             const IndexRange range)
{
  if (!state.processors.is_noop || state.accum != nullptr ||
      !ELEM(state.blend_mode, IMB_BLEND_MIX, IMB_BLEND_NORMAL_MIX))
  {
    return false;
  }
  PRF_scope_with_name("pbr_paint.fused_write", ProfileCategory::Editor);
  /* This one pass is the read, the blend and the write at once, so all three land in one bucket. */
  const PaintDabTimer dab_timer(PAINT_DAB_TIMER_FUSED_WRITE, range.size());
  MutableSpan<float4> paint_pixels = state.tls.paint_pixels;
  BLI_assert(paint_pixels.size() == range.size());
  const int start_offset = int(pixel_row.start_image_coordinate.y) * state.image_width +
                           int(pixel_row.start_image_coordinate.x) + range.start();
  const float brush_alpha = state.brush.alpha;
  const bool normal_mix = state.blend_mode == IMB_BLEND_NORMAL_MIX;
  const bool single_over = use_single_over(state);

  if (!state.float_buffer.is_empty()) {
    float4 *image = state.float_buffer.data() + start_offset;
    for (const int i : paint_pixels.index_range()) {
      const float4 scene = image[i];
      if (normal_mix) {
        mix_normal_over_scene(paint_pixels[i], scene, brush_alpha, true, false);
      }
      else if (single_over) {
        mix_paint_over_transparent_scene(paint_pixels[i], scene, brush_alpha);
      }
      else {
        mix_paint_over_scene(paint_pixels[i], scene, brush_alpha);
      }
      image[i] = paint_pixels[i];
    }
    return true;
  }
  if (!state.byte_buffer.is_empty()) {
    uchar4 *image = state.byte_buffer.data() + start_offset;
    for (const int i : paint_pixels.index_range()) {
      float4 scene;
      rgba_uchar_to_float(scene, image[i]);
      if (!state.premul_storage) {
        /* Straight byte storage, pre-multiplied blend: see #straight_to_premul_pixels. */
        straight_to_premul_v4(scene);
      }
      if (normal_mix) {
        mix_normal_over_scene(paint_pixels[i], scene, brush_alpha, false, !state.premul_storage);
      }
      else if (single_over) {
        mix_paint_over_transparent_scene(paint_pixels[i], scene, brush_alpha);
      }
      else {
        mix_paint_over_scene(paint_pixels[i], scene, brush_alpha);
      }
      if (!state.premul_storage) {
        premul_to_straight_v4(paint_pixels[i]);
      }
      rgba_float_to_uchar(image[i], paint_pixels[i]);
    }
    return true;
  }
  return false;
}

/**
 * Run the destination part of one prepared paint range.
 *
 * TODO(perf): measured on 4K maps, the data channels (Non-Color) already take the fused
 * #apply_noop_fused path at ~18 ns per texel, so they are not an open item. The cost left here is
 * Base Color (8-bit sRGB): read + blend + write is ~45-65 ns per texel, almost all of it the OCIO
 * processor plus the straight/premultiplied conversion. Ideas, none done:
 * - A table-driven sRGB <-> linear path for 8-bit maps in place of the generic processor.
 * - Run the color management over several rows at once; the processor call has a fixed cost that a
 *   100-200 texel row amortizes poorly.
 * - Merging the dabs of a mouse event into one write is not worth it: an event holds ~1.5 dabs.
 */
static void apply_prepared_paint_range(PaintChannelRangeState &state,
                                       const PackedPixelRow &pixel_row,
                                       const IndexRange range)
{
  if (apply_noop_fused(state, pixel_row, range)) {
    return;
  }

  read_paint_range(state, pixel_row, range);
#ifdef DEBUG_PIXEL_NODES
  apply_debug_color(state.tls.scene_linear_pixels, pixel_row);
#endif
  blend_paint_range(state, pixel_row, range);
  write_paint_range(state, pixel_row, range);
}

static float4 paint_brush_color(const ImagePaintTarget &target,
                               const Sculpt &sd,
                               const Brush &brush,
                               const ed::sculpt_paint::StrokeCache &cache,
                               const float4 &brush_color_default)
{
  if (target.is_mask_target) {
    /* A mask map is opaque grey: the stroke paints the value the brush's mask source selects.
     * A fixed white would change nothing on a white Multiply map. Erase reads the same value
     * pair, so the two chosen mask values (with swap) also drive what it writes. */
    BLI_assert(brush.material_paint != nullptr);
    const float grey = BKE_paint_material_mask_value_get(
        *brush.material_paint, sd.paint, brush, cache.material_invert);
    return float4(grey, grey, grey, 1.0f);
  }
  if (target.is_color_channel) {
    return float4(BKE_paint_material_channel_stroke_color_get(*brush.material_paint,
                                                             sd.paint,
                                                             brush,
                                                             target.channel,
                                                             cache.material_invert,
                                                             cache.initial_hsv_jitter,
                                                             cache.stroke_distance,
                                                             cache.pressure),
                  1.0f);
  }
  if (target.is_normal_channel) {
    float3 tangent(0.0f, 0.0f, 1.0f);
    if (!cache.material_invert && target.color_override) {
      tangent = float3((*target.color_override)[0] * 2.0f - 1.0f,
                       (*target.color_override)[1] * 2.0f - 1.0f,
                       (*target.color_override)[2] * 2.0f - 1.0f);
    }
    float packed[3];
    BKE_pbr_normal_pack(tangent, false, packed);
    return float4(packed[0], packed[1], packed[2], 1.0f);
  }
  if (target.color_override) {
    if (cache.material_invert) {
      const float value = BKE_paint_material_channel_default_value(target.channel);
      return float4(value, value, value, 1.0f);
    }
    return *target.color_override;
  }
  return brush_color_default;
}

static Bounds<int2> merge_bounds(const Bounds<int2> &a, const Bounds<int2> &b)
{
  return bounds::merge(a, b);
}

static Bounds<int2> negative_bounds()
{
  return {int2(std::numeric_limits<int>::max()), int2(std::numeric_limits<int>::lowest())};
}

/**
 * Blend mode for one target. Erase clears coverage on every target (channels, Normal, Alpha and
 * masks alike), so none of them needs a per-channel fallback; the accumulator and
 * #material::composite_coverage already treat #IMB_BLEND_ERASE_ALPHA in pre-multiplied space.
 */
static IMB_BlendMode resolve_target_blend_mode(const ImagePaintTarget &target,
                                               const Brush &brush,
                                               const ed::sculpt_paint::StrokeCache &cache)
{
  if (!target.is_material_channel) {
    return IMB_BlendMode(brush.blend);
  }
  BLI_assert(brush.material_paint != nullptr);
  if (cache.material_erase) {
    if (target.is_mask_target && target.mask_erase_fill) {
      /* Clearing alpha would show the mask stack's base (reveal) over a Black Mask. */
      return IMB_BLEND_MIX;
    }
    return IMB_BLEND_ERASE_ALPHA;
  }
  return IMB_BlendMode(BKE_paint_material_channel_blend_mode(
      *brush.material_paint, target.channel, cache.material_invert));
}

/** Per-face material filter for Mode=Material image painting (active slot only). */
struct MaterialPaintFilter {
  bool use_filter = false;
  int active_material_index = 0;
  std::optional<int> face_material_single;
  Span<int> face_materials;
  Span<int> corner_tri_faces;

  static MaterialPaintFilter from_object(Object &object, const bool material_canvas_mode)
  {
    MaterialPaintFilter filter;
    if (!material_canvas_mode || object.totcol <= 1) {
      return filter;
    }

    const Mesh &mesh = *id_cast<const Mesh *>(object.data);
    filter.use_filter = true;
    filter.active_material_index = math::max(object.actcol - 1, 0);
    filter.corner_tri_faces = mesh.corner_tri_faces();

    const VArray<int> material_indices = *mesh.attributes().lookup_or_default<int>(
        "material_index", bke::AttrDomain::Face, 0);
    if (material_indices.is_single()) {
      filter.face_material_single = material_indices.get_internal_single();
    }
    else {
      filter.face_materials = material_indices.get_internal_span();
    }
    return filter;
  }

  bool uv_primitive_matches(const PixelNode &pixel_node, const int uv_primitive_index) const
  {
    if (!use_filter) {
      return true;
    }
    const int tri_index = pixel_node.uv_primitives.tri_indices[uv_primitive_index];
    const int face_i = corner_tri_faces[tri_index];
    const int face_material_index = face_material_single ? *face_material_single :
                                                           face_materials[face_i];
    return face_material_index == active_material_index;
  }

  /**
   * Whether any UV primitive of \a pixel_node belongs to the active material. Same face/material
   * selection as #uv_primitive_matches, so the node-level pre-test and the per-row filter cannot
   * drift apart when the selection rule changes.
   */
  bool node_has_matching_primitive(const PixelNode &pixel_node) const
  {
    if (!use_filter) {
      return true;
    }
    for (const int primitive_index : pixel_node.uv_primitives.tri_indices.index_range()) {
      if (uv_primitive_matches(pixel_node, primitive_index)) {
        return true;
      }
    }
    return false;
  }
};

/**
 * Per-face filter for the face selection masking (#Mesh.editflag & #ME_EDIT_PAINT_FACE_SEL):
 * image painting is restricted to the faces selected with `.select_poly`. Faces without the
 * attribute are treated as unselected, matching the projection texture paint's strict behavior.
 * The face selection comes from the per-stroke #FaceSelectionMask (no per-dab attribute lookup).
 */
struct FaceSelectionPaintFilter {
  bool use_filter = false;
  Span<int> corner_tri_faces;
  Span<bool> select_poly;

  static FaceSelectionPaintFilter from_object(Object &object)
  {
    FaceSelectionPaintFilter filter;
    const FaceSelectionMask &face_selection_mask = face_selection_mask_ensure(object);
    if (face_selection_mask.state != FaceSelectionState::Active) {
      /* Disabled or enabled-but-empty: no filtering at all. */
      return filter;
    }
    const Mesh &mesh = *id_cast<const Mesh *>(object.data);
    filter.use_filter = true;
    filter.corner_tri_faces = mesh.corner_tri_faces();
    /* Points into the stroke cache's #FaceSelectionMask, which outlives every dab. */
    filter.select_poly = face_selection_mask.select_poly;
    return filter;
  }

  bool uv_primitive_matches(const PixelNode &pixel_node, const int uv_primitive_index) const
  {
    if (!use_filter) {
      return true;
    }
    const int tri_index = pixel_node.uv_primitives.tri_indices[uv_primitive_index];
    const int face_i = corner_tri_faces[tri_index];
    return select_poly[face_i];
  }
};

/**
 * Per-tile cache of brush falloff/hardness/strength/texture factors for one pixel node.
 * These only depend on brush, stroke cache and geometry, never on which Material channel image
 * is being written, so they are computed once per dab and shared by every enabled channel
 * instead of being re-evaluated per channel.
 */
struct RowFactorCache {
  /* IndexMaskMemory is non-movable; heap-own it so RowFactorCache itself stays movable
   * (needed to live in a resizable Array without disturbing pointers the IndexMask holds
   * into it). */
  std::unique_ptr<IndexMaskMemory> memory = std::make_unique<IndexMaskMemory>();
  IndexMask valid_rows;
  Array<bool> row_changed;
  /** `[begin, end)` of each row this dab actually reaches, indexed like #row_changed. Only rows
   * with #row_changed set are meaningful; see #paint_row_brush_span. Also narrows the undo bounds
   * from a whole row to the part that was written. */
  Array<int2> row_span;
  /** Indexed like #UDIMTilePixels::pixel_rows; only entries in #valid_rows are populated. */
  Array<Array<float>> row_factors;
  /** #material::TexelSampleContext built once per texel, indexed like #row_factors. Only filled
   * when a channel has a source texture to sample; otherwise left empty so ordinary strokes pay
   * nothing. #apply_paint_channel is called once per enabled channel and each call used to rebuild
   * this (a view-projection matrix multiply, among other things) per pixel per channel; building
   * it once here and reusing it across every channel's call removes that per-channel repeat. */
  Array<Array<material::TexelSampleContext>> row_contexts;
  Bounds<int2> dirty_bounds = negative_bounds();
};

/* The most memory the row buffers kept between dabs may hold for one stroke. Past it a node's
 * buffers are dropped and the next dab allocates them again, which is the behavior without reuse.
 *
 * NOTE: the count covers the per-row arrays, once per row, when the row is first written. The outer
 * arrays (one small header per pixel row of the tile) and the contexts of a row that were allocated
 * after that first write are not in it, so the real footprint is somewhat larger. */
static constexpr int64_t row_buffers_budget_bytes = int64_t(256) * 1024 * 1024;

template<typename T> static void row_arrays_grow(Array<Array<T>> &arrays, const int num)
{
  if (arrays.size() >= num) {
    return;
  }
  Array<Array<T>> grown(num);
  for (const int i : arrays.index_range()) {
    grown[i] = std::move(arrays[i]);
  }
  arrays = std::move(grown);
}

/**
 * Hand the reusable row arrays of one tile to \a tile_cache.
 *
 * The factors of a row are only read inside the span the dab computed, but the arrays have always
 * been zero outside it, so what the previous dab wrote is cleared here and that stays true.
 */
static void row_buffers_acquire(PaintNodeRowBuffers &pool,
                                const int tile_i,
                                const int tile_row_num,
                                const bool needs_positions,
                                RowFactorCache &tile_cache)
{
  if (pool.tiles.size() <= tile_i) {
    pool.tiles.resize(tile_i + 1);
  }
  PaintTileRowBuffers &buffers = pool.tiles[tile_i];

  for (const int row_i : buffers.written_span.index_range()) {
    const int2 span = buffers.written_span[row_i];
    if (span.y > span.x && row_i < buffers.row_factors.size() &&
        span.y <= buffers.row_factors[row_i].size())
    {
      buffers.row_factors[row_i].as_mutable_span().slice(span.x, span.y - span.x).fill(0.0f);
    }
  }
  if (buffers.written_span.size() != tile_row_num) {
    buffers.written_span = Array<int2>(tile_row_num, int2(0));
    buffers.counted = Array<bool>(tile_row_num, false);
  }
  else {
    buffers.written_span.fill(int2(0));
  }

  row_arrays_grow(buffers.row_factors, tile_row_num);
  tile_cache.row_factors = std::move(buffers.row_factors);
  if (needs_positions) {
    row_arrays_grow(buffers.row_contexts, tile_row_num);
    tile_cache.row_contexts = std::move(buffers.row_contexts);
  }
}

/**
 * Take the row arrays back from \a tile_caches once every channel pass of the dab is done, and drop
 * them again when the stroke holds too much.
 */
static void row_buffers_release(PaintNodeRowBuffers &pool,
                                Array<RowFactorCache> &tile_caches,
                                int64_t &total_bytes)
{
  const PaintDabTimer release_timer(PAINT_DAB_TIMER_ROW_SETUP_ARRAYS);
  int64_t added = 0;
  for (const int tile_i : tile_caches.index_range()) {
    if (tile_i >= pool.tiles.size()) {
      break;
    }
    RowFactorCache &tile_cache = tile_caches[tile_i];
    PaintTileRowBuffers &buffers = pool.tiles[tile_i];
    if (!tile_cache.row_factors.is_empty()) {
      buffers.row_factors = std::move(tile_cache.row_factors);
    }
    if (!tile_cache.row_contexts.is_empty()) {
      buffers.row_contexts = std::move(tile_cache.row_contexts);
    }

    /* Only rows that got a non-empty span were written into; the rest still hold zeros. A row's
     * arrays keep their size for the rest of the stroke, so each one is counted once, when it is
     * first written: walking every array of the tile on every dab cost more than reuse saves. */
    const int row_num = int(std::min(buffers.written_span.size(), tile_cache.row_span.size()));
    for (const int row_i : IndexRange(row_num)) {
      const int2 span = tile_cache.row_span[row_i];
      if (span.y <= span.x) {
        continue;
      }
      buffers.written_span[row_i] = span;
      if (buffers.counted[row_i]) {
        continue;
      }
      buffers.counted[row_i] = true;
      if (row_i < buffers.row_factors.size()) {
        added += int64_t(buffers.row_factors[row_i].size()) * int64_t(sizeof(float));
      }
      if (row_i < buffers.row_contexts.size()) {
        added += int64_t(buffers.row_contexts[row_i].size()) *
                 int64_t(sizeof(material::TexelSampleContext));
      }
    }
  }
  pool.bytes += added;
  total_bytes += added;
  if (total_bytes > row_buffers_budget_bytes) {
    total_bytes -= pool.bytes;
    pool = PaintNodeRowBuffers();
  }
}

static Array<RowFactorCache> compute_paint_row_factors(
    SculptSession &ss,
    const PixelData &pbvh_data,
    const Span<float3> positions,
    const Brush &brush,
    const MaterialPaintFilter &material_filter,
    const FaceSelectionPaintFilter &face_selection_filter,
    const ed::sculpt_paint::material::ChannelSourceSampler *active_sampler,
    const std::optional<eMaterialPaintChannel> mask_coverage_channel,
    const ImageData &layout_image_data,
    const bool needs_baked_target_uv,
    const PaintLayersMaskSampler *mask_sampler,
    PixelNode &pixel_node,
    PaintNodeRowBuffers *row_buffers)
{
  PRF_scope_with_name("pbr_paint.row_factors", ProfileCategory::Editor);
  const PaintDabTimer dab_timer(PAINT_DAB_TIMER_ROW_FACTORS);
  const StrokeCache &cache = *ss.cache;
  /* The standard Texture Mask scales every dab's coverage. A PBR stroke has no sampler in some
   * cases (Erase reads no channel source), so it must be able to request the sample contexts on
   * its own. */
  const bool mask_texture_active = BKE_brush_material_mask_texture_active(brush);
  if (mask_texture_active && cache.mask_lut == nullptr) {
    /* Serial, before the row tasks start: the table itself is filled lazily by those tasks. */
    ss.cache->mask_lut = std::make_shared<bke::BrushMaskLut>();
  }
  /* Must mirror the sampler actually passed to #apply_paint_channel: computing this from
   * `cache.material_source_sampler` and `invert` again here could silently diverge from it. */
  const bool needs_positions = active_sampler != nullptr || mask_texture_active;

  std::optional<PaintDabTimer> setup_timer;
  setup_timer.emplace(PAINT_DAB_TIMER_ROW_SETUP);
  std::optional<PaintDabTimer> test_timer;
  test_timer.emplace(PAINT_DAB_TIMER_ROW_SETUP_TEST);
  BitVector<> brush_test = init_uv_primitives_brush_test(
      ss, pbvh_data.vert_tris, pixel_node.uv_primitives.tri_indices, positions);
  test_timer.reset();

  std::optional<PaintDabTimer> arrays_timer;
  arrays_timer.emplace(PAINT_DAB_TIMER_ROW_SETUP_ARRAYS);
  Array<RowFactorCache> tile_caches(pixel_node.tiles.size());
  arrays_timer.reset();

  for (const int tile_i : pixel_node.tiles.index_range()) {
    UDIMTilePixels &tile_data = pixel_node.tiles[tile_i];
    RowFactorCache &tile_cache = tile_caches[tile_i];

    std::optional<PaintDabTimer> rows_timer;
    rows_timer.emplace(PAINT_DAB_TIMER_ROW_SETUP_ROWS);
    tile_cache.valid_rows = IndexMask::from_predicate(
        tile_data.pixel_rows.index_range(), *tile_cache.memory, [&](const int i) {
          const PackedPixelRow &pixel_row = tile_data.pixel_rows[i];
          if (!brush_test[pixel_row.uv_primitive_index]) {
            return false;
          }
          return material_filter.uv_primitive_matches(pixel_node, pixel_row.uv_primitive_index) &&
                 face_selection_filter.uv_primitive_matches(pixel_node,
                                                            pixel_row.uv_primitive_index);
        });

    rows_timer.reset();

    arrays_timer.emplace(PAINT_DAB_TIMER_ROW_SETUP_ARRAYS);
    tile_cache.row_changed = Array<bool>(tile_cache.valid_rows.min_array_size(), false);
    tile_cache.row_span = Array<int2>(tile_cache.valid_rows.min_array_size(), int2(0));
    if (row_buffers != nullptr) {
      row_buffers_acquire(
          *row_buffers, tile_i, int(tile_data.pixel_rows.size()), needs_positions, tile_cache);
    }
    else {
      tile_cache.row_factors.reinitialize(tile_cache.valid_rows.min_array_size());
      if (needs_positions) {
        tile_cache.row_contexts.reinitialize(tile_cache.valid_rows.min_array_size());
      }
    }
    arrays_timer.reset();
  }
  setup_timer.reset();

  /*
   * TODO(perf): measured with `DEBUG_PAINT_DAB_TIMING` on a 4K map, a textured dab spends about
   * a third of this pass on building the per-texel sample contexts (the `row geometry` stage), the
   * rest on distance/hardness/strength and the serial setup. The brush test and the row arrays are
   * no longer an issue (the arrays are reused between dabs, see #PaintNodeRowBuffers). Ideas, none
   * done:
   * - `row_contexts` depends on the dab only through the stroke's view, plane offset and symmetry
   *   pass, so a context could be kept in the reused arrays and rebuilt only where the brush
   *   reaches texels it has not covered yet, keyed by those values. The gain is bounded by the
   *   context build, roughly a tenth of a dab, and it vanishes while symmetry alternates passes.
   * - The per-row masks (`valid_rows`) are per dab by construction, but the uv-primitive brush
   *   test (#init_uv_primitives_brush_test) could be done once per mouse event for the union of
   *   the event's dabs instead of once per dab. It measured at a few microseconds, so not worth it
   *   on its own.
   * - #paint_row_brush_span only trims the sphere falloff shape; the tube shape needs the projected
   *   distance instead (the current sphere bound is not a superset there), which would extend the
   *   same win to Projected brushes.
   */

  threading::EnumerableThreadSpecific<PaintLocalData> all_factor_tls;
  std::optional<PaintDabTimer> loop_timer;
  loop_timer.emplace(PAINT_DAB_TIMER_ROW_LOOP);
  for (const int tile_i : pixel_node.tiles.index_range()) {
    UDIMTilePixels &tile_data = pixel_node.tiles[tile_i];
    RowFactorCache &tile_cache = tile_caches[tile_i];

    tile_cache.valid_rows.foreach_index(
        [&](const int row_i) {
          const PackedPixelRow pixel_row = tile_data.pixel_rows[row_i];
          const int row_size = pixel_row.num_pixels;
          const ImBuf *layout_buffer = needs_baked_target_uv ?
                                          layout_image_data.buffers.lookup_default(
                                              tile_data.tile_number, nullptr) :
                                          nullptr;
          const float2 layout_size = layout_buffer != nullptr ?
                                          float2(float(layout_buffer->x), float(layout_buffer->y)) :
                                          float2(0.0f);

          std::optional<PaintDabTimer> span_timer;
          span_timer.emplace(PAINT_DAB_TIMER_ROW_SPAN);
          float3 row_first;
          float3 row_delta;
          paint_row_position_line(positions,
                                  pbvh_data.vert_tris,
                                  pixel_node.uv_primitives.tri_indices,
                                  pixel_node.uv_primitives.delta_barycentric_coords,
                                  pixel_row,
                                  row_first,
                                  row_delta);
          const IndexRange brush_span = paint_row_brush_span(
              ss, brush, row_first, row_delta, row_size);
          span_timer.reset();
          /* Exact span, not chunk-aligned: both the factor pass and the channel passes now iterate
           * `brush_span` itself (see #threading::parallel_for below), so nothing outside it is read
           * or written and the undo bounds can be that same span. */
          tile_cache.row_span[row_i] = int2(int(brush_span.start()),
                                            int(brush_span.one_after_last()));
          if (brush_span.is_empty()) {
            /* Nothing is left of this row: #row_changed stays false, and every consumer of the
             * row arrays is gated on it, so the arrays are not even allocated. */
            return;
          }

          /* Zeroed, not left uninitialized: only the span is computed, and "outside the span the
           * factor is zero" is the invariant every consumer of the row relies on. Holding it by
           * construction keeps a consumer that reads the whole row correct in release builds too. */
          Array<float> &row_factors = tile_cache.row_factors[row_i];
          {
            const PaintDabTimer alloc_timer(PAINT_DAB_TIMER_ROW_ALLOC, row_size);
            if (row_factors.size() != row_size) {
              row_factors = Array<float>(row_size, 0.0f);
            }
            if (needs_positions) {
              if (tile_cache.row_contexts[row_i].size() != row_size) {
                tile_cache.row_contexts[row_i].reinitialize(row_size);
              }
            }
          }

          threading::parallel_for(brush_span, 512, [&](const IndexRange range) {
            PaintLocalData &tls = all_factor_tls.local();

            {
              /* Where each texel sits and the sample context built from it. Timed on its own
               * (the `row geometry` stage) because it is the part of the pass that does not depend
               * on the dab; see the `TODO(perf)` above. */
              const PaintDabTimer row_geometry_timer(PAINT_DAB_TIMER_ROW_GEOMETRY, range.size());

              tls.pixel_positions.resize(range.size());
              calc_pixel_row_positions(positions,
                                       pbvh_data.vert_tris,
                                       pixel_node.uv_primitives.tri_indices,
                                       pixel_node.uv_primitives.delta_barycentric_coords,
                                       pixel_row,
                                       range,
                                       tls.pixel_positions);
              if (needs_positions) {
                /* Built once per texel here instead of once per channel in #apply_paint_channel;
                 * see #RowFactorCache::row_contexts. */
                MutableSpan<material::TexelSampleContext> contexts =
                    tile_cache.row_contexts[row_i].as_mutable_span().slice(range);
                for (const int i : range.index_range()) {
                  contexts[i] = material::sculpt_texel_sample_context(ss, tls.pixel_positions[i]);
                  if (layout_size.x > 0.0f && layout_size.y > 0.0f) {
                    const int texel_x = int(pixel_row.start_image_coordinate.x) +
                                        int(range.start()) + i;
                    const int texel_y = int(pixel_row.start_image_coordinate.y);
                    contexts[i].uv = float2((float(texel_x) + 0.5f) / layout_size.x,
                                            (float(texel_y) + 0.5f) / layout_size.y);
                  }
                }
              }
            }

            MutableSpan<float> factors = row_factors.as_mutable_span().slice(range);
            {
              const PaintDabTimer falloff_timer(PAINT_DAB_TIMER_ROW_FALLOFF, range.size());
              factors.fill(1.0f);

              tls.distances.resize(range.size());
              calc_brush_distances(
                  ss, tls.pixel_positions, eBrushFalloffShape(brush.falloff_shape), tls.distances);
              filter_distances_with_radius(cache.radius, tls.distances, factors);
              apply_hardness_to_distances(cache, tls.distances);

              calc_brush_strength_factors(cache, brush, tls.distances, factors);
              scale_factors(factors, cache.bstrength);
            }
            {
              const PaintDabTimer brush_texture_timer(PAINT_DAB_TIMER_ROW_BRUSH_TEXTURE,
                                                      range.size());
              calc_brush_texture_factors(ss, brush, tls.pixel_positions, factors);
            }

            /* The three mask sources below only cost anything when one of them is active, so the
             * timer is not even started otherwise (it would add an empty line to every report). */
            std::optional<PaintDabTimer> masks_timer;
            if (mask_texture_active || mask_sampler != nullptr || active_sampler != nullptr) {
              masks_timer.emplace(PAINT_DAB_TIMER_ROW_MASKS, range.size());
            }

            if (mask_texture_active) {
              /* A second, independent mask on top of the primary texture: its texels cut the
               * stroke's coverage, exactly like the stock Texture Mask in image painting. */
              const Span<material::TexelSampleContext> contexts =
                  tile_cache.row_contexts[row_i].as_span().slice(range);
              const int thread_id = BLI_task_parallel_thread_id(nullptr);
              /* Resolve the Mask correction once for this chunk: the texel loop must not rebuild
               * its prepared stack or look the spatial map up per element. */
              BrushMaskCorrectionSampler correction_sampler =
                  BKE_brush_mask_correction_active(brush) ?
                      BrushMaskCorrectionSampler::resolve(brush, brush.mask_mtex, ss.tex_pool()) :
                      BrushMaskCorrectionSampler();
              const BrushMaskCorrectionSampler *correction_sampler_ptr =
                  correction_sampler.enabled() ? &correction_sampler : nullptr;
              for (const int i : range.index_range()) {
                if (factors[i] == 0.0f) {
                  continue;
                }
                /* The Image 2D engine's sampler: one Mask placement has to read the same in both
                 * editors, so neither path may roll its own texel math. */
                factors[i] *= material::paint_mask_texture_coverage(
                    brush,
                    cache.paint,
                    contexts[i].point,
                    math::transform_point(cache.brush_local_mat, contexts[i].symm_point),
                    contexts[i].view_point_2d,
                    thread_id,
                    ss.tex_pool(),
                    cache.mask_lut.get(),
                    correction_sampler_ptr);
              }
            }

            /* The active row's own mask clips the stroke the way it clips the row in the render:
             * a texel the mask hides keeps a zero factor and is never written. */
            if (mask_sampler != nullptr) {
              const int row_x = int(pixel_row.start_image_coordinate.x) + int(range.start());
              const int row_y = int(pixel_row.start_image_coordinate.y);
              for (const int i : range.index_range()) {
                factors[i] *= mask_sampler->sample(tile_data.tile_number, row_x + i, row_y);
              }
            }

            if (mask_coverage_channel && active_sampler != nullptr) {
              /* A Mask source texture is the stroke's coverage, not its value: the value written
               * stays the brush's, so black texels leave the mask as it was instead of
               * overwriting it. The sampler resolves the Mask Source's invert and its precomputed
               * coverage once per stroke, so this loop only samples. */
              const Span<material::TexelSampleContext> contexts =
                  tile_cache.row_contexts[row_i].as_span().slice(range);
              const int thread_id = BLI_task_parallel_thread_id(nullptr);
              for (const int i : range.index_range()) {
                factors[i] *= active_sampler->mask_coverage(
                    *mask_coverage_channel, contexts[i], thread_id);
              }
            }
            else if (active_sampler != nullptr) {
              /* A Layer source is transparent where its layer has no content; those texels hold
               * black, so they must not be painted. Computed once here for every channel pass. */
              const Span<material::TexelSampleContext> contexts =
                  tile_cache.row_contexts[row_i].as_span().slice(range);
              const int thread_id = BLI_task_parallel_thread_id(nullptr);
              tls.source_coverage.resize(range.size());
              if (active_sampler->gather_source_coverage(
                      contexts, factors, thread_id, tls.source_coverage))
              {
                for (const int i : range.index_range()) {
                  factors[i] *= tls.source_coverage[i];
                }
              }
            }

          });

          /* Only the span can hold a non-zero factor; scanning the zeroed rest is wasted work. */
          if (std::ranges::all_of(row_factors.as_span().slice(brush_span),
                                  [](const float factor) { return factor == 0.0f; }))
          {
            return;
          }
          tile_cache.row_changed[row_i] = true;
        },
        exec_mode::grain_size(2));

    /* Merged after the parallel loop: merging from the row tasks raced, and the bounds now also
     * decide which undo tiles #push_undo_bounds saves, where a lost row would lose undo data. */
    tile_cache.valid_rows.foreach_index([&](const int row_i) {
      if (!tile_cache.row_changed[row_i]) {
        return;
      }
      const PackedPixelRow &pixel_row = tile_data.pixel_rows[row_i];
      /* Only the part of the row the dab reached: a whole-row bound would capture undo tiles the
       * stroke never writes, and a row can be far wider than the brush. */
      const int2 span = tile_cache.row_span[row_i];
      const int2 start(int(pixel_row.start_image_coordinate.x) + span.x,
                       int(pixel_row.start_image_coordinate.y));
      const int2 end(int(pixel_row.start_image_coordinate.x) + span.y + 1,
                     int(pixel_row.start_image_coordinate.y));
      tile_cache.dirty_bounds = bounds::merge(tile_cache.dirty_bounds, Bounds<int2>(start, end));
    });
  }
  loop_timer.reset();

  return tile_caches;
}

/**
 * Whether the image's runtime selection mask constrains painting. A canvas borrowed by a floating
 * selection session paints unmasked (its lifted holes are being edited elsewhere).
 */
static bool image_paint_selection_mask_active(const Image *image)
{
  return image != nullptr && image->runtime != nullptr &&
         image->runtime->paint_selection_borrowed_by == nullptr &&
         BKE_image_paint_selection_is_active(image);
}

/** Apply cached brush factors to one Material paint channel's image (read/blend/write only). */
static void apply_paint_channel(ImageData &image_data,
                                const Brush &brush,
                                const float4 &brush_color,
                                const IMB_BlendMode blend_mode,
                                const bool material_blend,
                                MaterialStrokeAccum *stroke_accum,
                                PixelNode &pixel_node,
                                Span<RowFactorCache> tile_caches,
                                const material::ChannelSourceSampler *sampler,
                                const eMaterialPaintChannel channel,
                                const bool is_color_channel,
                                const bool is_normal_channel,
                                const float3 &color_jitter,
                                const float3 &view_right,
                                const float3 & /*view_up*/,
                                const ARegion *region,
                                const float4x4 &projection_mat)
{
  PRF_scope(ProfileCategory::Editor);


#ifdef DEBUG_PIXEL_NODES
  float4 debug_color;
  uint hash = BLI_hash_int(POINTER_AS_UINT(&pixel_node));

  debug_color[0] = float(hash & 255) / 255.0f;
  debug_color[1] = float((hash >> 8) & 255) / 255.0f;
  debug_color[2] = float((hash >> 16) & 255) / 255.0f;
  debug_color[3] = 1.0f;
#endif

  bool pixels_updated = false;
  /* Selection-mask state of this target's image, hoisted per channel pass: lazily built and
   * mutex-guarded inside BKE, safe to sample per pixel from the parallel loops below. A canvas
   * borrowed by a floating selection session paints unmasked (its lifted holes are being edited
   * elsewhere). */
  const bool selection_mask_active = image_paint_selection_mask_active(image_data.image);
  threading::EnumerableThreadSpecific<PaintLocalData> all_tls;
  for (const int tile_i : pixel_node.tiles.index_range()) {
    UDIMTilePixels &tile_data = pixel_node.tiles[tile_i];
    const RowFactorCache &tile_cache = tile_caches[tile_i];

    /* A tile the row is hidden on for this object takes no paint (object mask). */
    if (image_data.object_masked ||
        BKE_paint_layer_object_mask_tile_excluded(image_data.excluded_tiles, tile_data.tile_number))
    {
      continue;
    }

    ImBuf *image_buffer = image_data.buffers.lookup_default(tile_data.tile_number, nullptr);
    if (image_buffer == nullptr) {
      continue;
    }

    MutableSpan<float4> float_buffer;
    MutableSpan<uchar4> byte_buffer;

    if (image_buffer->float_data()) {
      BLI_assert(ELEM(image_buffer->channels, 0, 4));
      float_buffer = MutableSpan(reinterpret_cast<float4 *>(image_buffer->float_data_for_write()),
                                 image_buffer->x * image_buffer->y);
    }
    else {
      byte_buffer = MutableSpan(reinterpret_cast<uchar4 *>(image_buffer->byte_data_for_write()),
                                image_buffer->x * image_buffer->y);
    }

    const TileColorspaceProcessor *processors = image_data.processors.lookup_ptr(
        tile_data.tile_number);
    if (processors == nullptr) {
      /* #fetch_image_buffers adds a processor for every buffer it acquires, so this only guards
       * against a buffer that arrived by some other route. */
      continue;
    }

    /* Resolve the per-tile selection weights here, in the sequential tile pass, so the parallel
     * pixel loop below reads them without touching the BKE mask mutex. */
    bool apply_selection = false;
    ImagePaintSelectionTileSampler selection_sampler;
    if (selection_mask_active) {
      selection_sampler = BKE_image_paint_selection_tile_sampler_get(image_data.image,
                                                                     tile_data.tile_number);
      apply_selection = !selection_sampler.is_unrestricted();
    }
    threading::EnumerableThreadSpecific<Bounds<int2>> selection_dirty_bounds_tls(
        []() { return negative_bounds(); });

      tile_cache.valid_rows.foreach_index(
        [&](const int row_i) {
          if (!tile_cache.row_changed[row_i]) {
            return;
          }
          const PackedPixelRow pixel_row = tile_data.pixel_rows[row_i];
          const int row_size = pixel_row.num_pixels;

          /* Resolve the selection weights once per row, so a row fully outside the selection is
           * dropped before its tangent basis and the parallel dispatch below are set up. */
          Array<float> row_selection_weights;
          if (apply_selection) {
            row_selection_weights.reinitialize(row_size);
            if (!selection_sampler.sample_row(int(pixel_row.start_image_coordinate.x),
                                              int(pixel_row.start_image_coordinate.y),
                                              row_selection_weights.as_mutable_span()))
            {
              return;
            }
            const Span<float> weights = row_selection_weights.as_span();
            int first = 0;
            while (weights[first] == 0.0f) {
              first++;
            }
            int last = row_size - 1;
            while (weights[last] == 0.0f) {
              last--;
            }
            /* Same end convention as #compute_paint_row_factors. */
            const int2 start(int(pixel_row.start_image_coordinate.x) + first,
                             int(pixel_row.start_image_coordinate.y));
            const int2 end(int(pixel_row.start_image_coordinate.x) + last + 2, start.y);
            selection_dirty_bounds_tls.local() = bounds::merge(
                selection_dirty_bounds_tls.local(), Bounds<int2>(start, end));
          }

          const Span<float> row_factors = tile_cache.row_factors[row_i];
          const Span<material::TexelSampleContext> row_contexts =
              sampler != nullptr ? tile_cache.row_contexts[row_i].as_span() :
                                   Span<material::TexelSampleContext>();
          /* Destination tangent basis `T_m` (flat per-triangle, from the UV parametrization) and
           * its handedness; `B_m = bitangent_sign * cross(N_m, T_m)`, `N_m` interpolated below
           * per pixel. Together these express a world/object-space Normal-channel sample in this
           * surface's own tangent space instead of writing it out unchanged. */
          const float3 tri_tangent =
              is_normal_channel && sampler != nullptr ?
                  pixel_node.uv_primitives.tangents[pixel_row.uv_primitive_index] :
                  float3(1.0f, 0.0f, 0.0f);
          const int tri_position_start = pixel_row.uv_primitive_index * 3;
          const Span<float3> tri_positions =
              pixel_node.uv_primitives.triangle_positions.as_span().slice(tri_position_start, 3);
          const float tri_bitangent_sign =
              is_normal_channel && sampler != nullptr ?
                  pixel_node.uv_primitives.bitangent_signs[pixel_row.uv_primitive_index] :
                  1.0f;

          /* Screen and mesh tangent bases are constant on the UV primitive. Computing them once
           * per row (P5) avoids three view-projections and the TBN rebuild on every texel. */
          float3 n_m(0.0f, 0.0f, 1.0f);
          float3 t_screen(1.0f, 0.0f, 0.0f);
          float3 b_screen(0.0f, 1.0f, 0.0f);
          float3 t_m(1.0f, 0.0f, 0.0f);
          float3 b_m(0.0f, 1.0f, 0.0f);
          if (is_normal_channel && sampler != nullptr) {
            material::build_normal_write_basis(tri_tangent,
                                               tri_bitangent_sign,
                                               tri_positions,
                                               view_right,
                                               region,
                                               projection_mat,
                                               t_screen,
                                               b_screen,
                                               n_m,
                                               t_m,
                                               b_m);
          }

          /* Same span the factor pass filled: outside it every factor is zero, so processing it
           * would only rewrite texels with their own value. */
          const int2 row_span_raw = tile_cache.row_span[row_i];
          const IndexRange row_brush_span(row_span_raw.x, row_span_raw.y - row_span_raw.x);

          threading::parallel_for(row_brush_span, 512, [&](const IndexRange range) {
            /* The row-factor cache feeds every channel pass of this application, so it stays
             * read-only: the selection-mask weighting below goes into a chunk-local copy. */
            const Span<float> cached_factors = row_factors.slice(range);
            /* Chunk may still be all-zero even though the row has some nonzero factor
             * elsewhere; skip it exactly like the un-cached path used to. */
            if (std::ranges::all_of(cached_factors,
                                    [](const float factor) { return factor == 0.0f; }))
            {
              return;
            }

            PaintLocalData &tls = all_tls.local();

            /* Selection mask: a stroke only paints where the canvas's runtime selection mask
             * allows it (the same per-texel weight the 2D painter and the shape composite use;
             * see paint_image_2d.cc). Skipped while a floating selection session borrows the
             * canvas, so the lifted holes do not fight the stroke. The weight is folded into a
             * chunk-local buffer, leaving the shared row-factor cache read-only. A chunk fully
             * outside the selection is dropped here, before the costly source sampling and the
             * pixel read/blend/write. */
            Span<float> factors = cached_factors;
            if (apply_selection) {
              const Span<float> chunk_weights = row_selection_weights.as_span().slice(range);
              if (std::ranges::all_of(chunk_weights,
                                      [](const float weight) { return weight == 0.0f; }))
              {
                return;
              }
              tls.selection_factors.resize(cached_factors.size());
              for (const int i : range.index_range()) {
                tls.selection_factors[i] = cached_factors[i] * chunk_weights[i];
              }
              factors = tls.selection_factors.as_span();
            }

            if (sampler != nullptr) {
              /* A source texture replaces the channel's fixed value; the cached brush factor
               * still carries falloff, so the stroke shape is unchanged. */
              BLI_assert(!row_contexts.is_empty());
              const Span<material::TexelSampleContext> contexts = row_contexts.slice(range);
              const int thread_id = BLI_task_parallel_thread_id(nullptr);

              /* Sample the whole chunk inside the sampler so mapping (Area/View/…) is
               * resolved once, instead of a per-texel #color / #scalar call from this TU. */
              const bool batch_decode_color = is_color_channel && !is_normal_channel &&
                                              sampler->needs_linear_conversion(channel);
              if (!is_normal_channel) {
                if (is_color_channel) {
                  tls.sampled_colors.resize(range.size());
                  sampler->gather_colors(channel,
                                         contexts,
                                         factors,
                                         thread_id,
                                         !batch_decode_color,
                                         tls.sampled_colors);
                  if (batch_decode_color) {
                    material::ChannelSourceSampler::decode_linear_batch(
                        tls.sampled_colors, sampler->colorspace(channel));
                    sampler->apply_correction_batch(tls.sampled_colors, channel);
                  }
                  /* Randomize Color: a source-driven stroke paints the sampled texels, so the
                   * dab's transform applies to them - Base Color only, the same scoping as the
                   * channel-value path. The transform is color-independent, so the whole chunk
                   * shifts uniformly. */
                  if (channel == PAINT_MATERIAL_CHANNEL_BASE_COLOR) {
                    BKE_paint_stroke_color_jitter_apply(color_jitter,
                                                        tls.sampled_colors.as_mutable_span());
                  }
                }
                else {
                  tls.sampled_scalars.resize(range.size());
                  sampler->gather_scalars(
                      channel, contexts, factors, thread_id, tls.sampled_scalars);
                  tls.sampled_colors.resize(range.size());
                  for (const int i : range.index_range()) {
                    tls.sampled_colors[i] = float3(tls.sampled_scalars[i]);
                  }
                }
              }
              else {
                tls.sampled_colors.resize(range.size());
                sampler->gather_tangent_normals_packed(channel,
                                                       contexts,
                                                       factors,
                                                       thread_id,
                                                       t_screen,
                                                       b_screen,
                                                       n_m,
                                                       t_m,
                                                       b_m,
                                                       tls.sampled_colors);
              }
              prepare_sampled_paint_range(tls, factors, tls.sampled_colors, blend_mode);
            }
            else {
              prepare_paint_range(tls, factors, brush_color, blend_mode);
            }

            PaintChannelRangeState range_state{tls,
                                               float_buffer,
                                               byte_buffer,
                                               *processors,
                                               image_buffer->x,
                                               brush,
                                               blend_mode,
                                               material_blend,
                                               stroke_accum,
                                               image_buffer,
                                               image_data.image != nullptr &&
                                                   image_data.image->alpha_mode ==
                                                       IMA_ALPHA_PREMUL};
            apply_prepared_paint_range(range_state, pixel_row, range);
          });
        },
        exec_mode::grain_size(2));

    Bounds<int2> selection_dirty_bounds = negative_bounds();
    for (const Bounds<int2> &local_bounds : selection_dirty_bounds_tls) {
      selection_dirty_bounds = bounds::merge(selection_dirty_bounds, local_bounds);
    }

    /* The cached bounds ignore the selection mask; with one active, only the rows and spans that
     * actually received weight are dirty, which keeps the partial update and GPU upload small. */
    const Bounds<int2> dirty_bounds = apply_selection ? selection_dirty_bounds :
                                                        tile_cache.dirty_bounds;
    if (!dirty_bounds.is_empty()) {
      tile_data.mark_dirty(dirty_bounds);
    }

    if (tile_data.flags.dirty) {
      BKE_image_mark_dirty(image_data.image, image_buffer);
    }
    pixels_updated |= tile_data.flags.dirty;
  }

  pixel_node.flags.dirty |= pixels_updated;
}

/** Apply N compatible non-Normal channels in one shared row/range traversal. */
struct PaintChannelWriteDest {
  ImageData *image_data = nullptr;
  eMaterialPaintChannel channel = PAINT_MATERIAL_CHANNEL_METALLIC;
  float4 brush_color = float4(0.0f);
  IMB_BlendMode blend_mode = IMB_BLEND_MIX;
  bool is_color_channel = false;
  bool is_material_channel = false;
  /** See #PaintChannelRangeState::accum. */
  MaterialStrokeAccum *accum = nullptr;
};

struct GroupLocalData {
  Vector<PaintLocalData> channels;
};

static void prepare_channel_samples(PaintLocalData &tls,
                                    const material::ChannelSourceSampler *sampler,
                                    const eMaterialPaintChannel channel,
                                    const bool is_color_channel,
                                    const Span<material::TexelSampleContext> contexts,
                                    const Span<float> factors,
                                    const IMB_BlendMode blend_mode,
                                    const float4 &brush_color,
                                    const float3 &color_jitter,
                                    const int thread_id)
{
  if (sampler == nullptr || !sampler->has_usable_source(channel)) {
    prepare_paint_range(tls, factors, brush_color, blend_mode);
    return;
  }
  if (is_color_channel && sampler->needs_linear_conversion(channel)) {
    tls.raw_source_colors.resize(contexts.size());
    sampler->gather_colors(channel, contexts, factors, thread_id, false, tls.raw_source_colors);
    material::ChannelSourceSampler::decode_linear_batch(tls.raw_source_colors,
                                                        sampler->colorspace(channel));
    sampler->apply_correction_batch(tls.raw_source_colors, channel);
    /* Randomize Color on the sampled texels - Base Color only, see the matching gate in
     * #apply_paint_channel. */
    if (channel == PAINT_MATERIAL_CHANNEL_BASE_COLOR) {
      BKE_paint_stroke_color_jitter_apply(color_jitter, tls.raw_source_colors.as_mutable_span());
    }
    prepare_sampled_paint_range(tls, factors, tls.raw_source_colors, blend_mode);
    return;
  }
  if (is_color_channel) {
    tls.sampled_colors.resize(contexts.size());
    sampler->gather_colors(channel, contexts, factors, thread_id, true, tls.sampled_colors);
    if (channel == PAINT_MATERIAL_CHANNEL_BASE_COLOR) {
      BKE_paint_stroke_color_jitter_apply(color_jitter, tls.sampled_colors.as_mutable_span());
    }
    prepare_sampled_paint_range(tls, factors, tls.sampled_colors, blend_mode);
    return;
  }
  tls.sampled_scalars.resize(contexts.size());
  sampler->gather_scalars(channel, contexts, factors, thread_id, tls.sampled_scalars);
  tls.sampled_colors.resize(contexts.size());
  for (const int i : contexts.index_range()) {
    tls.sampled_colors[i] = material::scalar_as_color(tls.sampled_scalars[i]);
  }
  prepare_sampled_paint_range(tls, factors, tls.sampled_colors, blend_mode);
}

static bool apply_paint_channel_group(Span<PaintChannelWriteDest> dests,
                                      const Brush &brush,
                                      PixelNode &pixel_node,
                                      Span<RowFactorCache> tile_caches,
                                      const material::ChannelSourceSampler *sampler,
                                      const float3 &color_jitter)
{
  const int dest_num = dests.size();
  if (dest_num < 2 || pixel_node.tiles.is_empty() ||
      tile_caches.size() != pixel_node.tiles.size())
  {
    return false;
  }

  const int tile_num = pixel_node.tiles.size();
  Array<ImBuf *> buffers(dest_num * tile_num, nullptr);
  Array<const TileColorspaceProcessor *> processors(dest_num * tile_num, nullptr);

  for (const int tile_i : pixel_node.tiles.index_range()) {
    const UDIMTilePixels &tile = pixel_node.tiles[tile_i];
    const RowFactorCache &tile_cache = tile_caches[tile_i];
    const int cache_row_num = tile_cache.valid_rows.min_array_size();
    if (tile_cache.row_factors.size() < cache_row_num ||
        tile_cache.row_changed.size() != cache_row_num)
    {
      return false;
    }
    if (sampler != nullptr && tile_cache.row_contexts.size() < cache_row_num) {
      return false;
    }
    for (const int dest_i : dests.index_range()) {
      ImBuf *buffer = dests[dest_i].image_data->buffers.lookup_default(tile.tile_number, nullptr);
      const TileColorspaceProcessor *tile_processors =
          dests[dest_i].image_data->processors.lookup_ptr(tile.tile_number);
      if (buffer == nullptr) {
        return false;
      }
      if (tile_processors == nullptr) {
        return false;
      }
      const int slot = tile_i * dest_num + dest_i;
      buffers[slot] = buffer;
      processors[slot] = tile_processors;
    }
    /* Aliased destinations would decode a shared buffer twice. Different resolutions would
     * address the shared pixel encoding through the wrong coordinates. */
    ImBuf *first_buffer = buffers[tile_i * dest_num];
    for (int dest_i = 1; dest_i < dest_num; dest_i++) {
      ImBuf *other = buffers[tile_i * dest_num + dest_i];
      if (other == first_buffer || other->x != first_buffer->x || other->y != first_buffer->y) {
        return false;
      }
    }
  }

  Array<bool> dest_pixels_updated(dest_num, false);
  threading::EnumerableThreadSpecific<GroupLocalData> all_tls;
  for (const int tile_i : pixel_node.tiles.index_range()) {
    UDIMTilePixels &tile = pixel_node.tiles[tile_i];
    const RowFactorCache &tile_cache = tile_caches[tile_i];
    std::atomic<bool> tile_updated{false};

    /* All destinations of a group belong to one row, so they share the hidden tiles. */
    if (dests[0].image_data->object_masked ||
        BKE_paint_layer_object_mask_tile_excluded(dests[0].image_data->excluded_tiles,
                                                  tile.tile_number))
    {
      continue;
    }

    Array<MutableSpan<float4>> tile_float_buffers(dest_num);
    Array<MutableSpan<uchar4>> tile_byte_buffers(dest_num);
    for (const int dest_i : dests.index_range()) {
      const int slot = tile_i * dest_num + dest_i;
      ImBuf *buffer = buffers[slot];
      if (buffer->float_data()) {
        tile_float_buffers[dest_i] = MutableSpan(
            reinterpret_cast<float4 *>(buffer->float_data_for_write()), buffer->x * buffer->y);
      }
      else {
        tile_byte_buffers[dest_i] = MutableSpan(
            reinterpret_cast<uchar4 *>(buffer->byte_data_for_write()), buffer->x * buffer->y);
      }
    }

    /* Every destination keeps its own image's selection mask (grouped images share the pixel
     * layout, not necessarily the mask), resolved here in the sequential tile pass so the
     * parallel loop never touches the BKE mask mutex. */
    Array<ImagePaintSelectionTileSampler> selection_samplers(dest_num);
    Array<bool> dest_apply_selection(dest_num, false);
    for (const int dest_i : dests.index_range()) {
      Image *dest_image = dests[dest_i].image_data->image;
      if (image_paint_selection_mask_active(dest_image)) {
        selection_samplers[dest_i] = BKE_image_paint_selection_tile_sampler_get(dest_image,
                                                                                tile.tile_number);
        dest_apply_selection[dest_i] = !selection_samplers[dest_i].is_unrestricted();
      }
    }

    tile_cache.valid_rows.foreach_index(
        [&](const int row_i) {
          if (!tile_cache.row_changed[row_i]) {
            return;
          }
          const PackedPixelRow pixel_row = tile.pixel_rows[row_i];
          const Span<float> factors = tile_cache.row_factors[row_i];
          const Span<material::TexelSampleContext> contexts =
              sampler != nullptr ? tile_cache.row_contexts[row_i].as_span() :
                                   Span<material::TexelSampleContext>();

          /* Same span the factor pass filled: outside it every factor is zero. */
          const int2 row_span_raw = tile_cache.row_span[row_i];
          const IndexRange row_brush_span(row_span_raw.x, row_span_raw.y - row_span_raw.x);

          threading::parallel_for(row_brush_span, 512, [&](const IndexRange range) {
            if (std::ranges::all_of(factors.slice(range),
                                    [](const float factor) { return factor == 0.0f; }))
            {
              return;
            }

            GroupLocalData &gtls = all_tls.local();
            gtls.channels.resize(dest_num);
            const Span<material::TexelSampleContext> range_contexts =
                sampler != nullptr ? contexts.slice(range) : Span<material::TexelSampleContext>();
            const int thread_id = BLI_task_parallel_thread_id(nullptr);
            const Span<float> cached_range_factors = factors.slice(range);

            for (const int dest_i : dests.index_range()) {
              const PaintChannelWriteDest &dest = dests[dest_i];
              PaintLocalData &tls = gtls.channels[dest_i];

              /* Same weighting as #apply_paint_channel, into a destination-local copy so the
               * shared row-factor cache stays read-only. */
              Span<float> range_factors = cached_range_factors;
              if (dest_apply_selection[dest_i]) {
                tls.selection_factors.resize(range.size());
                if (!selection_samplers[dest_i].sample_row(
                        int(pixel_row.start_image_coordinate.x) + int(range.start()),
                        int(pixel_row.start_image_coordinate.y),
                        tls.selection_factors.as_mutable_span()))
                {
                  continue;
                }
                for (const int i : range.index_range()) {
                  tls.selection_factors[i] *= cached_range_factors[i];
                }
                range_factors = tls.selection_factors.as_span();
              }

              prepare_channel_samples(tls,
                                      sampler,
                                      dest.channel,
                                      dest.is_color_channel,
                                      range_contexts,
                                      range_factors,
                                      dest.blend_mode,
                                      dest.brush_color,
                                      color_jitter,
                                      thread_id);

              const int slot = tile_i * dest_num + dest_i;
              ImBuf *buffer = buffers[slot];
              const Image *dest_image = (dest.image_data != nullptr) ? dest.image_data->image :
                                                                       nullptr;
              PaintChannelRangeState state{tls,
                                           tile_float_buffers[dest_i],
                                           tile_byte_buffers[dest_i],
                                           *processors[slot],
                                           buffer->x,
                                           brush,
                                           dest.blend_mode,
                                           dest.is_material_channel,
                                           dest.accum,
                                           buffer,
                                           dest_image != nullptr &&
                                               dest_image->alpha_mode == IMA_ALPHA_PREMUL,
                                           &dest.brush_color};
              apply_prepared_paint_range(state, pixel_row, range);
            }
          });
          tile_updated.store(true, std::memory_order_relaxed);
        },
        exec_mode::grain_size(2));

    if (tile_updated.load(std::memory_order_relaxed)) {
      for (const int dest_i : dests.index_range()) {
        tile.mark_dirty(tile_cache.dirty_bounds);
        BKE_image_mark_dirty(dests[dest_i].image_data->image,
                             buffers[tile_i * dest_num + dest_i]);
        dest_pixels_updated[dest_i] = true;
      }
    }
  }

  bool any_updated = false;
  for (const bool updated : dest_pixels_updated) {
    any_updated |= updated;
  }
  pixel_node.flags.dirty |= any_updated;
  return true;
}

static void undo_region_tiles(
    ImBuf *ibuf, int x, int y, int w, int h, int *tx, int *ty, int *tw, int *th)
{
  int srcx = 0, srcy = 0;
  IMB_rectclip(ibuf, nullptr, &x, &y, &srcx, &srcy, &w, &h);
  *tw = ((x + w - 1) >> ED_IMAGE_UNDO_TILE_BITS);
  *th = ((y + h - 1) >> ED_IMAGE_UNDO_TILE_BITS);
  *tx = (x >> ED_IMAGE_UNDO_TILE_BITS);
  *ty = (y >> ED_IMAGE_UNDO_TILE_BITS);
}

static void push_undo(const PixelNode &node_data,
                      Image &image,
                      ImageUser &image_user,
                      const TileNumber tile_number,
                      ImBuf &image_buffer)
{
  image_user.tile = tile_number;

  for (const UDIMTileUndo &tile_undo : node_data.undo_regions) {
    if (tile_undo.tile_number != tile_number) {
      continue;
    }
    int tilex, tiley, tilew, tileh;
    PaintTileMap *undo_tiles = ED_image_paint_tile_map_get();
    undo_region_tiles(&image_buffer,
                      tile_undo.region.xmin,
                      tile_undo.region.ymin,
                      BLI_rcti_size_x(&tile_undo.region),
                      BLI_rcti_size_y(&tile_undo.region),
                      &tilex,
                      &tiley,
                      &tilew,
                      &tileh);
    for (int ty = tiley; ty <= tileh; ty++) {
      for (int tx = tilex; tx <= tilew; tx++) {
        ED_image_paint_tile_push(
            undo_tiles, &image, &image_buffer, &image_user, tx, ty, nullptr, nullptr, true, true);
      }
    }
  }
}

/**
 * Save only the undo tiles this dab's #RowFactorCache::dirty_bounds reach, instead of every tile
 * under the node's UV region (#push_undo): a coarse node spans most of a 4096 map, which made the
 * first dab of each stroke copy the whole map once per channel. \a tile_caches is indexed like
 * #PixelNode::tiles. The bounds grow by the image's seam margin because
 * #fix_non_manifold_seam_bleeding writes the bleed texels next to painted ones.
 *
 * TODO(perf): the first dab touching a tile still copies it (~10-20 ms on a dense canvas, when this
 * was measured), which is inherent, but the repeated calls on later dabs are not free either:
 * #ED_image_paint_tile_push finds the already-captured tile yet takes the undo system's single
 * global spin lock to do so, and this runs from a parallel loop. A per-stroke set of
 * `(Image*, tile)` already pushed - the pattern used by `ImageColorEffect::undo_pushed_nodes_` -
 * would skip the lock entirely. Unverified: needs a guard for the undo step being reopened and for
 * a #PixelNode rebuild moving rows onto new tiles.
 */
static void push_undo_bounds(ImageData &image_data,
                             const PixelNode &pixel_node,
                             const Span<RowFactorCache> tile_caches)
{
  PRF_scope_with_name("pbr_paint.undo_push", ProfileCategory::Editor);
  const PaintDabTimer dab_timer(PAINT_DAB_TIMER_UNDO_PUSH);
  Image &image = *image_data.image;
  ImageUser &image_user = *image_data.image_user;
  const int margin = math::max(int(image.seam_margin), 0);
  PaintTileMap *undo_tiles = ED_image_paint_tile_map_get();
  for (const int tile_i : pixel_node.tiles.index_range()) {
    const Bounds<int2> &bounds = tile_caches[tile_i].dirty_bounds;
    if (bounds.is_empty()) {
      continue;
    }
    const TileNumber tile_number = pixel_node.tiles[tile_i].tile_number;
    ImBuf *buffer = image_data.buffers.lookup_default(tile_number, nullptr);
    if (buffer == nullptr) {
      continue;
    }
    image_user.tile = tile_number;
    const int xmin = bounds.min.x - margin;
    const int ymin = bounds.min.y - margin;
    int tilex, tiley, tilew, tileh;
    undo_region_tiles(buffer,
                      xmin,
                      ymin,
                      bounds.max.x + margin - xmin + 1,
                      bounds.max.y + margin - ymin + 1,
                      &tilex,
                      &tiley,
                      &tilew,
                      &tileh);
    for (int ty = tiley; ty <= tileh; ty++) {
      for (int tx = tilex; tx <= tilew; tx++) {
        ED_image_paint_tile_push(
            undo_tiles, &image, buffer, &image_user, tx, ty, nullptr, nullptr, true, true);
      }
    }
  }
}

void do_push_undo_tile(ImageData &image_data, bke::pbvh::Node & /*node*/, PixelNode &pixel_node)
{
  PRF_scope(ProfileCategory::Editor);
  for (const UDIMTilePixels &tile : pixel_node.tiles) {
    ImBuf *buffer = image_data.buffers.lookup_default(tile.tile_number, nullptr);
    if (buffer == nullptr) {
      continue;
    }

    push_undo(pixel_node, *image_data.image, *image_data.image_user, tile.tile_number, *buffer);
  }
}

/* -------------------------------------------------------------------- */

/** \name Fix non-manifold edge bleeding.
 * \{ */

Vector<image::TileNumber> collect_dirty_tiles(MutableSpan<PixelNode> nodes,
                                              const IndexMask &node_mask)
{
  Vector<image::TileNumber> dirty_tiles;
  node_mask.foreach_index(
      [&](const int i) { bke::pbvh::pixels::collect_dirty_tiles(nodes[i], dirty_tiles); });
  return dirty_tiles;
}

void fix_non_manifold_seam_bleeding(bke::pbvh::Tree &pbvh,
                                    Map<paint::image::TileNumber, ImBuf *> &buffers,
                                    Span<TileNumber> tile_numbers_to_fix)
{
  PRF_scope(ProfileCategory::Editor);
  for (image::TileNumber tile_number : tile_numbers_to_fix) {
    bke::pbvh::pixels::copy_pixels(pbvh, buffers, tile_number);
  }
}

/**
 * Queues \a pixel_node's dirty regions for a partial GPU texture upload on \a image_data.
 *
 * \a saved_tile_dirty is the caller's snapshot of each tile's dirty flag and region, taken before
 * #mark_image_dirty consumes them; it is indexed like #PixelNode::tiles.
 *
 * Uses the delayed variant: this runs per node per dab, and the same texel region is typically
 * touched by many dabs of one stroke. #BKE_image_update_gputexture_delayed coalesces those into
 * chunks that are uploaded once, the next time the texture is actually used.
 */
static void mark_gpu_texture_regions_dirty(ImageData &image_data,
                                           const PixelNode &pixel_node,
                                           const Span<std::pair<bool, rcti>> saved_tile_dirty)
{
  if (image_data.image == nullptr) {
    return;
  }
  for (const int tile_i : pixel_node.tiles.index_range()) {
    if (!saved_tile_dirty[tile_i].first) {
      continue;
    }
    const UDIMTilePixels &tile = pixel_node.tiles[tile_i];
    ImBuf *image_buffer = image_data.buffers.lookup_default(tile.tile_number, nullptr);
    ImageTile *image_tile = BKE_image_get_tile(image_data.image, tile.tile_number);
    if (image_buffer == nullptr || image_tile == nullptr) {
      continue;
    }
    /* A grayscale buffer is promoted to RGBA by the partial update path, which changes the texture
     * format and so cannot be a sub-update; leave it to #mark_region's full-update request. */
    if (image_buffer->color_mode == ImColorMode::BW) {
      continue;
    }
    const rcti &region = saved_tile_dirty[tile_i].second;
    BKE_image_update_gputexture_delayed(image_data.image,
                                        image_tile,
                                        image_buffer,
                                        region.xmin,
                                        region.ymin,
                                        BLI_rcti_size_x(&region),
                                        BLI_rcti_size_y(&region));
    /* Neither material cache is told: #BKE_image_update_gputexture_delayed above records this very
     * rectangle in the image's partial-update log, and that is what both of them subscribe to. */
  }
}

/* NOTE: the per-object convenience overload that also collected the dirty tiles was removed: its
 * caller now collects them once and shares the result across every destination channel. */

/** \} */

}  // namespace ed::sculpt_paint::paint::image

using namespace blender::ed::sculpt_paint::paint::image;

bool SCULPT_use_image_paint_brush(PaintModeSettings &settings,
                                  Object &ob,
                                  const Brush *brush,
                                  const int visible_material_channels)
{
  if (ob.type != OB_MESH) {
    return false;
  }
  switch (settings.canvas_source) {
    case PAINT_CANVAS_SOURCE_MATERIAL: {
      /* A Mask stroke writes the active mask item's one Base Color map, whatever the brush's
       * channel list says; the mask entry ensures that map. */
      if (BKE_paint_layers_target_mode(&settings) == PaintLayersTargetMode::Mask) {
        return !BKE_paint_material_mask_image_targets_get(ob, settings).is_empty();
      }
      /* Multi-channel Principled maps; empty target list is a no-op (no texpaint fallback). */
      const BrushMaterialPaint *brush_paint = brush ? brush->material_paint : nullptr;
      return !BKE_paint_material_image_targets_get(
                  ob,
                  settings,
                  brush_paint,
                  visible_material_channels,
                  brush ? BKE_brush_curve_patch_slot_channel_mask(*brush) : 0)
                  .is_empty();
    }
    case PAINT_CANVAS_SOURCE_MATERIAL_PAINT:
    case PAINT_CANVAS_SOURCE_COLOR_ATTRIBUTE:
      return false;
    case PAINT_CANVAS_SOURCE_IMAGE: {
      Image *image;
      ImageUser *image_user;
      return BKE_paint_canvas_image_get(&settings, &ob, &image, &image_user);
    }
  }
  return false;
}

void SCULPT_do_paint_brush_image(const Depsgraph &depsgraph,
                                 PaintModeSettings &paint_mode_settings,
                                 const Sculpt &sd,
                                 Object &ob,
                                 const IndexMask &node_mask)
{
  PRF_scope(ProfileCategory::Editor);
  const Brush *brush = BKE_paint_brush_for_read(&sd.paint);
  ed::sculpt_paint::StrokeCache &cache = *ob.runtime->sculpt_session->cache;

  if (cache.image_paint_targets.is_empty()) {
    return;
  }
  /* Distinguishes, for the stroke-end report only, "the brush never reached the mesh" (empty
   * node mask: brush off the surface, zero strength, layer mask or face selection emptied every
   * row) from "it reached faces of another material". The material-specific wording is only
   * honest in the latter case. Never gates bake planning. */
  if (!node_mask.is_empty()) {
    cache.image_paint_nodes_seen = true;
  }
  /* After the early return, so the total only covers applications that are counted as dabs. */
  const ed::sculpt_paint::PaintDabTimer dab_total_timer(
      ed::sculpt_paint::PAINT_DAB_TIMER_DAB_TOTAL);

  /*
   * TODO(perf): this is the per-dab entry point of PBR channel painting. Measured with
   * `DEBUG_PAINT_DAB_TIMING` (4K maps, a brush of ~18k texels, Release build): once a stroke is
   * warm a dab takes about 0.8 ms wall (1.2-1.4 ms for its first dabs), of which the row-factor
   * pass is ~35 %, the Area Plane source sampling ~30 %, the three fused data channels ~15 % and
   * the Base Color read/write ~12 %. What is left, roughly by size:
   * - Area Plane sampling of a large source is bound by memory latency (~70-100 ns per texel for a
   *   2048x2048 float image against ~30 ns for a 128x128 one). The rows are prefetched already (see
   *   #sample_channel_source_with_layout in paint_material_source.cc).
   * - The serial part of the row-factor pass (the `valid_rows` mask and the per-tile arrays) is
   *   ~0.08 ms per dab, and the sample contexts of its row loop ~0.1 ms (see the TODO in
   *   #compute_paint_row_factors).
   * - The first dab touching a tile copies it for undo, 10-20 ms on a dense canvas (see
   *   #push_undo_bounds). That is a visible hitch at the start of a stroke, not a per-dab cost.
   * - The fused data channels (~18 ns per texel each) look memory bound as well.
   * A mouse event holds only ~1.5 dabs (3.5-4.4 on a fast flick), so anything that merges or
   * memoizes work per event pays little.
   */

  bke::pbvh::Tree &pbvh = *bke::object::pbvh_get(ob);
  MutableSpan<bke::pbvh::MeshNode> nodes = pbvh.nodes<bke::pbvh::MeshNode>();

  const bool material_canvas_mode = paint_mode_settings.canvas_source ==
                                    PAINT_CANVAS_SOURCE_MATERIAL;
  const MaterialPaintFilter material_filter = MaterialPaintFilter::from_object(
      ob, material_canvas_mode);
  const FaceSelectionPaintFilter face_selection_filter = FaceSelectionPaintFilter::from_object(ob);

  /* The active row whose mask clips the stroke: a mask being painted is not clipped by itself, and a
   * plain Mode=`Image` canvas has no layered row at all. */
  if (!cache.paint_mask_sampler_resolved) {
    /* Built once per stroke: it decodes the mask maps, which is far too heavy to repeat per dab or
     * per node, and the mask cannot change while the stroke paints another map. */
    cache.paint_mask_sampler_resolved = true;
    if (material_canvas_mode && paint_mode_settings.layer_target_mode != PAINT_LAYER_TARGET_MASK) {
      Material *active_material = BKE_paint_layers_active_material_get(&ob);
      const MaterialPaintLayer *mask_layer = (active_material != nullptr) ?
                                                 BKE_paint_layers_active_layer_get(
                                                     *active_material) :
                                                 nullptr;
      if (mask_layer != nullptr) {
        /* The sampler may bake a projected mask item in this object's UV space. */
        cache.paint_mask_sampler = std::make_unique<PaintLayersMaskSampler>(
            *active_material, *mask_layer, nullptr, true, &ob);
        if (cache.paint_mask_sampler->is_empty()) {
          cache.paint_mask_sampler.reset();
        }
      }
    }
  }
  PaintLayersMaskSampler *mask_sampler = cache.paint_mask_sampler.get();

  /* The plain Mode=`Image` canvas paints the brush color itself, so its dab color gets the
   * Randomize Color jitter here - the material channel targets below resolve their own stroke
   * colors through #BKE_paint_material_channel_stroke_color_get instead. */
  const float4 brush_color_default = float4(
      BKE_paint_stroke_color_jitter(sd.paint,
                                    *brush,
                                    cache.material_invert,
                                    cache.initial_hsv_jitter,
                                    cache.stroke_distance,
                                    cache.pressure,
                                    cache.material_invert ?
                                        BKE_brush_secondary_color_get(&sd.paint, brush) :
                                        BKE_brush_color_get(&sd.paint, brush)),
      1.0f);

  /* One Randomize Color evaluation per dab: the transform is color-independent, so the
   * source-texture paths below apply it to every sampled texel as well, not only to the channel
   * value. */
  const float3 dab_color_jitter = BKE_paint_stroke_color_jitter_factors_get(sd.paint,
                                                                           *brush,
                                                                           cache.material_invert,
                                                                           cache.initial_hsv_jitter,
                                                                           cache.stroke_distance,
                                                                           cache.pressure);

  /* Erasing pulls the channel back to its neutral value and must not read a source texture. */
  const ed::sculpt_paint::material::ChannelSourceSampler *sampler =
      (cache.material_invert || cache.material_erase) ? nullptr :
                                                         cache.material_source_sampler.get();
  const ed::sculpt_paint::material::ChannelSourceSampler *active_sampler = (sampler != nullptr &&
                                                                            sampler->is_active()) ?
                                                                               sampler :
                                                                               nullptr;

  SculptSession &ss = *ob.runtime->sculpt_session;
  const Span<float3> positions = bke::pbvh::vert_positions_eval(depsgraph, ob);

  /* Brush falloff/hardness/strength/texture factors are channel-independent: computed once per
   * dab against the shared pixel-node encoding and reused by every enabled Material channel,
   * instead of being re-evaluated per channel (Base Color, Normal, Roughness, ...). Recomputed
   * whenever the pixel encoding itself is rebuilt below. */
  /* Indexed by position in \a node_mask, not by PBVH node index: a dab touches a few dozen nodes
   * while the tree has thousands, and sizing this by the tree meant constructing and destroying
   * one empty #Array per node in it on every dab. */
  Array<Array<RowFactorCache>> node_factor_caches(node_mask.size());
  bool factor_caches_valid = false;

  /* Node-level material pre-test: a gathered node none of whose faces belongs to the active
   * material paints nothing (the row filter below would drop every row of it), so its whole UV
   * work is skipped. Indexed by PBVH node index; computed once per dab for the first target that
   * needs it and reset when the pixel encoding rebuilds. Leaves are material-coherent below the
   * split depth cap, but the test makes no assumption about that: it keeps a node that carries
   * ANY matching face, and a mixed cap leaf's foreign rows are still dropped per row. */
  BitVector<> node_material_hit;
  bool node_material_hit_valid = false;

  /* Layout keys are not cheap: #BKE_paint_pixels_layout_key_get acquires and releases every tile's
   * #ImBuf to read its dimensions. Both the rebuild check and the channel-grouping test below need
   * one per target, and the grouping test needs the *candidate's* key too - computed inline that
   * would be O(targets^2) acquisitions per dab. Build them once here instead. */
  const StringRef uv_map_name =
      BKE_paint_canvas_uvmap_name_get(&paint_mode_settings, &ob).value_or("");
  Array<std::string> target_layout_keys(cache.image_paint_targets.size());
  for (const int i : cache.image_paint_targets.index_range()) {
    const ImageData &target_data = *cache.image_paint_targets[i].data;
    target_layout_keys[i] = BKE_paint_pixels_layout_key_get(
        *target_data.image, *target_data.image_user, uv_map_name);
  }

  int target_index = 0;
  BitVector<> consumed_targets(cache.image_paint_targets.size(), false);
  for (const int target_i : cache.image_paint_targets.index_range()) {
    if (consumed_targets[target_i]) {
      continue;
    }
    ImagePaintTarget &target = cache.image_paint_targets[target_i];
    ImageData &image_data = *target.data;

    /* Base Color and scalars honor invert each dab; Normal erase blends toward flat tangent.
     * For a Principled channel the mode is per-channel, so it is resolved here rather than taken
     * from #Brush.blend. The plain Mode=`Image` canvas is not a material channel and keeps the
     * stock brush-wide mode. */
    float4 brush_color_storage;
    const float4 *brush_color_ptr;
    const bool material_blend = target.is_material_channel;
    BLI_assert(!material_blend || brush->material_paint != nullptr);
    const IMB_BlendMode blend_mode = resolve_target_blend_mode(target, *brush, cache);

    /* Mix converges when applied dab after dab, so it stays on the cheaper live-image path and
     * costs no accumulator memory. Every other mode compounds and needs one. The accumulator
     * itself is shared by every channel of the stroke - its blocks are keyed by tile buffer. */
    auto accum_for = [&](const bool is_material,
                         const IMB_BlendMode mode) -> MaterialStrokeAccum * {
      /* Erase on a mask mixes toward the fill; it needs the accumulator too so Strength caps the
       * result instead of every dab compounding toward full. */
      if (!is_material ||
          (ELEM(mode, IMB_BLEND_MIX, IMB_BLEND_NORMAL_MIX) && !cache.material_erase))
      {
        return nullptr;
      }
      if (!cache.material_raster_accum) {
        cache.material_raster_accum = std::make_unique<MaterialStrokeAccum>(
            cache.material_erase);
      }
      return cache.material_raster_accum.get();
    };
    MaterialStrokeAccum *stroke_accum = accum_for(material_blend, blend_mode);
    if (target.is_mask_target) {
      /* Same value as #paint_brush_color: the per-dab pick lives here for the leading target,
       * while grouped candidates resolve through that helper. */
      BLI_assert(brush->material_paint != nullptr);
      const float mask_grey = BKE_paint_material_mask_value_get(
          *brush->material_paint, sd.paint, *brush, cache.material_invert);
      brush_color_storage = float4(mask_grey, mask_grey, mask_grey, 1.0f);
      brush_color_ptr = &brush_color_storage;
    }
    else if (target.is_color_channel) {
      BLI_assert(brush->material_paint != nullptr);
      const float3 rgb = BKE_paint_material_channel_stroke_color_get(*brush->material_paint,
                                                                    sd.paint,
                                                                    *brush,
                                                                    target.channel,
                                                                    cache.material_invert,
                                                                    cache.initial_hsv_jitter,
                                                                    cache.stroke_distance,
                                                                    cache.pressure);
      brush_color_storage = float4(rgb, 1.0f);
      brush_color_ptr = &brush_color_storage;
    }
    else if (target.is_normal_channel) {
      float3 tangent(0.0f, 0.0f, 1.0f);
      if (!cache.material_invert && target.color_override) {
        /* color_override stores packed 0..1; unpack to tangent then re-pack after invert branch.
         */
        tangent[0] = (*target.color_override)[0] * 2.0f - 1.0f;
        tangent[1] = (*target.color_override)[1] * 2.0f - 1.0f;
        tangent[2] = (*target.color_override)[2] * 2.0f - 1.0f;
      }
      float packed[3];
      BKE_pbr_normal_pack(tangent, false, packed);
      brush_color_storage = float4(packed[0], packed[1], packed[2], 1.0f);
      brush_color_ptr = &brush_color_storage;
    }
    else if (target.color_override) {
      if (cache.material_invert) {
        const float v = BKE_paint_material_channel_default_value(target.channel);
        brush_color_storage = float4(v, v, v, 1.0f);
        brush_color_ptr = &brush_color_storage;
      }
      else {
        brush_color_ptr = &(*target.color_override);
      }
    }
    else {
      brush_color_ptr = &brush_color_default;
    }
    const float4 &brush_color = *brush_color_ptr;

    /* Rebuild UV pixel encoding only when tile layout differs from what is
     * already cached on the PBVH (resolution / UDIM / seam margin). Same-sized
     * Material maps reuse the previous encoding. */
    const std::string &layout_key = target_layout_keys[target_i];
    const bool need_rebuild = pbvh.pixels_ == nullptr || pbvh.pixels_->flags.dirty ||
                              pbvh.pixels_->layout_key != layout_key;
    if (need_rebuild) {
      const bool rebuilt = bke::pbvh::build_pixels(
          depsgraph, ob, *image_data.image, *image_data.image_user, uv_map_name);
      if (!rebuilt || pbvh.pixels_ == nullptr || pbvh.pixels_->flags.dirty) {
        continue;
      }
      /* The pixel-node encoding changed, so any cached factors from a previous channel this
       * dab no longer line up with it. The reusable row arrays belong to the old layout too. */
      factor_caches_valid = false;
      node_material_hit_valid = false;
      for (Array<RowFactorCache> &stale : node_factor_caches) {
        stale = Array<RowFactorCache>();
      }
      cache.image_row_buffers.clear();
      cache.image_row_buffers_bytes = 0;
    }

    PixelData &pixel_data = *pbvh.pixels_;
    MutableSpan<PixelNode> pixel_nodes = pixel_data.nodes;

    /* The node-level material pre-test, against this dab's gathered nodes. Faces of other
     * materials are silently dropped by the row filter either way; this only decides whether the
     * node is worth its UV work at all.
     *
     * The verdict can only change with the topology or the material assignment, so it could be
     * cached per node across dabs (keyed by the pixel layout key). It is not, until
     * #PAINT_DAB_TIMER_MATERIAL_PRETEST measures more than 0.2 ms per dab: the timer is here to
     * decide that with numbers instead of intuition. */
    if (material_filter.use_filter && !node_material_hit_valid) {
      /* Rebuilt from scratch: after a pixel-encoding rebuild the old bits name other nodes, and a
       * stale set bit would keep dead work alive. */
      const ed::sculpt_paint::PaintDabTimer pretest_timer(
          ed::sculpt_paint::PAINT_DAB_TIMER_MATERIAL_PRETEST);
      node_material_hit = BitVector<>(pixel_nodes.size(), false);
      node_mask.foreach_index([&](const int i) {
        if (material_filter.node_has_matching_primitive(pixel_nodes[i])) {
          node_material_hit[i].set();
        }
      });
      node_material_hit_valid = true;
    }
    /* Skips a node the pre-test dropped: the material filter would give it no row anyway. It is a
     * predicate rather than a filtered #IndexMask because every loop below indexes
     * #node_factor_caches by the positional `pos` of the full #node_mask; a smaller mask would
     * shift those positions. */
    const auto node_skipped_by_material = [&](const int i) {
      return material_filter.use_filter && !node_material_hit[i];
    };

    /* Normal needs the tangent-basis path and Alpha acts as a stroke mask rather than as ordinary
     * channel payload; neither can share the plain multi-destination pass. */
    const auto is_pairable_channel = [](const ImagePaintTarget &candidate) {
      /* #ImagePaintTarget::channel is meaningless for a mask, and its source channel is resolved
       * per target below, so a mask never shares a pass. */
      return !candidate.is_mask_target && !candidate.is_normal_channel &&
             candidate.channel != PAINT_MATERIAL_CHANNEL_ALPHA;
    };
    /* Same sampler representation (#ChannelSourceSampler::color vs ::scalar) and the same value
     * range. `is_color_channel` alone only covers the first half: a future scalar channel with a
     * bipolar range such as Height would otherwise share a pass with a 0..1 channel. */
    const auto channels_compatible = [&](const ImagePaintTarget &a, const ImagePaintTarget &b) {
      if (!is_pairable_channel(a) || !is_pairable_channel(b)) {
        return false;
      }
      if (a.is_color_channel != b.is_color_channel) {
        return false;
      }
      return BKE_paint_material_channel_range(paint_mode_settings, a.channel) ==
             BKE_paint_material_channel_range(paint_mode_settings, b.channel);
    };

    Vector<PaintChannelWriteDest, PAINT_MATERIAL_CHANNEL_NUM> dests;
    dests.append({&image_data,
                  target.channel,
                  brush_color,
                  blend_mode,
                  target.is_color_channel,
                  material_blend,
                  stroke_accum});
    if (is_pairable_channel(target)) {
      for (int candidate_i = target_i + 1; candidate_i < cache.image_paint_targets.size();
           candidate_i++)
      {
        if (consumed_targets[candidate_i]) {
          continue;
        }
        ImagePaintTarget &candidate = cache.image_paint_targets[candidate_i];
        if (!channels_compatible(target, candidate)) {
          continue;
        }
        const bool layout_matches = target_layout_keys[candidate_i] == pixel_data.layout_key;
        bool shared_image = candidate.data->image == image_data.image;
        if (!shared_image) {
          for (const PaintChannelWriteDest &dest : dests) {
            if (candidate.data->image == dest.image_data->image) {
              shared_image = true;
              break;
            }
          }
        }
        if (!layout_matches || shared_image) {
          continue;
        }
        /* Channel grouping only ever collects material channels (a plain image canvas is the
         * single target), but resolve the mode the same way as above so the two cannot drift. */
        const IMB_BlendMode candidate_blend = resolve_target_blend_mode(candidate, *brush, cache);
        dests.append({candidate.data.get(),
                      candidate.channel,
                      paint_brush_color(candidate, sd, *brush, cache, brush_color_default),
                      candidate_blend,
                      candidate.is_color_channel,
                      candidate.is_material_channel,
                      accum_for(candidate.is_material_channel, candidate_blend)});
        consumed_targets[candidate_i].set();
      }
    }
    const bool group_write = dests.size() >= 2;

    /* A mask target has no channel of its own: when the brush's mask source has a usable texture
     * that one channel (a Base Color sample reduced to its luminance) scales the stroke's
     * coverage in #compute_paint_row_factors, and the value written stays the flat #brush_color.
     * Sampling it as the value would make every dab overwrite what earlier strokes painted. */
    const ed::sculpt_paint::material::ChannelSourceSampler *target_sampler = active_sampler;
    std::optional<eMaterialPaintChannel> mask_coverage_channel;
    if (target.is_mask_target) {
      std::optional<eMaterialPaintChannel> mask_channel;
      if (active_sampler != nullptr && brush->material_paint != nullptr) {
        mask_channel = ed::sculpt_paint::material::mask_source_channel_get(
            *brush->material_paint);
      }
      if (mask_channel && active_sampler != nullptr &&
          active_sampler->has_usable_source(*mask_channel))
      {
        mask_coverage_channel = *mask_channel;
      }
      target_sampler = nullptr;
    }

    /* Destinations are prepared here, before the threaded paint pass. #fetch_image_buffers
     * inserts into #ImageData::buffers and #ImageData::processors, so doing it from inside the
     * parallel node loop would mutate those maps while other threads read them. */
    {
      node_mask.foreach_index([&](const int i) {
        if (node_skipped_by_material(i)) {
          return;
        }
        for (const PaintChannelWriteDest &dest : dests) {
          fetch_image_buffers(*dest.image_data, nodes[i], pixel_nodes[i]);
        }
      });
    }
    /* Factors come before the undo push: their per-tile bounds limit which undo tiles are saved. */
    if (!factor_caches_valid) {
      /* The mask's tiles are acquired on this thread, after the painted maps were fetched (their
       * size is the reference) and before the threaded factor pass only reads them. */
      if (mask_sampler != nullptr) {
        node_mask.foreach_index([&](const int i) {
          if (node_skipped_by_material(i)) {
            return;
          }
          for (const UDIMTilePixels &tile : pixel_nodes[i].tiles) {
            if (const ImBuf *painted = image_data.buffers.lookup_default(tile.tile_number, nullptr))
            {
              mask_sampler->tile_acquire(tile.tile_number, painted->x, painted->y);
            }
          }
        });
      }
      /* Sized here, serially: the node tasks below each use their own entry. */
      if (cache.image_row_buffers.size() < pixel_nodes.size()) {
        cache.image_row_buffers.resize(pixel_nodes.size());
      }
      node_mask.foreach_index(
          [&](const int i, const int pos) {
            if (node_skipped_by_material(i)) {
              return;
            }
            node_factor_caches[pos] = compute_paint_row_factors(ss,
                                                                pixel_data,
                                                                positions,
                                                                *brush,
                                                                material_filter,
                                                                face_selection_filter,
                                                                active_sampler,
                                                                mask_coverage_channel,
                                                                image_data,
                                                                active_sampler != nullptr &&
                                                                    active_sampler
                                                                        ->uses_baked_target_uv(),
                                                                mask_sampler,
                                                                pixel_nodes[i],
                                                                &cache.image_row_buffers[i]);
          },
          exec_mode::grain_size(1));
      factor_caches_valid = true;
      /* The stroke touched the active material's own faces if any node's row-factor pass kept a
       * row: brush reach, material filter and face selection all passed for it. A stroke whose
       * every dab comes out empty ran over faces the material is not assigned to only. */
      if (!cache.image_paint_hit) {
        for (const Array<RowFactorCache> &tile_caches : node_factor_caches) {
          bool node_hit = false;
          for (const RowFactorCache &tile_cache : tile_caches) {
            if (!tile_cache.valid_rows.is_empty()) {
              node_hit = true;
              break;
            }
          }
          if (node_hit) {
            cache.image_paint_hit = true;
            break;
          }
        }
      }
    }
    {
      node_mask.foreach_index(
          [&](const int i, const int pos) {
            if (node_skipped_by_material(i)) {
              return;
            }
            for (const PaintChannelWriteDest &dest : dests) {
              push_undo_bounds(*dest.image_data, pixel_nodes[i], node_factor_caches[pos]);
            }
          },
          exec_mode::grain_size(1));
    }
    {
      node_mask.foreach_index(
          [&](const int i, const int pos) {
            if (node_skipped_by_material(i)) {
              return;
            }
            if (!group_write) {
              apply_paint_channel(image_data,
                                  *brush,
                                  brush_color,
                                  blend_mode,
                                  material_blend,
                                  stroke_accum,
                                  pixel_nodes[i],
                                  node_factor_caches[pos],
                                  target_sampler,
                                  target.channel,
                                  target.is_color_channel,
                                  target.is_normal_channel,
                                  dab_color_jitter,
                                  cache.view_right,
                                  cache.view_up,
                                  cache.vc->region,
                                  cache.projection_mat);
              return;
            }

            const bool grouped = apply_paint_channel_group(dests,
                                                           *brush,
                                                           pixel_nodes[i],
                                                           node_factor_caches[pos],
                                                           active_sampler,
                                                           dab_color_jitter);
            if (!grouped) {
              for (const PaintChannelWriteDest &dest : dests) {
                apply_paint_channel(*dest.image_data,
                                    *brush,
                                    dest.brush_color,
                                    dest.blend_mode,
                                    dest.is_material_channel,
                                    dest.accum,
                                    pixel_nodes[i],
                                    node_factor_caches[pos],
                                    active_sampler,
                                    dest.channel,
                                    dest.is_color_channel,
                                    false,
                                    dab_color_jitter,
                                    cache.view_right,
                                    cache.view_up,
                                    cache.vc->region,
                                    cache.projection_mat);
              }
            }
          },
          exec_mode::grain_size(1));
    }

    {
      /* The copy itself has to run per destination - each channel has its own image buffers - but
       * the set of dirty tiles is a property of the shared pixel nodes, and nothing clears it
       * until #MarkDirty below. Collect it once instead of rescanning every node per channel. */
      /* Fully qualified: this function sits in namespace `blender`, outside the
       * `ed::sculpt_paint::paint::image` block where a bare `image::` qualifier resolves. */
      const Vector<bke::image::TileNumber> dirty_tiles = collect_dirty_tiles(pixel_nodes,
                                                                             node_mask);
      if (!dirty_tiles.is_empty()) {
        bke::pbvh::Tree &seam_pbvh = *bke::object::pbvh_get(ob);
        for (const PaintChannelWriteDest &dest : dests) {
          fix_non_manifold_seam_bleeding(seam_pbvh, dest.image_data->buffers, dirty_tiles);
        }
      }
    }

    {
      node_mask.foreach_index([&](const int i) {
        if (node_skipped_by_material(i)) {
          return;
        }
        PixelNode &pixel_node = pixel_nodes[i];
        /* #mark_image_dirty consumes the dirty state: it clears #PixelNode::flags.dirty and every
         * tile's dirty region. Grouped destinations share this one node, so later calls would
         * find nothing left to mark. Snapshot and restore between images. */
        Vector<std::pair<bool, rcti>> saved_tile_dirty;
        const bool saved_node_dirty = pixel_node.flags.dirty;
        saved_tile_dirty.reserve(pixel_node.tiles.size());
        for (const UDIMTilePixels &tile : pixel_node.tiles) {
          saved_tile_dirty.append({bool(tile.flags.dirty), tile.dirty_region});
        }
        for (const int dest_i : dests.index_range()) {
          if (dest_i > 0) {
            pixel_node.flags.dirty = saved_node_dirty;
            for (const int tile_i : pixel_node.tiles.index_range()) {
              pixel_node.tiles[tile_i].flags.dirty = saved_tile_dirty[tile_i].first;
              pixel_node.tiles[tile_i].dirty_region = saved_tile_dirty[tile_i].second;
            }
          }
          ImageData &dest_data = *dests[dest_i].image_data;
          /* Queue the same regions for a partial GPU texture upload.
           *
           * #mark_image_dirty below only informs #BKE_image_partial_update_mark_region, which the
           * Image Editor consumes. Nothing refreshes the GPU texture the 3D Viewport and Shader
           * Editor sample, so a channel that is not open in an Image Editor would keep displaying
           * its pre-stroke pixels. Marking the regions here instead means the texture is refreshed
           * incrementally the next time it is used - as opposed to discarding it wholesale at the
           * end of the stroke, which would throw away every partial update this stroke made. */
          mark_gpu_texture_regions_dirty(dest_data, pixel_node, saved_tile_dirty);

          bke::pbvh::pixels::mark_image_dirty(
              nodes[i], pixel_node, *dest_data.image, dest_data.buffers);
        }
      });
    }

    target_index += dests.size();
  }

  /* Every channel pass is done with the row arrays: keep them for the next dab. */
  node_mask.foreach_index([&](const int i, const int pos) {
    if (i < cache.image_row_buffers.size() && !node_factor_caches[pos].is_empty()) {
      row_buffers_release(
          cache.image_row_buffers[i], node_factor_caches[pos], cache.image_row_buffers_bytes);
    }
  });

  /* One brush application (dab x symmetry pass). The stage totals printed by
   * #paint_dab_timer_report divide by this, so the per-dab column is per application. */
  ed::sculpt_paint::paint_dab_timer_count_dab();
}

}  // namespace blender
