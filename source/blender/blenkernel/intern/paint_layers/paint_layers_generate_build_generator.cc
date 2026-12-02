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

/* The five single-node patterns: each entry of the table names its own emission, and the five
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
  return builder.generator_ramp_emit(ctx, pattern);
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

KindEmitResult paint_layer_generator_brick_gpu_emit(PaintLayersTreeBuilder &builder,
                                                    const RowEmitContext &ctx)
{
  const GeneratorFactor pattern = builder.generator_brick_factor_ensure(ctx.tree,
                                                                        ctx.group,
                                                                        ctx.layer);
  if (pattern.factor.socket == nullptr) {
    return {};
  }
  return builder.generator_ramp_emit(ctx, pattern);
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
  return builder.generator_ramp_emit(ctx, pattern);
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
    Vector<bNode *> &r_nodes_made)
{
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
  const MappingChain chain = mapping_chain_add(
      tree, *coord, *coordinate, group.group_input, offset, scale, rotation);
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
                                                       Vector<bNode *> &r_nodes_made)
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
      tree, group, layer, space, r_nodes_made);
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
    bNodeTree &tree, LayerGroup &group, const MaterialPaintLayer &layer, const char *factor_socket)
{
  if (const GeneratorFactor *cached = generator_factors_.lookup_ptr(&layer)) {
    return *cached;
  }
  Vector<bNode *> nodes_made;
  const auto discard = [&]() -> GeneratorFactor {
    this->nodes_discard(tree, nodes_made);
    return {};
  };

  bNode *pattern = this->generator_pattern_build(tree, group, layer, nodes_made);
  if (pattern == nullptr) {
    return discard();
  }
  GeneratorFactor out;
  out.factor = {pattern, socket_out(*pattern, factor_socket)};
  if (out.factor.socket == nullptr) {
    return discard();
  }
  generator_factors_.add(&layer, out);
  return out;
}

GeneratorFactor PaintLayersTreeBuilder::generator_brick_factor_ensure(bNodeTree &tree,
                                                                      LayerGroup &group,
                                                                      const MaterialPaintLayer
                                                                          &layer)
{
  if (const GeneratorFactor *cached = generator_factors_.lookup_ptr(&layer)) {
    return *cached;
  }
  Vector<bNode *> nodes_made;
  const auto discard = [&]() -> GeneratorFactor {
    this->nodes_discard(tree, nodes_made);
    return {};
  };

  bNode *pattern = this->generator_pattern_build(tree, group, layer, nodes_made);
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
  generator_factors_.add(&layer, out);
  return out;
}

GeneratorFactor PaintLayersTreeBuilder::generator_voronoi_factor_ensure(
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

  bNode *pattern = this->generator_pattern_build(tree, group, layer, nodes_made);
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
  generator_factors_.add(&layer, out);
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
    bNodeTree &tree, LayerGroup &group, const MaterialPaintLayer &layer)
{
  const PaintLayerGeneratorInfo *info = BKE_paint_layers_generator_of(layer);
  if (info == nullptr || !paint_layer_generator_is_compound(info->subtype)) {
    return {};
  }
  if (const GeneratorFactor *cached = generator_factors_.lookup_ptr(&layer)) {
    return *cached;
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
      tree, group, layer, space, nodes_made);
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
  generator_factors_.add(&layer, out);
  return out;
}

/* The emission of the compound generators: the row instantiates the shared node group of its kind
 * and the channel's ramp reads the group's Factor, the same tail every pattern shares. */
static KindEmitResult generator_compound_gpu_emit(PaintLayersTreeBuilder &builder,
                                                  const RowEmitContext &ctx)
{
  const GeneratorFactor pattern = builder.generator_compound_factor_ensure(
      ctx.tree, ctx.group, ctx.layer);
  if (pattern.factor.socket == nullptr) {
    return {};
  }
  return builder.generator_ramp_emit(ctx, pattern);
}

KindEmitResult paint_layer_generator_scratches_gpu_emit(PaintLayersTreeBuilder &builder,
                                                        const RowEmitContext &ctx)
{
  return generator_compound_gpu_emit(builder, ctx);
}

KindEmitResult paint_layer_generator_weave_gpu_emit(PaintLayersTreeBuilder &builder,
                                                    const RowEmitContext &ctx)
{
  return generator_compound_gpu_emit(builder, ctx);
}

