/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/** \file
 * \ingroup bke
 *
 * The functions the generator table names: the CPU factors, defined beside the composite's
 * per-texel sample in `paint_material_composite_generator.cc`, and the GPU emissions, defined
 * beside the build dispatch in `paint_layers_generate_build_generator.cc`. Internal to the module
 * -- a consumer reads the table (#BKE_paint_layers_generator_find), never these -- and declared
 * here so the table's entries cannot name a function whose signature has drifted.
 */

#include "BKE_paint_layers_generator_registry.hh"

namespace blender {

/**
 * The CPU factor of one parametric generator, as the generator table's #cpu_factor names it: the
 * pattern's ramp position at \a coordinate, read from the composite's payload. Defined in
 * `paint_material_composite_generator.cc`, beside the node math they spell out; the registry's
 * entries point here.
 */
float paint_layer_generator_noise_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                             const float3 &coordinate);
float paint_layer_generator_voronoi_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                               const float3 &coordinate);
float paint_layer_generator_checker_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                               const float3 &coordinate);
float paint_layer_generator_brick_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                             const float3 &coordinate);
float paint_layer_generator_wave_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                            const float3 &coordinate);
float paint_layer_generator_scratches_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                                 const float3 &coordinate);
float paint_layer_generator_weave_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                             const float3 &coordinate);
float paint_layer_generator_grunge_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                              const float3 &coordinate);
/**
 * The Curvature's CPU factor: the baked atlas' R at the placed UV, bilinearly read with Extend,
 * then the mode's side of the half through the balance, the contrast and the inversion. The
 * payload's #PaintMaterialCompositeGradient::mesh_map_atlas is the buffer it reads.
 */
float paint_layer_generator_curvature_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                                 const float3 &coordinate);
/**
 * The plain mesh-map generators' CPU factors: the baked atlas read at the placed UV -- the scalar
 * atlas' R for the Ambient Occlusion and the Edge -- through the shared levels tail. The payload's
 * #PaintMaterialCompositeGradient::mesh_map_atlas is the buffer they read.
 */
float paint_layer_generator_ambient_occlusion_cpu_factor(
    const PaintMaterialCompositeGradient &gradient, const float3 &coordinate);
float paint_layer_generator_edge_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                            const float3 &coordinate);
/**
 * The Object Random's CPU factor: the baked Object ID atlas read at the placed UV, its per-object
 * RGB averaged to the stable grey, then the shared levels tail.
 */
float paint_layer_generator_object_random_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                                     const float3 &coordinate);
/**
 * The Facing's CPU factor: the baked world normal at the placed UV dotted with the row's
 * normalized direction, fallen off by the alignment, then the levels tail.
 */
float paint_layer_generator_facing_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                              const float3 &coordinate);
/**
 * The Position's CPU factor: the placed coordinate's own component walked from the range's start
 * to its end, then the levels tail. The one factor that reads no atlas.
 */
float paint_layer_generator_position_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                                const float3 &coordinate);
/**
 * The Thickness' CPU factor: the plain mesh-map read -- the baked atlas' R at the placed UV
 * through the shared levels tail. Defined beside the other plain mesh-map factors.
 */
float paint_layer_generator_thickness_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                                 const float3 &coordinate);
/**
 * The UV Border's CPU factor: the plain mesh-map read over the baked island distance. The row's
 * Invert (on by default) turns the distance into the border mask, so the default polarity matches
 * the reference UV Border Distance generator.
 */
float paint_layer_generator_uv_border_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                                 const float3 &coordinate);
/**
 * The compound generators' CPU factors: the baked atlas read through the kind's own stage -- the
 * Dirt's occluded side patched by the grunge, the Edge Wear's curvature side broken and weighted,
 * the Dust's facing settled -- each against the FBM noise the graph's own node evaluates.
 */
