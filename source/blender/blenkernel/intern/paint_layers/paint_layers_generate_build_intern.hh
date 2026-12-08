/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/** \file
 * \ingroup bke
 *
 * Internal types shared by the paint-layer generator's build translation units. Everything here is
 * private to the generator; the public entry point stays `BKE_paint_layers_tree_build` in
 * #BKE_paint_layers_generate.hh.
 */

#include "BKE_node_tree_interface.hh"

#include "BLI_function_ref.hh"
#include "BLI_map.hh"
#include "BLI_set.hh"
#include "BLI_string_ref.hh"
#include "BLI_vector.hh"

#include "DNA_listBase.h"
#include "DNA_uuid_types.h"

#include "paint_layers_generate_intern.hh"
#include "paint_layers_generate_layout.hh"

#include <cstdint>
#include <memory>
#include <utility>

namespace blender {

struct Image;
struct Material;
struct MaterialPaintLayer;
struct MaterialPaintLayerGradient;
struct PaintLayersBuildContext;
struct bNode;
struct bNodeSocket;
struct bNodeTree;
struct bNodeTreeInterfaceSocket;

namespace bke::paint_layers {

/**
 * A row's own `.PL Layer` node group, its Group Input/Output nodes, and its instance in the root
 * tree. A row builds every channel it takes part in into the same group.
 */
struct LayerGroup {
  bNodeTree *tree = nullptr;
  bNode *group_input = nullptr;
  bNode *group_output = nullptr;
  bNode *instance = nullptr;
  bNodeTree *parent_tree = nullptr;
};

/**
 * One built row of one channel: its instance in the parent and the sockets the parent chains.
 *
 * A row inside a folder works on the folder's pre-multiplied accumulation, which needs the coverage
 * accumulated so far next to the colour; a folder row also takes the isolated result of what it
 * holds. Those sockets are null for a row that has no use for them.
 */
struct RowResult {
  bool valid = false;
  bNode *instance = nullptr;
  /** The instance socket the chain below feeds. */
  bNodeSocket *below = nullptr;
  /** The instance socket carrying the row laid over what is below. */
  bNodeSocket *result = nullptr;
  /** Inside a folder: the coverage accumulated below, and the one with this row laid over it. */
  bNodeSocket *below_coverage = nullptr;
  bNodeSocket *result_coverage = nullptr;
  /** The coverage this row itself lays (its factor), for a channel that publishes one. The root
   * chain accumulates it into the channel's coverage; a folder's factor already holds the
   * coverage of what it contains. */
  bNodeSocket *coverage_factor = nullptr;
  /** A folder: its contents' straight colour and coverage, the source and factor base of the row. */
  bNodeSocket *folder_color = nullptr;
  bNodeSocket *folder_coverage = nullptr;
  /**
   * The content alpha of a channel that tracks one: what is below (pre-multiplied inside a folder),
   * the one with this row laid over it, and a folder's straightened alpha of what it holds. Null
   * for a channel that tracks none.
   */
  bNodeSocket *below_alpha = nullptr;
  bNodeSocket *result_alpha = nullptr;
  bNodeSocket *folder_alpha = nullptr;
};

/** A node and one of its output sockets: what the next stage of a chain reads from. */
struct NodeOutput {
  bNode *node = nullptr;
  bNodeSocket *socket = nullptr;
};

/** A map read through a row's projection or UV mapping: the sockets to use in its place. */
struct MapRead {
  /** The node holding the colour and alpha: the map itself, or the blend of its face samples. */
  bNode *node = nullptr;
  NodeOutput color;
  NodeOutput alpha;
  /** A projection or a UV mapping moved the read point, so a Normal map needs its remap. */
  bool mapped = false;
  /** The map was read through a projection; the projection's clip factor reaches its coverage. */
  bool projected = false;
};

/**
 * The nodes one projected row shares across every map it reads in its group: the controller
 * coordinates, the frame-space position and normal, and the per-face UVs and weights.
 *
 * A row group is one bNodeTree, so one entry per row is enough. The per-map work (a 2D mapping
 * chain and the map copies a Box or Triplanar blend reads) stays with the map's caller.
 */
struct ProjectionNodes {
  bNode *tex_coord = nullptr;
  bNode *position = nullptr;
  bNode *normal = nullptr;
  /** Face UVs before the row's 2D mapping: one for Planar, three for Box and Triplanar (X, Y, Z). */
  bNode *uv[3] = {};
  /** Normalized face weights for Box and Triplanar; unused for the single-sample modes. */
  bNode *weight[3] = {};
  /** Cube only, and only while the row has transform effects: the local `[0, 1]` UV of the cell the
   * hard face weights pick, the coordinate the steps run on before they return to the atlas. */
  bNode *cube_local = nullptr;
  /** The frame's factor: one inside, fading out at the frame edge, the depth slab and the facing
   * limit mixed in, then with the clip toggle. */
  bNode *clip = nullptr;
  /** Floor of the painted object's UV: the UDIM tile origin a tiled source map samples. */
  bNode *tile_origin = nullptr;
  /** 1 for the single-sample modes, 3 for Box and Triplanar. */
  int samples = 0;
};

/**
 * The group-input sockets one projected row's frame values arrive on, and the group input node
 * they belong to: what #PaintLayersTreeBuilder::projection_nodes_ensure wires every step from.
 */
struct ProjectionSockets {
  bNode *group_input = nullptr;
  bNodeSocket *center = nullptr;
  bNodeSocket *size = nullptr;
  bNodeSocket *rotation = nullptr;
  bNodeSocket *blend = nullptr;
  bNodeSocket *clip = nullptr;
  bNodeSocket *depth = nullptr;
  bNodeSocket *facing = nullptr;
  bNodeSocket *facing_dir = nullptr;
  bNodeSocket *aspect = nullptr;
  bNodeSocket *tiling = nullptr;