KindEmitResult paint_layer_generator_grunge_gpu_emit(PaintLayersTreeBuilder &builder,
                                                     const RowEmitContext &ctx)
{
  return generator_compound_gpu_emit(builder, ctx);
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
  return builder.generator_ramp_emit(ctx, pattern);
}

/* -------------------------------------------------------------------- */
/** \name The Curvature generator
 *
 * The pattern of the mesh: the material's baked #MA_MESH_MAP_CURVATURE atlas read at the placed
 * UV, its red taken through the mode's arithmetic into the factor the ramp indexes. The arithmetic
 * is the one #paint_layer_generator_curvature_cpu_factor spells, node by node: the blurred ladder
 * and its bands (#generator_curvature_bands_ensure), the micro curvature the world-normal atlas
 * adds, the side the mode asks for, the balance into a state (a clamped Add, as the CPU's clamp
 * is), the contrast around the half (a clamped Add of the scaled distance), the inversion the row
 * asks for, and the global balance's clamped Add at the very end. The mode and the inversion decide
 * which nodes are built at all -- shape edits, read here at build time -- and every other parameter
 * rides the row group's value inputs, so a slider edit is a value edit. \{ */

NodeOutput PaintLayersTreeBuilder::generator_curvature_bands_ensure(
    bNodeTree &tree,
    LayerGroup &group,
    const MaterialPaintLayer &layer,
    const NodeOutput levels[PAINT_LAYER_GEN_CURVATURE_LEVELS_NUM],
    Vector<bNode *> &r_nodes_made)
{
  /* The row group's value input of \a index, or the schema's value as a constant when the group
   * has no socket for it: the formula reads the same number either way. */
  const auto param = [&](const int index) -> NodeOutput {
    if (bNodeSocket *socket = this->generator_param_input(group, layer, index)) {
      return {group.group_input, socket};
    }
    return value_node_add(tree, grid_, r_nodes_made, paint_layer_kind_param_get(layer, index));
  };

  const NodeOutput blur = param(PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR);
  if (blur.socket == nullptr) {
    return {};
  }
  /* shift = blur * #PAINT_LAYERS_CURVATURE_LEVELS_NUM: how far the ladder slides. */
  const NodeOutput shift = generator_math_out(math_constant_node_add(
      tree,
      grid_,
      r_nodes_made,
      NODE_MATH_MULTIPLY,
      blur,
      float(PAINT_LAYERS_CURVATURE_LEVELS_NUM)));
  if (shift.socket == nullptr) {
    return {};
  }
  const NodeOutput one = value_node_add(tree, grid_, r_nodes_made, 1.0f);
  if (one.socket == nullptr) {
    return {};
  }

  /* The tent of a level \a offset steps from the shifted index:
   * max(0, 1 - |offset - shift|), the CPU's #paint_layer_generator_curvature_level_weight. */
  const auto tent = [&](const float offset) -> NodeOutput {
    const NodeOutput distance = generator_math_out(
        math_constant_node_add(tree, grid_, r_nodes_made, NODE_MATH_SUBTRACT, shift, offset));
    if (distance.socket == nullptr) {
      return {};
    }
    const NodeOutput magnitude = generator_math_out(
        math_constant_node_add(tree, grid_, r_nodes_made, NODE_MATH_ABSOLUTE, distance, 0.0f));
    if (magnitude.socket == nullptr) {
      return {};
    }
    const NodeOutput falloff = math_node_add(
        tree, grid_, r_nodes_made, NODE_MATH_SUBTRACT, one, magnitude);
    if (falloff.socket == nullptr) {
      return {};
    }
    return generator_math_out(
        math_constant_node_add(tree, grid_, r_nodes_made, NODE_MATH_MAXIMUM, falloff, 0.0f));
  };

  /* The weight of \a level at the k-th rung of the ladder. The last level folds every virtual level
   * past it into itself, exactly as #paint_layer_generator_curvature_level_weight does: the sums
   * keep the coefficients summing to one for any blur, so a blur saturates at the smoothest level
   * instead of fading the mask out. */
  const auto weight = [&](const int level, const int k) -> NodeOutput {
    if (level != PAINT_LAYERS_CURVATURE_LEVELS_NUM) {
      return tent(float(level - k));
    }
    NodeOutput sum = tent(float(PAINT_LAYERS_CURVATURE_LEVELS_NUM - k));
    for (int q = PAINT_LAYERS_CURVATURE_LEVELS_NUM + 1;
         q <= PAINT_LAYERS_CURVATURE_LEVELS_NUM * 2;
         q++)
    {
      const NodeOutput term = tent(float(q - k));
      sum = math_node_add(tree, grid_, r_nodes_made, NODE_MATH_ADD, sum, term);
      if (sum.socket == nullptr) {
        return {};
      }
    }
    return sum;
  };

  /* The ladder read at the k-th rung: the weighted sum of every level (#paint_layer_generator_
   * curvature_shifted_level). */
  const auto shifted_level = [&](const int k) -> NodeOutput {
    NodeOutput value;
    for (const int j : IndexRange(PAINT_LAYER_GEN_CURVATURE_LEVELS_NUM)) {
      if (levels[j].socket == nullptr) {
        return {};
      }
      const NodeOutput w = weight(j, k);
      if (w.socket == nullptr) {
        return {};
      }
      const NodeOutput term = math_node_add(
          tree, grid_, r_nodes_made, NODE_MATH_MULTIPLY, w, levels[j]);
      if (term.socket == nullptr) {
        return {};
      }
      value = (j == 0) ? term :
                        math_node_add(tree, grid_, r_nodes_made, NODE_MATH_ADD, value, term);
      if (value.socket == nullptr) {
        return {};
      }
    }
    return value;
  };

  NodeOutput shifted[PAINT_LAYER_GEN_CURVATURE_LEVELS_NUM];
  for (const int k : IndexRange(PAINT_LAYER_GEN_CURVATURE_LEVELS_NUM)) {
    shifted[k] = shifted_level(k);
    if (shifted[k].socket == nullptr) {
      return {};
    }
  }

  /* The background is the smoothest rung; every band adds its telescope, the difference of two
   * neighbouring rungs. With every band at one the telescopes add up to the unblurred index. */
  NodeOutput value = shifted[PAINT_LAYERS_CURVATURE_LEVELS_NUM];
  for (const int k : IndexRange(PAINT_LAYER_GEN_CURVATURE_BANDS_NUM)) {
    const NodeOutput band = param(PAINT_LAYER_GEN_CURVATURE_SHARP + k);
    if (band.socket == nullptr) {
      return {};
    }
    const NodeOutput telescope = math_node_add(
        tree, grid_, r_nodes_made, NODE_MATH_SUBTRACT, shifted[k], shifted[k + 1]);
    if (telescope.socket == nullptr) {
      return {};
    }
    const NodeOutput weighted = math_node_add(
        tree, grid_, r_nodes_made, NODE_MATH_MULTIPLY, band, telescope);
    if (weighted.socket == nullptr) {
      return {};
    }
    value = math_node_add(tree, grid_, r_nodes_made, NODE_MATH_ADD, value, weighted);
    if (value.socket == nullptr) {
      return {};
    }
  }
  return value;
}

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

  /* The bake the pattern reads, placed like every mesh-map factor's: the read itself is the one
   * the plain mesh-map factors spell, the kind's own slot naming the atlas. */
  bNode *map = nullptr;
  NodeOutput placed;
  if (!this->generator_mesh_map_read_ensure(tree, group, layer, nodes_made, map, placed)) {
    return discard();
  }
  const NodeOutput red = this->generator_mesh_map_value_ensure(tree, *map, nodes_made);
  if (red.socket == nullptr) {
    return discard();
  }

  /* The ladder: level zero is the atlas itself, level i is copy i-1. A missing level falls back to
   * the atlas, so a partly baked ladder still reads the row's own curvature -- the CPU factor's
   * fallback exactly (#paint_layer_generator_curvature_cpu_factor). */
  NodeOutput levels[PAINT_LAYER_GEN_CURVATURE_LEVELS_NUM];
  levels[0] = red;
  const MaterialMeshMapSlot *level_slot = BKE_mesh_maps_slot_find(this->ma_,
                                                                  MA_MESH_MAP_CURVATURE);
  for (const int i : IndexRange(PAINT_LAYERS_CURVATURE_LEVELS_NUM)) {
    Image *level_image = (level_slot != nullptr) ?
                             BKE_mesh_maps_curvature_level_image(*level_slot, i + 1) :
                             nullptr;
    if (level_image == nullptr) {
      levels[i + 1] = red;
      continue;
    }
    bNode *level_map = this->generator_image_texture_add(tree, *level_image, placed, nodes_made);
    if (level_map == nullptr) {
      return discard();
    }
    levels[i + 1] = this->generator_mesh_map_value_ensure(tree, *level_map, nodes_made);
    if (levels[i + 1].socket == nullptr) {
      return discard();
    }
  }

  /* The blurred ladder and its bands: the raw curvature before the side is taken. */
  NodeOutput curvature = this->generator_curvature_bands_ensure(tree, group, layer, levels, nodes_made);
  if (curvature.socket == nullptr) {
    return discard();
  }

  /* The micro curvature the world-normal atlas adds: four taps at the reported radius around the
   * placed coordinate, their central differences decoded and blended in by the intensity. A
   * missing secondary bake builds no branch, which is what the CPU factor reads. */
  const int8_t secondary_type = paint_layer_generator_mesh_map_atlas_type_secondary(
      paint_layer_generator_kind_of(layer));
  const MaterialMeshMapSlot *secondary_slot = (secondary_type >= 0) ?
                                                   BKE_mesh_maps_slot_find(this->ma_,
                                                                           secondary_type) :
                                                   nullptr;
  if (secondary_slot != nullptr && secondary_slot->image != nullptr) {
    const auto param = [&](const int index) -> NodeOutput {
      if (bNodeSocket *socket = this->generator_param_input(group, layer, index)) {
        return {group.group_input, socket};
      }
      return value_node_add(tree, grid_, nodes_made, paint_layer_kind_param_get(layer, index));
    };
    const NodeOutput radius = param(PAINT_LAYER_GEN_CURVATURE_MICRO_RADIUS);
    const NodeOutput scale = param(PAINT_LAYER_GEN_CURVATURE_MICRO_SCALE);
    const NodeOutput intensity = param(PAINT_LAYER_GEN_CURVATURE_MICRO_INTENSITY);
    const NodeOutput blur = param(PAINT_LAYER_GEN_CURVATURE_GLOBAL_BLUR);
    const NodeOutput zero = value_node_add(tree, grid_, nodes_made, 0.0f);
    if (radius.socket == nullptr || scale.socket == nullptr || intensity.socket == nullptr ||
        blur.socket == nullptr || zero.socket == nullptr)
    {
      return discard();
    }
    /* r_eff = micro_radius * (1 + k * blur * levels): a full Global Blur widens the taps over the
     * whole level span, exactly the CPU factor's growth. */
    const NodeOutput growth = generator_math_out(math_constant_node_add(
        tree,
        grid_,
        nodes_made,
        NODE_MATH_MULTIPLY,
        blur,
        PAINT_LAYERS_CURVATURE_MICRO_BLUR_GROWTH * float(PAINT_LAYERS_CURVATURE_LEVELS_NUM)));
    if (growth.socket == nullptr) {
      return discard();
    }
    const NodeOutput growth_plus_one = generator_math_out(math_constant_node_add(
        tree, grid_, nodes_made, NODE_MATH_ADD, growth, 1.0f));
    if (growth_plus_one.socket == nullptr) {
      return discard();
    }
    const NodeOutput effective_radius = math_node_add(
        tree, grid_, nodes_made, NODE_MATH_MULTIPLY, radius, growth_plus_one);
    if (effective_radius.socket == nullptr) {
      return discard();
    }
    /* The two axis offsets (r_eff, 0, 0) and (0, r_eff, 0), as vectors the placed coordinate is
     * moved by. */
    const NodeOutput xyz_x[3] = {effective_radius, zero, zero};
    const NodeOutput xyz_y[3] = {zero, effective_radius, zero};
    const NodeOutput offset_x = combine_xyz_node_add(tree, grid_, nodes_made, xyz_x);
    const NodeOutput offset_y = combine_xyz_node_add(tree, grid_, nodes_made, xyz_y);
    if (offset_x.socket == nullptr || offset_y.socket == nullptr) {
      return discard();
    }
    const auto tap_vector = [&](const int operation, const NodeOutput offset) -> NodeOutput {
      bNode *node = vector_math_node_add(
          tree, grid_, nodes_made, operation, placed, offset);
      bNodeSocket *out = (node != nullptr) ? socket_out(*node, "Vector") : nullptr;
      return (out != nullptr) ? NodeOutput{node, out} : NodeOutput{};
    };
    const NodeOutput taps[4] = {
        tap_vector(NODE_VECTOR_MATH_ADD, offset_x),
        tap_vector(NODE_VECTOR_MATH_SUBTRACT, offset_x),
        tap_vector(NODE_VECTOR_MATH_ADD, offset_y),
        tap_vector(NODE_VECTOR_MATH_SUBTRACT, offset_y)};
    NodeOutput tap_xyz[4][3];
    for (const int i : IndexRange(4)) {
      if (taps[i].socket == nullptr) {
        return discard();
      }
      bNode *tap_map = this->generator_image_texture_add(
          tree, *secondary_slot->image, taps[i], nodes_made);
      if (tap_map == nullptr) {
        return discard();
      }
      bNodeSocket *color_out = socket_out(*tap_map, "Color");
      if (color_out == nullptr ||
          !separate_xyz_node_add(
              tree, grid_, nodes_made, {tap_map, color_out}, tap_xyz[i]))
      {
        return discard();
      }
    }
    /* du and dv are the raw central differences of the taps: the right/left red and the up/down
     * green, exactly the channels the CPU's #paint_layer_generator_curvature_from_normals reads. */
    const NodeOutput du = math_node_add(
        tree, grid_, nodes_made, NODE_MATH_SUBTRACT, tap_xyz[0][0], tap_xyz[1][0]);
    const NodeOutput dv = math_node_add(
        tree, grid_, nodes_made, NODE_MATH_SUBTRACT, tap_xyz[2][1], tap_xyz[3][1]);
    if (du.socket == nullptr || dv.socket == nullptr) {
      return discard();
    }
    const NodeOutput difference = math_node_add(
        tree, grid_, nodes_made, NODE_MATH_ADD, du, dv);
    if (difference.socket == nullptr) {
      return discard();
    }
    /* The 0..1 to -1..1 decode of both operands cancels into the factor two. */
    const NodeOutput decoded = generator_math_out(
        math_constant_node_add(tree, grid_, nodes_made, NODE_MATH_MULTIPLY, difference, 2.0f));
    if (decoded.socket == nullptr) {
      return discard();
    }
    const NodeOutput scaled = math_node_add(
        tree, grid_, nodes_made, NODE_MATH_MULTIPLY, decoded, scale);
    if (scaled.socket == nullptr) {
      return discard();
    }
    /* 0.5 + 0.5 * clamp(scaled, -1, 1): the micro curvature around the neutral half. */
    const NodeOutput low = generator_math_out(
        math_constant_node_add(tree, grid_, nodes_made, NODE_MATH_MAXIMUM, scaled, -1.0f));
    if (low.socket == nullptr) {
      return discard();
    }
    const NodeOutput high = generator_math_out(
        math_constant_node_add(tree, grid_, nodes_made, NODE_MATH_MINIMUM, low, 1.0f));
    if (high.socket == nullptr) {
      return discard();
    }
    const NodeOutput halved = generator_math_out(
        math_constant_node_add(tree, grid_, nodes_made, NODE_MATH_MULTIPLY, high, 0.5f));
    if (halved.socket == nullptr) {
      return discard();
    }
    const NodeOutput micro = generator_math_out(
        math_constant_node_add(tree, grid_, nodes_made, NODE_MATH_ADD, halved, 0.5f));
    if (micro.socket == nullptr) {
      return discard();
    }
    /* clamp(micro_intensity, 0, 1): the CPU's clamp of the blend weight. */
    const NodeOutput intensity_low = generator_math_out(
        math_constant_node_add(tree, grid_, nodes_made, NODE_MATH_MAXIMUM, intensity, 0.0f));
    if (intensity_low.socket == nullptr) {
      return discard();
    }
    const NodeOutput blend = generator_math_out(
        math_constant_node_add(tree, grid_, nodes_made, NODE_MATH_MINIMUM, intensity_low, 1.0f));
    if (blend.socket == nullptr) {
      return discard();
    }
    /* c = c + (micro - c) * blend. */
    const NodeOutput delta = math_node_add(
        tree, grid_, nodes_made, NODE_MATH_SUBTRACT, micro, curvature);
    if (delta.socket == nullptr) {
      return discard();
    }
    const NodeOutput weighted = math_node_add(
        tree, grid_, nodes_made, NODE_MATH_MULTIPLY, delta, blend);
    if (weighted.socket == nullptr) {
      return discard();
    }
    curvature = math_node_add(
        tree, grid_, nodes_made, NODE_MATH_ADD, curvature, weighted);
    if (curvature.socket == nullptr) {
      return discard();
    }
  }

  const int mode = int(paint_layer_kind_param_get(layer, PAINT_LAYER_GEN_CURVATURE_MODE));
  const NodeOutput side = this->generator_curvature_side_ensure(tree, nodes_made, curvature, mode);
  if (side.socket == nullptr) {
    return discard();
  }

  /* The levels the curvature is reshaped by, the tail every mesh-map generator shares. */
  NodeOutput factor = this->generator_levels_tail_ensure(tree,
                                                         group,
                                                         layer,
                                                         side,
                                                         PAINT_LAYER_GEN_CURVATURE_CONTRAST,
                                                         PAINT_LAYER_GEN_CURVATURE_BRIGHTNESS,
                                                         PAINT_LAYER_GEN_CURVATURE_INVERT,
                                                         nodes_made);
  if (factor.socket == nullptr) {
    return discard();
  }

  /* The global balance is the mask shifted and clamped, the CPU's own tail. The clamped Add reads
   * the row group's Global Balance input, so a slider edit is a value edit. */
  NodeOutput balance;
  if (bNodeSocket *socket = this->generator_param_input(
          group, layer, PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE))
  {
    balance = {group.group_input, socket};
  }
  else {
    balance = value_node_add(tree,
                             grid_,
                             nodes_made,
                             paint_layer_kind_param_get(layer,
                                                        PAINT_LAYER_GEN_CURVATURE_GLOBAL_BALANCE));
  }
  if (balance.socket == nullptr) {
    return discard();
  }
  const NodeOutput balanced = math_node_add(
      tree, grid_, nodes_made, NODE_MATH_ADD, factor, balance);
  if (balanced.socket == nullptr) {
    return discard();
  }
  balanced.node->custom2 = SHD_MATH_CLAMP;
  factor = balanced;

  GeneratorFactor out;
  out.factor = factor;
  generator_factors_.add(&layer, out);
  return out;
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