float paint_layer_generator_dirt_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                            const float3 &coordinate);
float paint_layer_generator_edge_wear_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                                 const float3 &coordinate);
float paint_layer_generator_dust_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                            const float3 &coordinate);
/**
 * The Magic's CPU factor: the shared pyramid's colour's mean, the Fac the node's own socket
 * gives, at the placed coordinate and the row's depth and distortion.
 */
float paint_layer_generator_magic_cpu_factor(const PaintMaterialCompositeGradient &gradient,
                                             const float3 &coordinate);

/**
 * The registry's #PaintLayerGeneratorInfo::own_color for the Voronoi: the cell colour the pattern
 * lays where its ramp would otherwise index, when its Output switch asks for it and its feature
 * has a colour to give. Defined beside the factors; false for every other setting.
 */
bool paint_layer_generator_voronoi_own_color(const PaintMaterialCompositeGradient &gradient,
                                             const float3 &coordinate,
                                             float r_rgba[4]);

namespace bke::paint_layers {

/**
 * The storage of the one shader node a single-node pattern is, from the row's schema: the node's
 * own switches (the noise type, the Voronoi feature and metric, the brick's offsets, the wave's
 * directions and profile, the Magic's depth) that are storage rather than socket values. Defined
 * in `paint_layers_generate_build_generator.cc`, beside the node's creation; the registry's
 * #PaintLayerGeneratorInfo::node_storage_init entries point here.
 */
void paint_layer_generator_noise_storage_init(bNode &pattern,
                                              const MaterialPaintLayer &layer,
                                              bool is_2d);
void paint_layer_generator_voronoi_storage_init(bNode &pattern,
                                                const MaterialPaintLayer &layer,
                                                bool is_2d);
void paint_layer_generator_brick_storage_init(bNode &pattern,
                                              const MaterialPaintLayer &layer,
                                              bool is_2d);
void paint_layer_generator_wave_storage_init(bNode &pattern,
                                             const MaterialPaintLayer &layer,
                                             bool is_2d);

/**
 * The GPU emission of the Gradient generator: the shared Gradient Factor group and the ColorRamp
 * nodes, built by the builder's own #PaintLayersTreeBuilder::gradient_source_emit.
 */
KindEmitResult paint_layer_generator_gradient_gpu_emit(PaintLayersTreeBuilder &builder,
                                                       const RowEmitContext &ctx);

/**
 * The GPU emissions of the six single-node patterns: each table entry names its own, and each
 * builds the placement chain and the one texture node its kind is, answering the ramp tail the
 * emissions share. A pattern is a height field like the Gradient, so every entry carries
 * #PAINT_LAYER_GENERATOR_NO_NORMAL the dispatch reads.
 */
KindEmitResult paint_layer_generator_noise_gpu_emit(PaintLayersTreeBuilder &builder,
                                                    const RowEmitContext &ctx);
KindEmitResult paint_layer_generator_voronoi_gpu_emit(PaintLayersTreeBuilder &builder,
                                                      const RowEmitContext &ctx);
KindEmitResult paint_layer_generator_checker_gpu_emit(PaintLayersTreeBuilder &builder,
                                                      const RowEmitContext &ctx);
KindEmitResult paint_layer_generator_brick_gpu_emit(PaintLayersTreeBuilder &builder,
                                                    const RowEmitContext &ctx);
KindEmitResult paint_layer_generator_wave_gpu_emit(PaintLayersTreeBuilder &builder,
                                                   const RowEmitContext &ctx);

/** The compound generators' emission: an instance of the kind's shared node group. */
KindEmitResult paint_layer_generator_scratches_gpu_emit(PaintLayersTreeBuilder &builder,
                                                        const RowEmitContext &ctx);
KindEmitResult paint_layer_generator_weave_gpu_emit(PaintLayersTreeBuilder &builder,
                                                    const RowEmitContext &ctx);
KindEmitResult paint_layer_generator_grunge_gpu_emit(PaintLayersTreeBuilder &builder,
                                                     const RowEmitContext &ctx);

/**
 * The node-group generator's emission: the compound shape against the row's own definition
 * (#MaterialPaintLayer::kind_tree), the placed coordinate into its `Coordinate`, the ramp reading
 * its `Fac`, the parameters riding the tree's own socket identifiers.
 */
KindEmitResult paint_layer_generator_node_group_gpu_emit(PaintLayersTreeBuilder &builder,
                                                         const RowEmitContext &ctx);

/**
 * The GPU emission of the Curvature generator: the baked atlas' Image Texture (Extend) over the
 * placed coordinate, the red of it taken through the mode's arithmetic -- the nodes the schema's
 * mode comment spells -- into the ramp tail the emissions share. No single texture node answers
 * it, so its entry names no #PaintLayerGeneratorInfo::shader_node_type.
 */
KindEmitResult paint_layer_generator_curvature_gpu_emit(PaintLayersTreeBuilder &builder,
                                                        const RowEmitContext &ctx);

/**
 * The GPU emissions of the plain mesh-map generators beside the Curvature: the baked atlas' Image
 * Texture (Extend) over the placed coordinate, the red of it through the levels into the ramp
 * tail.
 */
KindEmitResult paint_layer_generator_ambient_occlusion_gpu_emit(PaintLayersTreeBuilder &builder,
                                                               const RowEmitContext &ctx);
KindEmitResult paint_layer_generator_edge_gpu_emit(PaintLayersTreeBuilder &builder,
                                                   const RowEmitContext &ctx);
KindEmitResult paint_layer_generator_object_random_gpu_emit(PaintLayersTreeBuilder &builder,
                                                            const RowEmitContext &ctx);
KindEmitResult paint_layer_generator_facing_gpu_emit(PaintLayersTreeBuilder &builder,
                                                     const RowEmitContext &ctx);
/**
 * The GPU emission of the Position generator: the placed coordinate separated, its row axis
 * walked from the range's start to its end through a clamped divide, then the shared levels into
 * the ramp tail. Reads no atlas.
 */
KindEmitResult paint_layer_generator_position_gpu_emit(PaintLayersTreeBuilder &builder,
                                                       const RowEmitContext &ctx);

/**
 * The GPU emission of the Thickness generator: the same plain mesh-map shape as the Ambient
 * Occlusion and the Edge, over the baked Thickness atlas.
 */
KindEmitResult paint_layer_generator_thickness_gpu_emit(PaintLayersTreeBuilder &builder,
                                                        const RowEmitContext &ctx);

/**
 * The GPU emission of the UV Border generator: the same plain mesh-map shape as the Thickness,
 * over the baked UV Border atlas; the row's Invert carries the border-mask polarity.
 */
KindEmitResult paint_layer_generator_uv_border_gpu_emit(PaintLayersTreeBuilder &builder,
                                                        const RowEmitContext &ctx);

KindEmitResult paint_layer_generator_dirt_gpu_emit(PaintLayersTreeBuilder &builder,
                                                   const RowEmitContext &ctx);
KindEmitResult paint_layer_generator_edge_wear_gpu_emit(PaintLayersTreeBuilder &builder,
                                                        const RowEmitContext &ctx);
KindEmitResult paint_layer_generator_dust_gpu_emit(PaintLayersTreeBuilder &builder,
                                                   const RowEmitContext &ctx);
/**
 * The Magic's storage: the pyramid's depth, the node's own switch. And the emission: the
 * single-node pattern's Fac over the ramp tail, the Noise's own shape.
 */
void paint_layer_generator_magic_storage_init(bNode &pattern,
                                              const MaterialPaintLayer &layer,
                                              bool is_2d);
KindEmitResult paint_layer_generator_magic_gpu_emit(PaintLayersTreeBuilder &builder,
                                                    const RowEmitContext &ctx);

}  // namespace bke::paint_layers
}  // namespace blender