  /** Whether the group input and every socket the build reads exist. */
  bool valid() const
  {
    return group_input != nullptr && center != nullptr && size != nullptr && rotation != nullptr &&
           blend != nullptr && clip != nullptr && depth != nullptr && facing != nullptr &&
           facing_dir != nullptr && aspect != nullptr && tiling != nullptr;
  }
};

/**
 * What one generator row produces for its group: the float every channel indexes its ramp with,
 * and -- for the one pattern that lays a colour of its own -- that colour, which replaces the
 * ramped grey in a colour channel.
 */
struct GeneratorFactor {
  NodeOutput factor;
  NodeOutput color;
};

/**
 * The atlas read a compound generator's factor starts from, the explicit outputs the readers
 * take instead of scanning the made nodes for a Vector answer or the first image: the primary
 * atlas' red, the placed vector its noise reads, the primary image node itself (for a vector
 * read), and the secondary atlas' red when the kind weights by one. An empty #value is no bake of
 * the primary map.
 */
struct CompoundAtlasRead {
  /** The primary atlas' red at the placed UV. */
  NodeOutput value;
  /** The placed coordinate the pattern's noise reads. */
  NodeOutput placed_vector;
  /** The primary atlas' image node, for a vector read (the Dust's decoded RGB). */
  bNode *primary_map = nullptr;
  /** The secondary atlas' red; empty when the kind weights by none. */
  NodeOutput secondary;
  bool secondary_valid = false;
};

/* -------------------------------------------------------------------- */
/** \name Math and Mix nodes
 *
 * The few nodes every chain of the generator is made of. They are free functions rather than
 * builder methods because more than one build translation unit needs them, and they append what
 * they make to \a r_nodes so the caller can frame it.
 * \{ */

/**
 * A Math node of \a operation over \a a and \a b; a null socket of \a a reads \a a_default
 * instead. Empty, with nothing left in the tree, when the node cannot be made.
 */
NodeOutput math_node_add(bNodeTree &tree,
                         layout::LayoutGrid &grid,
                         Vector<bNode *> &r_nodes,
                         int operation,
                         NodeOutput a,
                         NodeOutput b,
                         float a_default = 0.0f);

/** A Math node of \a operation over \a a and the constant \a b; null when it cannot be made. */
bNode *math_constant_node_add(bNodeTree &tree,
                              layout::LayoutGrid &grid,
                              Vector<bNode *> &r_nodes,
                              int operation,
                              NodeOutput a,
                              float b);

/**
 * The contrast step around the half: `clamp((value - 0.5) * contrast + 0.5, 0, 1)`, as the
 * explicit Subtract, Multiply, Add, Maximum and Minimum nodes both the mask items' contrast and
 * the mesh-map generators' levels tail read. \a contrast is the group input holding the
 * multiplier. Empty, with nothing left in the tree, when a node cannot be made.
 */
NodeOutput contrast_around_half_nodes_add(bNodeTree &tree,
                                          layout::LayoutGrid &grid,
                                          Vector<bNode *> &r_nodes,
                                          NodeOutput value,
                                          NodeOutput contrast);

/** A Vector Math node of \a operation whose first input is \a a and, when \a b carries a socket, its
 * second is \a b; null when it cannot be made. */
bNode *vector_math_node_add(bNodeTree &tree,
                            layout::LayoutGrid &grid,
                            Vector<bNode *> &r_nodes,
                            int operation,
                            NodeOutput a,
                            NodeOutput b);

/**
 * A Separate XYZ node over the vector \a vector. \a r_xyz receives its three outputs; false, with
 * nothing left in the tree, when the node cannot be made.
 */
bool separate_xyz_node_add(bNodeTree &tree,
                           layout::LayoutGrid &grid,
                           Vector<bNode *> &r_nodes,
                           NodeOutput vector,
                           NodeOutput r_xyz[3]);

/** A Combine XYZ node over the three scalars \a xyz; empty, with nothing left in the tree, when the
 * node cannot be made. */
NodeOutput combine_xyz_node_add(bNodeTree &tree,
                                layout::LayoutGrid &grid,
                                Vector<bNode *> &r_nodes,
                                const NodeOutput xyz[3]);

/**
 * A Combine Color node laying the single grey \a grey over its own RGB: the scalar the stack
 * computed comes back a colour. The alpha stays unwired, so the combine reads one and the row
 * covers by its opacity and mask alone. Empty, with nothing left in the tree, when the node cannot
 * be made.
 */
NodeOutput grey_combine_add(bNodeTree &tree,
                            layout::LayoutGrid &grid,
                            Vector<bNode *> &r_nodes,
                            NodeOutput grey);

/** A Mix node in float mode, `mix(A, B, factor)`; null when it cannot be made. */
bNode *mix_float_node_add(bNodeTree &tree);

/**
 * The tail every filter case shares: a Mix node in Blend mode that lays \a filtered over
 * \a content by \a strength, its result replaces \a content, and the nodes of \a r_nodes join
 * the frame \a frame_name. False, with nothing left in the tree, when the node cannot be made.
 */
bool filter_result_mix_add(bNodeTree &tree,
                           layout::LayoutGrid &grid,
                           Vector<bNode *> &r_nodes,
                           NodeOutput &content,
                           NodeOutput filtered,
                           NodeOutput strength,
                           const char *frame_name);

/** A Value node holding \a value; the null output when it cannot be made. */
NodeOutput value_node_add(bNodeTree &tree,
                          layout::LayoutGrid &grid,
                          Vector<bNode *> &r_nodes,
                          float value);

/** \} */

/**
 * One Anchor Point tap: the outputs the marker was given in its row's group. The marker publishes
 * the content of its row up to its position (channel >= 0) or the mask up to its position
 * (channel == -1). A reader in the same row reads the outputs directly; a reader in another row
 * finds the same interface sockets on the source group's instance.
 */
struct AnchorPointTap {
  bUUID point = {};
  int channel = -1;
  /** The group the marker lives in; the outputs below are nodes of its tree, not the Group Output
   * sockets, which only publish them to readers in other rows. */
  const LayerGroup *group = nullptr;
  NodeOutput color;
  NodeOutput coverage;
  NodeOutput alpha;
};

/** The interface inputs of one Color ID colour: its enable flag, its RGB constant and, in Advanced
 * mode, its own tolerance. */
struct IdColorInputs {
  bNodeTreeInterfaceSocket *enabled = nullptr;
  bNodeTreeInterfaceSocket *color = nullptr;
  bNodeTreeInterfaceSocket *tolerance = nullptr;
};

/**
 * What a chain has accumulated so far: its colour and, inside a folder, the coverage. The coverage
 * is empty on the stack's own chain, which blends straight over an opaque bottom.
 */
struct ChainEnd {
  NodeOutput color;
  NodeOutput coverage;
  /** The content alpha of a channel that tracks one; empty otherwise. Pre-multiplied (`P_a`) inside
   * a folder, like the colour. */
  NodeOutput alpha;
};

/**
 * What a kind emits as the source of a row in one channel: the straight colour, the coverage that
 * colour has of its own, and the content alpha of a channel that tracks one. A null socket is a
 * part the kind has not got: no coverage means it covers fully, no alpha that the channel tracks
 * none. A null colour is a failure, and nothing was left behind.
 */
struct KindEmitResult {
  NodeOutput color;
  NodeOutput coverage;
  NodeOutput content_alpha;
};

/** What a row's group offers its kind to build its source from. */
struct RowEmitContext {
  bNodeTree &tree;
  LayerGroup &group;
  const MaterialPaintLayer &layer;
  int channel;
  /** The row is a folder, an adjustment, or a Paint row kept only for its corrections. */
  bool folder = false;
  bool adjustment = false;
  bool empty_base = false;
  /** The channel tracks a content alpha, so the group has the sockets below. */
  bool track_alpha = false;
  /** The row's record in the channel; null for a folder and an adjustment. */
  const MaterialPaintLayerChannel *record = nullptr;
  /** The group input sockets of what is below, and of a folder's contents. */
  bNodeSocket *below = nullptr;
  bNodeSocket *below_alpha = nullptr;
  bNodeSocket *folder_color = nullptr;
  bNodeSocket *folder_alpha = nullptr;
  /** The row's bake in this channel when its bake stands in, else null: the source is then that
   * map. */
  Image *baked_color = nullptr;
};

/** The blend of one row over what is below: a Normal Combine instance or a Mix node. */
struct BlendNode {
  bNode *node = nullptr;
  /** What is below. */
  bNodeSocket *a = nullptr;
  /** The row's source. */
  bNodeSocket *b = nullptr;
  bNodeSocket *factor = nullptr;
  bNodeSocket *result = nullptr;
};

/**
 * The state one `BKE_paint_layers_tree_build` call carries: the description and the tree it builds
 * into, plus the registries the row builder fills and reads across channels.
 */
class PaintLayersTreeBuilder {
 public:
  PaintLayersTreeBuilder(const Material &ma, bNodeTree &tree, const PaintLayersBuildContext &ctx)
      : ma_(ma), tree_(tree), ctx_(ctx), forms_(paint_layers_form_map(ma))
  {
  }

  void build();

  /**
   * The UV coordinate of a frozen per-object snapshot: the same node pattern as
   * #bake_tile_uv_add, but reading Frozen's own object properties
   * (#BKE_paint_layers_frozen_tile_attribute_path and its `_v` companion) instead of the row bake's.
   * One chain feeds every Image Texture of the frozen tree, so a freeze and the material's row
   * bakes never share a property.
   *
   * Nodes made are appended to \a r_nodes; empty when one is missing, in which case nothing was
   * added.
   */
  NodeOutput frozen_tile_uv_add(bNodeTree &tree, Vector<bNode *> &r_nodes);

  /**
   * The source the generator of \a ctx's row lays in its channel, dispatched through the generator
   * table (#BKE_paint_layers_generator_of): the entry's flags gate what the emission need not
   * answer for -- a channel a generator is flagged out of is skipped before any node is asked for
   * -- and the entry's emission builds the rest. Empty for a row whose subtype this build does not
   * know.
   */
  KindEmitResult generator_source_emit(const RowEmitContext &ctx);

  /**
   * What a Gradient row lays in the channel of \a ctx: the row's factor group instance over the
   * ramp tail every generator shares (#generator_ramp_emit). The generator table reaches this
   * through #paint_layer_generator_gradient_gpu_emit; it is a member rather than a free function
   * because the factor and the ramps it shares live in this builder's caches.
   */
  KindEmitResult gradient_source_emit(const RowEmitContext &ctx);

  /**
   * \a layer's instance of the shared group its compound kind's pattern lives in -- the Scratches,
   * Weave or Grunge graph, one per dimension -- with the placed coordinate in its Coordinate input
   * and the row group's value inputs in its parameters. Built once and shared by every channel of
   * the row; nothing is left in \a tree when the group or a socket cannot be made, and nothing is
   * made for a kind that is not a compound one.
   */
  GeneratorFactor generator_compound_factor_ensure(bNodeTree &tree,
                                                    LayerGroup &group,
                                                    const MaterialPaintLayer &layer,
                                                    const NodeOutput *raw_offset = nullptr);

  /**
   * What \a layer's pattern gives \a channel: the factor it indexes a ramp with, and the colour it
   * lays by itself where the kind has one. Built once and shared by every channel of the row. The
   * single-node patterns answer with the socket \a factor_socket names -- the Noise, the Checker
   * and the Wave with `Fac`; the Brick and the Voronoi have answers of their own
   * (#generator_brick_factor_ensure, #generator_voronoi_factor_ensure). Defined in the generator
   * build translation unit.
   */
  GeneratorFactor generator_pattern_factor_ensure(bNodeTree &tree,
                                                  LayerGroup &group,
                                                  const MaterialPaintLayer &layer,
                                                  const char *factor_socket,
                                                  const NodeOutput *raw_offset = nullptr);

  /**
   * The Brick pattern's answer: the grey of the colour the node's own mix makes of white bricks
   * over black mortar, since the Brick answers with a colour rather than a float. Built once and
   * shared by every channel of the row. Defined in the generator build translation unit.
   */
  GeneratorFactor generator_brick_factor_ensure(bNodeTree &tree,
                                                LayerGroup &group,
                                                const MaterialPaintLayer &layer,
                                                const NodeOutput *raw_offset = nullptr);

  /**
   * The Voronoi pattern's answer, per feature: the N-Sphere Radius socket, the cell colour with a
   * luminance beside it, or the Distance. Built once and shared by every channel of the row.
   * Defined in the generator build translation unit.
   */
  GeneratorFactor generator_voronoi_factor_ensure(bNodeTree &tree,
                                                  LayerGroup &group,
                                                  const MaterialPaintLayer &layer,
                                                  const NodeOutput *raw_offset = nullptr);

  /**
   * The Curvature pattern's answer: the material's baked curvature atlas read at the placed UV
   * through an Image Texture of its own (Extend, like the mesh-map rows read it), its red taken
   * through the mode's arithmetic into the factor the ramp indexes. No single texture node
   * answers it, so the pattern is a chain the emission builds -- the mode and the inversion are
   * the graph's shape, the balance and the contrast are the row group's value inputs. Built once
   * and shared by every channel of the row; empty when no atlas is baked. Defined in the
   * generator build translation unit.
   */
  GeneratorFactor generator_curvature_factor_ensure(bNodeTree &tree,
                                                    LayerGroup &group,
                                                    const MaterialPaintLayer &layer);

  /**
   * The plain mesh-map generators' answer (the Ambient Occlusion and the Edge): the material's
   * baked atlas of the kind's own map read at the placed UV through an Image Texture of its own
   * (Extend, like the mesh-map rows read it), its red value through the shared levels into the
   * factor the ramp indexes. Built once and shared by every channel of the row; empty when no
   * atlas is baked. Defined in the generator build translation unit.
   */
  GeneratorFactor generator_mesh_map_factor_ensure(bNodeTree &tree,
                                                   LayerGroup &group,
                                                   const MaterialPaintLayer &layer,
                                                   const NodeOutput *raw_offset = nullptr);

