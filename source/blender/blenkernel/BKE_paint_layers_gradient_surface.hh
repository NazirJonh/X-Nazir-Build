/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/** \file
 * \ingroup bke
 *
 * Per-object UV-to-object-space surfaces for the 2D Image Editor preview of Object/Generated
 * Gradient rows.
 *
 * A Gradient row's shader reads a 3D coordinate. In the Image Editor there is only a texel, so the
 * 2D preview has to know which object-space point that texel's UV maps to. One surface holds that
 * mapping for one object and one UV map, and is cached because rasterizing it is O(UV area) and
 * must not happen on every redraw.
 *
 * The builder is deliberately separate from #BKE_paint_layers_composite_image_layers: the latter
 * only samples the #PaintMaterialCompositeSurface, so a caller that already has one (a test, a
 * future asynchronous builder) needs no object at all. The 2D preview reads the cached
 * #BKE_paint_layers_gradient_surface_get; a corrections bake reads the one-shot
 * #BKE_paint_layers_gradient_surface_build.
 *
 * Known limitations: only the 0..1 UV square is rasterized (no UDIM tiles), and overlapping UV
 * islands are resolved deterministically by the last triangle that covers a texel. For the preview
 * that is an aid; for a bake it is the tolerance the merged map carries. A bake also grows the
 * islands outward (#BKE_paint_layers_gradient_surface_build's `padding_texels`), so bilinear
 * filtering and mipmaps do not blend the empty side of a UV border into the island (see the NOTE
 * on #BakeTargetSpec).
 */

#include <algorithm>
#include <cstdint>
#include <memory>

#include "BLI_function_ref.hh"
#include "BLI_math_vector_types.hh"
#include "BLI_span.hh"
#include "BLI_string_ref.hh"
#include "BLI_vector.hh"

#include "BKE_paint_material_composite_surface.hh"

