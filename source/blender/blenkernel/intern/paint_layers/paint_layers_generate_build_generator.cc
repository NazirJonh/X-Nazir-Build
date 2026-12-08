/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * The GPU emission of the Paint Layers generators: what a generator row lays as the source of a
 * channel, built inside the row's own group. The dispatch goes through the generator table
 * (#BKE_paint_layers_generator_of), so an emission here is one of the two functions a generator
 * registers; the CPU factor, its counterpart, lives beside the composite. The Gradient builds its
 * factor group node by node; the single-node patterns build the placement chain and one texture
 * node, and the shape the two answer is the same ramp tail.
 */

#include "BKE_paint_layers_generate.hh"
#include "BKE_paint_layers_generator.hh"

#include "BLI_listbase.h"
#include "BLI_math_base.h"
#include "BLI_math_vector.h"
#include "BLI_string.h"
#include "BLI_string_utf8.h"
#include "BLI_ustring.hh"
#include "BLI_uuid.h"

#include "BKE_lib_id.hh"
#include "BKE_mesh_maps.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BKE_node_tree_interface.hh"
#include "BKE_paint.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_generator_registry.hh"
#include "BKE_paint_layers_node_group.hh"
#include "BKE_paint_material_composite.hh"

#include "NOD_socket.hh"

#include "DNA_material_types.h"
#include "DNA_node_tree_interface_types.h"
#include "DNA_node_types.h"

#include "paint_layers_generate_build_intern.hh"
#include "paint_layers_generate_intern.hh"
#include "paint_layers_generate_layout.hh"
#include "paint_layers_generator_registry_intern.hh"
#include "paint_layers_intern.hh"
#include "paint_material_generator_group_ids.hh"

namespace blender {
namespace bke::paint_layers {

/** A Math node's own Value output, or the empty output the caller discards on. */
static NodeOutput generator_math_out(bNode *node)
{
  return (node != nullptr) ? NodeOutput{node, socket_out(*node, "Value")} : NodeOutput{};
}

/* -------------------------------------------------------------------- */
/** \name Generator dispatch
 *
 * The one place the chain asks which generator a row is. The table answers, so an emission below
 * never branches on a subtype and a new generator never adds one here: a parametric generator adds
 * its per-subtype emission under the Gradient one below, and no other build translation unit grows
 * a branch.
 * \{ */

KindEmitResult PaintLayersTreeBuilder::generator_source_emit(const RowEmitContext &ctx)
{
  const PaintLayerGeneratorInfo *generator = BKE_paint_layers_generator_of(ctx.layer);
  if (generator == nullptr) {
    return {};
  }
  /* The gates the emission need not answer for: a generator flagged out of a channel is skipped
   * before its nodes are asked for, exactly as the CPU description skips it. */
  if ((generator->flags & PAINT_LAYER_GENERATOR_NO_NORMAL) != 0 &&
      ctx.channel == PAINT_MATERIAL_CHANNEL_NORMAL)
  {
    return {};
  }
  if (generator->gpu_emit == nullptr) {
    /* The table knows the kind before its emission lands: a generator registered with the CPU
     * factor alone lays nothing in the graph yet. */
    return {};
  }
  return generator->gpu_emit(*this, ctx);
}

KindEmitResult paint_layer_generator_gradient_gpu_emit(PaintLayersTreeBuilder &builder,
                                                       const RowEmitContext &ctx)
{
  return builder.gradient_source_emit(ctx);
}

/**
 * The ramp emission of a pattern wrapped in the shared global tail: \a factor_at rebuilds the
 * pattern factor at a raw-coordinate offset for the 9-tap blur, and the finished factor is
 * range-remapped and inverted before the ramp. At a zero blur the helper reads \a pattern as it is
 * and lays no tap nodes.
 */
static KindEmitResult generator_global_emit(
    PaintLayersTreeBuilder &builder,
    const RowEmitContext &ctx,
    const GeneratorFactor &pattern,
    FunctionRef<GeneratorFactor(const NodeOutput &offset)> factor_at)
{
  Vector<bNode *> nodes_made;
  const NodeOutput factor = builder.generator_global_tail_ensure(
      ctx.tree,
      ctx.group,
      ctx.layer,
      pattern.factor,
      [&](const NodeOutput &offset) -> NodeOutput { return factor_at(offset).factor; },
      nodes_made);
  if (factor.socket == nullptr) {
    return {};
  }
  GeneratorFactor wrapped;
  wrapped.factor = factor;
  wrapped.color = pattern.color;
  return builder.generator_ramp_emit(ctx, wrapped);
}

/* The six single-node patterns: each entry of the table names its own emission, and the six
 * share the shape of one -- the pattern's factor over the ramp the channel reads -- with only the
 * answer the pattern's own node gives differing. The Voronoi branches once more, for the cell
 * colour it lays instead of an index into the band. */

/** The emission of a pattern whose node answers with one float socket: the Noise, the Checker and
 * the Wave, whose `Fac` is the grey the channel's ramp is indexed with. */
static KindEmitResult generator_fac_pattern_gpu_emit(PaintLayersTreeBuilder &builder,
                                                     const RowEmitContext &ctx)
{
  const GeneratorFactor pattern = builder.generator_pattern_factor_ensure(
      ctx.tree, ctx.group, ctx.layer, "Fac");
  if (pattern.factor.socket == nullptr) {
    return {};
  }
  return generator_global_emit(
      builder,
      ctx,
      pattern,
      [&](const NodeOutput &offset) {
        return builder.generator_pattern_factor_ensure(
            ctx.tree, ctx.group, ctx.layer, "Fac", &offset);
      });
}

KindEmitResult paint_layer_generator_noise_gpu_emit(PaintLayersTreeBuilder &builder,
                                                    const RowEmitContext &ctx)
{
  return generator_fac_pattern_gpu_emit(builder, ctx);
}

KindEmitResult paint_layer_generator_checker_gpu_emit(PaintLayersTreeBuilder &builder,
                                                      const RowEmitContext &ctx)
{
  return generator_fac_pattern_gpu_emit(builder, ctx);
}

KindEmitResult paint_layer_generator_wave_gpu_emit(PaintLayersTreeBuilder &builder,
                                                   const RowEmitContext &ctx)
{
  return generator_fac_pattern_gpu_emit(builder, ctx);
}

KindEmitResult paint_layer_generator_magic_gpu_emit(PaintLayersTreeBuilder &builder,
                                                    const RowEmitContext &ctx)
{
  return generator_fac_pattern_gpu_emit(builder, ctx);
}

KindEmitResult paint_layer_generator_brick_gpu_emit(PaintLayersTreeBuilder &builder,
                                                    const RowEmitContext &ctx)
{
  const GeneratorFactor pattern = builder.generator_brick_factor_ensure(ctx.tree,
                                                                        ctx.group,
                                                                        ctx.layer);
  if (pattern.factor.socket == nullptr) {
    return {};
  }
  return generator_global_emit(builder,
                               ctx,
                               pattern,
                               [&](const NodeOutput &offset) {
                                 return builder.generator_brick_factor_ensure(
                                     ctx.tree, ctx.group, ctx.layer, &offset);
                               });
}

KindEmitResult paint_layer_generator_voronoi_gpu_emit(PaintLayersTreeBuilder &builder,
                                                      const RowEmitContext &ctx)
{
  const GeneratorFactor pattern = builder.generator_voronoi_factor_ensure(ctx.tree,
                                                                         ctx.group,
                                                                         ctx.layer);
  if (pattern.factor.socket == nullptr) {
    return {};
  }
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
      eMaterialPaintChannel(ctx.channel));
  if (info.is_color && pattern.color.socket != nullptr &&
      paint_layer_generator_has_own_color(ctx.layer))
  {
    return builder.generator_own_color_emit(ctx, pattern);
  }
  return generator_global_emit(builder,
                               ctx,
                               pattern,
                               [&](const NodeOutput &offset) {
                                 return builder.generator_voronoi_factor_ensure(
                                     ctx.tree, ctx.group, ctx.layer, &offset);
                               });
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Gradient emission
 *
 * The shared Gradient Factor group instance and the ColorRamp nodes the row's channels read. The
 * factor is shared by every channel of the row, the colour ramp by every colour channel and a
 * scalar channel keeps a value ramp of its own, so the nodes live in the builder's caches.
 * \{ */

/** The row whose projection frame a gradient reads: the row itself, or the owner of a mask item
 * (the mask hangs on the row's stack, so the decal frame the row applies is the one it follows). */
static const MaterialPaintLayer *gradient_projection_row(const Material &ma,
                                                         const MaterialPaintLayer &layer)
{
  if (layer.role != MA_PAINT_LAYER_ROLE_MASK_ITEM) {
    return &layer;
  }
  const MaterialPaintLayer *owner = nullptr;
  BKE_paint_layers_foreach(
      ma, [&](const MaterialPaintLayer &row, const MaterialPaintLayer * /*parent*/) -> bool {
        owner = (BLI_findindex(&row.mask_stack, &layer) != -1) ? &row : owner;
        return owner == nullptr;
      });
  return owner;
}
NodeOutput PaintLayersTreeBuilder::gradient_factor_ensure(bNodeTree &tree,
                                                          LayerGroup &group,
                                                          const MaterialPaintLayer &layer)
{
  if (const NodeOutput *cached = gradient_factors_.lookup_ptr(&layer)) {
    return *cached;
  }
  BLI_assert(layer.gradient != nullptr);
  if (ctx_.gradient_group == nullptr || tree.typeinfo == nullptr ||
      tree.typeinfo->group_idname == nullptr)
  {
    return {};
  }
  bNode *instance = bke::node_add_node(nullptr, tree, tree.typeinfo->group_idname);
  if (instance == nullptr) {
    return {};
  }
  instance->id = &ctx_.gradient_group->id;
  id_us_plus(&ctx_.gradient_group->id);
  STRNCPY_UTF8(instance->label, "Gradient Factor");
  nodes::update_node_declaration_and_sockets(tree, *instance);
  grid_.place(*instance, layout::Column::Source, 0);

  const auto discard = [&]() -> NodeOutput {
    bke::node_remove_node(nullptr, tree, *instance, true, false);
    return {};
  };

  /* The group's Coordinate input reads the Texture Coordinate output the row's space names: UV
   * rows pass (u, v, 0), Object rows object-space coordinates, Generated rows normalized ones. The
   * caller has already checked the payload (#gradient_source_emit). */
  bNode *coord = this->uv_coordinate_ensure(tree);
  bNodeSocket *coordinate = (coord != nullptr) ?
                                this->gradient_coordinate_socket(*coord, *layer.gradient) :
                                nullptr;
  /* The link has to name the node that owns #coordinate, which the projected read replaces. */
  bNode *coordinate_node = coord;
  if (coordinate != nullptr && layer.gradient->space == MA_PAINT_LAYER_GRADIENT_SPACE_UV) {
    /* A UV line under a projected row reads the frame's projected UV instead of the surface's, so
     * a gradient mask follows the decal frame. The frame is the mask item's owner row's; either
     * way the projection nodes live in this same group tree. */
    const MaterialPaintLayer *row = gradient_projection_row(ma_, layer);
    if (row != nullptr && BKE_paint_layers_projection_applies(ma_, *row)) {
      Vector<bNode *> made;
      if (ProjectionNodes *projection = this->projection_nodes_ensure(tree, *row, made)) {
        if (projection->uv[0] != nullptr) {
          if (bNodeSocket *projected = socket_out(*projection->uv[0], "Vector")) {
            coordinate = projected;
            coordinate_node = projection->uv[0];
          }
        }
      }
    }
  }
  bNodeSocket *coordinate_in = bke::node_find_socket(
      *instance, SOCK_IN, UString::from_ptr_noinline(GRADIENT_GROUP_ID_COORDINATE));
  if (coord == nullptr || coordinate == nullptr || coordinate_in == nullptr) {
    return discard();
  }
  bke::node_add_link(tree, *coordinate_node, *coordinate, *instance, *coordinate_in);

  struct GradientInput {
    Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> *inputs;
    const char *identifier;
  };
  const GradientInput inputs[5] = {
      {&gradient_start_inputs_, GRADIENT_GROUP_ID_START},
      {&gradient_end_inputs_, GRADIENT_GROUP_ID_END},
      {&gradient_midpoint_inputs_, GRADIENT_GROUP_ID_MIDPOINT},
      {&gradient_type_inputs_, GRADIENT_GROUP_ID_TYPE},
      {&gradient_repeat_inputs_, GRADIENT_GROUP_ID_REPEAT},
  };
  for (const GradientInput &input : inputs) {
    bNodeTreeInterfaceSocket *const *iface = input.inputs->lookup_ptr(&layer);
    bNodeSocket *source = (iface != nullptr) ?
                              this->group_input_socket(group, **iface) :
                              nullptr;
    bNodeSocket *target = bke::node_find_socket(
        *instance, SOCK_IN, UString::from_ptr_noinline(input.identifier));
    if (source == nullptr || target == nullptr) {
      return discard();
    }
    bke::node_add_link(tree, *group.group_input, *source, *instance, *target);
  }

  bNodeSocket *factor = bke::node_find_socket(
      *instance, SOCK_OUT, UString::from_ptr_noinline(GRADIENT_GROUP_ID_FACTOR));
  if (factor == nullptr) {
    return discard();
  }
  const NodeOutput out{instance, factor};
  gradient_factors_.add(&layer, out);
  return out;
}

/** A ColorRamp node holding a copy of \a band, or null when the node cannot be made. */
static bNode *generator_ramp_node_add(bNodeTree &tree, const ColorBand &band)
{
  bNode *ramp = bke::node_add_static_node(nullptr, tree, SH_NODE_VALTORGB);
  if (ramp == nullptr || ramp->storage == nullptr) {
    return nullptr;
  }
  *static_cast<ColorBand *>(ramp->storage) = band;
  return ramp;
}

bNode *PaintLayersTreeBuilder::generator_ramp_ensure(bNodeTree &tree,
                                                     const MaterialPaintLayer &layer,
                                                     const int channel)
{
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
      eMaterialPaintChannel(channel));
  /* Every colour channel shares the row's ramp node; a scalar channel has one of its own. */
  if (info.is_color) {
    if (bNode **cached = generator_ramps_.lookup_ptr(&layer)) {
      return *cached;
    }
    /* A Gradient carries its band in its payload; the others in the row's ramp, which the kind's
     * Ramp parameter ensured. The kind decides, not the payload a row may keep from a Gradient it
     * was switched away from -- the same rule the CPU's band lookup goes by. Without either, the
     * row lays no colour and the CPU lays a grey of the factor, so the row is left out of the
     * graph rather than disagreeing. */
    const ColorBand *band = (paint_layer_generator_kind_of(layer) ==
                             MA_PAINT_LAYER_GENERATOR_GRADIENT) ?
                                ((layer.gradient != nullptr) ? &layer.gradient->ramp : nullptr) :
                                BKE_paint_layers_ramp_get(layer);
    if (band == nullptr) {
      return nullptr;
    }
    bNode *ramp = generator_ramp_node_add(tree, *band);
    if (ramp == nullptr) {
      return nullptr;
    }
    ramp_node_key_set(*ramp, layer, -1);
    grid_.place(*ramp, layout::Column::Source, 1);
    generator_ramps_.add(&layer, ramp);
    return ramp;
  }

  if (Map<int, bNode *> *by_channel = generator_scalar_ramps_.lookup_ptr(&layer)) {
    if (bNode **cached = by_channel->lookup_ptr(channel)) {
      return *cached;
    }
  }
  const MaterialPaintLayerChannel *record = paint_layer_channel_find(layer, channel);
  if (record == nullptr || record->gradient_ramp == nullptr) {
    return nullptr;
  }
  bNode *ramp = generator_ramp_node_add(tree, *record->gradient_ramp);
  if (ramp == nullptr) {
    return nullptr;
  }
  ramp_node_key_set(*ramp, layer, channel);
  grid_.place_extra(*ramp);
  generator_scalar_ramps_.lookup_or_add_default(&layer).add(channel, ramp);
  return ramp;
}

KindEmitResult PaintLayersTreeBuilder::gradient_source_emit(const RowEmitContext &ctx)
{
  bNodeTree &tree = ctx.tree;
  LayerGroup &group = ctx.group;
  const MaterialPaintLayerGradient *gradient = ctx.layer.gradient;
  if (gradient == nullptr) {
    return {};
  }
  if (ctx.channel == PAINT_MATERIAL_CHANNEL_NORMAL) {
    return {};
  }
  const NodeOutput factor = this->gradient_factor_ensure(tree, group, ctx.layer);
  if (factor.socket == nullptr) {
    return {};
  }
  return this->generator_ramp_emit(ctx, {factor, {}});
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Generator coordinates
 *
 * The Texture Coordinate output a generator's space names. The Gradient's factor group reads it
 * through the payload's own wrapper, the patterns through the space their schema stores, so the
 * one switch answers both.
 * \{ */

bNodeSocket *PaintLayersTreeBuilder::generator_coordinate_socket(bNode &coord, const int space)
{
  switch (eMaterialPaintLayerGradientSpace(space)) {
    case MA_PAINT_LAYER_GRADIENT_SPACE_OBJECT:
      return socket_out(coord, "Object");
    case MA_PAINT_LAYER_GRADIENT_SPACE_GENERATED:
      return socket_out(coord, "Generated");
    case MA_PAINT_LAYER_GRADIENT_SPACE_UV:
      break;
  }
  /* An unknown space is the safe UV default, not a discarded row. */
  return socket_out(coord, "UV");
}

bNodeSocket *PaintLayersTreeBuilder::gradient_coordinate_socket(
    bNode &coord, const MaterialPaintLayerGradient &gradient)
{
  /* The Gradient keeps the payload's space against the shared switch, so its factor group reads
   * the coordinate its own wording names; the graph it builds is unchanged. */
  return this->generator_coordinate_socket(coord, int(gradient.space));
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Pattern emission
 *
 * The single-node generators: a Noise, a Voronoi, a Checker, a Brick or a Wave reads its placed
 * coordinate through one texture node, whose parameters the row group's value inputs feed. The
 * build and the ramp tail are shared; what a generator registers is its emission, the one function
 * that answers its node's own shape of a factor, and the storage the row's schema decides.
 * \{ */

/**
 * The storage of the pattern's node, from the row's schema: the choices that are the node's own
 * switches rather than socket values, written between the node's creation and its declaration
 * update. The registry entries name these, one per single-node kind that has storage to write.
 */

void paint_layer_generator_noise_storage_init(bNode &pattern,
                                              const MaterialPaintLayer &layer,
                                              const bool is_2d)
{
  NodeTexNoise &tex = *static_cast<NodeTexNoise *>(pattern.storage);
  tex.dimensions = is_2d ? 2 : 3;
  tex.type = uint8_t(int(paint_layer_kind_param_get(layer, PAINT_LAYER_GEN_NOISE_TYPE)));
  tex.normalize = uint8_t(paint_layer_kind_param_get(layer, PAINT_LAYER_GEN_NOISE_NORMALIZE) !=
                          0.0f);
}

void paint_layer_generator_voronoi_storage_init(bNode &pattern,
                                                const MaterialPaintLayer &layer,
                                                const bool is_2d)
{
  NodeTexVoronoi &tex = *static_cast<NodeTexVoronoi *>(pattern.storage);
  tex.dimensions = is_2d ? 2 : 3;
  tex.feature = int(paint_layer_kind_param_get(layer, PAINT_LAYER_GEN_VORONOI_FEATURE));
  tex.distance = int(paint_layer_kind_param_get(layer, PAINT_LAYER_GEN_VORONOI_DISTANCE));
}

void paint_layer_generator_brick_storage_init(bNode &pattern,
                                              const MaterialPaintLayer &layer,
                                              const bool /*is_2d*/)
{
  NodeTexBrick &tex = *static_cast<NodeTexBrick *>(pattern.storage);
  /* The two offsets are the node's own switches, not sockets: they choose the shape of the
   * answer rather than weigh it. */
  tex.offset = paint_layer_kind_param_get(layer, PAINT_LAYER_GEN_BRICK_OFFSET);
  tex.offset_freq = int(paint_layer_kind_param_get(layer, PAINT_LAYER_GEN_BRICK_OFFSET_FREQUENCY));
  tex.squash = paint_layer_kind_param_get(layer, PAINT_LAYER_GEN_BRICK_SQUASH);
  tex.squash_freq = int(paint_layer_kind_param_get(layer, PAINT_LAYER_GEN_BRICK_SQUASH_FREQUENCY));
}

void paint_layer_generator_wave_storage_init(bNode &pattern,
                                             const MaterialPaintLayer &layer,
                                             const bool /*is_2d*/)
{
  NodeTexWave &tex = *static_cast<NodeTexWave *>(pattern.storage);
  tex.wave_type = int(paint_layer_kind_param_get(layer, PAINT_LAYER_GEN_WAVE_TYPE));
  tex.bands_direction = int(
      paint_layer_kind_param_get(layer, PAINT_LAYER_GEN_WAVE_BANDS_DIRECTION));
  tex.rings_direction = int(
      paint_layer_kind_param_get(layer, PAINT_LAYER_GEN_WAVE_RINGS_DIRECTION));
  tex.wave_profile = int(paint_layer_kind_param_get(layer, PAINT_LAYER_GEN_WAVE_PROFILE));
}

void paint_layer_generator_magic_storage_init(bNode &pattern,
                                              const MaterialPaintLayer &layer,
                                              const bool /*is_2d*/)
{
  NodeTexMagic &tex = *static_cast<NodeTexMagic *>(pattern.storage);
  tex.depth = clamp_i(int(paint_layer_kind_param_get(layer, PAINT_LAYER_GEN_MAGIC_DEPTH)), 0, 10);
}

/**
 * The pattern's texture node of \a info's kind, its storage already holding the choices the row's
 * schema makes and its sockets re-derived from the storage, so a socket the signature leaves out
 * for the feature chosen now is absent rather than dead. \a r_vector receives the Vector input the
 * placed coordinate links into. Null when the node cannot be made.
 */
static bNode *generator_pattern_node_add(bNodeTree &tree,
                                         const MaterialPaintLayer &layer,
                                         const PaintLayerGeneratorInfo &info,
                                         const int space,
                                         bNodeSocket **r_vector)
{
  bNode *pattern = bke::node_add_static_node(nullptr, tree, info.shader_node_type);
  if (pattern == nullptr || pattern->storage == nullptr) {
    return nullptr;
  }
  if (info.node_storage_init != nullptr) {
    info.node_storage_init(*pattern, layer, space == MA_PAINT_LAYER_GRADIENT_SPACE_UV);
  }
  nodes::update_node_declaration_and_sockets(tree, *pattern);
  *r_vector = socket_in(*pattern, "Vector");
  return *r_vector != nullptr ? pattern : nullptr;
}

/**
 * The grey the pattern's colour answer carries, exactly the value the node writes into every
 * channel of it: the red of the colour, which is what the CPU composite indexes its ramp with. A
 * Separate Color node rather than a RGB to BW one, because the sum of that node's own coefficients
 * is not one in a float and would drift from the texel by an ulp.
 */
static NodeOutput generator_grey_of_color(bNodeTree &tree,
                                          layout::LayoutGrid &grid,
                                          Vector<bNode *> &r_nodes,
                                          const NodeOutput color)
{
  bNode *separate = bke::node_add_static_node(nullptr, tree, SH_NODE_SEPARATE_COLOR);
  bNodeSocket *in = (separate != nullptr) ? socket_in(*separate, "Color") : nullptr;
  bNodeSocket *red = (separate != nullptr) ? socket_out(*separate, "Red") : nullptr;
  if (separate == nullptr || in == nullptr || red == nullptr) {
    if (separate != nullptr) {
      bke::node_remove_node(nullptr, tree, *separate, true, false);
    }
    return {};
  }
  grid.place_extra(*separate);
  r_nodes.append(separate);
  bke::node_add_link(tree, *color.node, *color.socket, *separate, *in);
  return {separate, red};
}

/** A constant one -- the coverage a pattern that lays a colour of its own always has. */
static bNode *constant_one_node_add(bNodeTree &tree,
                                    layout::LayoutGrid &grid,
                                    bNodeSocket **r_value)
{
  *r_value = nullptr;
  bNode *one = bke::node_add_static_node(nullptr, tree, SH_NODE_VALUE);
  bNodeSocket *out = (one != nullptr) ? socket_out(*one, "Value") : nullptr;
  if (out == nullptr) {
    if (one != nullptr) {
      bke::node_remove_node(nullptr, tree, *one, true, false);
    }
    return nullptr;
  }
  if (out->default_value != nullptr) {
    static_cast<bNodeSocketValueFloat *>(out->default_value)->value = 1.0f;
  }
  grid.place_extra(*one);
  *r_value = out;
  return one;
}

bNode *PaintLayersTreeBuilder::generator_placed_coordinate_ensure(
    bNodeTree &tree,
    LayerGroup &group,
    const MaterialPaintLayer &layer,
    const int space,
    Vector<bNode *> &r_nodes_made,
    const NodeOutput *raw_offset)
{
  /* A kind that does not place reads its raw coordinate: the atlas lives in the stack's UV and the
   * pattern's own transform applies its sliders itself. The pass-through keeps the Vector output
   * every caller links, without a mapping chain the placement could still drive. */
  const PaintLayerGeneratorInfo *info = BKE_paint_layers_generator_of(layer);
  if (info != nullptr && (info->flags & PAINT_LAYER_GENERATOR_NO_PLACEMENT) != 0) {
    bNode *coord = this->uv_coordinate_ensure(tree);
    bNodeSocket *coordinate = (coord != nullptr) ?
                                  this->generator_coordinate_socket(*coord, space) :
                                  nullptr;
    if (coordinate == nullptr) {
      return nullptr;
    }
    /* A global-blur tap shifts the raw coordinate before the pattern's own transform, so the
     * atlas/UV read and the compound noise both move with it. */
    return vector_math_node_add(tree,
                                grid_,
                                r_nodes_made,
                                NODE_VECTOR_MATH_ADD,
                                {coord, coordinate},
                                (raw_offset != nullptr) ? *raw_offset : NodeOutput{});
  }
  const auto placement_socket = [&](const Map<const MaterialPaintLayer *,
                                              bNodeTreeInterfaceSocket *> &inputs) -> bNodeSocket *
  {
    const bNodeTreeInterfaceSocket *const *iface = inputs.lookup_ptr(&layer);
    return (iface != nullptr && *iface != nullptr) ? this->group_input_socket(group, **iface) :
                                                     nullptr;
  };
  /* The coordinate the pattern reads: the space's own output, turned, sheared and moved by the
   * placement, then shifted by the seed. The mapping chain is the row mapping's own shape, so the
   * turn is a Vector Rotate in front of a Point Mapping and the two add in that order -- the order
   * #paint_layer_generator_coordinate applies them. The seed rides after, because it is a third
   * term of the same sum and the CPU adds it last. */
  bNode *coord = this->uv_coordinate_ensure(tree);
  bNodeSocket *coordinate = (coord != nullptr) ? this->generator_coordinate_socket(*coord, space) :
                                                 nullptr;
  bNodeSocket *offset = placement_socket(generator_offset_inputs_);
  bNodeSocket *scale = placement_socket(generator_scale_inputs_);
  bNodeSocket *rotation = placement_socket(generator_rotation_inputs_);
  if (coord == nullptr || coordinate == nullptr || offset == nullptr || scale == nullptr ||
      rotation == nullptr)
  {
    return nullptr;
  }
  /* A global-blur tap shifts the raw coordinate before the placement, so the pattern is sampled at
   * the offset in its own space rather than at a moved placed point. */
  bNode *raw_node = coord;
  bNodeSocket *raw_socket = coordinate;
  if (raw_offset != nullptr && raw_offset->socket != nullptr) {
    bNode *shifted = vector_math_node_add(
        tree, grid_, r_nodes_made, NODE_VECTOR_MATH_ADD, {coord, coordinate}, *raw_offset);
    bNodeSocket *shifted_out = (shifted != nullptr) ? socket_out(*shifted, "Vector") : nullptr;
    if (shifted_out == nullptr) {
      return nullptr;
    }
    raw_node = shifted;
    raw_socket = shifted_out;
  }
  const MappingChain chain = mapping_chain_add(
      tree, *raw_node, *raw_socket, group.group_input, offset, scale, rotation);
  if (chain.rotate == nullptr || chain.mapping == nullptr) {
    return nullptr;
  }
  grid_.place_extra(*chain.rotate);
  grid_.place_extra(*chain.mapping);
  r_nodes_made.append(chain.rotate);
  r_nodes_made.append(chain.mapping);
  if (socket_out(*chain.mapping, "Vector") == nullptr) {
    return nullptr;
  }

  const float3 seed = paint_layer_generator_seed_offset(
      int(paint_layer_kind_param_get(layer, PAINT_LAYER_GEN_SEED)));
  bNode *shifted = vector_math_node_add(tree,
                                        grid_,
                                        r_nodes_made,
                                        NODE_VECTOR_MATH_ADD,
                                        {chain.mapping, socket_out(*chain.mapping, "Vector")},
                                        {});
  bNodeSocket *seed_in = (shifted != nullptr) ? socket_in(*shifted, "Vector_001") : nullptr;
  if (shifted == nullptr || seed_in == nullptr || seed_in->default_value == nullptr) {
    return nullptr;
  }
  const float seed_value[3] = {seed.x, seed.y, seed.z};
  copy_v3_v3(static_cast<bNodeSocketValueVector *>(seed_in->default_value)->value, seed_value);
  return shifted;
}

bNode *PaintLayersTreeBuilder::generator_pattern_build(bNodeTree &tree,
                                                       LayerGroup &group,
                                                       const MaterialPaintLayer &layer,
                                                       Vector<bNode *> &r_nodes_made,
                                                       const NodeOutput *raw_offset)
{
  /* A row whose kind schema this build does not know has no pattern to make: the same skip the
   * composite applies, and the same "visible but empty" state. */
  const PaintLayerKindInfo *schema = paint_layer_kind_of(layer);
  const PaintLayerGeneratorInfo *info = BKE_paint_layers_generator_of(layer);
  if (schema == nullptr || info == nullptr) {
    return nullptr;
  }
  const int space = paint_layer_generator_space_of(layer);

  bNode *placed_node = this->generator_placed_coordinate_ensure(
      tree, group, layer, space, r_nodes_made, raw_offset);
  bNodeSocket *placed = (placed_node != nullptr) ? socket_out(*placed_node, "Vector") : nullptr;
  if (placed == nullptr) {
    return nullptr;
  }

  bNodeSocket *vector_in = nullptr;
  bNode *pattern = generator_pattern_node_add(tree, layer, *info, space, &vector_in);
  if (pattern == nullptr) {
    return nullptr;
  }
  grid_.place(*pattern, layout::Column::Source, 0);
  r_nodes_made.append(pattern);
  bke::node_add_link(tree, *placed_node, *placed, *pattern, *vector_in);

  /* Every parameter the node reads through a socket of its own comes from the row group, so an
   * edit of one is a value the sync writes in place. */
  Map<int, bNodeTreeInterfaceSocket *> *by_param = generator_param_inputs_.lookup_ptr(&layer);
  if (by_param == nullptr) {
    return nullptr;
  }
  for (const int i : IndexRange(schema->params_num)) {
    const char *socket_name = paint_layer_generator_param_socket(layer, i);
    if (socket_name == nullptr) {
      continue;
    }
    bNodeTreeInterfaceSocket *const *iface = by_param->lookup_ptr(i);
    bNodeSocket *value = (iface != nullptr && *iface != nullptr) ?
                            this->group_input_socket(group, **iface) :
                            nullptr;
    bNodeSocket *target = socket_in(*pattern, socket_name);
    if (value == nullptr || target == nullptr) {
      return nullptr;
    }
    bke::node_add_link(tree, *group.group_input, *value, *pattern, *target);
  }
  return pattern;
}

GeneratorFactor PaintLayersTreeBuilder::generator_pattern_factor_ensure(
    bNodeTree &tree,
    LayerGroup &group,
    const MaterialPaintLayer &layer,
    const char *factor_socket,
    const NodeOutput *raw_offset)
{
  if (raw_offset == nullptr) {
    if (const GeneratorFactor *cached = generator_factors_.lookup_ptr(&layer)) {
      return *cached;
    }
  }
  Vector<bNode *> nodes_made;
  const auto discard = [&]() -> GeneratorFactor {
    this->nodes_discard(tree, nodes_made);
    return {};
  };

  bNode *pattern = this->generator_pattern_build(tree, group, layer, nodes_made, raw_offset);
  if (pattern == nullptr) {
    return discard();
  }
  GeneratorFactor out;
  out.factor = {pattern, socket_out(*pattern, factor_socket)};
  if (out.factor.socket == nullptr) {
    return discard();
  }
  if (raw_offset == nullptr) {
    generator_factors_.add(&layer, out);
  }
  return out;
}

GeneratorFactor PaintLayersTreeBuilder::generator_brick_factor_ensure(
    bNodeTree &tree, LayerGroup &group, const MaterialPaintLayer &layer, const NodeOutput *raw_offset)
{
  if (raw_offset == nullptr) {
    if (const GeneratorFactor *cached = generator_factors_.lookup_ptr(&layer)) {
      return *cached;
    }
  }
  Vector<bNode *> nodes_made;
  const auto discard = [&]() -> GeneratorFactor {
    this->nodes_discard(tree, nodes_made);
    return {};
  };

  bNode *pattern = this->generator_pattern_build(tree, group, layer, nodes_made, raw_offset);
  if (pattern == nullptr) {
    return discard();
  }
  bNodeSocket *brick_color = socket_out(*pattern, "Color");
  bNodeSocket *color1 = socket_in(*pattern, "Color1");
  bNodeSocket *color2 = socket_in(*pattern, "Color2");
  bNodeSocket *mortar = socket_in(*pattern, "Mortar");
  if (brick_color == nullptr || color1 == nullptr || color2 == nullptr || mortar == nullptr) {
    return discard();
  }
  /* The three colours are not parameters of the generator: they are the shape of the answer the
   * CPU evaluates, so the node is made to give it. */
  if (color1->default_value != nullptr) {
    copy_v4_fl4(static_cast<bNodeSocketValueRGBA *>(color1->default_value)->value,
                1.0f,
                1.0f,
                1.0f,
                1.0f);
  }
  for (bNodeSocket *black : {color2, mortar}) {
    if (black->default_value != nullptr) {
      zero_v4(static_cast<bNodeSocketValueRGBA *>(black->default_value)->value);
    }
  }
  GeneratorFactor out;
  out.factor = generator_grey_of_color(tree, grid_, nodes_made, {pattern, brick_color});
  if (out.factor.socket == nullptr) {
    return discard();
  }
  if (raw_offset == nullptr) {
    generator_factors_.add(&layer, out);
  }
  return out;
}

GeneratorFactor PaintLayersTreeBuilder::generator_voronoi_factor_ensure(
    bNodeTree &tree, LayerGroup &group, const MaterialPaintLayer &layer, const NodeOutput *raw_offset)
{
  if (raw_offset == nullptr) {
    if (const GeneratorFactor *cached = generator_factors_.lookup_ptr(&layer)) {
      return *cached;
    }
  }
  Vector<bNode *> nodes_made;
  const auto discard = [&]() -> GeneratorFactor {
    this->nodes_discard(tree, nodes_made);
    return {};
  };

  bNode *pattern = this->generator_pattern_build(tree, group, layer, nodes_made, raw_offset);
  if (pattern == nullptr) {
    return discard();
  }
  const int feature = int(paint_layer_kind_param_get(layer, PAINT_LAYER_GEN_VORONOI_FEATURE));
  GeneratorFactor out;
  if (feature == SHD_VORONOI_N_SPHERE_RADIUS) {
    out.factor = {pattern, socket_out(*pattern, "Radius")};
  }
  else if (paint_layer_generator_has_own_color(layer)) {
    bNodeSocket *cell = socket_out(*pattern, "Color");
    if (cell == nullptr) {
      return discard();
    }
    out.color = {pattern, cell};
    /* A scalar channel still indexes its ramp, with the luminance the CPU takes of the colour. */
    bNode *bw = bke::node_add_static_node(nullptr, tree, SH_NODE_RGBTOBW);
    bNodeSocket *bw_color = (bw != nullptr) ? socket_in(*bw, "Color") : nullptr;
    bNodeSocket *bw_val = (bw != nullptr) ? socket_out(*bw, "Val") : nullptr;
    if (bw == nullptr || bw_color == nullptr || bw_val == nullptr) {
      if (bw != nullptr) {
        bke::node_remove_node(nullptr, tree, *bw, true, false);
      }
      return discard();
    }
    grid_.place_extra(*bw);
    nodes_made.append(bw);
    bke::node_add_link(tree, *pattern, *cell, *bw, *bw_color);
    out.factor = {bw, bw_val};
  }
  else {
    out.factor = {pattern, socket_out(*pattern, "Distance")};
  }
  if (out.factor.socket == nullptr) {
    return discard();
  }
  if (raw_offset == nullptr) {
    generator_factors_.add(&layer, out);
  }
  return out;
}

KindEmitResult PaintLayersTreeBuilder::generator_ramp_emit(const RowEmitContext &ctx,
                                                           const GeneratorFactor &pattern)
{
  bNodeTree &tree = ctx.tree;
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
      eMaterialPaintChannel(ctx.channel));
  /* A colour channel reads the row's shared ramp; a scalar channel reads its own value ramp, whose
   * grey stops are the values along the pattern (the same ramp the CPU evaluates). */
  bNode *ramp = this->generator_ramp_ensure(tree, ctx.layer, ctx.channel);
  if (ramp == nullptr) {
    return {};
  }
  bNodeSocket *fac = socket_in(*ramp, "Fac");
  bNodeSocket *color = socket_out(*ramp, "Color");
  bNodeSocket *alpha = socket_out(*ramp, "Alpha");
  if (fac == nullptr || color == nullptr || alpha == nullptr) {
    return {};
  }
  /* A ramp node can be shared by several channels: the factor is linked once. */
  if (fac->link == nullptr) {
    bke::node_add_link(tree, *pattern.factor.node, *pattern.factor.socket, *ramp, *fac);
  }
  KindEmitResult out;
  out.color = {ramp, color};
  if (info.is_color) {
    out.coverage = {ramp, alpha};
  }
  out.content_alpha = {ramp, alpha};
  return out;
}

KindEmitResult PaintLayersTreeBuilder::generator_own_color_emit(const RowEmitContext &ctx,
                                                                const GeneratorFactor &pattern)
{
  /* The cell colour a Voronoi row lays instead of an index into its band: the node's own answer,
   * opaque everywhere, exactly what the CPU's own-colour branch writes. */
  bNodeSocket *one_out = nullptr;
  bNode *one = constant_one_node_add(ctx.tree, grid_, &one_out);
  if (one == nullptr) {
    return {};
  }
  KindEmitResult out;
  out.color = pattern.color;
  out.coverage = {one, one_out};
  out.content_alpha = out.coverage;
  return out;
}

/** \} */

GeneratorFactor PaintLayersTreeBuilder::generator_compound_factor_ensure(
    bNodeTree &tree,
    LayerGroup &group,
    const MaterialPaintLayer &layer,
    const NodeOutput *raw_offset)
{
  const PaintLayerGeneratorInfo *info = BKE_paint_layers_generator_of(layer);
  if (info == nullptr || !paint_layer_generator_is_compound(info->subtype)) {
    return {};
  }
  if (raw_offset == nullptr) {
    if (const GeneratorFactor *cached = generator_factors_.lookup_ptr(&layer)) {
      return *cached;
    }
  }
  const int space = paint_layer_generator_space_of(layer);
  const bool is_2d = space == MA_PAINT_LAYER_GRADIENT_SPACE_UV;
  bNodeTree *pattern_group = nullptr;
  const char *coordinate_id = nullptr;
  const char *factor_id = nullptr;
  if (info->subtype == MA_PAINT_LAYER_GENERATOR_NODE_GROUP) {
    /* A node-group pattern is the row's own definition: the tree the row names, and the sockets
     * the convention fixes. No shared factory and no per-kind identifiers -- the group comes from
     * #MaterialPaintLayer::kind_tree, and every instance of the kind reads the same names. */
    pattern_group = layer.kind_tree;
    coordinate_id = PAINT_NG_SOCKET_COORDINATE;
    factor_id = PAINT_NG_SOCKET_FAC;
  }
  else {
    if (!ctx_.generator_group_get) {
      return {};
    }
    pattern_group = ctx_.generator_group_get(info->subtype, is_2d);
    coordinate_id = info->group_coordinate_id;
    factor_id = info->group_factor_id;
  }
  if (pattern_group == nullptr || tree.typeinfo == nullptr ||
      tree.typeinfo->group_idname == nullptr)
  {
    return {};
  }
  if (coordinate_id == nullptr || factor_id == nullptr) {
    return {};
  }
  const PaintLayerKindInfo *schema = paint_layer_kind_of(layer);
  if (schema == nullptr) {
    return {};
  }

  Vector<bNode *> nodes_made;
  const auto discard = [&]() -> GeneratorFactor {
    this->nodes_discard(tree, nodes_made);
    return {};
  };

  /* The same placed coordinate a single-node pattern reads: the group's own Coordinate input is what
   * the pattern's Vector socket would have been, so a row of a compound kind and a row of a node
   * kind stand in the same place in the row's graph. */
  bNode *placed_node = this->generator_placed_coordinate_ensure(
      tree, group, layer, space, nodes_made, raw_offset);
  bNodeSocket *placed = (placed_node != nullptr) ? socket_out(*placed_node, "Vector") : nullptr;
  if (placed == nullptr) {
    return discard();
  }

  bNode *instance = bke::node_add_node(nullptr, tree, tree.typeinfo->group_idname);
  if (instance == nullptr) {
    return discard();
  }
  instance->id = &pattern_group->id;
  id_us_plus(&pattern_group->id);
  STRNCPY_UTF8(instance->label, schema->name);
  nodes::update_node_declaration_and_sockets(tree, *instance);
  grid_.place(*instance, layout::Column::Source, 0);
  nodes_made.append(instance);

  /* Parameters are stored by the interface identifier (stable across a rename), while the
   * convention's sockets are found by their name: a user's group names its sockets `Coordinate`
   * and `Fac` but their identifiers are the generated `Socket_<n>`. Try the identifier first and
   * fall back to the name, so both spellings work. */
  const auto instance_socket = [&](const eNodeSocketInOut in_out,
                                   const char *identifier_or_name) -> bNodeSocket * {
    if (bNodeSocket *socket = bke::node_find_socket(
            *instance, in_out, UString::from_ptr_noinline(identifier_or_name)))
    {
      return socket;
    }
    const Span<bNodeSocket *> sockets = (in_out == SOCK_IN) ? instance->input_sockets() :
                                                              instance->output_sockets();
    for (bNodeSocket *socket : sockets) {
      if (StringRef(socket->name) == identifier_or_name) {
        return socket;
      }
    }
    return nullptr;
  };

  bNodeSocket *coordinate_in = instance_socket(SOCK_IN, coordinate_id);
  if (coordinate_in == nullptr) {
    return discard();
  }
  bke::node_add_link(tree, *placed_node, *placed, *instance, *coordinate_in);

  /* Every number the pattern reads is an input of the group and one of the row group, so an edit of
   * it is a value the sync writes in place -- the same rule the single nodes follow, with the
   * group's interface identifiers in the socket table in place of a node's socket names. */
  Map<int, bNodeTreeInterfaceSocket *> *by_param = generator_param_inputs_.lookup_ptr(&layer);
  if (by_param == nullptr) {
    return discard();
  }
  for (const int i : IndexRange(schema->params_num)) {
    const char *identifier = paint_layer_generator_param_socket(layer, i);
    if (identifier == nullptr) {
      continue;
    }
    bNodeTreeInterfaceSocket *const *iface = by_param->lookup_ptr(i);
    bNodeSocket *value = (iface != nullptr && *iface != nullptr) ?
                             this->group_input_socket(group, **iface) :
                             nullptr;
    bNodeSocket *target = instance_socket(SOCK_IN, identifier);
    if (value == nullptr || target == nullptr) {
      return discard();
    }
    bke::node_add_link(tree, *group.group_input, *value, *instance, *target);
  }

  bNodeSocket *factor = instance_socket(SOCK_OUT, factor_id);
  if (factor == nullptr) {
    return discard();
  }
  GeneratorFactor out;
  out.factor = {instance, factor};
  if (info->subtype == MA_PAINT_LAYER_GENERATOR_NODE_GROUP) {
    /* The own-colour answer the tree may carry: where the group lays a colour no ramp could
     * express, the emission lays it whole instead of indexing the band, the Voronoi cell-colour
     * shape. A tree without the output rides the ramp as every other pattern does. */
    if (bNodeSocket *color = instance_socket(SOCK_OUT, PAINT_NG_SOCKET_COLOR)) {
      out.color = {instance, color};
    }
  }
  if (raw_offset == nullptr) {
    generator_factors_.add(&layer, out);
  }
  return out;
}

/* The emission of the shared-group patterns: the row instantiates the shared node group of its
 * kind and the channel's ramp reads the group's Factor, the same tail every pattern shares. */
static KindEmitResult generator_group_gpu_emit(PaintLayersTreeBuilder &builder,
                                               const RowEmitContext &ctx)
{
  const GeneratorFactor pattern = builder.generator_compound_factor_ensure(
      ctx.tree, ctx.group, ctx.layer);
  if (pattern.factor.socket == nullptr) {
    return {};
  }
  return generator_global_emit(builder,
                               ctx,
                               pattern,
                               [&](const NodeOutput &offset) {
                                 return builder.generator_compound_factor_ensure(
                                     ctx.tree, ctx.group, ctx.layer, &offset);
                               });
}

KindEmitResult paint_layer_generator_scratches_gpu_emit(PaintLayersTreeBuilder &builder,
                                                        const RowEmitContext &ctx)
{
  return generator_group_gpu_emit(builder, ctx);
}

KindEmitResult paint_layer_generator_weave_gpu_emit(PaintLayersTreeBuilder &builder,
                                                    const RowEmitContext &ctx)
{
  return generator_group_gpu_emit(builder, ctx);
}

KindEmitResult paint_layer_generator_grunge_gpu_emit(PaintLayersTreeBuilder &builder,
                                                     const RowEmitContext &ctx)
{
  return generator_group_gpu_emit(builder, ctx);
}

KindEmitResult paint_layer_generator_node_group_gpu_emit(PaintLayersTreeBuilder &builder,
                                                         const RowEmitContext &ctx)
{
  /* The compound emission against the row's own definition: the same placed coordinate, the same
   * sockets the convention fixes. #generator_compound_factor_ensure branches on the kind to take
   * the group from #MaterialPaintLayer::kind_tree, and reads the tree's `Color` output when the
   * tree answers one -- a colour laid whole where no ramp could express the answer, the Voronoi
   * cell-colour shape; a tree without it rides the ramp like every other pattern. */
  const GeneratorFactor pattern = builder.generator_compound_factor_ensure(ctx.tree,
                                                                           ctx.group,
                                                                           ctx.layer);
  if (pattern.factor.socket == nullptr) {
    return {};
  }
  if (pattern.color.socket != nullptr) {
    return builder.generator_own_color_emit(ctx, pattern);
  }
  return generator_global_emit(builder,
                               ctx,
                               pattern,
                               [&](const NodeOutput &offset) {
                                 return builder.generator_compound_factor_ensure(
                                     ctx.tree, ctx.group, ctx.layer, &offset);
                               });
}

/* -------------------------------------------------------------------- */
/** \name The Curvature generator
 *
 * The pattern of the mesh: the material's baked #MA_MESH_MAP_CURVATURE atlas read at the placed
 * UV, its red and the six blurred levels accumulated into separate edge and cavity masks, then
 * read through the mode into the factor the ramp indexes. The arithmetic is the one
 * #paint_layer_generator_curvature_cpu_factor spells, node by node: the per-size responses
 * (#paint_layer_generator_curvature_response_atlas and response_level), the micro detail the
 * world-space normals add to the finest response (#paint_layer_generator_curvature_micro_divergence
 * and response_finest), their screen accumulation
 * (#paint_layer_generator_curvature_accumulate), the mode (#generator_curvature_mode_ensure), the
 * levels tail every mesh-map generator shares (the brightness into a state, the contrast around the
 * half, the inversion), the optional 9-tap global blur over the finished factor, and the global
 * balance/contrast range remap. The mode, the inversion and whether the blur is on decide which
 * nodes are built at all -- shape edits, read here at build time -- and every other parameter rides
 * the row group's value inputs, so a slider edit is a value edit.
 *
 * The levels are read only when #BKE_mesh_maps_curvature_levels_valid holds: a missing or stale
 * ladder answers every size from the atlas, never from a partial ladder. \{ */

GeneratorFactor PaintLayersTreeBuilder::generator_curvature_factor_ensure(
    bNodeTree &tree, LayerGroup &group, const MaterialPaintLayer &layer)
{
  if (const GeneratorFactor *cached = generator_factors_.lookup_ptr(&layer)) {
    return *cached;
  }
  Vector<bNode *> nodes_made;
  const auto discard = [&]() -> GeneratorFactor {
    this->nodes_discard(tree, nodes_made);
    return {};
  };

  /* The bake the pattern reads, placed like every mesh-map factor's: the atlas is read once per
   * blur tap below, so only its slot is looked up here. */
  const MaterialMeshMapSlot *slot = BKE_mesh_maps_slot_find(this->ma_, MA_MESH_MAP_CURVATURE);
  if (slot == nullptr || slot->image == nullptr) {
    return discard();
  }
  const int space = paint_layer_generator_space_of(layer);
  bNode *placed_node = this->generator_placed_coordinate_ensure(
      tree, group, layer, space, nodes_made);
  bNodeSocket *placed_socket = (placed_node != nullptr) ? socket_out(*placed_node, "Vector") :
                                                          nullptr;
  if (placed_socket == nullptr) {
    return discard();
  }
  const NodeOutput placed = {placed_node, placed_socket};

  /* One arithmetic step over a constant; the CPU's clamped chains read the same way. */
  const auto constant = [&](const int operation, const NodeOutput input, const float value) ->
      NodeOutput {
    return generator_math_out(
        math_constant_node_add(tree, grid_, nodes_made, operation, input, value));
  };
  /* A value parameter: the row group's input, or the schema's value as a constant when the group
   * has no socket for it. */
  const auto param = [&](const int index) -> NodeOutput {
    if (bNodeSocket *socket = this->generator_param_input(group, layer, index)) {
      return {group.group_input, socket};
    }
    return value_node_add(tree, grid_, nodes_made, paint_layer_kind_param_get(layer, index));
  };

  const bool levels_valid = BKE_mesh_maps_curvature_levels_valid(*slot);

  /* The secondary world-normal atlas the micro detail reads. The branch is built only when the
   * bake stands; the intensity is a value input, so a zero there reads neutral without a rebuild
   * and a missing atlas skips the branch on both sides. */
  const int8_t secondary_type = paint_layer_generator_mesh_map_atlas_type_secondary(
      paint_layer_generator_kind_of(layer));
  const MaterialMeshMapSlot *secondary_slot =
      (secondary_type >= 0) ? BKE_mesh_maps_slot_find(this->ma_, secondary_type) : nullptr;
  Image *secondary_image = (secondary_slot != nullptr) ? secondary_slot->image : nullptr;

  /* The finished factor at one placed UV: every size's response accumulated into the separate
   * sides, read through the mode, then the local brightness/contrast/inversion tail. The blur
   * builds this once per tap, each with its own Image Texture reads. */
  const auto factor_at = [&](const NodeOutput uv) -> NodeOutput {
    bNode *map = this->generator_image_texture_add(tree, *slot->image, uv, nodes_made);
    if (map == nullptr) {
      return {};
    }
    const NodeOutput red = this->generator_mesh_map_value_ensure(tree, layer, *map, nodes_made);
    if (red.socket == nullptr) {
      return {};
    }

    /* The atlas's own response: clamp((red - 0.5) * 2, -1, 1). */
    const NodeOutput centered = constant(NODE_MATH_SUBTRACT, red, 0.5f);
    if (centered.socket == nullptr) {
      return {};
    }
    const NodeOutput doubled = constant(NODE_MATH_MULTIPLY, centered, 2.0f);
    if (doubled.socket == nullptr) {
      return {};
    }
    const NodeOutput atlas_low = constant(NODE_MATH_MAXIMUM, doubled, -1.0f);
    if (atlas_low.socket == nullptr) {
      return {};
    }
    const NodeOutput atlas_response = constant(NODE_MATH_MINIMUM, atlas_low, 1.0f);
    if (atlas_response.socket == nullptr) {
      return {};
    }

    /* The micro detail the world-space normals add to the finest response: four taps at
     * u +/- r and v +/- r, each decoded from 0..1 to -1..1, their central differences scaled and
     * clamped -- the sum #paint_layer_generator_curvature_micro_divergence and
     * #paint_layer_generator_curvature_response_finest spell. It joins before the accumulation,
     * so the micro term takes part in the edges and the cavities at the sharpest size only. */
    NodeOutput finest = atlas_response;
    if (secondary_image != nullptr) {
      const NodeOutput radius = param(PAINT_LAYER_GEN_CURVATURE_MICRO_RADIUS);
      const NodeOutput scale = param(PAINT_LAYER_GEN_CURVATURE_MICRO_SCALE);
      const NodeOutput intensity = param(PAINT_LAYER_GEN_CURVATURE_MICRO_INTENSITY);
      const NodeOutput zero = value_node_add(tree, grid_, nodes_made, 0.0f);
      if (radius.socket == nullptr || scale.socket == nullptr || intensity.socket == nullptr ||
          zero.socket == nullptr)
      {
        return {};
      }
      const NodeOutput negative_radius = constant(NODE_MATH_MULTIPLY, radius, -1.0f);
      if (negative_radius.socket == nullptr) {
        return {};
      }
      const NodeOutput xyz_right[3] = {radius, zero, zero};
      const NodeOutput xyz_left[3] = {negative_radius, zero, zero};
      const NodeOutput xyz_up[3] = {zero, radius, zero};
      const NodeOutput xyz_down[3] = {zero, negative_radius, zero};
      const NodeOutput offset_right = combine_xyz_node_add(tree, grid_, nodes_made, xyz_right);
      const NodeOutput offset_left = combine_xyz_node_add(tree, grid_, nodes_made, xyz_left);
      const NodeOutput offset_up = combine_xyz_node_add(tree, grid_, nodes_made, xyz_up);
      const NodeOutput offset_down = combine_xyz_node_add(tree, grid_, nodes_made, xyz_down);
      if (offset_right.socket == nullptr || offset_left.socket == nullptr ||
          offset_up.socket == nullptr || offset_down.socket == nullptr)
      {
        return {};
      }
      /* The decoded X of a horizontal tap or the decoded Y of a vertical one: 2 * stored - 1. */
      const auto tap_normal = [&](const NodeOutput offset, const bool horizontal) -> NodeOutput {
        bNode *tap_node = vector_math_node_add(
            tree, grid_, nodes_made, NODE_VECTOR_MATH_ADD, uv, offset);
        bNodeSocket *tap_out = (tap_node != nullptr) ? socket_out(*tap_node, "Vector") : nullptr;
        if (tap_out == nullptr) {
          return {};
        }
        bNode *tap_map = this->generator_image_texture_add(
            tree, *secondary_image, {tap_node, tap_out}, nodes_made);
        if (tap_map == nullptr) {
          return {};
        }
        bNodeSocket *color_out = socket_out(*tap_map, "Color");
        NodeOutput xyz[3];
        if (color_out == nullptr ||
            !separate_xyz_node_add(tree, grid_, nodes_made, {tap_map, color_out}, xyz))
        {
          return {};
        }
        const NodeOutput doubled = constant(
            NODE_MATH_MULTIPLY, horizontal ? xyz[0] : xyz[1], 2.0f);
        if (doubled.socket == nullptr) {
          return {};
        }
        return constant(NODE_MATH_SUBTRACT, doubled, 1.0f);
      };
      const NodeOutput right_x = tap_normal(offset_right, true);
      const NodeOutput left_x = tap_normal(offset_left, true);
      const NodeOutput up_y = tap_normal(offset_up, false);
      const NodeOutput down_y = tap_normal(offset_down, false);
      if (right_x.socket == nullptr || left_x.socket == nullptr || up_y.socket == nullptr ||
          down_y.socket == nullptr)
      {
        return {};
      }
      const NodeOutput du = math_node_add(
          tree, grid_, nodes_made, NODE_MATH_SUBTRACT, right_x, left_x);
      const NodeOutput dv = math_node_add(
          tree, grid_, nodes_made, NODE_MATH_SUBTRACT, up_y, down_y);
      if (du.socket == nullptr || dv.socket == nullptr) {
        return {};
      }
      const NodeOutput difference = math_node_add(
          tree, grid_, nodes_made, NODE_MATH_ADD, du, dv);
      const NodeOutput scaled = math_node_add(
          tree, grid_, nodes_made, NODE_MATH_MULTIPLY, difference, scale);
      if (scaled.socket == nullptr) {
        return {};
      }
      const NodeOutput low = constant(NODE_MATH_MAXIMUM, scaled, -1.0f);
      const NodeOutput divergence = constant(NODE_MATH_MINIMUM, low, 1.0f);
      if (divergence.socket == nullptr) {
        return {};
      }
      const NodeOutput term = math_node_add(
          tree, grid_, nodes_made, NODE_MATH_MULTIPLY, divergence, intensity);
      const NodeOutput shifted = math_node_add(
          tree, grid_, nodes_made, NODE_MATH_ADD, atlas_response, term);
      if (shifted.socket == nullptr) {
        return {};
      }
      const NodeOutput shifted_low = constant(NODE_MATH_MAXIMUM, shifted, -1.0f);
      finest = constant(NODE_MATH_MINIMUM, shifted_low, 1.0f);
      if (finest.socket == nullptr) {
        return {};
      }
    }

    /* The per-size responses: the atlas at size zero, then the six blurred levels. A missing or
     * invalid ladder answers the atlas's response for every size -- the CPU factor's fallback -- so
     * a partial ladder never reads a black or neutral placeholder. */
    NodeOutput responses[PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM];
    responses[0] = finest;
    for (int i = 0; i < PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM - 1; i++) {
      Image *level_image = levels_valid ? BKE_mesh_maps_curvature_level_image(*slot, i + 1) :
                                          nullptr;
      if (level_image == nullptr) {
        responses[i + 1] = atlas_response;
        continue;
      }
      bNode *level_map = this->generator_image_texture_add(tree, *level_image, uv, nodes_made);
      if (level_map == nullptr) {
        return {};
      }
      const NodeOutput level_red = this->generator_mesh_map_value_ensure(
          tree, layer, *level_map, nodes_made);
      if (level_red.socket == nullptr) {
        return {};
      }
      /* The level stores 0.5 + 0.5 * response: red * 2 - 1 decodes it back. */
      const NodeOutput scaled = constant(NODE_MATH_MULTIPLY, level_red, 2.0f);
      if (scaled.socket == nullptr) {
        return {};
      }
      responses[i + 1] = constant(NODE_MATH_SUBTRACT, scaled, 1.0f);
      if (responses[i + 1].socket == nullptr) {
        return {};
      }
    }

    /* The accumulation: separate screen unions for the edges and the cavities, one size at a time.
     * A size can only add to its side, never cancel another. */
    NodeOutput edges = value_node_add(tree, grid_, nodes_made, 0.0f);
    NodeOutput cavities = value_node_add(tree, grid_, nodes_made, 0.0f);
    const NodeOutput one = value_node_add(tree, grid_, nodes_made, 1.0f);
    if (edges.socket == nullptr || cavities.socket == nullptr || one.socket == nullptr) {
      return {};
    }
    for (int i = 0; i < PAINT_LAYER_GEN_CURVATURE_WEIGHTS_NUM; i++) {
      /* clamp(weight, 0, 1). */
      NodeOutput weight = param(PAINT_LAYER_GEN_CURVATURE_SHARP + i);
      if (weight.socket == nullptr) {
        return {};
      }
      weight = constant(NODE_MATH_MAXIMUM, weight, 0.0f);
      if (weight.socket == nullptr) {
        return {};
      }
      weight = constant(NODE_MATH_MINIMUM, weight, 1.0f);
      if (weight.socket == nullptr) {
        return {};
      }

      /* edges = 1 - (1 - edges) * (1 - weight * max(response, 0)). */
      const NodeOutput positive = constant(NODE_MATH_MAXIMUM, responses[i], 0.0f);
      if (positive.socket == nullptr) {
        return {};
      }
      const NodeOutput edge_term = math_node_add(
          tree, grid_, nodes_made, NODE_MATH_MULTIPLY, weight, positive);
      if (edge_term.socket == nullptr) {
        return {};
      }
      const NodeOutput edges_keep = math_node_add(
          tree, grid_, nodes_made, NODE_MATH_SUBTRACT, one, edges);
      const NodeOutput edge_keep = math_node_add(
          tree, grid_, nodes_made, NODE_MATH_SUBTRACT, one, edge_term);
      if (edges_keep.socket == nullptr || edge_keep.socket == nullptr) {
        return {};
      }
      const NodeOutput edges_product = math_node_add(
          tree, grid_, nodes_made, NODE_MATH_MULTIPLY, edges_keep, edge_keep);
      if (edges_product.socket == nullptr) {
        return {};
      }
      edges = math_node_add(tree, grid_, nodes_made, NODE_MATH_SUBTRACT, one, edges_product);
      if (edges.socket == nullptr) {
        return {};
      }

      /* cavities = 1 - (1 - cavities) * (1 + weight * min(response, 0)). */
      const NodeOutput negative = constant(NODE_MATH_MINIMUM, responses[i], 0.0f);
      if (negative.socket == nullptr) {
        return {};
      }
      const NodeOutput cavity_term = math_node_add(
          tree, grid_, nodes_made, NODE_MATH_MULTIPLY, weight, negative);
      if (cavity_term.socket == nullptr) {
        return {};
      }
      const NodeOutput cavities_keep = math_node_add(
          tree, grid_, nodes_made, NODE_MATH_SUBTRACT, one, cavities);
      const NodeOutput cavity_factor = math_node_add(
          tree, grid_, nodes_made, NODE_MATH_ADD, one, cavity_term);
      if (cavities_keep.socket == nullptr || cavity_factor.socket == nullptr) {
        return {};
      }
      const NodeOutput cavities_product = math_node_add(
          tree, grid_, nodes_made, NODE_MATH_MULTIPLY, cavities_keep, cavity_factor);
      if (cavities_product.socket == nullptr) {
        return {};
      }
      cavities = math_node_add(
          tree, grid_, nodes_made, NODE_MATH_SUBTRACT, one, cavities_product);
      if (cavities.socket == nullptr) {
        return {};
      }
    }

    const int mode = int(paint_layer_kind_param_get(layer, PAINT_LAYER_GEN_CURVATURE_MODE));
    NodeOutput factor = this->generator_curvature_mode_ensure(
        tree, nodes_made, edges, cavities, mode);
    if (factor.socket == nullptr) {
      return {};
    }

    /* The levels tail the curvature is reshaped by, the tail every mesh-map generator shares. */
    return this->generator_levels_tail_ensure(tree,
                                              group,
                                              layer,
                                              factor,
                                              PAINT_LAYER_GEN_CURVATURE_CONTRAST,
                                              PAINT_LAYER_GEN_CURVATURE_BRIGHTNESS,
                                              PAINT_LAYER_GEN_CURVATURE_INVERT,
                                              nodes_made);
  };

  /* The Global Blur: at zero the finished factor is read once; above it, nine taps on a 3x3 grid
   * one radius/2 apart are averaged. The crossing of zero is structure (the topology hash reads
   * it); the radius itself rides the row group's input, so a movement inside `> 0` compiles
   * nothing. */
  const float blur = paint_layer_kind_param_get(layer, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR);
  NodeOutput factor;
  if (blur > 0.0f) {
    const NodeOutput blur_input = param(PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR);
    if (blur_input.socket == nullptr) {
      return discard();
    }
    const NodeOutput radius = constant(
        NODE_MATH_MULTIPLY, blur_input, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR_RADIUS_UV);
    if (radius.socket == nullptr) {
      return discard();
    }
    const NodeOutput zero = value_node_add(tree, grid_, nodes_made, 0.0f);
    if (zero.socket == nullptr) {
      return discard();
    }
    NodeOutput sum;
    bool have_sum = false;
    for (const int dy : {-1, 0, 1}) {
      for (const int dx : {-1, 0, 1}) {
        const NodeOutput offset_x = (dx == 0) ? zero :
                                              constant(NODE_MATH_MULTIPLY,
                                                       radius,
                                                       float(dx) * 0.5f);
        const NodeOutput offset_y = (dy == 0) ? zero :
                                              constant(NODE_MATH_MULTIPLY,
                                                       radius,
                                                       float(dy) * 0.5f);
        if (offset_x.socket == nullptr || offset_y.socket == nullptr) {
          return discard();
        }
        const NodeOutput offset_xyz[3] = {offset_x, offset_y, zero};
        const NodeOutput offset = combine_xyz_node_add(tree, grid_, nodes_made, offset_xyz);
        if (offset.socket == nullptr) {
          return discard();
        }
        bNode *tap_placed_node = vector_math_node_add(
            tree, grid_, nodes_made, NODE_VECTOR_MATH_ADD, placed, offset);
        bNodeSocket *tap_placed_socket = (tap_placed_node != nullptr) ?
                                             socket_out(*tap_placed_node, "Vector") :
                                             nullptr;
        if (tap_placed_socket == nullptr) {
          return discard();
        }
        const NodeOutput tap = factor_at({tap_placed_node, tap_placed_socket});
        if (tap.socket == nullptr) {
          return discard();
        }
        if (!have_sum) {
          sum = tap;
          have_sum = true;
        }
        else {
          sum = math_node_add(tree, grid_, nodes_made, NODE_MATH_ADD, sum, tap);
          if (sum.socket == nullptr) {
            return discard();
          }
        }
      }
    }
    factor = constant(NODE_MATH_MULTIPLY, sum, 1.0f / 9.0f);
    if (factor.socket == nullptr) {
      return discard();
    }
  }
  else {
    factor = factor_at(placed);
    if (factor.socket == nullptr) {
      return discard();
    }
  }

  /* The global range remap and inversion, the same helper every other pattern reads. */
  factor = this->generator_global_range_remap_ensure(
      tree,
      group,
      layer,
      factor,
      PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE,
      PAINT_LAYER_GEN_CURVATURE_GLOBAL_CONTRAST,
      PAINT_LAYER_GEN_CURVATURE_GLOBAL_INVERT,
      nodes_made);
  if (factor.socket == nullptr) {
    return discard();
  }

  GeneratorFactor out;
  out.factor = factor;
  generator_factors_.add(&layer, out);
  return out;
}

NodeOutput PaintLayersTreeBuilder::generator_curvature_side_ensure(bNodeTree &tree,
                                                                   Vector<bNode *> &r_nodes,
                                                                   const NodeOutput red,
                                                                   const int mode)
{
  /* One arithmetic step of the mode's chain: a Math node of \a operation over \a input and the
   * constant \a constant. A missing node reads as an empty output, which every later step and the
   * caller's discard treat the same way, so the chains below read like their CPU counterparts
   * (#paint_layer_generator_curvature_side) instead of ternary chains. */
  const auto apply = [&](const int operation, const NodeOutput input, const float constant) ->
      NodeOutput {
    return generator_math_out(
        math_constant_node_add(tree, grid_, r_nodes, operation, input, constant));
  };
  switch (mode) {
    case PAINT_LAYER_GEN_CURVATURE_MODE_EDGES: {
      /* max((curvature - 0.5) * 2, 0). */
      const NodeOutput sub = apply(NODE_MATH_SUBTRACT, red, 0.5f);
      const NodeOutput scaled = apply(NODE_MATH_MULTIPLY, sub, 2.0f);
      return apply(NODE_MATH_MAXIMUM, scaled, 0.0f);
    }
    case PAINT_LAYER_GEN_CURVATURE_MODE_CAVITIES: {
      /* max((0.5 - curvature) * 2, 0): the constant is the minuend, so a Value node holds it. */
      const NodeOutput sub = math_node_add(tree,
                                           grid_,
                                           r_nodes,
                                           NODE_MATH_SUBTRACT,
                                           value_node_add(tree, grid_, r_nodes, 0.5f),
                                           red);
      const NodeOutput scaled = apply(NODE_MATH_MULTIPLY, sub, 2.0f);
      return apply(NODE_MATH_MAXIMUM, scaled, 0.0f);
    }
    case PAINT_LAYER_GEN_CURVATURE_MODE_DUAL: {
      /* abs(curvature - 0.5) * 2: both sides at once, white over the flat valley. The Absolute's
       * second input reads nothing. */
      const NodeOutput sub = apply(NODE_MATH_SUBTRACT, red, 0.5f);
      const NodeOutput folded = apply(NODE_MATH_ABSOLUTE, sub, 0.0f);
      return apply(NODE_MATH_MULTIPLY, folded, 2.0f);
    }
    default:
      /* Unprocessed: the baked value itself, no side taken, no nodes of its own. */
      return red;
  }
}

/** The Curvature's emission is the factor over the ramp tail every pattern shares. */
KindEmitResult paint_layer_generator_curvature_gpu_emit(PaintLayersTreeBuilder &builder,
                                                        const RowEmitContext &ctx)
{
  const GeneratorFactor pattern = builder.generator_curvature_factor_ensure(
      ctx.tree, ctx.group, ctx.layer);
  if (pattern.factor.socket == nullptr) {
    return {};
  }
  return builder.generator_ramp_emit(ctx, pattern);
}

/** \} */

bNodeSocket *PaintLayersTreeBuilder::generator_param_input(LayerGroup &group,
                                                           const MaterialPaintLayer &layer,
                                                           const int index)
{
  Map<int, bNodeTreeInterfaceSocket *> *by_param = generator_param_inputs_.lookup_ptr(&layer);
  if (by_param == nullptr) {
    return nullptr;
  }
  bNodeTreeInterfaceSocket *const *iface = by_param->lookup_ptr(index);
  return (iface != nullptr && *iface != nullptr) ? this->group_input_socket(group, **iface) :
                                                   nullptr;
}

NodeOutput PaintLayersTreeBuilder::generator_levels_tail_ensure(bNodeTree &tree,
                                                                LayerGroup &group,
                                                                const MaterialPaintLayer &layer,
                                                                NodeOutput value,
                                                                const int contrast_i,
                                                                const int brightness_i,
                                                                const int invert_i,
                                                                Vector<bNode *> &r_nodes_made)
{
  /* The balance pushes the value into a state: clamp(x + brightness, 0, 1), the Math node's own
   * Use Clamp. */
  NodeOutput balanced = value;
  if (bNodeSocket *brightness = this->generator_param_input(group, layer, brightness_i)) {
    balanced = math_node_add(
        tree, grid_, r_nodes_made, NODE_MATH_ADD, value, {group.group_input, brightness}, 0.0f);
    if (balanced.socket != nullptr) {
      balanced.node->custom2 = SHD_MATH_CLAMP;
    }
  }
  if (balanced.socket == nullptr) {
    return {};
  }

  /* The contrast reshapes what is left around the half:
   * clamp((x - 0.5) * contrast + 0.5, 0, 1), the identity at the parameter's own default of one.
   * The scale rides the row group's input. */
  NodeOutput shaped = balanced;
  if (bNodeSocket *contrast = this->generator_param_input(group, layer, contrast_i)) {
    shaped = contrast_around_half_nodes_add(
        tree, grid_, r_nodes_made, balanced, {group.group_input, contrast});
  }
  if (shaped.socket == nullptr) {
    return {};
  }

  /* The inversion is the graph's shape: a subtract that is only built for it, read at build time
   * the way the mode is. */
  if (paint_layer_kind_param_get(layer, invert_i) == 0.0f) {
    return shaped;
  }
  NodeOutput inverted = math_node_add(tree,
                                      grid_,
                                      r_nodes_made,
                                      NODE_MATH_SUBTRACT,
                                      value_node_add(tree, grid_, r_nodes_made, 1.0f),
                                      shaped);
  return inverted;
}

NodeOutput PaintLayersTreeBuilder::generator_global_range_remap_ensure(
    bNodeTree &tree,
    LayerGroup &group,
    const MaterialPaintLayer &layer,
    NodeOutput factor,
    const int balance_i,
    const int contrast_i,
    const int invert_i,
    Vector<bNode *> &r_nodes_made)
{
  /* A value parameter: the row group's input, or the schema's value as a constant. */
  const auto param = [&](const int index) -> NodeOutput {
    if (bNodeSocket *socket = this->generator_param_input(group, layer, index)) {
      return {group.group_input, socket};
    }
    return value_node_add(tree, grid_, r_nodes_made, paint_layer_kind_param_get(layer, index));
  };
  const auto constant = [&](const int operation, const NodeOutput input, const float value) ->
      NodeOutput {
    return generator_math_out(
        math_constant_node_add(tree, grid_, r_nodes_made, operation, input, value));
  };

  const NodeOutput balance = param(balance_i);
  const NodeOutput contrast = param(contrast_i);
  if (balance.socket == nullptr || contrast.socket == nullptr || factor.socket == nullptr) {
    return {};
  }
  const NodeOutput one = value_node_add(tree, grid_, r_nodes_made, 1.0f);
  const NodeOutput two = value_node_add(tree, grid_, r_nodes_made, 2.0f);
  if (one.socket == nullptr || two.socket == nullptr) {
    return {};
  }

  /* b01 = clamp(balance, 0, 1): the slider is already the 0..1 SP balance. */
  NodeOutput balance01 = constant(NODE_MATH_MULTIPLY, balance, 1.0f);
  if (balance01.socket == nullptr) {
    return {};
  }
  balance01.node->custom2 = SHD_MATH_CLAMP;

  /* low = max(1 - 2 * b01, 0), high = min(2 - 2 * b01, 1), middle = (low + high) / 2. */
  const NodeOutput twice_balance01 = constant(NODE_MATH_MULTIPLY, balance01, 2.0f);
  if (twice_balance01.socket == nullptr) {
    return {};
  }
  const NodeOutput low_raw = math_node_add(
      tree, grid_, r_nodes_made, NODE_MATH_SUBTRACT, one, twice_balance01);
  const NodeOutput low = constant(NODE_MATH_MAXIMUM, low_raw, 0.0f);
  const NodeOutput high_raw = math_node_add(
      tree, grid_, r_nodes_made, NODE_MATH_SUBTRACT, two, twice_balance01);
  const NodeOutput high = constant(NODE_MATH_MINIMUM, high_raw, 1.0f);
  const NodeOutput low_plus_high = math_node_add(
      tree, grid_, r_nodes_made, NODE_MATH_ADD, low, high);
  const NodeOutput middle = constant(NODE_MATH_MULTIPLY, low_plus_high, 0.5f);
  if (low.socket == nullptr || high.socket == nullptr || middle.socket == nullptr) {
    return {};
  }

  /* keep = 1 - clamp(contrast, 0, 1). */
  const NodeOutput contrast_low = constant(NODE_MATH_MAXIMUM, contrast, 0.0f);
  const NodeOutput contrast_high = constant(NODE_MATH_MINIMUM, contrast_low, 1.0f);
  const NodeOutput keep = math_node_add(
      tree, grid_, r_nodes_made, NODE_MATH_SUBTRACT, one, contrast_high);
  if (keep.socket == nullptr) {
    return {};
  }

  /* first = middle - (middle - low) * keep, last = middle + (high - middle) * keep. */
  const NodeOutput middle_low = math_node_add(
      tree, grid_, r_nodes_made, NODE_MATH_SUBTRACT, middle, low);
  const NodeOutput first_gap = math_node_add(
      tree, grid_, r_nodes_made, NODE_MATH_MULTIPLY, middle_low, keep);
  const NodeOutput first = math_node_add(
      tree, grid_, r_nodes_made, NODE_MATH_SUBTRACT, middle, first_gap);
  const NodeOutput high_middle = math_node_add(
      tree, grid_, r_nodes_made, NODE_MATH_SUBTRACT, high, middle);
  const NodeOutput last_gap = math_node_add(
      tree, grid_, r_nodes_made, NODE_MATH_MULTIPLY, high_middle, keep);
  const NodeOutput last = math_node_add(
      tree, grid_, r_nodes_made, NODE_MATH_ADD, middle, last_gap);
  if (first.socket == nullptr || last.socket == nullptr) {
    return {};
  }

  /* span = last - first; mapped = clamp((value - first) / max(span, 1e-6), 0, 1). */
  const NodeOutput span = math_node_add(
      tree, grid_, r_nodes_made, NODE_MATH_SUBTRACT, last, first);
  const NodeOutput safe_span = constant(NODE_MATH_MAXIMUM, span, 1e-6f);
  const NodeOutput shifted = math_node_add(
      tree, grid_, r_nodes_made, NODE_MATH_SUBTRACT, factor, first);
  NodeOutput mapped = math_node_add(
      tree, grid_, r_nodes_made, NODE_MATH_DIVIDE, shifted, safe_span);
  if (mapped.socket == nullptr) {
    return {};
  }
  mapped.node->custom2 = SHD_MATH_CLAMP;

  /* A collapsed span reads the step around the middle: white at or above it, black below. */
  const NodeOutput below_middle = math_node_add(
      tree, grid_, r_nodes_made, NODE_MATH_LESS_THAN, factor, middle);
  const NodeOutput step = math_node_add(
      tree, grid_, r_nodes_made, NODE_MATH_SUBTRACT, one, below_middle);
  const NodeOutput collapsed = constant(NODE_MATH_LESS_THAN, span, 1e-6f);
  const NodeOutput delta = math_node_add(
      tree, grid_, r_nodes_made, NODE_MATH_SUBTRACT, step, mapped);
  const NodeOutput pick = math_node_add(
      tree, grid_, r_nodes_made, NODE_MATH_MULTIPLY, delta, collapsed);
  NodeOutput result = math_node_add(tree, grid_, r_nodes_made, NODE_MATH_ADD, mapped, pick);
  if (result.socket == nullptr) {
    return {};
  }
  result.node->custom2 = SHD_MATH_CLAMP;

  /* The inversion is the graph's shape, read at build time like the pattern's own. */
  if (paint_layer_kind_param_get(layer, invert_i) != 0.0f) {
    result = math_node_add(tree,
                           grid_,
                           r_nodes_made,
                           NODE_MATH_SUBTRACT,
                           value_node_add(tree, grid_, r_nodes_made, 1.0f),
                           result);
  }
  return result;
}

NodeOutput PaintLayersTreeBuilder::generator_global_tail_ensure(
    bNodeTree &tree,
    LayerGroup &group,
    const MaterialPaintLayer &layer,
    NodeOutput factor,
    FunctionRef<NodeOutput(const NodeOutput &offset)> factor_at,
    Vector<bNode *> &r_nodes_made)
{
  const int blur_i = paint_layer_kind_param_index(layer, "global_blur");
  const int balance_i = paint_layer_kind_param_index(layer, "global_balance");
  const int contrast_i = paint_layer_kind_param_index(layer, "global_contrast");
  const int invert_i = paint_layer_kind_param_index(layer, "global_invert");
  if (blur_i < 0 || balance_i < 0 || contrast_i < 0 || invert_i < 0) {
    return factor;
  }

  NodeOutput tail = factor;
  const float blur = paint_layer_kind_param_get(layer, blur_i);
  if (blur > 0.0f) {
    const auto param = [&](const int index) -> NodeOutput {
      if (bNodeSocket *socket = this->generator_param_input(group, layer, index)) {
        return {group.group_input, socket};
      }
      return value_node_add(tree, grid_, r_nodes_made, paint_layer_kind_param_get(layer, index));
    };
    const auto constant = [&](const int operation, const NodeOutput input, const float value) ->
        NodeOutput {
      return generator_math_out(
          math_constant_node_add(tree, grid_, r_nodes_made, operation, input, value));
    };
    const NodeOutput blur_input = param(blur_i);
    const NodeOutput radius = constant(
        NODE_MATH_MULTIPLY, blur_input, PAINT_LAYER_GEN_GLOBAL_BLUR_RADIUS_UV);
    const NodeOutput zero = value_node_add(tree, grid_, r_nodes_made, 0.0f);
    if (radius.socket == nullptr || zero.socket == nullptr) {
      return {};
    }
    NodeOutput sum;
    bool have_sum = false;
    for (const int dy : {-1, 0, 1}) {
      for (const int dx : {-1, 0, 1}) {
        const NodeOutput offset_x = (dx == 0) ? zero :
                                              constant(NODE_MATH_MULTIPLY,
                                                       radius,
                                                       float(dx) * 0.5f);
        const NodeOutput offset_y = (dy == 0) ? zero :
                                              constant(NODE_MATH_MULTIPLY,
                                                       radius,
                                                       float(dy) * 0.5f);
        if (offset_x.socket == nullptr || offset_y.socket == nullptr) {
          return {};
        }
        const NodeOutput offset_xyz[3] = {offset_x, offset_y, zero};
        const NodeOutput offset = combine_xyz_node_add(tree, grid_, r_nodes_made, offset_xyz);
        if (offset.socket == nullptr) {
          return {};
        }
        const NodeOutput tap = factor_at(offset);
        if (tap.socket == nullptr) {
          return {};
        }
        if (!have_sum) {
          sum = tap;
          have_sum = true;
        }
        else {
          sum = math_node_add(tree, grid_, r_nodes_made, NODE_MATH_ADD, sum, tap);
          if (sum.socket == nullptr) {
            return {};
          }
        }
      }
    }
    tail = constant(NODE_MATH_MULTIPLY, sum, 1.0f / 9.0f);
    if (tail.socket == nullptr) {
      return {};
    }
  }

  return this->generator_global_range_remap_ensure(
      tree, group, layer, tail, balance_i, contrast_i, invert_i, r_nodes_made);
}

NodeOutput PaintLayersTreeBuilder::generator_curvature_mode_ensure(
    bNodeTree &tree,
    Vector<bNode *> &r_nodes,
    const NodeOutput edges,
    const NodeOutput cavities,
    const int mode)
{
  /* 1 - value: the screen union's keep factor, the constant held by a Value node. */
  const auto one_minus = [&](const NodeOutput value) -> NodeOutput {
    const NodeOutput one = value_node_add(tree, grid_, r_nodes, 1.0f);
    if (one.socket == nullptr) {
      return {};
    }
    return math_node_add(tree, grid_, r_nodes, NODE_MATH_SUBTRACT, one, value);
  };
  const auto scaled = [&](const NodeOutput value, const float factor) -> NodeOutput {
    return generator_math_out(
        math_constant_node_add(tree, grid_, r_nodes, NODE_MATH_MULTIPLY, value, factor));
  };
  switch (mode) {
    case PAINT_LAYER_GEN_CURVATURE_MODE_EDGES:
      return edges;
    case PAINT_LAYER_GEN_CURVATURE_MODE_CAVITIES:
      return cavities;
    case PAINT_LAYER_GEN_CURVATURE_MODE_DUAL: {
      /* 1 - (1 - edges) * (1 - cavities): the union of both sides. */
      const NodeOutput keep_edges = one_minus(edges);
      const NodeOutput keep_cavities = one_minus(cavities);
      if (keep_edges.socket == nullptr || keep_cavities.socket == nullptr) {
        return {};
      }
      const NodeOutput product = math_node_add(
          tree, grid_, r_nodes, NODE_MATH_MULTIPLY, keep_edges, keep_cavities);
      if (product.socket == nullptr) {
        return {};
      }
      return one_minus(product);
    }
    default: {
      /* Unprocessed: 0.5 + 0.5 * (edges - cavities), the signed difference around the half. */
      const NodeOutput difference = math_node_add(
          tree, grid_, r_nodes, NODE_MATH_SUBTRACT, edges, cavities);
      if (difference.socket == nullptr) {
        return {};
      }
      const NodeOutput halved = scaled(difference, 0.5f);
      if (halved.socket == nullptr) {
        return {};
      }
      return generator_math_out(
          math_constant_node_add(tree, grid_, r_nodes, NODE_MATH_ADD, halved, 0.5f));
    }
  }
}

bNode *PaintLayersTreeBuilder::generator_image_texture_add(
    bNodeTree &tree,
    Image &image,
    const NodeOutput placed,
    Vector<bNode *> &r_nodes_made)
{
  if (placed.socket == nullptr) {
    return nullptr;
  }
  bNode *map = this->image_map_node_add(tree, image);
  if (map == nullptr) {
    return nullptr;
  }
  /* The node joins the caller's cleanup list as soon as it exists: a failure past this point
   * leaves it in the tree, and only an append here lets the caller's discard remove it. */
  r_nodes_made.append(map);
  if (NodeTexImage *storage = static_cast<NodeTexImage *>(map->storage)) {
    storage->extension = SHD_IMAGE_EXTENSION_EXTEND;
  }
  grid_.place(*map, layout::Column::Source, 0);
  bNodeSocket *vector_in = socket_in(*map, "Vector");
  if (vector_in == nullptr) {
    return nullptr;
  }
  bke::node_add_link(tree, *placed.node, *placed.socket, *map, *vector_in);
  return map;
}

bool PaintLayersTreeBuilder::generator_mesh_map_read_ensure_for(
    bNodeTree &tree,
    LayerGroup &group,
    const MaterialPaintLayer &layer,
    const int8_t atlas_type,
    const NodeOutput placed,
    Vector<bNode *> &r_nodes_made,
    bNode *&r_map)
{
  r_map = nullptr;
  const MaterialMeshMapSlot *slot = (atlas_type >= 0) ?
                                        BKE_mesh_maps_slot_find(this->ma_, atlas_type) :
                                        nullptr;
  Image *atlas = (slot != nullptr) ? slot->image : nullptr;
  if (atlas == nullptr) {
    /* No bake laid yet: the CPU describe refuses such a row the same way, so both sides lay
     * nothing rather than a wrong grey. */
    return false;
  }
  NodeOutput coordinate = placed;
  if (coordinate.socket == nullptr) {
    const int space = paint_layer_generator_space_of(layer);
    bNode *placed_node = this->generator_placed_coordinate_ensure(
        tree, group, layer, space, r_nodes_made);
    bNodeSocket *placed_socket = (placed_node != nullptr) ? socket_out(*placed_node, "Vector") :
                                                            nullptr;
    if (placed_socket == nullptr) {
      return false;
    }
    coordinate = {placed_node, placed_socket};
  }
  r_map = this->generator_image_texture_add(tree, *atlas, coordinate, r_nodes_made);
  return r_map != nullptr;
}

bool PaintLayersTreeBuilder::generator_mesh_map_read_ensure(
    bNodeTree &tree,
    LayerGroup &group,
    const MaterialPaintLayer &layer,
    Vector<bNode *> &r_nodes_made,
    bNode *&r_map,
    NodeOutput &r_placed,
    const NodeOutput *raw_offset)
{
  r_map = nullptr;
  r_placed = {};
  const int kind = paint_layer_generator_kind_of(layer);
  const int8_t atlas_type = paint_layer_generator_mesh_map_atlas_type(kind);
  const MaterialMeshMapSlot *slot = (atlas_type >= 0) ?
                                        BKE_mesh_maps_slot_find(this->ma_, atlas_type) :
                                        nullptr;
  if (slot == nullptr || slot->image == nullptr) {
    return false;
  }
  const int space = paint_layer_generator_space_of(layer);
  bNode *placed_node = this->generator_placed_coordinate_ensure(
      tree, group, layer, space, r_nodes_made, raw_offset);
  bNodeSocket *placed = (placed_node != nullptr) ? socket_out(*placed_node, "Vector") : nullptr;
  if (placed == nullptr) {
    return false;
  }
  r_placed = {placed_node, placed};
  return this->generator_mesh_map_read_ensure_for(
      tree, group, layer, atlas_type, r_placed, r_nodes_made, r_map);
}

NodeOutput PaintLayersTreeBuilder::generator_mesh_map_value_ensure(
    bNodeTree &tree, const MaterialPaintLayer &layer, bNode &map, Vector<bNode *> &r_nodes_made)
{
  bNodeSocket *color_out = socket_out(map, "Color");
  if (color_out == nullptr) {
    return {};
  }
  /* The value the levels reshape: the scalar atlas' red (the bake mirrors it into the green and
   * the blue, so either socket gives it), or the mean of the Object ID's per-object colour --
   * the same grey the CPU's copy carries. */
  if (paint_layer_generator_kind_of(layer) == MA_PAINT_LAYER_GENERATOR_OBJECT_RANDOM) {
    return this->rgb_mean_nodes_add(tree, {&map, color_out}, r_nodes_made);
  }
  NodeOutput xyz[3];
  if (!separate_xyz_node_add(tree, grid_, r_nodes_made, {&map, color_out}, xyz)) {
    return {};
  }
  return xyz[0];
}

/* -------------------------------------------------------------------- */
/** \name The plain mesh-map generators beside the Curvature
 *
 * The Ambient Occlusion and the Edge share the Curvature's shape: the baked atlas of the kind's
 * own map read at the placed UV, its red through the levels into the ramp tail. What differs is
 * the map the slot names, which #paint_layer_generator_mesh_map_atlas_type reads off the subtype.
 * \{ */

GeneratorFactor PaintLayersTreeBuilder::generator_mesh_map_factor_ensure(
    bNodeTree &tree,
    LayerGroup &group,
    const MaterialPaintLayer &layer,
    const NodeOutput *raw_offset)
{
  if (raw_offset == nullptr) {
    if (const GeneratorFactor *cached = generator_factors_.lookup_ptr(&layer)) {
      return *cached;
    }
  }
  Vector<bNode *> nodes_made;
  const auto discard = [&]() -> GeneratorFactor {
    this->nodes_discard(tree, nodes_made);
    return {};
  };

  /* The local blur: a 3x3 average of the atlas reads, one local radius/2 apart, before the local
   * balance/contrast remap. At a zero blur the atlas is read once. */
  NodeOutput value;
  const float blur = paint_layer_kind_param_get(layer, PAINT_LAYER_GEN_MESH_MAP_BLUR);
  if (blur > 0.0f) {
    bNodeSocket *blur_socket = this->generator_param_input(
        group, layer, PAINT_LAYER_GEN_MESH_MAP_BLUR);
    if (blur_socket == nullptr) {
      return discard();
    }
    const NodeOutput radius = generator_math_out(math_constant_node_add(
        tree,
        grid_,
        nodes_made,
        NODE_MATH_MULTIPLY,
        {group.group_input, blur_socket},
        PAINT_LAYER_GEN_LOCAL_BLUR_RADIUS_UV / 4.0f));
    const NodeOutput zero = value_node_add(tree, grid_, nodes_made, 0.0f);
    if (radius.socket == nullptr || zero.socket == nullptr) {
      return discard();
    }
    NodeOutput sum;
    bool have_sum = false;
    for (const int dy : {-1, 0, 1}) {
      for (const int dx : {-1, 0, 1}) {
        const auto axis_offset = [&](const int d) -> NodeOutput {
          return (d == 0) ? zero :
                            generator_math_out(math_constant_node_add(
                                tree, grid_, nodes_made, NODE_MATH_MULTIPLY, radius, float(d) * 0.5f));
        };
        const NodeOutput offset_x = axis_offset(dx);
        const NodeOutput offset_y = axis_offset(dy);
        if (offset_x.socket == nullptr || offset_y.socket == nullptr) {
          return discard();
        }
        const NodeOutput offset_xyz[3] = {offset_x, offset_y, zero};
        NodeOutput tap_offset = combine_xyz_node_add(tree, grid_, nodes_made, offset_xyz);
        if (tap_offset.socket == nullptr) {
          return discard();
        }
        if (raw_offset != nullptr && raw_offset->socket != nullptr) {
          bNode *combined = vector_math_node_add(
              tree, grid_, nodes_made, NODE_VECTOR_MATH_ADD, tap_offset, *raw_offset);
          tap_offset = (combined != nullptr) ? NodeOutput{combined, socket_out(*combined, "Vector")} :
                                               NodeOutput{};
          if (tap_offset.socket == nullptr) {
            return discard();
          }
        }
        bNode *map = nullptr;
        NodeOutput placed;
        if (!this->generator_mesh_map_read_ensure(
                tree, group, layer, nodes_made, map, placed, &tap_offset))
        {
          return discard();
        }
        const NodeOutput tap = this->generator_mesh_map_value_ensure(
            tree, layer, *map, nodes_made);
        if (tap.socket == nullptr) {
          return discard();
        }
        if (!have_sum) {
          sum = tap;
          have_sum = true;
        }
        else {
          sum = math_node_add(tree, grid_, nodes_made, NODE_MATH_ADD, sum, tap);
          if (sum.socket == nullptr) {
            return discard();
          }
        }
      }
    }
    value = generator_math_out(
        math_constant_node_add(tree, grid_, nodes_made, NODE_MATH_MULTIPLY, sum, 1.0f / 9.0f));
  }
  else {
    bNode *map = nullptr;
    NodeOutput placed;
    if (!this->generator_mesh_map_read_ensure(
            tree, group, layer, nodes_made, map, placed, raw_offset))
    {
      return discard();
    }
    value = this->generator_mesh_map_value_ensure(tree, layer, *map, nodes_made);
  }
  if (value.socket == nullptr) {
    return discard();
  }

  /* The SP local tail: Balance -> Contrast -> Invert, the range remap every global tail uses. */
  const NodeOutput factor = this->generator_global_range_remap_ensure(
      tree,
      group,
      layer,
      value,
      PAINT_LAYER_GEN_MESH_MAP_BALANCE,
      PAINT_LAYER_GEN_MESH_MAP_CONTRAST,
      PAINT_LAYER_GEN_MESH_MAP_INVERT,
      nodes_made);
  if (factor.socket == nullptr) {
    return discard();
  }

  GeneratorFactor out;
  out.factor = factor;
  if (raw_offset == nullptr) {
    generator_factors_.add(&layer, out);
  }
  return out;
}

/** The baked normal atlas read back to the vector it stores: the bake packs 0.5 n + 0.5 a
 * component, so each read walks two and minus one, the decode the CPU's sampler spells before it
 * dots the row's direction. False, with the caller's discard cleaning the made nodes, when one
 * cannot be made. */
static bool generator_normal_decode_nodes_add(bNodeTree &tree,
                                              layout::LayoutGrid &grid,
                                              Vector<bNode *> &r_nodes,
                                              const NodeOutput xyz[3],
                                              NodeOutput r_decoded[3])
{
  for (const int c : IndexRange(3)) {
    if (xyz[c].socket == nullptr) {
      return false;
    }
    bNode *doubled = math_constant_node_add(
        tree, grid, r_nodes, NODE_MATH_MULTIPLY, xyz[c], 2.0f);
    bNode *decoded = (doubled != nullptr) ?
                         math_constant_node_add(tree,
                                                grid,
                                                r_nodes,
                                                NODE_MATH_SUBTRACT,
                                                {doubled, socket_out(*doubled, "Value")},
                                                1.0f) :
                         nullptr;
    r_decoded[c] = (decoded != nullptr) ? NodeOutput{decoded, socket_out(*decoded, "Value")} :
                                          NodeOutput{};
    if (r_decoded[c].socket == nullptr) {
      return false;
    }
  }
  return true;
}

NodeOutput PaintLayersTreeBuilder::generator_facing_chain_ensure(bNodeTree &tree,
                                                                 LayerGroup &group,
                                                                 const MaterialPaintLayer &layer,
                                                                 bNode &map,
                                                                 const int dir_x_i,
                                                                 const int dir_y_i,
                                                                 const int dir_z_i,
                                                                 const int align_i,
                                                                 Vector<bNode *> &r_nodes_made)
{
  /* The baked world normal at the placed UV, packed 0.5 n + 0.5 a component: decoded back to the
   * vector, dotted with the row's normalized direction -- its length is not a width the user
   * tunes, the falloff is, so the graph normalizes as the CPU does -- and fallen off by the
   * alignment. Neither side renormalizes the decoded vector, so the bilinear drift the
   * interpolation makes is the same on both. The chain the Facing and the Dust share, the one the
   * CPU's facing stage spells. */
  bNodeSocket *color_out = socket_out(map, "Color");
  if (color_out == nullptr) {
    return {};
  }
  NodeOutput xyz[3];
  if (!separate_xyz_node_add(tree, grid_, r_nodes_made, {&map, color_out}, xyz)) {
    return {};
  }
  NodeOutput decoded[3];
  if (!generator_normal_decode_nodes_add(tree, grid_, r_nodes_made, xyz, decoded)) {
    return {};
  }
  const NodeOutput sampled = combine_xyz_node_add(tree, grid_, r_nodes_made, decoded);
  if (sampled.socket == nullptr) {
    return {};
  }
  bNodeSocket *dir_x = this->generator_param_input(group, layer, dir_x_i);
  bNodeSocket *dir_y = this->generator_param_input(group, layer, dir_y_i);
  bNodeSocket *dir_z = this->generator_param_input(group, layer, dir_z_i);
  if (dir_x == nullptr || dir_y == nullptr || dir_z == nullptr) {
    return {};
  }
  const NodeOutput dir_xyz[3] = {
      {group.group_input, dir_x}, {group.group_input, dir_y}, {group.group_input, dir_z}};
  const NodeOutput direction = combine_xyz_node_add(tree, grid_, r_nodes_made, dir_xyz);
  if (direction.socket == nullptr) {
    return {};
  }
  bNode *normalized = vector_math_node_add(
      tree, grid_, r_nodes_made, NODE_VECTOR_MATH_NORMALIZE, direction, {});
  const NodeOutput unit = (normalized != nullptr) ?
                              NodeOutput{normalized, socket_out(*normalized, "Vector")} :
                              NodeOutput{};
  if (unit.socket == nullptr) {
    return {};
  }
  bNode *dot = vector_math_node_add(
      tree, grid_, r_nodes_made, NODE_VECTOR_MATH_DOT_PRODUCT, sampled, unit);
  const NodeOutput facing = (dot != nullptr) ? NodeOutput{dot, socket_out(*dot, "Value")} :
                                              NodeOutput{};
  if (facing.socket == nullptr) {
    return {};
  }

  /* The alignment's falloff, the window the CPU's facing stage spells: the dot walked from the
   * alignment's low edge (one minus the falloff) to the perfect alignment, clamped. The falloff
   * itself is the alignment floored at 1e-4, the CPU's own clamp, so a zero alignment walks the
   * same window on both sides instead of asking the divide for an infinity. */
  NodeOutput fallen = facing;
  if (bNodeSocket *align = this->generator_param_input(group, layer, align_i)) {
    bNode *falloff = math_constant_node_add(
        tree, grid_, r_nodes_made, NODE_MATH_MAXIMUM, {group.group_input, align}, 1e-4f);
    NodeOutput falloff_out = (falloff != nullptr) ?
                                 NodeOutput{falloff, socket_out(*falloff, "Value")} :
                                 NodeOutput{};
    NodeOutput span = (falloff_out.socket != nullptr) ?
                          math_node_add(tree,
                                        grid_,
                                        r_nodes_made,
                                        NODE_MATH_SUBTRACT,
                                        value_node_add(tree, grid_, r_nodes_made, 1.0f),
                                        falloff_out) :
                          NodeOutput{};
    NodeOutput walked = (span.socket != nullptr) ?
                            math_node_add(tree,
                                          grid_,
                                          r_nodes_made,
                                          NODE_MATH_DIVIDE,
                                          math_node_add(
                                              tree, grid_, r_nodes_made, NODE_MATH_SUBTRACT, facing, span),
                                          falloff_out) :
                            NodeOutput{};
    if (walked.socket != nullptr) {
      walked.node->custom2 = SHD_MATH_CLAMP;
    }
    fallen = walked;
  }
  return fallen;
}

GeneratorFactor PaintLayersTreeBuilder::generator_facing_factor_ensure(
    bNodeTree &tree, LayerGroup &group, const MaterialPaintLayer &layer, const NodeOutput *raw_offset)
{
  if (raw_offset == nullptr) {
    if (const GeneratorFactor *cached = generator_factors_.lookup_ptr(&layer)) {
      return *cached;
    }
  }
  Vector<bNode *> nodes_made;
  const auto discard = [&]() -> GeneratorFactor {
    this->nodes_discard(tree, nodes_made);
    return {};
  };

  bNode *map = nullptr;
  NodeOutput placed;
  if (!this->generator_mesh_map_read_ensure(
          tree, group, layer, nodes_made, map, placed, raw_offset))
  {
    return discard();
  }
  const NodeOutput fallen = this->generator_facing_chain_ensure(tree,
                                                                group,
                                                                layer,
                                                                *map,
                                                                PAINT_LAYER_GEN_FACING_DIR_X,
                                                                PAINT_LAYER_GEN_FACING_DIR_Y,
                                                                PAINT_LAYER_GEN_FACING_DIR_Z,
                                                                PAINT_LAYER_GEN_FACING_ALIGN,
                                                                nodes_made);
  if (fallen.socket == nullptr) {
    return discard();
  }

  const NodeOutput factor = this->generator_levels_tail_ensure(tree,
                                                               group,
                                                               layer,
                                                               fallen,
                                                               PAINT_LAYER_GEN_FACING_CONTRAST,
                                                               PAINT_LAYER_GEN_FACING_BRIGHTNESS,
                                                               PAINT_LAYER_GEN_FACING_INVERT,
                                                               nodes_made);
  if (factor.socket == nullptr) {
    return discard();
  }

  GeneratorFactor out;
  out.factor = factor;
  if (raw_offset == nullptr) {
    generator_factors_.add(&layer, out);
  }
  return out;
}

GeneratorFactor PaintLayersTreeBuilder::generator_position_factor_ensure(
    bNodeTree &tree, LayerGroup &group, const MaterialPaintLayer &layer, const NodeOutput *raw_offset)
{
  if (raw_offset == nullptr) {
    if (const GeneratorFactor *cached = generator_factors_.lookup_ptr(&layer)) {
      return *cached;
    }
  }
  Vector<bNode *> nodes_made;
  const auto discard = [&]() -> GeneratorFactor {
    this->nodes_discard(tree, nodes_made);
    return {};
  };

  /* The coordinate the gradient walks: the Object or the Generated space's own output, placed
   * like every pattern's. */
  const int space = paint_layer_generator_space_of(layer);
  bNode *placed_node = this->generator_placed_coordinate_ensure(
      tree, group, layer, space, nodes_made, raw_offset);
  bNodeSocket *placed = (placed_node != nullptr) ? socket_out(*placed_node, "Vector") : nullptr;
  if (placed == nullptr) {
    return discard();
  }

  NodeOutput xyz[3];
  if (!separate_xyz_node_add(tree, grid_, nodes_made, {placed_node, placed}, xyz)) {
    return discard();
  }
  /* The axis is chosen when the graph is built, so an edit of it is a shape edit: the one
   * component's chain is laid, the others are not. */
  const int axis = clamp_i(int(paint_layer_kind_param_get(layer, PAINT_LAYER_GEN_POSITION_AXIS)),
                           0,
                           2);
  const NodeOutput component = xyz[axis];
  if (component.socket == nullptr) {
    return discard();
  }

  /* The walk from the range's start to its end: (component - start) / (end - start), clamped --
   * with the empty span killed to zero, exactly what the CPU's stage gives. The flag stands when
   * the span reads under the CPU's own 1e-9, and the product wipes the walked value then; the
   * Math node's safe divide answers zero for a span of exactly nil, but a tiny one would walk
   * the clamp's end rather than read the low state the CPU keeps. */
  bNodeSocket *start = this->generator_param_input(group, layer, PAINT_LAYER_GEN_POSITION_START);
  bNodeSocket *end = this->generator_param_input(group, layer, PAINT_LAYER_GEN_POSITION_END);
  if (start == nullptr || end == nullptr) {
    return discard();
  }
  const NodeOutput span = math_node_add(tree,
                                        grid_,
                                        nodes_made,
                                        NODE_MATH_SUBTRACT,
                                        {group.group_input, end},
                                        {group.group_input, start});
  if (span.socket == nullptr) {
    return discard();
  }
  const NodeOutput span_abs = generator_math_out(
      math_constant_node_add(tree, grid_, nodes_made, NODE_MATH_ABSOLUTE, span, 0.0f));
  const NodeOutput degenerate = (span_abs.socket != nullptr) ?
                                    generator_math_out(math_constant_node_add(tree,
                                                                  grid_,
                                                                  nodes_made,
                                                                  NODE_MATH_LESS_THAN,
                                                                  span_abs,
                                                                  1e-9f)) :
                                    NodeOutput{};
  const NodeOutput kill = (degenerate.socket != nullptr) ?
                              math_node_add(tree,
                                            grid_,
                                            nodes_made,
                                            NODE_MATH_SUBTRACT,
                                            value_node_add(tree, grid_, nodes_made, 1.0f),
                                            degenerate) :
                              NodeOutput{};
  const NodeOutput offset = math_node_add(
      tree, grid_, nodes_made, NODE_MATH_SUBTRACT, component, {group.group_input, start});
  const NodeOutput walked = (offset.socket != nullptr) ?
                                math_node_add(
                                    tree, grid_, nodes_made, NODE_MATH_DIVIDE, offset, span) :
                                NodeOutput{};
  const NodeOutput walked_out = (walked.socket != nullptr && kill.socket != nullptr) ?
                                    math_node_add(tree,
                                                  grid_,
                                                  nodes_made,
                                                  NODE_MATH_MULTIPLY,
                                                  walked,
                                                  kill) :
                                    NodeOutput{};
  if (walked_out.socket == nullptr) {
    return discard();
  }
  walked_out.node->custom2 = SHD_MATH_CLAMP;

  const NodeOutput factor = this->generator_levels_tail_ensure(tree,
                                                               group,
                                                               layer,
                                                               walked_out,
                                                               PAINT_LAYER_GEN_POSITION_CONTRAST,
                                                               PAINT_LAYER_GEN_POSITION_BRIGHTNESS,
                                                               PAINT_LAYER_GEN_POSITION_INVERT,
                                                               nodes_made);
  if (factor.socket == nullptr) {
    return discard();
  }

  GeneratorFactor out;
  out.factor = factor;
  if (raw_offset == nullptr) {
    generator_factors_.add(&layer, out);
  }
  return out;
}

/** The mesh-map generators' emissions are the factor over the ramp tail every pattern shares. */
static KindEmitResult generator_mesh_map_gpu_emit(PaintLayersTreeBuilder &builder,
                                                  const RowEmitContext &ctx)
{
  const GeneratorFactor pattern = builder.generator_mesh_map_factor_ensure(
      ctx.tree, ctx.group, ctx.layer);
  if (pattern.factor.socket == nullptr) {
    return {};
  }
  return generator_global_emit(builder,
                               ctx,
                               pattern,
                               [&](const NodeOutput &offset) {
                                 return builder.generator_mesh_map_factor_ensure(
                                     ctx.tree, ctx.group, ctx.layer, &offset);
                               });
}

KindEmitResult paint_layer_generator_ambient_occlusion_gpu_emit(PaintLayersTreeBuilder &builder,
                                                                const RowEmitContext &ctx)
{
  return generator_mesh_map_gpu_emit(builder, ctx);
}

KindEmitResult paint_layer_generator_edge_gpu_emit(PaintLayersTreeBuilder &builder,
                                                   const RowEmitContext &ctx)
{
  return generator_mesh_map_gpu_emit(builder, ctx);
}

KindEmitResult paint_layer_generator_object_random_gpu_emit(PaintLayersTreeBuilder &builder,
                                                            const RowEmitContext &ctx)
{
  return generator_mesh_map_gpu_emit(builder, ctx);
}

KindEmitResult paint_layer_generator_facing_gpu_emit(PaintLayersTreeBuilder &builder,
                                                     const RowEmitContext &ctx)
{
  const GeneratorFactor pattern = builder.generator_facing_factor_ensure(
      ctx.tree, ctx.group, ctx.layer);
  if (pattern.factor.socket == nullptr) {
    return {};
  }
  return generator_global_emit(builder,
                               ctx,
                               pattern,
                               [&](const NodeOutput &offset) {
                                 return builder.generator_facing_factor_ensure(
                                     ctx.tree, ctx.group, ctx.layer, &offset);
                               });
}

KindEmitResult paint_layer_generator_position_gpu_emit(PaintLayersTreeBuilder &builder,
                                                       const RowEmitContext &ctx)
{
  const GeneratorFactor pattern = builder.generator_position_factor_ensure(
      ctx.tree, ctx.group, ctx.layer);
  if (pattern.factor.socket == nullptr) {
    return {};
  }
  return generator_global_emit(builder,
                               ctx,
                               pattern,
                               [&](const NodeOutput &offset) {
                                 return builder.generator_position_factor_ensure(
                                     ctx.tree, ctx.group, ctx.layer, &offset);
                               });
}

KindEmitResult paint_layer_generator_thickness_gpu_emit(PaintLayersTreeBuilder &builder,
                                                        const RowEmitContext &ctx)
{
  return generator_mesh_map_gpu_emit(builder, ctx);
}

KindEmitResult paint_layer_generator_uv_border_gpu_emit(PaintLayersTreeBuilder &builder,
                                                        const RowEmitContext &ctx)
{
  return generator_mesh_map_gpu_emit(builder, ctx);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name The compound generators: Dirt, Edge Wear, Dust
 *
 * One baked atlas, one grunge noise of the pattern's own, one smoothstep window, the levels: the
 * parts the three share are the builder methods above; what a kind adds is its own arithmetic,
 * the same one its CPU stage spells. The Dirt reads the Ambient Occlusion's occluded side, the
 * Edge Wear the Curvature's chosen side weighted by a second atlas, the Dust the World Normals'
 * facing angle. \{ */

NodeOutput PaintLayersTreeBuilder::generator_compound_noise_ensure(
    bNodeTree &tree,
    LayerGroup &group,
    const MaterialPaintLayer &layer,
    const NodeOutput raw_vector,
    const int scale_i,
    const int detail_i,
    const int roughness_i,
    const int distortion_i,
    const int rotation_i,
    const int offset_x_i,
    const int offset_y_i,
    const int seed_i,
    Vector<bNode *> &r_nodes)
{
  /* The pattern's own grunge: an FBM noise node whose coordinate is the kind's transform of the
   * raw UV -- scale, rotation, offset, seed -- so the atlas placement never moves the noise. The
   * node's own Scale stays one: the uniform scale is the transform's first step. */
  bNodeSocket *scale_socket = this->generator_param_input(group, layer, scale_i);
  bNodeSocket *rotation_socket = this->generator_param_input(group, layer, rotation_i);
  bNodeSocket *offset_x_socket = this->generator_param_input(group, layer, offset_x_i);
  bNodeSocket *offset_y_socket = this->generator_param_input(group, layer, offset_y_i);
  if (raw_vector.socket == nullptr || scale_socket == nullptr || rotation_socket == nullptr ||
      offset_x_socket == nullptr || offset_y_socket == nullptr)
  {
    return {};
  }
  const auto vector_out = [](bNode *node) -> NodeOutput {
    return (node != nullptr) ? NodeOutput{node, socket_out(*node, "Vector")} : NodeOutput{};
  };
  const NodeOutput zero = value_node_add(tree, grid_, r_nodes, 0.0f);
  const NodeOutput one = value_node_add(tree, grid_, r_nodes, 1.0f);
  if (zero.socket == nullptr || one.socket == nullptr) {
    return {};
  }
  const NodeOutput scale_value{group.group_input, scale_socket};
  const NodeOutput scale_xyz[3] = {scale_value, scale_value, one};
  const NodeOutput scale_vector = combine_xyz_node_add(tree, grid_, r_nodes, scale_xyz);
  if (scale_vector.socket == nullptr) {
    return {};
  }
  const NodeOutput scaled = vector_out(vector_math_node_add(
      tree, grid_, r_nodes, NODE_VECTOR_MATH_MULTIPLY, raw_vector, scale_vector));
  if (scaled.socket == nullptr) {
    return {};
  }

  /* The turn travels as radians, the convention the Vector Rotate node and the CPU share. */
  const NodeOutput radians = generator_math_out(math_constant_node_add(
      tree,
      grid_,
      r_nodes,
      NODE_MATH_MULTIPLY,
      {group.group_input, rotation_socket},
      DEG2RADF(1.0f)));
  if (radians.socket == nullptr) {
    return {};
  }
  const NodeOutput rotation_xyz[3] = {zero, zero, radians};
  const NodeOutput rotation = combine_xyz_node_add(tree, grid_, r_nodes, rotation_xyz);
  if (rotation.socket == nullptr) {
    return {};
  }
  bNode *rotate = bke::node_add_static_node(nullptr, tree, SH_NODE_VECTOR_ROTATE);
  bNodeSocket *rotate_vector = (rotate != nullptr) ? socket_in(*rotate, "Vector") : nullptr;
  bNodeSocket *rotate_rotation = (rotate != nullptr) ? socket_in(*rotate, "Rotation") : nullptr;
  bNodeSocket *rotate_out = (rotate != nullptr) ? socket_out(*rotate, "Vector") : nullptr;
  if (rotate == nullptr || rotate_vector == nullptr || rotate_rotation == nullptr ||
      rotate_out == nullptr)
  {
    if (rotate != nullptr) {
      bke::node_remove_node(nullptr, tree, *rotate, true, false);
    }
    return {};
  }
  rotate->custom1 = NODE_VECTOR_ROTATE_TYPE_EULER_XYZ;
  grid_.place_extra(*rotate);
  r_nodes.append(rotate);
  bke::node_add_link(tree, *scaled.node, *scaled.socket, *rotate, *rotate_vector);
  bke::node_add_link(tree, *rotation.node, *rotation.socket, *rotate, *rotate_rotation);
  const NodeOutput rotated{rotate, rotate_out};

  const NodeOutput offset_xyz[3] = {
      {group.group_input, offset_x_socket}, {group.group_input, offset_y_socket}, zero};
  const NodeOutput offset = combine_xyz_node_add(tree, grid_, r_nodes, offset_xyz);
  if (offset.socket == nullptr) {
    return {};
  }
  const NodeOutput moved = vector_out(
      vector_math_node_add(tree, grid_, r_nodes, NODE_VECTOR_MATH_ADD, rotated, offset));
  if (moved.socket == nullptr) {
    return {};
  }

  const float3 seed = paint_layer_generator_seed_offset(
      int(paint_layer_kind_param_get(layer, seed_i)));
  bNode *shifted = vector_math_node_add(
      tree, grid_, r_nodes, NODE_VECTOR_MATH_ADD, moved, {});
  bNodeSocket *seed_in = (shifted != nullptr) ? socket_in(*shifted, "Vector_001") : nullptr;
  if (shifted == nullptr || seed_in == nullptr || seed_in->default_value == nullptr) {
    return {};
  }
  const float seed_value[3] = {seed.x, seed.y, seed.z};
  copy_v3_v3(static_cast<bNodeSocketValueVector *>(seed_in->default_value)->value, seed_value);
  const NodeOutput noise_coordinate{shifted, socket_out(*shifted, "Vector")};
  if (noise_coordinate.socket == nullptr) {
    return {};
  }

  bNode *noise = bke::node_add_static_node(nullptr, tree, SH_NODE_TEX_NOISE);
  if (noise == nullptr || noise->storage == nullptr) {
    return {};
  }
  NodeTexNoise &tex = *static_cast<NodeTexNoise *>(noise->storage);
  tex.dimensions = 2;
  tex.type = SHD_NOISE_FBM;
  tex.normalize = 1;
  nodes::update_node_declaration_and_sockets(tree, *noise);
  grid_.place_extra(*noise);
  r_nodes.append(noise);
  bNodeSocket *vector_in = socket_in(*noise, "Vector");
  bNodeSocket *scale_in = socket_in(*noise, "Scale");
  bNodeSocket *fac_out = socket_out(*noise, "Fac");
  if (vector_in == nullptr || scale_in == nullptr || fac_out == nullptr) {
    return {};
  }
  if (scale_in->default_value != nullptr) {
    static_cast<bNodeSocketValueFloat *>(scale_in->default_value)->value = 1.0f;
  }
  bke::node_add_link(tree,
                     *noise_coordinate.node,
                     *noise_coordinate.socket,
                     *noise,
                     *vector_in);
  const auto wire = [&](const int index, const char *socket_name) -> bool {
    bNodeSocket *value = this->generator_param_input(group, layer, index);
    bNodeSocket *target = socket_in(*noise, socket_name);
    if (value == nullptr || target == nullptr) {
      return false;
    }
    bke::node_add_link(tree, *group.group_input, *value, *noise, *target);
    return true;
  };
  if (!wire(detail_i, "Detail") || !wire(roughness_i, "Roughness") ||
      !wire(distortion_i, "Distortion"))
  {
    return {};
  }
  return {noise, fac_out};
}

NodeOutput PaintLayersTreeBuilder::generator_grunge_window_ensure(
    bNodeTree &tree,
    LayerGroup &group,
    const MaterialPaintLayer &layer,
    const NodeOutput noise_fac,
    const int threshold_i,
    const int soften_i,
    Vector<bNode *> &r_nodes)
{
  /* The smoothstep the CPU's grunge window spells, in Math nodes the fixture evaluates:
   * t = clamp((noise - threshold) / soften, 0, 1), then t squared over (3 - 2 t). The soften is
   * floored at 1e-4, the CPU's own clamp, so a zero soften walks the same window on both sides
   * instead of asking the divide for an infinity. */
  bNodeSocket *threshold = this->generator_param_input(group, layer, threshold_i);
  bNodeSocket *soften = this->generator_param_input(group, layer, soften_i);
  if (threshold == nullptr || soften == nullptr) {
    return {};
  }
  const NodeOutput soften_out = generator_math_out(math_constant_node_add(
      tree, grid_, r_nodes, NODE_MATH_MAXIMUM, {group.group_input, soften}, 1e-4f));
  if (soften_out.socket == nullptr) {
    return {};
  }
  const NodeOutput offset = math_node_add(tree,
                                          grid_,
                                          r_nodes,
                                          NODE_MATH_SUBTRACT,
                                          noise_fac,
                                          {group.group_input, threshold});
  if (offset.socket == nullptr) {
    return {};
  }
  const NodeOutput walked = math_node_add(
      tree, grid_, r_nodes, NODE_MATH_DIVIDE, offset, soften_out);
  if (walked.socket == nullptr) {
    return {};
  }
  walked.node->custom2 = SHD_MATH_CLAMP;
  const NodeOutput squared = math_node_add(
      tree, grid_, r_nodes, NODE_MATH_MULTIPLY, walked, walked);
  const NodeOutput twice = generator_math_out(
      math_constant_node_add(tree, grid_, r_nodes, NODE_MATH_MULTIPLY, walked, 2.0f));
  if (squared.socket == nullptr || twice.socket == nullptr) {
    return {};
  }
  const NodeOutput inner = math_node_add(tree,
                                         grid_,
                                         r_nodes,
                                         NODE_MATH_SUBTRACT,
                                         value_node_add(tree, grid_, r_nodes, 3.0f),
                                         twice);
  if (inner.socket == nullptr) {
    return {};
  }
  return math_node_add(tree, grid_, r_nodes, NODE_MATH_MULTIPLY, squared, inner);
}

/** A Mix in float mode between the constant one and \a broken by \a mix_i's socket, the lerp
 * the noise mix walks a plain mask by. Empty when the mix input or a node is missing. */
NodeOutput PaintLayersTreeBuilder::generator_mix_with_one_ensure(bNodeTree &tree,
                                                                 LayerGroup &group,
                                                                 const MaterialPaintLayer &layer,
                                                                 const NodeOutput broken,
                                                                 const int mix_i,
                                                                 Vector<bNode *> &r_nodes)
{
  bNodeSocket *mix = this->generator_param_input(group, layer, mix_i);
  if (mix == nullptr) {
    return {};
  }
  bNode *mixer = mix_float_node_add(tree);
  if (mixer == nullptr) {
    return {};
  }
  grid_.place_extra(*mixer);
  r_nodes.append(mixer);
  bNodeSocket *a = socket_in(*mixer, "A_Float");
  bNodeSocket *b = socket_in(*mixer, "B_Float");
  bNodeSocket *fac = socket_in(*mixer, "Factor_Float");
  bNodeSocket *out = socket_out(*mixer, "Result_Float");
  if (a == nullptr || b == nullptr || fac == nullptr || out == nullptr) {
    return {};
  }
  if (a->default_value != nullptr) {
    static_cast<bNodeSocketValueFloat *>(a->default_value)->value = 1.0f;
  }
  bke::node_add_link(tree, *broken.node, *broken.socket, *mixer, *b);
  bke::node_add_link(tree, *group.group_input, *mix, *mixer, *fac);
  return {mixer, out};
}

CompoundAtlasRead PaintLayersTreeBuilder::generator_compound_atlas_ensure(
    bNodeTree &tree,
    LayerGroup &group,
    const MaterialPaintLayer &layer,
    Vector<bNode *> &nodes_made,
    const NodeOutput *raw_offset)
{
  CompoundAtlasRead read;
  bNode *map = nullptr;
  if (!this->generator_mesh_map_read_ensure(
          tree, group, layer, nodes_made, map, read.placed_vector, raw_offset))
  {
    return read;
  }
  read.primary_map = map;
  read.value = this->generator_mesh_map_value_ensure(tree, layer, *map, nodes_made);
  if (read.value.socket == nullptr) {
    return read;
  }

  /* The secondary atlas a compound weights by, best-effort: a bake not laid yet reads as no
   * weight, the same answer the CPU's absent payload gives. */
  const int kind = paint_layer_generator_kind_of(layer);
  const int8_t secondary_type = paint_layer_generator_mesh_map_atlas_type_secondary(kind);
  if (secondary_type >= 0) {
    const MaterialMeshMapSlot *secondary_slot = BKE_mesh_maps_slot_find(this->ma_, secondary_type);
    Image *secondary = (secondary_slot != nullptr) ? secondary_slot->image : nullptr;
    if (secondary != nullptr) {
      bNode *secondary_map = this->image_map_node_add(tree, *secondary);
      if (secondary_map != nullptr) {
        if (NodeTexImage *storage = static_cast<NodeTexImage *>(secondary_map->storage)) {
          storage->extension = SHD_IMAGE_EXTENSION_EXTEND;
        }
        grid_.place_extra(*secondary_map);
        nodes_made.append(secondary_map);
        bNodeSocket *secondary_vector = socket_in(*secondary_map, "Vector");
        bNodeSocket *secondary_color = socket_out(*secondary_map, "Color");
        if (secondary_vector != nullptr && secondary_color != nullptr &&
            read.placed_vector.socket != nullptr)
        {
          bke::node_add_link(tree,
                             *read.placed_vector.node,
                             *read.placed_vector.socket,
                             *secondary_map,
                             *secondary_vector);
          NodeOutput secondary_xyz[3];
          if (separate_xyz_node_add(
                  tree, grid_, nodes_made, {secondary_map, secondary_color}, secondary_xyz) &&
              secondary_xyz[0].socket != nullptr)
          {
            read.secondary = secondary_xyz[0];
            read.secondary_valid = true;
          }
        }
      }
    }
  }
  return read;
}

GeneratorFactor PaintLayersTreeBuilder::generator_dirt_factor_ensure(
    bNodeTree &tree, LayerGroup &group, const MaterialPaintLayer &layer, const NodeOutput *raw_offset)
{
  if (raw_offset == nullptr) {
    if (const GeneratorFactor *cached = generator_factors_.lookup_ptr(&layer)) {
      return *cached;
    }
  }
  Vector<bNode *> nodes_made;
  const auto discard = [&]() -> GeneratorFactor {
    this->nodes_discard(tree, nodes_made);
    return {};
  };

  const CompoundAtlasRead read = this->generator_compound_atlas_ensure(
      tree, group, layer, nodes_made, raw_offset);
  if (read.value.socket == nullptr || read.placed_vector.socket == nullptr) {
    return discard();
  }

  /* The occluded side: what a cavity is, where grime settles. */
  const NodeOutput cavity = math_node_add(tree,
                                          grid_,
                                          nodes_made,
                                          NODE_MATH_SUBTRACT,
                                          value_node_add(tree, grid_, nodes_made, 1.0f),
                                          read.value);

  const NodeOutput noise = this->generator_compound_noise_ensure(
      tree,
      group,
      layer,
      read.placed_vector,
      PAINT_LAYER_GEN_DIRT_NOISE_SCALE,
      PAINT_LAYER_GEN_DIRT_NOISE_DETAIL,
      PAINT_LAYER_GEN_DIRT_NOISE_ROUGHNESS,
      PAINT_LAYER_GEN_DIRT_NOISE_DISTORTION,
      PAINT_LAYER_GEN_DIRT_NOISE_ROTATION,
      PAINT_LAYER_GEN_DIRT_NOISE_OFFSET_X,
      PAINT_LAYER_GEN_DIRT_NOISE_OFFSET_Y,
      PAINT_LAYER_GEN_DIRT_NOISE_SEED,
      nodes_made);
  NodeOutput patched;
  if (cavity.socket != nullptr && noise.socket != nullptr) {
    const NodeOutput grunge = this->generator_grunge_window_ensure(tree,
                                                                   group,
                                                                   layer,
                                                                   noise,
                                                                   PAINT_LAYER_GEN_DIRT_THRESHOLD,
                                                                   PAINT_LAYER_GEN_DIRT_SOFTEN,
                                                                   nodes_made);
    if (grunge.socket != nullptr) {
      patched = math_node_add(tree, grid_, nodes_made, NODE_MATH_MULTIPLY, cavity, grunge);
    }
  }
  if (patched.socket == nullptr) {
    return discard();
  }

  const NodeOutput factor = this->generator_levels_tail_ensure(tree,
                                                               group,
                                                               layer,
                                                               patched,
                                                               PAINT_LAYER_GEN_DIRT_CONTRAST,
                                                               PAINT_LAYER_GEN_DIRT_BRIGHTNESS,
                                                               PAINT_LAYER_GEN_DIRT_INVERT,
                                                               nodes_made);
  if (factor.socket == nullptr) {
    return discard();
  }
  GeneratorFactor out;
  out.factor = factor;
  if (raw_offset == nullptr) {
    generator_factors_.add(&layer, out);
  }
  return out;
}

GeneratorFactor PaintLayersTreeBuilder::generator_edge_wear_factor_ensure(
    bNodeTree &tree, LayerGroup &group, const MaterialPaintLayer &layer, const NodeOutput *raw_offset)
{
  if (raw_offset == nullptr) {
    if (const GeneratorFactor *cached = generator_factors_.lookup_ptr(&layer)) {
      return *cached;
    }
  }
  Vector<bNode *> nodes_made;
  const auto discard = [&]() -> GeneratorFactor {
    this->nodes_discard(tree, nodes_made);
    return {};
  };

  const CompoundAtlasRead read = this->generator_compound_atlas_ensure(
      tree, group, layer, nodes_made, raw_offset);
  if (read.value.socket == nullptr || read.placed_vector.socket == nullptr) {
    return discard();
  }
  const NodeOutput occlusion = read.secondary;
  const bool occlusion_valid = read.secondary_valid;

  const int mode = int(paint_layer_kind_param_get(layer, PAINT_LAYER_GEN_EDGE_WEAR_MODE));
  const NodeOutput edge = this->generator_curvature_side_ensure(tree, nodes_made, read.value, mode);
  if (edge.socket == nullptr) {
    return discard();
  }

  const NodeOutput noise = this->generator_compound_noise_ensure(
      tree,
      group,
      layer,
      read.placed_vector,
      PAINT_LAYER_GEN_EDGE_WEAR_NOISE_SCALE,
      PAINT_LAYER_GEN_EDGE_WEAR_NOISE_DETAIL,
      PAINT_LAYER_GEN_EDGE_WEAR_NOISE_ROUGHNESS,
      PAINT_LAYER_GEN_EDGE_WEAR_NOISE_DISTORTION,
      PAINT_LAYER_GEN_EDGE_WEAR_NOISE_ROTATION,
      PAINT_LAYER_GEN_EDGE_WEAR_NOISE_OFFSET_X,
      PAINT_LAYER_GEN_EDGE_WEAR_NOISE_OFFSET_Y,
      PAINT_LAYER_GEN_EDGE_WEAR_NOISE_SEED,
      nodes_made);
  NodeOutput broken = edge;
  if (noise.socket != nullptr) {
    const NodeOutput grunge = this->generator_grunge_window_ensure(
        tree,
        group,
        layer,
        noise,
        PAINT_LAYER_GEN_EDGE_WEAR_THRESHOLD,
        PAINT_LAYER_GEN_EDGE_WEAR_SOFTEN,
        nodes_made);
    if (grunge.socket != nullptr) {
      /* The noise mix walks a plain edge mask to the patchy one. */
      NodeOutput mixed = this->generator_mix_with_one_ensure(
          tree, group, layer, grunge, PAINT_LAYER_GEN_EDGE_WEAR_NOISE_MIX, nodes_made);
      if (mixed.socket != nullptr) {
        broken = math_node_add(tree, grid_, nodes_made, NODE_MATH_MULTIPLY, edge, mixed);
      }
    }
  }
  if (broken.socket == nullptr) {
    return discard();
  }

  /* The occluded edges weigh: lerp(1, 1 - occlusion, ao_mix) times the wear. A missing AO bake
   * reads as no weight, the multiplier one -- the CPU's absent payload answers the same. */
  NodeOutput weighted = broken;
  if (occlusion_valid && occlusion.socket != nullptr) {
    const NodeOutput open_side = math_node_add(tree,
                                               grid_,
                                               nodes_made,
                                               NODE_MATH_SUBTRACT,
                                               value_node_add(tree, grid_, nodes_made, 1.0f),
                                               occlusion);
    if (open_side.socket != nullptr) {
      const NodeOutput ao_lerp = this->generator_mix_with_one_ensure(
          tree, group, layer, open_side, PAINT_LAYER_GEN_EDGE_WEAR_AO_MIX, nodes_made);
      if (ao_lerp.socket != nullptr) {
        weighted = math_node_add(tree, grid_, nodes_made, NODE_MATH_MULTIPLY, broken, ao_lerp);
      }
    }
  }
  if (weighted.socket == nullptr) {
    return discard();
  }

  const NodeOutput factor = this->generator_levels_tail_ensure(
      tree,
      group,
      layer,
      weighted,
      PAINT_LAYER_GEN_EDGE_WEAR_CONTRAST,
      PAINT_LAYER_GEN_EDGE_WEAR_BRIGHTNESS,
      PAINT_LAYER_GEN_EDGE_WEAR_INVERT,
      nodes_made);
  if (factor.socket == nullptr) {
    return discard();
  }
  GeneratorFactor out;
  out.factor = factor;
  if (raw_offset == nullptr) {
    generator_factors_.add(&layer, out);
  }
  return out;
}

GeneratorFactor PaintLayersTreeBuilder::generator_dust_factor_ensure(
    bNodeTree &tree, LayerGroup &group, const MaterialPaintLayer &layer, const NodeOutput *raw_offset)
{
  if (raw_offset == nullptr) {
    if (const GeneratorFactor *cached = generator_factors_.lookup_ptr(&layer)) {
      return *cached;
    }
  }
  Vector<bNode *> nodes_made;
  const auto discard = [&]() -> GeneratorFactor {
    this->nodes_discard(tree, nodes_made);
    return {};
  };

  const CompoundAtlasRead read = this->generator_compound_atlas_ensure(
      tree, group, layer, nodes_made, raw_offset);
  if (read.value.socket == nullptr || read.placed_vector.socket == nullptr ||
      read.primary_map == nullptr)
  {
    return discard();
  }

  /* The facing the Dust settles on: the world normal the atlas carries, decoded and dotted with
   * the row's normalized direction and fallen off by the alignment -- the Facing's own chain, the
   * noise the Dust's own. */
  const NodeOutput fallen = this->generator_facing_chain_ensure(tree,
                                                                group,
                                                                layer,
                                                                *read.primary_map,
                                                                PAINT_LAYER_GEN_DUST_DIR_X,
                                                                PAINT_LAYER_GEN_DUST_DIR_Y,
                                                                PAINT_LAYER_GEN_DUST_DIR_Z,
                                                                PAINT_LAYER_GEN_DUST_ALIGN,
                                                                nodes_made);
  if (fallen.socket == nullptr) {
    return discard();
  }

  const NodeOutput noise = this->generator_compound_noise_ensure(
      tree,
      group,
      layer,
      read.placed_vector,
      PAINT_LAYER_GEN_DUST_NOISE_SCALE,
      PAINT_LAYER_GEN_DUST_NOISE_DETAIL,
      PAINT_LAYER_GEN_DUST_NOISE_ROUGHNESS,
      PAINT_LAYER_GEN_DUST_NOISE_DISTORTION,
      PAINT_LAYER_GEN_DUST_NOISE_ROTATION,
      PAINT_LAYER_GEN_DUST_NOISE_OFFSET_X,
      PAINT_LAYER_GEN_DUST_NOISE_OFFSET_Y,
      PAINT_LAYER_GEN_DUST_NOISE_SEED,
      nodes_made);
  NodeOutput settled = fallen;
  if (noise.socket != nullptr) {
    const NodeOutput grunge = this->generator_grunge_window_ensure(tree,
                                                                   group,
                                                                   layer,
                                                                   noise,
                                                                   PAINT_LAYER_GEN_DUST_THRESHOLD,
                                                                   PAINT_LAYER_GEN_DUST_SOFTEN,
                                                                   nodes_made);
    if (grunge.socket != nullptr) {
      NodeOutput mixed = this->generator_mix_with_one_ensure(
          tree, group, layer, grunge, PAINT_LAYER_GEN_DUST_NOISE_MIX, nodes_made);
      if (mixed.socket != nullptr) {
        settled = math_node_add(tree, grid_, nodes_made, NODE_MATH_MULTIPLY, fallen, mixed);
      }
    }
  }
  if (settled.socket == nullptr) {
    return discard();
  }

  const NodeOutput factor = this->generator_levels_tail_ensure(tree,
                                                               group,
                                                               layer,
                                                               settled,
                                                               PAINT_LAYER_GEN_DUST_CONTRAST,
                                                               PAINT_LAYER_GEN_DUST_BRIGHTNESS,
                                                               PAINT_LAYER_GEN_DUST_INVERT,
                                                               nodes_made);
  if (factor.socket == nullptr) {
    return discard();
  }
  GeneratorFactor out;
  out.factor = factor;
  if (raw_offset == nullptr) {
    generator_factors_.add(&layer, out);
  }
  return out;
}

/** The compound emissions are the factor over the ramp tail every pattern shares. */
static KindEmitResult generator_factor_gpu_emit(
    PaintLayersTreeBuilder &builder,
    const RowEmitContext &ctx,
    GeneratorFactor (PaintLayersTreeBuilder::*ensure)(bNodeTree &,
                                                      LayerGroup &,
                                                      const MaterialPaintLayer &,
                                                      const NodeOutput *))
{
  const GeneratorFactor pattern = (builder.*ensure)(ctx.tree, ctx.group, ctx.layer, nullptr);
  if (pattern.factor.socket == nullptr) {
    return {};
  }
  return generator_global_emit(builder,
                               ctx,
                               pattern,
                               [&](const NodeOutput &offset) {
                                 return (builder.*ensure)(
                                     ctx.tree, ctx.group, ctx.layer, &offset);
                               });
}

KindEmitResult paint_layer_generator_dirt_gpu_emit(PaintLayersTreeBuilder &builder,
                                                   const RowEmitContext &ctx)
{
  return generator_factor_gpu_emit(
      builder, ctx, &PaintLayersTreeBuilder::generator_dirt_factor_ensure);
}

KindEmitResult paint_layer_generator_edge_wear_gpu_emit(PaintLayersTreeBuilder &builder,
                                                        const RowEmitContext &ctx)
{
  return generator_factor_gpu_emit(
      builder, ctx, &PaintLayersTreeBuilder::generator_edge_wear_factor_ensure);
}

KindEmitResult paint_layer_generator_dust_gpu_emit(PaintLayersTreeBuilder &builder,
                                                   const RowEmitContext &ctx)
{
  return generator_factor_gpu_emit(
      builder, ctx, &PaintLayersTreeBuilder::generator_dust_factor_ensure);
}

/** \} */

}  // namespace bke::paint_layers
}  // namespace blender