  /**
   * The Facing's answer: the baked world normals read at the placed UV, dotted with the row's
   * direction through a Normalize and a Dot Product, fallen off by the alignment, through the
   * shared levels. Built once and shared by every channel of the row; empty when no atlas is
   * baked. Defined in the generator build translation unit.
   */
  GeneratorFactor generator_facing_factor_ensure(bNodeTree &tree,
                                                 LayerGroup &group,
                                                 const MaterialPaintLayer &layer,
                                                 const NodeOutput *raw_offset = nullptr);

  /**
   * The Position's answer: the placed coordinate -- the Object or the Generated space's own --
   * separated, its axis component walked from the range's start to its end through a clamped
   * division, through the shared levels. The one pattern of the coordinates that reads no atlas.
   * Built once and shared by every channel of the row. Defined in the generator build
   * translation unit.
   */
  GeneratorFactor generator_position_factor_ensure(bNodeTree &tree,
                                                   LayerGroup &group,
                                                   const MaterialPaintLayer &layer,
                                                   const NodeOutput *raw_offset = nullptr);

  /**
   * The levels tail the mesh-map generators share: \a value pushed into a state by the balance
   * (a clamped Add), reshaped around the half by the contrast (a clamped subtract-multiply-add),
   * then read through the inversion -- a subtract that is only built for it, the shape parameter
   * the build reads. The balance and the contrast ride the row group's value inputs at \a
   * brightness_i and \a contrast_i in the kind's schema; an edit of either is a value edit.
   * Defined in the generator build translation unit; empty when a node cannot be made.
   */
  NodeOutput generator_levels_tail_ensure(bNodeTree &tree,
                                          LayerGroup &group,
                                          const MaterialPaintLayer &layer,
                                          NodeOutput value,
                                          const int contrast_i,
                                          const int brightness_i,
                                          const int invert_i,
                                          Vector<bNode *> &r_nodes_made);

  /**
   * The shared global range remap and inversion: the finished \a factor remapped through the range
   * the `global_balance` input keeps (0.5 neutral), narrowed by `global_contrast`, then inverted
   * when `global_invert` is on. The nodes are the exact arithmetic of
   * #paint_layer_generator_global_apply. Empty when a node cannot be made.
   */
  NodeOutput generator_global_range_remap_ensure(bNodeTree &tree,
                                                 LayerGroup &group,
                                                 const MaterialPaintLayer &layer,
                                                 NodeOutput factor,
                                                 int balance_i,
                                                 int contrast_i,
                                                 int invert_i,
                                                 Vector<bNode *> &r_nodes_made);

  /**
   * The shared global tail around a generator's finished \a factor: the 9-tap post-blur (when
   * `global_blur` is above zero, built by calling \a factor_at at the nine raw-coordinate offsets)
   * then the range remap and inversion. At a zero blur only the remap nodes are laid and
   * \a factor is read as it is. Empty when a node cannot be made.
   */
  NodeOutput generator_global_tail_ensure(
      bNodeTree &tree,
      LayerGroup &group,
      const MaterialPaintLayer &layer,
      NodeOutput factor,
      FunctionRef<NodeOutput(const NodeOutput &offset)> factor_at,
      Vector<bNode *> &r_nodes_made);

  /**
   * The row group's value input of the schema parameter at \a index, or null: the socket the
   * build links a pattern's arithmetic to, an edit of the parameter a value edit the sync writes
   * in place. Defined in the generator build translation unit.
   */
  bNodeSocket *generator_param_input(LayerGroup &group,
                                     const MaterialPaintLayer &layer,
                                     const int index);

  /**
   * The side the \a mode asks for out of the two accumulated curvature sides: Edges or Cavities
   * alone, Dual as their union, Unprocessed as the signed difference around the half -- the nodes
   * the schema's mode comment spells, the exact arithmetic of
   * #paint_layer_generator_curvature_mode. Empty when a node cannot be made. Defined in the
   * generator build translation unit.
   */
  NodeOutput generator_curvature_mode_ensure(bNodeTree &tree,
                                             Vector<bNode *> &r_nodes,
                                             NodeOutput edges,
                                             NodeOutput cavities,
                                             int mode);

  /**
   * The side the \a mode asks for out of the baked curvature's red, before the levels: the nodes
   * #paint_layer_generator_curvature_side spells, the exact arithmetic the Curvature schema's mode
   * comment lays out. Empty when a node cannot be made. Defined in the generator build translation
   * unit.
   */
  NodeOutput generator_curvature_side_ensure(bNodeTree &tree,
                                             Vector<bNode *> &r_nodes,
                                             NodeOutput red,
                                             int mode);

  /**
   * The compound generators' grunge noise: an FBM noise node in the stack's UV, normalized, its
   * coordinate the kind's own transform of \a raw_vector -- scale, rotation, offset and seed at
   * \a scale_i, \a rotation_i, \a offset_x_i, \a offset_y_i and \a seed_i -- independent of the
   * atlas placement. \a detail_i, \a roughness_i and \a distortion_i are the node's remaining
   * inputs. The node's Fac. Defined in the generator build translation unit.
   */
  NodeOutput generator_compound_noise_ensure(bNodeTree &tree,
                                             LayerGroup &group,
                                             const MaterialPaintLayer &layer,
                                             NodeOutput raw_vector,
                                             int scale_i,
                                             int detail_i,
                                             int roughness_i,
                                             int distortion_i,
                                             int rotation_i,
                                             int offset_x_i,
                                             int offset_y_i,
                                             int seed_i,
                                             Vector<bNode *> &r_nodes);

  /**
   * The grunge window the compound generators share, in the Math nodes the fixture evaluates:
   * the noise walked through the smoothstep from the threshold to the threshold past its soften.
   * Defined in the generator build translation unit.
   */
  NodeOutput generator_grunge_window_ensure(bNodeTree &tree,
                                            LayerGroup &group,
                                            const MaterialPaintLayer &layer,
                                            NodeOutput noise_fac,
                                            int threshold_i,
                                            int soften_i,
                                            Vector<bNode *> &r_nodes);

  /**
   * The float mix between the constant one and \a broken by the row group's input at \a mix_i:
   * the lerp that walks a plain mask to the patchy one. Defined in the generator build
   * translation unit.
   */
  NodeOutput generator_mix_with_one_ensure(bNodeTree &tree,
                                           LayerGroup &group,
                                           const MaterialPaintLayer &layer,
                                           NodeOutput broken,
                                           int mix_i,
                                           Vector<bNode *> &r_nodes);

  /**
   * The bake the kind's atlas type names, placed into an Extend Image Texture at the row's
   * coordinate: the read every mesh-map factor starts from, the plain and the Curvature's and the
   * compounds' alike. \a r_map receives the image node (for a vector read) and \a r_placed the
   * placed coordinate (for the pattern's noise). False when no bake of the map is laid -- the
   * lay-nothing the CPU's describe answers -- or a node cannot be made, in which case the made
   * nodes ride \a r_nodes_made and the caller's discard cleans them. Defined in the generator
   * build translation unit.
   */
  bool generator_mesh_map_read_ensure(bNodeTree &tree,
                                      LayerGroup &group,
                                      const MaterialPaintLayer &layer,
                                      Vector<bNode *> &r_nodes_made,
                                      bNode *&r_map,
                                      NodeOutput &r_placed,
                                      const NodeOutput *raw_offset = nullptr);

  /**
   * The read of the atlas \a atlas_type at \a placed, the row's own placed coordinate: an Extend
   * Image Texture linked to that vector, and nothing else. \a placed may be empty, in which case the
   * row's coordinate chain is built for it first; a caller that already holds the primary read's
   * coordinate passes it, so the secondary atlas (the Curvature's world normals) reads the same
   * space without a second placement chain. \a r_map receives the image node. False when no bake of
   * the map is laid or a node cannot be made, in which case the made nodes ride \a r_nodes_made and
   * the caller's discard cleans them. Defined in the generator build translation unit.
   */
  bool generator_mesh_map_read_ensure_for(bNodeTree &tree,
                                          LayerGroup &group,
                                          const MaterialPaintLayer &layer,
                                          int8_t atlas_type,
                                          const NodeOutput placed,
                                          Vector<bNode *> &r_nodes_made,
                                          bNode *&r_map);

  /**
   * The facing a Facing row and the Dust share: the packed normal the atlas read carries decoded
   * back to the vector, dotted with the row's normalized direction, fallen off by the alignment's
   * floored window. Empty when a node or a direction input cannot be had. Defined in the
   * generator build translation unit.
   */
  NodeOutput generator_facing_chain_ensure(bNodeTree &tree,
                                           LayerGroup &group,
                                           const MaterialPaintLayer &layer,
                                           bNode &map,
                                           int dir_x_i,
                                           int dir_y_i,
                                           int dir_z_i,
                                           int align_i,
                                           Vector<bNode *> &r_nodes_made);

  /**
   * The compound generators' atlas read, the explicit outputs the readers take instead of
   * scanning the made nodes: the primary atlas' red, the placed vector its noise reads, the
   * primary image node itself (for a vector read), and the secondary atlas' red when the kind
   * weights by one. An empty #value is no bake of the primary map, which is the lay-nothing the
   * CPU's describe answers. Defined in the generator build translation unit.
   */
  CompoundAtlasRead generator_compound_atlas_ensure(bNodeTree &tree,
                                                    LayerGroup &group,
                                                    const MaterialPaintLayer &layer,
                                                    Vector<bNode *> &nodes_made,
                                                    const NodeOutput *raw_offset = nullptr);