namespace blender {

struct Mesh;
struct Object;

/**
 * The cached UV-space surface of \a mesh as deformed by \a object, or null when the mesh has no
 * \a uv_map_name corner UV layer.
 *
 * \param mesh: evaluated mesh; its triangles and positions are what the shader sees.
 * \param size: requested square resolution, clamped to 256..1024. The surface carries both the
 *             evaluated object-space position (for Object rows), the world-space surface normal,
 *             the world-space tangent frame a tangent-space normal map reads, and, when the mesh
 *             has a #CD_ORCO layer, the shader's generated coordinate input; the texture-space
 *             bounding box is the fallback for an undeformed mesh.
 *
 * Repeated calls with the same object, UV map, size and geometry revision return the same shared
 * surface. The caller may hold it while the cache replaces its own entry.
 */
std::shared_ptr<const PaintMaterialCompositeSurface>
BKE_paint_layers_gradient_surface_get(const Object &object,
                                      const Mesh &mesh,
                                      const char *uv_map_name,
                                      int size);

/**
 * The one-shot UV-space surface of a corrections bake (#BKE_paint_layers_corrections_bake): the
 * same rasterization as #BKE_paint_layers_gradient_surface_get, but built for the caller alone and
 * never cached -- the bake follows the canvas it writes, which a preview-size cache entry must not
 * pin in memory.
 *
 * \param size: requested square resolution, clamped to 256..4096. The surface carries the position
 *              grid, the world-space normal grid, the world-space tangent frame and the valid mask
 *              (41 bytes a texel), plus the orco grid unless \a need_generated is false (53 bytes
 *              a texel): about 850 MiB at 4096, held only for as long as the bake runs.
 * \param padding_texels: how far the islands are grown outward by copying their nearest valid
 *                        texel, one ring a pass. A written map is read with bilinear filtering and
 *                        mipmaps, which would otherwise blend the empty side of every UV border
 *                        into the island as a seam; the preview samples nearest and passes 0.
 * \param need_generated: store the #CD_ORCO sample per texel. Only a Generated Gradient reads it,
 *                        and it is a third of the surface's memory, so a bake without one passes
 *                        false; the texture-space box alone still answers an undeformed surface.
 */
std::shared_ptr<const PaintMaterialCompositeSurface>
BKE_paint_layers_gradient_surface_build(const Object &object,
                                        const Mesh &mesh,
                                        const char *uv_map_name,
                                        int size,
                                        int padding_texels = 0,
                                        bool need_generated = true,
                                        int tile_number = 1001);

/**
 * The UDIM tile \a uv_map_name of \a mesh lives in, for #BKE_paint_layers_gradient_surface_build's
 * \a tile_number. Only a mesh whose UVs sit in exactly one tile (judged per triangle centroid)
 * names it; an empty mesh, a missing map, UVs outside the ten-column grid or several tiles answer
 * the base tile 1001, which is what a bake used before tiles were told apart.
 */
int BKE_paint_layers_gradient_surface_uv_tile(const Mesh &mesh, const char *uv_map_name);

/**
 * Every UDIM tile \a uv_map_name of \a mesh has a triangle in, ascending, for a bake that renders
 * one surface per tile. Unlike #BKE_paint_layers_gradient_surface_uv_tile a triangle owns every tile
 * its UV bounds reach (half-open, so an island that fills its tile owns that tile alone), because
 * the surface of a tile rasterizes whatever overlaps it.
 *
 * \param r_outside_udim: set when a triangle reaches outside the 10 x 10 tiles UDIM can name, or a
 *                        UV is not finite; the caller refuses the bake instead of baking a part.
 * \return the tile numbers, or the base tile alone for a missing map or a mesh without triangles.
 */
Vector<int> BKE_paint_layers_gradient_surface_uv_tiles(const Mesh &mesh,
                                                       const char *uv_map_name,
                                                       bool &r_outside_udim);

/**
 * The same answer for \a object's render UV map, from the mesh a bake surface is built from (the
 * evaluated one for an evaluated object). Base tile 1001 for a null or non-mesh object.
 */
int BKE_paint_layers_gradient_surface_object_tile(const Object *object);

/**
 * The identity a surface is keyed on: the object, the UV map, the resolution, the geometry the
 * surface would be rasterized from (positions, topology, the UV layer, the shading attributes the
 * normals read, plus the texture space a Generated coordinate reads) and the object's world
 * transform, because the stored normals are world-space.
 *
 * A bake keeps the identity it rendered a row from and compares it with this one, so an edit of the
 * mesh, of its UV layer, of its shading (sharp flags or custom normals) or a move/rotation of the
 * object invalidates the maps.
 *
 * Computed from the geometry's values, never from addresses or sharing versions: the depsgraph
 * rebuilds the evaluated mesh on every update, and an identity that moved with it would make a bake
 * (whose own tags cause an update) stale again as soon as it lands. The hash is cached per object
 * and recomputed only when the mesh was rebuilt or the transform moved.
 */
uint64_t BKE_paint_layers_gradient_surface_identity(const Object &object,
                                                   const Mesh &mesh,
                                                   const char *uv_map_name,
                                                   int size);

/**
 * Grow every rasterized island of a UV-space buffer outward by \a passes texels, one ring a pass:
 * each empty texel takes the data of its nearest valid neighbour, and the writes of a pass only
 * become sources in the next one, so the result does not depend on the traversal order.
 *
 * A written map is read with bilinear filtering and mipmaps; an empty texel beside an island would
 * otherwise blend into it as a dark or transparent seam. Edge neighbours go before diagonal ones,
 * which keeps a straight island border straight. Each pass is bounded by the current valid box, so
 * the cost follows the grown area, not the whole canvas.
 *
 * The one growth rule of the surface's position grids and of a projected map's colours, so a
 * bake's seams and the preview's agree.
 *
 * \param valid: one byte per texel, non-zero inside an island; padded texels are marked as well.
 * \param valid_min, valid_max: the box (inclusive) the valid texels lie in.
 * \param copy_texel: copies the payload of texel \a src to texel \a dst (row-major indices).
 * \return how many texels the padding filled.
 */
int64_t BKE_paint_composite_pad_islands(MutableSpan<uint8_t> valid,
                                        int width,
                                        int height,
                                        int passes,
                                        int2 valid_min,
                                        int2 valid_max,
                                        FunctionRef<void(int64_t dst, int64_t src)> copy_texel);

/**
 * The padding a map of \a size texels wide is grown by: enough for bilinear filtering and the first
 * mip levels, capped so a large canvas does not pay for a wide margin.
 */
inline int BKE_paint_composite_island_padding(const int size)
{
  return std::clamp(size / 64, 1, 16);
}

/**
 * The UV map the generated shader reads as `Texture Coordinate.UV`: the render-active/default map,
 * not the editable active one. Empty when the mesh has no UV map.
 */
StringRefNull BKE_paint_layers_gradient_uv_map_name(const Mesh &mesh);

/**
 * The texture-space box the shader's `Generated` coordinate is normalized by: its center and half
 * extent. A flat axis gets one unit of extent. Falls back to the bounds of \a object (nullable)
 * when the mesh's texture space is empty.
 *
 * \return false when neither gives a usable box.
 */
bool BKE_paint_layers_gradient_generated_box_get(const Object *object,
                                                 const Mesh &mesh,
                                                 float3 &r_location,
                                                 float3 &r_size);

/** An object-space \a position as the shader's `Generated` coordinate (0..1 over the box). */
bool BKE_paint_layers_gradient_generated_from_object(const Object *object,
                                                     const Mesh &mesh,
                                                     const float3 &position,
                                                     float3 &r_generated);

/** The inverse of #BKE_paint_layers_gradient_generated_from_object. */
bool BKE_paint_layers_gradient_generated_to_object(const Object *object,
                                                   const Mesh &mesh,
                                                   const float3 &generated,
                                                   float3 &r_position);

/**
 * The object-space point of \a uv on the render-active UV map. A point outside every island lands
 * on the nearest island point, so a line the user authored on the border of the UV square stays
 * reachable. \a mesh is the evaluated mesh the material is shaded on. Where islands overlap, the
 * first triangle in mesh order that contains \a uv wins.
 */
bool BKE_paint_layers_gradient_uv_to_object(const Mesh &mesh,
                                            const float2 &uv,
                                            float3 &r_object);

/**
 * The UV coordinate of the closest surface point to \a object. A point off the surface loses its
 * distance from the surface: the result is the UV of the nearest point that is on it.
 */
bool BKE_paint_layers_gradient_object_to_uv(const Mesh &mesh,
                                           const float3 &object,
                                           float2 &r_uv);

/** Drop every cached surface. For teardown, file load and a wholesale geometry change. */
void BKE_paint_layers_gradient_surface_cache_clear();

/** Drop the cached surfaces of one object, identified by #ID.session_uid. */
void BKE_paint_layers_gradient_surface_cache_clear_for_object(uint32_t object_session_uid);

}  // namespace blender