NodeOutput PaintLayersTreeBuilder::generator_curvature_side_ensure(bNodeTree &tree,
                                                                   Vector<bNode *> &r_nodes,
                                                                   const NodeOutput red,
                                                                   const int mode)
{
  /* One arithmetic step of the mode's chain: a Math node of \a operation over \a input and the
   * constant \a constant. A missing node reads as an empty output, which every later step and the
   * caller's discard treat the same way, so the chains below read like their CPU counterparts
   * (#paint_layer_generator_curvature_apply) instead of ternary chains. */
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
    NodeOutput &r_placed)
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
      tree, group, layer, space, r_nodes_made);
  bNodeSocket *placed = (placed_node != nullptr) ? socket_out(*placed_node, "Vector") : nullptr;
  if (placed == nullptr) {
    return false;
  }
  r_placed = {placed_node, placed};
  return this->generator_mesh_map_read_ensure_for(
      tree, group, layer, atlas_type, r_placed, r_nodes_made, r_map);
}

NodeOutput PaintLayersTreeBuilder::generator_mesh_map_value_ensure(
    bNodeTree &tree, bNode &map, Vector<bNode *> &r_nodes_made)
{
  bNodeSocket *color_out = socket_out(map, "Color");
  if (color_out == nullptr) {
    return {};
  }
  /* The value the levels reshape: the red of the atlas read. A scalar atlas carries its whole
   * value there, so this is the bake's curved grey. A future vector generator (the Object Random,
   * the Facing) reads its own channels here, on the same separated outputs. */
  NodeOutput xyz[3];
  if (!separate_xyz_node_add(tree, grid_, r_nodes_made, {&map, color_out}, xyz)) {
    return {};
  }
  return xyz[0];
}

}  // namespace bke::paint_layers
}  // namespace blender