  /**
   * The Dirt's answer: the baked Ambient Occlusion's occluded side patched by the grunge window
   * of the pattern's own noise, through the shared levels. Built once and shared by every
   * channel of the row; empty when no AO bake is laid. Defined in the generator build
   * translation unit.
   */
  GeneratorFactor generator_dirt_factor_ensure(bNodeTree &tree,
                                               LayerGroup &group,
                                               const MaterialPaintLayer &layer,
                                               const NodeOutput *raw_offset = nullptr);

  /**
   * The Edge Wear's answer: the baked Curvature's chosen side broken up by the grunge and
   * weighted toward the occluded edges by the secondary Ambient Occlusion, through the shared
   * levels. Built once and shared by every channel of the row; empty when no curvature bake is
   * laid. Defined in the generator build translation unit.
   */
  GeneratorFactor generator_edge_wear_factor_ensure(bNodeTree &tree,
                                                    LayerGroup &group,
                                                    const MaterialPaintLayer &layer,
                                                    const NodeOutput *raw_offset = nullptr);

  /**
   * The Dust's answer: the baked world normals' facing angle toward the row's direction, fallen
   * off by the alignment and settled by the grunge, through the shared levels. Built once and
   * shared by every channel of the row; empty when no world-normal bake is laid. Defined in the
   * generator build translation unit.
   */
  GeneratorFactor generator_dust_factor_ensure(bNodeTree &tree,
                                               LayerGroup &group,
                                               const MaterialPaintLayer &layer,
                                               const NodeOutput *raw_offset = nullptr);

  /**
   * The value the atlas read gives a plain factor: the red of the atlas, which is the whole value
   * of a scalar one, or the mean of the Object ID's per-object colour -- the same grey the CPU's
   * copy carries. The Object Random's \a layer decides which. Empty when a node cannot be made.
   * Defined in the generator build translation unit.
   */
  NodeOutput generator_mesh_map_value_ensure(bNodeTree &tree,
                                             const MaterialPaintLayer &layer,
                                             bNode &map,
                                             Vector<bNode *> &r_nodes_made);

  /**
   * The tail a generator emission shares: the ramp \a channel reads -- the row's colour band for a
   * colour channel, its own grey value ramp for a scalar one -- linked once to the pattern's
   * factor and answered as the colour and alpha the row is laid by. The Gradient and the patterns
   * answer the same shape either way. Defined in the generator build translation unit.
   */
  KindEmitResult generator_ramp_emit(const RowEmitContext &ctx, const GeneratorFactor &pattern);

  /**
   * The emission of a pattern that lays a colour of its own (the Voronoi cell colour): the colour
   * over a constant-one coverage, the shape the CPU's own-colour branch writes. Defined in the
   * generator build translation unit.
   */
  KindEmitResult generator_own_color_emit(const RowEmitContext &ctx,
                                          const GeneratorFactor &pattern);

 private:
  /** The group of \a layer, created on first use: its tree, its instance and its value inputs. */
  LayerGroup *layer_group_ensure(const MaterialPaintLayer &layer, float location_x, float location_y);

  /** Add the Group Input and Output nodes to the empty tree of \a group, at their places. False
   * when a node cannot be made. */
  bool layer_group_io_nodes_add(LayerGroup &group);

  /** The value inputs of \a layer: one opacity per wired channel the row takes part in, and the
   * constant of every map-less channel; plus the base mask's opacity and, while the mask has no
   * map, its constant. Their values are written where they are created. */
  void create_value_inputs(LayerGroup &group, const MaterialPaintLayer &layer);

  /**
   * The value inputs of a generator that is not a Gradient: the placement's three vectors -- the Y
   * ratio, the turn and the two offsets, over the mapping chain the pattern reads -- and one float
   * for every parameter the pattern's node takes through a socket of its own. A parameter that
   * decides which nodes are built gets no input; the topology hash reads it instead. Nothing is
   * added for a Gradient, whose line comes from its payload, nor for a row that generates nothing.
   */
  void generator_inputs_create(LayerGroup &group,
                               const MaterialPaintLayer &row,
                               const char *label);

  /**
   * The line and shape inputs of \a row's gradient: start, end, midpoint, type and repeat. Shared
   * by a Gradient row, a Gradient content correction and a Gradient mask item; the label prefixes
   * the socket names so two of them in one group stay distinct.
   */
  void gradient_line_inputs_create(LayerGroup &group,
                                   const MaterialPaintLayer &row,
                                   const char *label);

  /**
   * The value inputs a generating element carries: the gradient's line (#gradient_line_inputs_create)
   * and the generator's parameters (#generator_inputs_create). Every generating row, effect and
   * mask item makes the pair, and each half skips the element that reads none of it.
   */
  void generator_row_inputs_create(LayerGroup &group,
                                   const MaterialPaintLayer &row,
                                   const char *label);

  /**
   * The float input that picks the content alpha model of \a layer in \a channel: 1 for a Mix row,
   * 0 otherwise. A value, so a blend edit never rewires the alpha chain.
   */
  void blend_mix_input_create(LayerGroup &group,
                              const MaterialPaintLayer &layer,
                              int channel,
                              const char *layer_name);

  /**
   * The factor of \a layer's base mask, built once in the row's group and shared by every channel
   * chain: `mix(1, C, A * opacity)`, with `C` the grey of the mask map (or the constant input) and
   * `A` the map's alpha. Empty when the row has no mask, or its inputs are not there.
   */
  NodeOutput mask_factor_ensure(bNodeTree &tree, LayerGroup &group, const MaterialPaintLayer &layer);

  /**
   * The coverage \a coverage of mask item \a item reshaped around its half by the item's contrast
   * input: the node form of #BKE_paint_layers_mask_contrast_apply. Built whatever the value is, so
   * a slider move is a value edit; empty when a node or the input cannot be made.
   */
  NodeOutput mask_contrast_nodes_add(bNodeTree &tree,
                                     LayerGroup &group,
                                     Vector<bNode *> &nodes,
                                     const NodeOutput coverage,
                                     const MaterialPaintLayer &item);

  /**
   * Expose the row's mask factor as the group's `Mask` output, a grayscale colour. Built once per
   * row, when its first channel is built; a row without a mask gets no output.
   */
  void mask_output_ensure(LayerGroup &group, const MaterialPaintLayer &layer);

  /** Link the root's `Result Mask` output to the active row's `Mask` output after the channels. */
  void root_mask_output_link();

  /**
   * The row's 0/1 visibility on the object being drawn, read from that object's mask record by an
   * Attribute node, built once per row and shared by its channels. Empty when the row has no
   * object mask or the nodes cannot be made. Mesh reads the object's flag; UV Tiles reads the tile
   * bit of the fragment's UDIM.
   */
  NodeOutput object_mask_visible_ensure(bNodeTree &tree, const MaterialPaintLayer &layer);

  /**
   * One row of one channel: its group contents, and the instance sockets the root chains.
   *
   * \param isolated: the row hangs inside a folder, so it works on the folder's pre-multiplied
   * accumulation -- colour `P` and coverage `a` -- instead of blending straight over an opaque
   * bottom.
   */
  RowResult build_row(const MaterialPaintLayer &layer,
                      LayerGroup &group,
                      int channel,
                      bool isolated);

  /**
   * Lay the content correction \a effect over \a content, the straight colour the row has so far in
   * \a channel, building its nodes into \a group's tree. \a coverage is the coverage the row's own
   * content has, or empty while it covers fully; both move on to the result, and so does
   * \a content_alpha -- the row's content alpha, raised by the over model -- when the channel
   * tracks one (null otherwise). False (and nothing built) when the correction lays no map in
   * \a channel.
   */
  bool correction_lay(bNodeTree &tree,
                      LayerGroup &group,
                      const MaterialPaintLayer &effect,
                      int channel,
                      NodeOutput &content,
                      NodeOutput &coverage,
                      NodeOutput *content_alpha);

  /**
   * Apply the filter correction \a effect to \a content, the straight colour the row has so far in
   * \a channel, building its nodes into \a group's tree. False (and nothing built) when the filter
   * does not act in \a channel.
   */
  bool filter_lay(bNodeTree &tree,
                  LayerGroup &group,
                  const MaterialPaintLayer &effect,
                  int channel,
                  NodeOutput &content,
                  bool full_strength = false);

  /**
   * The source of the row \a ctx names, built into its group: the one place the generator tells
   * the kinds of a row apart. A kind added later is a branch here and nowhere else in the row's
   * build.
   */
  KindEmitResult row_source_emit(const RowEmitContext &ctx);

  /**
   * The `match` a map-coverage mask item \a item lays, built into its group: for UV Island the red
   * channel of its map, for Color ID the best match over its colours. The map is read through an
   * Image Texture with Closest interpolation and its Mapping; a missing map is a constant zero, so
   * the operator restricts everything as the CPU reads it. Nodes made are appended to \a r_nodes.
   */
  NodeOutput map_coverage_match_add(bNodeTree &tree,
                                    LayerGroup &group,
                                    const MaterialPaintLayer &item,
                                    Vector<bNode *> &r_nodes);

  /**
   * The instance sockets of a row whose group was kept unchanged: its nodes and interface already
   * hold the row, so only the contract sockets are looked up again in the new instance.
   */
  RowResult row_link_reused(const MaterialPaintLayer &layer,
                            LayerGroup &group,
                            int channel,
                            bool isolated);

  /**
   * Throw away a kept group's nodes (its interface stays) and build \a layer's row again. Used when
   * a kept reader group predates an input the row now needs; the alternative is a row silently
   * missing from the chain. Clears this builder's caches that named nodes inside the old group.
   *
   * \param r_group_ok: whether the group could be restored (every channel it held, and a valid Group
   * Input/Output). An invalid result with a restored group only means \a channel is not one the row
   * can lay, which is the plain skip of a channel; without it the group is broken.
   */
  RowResult row_rebuild_kept(const MaterialPaintLayer &layer,
                             LayerGroup &group,
                             int channel,
                             bool isolated,
                             bool &r_group_ok);

  /**
   * Drop every builder cache entry that names \a layer (or taps published by \a group): the nodes
   * they point at are about to be cleared with a rebuild.
   */
  void row_caches_forget(const MaterialPaintLayer &layer, const LayerGroup &group);

  /**
   * Chain the rows of \a list over \a end for \a channel, recursing into folders. A folder builds
   * its children over an empty accumulation and then lays the straightened result over what is
   * below with its own blend, opacity and mask. \a location_x advances past what was built.
   */
  ChainEnd list_build(const ListBaseT<MaterialPaintLayer> &list,
                      ChainEnd end,
                      int channel,
                      float location_y,
                      float &location_x,
                      bool isolated);

  /**
   * The blend node of \a row in \a channel: a Normal Combine instance for Normal when the shared
   * group exists and the channel has not been set to Replace, a Mix otherwise. Empty when its
   * sockets cannot be found.
   */
  BlendNode blend_node_add(bNodeTree &tree,
                           const MaterialPaintLayer &row,
                           int channel,
                           int ramp_blend);

  /**
   * The Height channel's own blend, as the static nodes of the delta-space formula instead of a
   * Mix: both inputs and the factor are decoded to the distance from the neutral level (the red of
   * a Separate Color), the mode's step is taken, and the result is encoded back. The scale comes
   * from the row's Height scale input when there is one, a Value constant otherwise (a degraded
   * build the value sync still feeds through the input once it exists). \return the encoded
   * result, or empty when a node cannot be made. For Compare the won mask is recorded in
   * #height_won_ for the other channels' factors.
   */
  NodeOutput height_blend_chain_add(bNodeTree &tree,
                                    LayerGroup &group,
                                    const MaterialPaintLayer &row,
                                    const NodeOutput below,
                                    const NodeOutput source,
                                    const NodeOutput factor,
                                    int height_blend);

  /**
   * The scalar a height travels on: \a color's red channel, or \a color itself when it is a float
   * socket already. A Separate Color is made, placed and appended to \a r_nodes when one is
   * needed; empty when it cannot be made.
   */
  NodeOutput height_scalar_decode(bNodeTree &tree, Vector<bNode *> &r_nodes, NodeOutput color);

  /** `a * b` as a Math node in \a tree; empty when it cannot be built. */
  NodeOutput multiply_nodes_add(bNodeTree &tree, NodeOutput a, NodeOutput b);

  /**
   * What a Material row lays in the channel of \a ctx: its source's plain value (an input of the
   * group), its source's plain Image Texture, or the map rendered from it, with the coverage its
   * source's transparency gives. Empty when the row has nothing there.
   */
  KindEmitResult material_source_emit(const RowEmitContext &ctx);

  /**
   * What an Anchor Point Reader lays in the channel of \a ctx: the tap the marker published, read
   * from this build's taps when the point is in the same row, or from the source row group's
   * instance otherwise. Empty when the reference is invalid.
   */
  KindEmitResult anchor_point_source_emit(const RowEmitContext &ctx);

  /** The tap of \a point in \a channel (-1 for the mask) published by \a group itself, or null. A
   * tap of another row's group is not readable here: its nodes live in another tree. */
  const AnchorPointTap *anchor_point_tap_find(const LayerGroup &group,
                                              const bUUID &point,
                                              int channel) const;

  /**
   * Publish the content of \a group up to \a point as Group Output sockets and record the tap.
   * Returns false when the sockets cannot be made.
   */
  bool anchor_point_content_tap_add(bNodeTree &tree,
                                    LayerGroup &group,
                                    const MaterialPaintLayer &point,
                                    int channel,
                                    NodeOutput color,
                                    NodeOutput coverage,
                                    NodeOutput alpha);

  /** Publish the mask of \a group up to \a point as a Float Group Output socket. */
  bool anchor_point_mask_tap_add(bNodeTree &tree,
                                 LayerGroup &group,
                                 const MaterialPaintLayer &point,
                                 NodeOutput mask);

  /** The scalar a mask item that reads \a item lays in this row's mask. */
  NodeOutput anchor_point_mask_item_emit(LayerGroup &group, const MaterialPaintLayer &item);

  /**
   * Wire the source group's tap outputs to inputs of \a reader_group's instance in the root tree:
   * a reader in another row cannot link into a node of the source's tree, so the value crosses as
   * a group input. \a create_inputs adds the interface inputs when the row is built; a reused
   * reader group already has them and only needs the instance links again.
   */
  bool anchor_point_reader_link(LayerGroup &reader_group,
                                const MaterialPaintLayer &reader,
                                int channel,
                                bool create_inputs,
                                KindEmitResult *r_out);

  /**
   * The output of the Material row's source group for \a channel, instancing the group in \a tree
   * once for the row, outside the frames since every channel of the row shares it. Null when the
   * row has no source group or it has no output for the channel; the caller then reads the row's
   * map.
   */
  NodeOutput source_group_output_get(bNodeTree &tree,
                                     const MaterialPaintLayer &layer,
                                     int channel);

  /**
   * Wire the row group's mapping value inputs into \a instance, the source wrapper of \a layer:
   * the wrapper carries a Vector Rotate and a Mapping inside, and their offset/scale/rotation read
   * these three inputs. Idempotent, because every channel of the row shares the instance. A row
   * without an applied mapping adds no link and leaves the wrapper's inputs at their identity
   * defaults.
   */
  void source_group_mapping_wire(bNodeTree &tree,
                                 const MaterialPaintLayer &layer,
                                 bNode &instance);

  /**
   * An Image Texture node of \a tree reading \a image, holding one user of it, so every map source
   * is made the same way. Null when the node cannot be created; the caller places it.
   */
  bNode *image_map_node_add(bNodeTree &tree, Image &image);

  /**
   * An Extend Image Texture of \a tree reading \a image at \a placed: the atlas read the mesh-map
   * factors start from, with the coordinate linked and the node appended to \a r_nodes_made so the
   * caller's discard cleans it. Null when \a placed carries no socket or the node cannot be made,
   * in which case nothing was added. Defined in the generator build translation unit.
   */
  bNode *generator_image_texture_add(bNodeTree &tree,
                                     Image &image,
                                     const NodeOutput placed,
                                     Vector<bNode *> &r_nodes_made);

  /**
   * The UV coordinate of a tiled bake map: the object's tile index read through an Attribute node
   * (`SHD_ATTRIBUTE_OBJECT`) added to the UV's X, exactly the UDIM offset rule. Nodes made are
   * appended to \a r_nodes; empty when one is missing.
   */
  NodeOutput bake_tile_uv_add(bNodeTree &tree, Vector<bNode *> &r_nodes);

  /**
   * The UV coordinate of a tiled map with the two object properties named by \a path and
   * \a row_path: the shared body of #bake_tile_uv_add and #frozen_tile_uv_add, so the two schemes
   * cannot drift apart while their property keys stay distinct.
   */
  NodeOutput tile_uv_add(bNodeTree &tree,
                         Vector<bNode *> &r_nodes,
                         const char *path,
                         const char *row_path);

  /**
   * The mean of \a color's RGB as a float: Separate XYZ, two Adds and a Divide by three, which is
   * what the CPU composite reads of a mask map. The nodes made are appended to \a r_nodes. Empty
   * when a node or socket is missing, in which case nothing was added.
   */
  NodeOutput rgb_mean_nodes_add(bNodeTree &tree, NodeOutput color, Vector<bNode *> &r_nodes);

  /**
   * \a color with its green channel flipped (`G' = 1 - G`): Separate XYZ, a Subtract from one and
   * Combine XYZ. Turns a DirectX tangent-space normal map into the OpenGL one the Normal Map node
   * reads. The nodes made are appended to \a r_nodes; empty when one is missing, in which case
   * nothing was added.
   */
  NodeOutput normal_green_flip_nodes_add(bNodeTree &tree,
                                         NodeOutput color,
                                         Vector<bNode *> &r_nodes);

  /**
   * \a map_color -- the color output of the record's map node -- with the record's map encoding
   * (#eMaterialPaintLayerMapEncoding) read out of it, as nodes the user sees in the Shader Editor:
   * an Invert for a glossiness map, a Subtract from the map's alpha combined back to grey for the
   * spec-gloss packing, an RGB to BW, a Multiply and a Clamp for the F0 colour. The same formulas
   * #paint_layer_map_to_channel_value runs for the CPU composite; the GPU preview mirrors them.
   *
   * The nodes made are appended to \a r_nodes; empty when one is missing, in which case nothing
   * was added and the map reads unconverted. The spec-gloss packing also takes the map's alpha out
   * of the coverage, which the caller asks #paint_layer_map_alpha_is_data for: an unwired coverage
   * is the factor's one.
   */
  NodeOutput map_encoding_nodes_add(bNodeTree &tree,
                                    const MaterialPaintLayerChannel &record,
                                    NodeOutput map_color,
                                    Vector<bNode *> &r_nodes);

  /**
   * The three UV mapping inputs of \a row (offset, scale, rotation), named after \a label, in
   * \a group's interface. Made only while the row's mapping applies, so toggling it changes the
   * interface once; a slider move syncs the values in place and never rebuilds.
   */
  void mapping_inputs_create(LayerGroup &group, const MaterialPaintLayer &row, const char *label);

  /**
   * Read \a map through the Mapping node of \a row: a `Point` Mapping fed by the object's UV and by
   * the row's mapping inputs, built on first use and shared by every map of the row. The transform
   * effects of \a row sit between the object's UV and its own chain, first in the list closest to
   * the coordinate, the order the CPU resample composes the same steps in; a row without a mapping
   * of its own still reads through them. Tiling needs Repeat, which is set on \a map. False, and
   * \a map untouched, while neither the row's mapping nor its transform effects apply. A Mapping
   * made by this call is appended to \a r_nodes, so it joins the caller's frame and is removed with
   * it when the caller rolls back.
   */
  bool mapping_apply(bNodeTree &tree,
                     const MaterialPaintLayer &row,
                     bNode &map,
                     Vector<bNode *> &r_nodes);

  /**
   * Place the cropped content maps of \a row in the UV space the rectangle was cut from: a `Point`
   * Mapping with `location = -rect.min / rect.size` and `scale = 1 / rect.size`, fed by the
   * object's UV (#uv_coordinate_ensure) and read by \a map, which is then set to Clip. The crop
   * composes the raw content UV, so it is refused while \a row projects or has active UV transform
   * effects; a row without a valid crop (#BKE_paint_layers_content_rect_get) gets nothing.
   *
   * \return the Mapping node, or null when no crop applies or a node cannot be made. \a map is left
   * untouched on failure, and a Mapping this call made joins \a r_nodes so the caller's rollback
   * removes it.
   */
  bNode *content_crop_mapping_add(bNodeTree &tree,
                                  const MaterialPaintLayer &row,
                                  bNode &map,
                                  Vector<bNode *> &r_nodes);

  /**
   * Place the stage-A crop Mapping of one rectangle: a `Point` Mapping with
   * `location = -rect.min / rect.size` and `scale = 1 / rect.size`, fed by the object's UV
   * (#uv_coordinate_ensure) and read by \a map, which is then set to Clip. The caller passes the
   * location and scale it computed, so the atlas branch can place a storage rectangle the same
   * way. \a map's Vector is re-pointed; its previous links are removed.
   *
   * \return the Mapping node, or null when a node cannot be made. \a map is left untouched on
   * failure, and a Mapping this call made joins \a r_nodes so the caller's rollback removes it.
   */
  bNode *content_crop_rect_mapping_add(bNodeTree &tree,
                                       const float location[2],
                                       const float scale[2],
                                       bNode &map,
                                       Vector<bNode *> &r_nodes);

  /**
   * The atlas branch's logical-region factor: a `Point` Mapping that normalizes \a logical_rect to
   * the unit square, fed by the object's UV. The storage Mapping of the branch leaves its output
   * in atlas UV, so the region test cannot read it; #unit_inside_add over this Mapping's output is
   * the region's logical footprint. \return the Mapping and its Vector output, or an empty output
   * when a node cannot be made. A Mapping made joins \a r_nodes.
   */
  NodeOutput content_crop_mask_mapping_add(bNodeTree &tree,
                                           const float logical_rect[4],
                                           Vector<bNode *> &r_nodes);

  /**
   * Read \a read through one branch per region of an ATLAS row: a copy of the atlas Image Texture
   * per region, a storage Mapping (`uv * S.size / R.size + (S.min - R.min * S.size / R.size)`), a
   * logical-region mask, the map's alpha multiplied by the mask and its colour mixed to black by
   * the same factor, then the branches combined in region order (alpha summed, colour picked by
   * the non-overlapping masks).
   *
   * Refused, leaving \a read untouched, while \a row projects or has active UV transform effects,
   * when \a read.node is not an Image Texture, or when #BKE_paint_layers_content_regions_get does
   * not accept the payload as an ATLAS. Nodes made join \a r_nodes.
   */
  MapRead content_crop_apply_atlas(bNodeTree &tree,
                                   const MaterialPaintLayer &row,
                                   MapRead read,
                                   Vector<bNode *> &r_nodes);

  /**
   * Read \a read through the crop of \a row: #content_crop_mapping_add places the stored map in
   * its UV rectangle, and the part of the map outside that rectangle is then made truly
   * transparent and black. The image's Clip extension alone is not enough for the production
   * tiled map: a tiled Image Texture addresses another UDIM tile outside the unit square, and a
   * missing tile samples the magenta missing-data colour (the GPU's `node_tex_tile_linear`).
   * Multiplying the map's Alpha by the crop's inside-the-unit-square factor drops those texels
   * from the row's coverage, and mixing the colour toward black by the same factor makes the
   * shading match the CPU resample, which writes zero RGBA outside a clipping read.
   *
   * An ATLAS row takes #content_crop_apply_atlas instead: one Image Texture branch per region,
   * each masked by its logical footprint, combined in region order. A payload the checked reader
   * rejects falls back to the stage-A crop above.
   *
   * The change is not transactional: when the mask cannot be completed after the crop Mapping was
   * placed, the Mapping (and its Clip extension) stays on the map, and a successfully built Alpha
   * product may stay while the colour Mix failed. Only #content_crop_mapping_add returning null
   * leaves \a read fully unchanged. Nodes made are appended to \a r_nodes.
   *
   * Note for future readers of the map's Alpha: for a cropped row \a read.color.node is the Mix
   * node, which has no Alpha output. Any consumer that needs the map's alpha must read \a
   * read.alpha, not `socket_out(read.color.node, "Alpha")`. No Curve Patch path reaches such a
   * consumer today (#map_encoding_nodes_add's glossiness-alpha encoding is unreachable for these
   * rows), but the rule holds.
   */
  MapRead content_crop_apply(bNodeTree &tree,
                             const MaterialPaintLayer &row,
                             MapRead read,
                             Vector<bNode *> &r_nodes);

  /**
   * The UV \a row's own content reads start from: the chains of its transform effects, first in
   * the list closest to the texture coordinate. The one place that order is written, so a map read
   * and the clip factor and the Normal remap of the same row cannot disagree. An effect whose
   * mapping does not remap is skipped, and a row with none reads the raw coordinate.
   */
  NodeOutput input_transforms_source_ensure(bNodeTree &tree,
                                            const MaterialPaintLayer &row,
                                            Vector<bNode *> &r_nodes);

  /**
   * Read \a map through \a row's projection when one applies, else through its UV mapping, and
   * return the sockets every caller should read instead of the map's own. A single-sample
   * projection (Planar, Cylinder, Sphere, Cube) re-points \a map's Vector; Box and Triplanar read
   * up to three copies of \a map through their face UVs and blend the colour and alpha by the
   * surface normal. \a r_nodes receives every node made for this map, so a caller that rolls back
   * removes them.
   *
   * \a channel is the channel \a map drives (-1 for a read outside a channel's content, a mask or
   * a coverage item): a Planar projection that reads a Normal channel re-expresses the sampled
   * vectors from the frame's basis into the surface tangent basis (see
   * #normal_frame_tangent_nodes_add), the one conversion the CPU bake runs too.
   */
  MapRead map_read_apply(bNodeTree &tree,
                         const MaterialPaintLayer &row,
                         bNode &map,
                         Vector<bNode *> &r_nodes,
                         int channel = -1);

  /**
   * The shared projection nodes of \a row in \a tree, built on first use: the Texture Coordinate
   * of its controller space, the frame-space position and normal, the face UVs, the normal weights
   * and the frame clip factor. \a r_nodes receives what this call made. Null when the row does not
   * project or a node or interface socket is missing.
   */
  ProjectionNodes *projection_nodes_ensure(bNodeTree &tree,
                                           const MaterialPaintLayer &row,
                                           Vector<bNode *> &r_nodes);

  /** The group-input sockets of \a row's projection values in \a tree; not #ProjectionSockets::valid
   * when the row's interface inputs or the group input node are missing. */
  ProjectionSockets projection_sockets_get(bNodeTree &tree, const MaterialPaintLayer &row);

  /**
   * \a uv, one face UV or the single-sample UV of \a row, through the row's 2D mapping when it
   * applies. \a r_nodes receives the mapping chain made. No mapping returns \a uv unchanged.
   */
  bNode *projection_uv_mapped(bNodeTree &tree,
                              const MaterialPaintLayer &row,
                              bNode &uv,
                              Vector<bNode *> &r_nodes);

  /** What #projection_steps_apply made for one projected UV. */
  struct ProjectionSteps {
    /** The node whose "Vector" output is the stepped UV: \a uv itself when no step applies. */
    bNode *uv_node = nullptr;
    /** The product of the steps' wrap-Clip factors; empty when no step clips. */
    NodeOutput clip;
    struct Step {
      /** The transform effect of the step. */
      const MaterialPaintLayer *effect = nullptr;
      /** The fold's side signs, empty when the step folds nothing. */
      NodeOutput side_sign;
    };
    Vector<Step, 4> steps;
  };

  /**
   * Run \a uv (one face UV or the single-sample UV of the projected \a row, after tiling) through
   * the chains of the row's transform effects, in list order, the steps the CPU resample applies
   * to the map coordinate before the row's own UV adjust (#projection_uv_mapped). Cube runs them on
   * the picked cell's local UV (#ProjectionNodes::cube_local) and returns to the atlas. The values ride the effects' group inputs, the chains are made per
   * call (a Box face has a chain of its own). \a r_nodes receives what was made.
   */
  ProjectionSteps projection_steps_apply(bNodeTree &tree,
                                         const MaterialPaintLayer &row,
                                         bNode &uv,
                                         Vector<bNode *> &r_nodes);

  /**
   * The frame clip factor of \a row: `mix(1, inside, clip)`, where `inside` is one inside the
   * frame's bounds and zero outside. Shared by every channel of the row. Empty while the row does
   * not project. The nodes made are appended to \a r_nodes.
   */
  NodeOutput projection_clip_factor(bNodeTree &tree,
                                    const MaterialPaintLayer &row,
                                    Vector<bNode *> &r_nodes);

  /** The Group Input socket of the row's projection value input, or null. */
  bNodeSocket *projection_input_socket(
      bNodeTree &tree,
      const MaterialPaintLayer &row,
      const Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> &inputs);

  /**
   * The Mapping node of \a row in \a tree: a Vector Rotate (the row's rotation) followed by a
   * `Point` Mapping (the row's scale and offset), fed by the object's UV and by the row group's
   * mapping inputs. Built on first use and shared by every map of the row; \a r_nodes receives the
   * nodes this call made, so a caller that rolls back removes them. Null while the row's mapping
   * does not apply or a node cannot be made.
   *
   * A Material row whose source is shown through its wrapper does not read a map here: the wrapper
   * carries its own Mapping, and #source_group_mapping_wire hands it the row's values. The clip
   * factor still builds this node for such a row, so the factor sees the same transform.
   */
  bNode *mapping_node_ensure(bNodeTree &tree,
                             const MaterialPaintLayer &row,
                             Vector<bNode *> &r_nodes,
                             const NodeOutput *effect_source = nullptr);

  /**
   * The clip factor of \a row's UV wrap: one inside the unit square, zero outside along every axis
   * the wrap clips, or an empty output while both axes repeat or the mapping does not apply. The
   * nodes made are appended to \a r_nodes. The factor is shared by every channel of the row.
   */
  NodeOutput mapping_clip_factor(bNodeTree &tree,
                                 const MaterialPaintLayer &row,
                                 Vector<bNode *> &r_nodes,
                                 bool create_mapping = true);

  /**
   * The inside-the-unit-square test of \a row's UV wrap read over \a mapped, an arbitrary chain
   * output: what #mapping_clip_factor builds over the row's own Mapping, without the cache. The
   * projected rows build their per-face chains' factors with it. Empty while both axes repeat.
   */
  NodeOutput mapping_clip_inside_add(bNodeTree &tree,
                                     const MaterialPaintLayer &row,
                                     NodeOutput mapped,
                                     Vector<bNode *> &r_nodes);

  /**
   * The 0/1 test of \a mapped against the unit square on the axes \a clip_u / \a clip_v request:
   * one when the coordinate lies in `[0, 1)` on every requested axis, zero outside. The shared
   * primitive of #mapping_clip_inside_add (the row's UV clip) and #content_crop_apply (the crop
   * rectangle's own clip). Empty when neither axis is requested or a node cannot be made; the
   * nodes made are appended to \a r_nodes.
   */
  NodeOutput unit_inside_add(bNodeTree &tree,
                             NodeOutput mapped,
                             bool clip_u,
                             bool clip_v,
                             Vector<bNode *> &r_nodes);

  /**
   * Remove \a nodes from \a tree, forgetting any row Mapping among them. A Mapping made by an
   * earlier caller is not in \a nodes and stays.
   */
  void nodes_discard(bNodeTree &tree, Span<bNode *> nodes);

  /**
   * \a alpha, the Alpha of a map that \a row reads through its Mapping, times the clip factor of
   * the row's UV wrap: one inside the unit square, zero outside along every axis the wrap clips.
   * The CPU resample leaves such texels transparent, and every reader of the map's alpha (the row's
   * coverage and content alpha, a correction's factor, a mask item's weight) takes it from here.
   * \a alpha unchanged while the wrap repeats on both axes, the mapping does not apply, or the row
   * built no Mapping (call #mapping_apply first). The nodes made are appended to \a r_nodes.
   */
  NodeOutput mapping_clip_alpha(bNodeTree &tree,
                                const MaterialPaintLayer &row,
                                NodeOutput alpha,
                                Vector<bNode *> &r_nodes);

  /** The Texture Coordinate node of \a tree whose `UV` output feeds a Mapping, made once. */
  bNode *uv_coordinate_ensure(bNodeTree &tree);

  /**
   * The Texture Coordinate output matching a generator's \a space: `UV` (Z ignored), `Object` or
   * `Generated`. Null when the node or its output cannot be created. Defined in the generator
   * build translation unit, which is the only reader.
   */
  bNodeSocket *generator_coordinate_socket(bNode &coord, int space);

  /**
   * The Texture Coordinate output matching \a gradient's space, the wrapper the Gradient's factor
   * group reads through: the payload's space against the shared switch, so the Gradient's graph
   * keeps the wording of its payload.
   */
  bNodeSocket *gradient_coordinate_socket(bNode &coord,
                                          const MaterialPaintLayerGradient &gradient);

  /**
   * The nodes in front of a pattern: the space's coordinate, the placement's mapping chain, and
   * the Vector Math node the seed's constant is added in. Its Vector output is what the pattern
   * reads; null when a node or one of the row group's placement inputs cannot be made, with every
   * node it did make left in \a r_nodes_made for the caller to discard. Defined in the generator
   * build translation unit.
   */
  bNode *generator_placed_coordinate_ensure(bNodeTree &tree,
                                            LayerGroup &group,
                                            const MaterialPaintLayer &layer,
                                            int space,
                                            Vector<bNode *> &r_nodes_made,
                                            const NodeOutput *raw_offset = nullptr);

  /**
   * The pattern node of \a layer -- a Noise, a Voronoi, a Checker, a Brick or a Wave -- with the
   * placed coordinate wired into its Vector and every parameter the node reads through a socket
   * linked from the row group. Null when a node or a socket cannot be made, with every node made
   * left in \a r_nodes_made for the caller to discard; which socket is the factor is the caller's
   * answer. Defined in the generator build translation unit.
   */
  bNode *generator_pattern_build(bNodeTree &tree,
                                 LayerGroup &group,
                                 const MaterialPaintLayer &layer,
                                 Vector<bNode *> &r_nodes_made,
                                 const NodeOutput *raw_offset = nullptr);

  /**
   * The row's instance of the shared Gradient Factor group, built on first use and shared by every
   * channel of the row. Its Coordinate input reads the row group's Texture Coordinate; Start, End,
   * Midpoint, Type and Repeat read the row group's value inputs. Null while the build context has
   * no gradient group or a socket is missing. Defined in the generator build translation unit.
   */
  NodeOutput gradient_factor_ensure(bNodeTree &tree,
                                    LayerGroup &group,
                                    const MaterialPaintLayer &layer);

  /**
   * The ColorRamp node \a channel of a generating \a layer reads, built on first use. A colour
   * channel gets the row's ramp -- the payload's band for a Gradient, the row's own for the others
   * -- shared by every colour channel; a scalar channel gets a node of its own holding the
   * record's grey value ramp. Its ColorBand is a copy; a ramp edit regenerates the group, so this
   * node is never updated in place (its storage change would need a node-property tag the value
   * sync does not issue). Defined in the generator build translation unit.
   */
  bNode *generator_ramp_ensure(bNodeTree &tree, const MaterialPaintLayer &layer, int channel);

  /**
   * Re-orient a tangent-space Normal map that \a row reads through its Mapping: returns the
   * socket to use in place of \a color. The Mapping moved only the read point, so the encoded
   * vectors are decoded, rotated back by the same Rotation and flipped by the sign of the same
   * Scale, and encoded again. \a color unchanged when the row builds no Mapping. The values ride
   * the Mapping's own inputs, so editing them never recompiles the shader. The nodes made are
   * appended to \a r_nodes when given.
   */
  NodeOutput normal_remap_add(bNodeTree &tree,
                              const MaterialPaintLayer &row,
                              NodeOutput color,
                              Vector<bNode *> *r_nodes = nullptr);

  /**
   * The inverse Normal remaps of \a row's transform effects, in reverse list order, applied to
   * \a color: they act after the row's own chain's inverse, the composition the CPU resample
   * applies to the same steps.
   */
  NodeOutput transform_normal_remap_apply(bNodeTree &tree,
                                          const MaterialPaintLayer &row,
                                          NodeOutput color,
                                          Vector<bNode *> *r_nodes);

  /** The interface and the group output node; false when the output node cannot be created. */
  bool result_interface_create();

  /** The RGB constant a channel's chain starts from, at \a location_y. */
  NodeOutput channel_bottom_add(int channel, float location_y);

  /** The rows of \a channel chained over \a below; \a location_x advances past what was built. */
  ChainEnd channel_chain_build(int channel, ChainEnd below, float location_y, float &location_x);

  /**
   * Decode, normalize and encode the Normal channel at \a from: a partial factor interpolates the
   * combine's encoded output against the base, which shortens the vector, so one final pass
   * restores a unit normal, matching what the shader's Normal Map node hands the BSDF.
   */
  NodeOutput normal_renormalize_add(NodeOutput from, float location_x, float location_y);

  /** The Group Input socket of \a group that mirrors interface socket \a iface, or null. */
  bNodeSocket *group_input_socket(const LayerGroup &group,
                                  const bNodeTreeInterfaceSocket &iface) const;

  const Material &ma_;
  bNodeTree &tree_;
  const PaintLayersBuildContext &ctx_;
  /** The place-dependent form of every row, walked once per build. */
  PaintLayerFormMap forms_;
  Vector<int> wired_channels_;

  /** A row's opacity input per channel, keyed by the row. */
  Map<const MaterialPaintLayer *, Map<int, bNodeTreeInterfaceSocket *>> opacity_inputs_;
  /** A row's "is Mix" input per channel, keyed by the row. */
  Map<const MaterialPaintLayer *, Map<int, bNodeTreeInterfaceSocket *>> blend_mix_inputs_;
  /** A content correction's opacity input per channel, keyed by the correction. */
  Map<const MaterialPaintLayer *, Map<int, bNodeTreeInterfaceSocket *>> effect_opacity_inputs_;
  /** A filter correction's parameter inputs in its kind's schema order, keyed by the correction. */
  Map<const MaterialPaintLayer *, Vector<bNodeTreeInterfaceSocket *>> effect_param_inputs_;
  /** The interface inputs of every Color ID colour of an item, in list order, keyed by the item. */
  Map<const MaterialPaintLayer *, Vector<IdColorInputs>> id_color_inputs_;
  /** The constant input of a row's map-less channel, keyed by the row and the channel. */
  Map<const MaterialPaintLayer *, Map<int, bNodeTreeInterfaceSocket *>> fill_inputs_;
  /** The alpha of that constant, its own float input, keyed the same way. */
  Map<const MaterialPaintLayer *, Map<int, bNodeTreeInterfaceSocket *>> fill_alpha_inputs_;
  /** The plain value a Material row's source supplies in a channel, keyed by the row and channel.
   */
  Map<const MaterialPaintLayer *, Map<int, bNodeTreeInterfaceSocket *>> live_constant_inputs_;
  /** The coverage of a Material row whose source's Alpha is a plain value, keyed by the row. */
  Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> live_coverage_inputs_;
  /** A row's base mask opacity and constant inputs, keyed by the row. */
  Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> mask_opacity_inputs_;
  Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> mask_value_inputs_;
  /** A mask item's contrast input, keyed by the item itself (the base mask item for the base). */
  Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> mask_contrast_inputs_;
  /** Per row, the base mask's switch input that gates the whole mask stack. */
  Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> mask_enabled_inputs_;
  /** A row's UV mapping value inputs, keyed by the row that owns the Mapping. */
  Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> mapping_offset_inputs_;
  Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> mapping_scale_inputs_;
  Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> mapping_rotation_inputs_;
  /** A row's UV mirror fold center input, keyed by the row, while its mapping folds an axis. */
  Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> mapping_mirror_center_inputs_;
  /** A projected row's frame, blend and clip value inputs, keyed by the row. */
  Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> projection_center_inputs_;
  Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> projection_size_inputs_;
  Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> projection_rotation_inputs_;
  Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> projection_blend_inputs_;
  Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> projection_clip_inputs_;
  Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> projection_depth_inputs_;
  Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> projection_facing_inputs_;
  Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> projection_facing_dir_inputs_;
  Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> projection_aspect_inputs_;
  Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> projection_tiling_inputs_;
  /** The shared projection nodes of a projected row. */
  Map<const MaterialPaintLayer *, ProjectionNodes> projection_nodes_;
  /** The Mapping node built for a row, so every channel and map of it shares the one node. */
  Map<const MaterialPaintLayer *, bNode *> mapping_nodes_;
  /** The Mirror fold's side-sign vector of a row, with its owner node, for the Normal remap. */
  Map<const MaterialPaintLayer *, std::pair<bNode *, bNodeSocket *>> mapping_side_signs_;
  /** The instance of a Material row's source group, with the group, keyed by the row. */
  Map<const MaterialPaintLayer *, std::pair<bNode *, bNodeTree *>> source_group_instances_;
  /** The taps this build published, one per (point, channel) and one per point for the mask. */
  Vector<AnchorPointTap> anchor_point_taps_;
  /** A Gradient row's Factor group instance, shared by every channel of the row. */
  Map<const MaterialPaintLayer *, NodeOutput> gradient_factors_;
  /** A pattern row's factor nodes, shared by every channel of the row. */
  Map<const MaterialPaintLayer *, GeneratorFactor> generator_factors_;
  /** A generating row's colour ColorRamp node, shared by every colour channel of the row. */
  Map<const MaterialPaintLayer *, bNode *> generator_ramps_;
  /** A generating row's scalar channel value ramps, keyed by the row and then the channel. */
  Map<const MaterialPaintLayer *, Map<int, bNode *>> generator_scalar_ramps_;
  /** A Gradient row's line, midpoint, type and repeat value inputs. */
  Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> gradient_start_inputs_;
  Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> gradient_end_inputs_;
  Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> gradient_midpoint_inputs_;
  Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> gradient_type_inputs_;
  Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> gradient_repeat_inputs_;
  /** A generator row's placement vectors, over the mapping chain in front of its pattern node. */
  Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> generator_offset_inputs_;
  Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> generator_scale_inputs_;
  Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> generator_rotation_inputs_;
  /** Per generator row, the float input of each parameter its pattern node reads through a socket,
   * keyed by the parameter's position in the kind's schema. */
  Map<const MaterialPaintLayer *, Map<int, bNodeTreeInterfaceSocket *>> generator_param_inputs_;
  /** The clip factor of a row's UV wrap, built once and shared by every map of the row. */
  Map<const MaterialPaintLayer *, NodeOutput> mapping_clip_masks_;
  /** A row's built mask factor, so the second channel reads the nodes the first one made. */
  Map<const MaterialPaintLayer *, NodeOutput> mask_factors_;
  /** The same row's mask coverage: how much of the canvas its mask items lay. */
  Map<const MaterialPaintLayer *, NodeOutput> mask_coverages_;
  /** The rows whose group already exposes their mask output. */
  Set<const MaterialPaintLayer *> mask_outputs_;
  /** A row's built object-mask visibility, shared the same way. */
  Map<const MaterialPaintLayer *, NodeOutput> object_mask_visible_;
  /** A row's Height scale input (the Height record's own), keyed by the row. */
  Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> height_scale_inputs_;
  /**
   * The won mask of a row's Compare Height record: one where the row's height is greater than what
   * is below. Built by the Height pass -- which runs before every other channel of the row (see
   * #build) -- and multiplied into each other channel's factor, the Ucupaint extra alpha.
   */
  Map<const MaterialPaintLayer *, NodeOutput> height_won_;
  Map<int, bNodeTreeInterfaceSocket *> result_outputs_;
  /**
   * The root's float output per channel that tracks content alpha: the coverage the paint-mode
   * alpha checker reads. Keyed by channel, next to #result_outputs_'s colour output.
   */
  Map<int, bNodeTreeInterfaceSocket *> result_alpha_outputs_;
  /** The root's blend-independent coverage output per channel that publishes one (Normal). */
  Map<int, bNodeTreeInterfaceSocket *> result_coverage_outputs_;
  /** The root's mask output, fed by the active row's group after the channels are built. */
  bNodeTreeInterfaceSocket *mask_output_ = nullptr;
  /** The root's float mask coverage, beside #mask_output_: the active mask's own alpha. */
  bNodeTreeInterfaceSocket *mask_coverage_output_ = nullptr;
  bNode *group_output_ = nullptr;
  /**
   * A source-graph material's chain bottoms: the interface input per channel that the wiring step
   * feeds from the graph the user built. Empty for a plain stack, whose chains start at constants.
   */
  Map<int, bNodeTreeInterfaceSocket *> source_inputs_;
  /** The root's Group Input node, created when #source_inputs_ is not empty. */
  bNode *group_input_ = nullptr;
  /** Node positions of this build; a fresh builder starts from row zero. */
  layout::LayoutGrid grid_;
  Map<const MaterialPaintLayer *, LayerGroup *> layer_groups_;
  Vector<std::unique_ptr<LayerGroup>> layer_group_storage_;
  /**
   * Rows whose kept group was torn down and rebuilt in this pass. A group is shared by every
   * channel of the row: rebuild once on the first channel that needs it, then call #build_row for
   * the rest without clearing again.
   */
  Set<const MaterialPaintLayer *> rebuilt_rows_;
  /** The channels each row's group has been built for in this pass: a rebuilt group holds the ones
   * built before the rebuild, and the later ones are built as their channel comes up. */
  Map<const MaterialPaintLayer *, Set<int>> built_channels_;
  /** Rows whose rebuild failed in this pass. The group left in the root cannot be grown again here,
   * so every later channel skips the row instead of building a half group on top of it. */
  Set<const MaterialPaintLayer *> failed_rows_;
};

/**
 * The UV coordinate of a frozen per-object snapshot: a free-function face of
 * #PaintLayersTreeBuilder::frozen_tile_uv_add, so the frozen tree builder can ask for the chain
 * without owning a whole row builder.
 */
NodeOutput BKE_paint_layers_frozen_tile_uv_add(bNodeTree &tree,
                                               const Material &ma,
                                               Vector<bNode *> &r_nodes);

/* -------------------------------------------------------------------- */
/** \name Layer-group interface helpers
 *
 * Stateless helpers over one #LayerGroup (and the interface it owns).
 * \{ */

/** Refresh the Group Input/Output and parent instance sockets of \a group after its interface grew. */
void refresh_layer_group(LayerGroup &group);

/** Add an interface socket of \a group and grow its three nodes to match; find it first, so a
 * rebuild of a group with a kept interface reuses the socket rather than duplicating it. */
bNodeTreeInterfaceSocket *layer_group_add_socket(LayerGroup &group,
                                                 const char *base,
                                                 StringRef socket_type,
                                                 NodeTreeInterfaceSocketFlag flag);

/** The interface socket of \a group named \a name of the given type and direction, or null. */
bNodeTreeInterfaceSocket *layer_group_socket_find(const LayerGroup &group,
                                                  const char *name,
                                                  StringRef socket_type,
                                                  bool input);

/**
 * Link the blend of one row: \a below into its first input, \a source into its second and
 * \a factor into its factor; a null factor socket makes the row cover fully.
 */
void blend_inputs_link(bNodeTree &tree,
                       const BlendNode &blend,
                       NodeOutput below,
                       NodeOutput source,
                       NodeOutput factor);

/**
 * Write \a value into \a iface's default and into the instance socket built from it, so the row
 * group's input and the instance that feeds it agree.
 */
void group_input_default_set(const LayerGroup &group, bNodeTreeInterfaceSocket &iface, float value);
void group_input_default_set(const LayerGroup &group,
                             bNodeTreeInterfaceSocket &iface,
                             const float value[4]);
/** As above for a Vector input; a name of its own, as `float[3]` and `float[4]` are one pointer. */
void group_input_vector_default_set(const LayerGroup &group,
                                    bNodeTreeInterfaceSocket &iface,
                                    const float value[3]);

/** Add a value input to \a group's interface, tagged with its role, layer and channel. */
bNodeTreeInterfaceSocket *layer_group_value_input(LayerGroup &group,
                                                  const char *base,
                                                  StringRef socket_type,
                                                  const char *role,
                                                  const bUUID &marker,
                                                  int channel);

/** \} */

}  // namespace bke::paint_layers
}  // namespace blender
