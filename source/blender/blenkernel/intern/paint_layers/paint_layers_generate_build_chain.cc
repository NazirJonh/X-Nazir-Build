/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * The nodes of one row of one channel, built inside the row's own group: its source (the channel's
 * map, or the constant input), its factor (opacity times the map's own alpha) and the blend over
 * what the group's Below input carries.
 */

#include <algorithm>
#include <array>
#include <cstdio>

#include "BKE_paint_layers_generate.hh"

#include "BLI_listbase.h"
#include "BLI_math_vector.h"
#include "BLI_string.h"
#include "BLI_string_utf8.h"
#include "BLI_ustring.hh"
#include "BLI_uuid.h"

#include "BKE_lib_id.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BKE_node_tree_interface.hh"
#include "BKE_paint.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_frozen.hh"
#include "BKE_paint_layers_object_mask.hh"
#include "BKE_paint_material_composite.hh"

#include "NOD_socket.hh"

#include "DNA_ID.h"
#include "DNA_customdata_types.h"
#include "DNA_image_types.h"
#include "DNA_material_types.h"
#include "DNA_node_tree_interface_types.h"
#include "DNA_node_types.h"
#include "DNA_scene_types.h"

#include "paint_layers_generate_build_intern.hh"
#include "paint_layers_generate_intern.hh"
#include "paint_layers_generate_layout.hh"
#include "paint_layers_intern.hh"
#include "paint_layers_kind.hh"
#include "paint_material_generator_group_ids.hh"

namespace blender {
namespace bke::paint_layers {

NodeOutput PaintLayersTreeBuilder::multiply_nodes_add(bNodeTree &tree,
                                                      const NodeOutput a,
                                                      const NodeOutput b)
{
  bNode *product = bke::node_add_static_node(nullptr, tree, SH_NODE_MATH);
  if (product == nullptr) {
    return {};
  }
  bNodeSocket *a_in = socket_in(*product, "Value");
  bNodeSocket *b_in = socket_in(*product, "Value_001");
  bNodeSocket *out = socket_out(*product, "Value");
  if (a_in == nullptr || b_in == nullptr || out == nullptr || a.node == nullptr ||
      b.node == nullptr || a.socket == nullptr || b.socket == nullptr)
  {
    return {};
  }
  product->custom1 = NODE_MATH_MULTIPLY;
  /* Why grid: the opacity fold sits in Output past the source. */
  grid_.place(*product, layout::Column::Output, 3);
  bke::node_add_link(tree, *a.node, *a.socket, *product, *a_in);
  bke::node_add_link(tree, *b.node, *b.socket, *product, *b_in);
  Vector<bNode *> product_nodes;
  product_nodes.append(product);
  layout::frame_add(tree, "Opacity x Factor", product_nodes);
  return {product, out};
}

bNode *PaintLayersTreeBuilder::image_map_node_add(bNodeTree &tree, Image &image)
{
  bNode *map = bke::node_add_static_node(nullptr, tree, SH_NODE_TEX_IMAGE);
  if (map == nullptr) {
    return nullptr;
  }
  map->id = &image.id;
  id_us_plus(&image.id);
  return map;
}

NodeOutput PaintLayersTreeBuilder::bake_tile_uv_add(bNodeTree &tree, Vector<bNode *> &r_nodes)
{
  const std::string path = paint_layers_bake_tile_attribute_path(ma_);
  const std::string row_path = paint_layers_bake_tile_row_attribute_path(ma_);
  return this->tile_uv_add(tree, r_nodes, path.c_str(), row_path.c_str());
}

NodeOutput PaintLayersTreeBuilder::frozen_tile_uv_add(bNodeTree &tree, Vector<bNode *> &r_nodes)
{
  const std::string path = BKE_paint_layers_frozen_tile_attribute_path(ma_);
  const std::string row_path = BKE_paint_layers_frozen_tile_row_attribute_path(ma_);
  return this->tile_uv_add(tree, r_nodes, path.c_str(), row_path.c_str());
}

NodeOutput PaintLayersTreeBuilder::tile_uv_add(bNodeTree &tree,
                                               Vector<bNode *> &r_nodes,
                                               const char *path,
                                               const char *row_path)
{
  Vector<bNode *> created;
  const auto discard = [&]() {
    for (bNode *node : created) {
      bke::node_remove_node(nullptr, tree, *node, true, false);
    }
    return NodeOutput{};
  };

  /* The UV moves into the object's tile block by one constant per axis, which the object carries as
   * two properties: the columns and the rows of the shift. The row property is absent on an object
   * whose bake predates tile blocks, and an absent object attribute reads zero, so such a bake keeps
   * the column-only placement it was written with. */
  bNode *attribute = bke::node_add_static_node(nullptr, tree, SH_NODE_ATTRIBUTE);
  bNode *attribute_row = bke::node_add_static_node(nullptr, tree, SH_NODE_ATTRIBUTE);
  bNode *coord = this->uv_coordinate_ensure(tree);
  bNode *separate = bke::node_add_node(nullptr, tree, "ShaderNodeSeparateXYZ"_ustr);
  bNode *add = bke::node_add_static_node(nullptr, tree, SH_NODE_MATH);
  bNode *add_row = bke::node_add_static_node(nullptr, tree, SH_NODE_MATH);
  bNode *combine = bke::node_add_node(nullptr, tree, "ShaderNodeCombineXYZ"_ustr);
  for (bNode *node : {attribute, attribute_row, separate, add, add_row, combine}) {
    if (node != nullptr) {
      created.append(node);
    }
  }
  if (attribute == nullptr || attribute_row == nullptr || coord == nullptr ||
      separate == nullptr || add == nullptr || add_row == nullptr || combine == nullptr)
  {
    return discard();
  }

  NodeShaderAttribute *attribute_data = static_cast<NodeShaderAttribute *>(attribute->storage);
  attribute_data->type = SHD_ATTRIBUTE_OBJECT;
  STRNCPY(attribute_data->name, path);
  NodeShaderAttribute *attribute_row_data = static_cast<NodeShaderAttribute *>(
      attribute_row->storage);
  attribute_row_data->type = SHD_ATTRIBUTE_OBJECT;
  STRNCPY(attribute_row_data->name, row_path);
  add->custom1 = NODE_MATH_ADD;
  add_row->custom1 = NODE_MATH_ADD;

  bNodeSocket *attr_out = socket_out(*attribute, "Fac");
  bNodeSocket *attr_row_out = socket_out(*attribute_row, "Fac");
  bNodeSocket *coord_uv = socket_out(*coord, "UV");
  bNodeSocket *sep_vector = socket_in(*separate, "Vector");
  bNodeSocket *sep_x = socket_out(*separate, "X");
  bNodeSocket *sep_y = socket_out(*separate, "Y");
  bNodeSocket *sep_z = socket_out(*separate, "Z");
  bNodeSocket *add_a = socket_in(*add, "Value");
  bNodeSocket *add_b = socket_in(*add, "Value_001");
  bNodeSocket *add_out = socket_out(*add, "Value");
  bNodeSocket *add_row_a = socket_in(*add_row, "Value");
  bNodeSocket *add_row_b = socket_in(*add_row, "Value_001");
  bNodeSocket *add_row_out = socket_out(*add_row, "Value");
  bNodeSocket *com_x = socket_in(*combine, "X");
  bNodeSocket *com_y = socket_in(*combine, "Y");
  bNodeSocket *com_z = socket_in(*combine, "Z");
  bNodeSocket *com_out = socket_out(*combine, "Vector");
  if (attr_out == nullptr || attr_row_out == nullptr || coord_uv == nullptr ||
      sep_vector == nullptr || sep_x == nullptr || sep_y == nullptr || sep_z == nullptr ||
      add_a == nullptr || add_b == nullptr || add_out == nullptr || add_row_a == nullptr ||
      add_row_b == nullptr || add_row_out == nullptr || com_x == nullptr || com_y == nullptr ||
      com_z == nullptr || com_out == nullptr)
  {
    return discard();
  }

  bke::node_add_link(tree, *coord, *coord_uv, *separate, *sep_vector);
  bke::node_add_link(tree, *separate, *sep_x, *add, *add_a);
  bke::node_add_link(tree, *attribute, *attr_out, *add, *add_b);
  bke::node_add_link(tree, *separate, *sep_y, *add_row, *add_row_a);
  bke::node_add_link(tree, *attribute_row, *attr_row_out, *add_row, *add_row_b);
  bke::node_add_link(tree, *add, *add_out, *combine, *com_x);
  bke::node_add_link(tree, *add_row, *add_row_out, *combine, *com_y);
  bke::node_add_link(tree, *separate, *sep_z, *combine, *com_z);

  for (bNode *node : created) {
    r_nodes.append(node);
  }
  return {combine, com_out};
}

NodeOutput BKE_paint_layers_frozen_tile_uv_add(bNodeTree &tree,
                                               const Material &ma,
                                               Vector<bNode *> &r_nodes)
{
  /* The frozen tree is not a row build: the builder is only a carrier of the node pattern and the
   * grid, and its context stays alive for the call. */
  PaintLayersBuildContext ctx;
  PaintLayersTreeBuilder builder(ma, tree, ctx);
  return builder.frozen_tile_uv_add(tree, r_nodes);
}

/**
 * Mark an Image Texture node with the row and channel it shows, so swapping the image is a pointer
 * write (#paint_layers_maps_sync) rather than a rebuild of the group.
 */
static void map_node_key_set(bNode &node, const MaterialPaintLayer &row, const int channel)
{
  char marker[UUID_STRING_SIZE];
  BLI_uuid_format(marker, row.marker);
  char key[128];
  SNPRINTF(key, "B:%s:%d", marker, channel);
  prop_string_set(node.system_properties, MAP_NODE_KEY_PROP, key);
}

NodeOutput PaintLayersTreeBuilder::rgb_mean_nodes_add(bNodeTree &tree,
                                                      const NodeOutput color,
                                                      Vector<bNode *> &r_nodes)
{
  bNode *separate = bke::node_add_node(nullptr, tree, "ShaderNodeSeparateXYZ"_ustr);
  bNode *add_xy = bke::node_add_static_node(nullptr, tree, SH_NODE_MATH);
  bNode *add_z = bke::node_add_static_node(nullptr, tree, SH_NODE_MATH);
  bNode *divide = bke::node_add_static_node(nullptr, tree, SH_NODE_MATH);
  const std::array<bNode *, 4> created = {separate, add_xy, add_z, divide};
  /* Nothing is linked yet, so a node that cannot be completed is simply removed again. */
  const auto discard = [&]() {
    for (bNode *node : created) {
      if (node != nullptr) {
        bke::node_remove_node(nullptr, tree, *node, true, false);
      }
    }
  };
  if (separate == nullptr || add_xy == nullptr || add_z == nullptr || divide == nullptr ||
      color.node == nullptr || color.socket == nullptr)
  {
    discard();
    return {};
  }

  bNodeSocket *sep_vector = socket_in(*separate, "Vector");
  bNodeSocket *sep_x = socket_out(*separate, "X");
  bNodeSocket *sep_y = socket_out(*separate, "Y");
  bNodeSocket *sep_z = socket_out(*separate, "Z");
  bNodeSocket *xy_a = socket_in(*add_xy, "Value");
  bNodeSocket *xy_b = socket_in(*add_xy, "Value_001");
  bNodeSocket *xy_out = socket_out(*add_xy, "Value");
  bNodeSocket *z_a = socket_in(*add_z, "Value");
  bNodeSocket *z_b = socket_in(*add_z, "Value_001");
  bNodeSocket *z_out = socket_out(*add_z, "Value");
  bNodeSocket *d_a = socket_in(*divide, "Value");
  bNodeSocket *d_b = socket_in(*divide, "Value_001");
  bNodeSocket *d_out = socket_out(*divide, "Value");
  const std::array<const bNodeSocket *, 13> sockets = {sep_vector,
                                                       sep_x,
                                                       sep_y,
                                                       sep_z,
                                                       xy_a,
                                                       xy_b,
                                                       xy_out,
                                                       z_a,
                                                       z_b,
                                                       z_out,
                                                       d_a,
                                                       d_b,
                                                       d_out};
  if (std::find(sockets.begin(), sockets.end(), nullptr) != sockets.end()) {
    discard();
    return {};
  }

  add_xy->custom1 = NODE_MATH_ADD;
  add_z->custom1 = NODE_MATH_ADD;
  divide->custom1 = NODE_MATH_DIVIDE;
  grid_.place(*separate, layout::Column::Mask, 1);
  grid_.place(*add_xy, layout::Column::Mask, 2);
  grid_.place(*add_z, layout::Column::Mask, 3);
  grid_.place(*divide, layout::Column::Mask, 4);
  bke::node_add_link(tree, *color.node, *color.socket, *separate, *sep_vector);
  bke::node_add_link(tree, *separate, *sep_x, *add_xy, *xy_a);
  bke::node_add_link(tree, *separate, *sep_y, *add_xy, *xy_b);
  bke::node_add_link(tree, *add_xy, *xy_out, *add_z, *z_a);
  bke::node_add_link(tree, *separate, *sep_z, *add_z, *z_b);
  bke::node_add_link(tree, *add_z, *z_out, *divide, *d_a);
  if (d_b->default_value != nullptr) {
    static_cast<bNodeSocketValueFloat *>(d_b->default_value)->value = 3.0f;
  }
  for (bNode *node : created) {
    r_nodes.append(node);
  }
  return {divide, d_out};
}

NodeOutput PaintLayersTreeBuilder::normal_green_flip_nodes_add(bNodeTree &tree,
                                                               const NodeOutput color,
                                                               Vector<bNode *> &r_nodes)
{
  bNode *separate = bke::node_add_node(nullptr, tree, "ShaderNodeSeparateXYZ"_ustr);
  bNode *combine = bke::node_add_node(nullptr, tree, "ShaderNodeCombineXYZ"_ustr);
  const auto discard = [&]() {
    for (bNode *node : {separate, combine}) {
      if (node != nullptr) {
        bke::node_remove_node(nullptr, tree, *node, true, false);
      }
    }
  };
  if (separate == nullptr || combine == nullptr || color.node == nullptr ||
      color.socket == nullptr)
  {
    discard();
    return {};
  }
  bNodeSocket *sep_vector = socket_in(*separate, "Vector");
  bNodeSocket *sep_x = socket_out(*separate, "X");
  bNodeSocket *sep_y = socket_out(*separate, "Y");
  bNodeSocket *sep_z = socket_out(*separate, "Z");
  bNodeSocket *com_x = socket_in(*combine, "X");
  bNodeSocket *com_y = socket_in(*combine, "Y");
  bNodeSocket *com_z = socket_in(*combine, "Z");
  bNodeSocket *com_out = socket_out(*combine, "Vector");
  if (sep_vector == nullptr || sep_x == nullptr || sep_y == nullptr || sep_z == nullptr ||
      com_x == nullptr || com_y == nullptr || com_z == nullptr || com_out == nullptr)
  {
    discard();
    return {};
  }
  /* The Subtract is built last: it is the only node that can fail after these two exist, and it
   * removes only itself. */
  Vector<bNode *> flip_nodes;
  const NodeOutput flipped = math_node_add(
      tree, grid_, flip_nodes, NODE_MATH_SUBTRACT, {}, {separate, sep_y}, 1.0f);
  if (flipped.node == nullptr || flipped.socket == nullptr) {
    discard();
    return {};
  }
  grid_.place(*separate, layout::Column::Source, 1);
  grid_.place(*combine, layout::Column::Source, 3);
  bke::node_add_link(tree, *color.node, *color.socket, *separate, *sep_vector);
  bke::node_add_link(tree, *separate, *sep_x, *combine, *com_x);
  bke::node_add_link(tree, *flipped.node, *flipped.socket, *combine, *com_y);
  bke::node_add_link(tree, *separate, *sep_z, *combine, *com_z);
  r_nodes.append(separate);
  for (bNode *node : flip_nodes) {
    r_nodes.append(node);
  }
  r_nodes.append(combine);
  return {combine, com_out};
}

NodeOutput PaintLayersTreeBuilder::map_encoding_nodes_add(bNodeTree &tree,
                                                          const MaterialPaintLayerChannel &record,
                                                          const NodeOutput map_color,
                                                          Vector<bNode *> &r_nodes)
{
  const auto fail = [&](Vector<bNode *> &nodes) {
    this->nodes_discard(tree, nodes);
    return NodeOutput{};
  };
  if (map_color.node == nullptr || map_color.socket == nullptr) {
    return {};
  }
  switch (paint_layer_map_encoding_get(record)) {
    case MA_PAINT_LAYER_MAP_ENCODING_GLOSSINESS: {
      /* Glossiness is the inverse of what the channel stores: the Invert (Fac one) turns the map's
       * grey around, `1 - rgb`, its own alpha passing through as the coverage it stays. */
      bNode *invert = bke::node_add_node(nullptr, tree, "ShaderNodeInvert"_ustr);
      bNodeSocket *fac = (invert != nullptr) ? socket_in(*invert, "Fac") : nullptr;
      bNodeSocket *color_in = (invert != nullptr) ? socket_in(*invert, "Color") : nullptr;
      bNodeSocket *color_out = (invert != nullptr) ? socket_out(*invert, "Color") : nullptr;
      if (invert == nullptr || fac == nullptr || color_in == nullptr || color_out == nullptr) {
        if (invert != nullptr) {
          bke::node_remove_node(nullptr, tree, *invert, true, false);
        }
        return {};
      }
      if (fac->default_value != nullptr) {
        static_cast<bNodeSocketValueFloat *>(fac->default_value)->value = 1.0f;
      }
      grid_.place_extra(*invert);
      bke::node_add_link(tree, *map_color.node, *map_color.socket, *invert, *color_in);
      r_nodes.append(invert);
      return {invert, color_out};
    }
    case MA_PAINT_LAYER_MAP_ENCODING_GLOSSINESS_ALPHA: {
      /* The spec-gloss packing: the glossiness is the map's alpha, which is data here and no
       * coverage. `1 - a` reads as the grey; the Combine leaves the colour's alpha at one, so the
       * row covers by its opacity and mask alone (the caller leaves the coverage unwired). */
      bNodeSocket *map_alpha = socket_out(*map_color.node, "Alpha");
      if (map_alpha == nullptr) {
        return {};
      }
      Vector<bNode *> created;
      const NodeOutput grey = math_node_add(
          tree, grid_, created, NODE_MATH_SUBTRACT, {}, {map_color.node, map_alpha}, 1.0f);
      const NodeOutput converted = grey_combine_add(tree, grid_, created, grey);
      if (converted.node == nullptr) {
        return fail(created);
      }
      for (bNode *node : created) {
        r_nodes.append(node);
      }
      return converted;
    }
    case MA_PAINT_LAYER_MAP_ENCODING_F0:
    case MA_PAINT_LAYER_MAP_ENCODING_F0_GLOSSINESS_ALPHA: {
      /* The specular colour (the F0) reads as the IOR Level scalar: its scene luminance over the
       * F0 a level of one is (#SPECULAR_LEVEL_F0_FULL), clamped 0..1 on the texel so the graph and
       * the byte-wide bake cannot disagree. The luminance is the RGB to BW node's, whose GPU
       * backend asks the scene coefficients the CPU helper uses; the Cycles OSL one is hard
       * Rec.709, which the default configuration agrees with. */
      bNode *bw = bke::node_add_node(nullptr, tree, "ShaderNodeRGBToBW"_ustr);
      bNodeSocket *bw_in = (bw != nullptr) ? socket_in(*bw, "Color") : nullptr;
      bNodeSocket *bw_out = (bw != nullptr) ? socket_out(*bw, "Val") : nullptr;
      if (bw == nullptr || bw_in == nullptr || bw_out == nullptr) {
        if (bw != nullptr) {
          bke::node_remove_node(nullptr, tree, *bw, true, false);
        }
        return {};
      }
      grid_.place_extra(*bw);
      bke::node_add_link(tree, *map_color.node, *map_color.socket, *bw, *bw_in);
      Vector<bNode *> created;
      created.append(bw);
      const NodeOutput scaled = math_node_add(tree,
                                              grid_,
                                              created,
                                              NODE_MATH_MULTIPLY,
                                              {},
                                              {bw, bw_out},
                                              1.0f / SPECULAR_LEVEL_F0_FULL);
      const NodeOutput low = (scaled.socket != nullptr) ?
                                 math_node_add(tree,
                                               grid_,
                                               created,
                                               NODE_MATH_MAXIMUM,
                                               {},
                                               {scaled.node, scaled.socket},
                                               0.0f) :
                                 NodeOutput{};
      const NodeOutput level = (low.socket != nullptr) ?
                                   math_node_add(tree,
                                                 grid_,
                                                 created,
                                                 NODE_MATH_MINIMUM,
                                                 {},
                                                 {low.node, low.socket},
                                                 1.0f) :
                                   NodeOutput{};
      const NodeOutput converted = grey_combine_add(tree, grid_, created, level);
      if (converted.node == nullptr) {
        return fail(created);
      }
      for (bNode *node : created) {
        r_nodes.append(node);
      }
      return converted;
    }
    case MA_PAINT_LAYER_MAP_ENCODING_CHANNEL:
      return {};
  }
  return {};
}

NodeOutput PaintLayersTreeBuilder::mask_contrast_nodes_add(bNodeTree &tree,
                                                           LayerGroup &group,
                                                           Vector<bNode *> &nodes,
                                                           const NodeOutput coverage,
                                                           const MaterialPaintLayer &item)
{
  bNodeTreeInterfaceSocket **contrast_iface = mask_contrast_inputs_.lookup_ptr(&item);
  bNodeSocket *contrast = (contrast_iface != nullptr) ?
                              this->group_input_socket(group, **contrast_iface) :
                              nullptr;
  if (contrast == nullptr) {
    /* No input means the item lays without a contrast (an item kind the value pass does not
     * describe): the coverage passes through untouched instead of failing the whole mask. */
    return coverage;
  }
  /* `clamp((cov - 0.5) * contrast + 0.5)`, the node form of #BKE_paint_layers_mask_contrast_apply
   * (the group value is the actual multiplier, not the DNA offset):
   * the contrast is a group value, so a slider move never rewires the chain. */
  return contrast_around_half_nodes_add(
      tree, grid_, nodes, coverage, {group.group_input, contrast});
}

NodeOutput PaintLayersTreeBuilder::mask_factor_ensure(bNodeTree &tree,
                                                      LayerGroup &group,
                                                      const MaterialPaintLayer &layer)
{
  if (const NodeOutput *cached = mask_factors_.lookup_ptr(&layer)) {
    return *cached;
  }
  const MaterialPaintLayer *mask = BKE_paint_layers_mask_base(layer);
  bNodeTreeInterfaceSocket **opacity_iface = mask_opacity_inputs_.lookup_ptr(&layer);
  if (mask == nullptr || opacity_iface == nullptr) {
    return {};
  }
  bNodeSocket *opacity = this->group_input_socket(group, **opacity_iface);
  const MaterialPaintLayerChannel *record = paint_layer_channel_find(
      *mask, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  if (opacity == nullptr || record == nullptr) {
    return {};
  }

  /* Every node this function adds, so that a failure part way leaves nothing half built behind. */
  Vector<bNode *> nodes;
  const auto discard = [&]() { this->nodes_discard(tree, nodes); };

  /* The grey of the item and, for a map, its own alpha: the CPU composite reads the mean of the
   * stored RGB and the texel's alpha, so a texel the mask has not been painted on (transparent)
   * leaves the row visible. */
  NodeOutput grey;
  NodeOutput alpha;
  if (record->image != nullptr) {
    bNode *map = this->image_map_node_add(tree, *record->image);
    if (map == nullptr) {
      return {};
    }
    map_node_key_set(*map, *mask, record->channel);
    nodes.append(map);
    grid_.place(*map, layout::Column::Mask, 0);
    const MapRead read = this->map_read_apply(tree, *mask, *map, nodes);
    if (read.color.node == nullptr || read.color.socket == nullptr ||
        read.alpha.node == nullptr || read.alpha.socket == nullptr)
    {
      discard();
      return {};
    }
    grey = this->rgb_mean_nodes_add(tree, read.color, nodes);
    if (grey.node == nullptr) {
      discard();
      return {};
    }
    alpha = this->mapping_clip_alpha(tree, *mask, read.alpha, nodes);
  }
  else {
    bNodeTreeInterfaceSocket **value_iface = mask_value_inputs_.lookup_ptr(&layer);
    bNodeSocket *value = (value_iface != nullptr) ? this->group_input_socket(group, **value_iface) :
                                                    nullptr;
    if (value == nullptr) {
      return {};
    }
    grey = {group.group_input, value};
  }
  if (paint_layer_mask_item_inverted(*mask)) {
    /* `1 - C` on the grey only; the alpha stays what the map says, as on the CPU. */
    grey = math_node_add(tree, grid_, nodes, NODE_MATH_SUBTRACT, {}, grey, 1.0f);
    if (grey.node == nullptr) {
      discard();
      return {};
    }
  }
  grey = this->mask_contrast_nodes_add(tree, group, nodes, grey, *mask);
  if (grey.node == nullptr) {
    discard();
    return {};
  }

  /* `F = mix(1, C, A * opacity)`: the Multiply item over a factor of one. */
  NodeOutput weight = {group.group_input, opacity};
  if (alpha.node != nullptr) {
    weight = this->multiply_nodes_add(tree, alpha, weight);
    if (weight.node == nullptr) {
      discard();
      return {};
    }
  }

  bNode *mix = bke::node_add_static_node(nullptr, tree, SH_NODE_MIX);
  if (mix == nullptr) {
    discard();
    return {};
  }
  nodes.append(mix);
  NodeShaderMix *storage = static_cast<NodeShaderMix *>(mix->storage);
  storage->data_type = SOCK_FLOAT;
  storage->factor_mode = NODE_MIX_MODE_UNIFORM;
  storage->clamp_factor = true;
  storage->clamp_result = false;
  grid_.place(*mix, layout::Column::Mask, 5);
  bNodeSocket *factor_in = socket_in(*mix, "Factor_Float");
  bNodeSocket *a_in = socket_in(*mix, "A_Float");
  bNodeSocket *b_in = socket_in(*mix, "B_Float");
  bNodeSocket *result = socket_out(*mix, "Result_Float");
  if (factor_in == nullptr || a_in == nullptr || b_in == nullptr || result == nullptr ||
      weight.socket == nullptr || grey.socket == nullptr)
  {
    discard();
    return {};
  }
  if (a_in->default_value != nullptr) {
    static_cast<bNodeSocketValueFloat *>(a_in->default_value)->value = 1.0f;
  }
  bke::node_add_link(tree, *weight.node, *weight.socket, *mix, *factor_in);
  bke::node_add_link(tree, *grey.node, *grey.socket, *mix, *b_in);

  /* The corrections over the base, in order, each the item's own blend of what is below with its
   * grey by `A * opacity`: `M = blend(M, C, A * op)`. The blend is the shader's `ramp_blend` on a
   * grey colour, the one call the CPU makes, with the scalar linked into a colour input and read
   * back from the result. One that lays nothing yet has no node, as it has no pixel on the CPU. */
  NodeOutput current = {mix, result};
  int row = 6;
  for (const MaterialPaintLayer &item : layer.mask_stack) {
    if ((item.flag & MA_PAINT_LAYER_MASK_BASE) != 0) {
      continue;
    }
    if (paint_layer_kind_is_anchor_point_marker(item)) {
      /* The mask slice after the items above the marker, the base included: published here, before
       * the next item, and independent of the row's visibility. */
      if (paint_layer_anchor_point_is_read(ma_, item.marker)) {
        this->anchor_point_mask_tap_add(tree, group, item, current);
      }
      continue;
    }
    if (!paint_layer_mask_item_lays(ma_, item)) {
      continue;
    }
    /* A CPU-computed effect is no pointwise filter: the graph cannot express it, so it is laid as the
     * map its bake holds, further down, and lays nothing until that bake stands. */
    if (paint_layer_effect_is_filter(item) && !paint_layer_mask_item_bakes_effect(item)) {
      /* `M = lerp(M, f(M), opacity)`: the filter works on the coverage so far, as a grey. */
      NodeOutput filtered = current;
      if (this->filter_lay(tree, group, item, -1, filtered)) {
        /* The filter's result is the coverage the item leaves; the contrast reshapes it like any
         * item's. */
        filtered = this->mask_contrast_nodes_add(tree, group, nodes, filtered, item);
        if (filtered.node == nullptr) {
          discard();
          return {};
        }
        current = filtered;
      }
      continue;
    }
    if (paint_layer_kind_is_map_coverage(item)) {
      /* `M = M * lerp(1, match, opacity)`: the operator lays its map's match over the coverage so
       * far. A missing map is `match = 0`; the invert flips the match, as on the CPU. */
      bNodeTreeInterfaceSocket **item_opacity_iface = mask_opacity_inputs_.lookup_ptr(&item);
      bNodeSocket *item_opacity = (item_opacity_iface != nullptr) ?
                                      this->group_input_socket(group, **item_opacity_iface) :
                                      nullptr;
      if (item_opacity == nullptr) {
        discard();
        return {};
      }
      NodeOutput match = this->map_coverage_match_add(tree, group, item, nodes);
      if (match.socket == nullptr) {
        discard();
        return {};
      }
      if (paint_layer_mask_item_inverted(item)) {
        match = math_node_add(tree, grid_, nodes, NODE_MATH_SUBTRACT, {}, match, 1.0f);
        if (match.socket == nullptr) {
          discard();
          return {};
        }
      }
      /* The item's own value rides the match (`match *= value`) -- the Gradient's scalar, the one
       * generator a map-coverage item pairs with today; White and Black read one. The input is
       * made for every map-coverage item, so a second generator needs no new plumbing here. */
      bNodeTreeInterfaceSocket **value_iface = mask_value_inputs_.lookup_ptr(&item);
      bNodeSocket *item_value = (value_iface != nullptr) ?
                                    this->group_input_socket(group, **value_iface) :
                                    nullptr;
      if (item_value == nullptr) {
        discard();
        return {};
      }
      match = math_node_add(
          tree, grid_, nodes, NODE_MATH_MULTIPLY, match, {group.group_input, item_value});
      if (match.socket == nullptr) {
        discard();
        return {};
      }
      match = this->mask_contrast_nodes_add(tree, group, nodes, match, item);
      if (match.socket == nullptr) {
        discard();
        return {};
      }
      bNode *fold = mix_float_node_add(tree);
      bNodeSocket *fold_a = (fold != nullptr) ? socket_in(*fold, "A_Float") : nullptr;
      bNodeSocket *fold_b = (fold != nullptr) ? socket_in(*fold, "B_Float") : nullptr;
      bNodeSocket *fold_factor = (fold != nullptr) ? socket_in(*fold, "Factor_Float") : nullptr;
      bNodeSocket *fold_result = (fold != nullptr) ? socket_out(*fold, "Result_Float") : nullptr;
      if (fold_a == nullptr || fold_b == nullptr || fold_factor == nullptr ||
          fold_result == nullptr)
      {
        if (fold != nullptr) {
          bke::node_remove_node(nullptr, tree, *fold, true, false);
        }
        discard();
        return {};
      }
      nodes.append(fold);
      grid_.place_extra(*fold);
      if (fold_a->default_value != nullptr) {
        static_cast<bNodeSocketValueFloat *>(fold_a->default_value)->value = 1.0f;
      }
      bke::node_add_link(tree, *match.node, *match.socket, *fold, *fold_b);
      bke::node_add_link(tree, *group.group_input, *item_opacity, *fold, *fold_factor);
      const NodeOutput product = this->multiply_nodes_add(
          tree, current, {fold, fold_result});
      if (product.node == nullptr) {
        discard();
        return {};
      }
      nodes.append(product.node);
      current = product;
      continue;
    }
    const bool from_source = paint_layer_kind_has_flag(item, PAINT_LAYER_KIND_READS_SOURCE);
    const bool from_anchor = paint_layer_kind_reads_anchor_point(item);
    const bool generates = paint_layer_kind_has_flag(item, PAINT_LAYER_KIND_GENERATES);
    const MaterialPaintLayerChannel *item_record = paint_layer_channel_find(
        item, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
    /* A CPU-computed mask effect with a fresh bake reads the grey the bake holds, the way a painted
     * item reads its map. Without one the item lays nothing: the live graph cannot express the
     * effect, and the bake catches up outside the stroke. */
    Image *item_effect_bake = paint_layer_mask_effect_bake_map(ma_, item);
    if (paint_layer_mask_item_bakes_effect(item) && item_effect_bake == nullptr) {
      /* Pass-through until the bake stands. Falling on to the record or flat-value paths below
       * would lay a grey the effect never computed (zero for a record without a map), blacking the
       * mask out for the whole wait. */
      continue;
    }
    /* The map the item lays: the effect's baked grey, or the painted record's. One read serves
     * both, the item's own mapping over it either way. */
    Image *item_image = item_effect_bake;
    if (item_image == nullptr && item_record != nullptr) {
      item_image = item_record->image;
    }
    bNodeTreeInterfaceSocket **item_opacity_iface = mask_opacity_inputs_.lookup_ptr(&item);
    bNodeSocket *item_opacity = (item_opacity_iface != nullptr) ?
                                    this->group_input_socket(group, **item_opacity_iface) :
                                    nullptr;
    /* A record carries its flat value even with no map (the value path below), so its bare
     * presence counts here; the other four are the emitters that answer for the item. */
    const bool has_map = item_record != nullptr || item_effect_bake != nullptr || from_source ||
                         from_anchor || generates;
    if (!has_map || item_opacity == nullptr) {
      continue;
    }
    NodeOutput item_grey;
    NodeOutput item_alpha;
    if (from_anchor && !paint_layer_mask_item_bakes_effect(item)) {
      /* The slice a mask item reads: a mask point gives its scalar, a content point the coverage of
       * its slice. A baked mask effect that also reads an Anchor Point (a Normal to Mask) does not
       * come here: its grey is the bake's, which the map read below lays, and the anchor branch
       * would lay the raw slice's coverage instead. */
      item_grey = this->anchor_point_mask_item_emit(group, item);
      if (item_grey.socket == nullptr) {
        continue;
      }
    }
    else if (generates) {
      /* The generator's colour as the grey, its alpha as the coverage: the same pair a painted
       * item's map supplies. The item is read in Base Color because its grey is one scalar, and
       * the Gradient -- the one generator today -- lays the ramp's alpha as that coverage.
       * A mesh-map generator without its bake lays nothing: a quiet pass, so the mask keeps its
       * other items and the CPU describe leaves the item out the same way. An empty emission past
       * this check is a build failure of a laying item, not a missing bake. */
      if (!paint_layer_generator_lays(ma_, item)) {
        continue;
      }
      const RowEmitContext emit_context{tree, group, item, PAINT_MATERIAL_CHANNEL_BASE_COLOR};
      const KindEmitResult emitted = this->generator_source_emit(emit_context);
      if (emitted.color.socket == nullptr || emitted.content_alpha.socket == nullptr) {
        discard();
        return {};
      }
      item_grey = this->rgb_mean_nodes_add(tree, emitted.color, nodes);
      if (item_grey.node == nullptr) {
        discard();
        return {};
      }
      item_alpha = emitted.content_alpha;
    }
    else if (from_source) {
      /* A mask correction that reads a material: the mean of the source's Base Color, read as a
       * painted item's map is, and the colour's own alpha. The source's transparency, a plain
       * value, weighs the item as well. */
      const RowEmitContext emit_context{tree,
                                        group,
                                        item,
                                        paint_layer_mask_source_channel(item),
                                        /*folder=*/false,
                                        /*adjustment=*/false,
                                        /*empty_base=*/false,
                                        /*track_alpha=*/false,
                                        /*record=*/nullptr,
                                        /*below=*/nullptr,
                                        /*below_alpha=*/nullptr,
                                        /*folder_color=*/nullptr,
                                        /*folder_alpha=*/nullptr,
                                        /*baked_color=*/nullptr};
      const KindEmitResult emitted = this->material_source_emit(emit_context);
      if (emitted.color.socket == nullptr || emitted.content_alpha.socket == nullptr) {
        discard();
        return {};
      }
      item_grey = this->rgb_mean_nodes_add(tree, emitted.color, nodes);
      item_alpha = emitted.content_alpha;
      if (item_grey.node == nullptr) {
        discard();
        return {};
      }
      if (emitted.coverage.socket != nullptr) {
        item_alpha = this->multiply_nodes_add(tree, item_alpha, emitted.coverage);
        if (item_alpha.node == nullptr) {
          discard();
          return {};
        }
        nodes.append(item_alpha.node);
      }
    }
    else if (item_image != nullptr) {
      /* A baked effect grey is already canvas grey in the channel's encoding; a painted record's
       * map reads the same: like a painted item's map, the item's own mapping over it. */
      bNode *item_map = this->image_map_node_add(tree, *item_image);
      if (item_map == nullptr) {
        discard();
        return {};
      }
      /* An effect item reads the grey its bake holds and owns no record: the mask's channel is
       * Base Color, the one its bake is written in. */
      map_node_key_set(*item_map,
                       item,
                       item_record != nullptr ? int(item_record->channel) :
                                                int(PAINT_MATERIAL_CHANNEL_BASE_COLOR));
      nodes.append(item_map);
      grid_.place(*item_map, layout::Column::Mask, row++);
      const MapRead item_read = this->map_read_apply(tree, item, *item_map, nodes);
      if (item_read.color.node == nullptr || item_read.color.socket == nullptr ||
          item_read.alpha.node == nullptr || item_read.alpha.socket == nullptr)
      {
        discard();
        return {};
      }
      if (item_effect_bake != nullptr && item_effect_bake->source == IMA_SRC_TILED &&
          !item_read.mapped)
      {
        /* A grey baked per object is one tiled image, read like a row's per-object bake: the
         * object's Attribute index moves the UV into its own tile. An item whose own mapping moved
         * the read point keeps that mapping's vector. */
        const NodeOutput tile_uv = this->bake_tile_uv_add(tree, nodes);
        bNodeSocket *map_vector = socket_in(*item_map, "Vector");
        if (tile_uv.node == nullptr || tile_uv.socket == nullptr || map_vector == nullptr) {
          discard();
          return {};
        }
        bke::node_add_link(tree, *tile_uv.node, *tile_uv.socket, *item_map, *map_vector);
      }
      item_grey = this->rgb_mean_nodes_add(tree, item_read.color, nodes);
      if (item_grey.node == nullptr) {
        discard();
        return {};
      }
      item_alpha = this->mapping_clip_alpha(tree, item, item_read.alpha, nodes);
    }
    else {
      bNodeTreeInterfaceSocket **item_value_iface = mask_value_inputs_.lookup_ptr(&item);
      bNodeSocket *item_value = (item_value_iface != nullptr) ?
                                    this->group_input_socket(group, **item_value_iface) :
                                    nullptr;
      if (item_value == nullptr) {
        continue;
      }
      item_grey = {group.group_input, item_value};
    }
    if (paint_layer_mask_item_inverted(item)) {
      /* `1 - C` on the grey only, as the CPU reads it: the alpha stays what the map says. */
      item_grey = math_node_add(tree, grid_, nodes, NODE_MATH_SUBTRACT, {}, item_grey, 1.0f);
      if (item_grey.node == nullptr) {
        discard();
        return {};
      }
    }
    item_grey = this->mask_contrast_nodes_add(tree, group, nodes, item_grey, item);
    if (item_grey.node == nullptr) {
      discard();
      return {};
    }
    NodeOutput item_weight = {group.group_input, item_opacity};
    if (item_alpha.node != nullptr) {
      item_weight = this->multiply_nodes_add(tree, item_alpha, item_weight);
      if (item_weight.node == nullptr) {
        discard();
        return {};
      }
    }
    /* A mask item is blended by a plain Mix node, which has no form for the modes past its range.
     * The enum keeps those out of a mask's choices; this is what a file or a script that carries
     * one anyway reads as. */
    const int item_ramp = BKE_paint_layers_blend_to_ramp(eMaterialPaintLayerBlend(item.blend));
    bNode *blend = mix_node_add(
        tree, paint_blend_code_is_extended(item_ramp) ? MA_RAMP_BLEND : item_ramp, 0.0f, 0.0f);
    if (blend == nullptr) {
      discard();
      return {};
    }
    char mask_marker[UUID_STRING_SIZE];
    BLI_uuid_format(mask_marker, item.marker);
    char blend_key[128];
    SNPRINTF(blend_key, "M:%s", mask_marker);
    prop_string_set(blend->system_properties, BLEND_NODE_KEY_PROP, blend_key);
    nodes.append(blend);
    grid_.place(*blend, layout::Column::Mask, row++);
    bNodeSocket *blend_a = socket_in(*blend, "A_Color");
    bNodeSocket *blend_b = socket_in(*blend, "B_Color");
    bNodeSocket *blend_factor = socket_in(*blend, "Factor_Float");
    bNodeSocket *blend_result = socket_out(*blend, "Result_Color");
    if (blend_a == nullptr || blend_b == nullptr || blend_factor == nullptr ||
        blend_result == nullptr || item_weight.socket == nullptr || item_grey.socket == nullptr)
    {
      discard();
      return {};
    }
    bke::node_add_link(tree, *current.node, *current.socket, *blend, *blend_a);
    bke::node_add_link(tree, *item_grey.node, *item_grey.socket, *blend, *blend_b);
    bke::node_add_link(tree, *item_weight.node, *item_weight.socket, *blend, *blend_factor);
    current = {blend, blend_result};
  }

  /* The base's switch carries the whole stack, the corrections included: its own 0/1 input folds
   * the chain's result over a factor of one, so a switched-off mask hides nothing anywhere. It is
   * not the opacity input: that one only weighs the base, and the CPU gates on the switch alone.
   * The shape stays the same whatever the value, which is what lets the switch be a value edit and
   * come back at once; the corrections keep their own switches and nodes, only the result is
   * gated. A tap stays live through it: the taps above read the chain mid-way, before this node. */
  bNodeTreeInterfaceSocket **enabled_iface = mask_enabled_inputs_.lookup_ptr(&layer);
  bNodeSocket *enabled = (enabled_iface != nullptr) ?
                             this->group_input_socket(group, **enabled_iface) :
                             nullptr;
  bNode *gate = (enabled != nullptr) ? mix_float_node_add(tree) : nullptr;
  if (gate == nullptr) {
    discard();
    return {};
  }
  nodes.append(gate);
  grid_.place(*gate, layout::Column::Mask, row);
  bNodeSocket *gate_a = socket_in(*gate, "A_Float");
  bNodeSocket *gate_b = socket_in(*gate, "B_Float");
  bNodeSocket *gate_factor = socket_in(*gate, "Factor_Float");
  bNodeSocket *gate_result = socket_out(*gate, "Result_Float");
  if (gate_a == nullptr || gate_b == nullptr || gate_factor == nullptr || gate_result == nullptr ||
      current.socket == nullptr)
  {
    discard();
    return {};
  }
  if (gate_a->default_value != nullptr) {
    static_cast<bNodeSocketValueFloat *>(gate_a->default_value)->value = 1.0f;
  }
  bke::node_add_link(tree, *group.group_input, *enabled, *gate, *gate_factor);
  bke::node_add_link(tree, *current.node, *current.socket, *gate, *gate_b);
  current = {gate, gate_result};

  layout::frame_add(tree, "Mask", nodes);

  /* The mask's coverage: the base item's own alpha, weighted by its opacity. A flat mask value
   * covers fully; a map's holes are what the Mask pass shows as "no data". */
  mask_coverages_.add(&layer, weight);
  mask_factors_.add(&layer, current);
  return current;
}

void PaintLayersTreeBuilder::mask_output_ensure(LayerGroup &group, const MaterialPaintLayer &layer)
{
  if (mask_outputs_.contains(&layer)) {
    return;
  }
  mask_outputs_.add(&layer);
  NodeOutput mask = this->mask_factor_ensure(*group.tree, group, layer);
  if (mask.node == nullptr || mask.socket == nullptr || group.group_output == nullptr) {
    return;
  }
  bNodeTreeInterfaceSocket *iface = layer_group_add_socket(
      group, "Mask", "NodeSocketColor", NODE_INTERFACE_SOCKET_OUTPUT);
  if (iface == nullptr || iface->identifier == nullptr) {
    return;
  }
  bNodeSocket *out = bke::node_find_socket(
      *group.group_output, SOCK_IN, UString::from_ptr_noinline(iface->identifier));
  if (out == nullptr) {
    return;
  }

  bNode *combine = bke::node_add_static_node(nullptr, *group.tree, SH_NODE_COMBINE_COLOR);
  if (combine == nullptr) {
    return;
  }
  combine->location[0] = group.group_output->location[0] - 200.0f;
  combine->location[1] = group.group_output->location[1];
  bNodeSocket *red = socket_in(*combine, "Red");
  bNodeSocket *green = socket_in(*combine, "Green");
  bNodeSocket *blue = socket_in(*combine, "Blue");
  bNodeSocket *color = socket_out(*combine, "Color");
  if (red == nullptr || green == nullptr || blue == nullptr || color == nullptr) {
    bke::node_remove_node(nullptr, *group.tree, *combine, true, false);
    return;
  }

  /* A mask whose corrections were laid ends on a colour socket, a plain one on a float. Both are
   * grayscale; the red of the former is the value every component gets. */
  NodeOutput grey = mask;
  if (mask.socket->type != SOCK_FLOAT) {
    bNode *separate = bke::node_add_static_node(nullptr, *group.tree, SH_NODE_SEPARATE_COLOR);
    bNodeSocket *separate_color = (separate != nullptr) ? socket_in(*separate, "Color") : nullptr;
    bNodeSocket *separate_red = (separate != nullptr) ? socket_out(*separate, "Red") : nullptr;
    if (separate == nullptr || separate_color == nullptr || separate_red == nullptr) {
      if (separate != nullptr) {
        bke::node_remove_node(nullptr, *group.tree, *separate, true, false);
      }
      bke::node_remove_node(nullptr, *group.tree, *combine, true, false);
      return;
    }
    separate->location[0] = combine->location[0] - 160.0f;
    separate->location[1] = combine->location[1];
    bke::node_add_link(*group.tree, *mask.node, *mask.socket, *separate, *separate_color);
    grey = {separate, separate_red};
  }

  bke::node_add_link(*group.tree, *grey.node, *grey.socket, *combine, *red);
  bke::node_add_link(*group.tree, *grey.node, *grey.socket, *combine, *green);
  bke::node_add_link(*group.tree, *grey.node, *grey.socket, *combine, *blue);
  bke::node_add_link(*group.tree, *combine, *color, *group.group_output, *out);

  /* The mask's coverage, beside its grey: the base item's alpha (or one for a flat mask value).
   * The Mask pass reads it for the transparency checker. */
  if (const NodeOutput *coverage = mask_coverages_.lookup_ptr(&layer)) {
    bNodeTreeInterfaceSocket *coverage_iface = layer_group_add_socket(
        group, "Mask Coverage", "NodeSocketFloat", NODE_INTERFACE_SOCKET_OUTPUT);
    bNodeSocket *coverage_out =
        (coverage_iface != nullptr && coverage_iface->identifier != nullptr) ?
            bke::node_find_socket(*group.group_output,
                                  SOCK_IN,
                                  UString::from_ptr_noinline(coverage_iface->identifier)) :
            nullptr;
    if (coverage_out != nullptr && coverage->node != nullptr && coverage->socket != nullptr) {
      bke::node_add_link(
          *group.tree, *coverage->node, *coverage->socket, *group.group_output, *coverage_out);
    }
  }
}

/** A Math node of \a operation over \a a and the constant \a b; null when it cannot be made. */
bNode *math_constant_node_add(bNodeTree &tree,
                              layout::LayoutGrid &grid,
                              Vector<bNode *> &r_nodes,
                              const int operation,
                              const NodeOutput a,
                              const float b)
{
  bNode *node = bke::node_add_static_node(nullptr, tree, SH_NODE_MATH);
  if (node == nullptr) {
    return nullptr;
  }
  bNodeSocket *a_in = socket_in(*node, "Value");
  bNodeSocket *b_in = socket_in(*node, "Value_001");
  if (a_in == nullptr || b_in == nullptr || a.socket == nullptr || b_in->default_value == nullptr) {
    bke::node_remove_node(nullptr, tree, *node, true, false);
    return nullptr;
  }
  node->custom1 = operation;
  grid.place_extra(*node);
  bke::node_add_link(tree, *a.node, *a.socket, *node, *a_in);
  static_cast<bNodeSocketValueFloat *>(b_in->default_value)->value = b;
  r_nodes.append(node);
  return node;
}

NodeOutput contrast_around_half_nodes_add(bNodeTree &tree,
                                          layout::LayoutGrid &grid,
                                          Vector<bNode *> &r_nodes,
                                          const NodeOutput value,
                                          const NodeOutput contrast)
{
  /* Math over \a a and the constant \a b, as a #NodeOutput. */
  const auto with_constant = [&](const int operation, const NodeOutput a, const float b) {
    bNode *node = math_constant_node_add(tree, grid, r_nodes, operation, a, b);
    return (node != nullptr) ? NodeOutput{node, socket_out(*node, "Value")} : NodeOutput{};
  };
  const NodeOutput centered = with_constant(NODE_MATH_SUBTRACT, value, 0.5f);
  if (centered.node == nullptr) {
    return {};
  }
  const NodeOutput scaled = math_node_add(
      tree, grid, r_nodes, NODE_MATH_MULTIPLY, centered, contrast, 0.0f);
  if (scaled.node == nullptr) {
    return {};
  }
  const NodeOutput shifted = with_constant(NODE_MATH_ADD, scaled, 0.5f);
  if (shifted.node == nullptr) {
    return {};
  }
  const NodeOutput low = with_constant(NODE_MATH_MAXIMUM, shifted, 0.0f);
  if (low.node == nullptr) {
    return {};
  }
  return with_constant(NODE_MATH_MINIMUM, low, 1.0f);
}

/** A Value node holding \a value; the null output when it cannot be made. */
NodeOutput value_node_add(bNodeTree &tree,
                          layout::LayoutGrid &grid,
                          Vector<bNode *> &r_nodes,
                          const float value)
{
  bNode *node = bke::node_add_static_node(nullptr, tree, SH_NODE_VALUE);
  bNodeSocket *out = (node != nullptr) ? socket_out(*node, "Value") : nullptr;
  if (out == nullptr || out->default_value == nullptr) {
    if (node != nullptr) {
      bke::node_remove_node(nullptr, tree, *node, true, false);
    }
    return {};
  }
  static_cast<bNodeSocketValueFloat *>(out->default_value)->value = value;
  grid.place_extra(*node);
  r_nodes.append(node);
  return {node, out};
}

/**
 * A Separate XYZ node over the vector \a vector. \a r_xyz receives its three outputs; false, with
 * nothing left in the tree, when the node cannot be made.
 */
bool separate_xyz_node_add(bNodeTree &tree,
                           layout::LayoutGrid &grid,
                           Vector<bNode *> &r_nodes,
                           const NodeOutput vector,
                           NodeOutput r_xyz[3])
{
  bNode *node = bke::node_add_static_node(nullptr, tree, SH_NODE_SEPXYZ);
  if (node == nullptr) {
    return false;
  }
  bNodeSocket *vector_in = socket_in(*node, "Vector");
  bNodeSocket *outs[3] = {socket_out(*node, "X"), socket_out(*node, "Y"), socket_out(*node, "Z")};
  if (vector_in == nullptr || outs[0] == nullptr || outs[1] == nullptr || outs[2] == nullptr ||
      vector.socket == nullptr)
  {
    bke::node_remove_node(nullptr, tree, *node, true, false);
    return false;
  }
  grid.place_extra(*node);
  r_nodes.append(node);
  bke::node_add_link(tree, *vector.node, *vector.socket, *node, *vector_in);
  for (const int i : IndexRange(3)) {
    r_xyz[i] = {node, outs[i]};
  }
  return true;
}

/**
 * A Combine XYZ node over the three scalars \a xyz: each links its own component, so the colour the
 * scalar Math nodes built per channel comes back a vector. Empty, with nothing left in the tree,
 * when the node cannot be made.
 */
NodeOutput combine_xyz_node_add(bNodeTree &tree,
                                layout::LayoutGrid &grid,
                                Vector<bNode *> &r_nodes,
                                const NodeOutput xyz[3])
{
  bNode *node = bke::node_add_static_node(nullptr, tree, SH_NODE_COMBXYZ);
  bNodeSocket *ins[3] = {(node != nullptr) ? socket_in(*node, "X") : nullptr,
                         (node != nullptr) ? socket_in(*node, "Y") : nullptr,
                         (node != nullptr) ? socket_in(*node, "Z") : nullptr};
  bNodeSocket *out = (node != nullptr) ? socket_out(*node, "Vector") : nullptr;
  if (node == nullptr || ins[0] == nullptr || ins[1] == nullptr || ins[2] == nullptr ||
      out == nullptr || xyz[0].socket == nullptr || xyz[1].socket == nullptr ||
      xyz[2].socket == nullptr)
  {
    if (node != nullptr) {
      bke::node_remove_node(nullptr, tree, *node, true, false);
    }
    return {};
  }
  grid.place_extra(*node);
  r_nodes.append(node);
  for (const int i : IndexRange(3)) {
    bke::node_add_link(tree, *xyz[i].node, *xyz[i].socket, *node, *ins[i]);
  }
  return {node, out};
}

NodeOutput grey_combine_add(bNodeTree &tree,
                            layout::LayoutGrid &grid,
                            Vector<bNode *> &r_nodes,
                            NodeOutput grey)
{
  bNode *combine = bke::node_add_node(nullptr, tree, "ShaderNodeCombineColor"_ustr);
  bNodeSocket *red = (combine != nullptr) ? socket_in(*combine, "Red") : nullptr;
  bNodeSocket *green = (combine != nullptr) ? socket_in(*combine, "Green") : nullptr;
  bNodeSocket *blue = (combine != nullptr) ? socket_in(*combine, "Blue") : nullptr;
  bNodeSocket *color_out = (combine != nullptr) ? socket_out(*combine, "Color") : nullptr;
  if (combine == nullptr || red == nullptr || green == nullptr || blue == nullptr ||
      color_out == nullptr || grey.socket == nullptr)
  {
    if (combine != nullptr) {
      bke::node_remove_node(nullptr, tree, *combine, true, false);
    }
    return {};
  }
  grid.place_extra(*combine);
  r_nodes.append(combine);
  bke::node_add_link(tree, *grey.node, *grey.socket, *combine, *red);
  bke::node_add_link(tree, *grey.node, *grey.socket, *combine, *green);
  bke::node_add_link(tree, *grey.node, *grey.socket, *combine, *blue);
  return {combine, color_out};
}

/**
 * A Vector Math node of \a operation whose first input is \a a and, when \a b carries a socket, its
 * second is \a b; null when it cannot be made.
 */
bNode *vector_math_node_add(bNodeTree &tree,
                            layout::LayoutGrid &grid,
                            Vector<bNode *> &r_nodes,
                            const int operation,
                            const NodeOutput a,
                            const NodeOutput b)
{
  bNode *node = bke::node_add_node(nullptr, tree, "ShaderNodeVectorMath"_ustr);
  bNodeSocket *a_in = (node != nullptr) ? socket_in(*node, "Vector") : nullptr;
  bNodeSocket *b_in = (node != nullptr) ? socket_in(*node, "Vector_001") : nullptr;
  if (node == nullptr || a_in == nullptr || b_in == nullptr || a.socket == nullptr) {
    if (node != nullptr) {
      bke::node_remove_node(nullptr, tree, *node, true, false);
    }
    return nullptr;
  }
  node->custom1 = operation;
  grid.place_extra(*node);
  bke::node_add_link(tree, *a.node, *a.socket, *node, *a_in);
  if (b.socket != nullptr) {
    bke::node_add_link(tree, *b.node, *b.socket, *node, *b_in);
  }
  r_nodes.append(node);
  return node;
}

/** The island scalar of a UV Island map: its red channel, clamped to 0..1 as the CPU reads it. */
static NodeOutput uv_island_match_add(bNodeTree &tree,
                                      layout::LayoutGrid &grid,
                                      Vector<bNode *> &r_nodes,
                                      const NodeOutput map_color)
{
  NodeOutput xyz[3];
  if (!separate_xyz_node_add(tree, grid, r_nodes, map_color, xyz)) {
    return {};
  }
  /* A byte data map is already within range, this only guards a float one. */
  bNode *lower = math_constant_node_add(tree, grid, r_nodes, NODE_MATH_MAXIMUM, xyz[0], 0.0f);
  if (lower == nullptr) {
    return {};
  }
  bNode *upper = math_constant_node_add(
      tree, grid, r_nodes, NODE_MATH_MINIMUM, {lower, socket_out(*lower, "Value")}, 1.0f);
  return (upper != nullptr) ? NodeOutput{upper, socket_out(*upper, "Value")} : NodeOutput{};
}

/** The max-channel distance `max(|a.r-b.r|, |a.g-b.g|, |a.b-b.b|)` of two colours, as the CPU. */
static NodeOutput color_distance_add(bNodeTree &tree,
                                     layout::LayoutGrid &grid,
                                     Vector<bNode *> &r_nodes,
                                     const NodeOutput a,
                                     const NodeOutput b)
{
  bNode *diff = vector_math_node_add(tree, grid, r_nodes, NODE_VECTOR_MATH_SUBTRACT, a, b);
  bNodeSocket *diff_out = (diff != nullptr) ? socket_out(*diff, "Vector") : nullptr;
  if (diff_out == nullptr) {
    return {};
  }
  bNode *abs_node = vector_math_node_add(
      tree, grid, r_nodes, NODE_VECTOR_MATH_ABSOLUTE, {diff, diff_out}, {});
  bNodeSocket *abs_out = (abs_node != nullptr) ? socket_out(*abs_node, "Vector") : nullptr;
  if (abs_out == nullptr) {
    return {};
  }
  NodeOutput xyz[3];
  if (!separate_xyz_node_add(tree, grid, r_nodes, {abs_node, abs_out}, xyz)) {
    return {};
  }
  const NodeOutput dist_xy = math_node_add(tree, grid, r_nodes, NODE_MATH_MAXIMUM, xyz[0], xyz[1]);
  if (dist_xy.socket == nullptr) {
    return {};
  }
  return math_node_add(tree, grid, r_nodes, NODE_MATH_MAXIMUM, dist_xy, xyz[2]);
}

/**
 * `1 - smoothstep(tolerance, falloff_end, dist)`: one inside the tolerance and zero past the falloff,
 * which is the CPU's match. Map Range does the ramp, with its output flipped.
 */
static NodeOutput falloff_match_add(bNodeTree &tree,
                                    layout::LayoutGrid &grid,
                                    Vector<bNode *> &r_nodes,
                                    const NodeOutput dist,
                                    const NodeOutput tolerance,
                                    const NodeOutput falloff_end)
{
  bNode *range = bke::node_add_static_node(nullptr, tree, SH_NODE_MAP_RANGE);
  bNodeSocket *value = (range != nullptr) ? socket_in(*range, "Value") : nullptr;
  bNodeSocket *from_min = (range != nullptr) ? socket_in(*range, "From Min") : nullptr;
  bNodeSocket *from_max = (range != nullptr) ? socket_in(*range, "From Max") : nullptr;
  bNodeSocket *to_min = (range != nullptr) ? socket_in(*range, "To Min") : nullptr;
  bNodeSocket *to_max = (range != nullptr) ? socket_in(*range, "To Max") : nullptr;
  bNodeSocket *result = (range != nullptr) ? socket_out(*range, "Result") : nullptr;
  if (value == nullptr || from_min == nullptr || from_max == nullptr || to_min == nullptr ||
      to_max == nullptr || result == nullptr || to_min->default_value == nullptr ||
      to_max->default_value == nullptr)
  {
    if (range != nullptr) {
      bke::node_remove_node(nullptr, tree, *range, true, false);
    }
    return {};
  }
  if (NodeMapRange *storage = static_cast<NodeMapRange *>(range->storage)) {
    storage->data_type = CD_PROP_FLOAT;
    storage->interpolation_type = NODE_MAP_RANGE_SMOOTHSTEP;
    storage->clamp = 1;
  }
  grid.place_extra(*range);
  r_nodes.append(range);
  bke::node_add_link(tree, *dist.node, *dist.socket, *range, *value);
  bke::node_add_link(tree, *tolerance.node, *tolerance.socket, *range, *from_min);
  bke::node_add_link(tree, *falloff_end.node, *falloff_end.socket, *range, *from_max);
  static_cast<bNodeSocketValueFloat *>(to_min->default_value)->value = 1.0f;
  static_cast<bNodeSocketValueFloat *>(to_max->default_value)->value = 0.0f;
  return {range, result};
}

NodeOutput PaintLayersTreeBuilder::map_coverage_match_add(bNodeTree &tree,
                                                          LayerGroup &group,
                                                          const MaterialPaintLayer &item,
                                                          Vector<bNode *> &r_nodes)
{
  /* A constant zero is `match = 0` for a missing map or an empty colour list: the operator still
   * takes part and restricts everything, exactly as the CPU reads it. */
  if (!paint_layer_map_coverage_has_map(item)) {
    return value_node_add(tree, grid_, r_nodes, 0.0f);
  }
  const MaterialPaintLayerChannel *record = paint_layer_map_coverage_record(item);

  bNode *map = this->image_map_node_add(tree, *record->image);
  if (map == nullptr) {
    return {};
  }
  map_node_key_set(*map, item, record->channel);
  r_nodes.append(map);
  grid_.place_extra(*map);
  this->mapping_apply(tree, item, *map, r_nodes);
  /* The ID map is a lookup, not a gradient: nearest texel, so a texel matches only its own colour,
   * as the picker and the CPU read it. */
  if (NodeTexImage *storage = static_cast<NodeTexImage *>(map->storage)) {
    storage->interpolation = SHD_INTERP_CLOSEST;
  }
  bNodeSocket *map_color_socket = socket_out(*map, "Color");
  if (map_color_socket == nullptr) {
    return {};
  }
  const NodeOutput map_color = {map, map_color_socket};

  if (item.kind_subtype == MA_PAINT_LAYER_FILTER_UV_ISLAND) {
    return uv_island_match_add(tree, grid_, r_nodes, map_color);
  }

  /* Color ID: Simple reads the item's shared tolerance and softness; Advanced gives every colour
   * its own tolerance and a hard edge. */
  const bool advanced = paint_layer_mask_item_color_id_advanced(item);
  const auto param_input = [&](const int index) -> bNodeSocket * {
    Vector<bNodeTreeInterfaceSocket *> *params = effect_param_inputs_.lookup_ptr(&item);
    if (params == nullptr || index >= params->size() || (*params)[index] == nullptr) {
      return nullptr;
    }
    return this->group_input_socket(group, *(*params)[index]);
  };
  NodeOutput tol;
  NodeOutput falloff_end;
  if (!advanced) {
    bNodeSocket *tol_socket = param_input(PAINT_LAYER_COVERAGE_TOLERANCE);
    bNodeSocket *soft_socket = param_input(PAINT_LAYER_COVERAGE_SOFTNESS);
    if (tol_socket == nullptr || soft_socket == nullptr) {
      return {};
    }
    tol = {group.group_input, tol_socket};
    const NodeOutput soft = {group.group_input, soft_socket};
    /* A zero softness is a hard edge on the CPU; Map Range divides by the range, so floor it to a
     * step far below one byte, which keeps the two edges apart without changing a byte result. */
    bNode *soft_floor = math_constant_node_add(
        tree, grid_, r_nodes, NODE_MATH_MAXIMUM, soft, 1.0f / 65536.0f);
    if (soft_floor == nullptr) {
      return {};
    }
    falloff_end = math_node_add(
        tree, grid_, r_nodes, NODE_MATH_ADD, tol, {soft_floor, socket_out(*soft_floor, "Value")});
    if (falloff_end.socket == nullptr) {
      return {};
    }
  }

  Vector<IdColorInputs> *inputs = id_color_inputs_.lookup_ptr(&item);
  NodeOutput match;
  for (const IdColorInputs &entry : (inputs != nullptr) ? inputs->as_span() : Span<IdColorInputs>()) {
    bNodeSocket *color_socket = (entry.color != nullptr) ?
                                    this->group_input_socket(group, *entry.color) :
                                    nullptr;
    bNodeSocket *enabled_socket = (entry.enabled != nullptr) ?
                                      this->group_input_socket(group, *entry.enabled) :
                                      nullptr;
    if (color_socket == nullptr || enabled_socket == nullptr) {
      return {};
    }
    NodeOutput entry_tol = tol;
    NodeOutput entry_falloff_end = falloff_end;
    if (advanced) {
      bNodeSocket *entry_tol_socket = (entry.tolerance != nullptr) ?
                                          this->group_input_socket(group, *entry.tolerance) :
                                          nullptr;
      if (entry_tol_socket == nullptr) {
        return {};
      }
      entry_tol = {group.group_input, entry_tol_socket};
      /* A hard edge: Map Range needs two distinct ends, so add a step far below one byte. */
      bNode *end = math_constant_node_add(
          tree, grid_, r_nodes, NODE_MATH_ADD, entry_tol, 1.0f / 65536.0f);
      if (end == nullptr) {
        return {};
      }
      entry_falloff_end = {end, socket_out(*end, "Value")};
    }
    const NodeOutput dist = color_distance_add(
        tree, grid_, r_nodes, map_color, {group.group_input, color_socket});
    if (dist.socket == nullptr) {
      return {};
    }
    const NodeOutput entry_match = falloff_match_add(
        tree, grid_, r_nodes, dist, entry_tol, entry_falloff_end);
    if (entry_match.socket == nullptr) {
      return {};
    }
    /* A disabled colour contributes nothing, so it neither matches nor lifts the maximum. */
    const NodeOutput gate = this->multiply_nodes_add(
        tree, entry_match, {group.group_input, enabled_socket});
    if (gate.node == nullptr) {
      return {};
    }
    r_nodes.append(gate.node);
    match = (match.socket == nullptr) ?
                gate :
                math_node_add(tree, grid_, r_nodes, NODE_MATH_MAXIMUM, match, gate);
    if (match.socket == nullptr) {
      return {};
    }
  }
  return (match.socket != nullptr) ? match : value_node_add(tree, grid_, r_nodes, 0.0f);
}

NodeOutput PaintLayersTreeBuilder::object_mask_visible_ensure(bNodeTree &tree,
                                                              const MaterialPaintLayer &layer)
{
  if ((layer.object_mask_flag & MA_PAINT_LAYER_OBJECT_MASK_ACTIVE) == 0) {
    return {};
  }
  if (const NodeOutput *cached = object_mask_visible_.lookup_ptr(&layer)) {
    return *cached;
  }

  /* Every node this function adds, so that a failure part way leaves nothing half built behind. */
  Vector<bNode *> nodes;
  const auto discard = [&]() {
    this->nodes_discard(tree, nodes);
    return NodeOutput{};
  };
  /* Math over \a a and the constant \a b, as a #NodeOutput. */
  const auto with_constant = [&](const int operation, const NodeOutput a, const float b) {
    bNode *node = math_constant_node_add(tree, grid_, nodes, operation, a, b);
    return (node != nullptr) ? NodeOutput{node, socket_out(*node, "Value")} : NodeOutput{};
  };

  /* A missing record reads 0 ("nothing hidden"), which is why records store exclusions. The record
   * is resolved per object by the Attribute node, so one tree serves every object using the
   * material. */
  bNode *attribute = bke::node_add_static_node(nullptr, tree, SH_NODE_ATTRIBUTE);
  if (attribute == nullptr) {
    return discard();
  }
  nodes.append(attribute);
  grid_.place_extra(*attribute);
  NodeShaderAttribute *attribute_data = static_cast<NodeShaderAttribute *>(attribute->storage);
  attribute_data->type = SHD_ATTRIBUTE_OBJECT;
  STRNCPY(attribute_data->name,
          BKE_paint_layer_object_mask_attribute_path(ma_, layer).c_str());
  NodeOutput excluded = {attribute, socket_out(*attribute, "Fac")};
  if (excluded.socket == nullptr) {
    return discard();
  }

  if (layer.object_mask_type == MA_PAINT_LAYER_OBJECT_MASK_UV_TILES) {
    /* UDIM standard: 10 columns per row; the mask covers FIRST..FIRST+NUM-1. The UV is the one the
     * layer's maps read, before any row mapping, because tiles are a property of the mesh. */
    constexpr float udim_columns = float(bke::PAINT_LAYER_OBJECT_MASK_UDIM_COLUMNS);
    constexpr float tile_last_exclusive = float(bke::PAINT_LAYER_OBJECT_MASK_TILE_NUM) - 0.5f;
    bNode *coord = this->uv_coordinate_ensure(tree);
    bNodeSocket *uv = (coord != nullptr) ? socket_out(*coord, "UV") : nullptr;
    bNode *separate = bke::node_add_static_node(nullptr, tree, SH_NODE_SEPXYZ);
    if (uv == nullptr || separate == nullptr) {
      return discard();
    }
    nodes.append(separate);
    grid_.place_extra(*separate);
    bke::node_add_link(tree, *coord, *uv, *separate, *socket_in(*separate, "Vector"));

    const NodeOutput column = with_constant(
        NODE_MATH_FLOOR, {separate, socket_out(*separate, "X")}, 0.0f);
    const NodeOutput row = with_constant(
        NODE_MATH_FLOOR, {separate, socket_out(*separate, "Y")}, 0.0f);
    const NodeOutput row_start = with_constant(NODE_MATH_MULTIPLY, row, udim_columns);
    const NodeOutput index = math_node_add(
        tree, grid_, nodes, NODE_MATH_ADD, column, row_start, 0.0f);
    /* The bit is `floor(bits / 2^index) mod 2`, exact for 24 bits in a float. */
    const NodeOutput power = math_node_add(
        tree, grid_, nodes, NODE_MATH_POWER, {}, index, 2.0f);
    const NodeOutput shifted = math_node_add(
        tree, grid_, nodes, NODE_MATH_DIVIDE, excluded, power, 0.0f);
    const NodeOutput floored = with_constant(NODE_MATH_FLOOR, shifted, 0.0f);
    const NodeOutput bit = with_constant(NODE_MATH_FLOORED_MODULO, floored, 2.0f);
    /* Tiles outside FIRST..FIRST+NUM-1 are never hidden: the column is 0..9 and the index
     * 0..NUM-1. */
    const NodeOutput column_below = with_constant(NODE_MATH_LESS_THAN, column, udim_columns);
    const NodeOutput column_above = with_constant(NODE_MATH_GREATER_THAN, column, -0.5f);
    const NodeOutput index_below = with_constant(
        NODE_MATH_LESS_THAN, index, tile_last_exclusive);
    const NodeOutput index_above = with_constant(NODE_MATH_GREATER_THAN, index, -0.5f);
    const NodeOutput column_ok = math_node_add(
        tree, grid_, nodes, NODE_MATH_MULTIPLY, column_below, column_above, 0.0f);
    const NodeOutput index_ok = math_node_add(
        tree, grid_, nodes, NODE_MATH_MULTIPLY, index_below, index_above, 0.0f);
    const NodeOutput in_range = math_node_add(
        tree, grid_, nodes, NODE_MATH_MULTIPLY, column_ok, index_ok, 0.0f);
    excluded = math_node_add(tree, grid_, nodes, NODE_MATH_MULTIPLY, bit, in_range, 0.0f);
    /* The Math helper reads a missing first operand as its default, so a part that failed has to
     * be caught here rather than left to link a wrong chain. */
    for (const NodeOutput &part : {column, row, row_start, index, power, shifted, floored, bit,
                                   column_below, column_above, index_below, index_above,
                                   column_ok, index_ok, in_range, excluded})
    {
      if (part.socket == nullptr) {
        return discard();
      }
    }
  }

  /* `visible = 1 - excluded`. */
  const NodeOutput visible = math_node_add(
      tree, grid_, nodes, NODE_MATH_SUBTRACT, {}, excluded, 1.0f);
  if (visible.socket == nullptr) {
    return discard();
  }
  layout::frame_add(tree, "Object Mask", nodes);
  object_mask_visible_.add(&layer, visible);
  return visible;
}

BlendNode PaintLayersTreeBuilder::blend_node_add(bNodeTree &tree,
                                                 const MaterialPaintLayer &row,
                                                 const int channel,
                                                 const int ramp_blend)
{
  if (channel == PAINT_MATERIAL_CHANNEL_NORMAL && !BKE_paint_layers_normal_replace(row) &&
      ctx_.normal_combine_group != nullptr && tree.typeinfo != nullptr &&
      tree.typeinfo->group_idname != nullptr)
  {
    bNode *combine = bke::node_add_node(nullptr, tree, tree.typeinfo->group_idname);
    if (combine != nullptr) {
      combine->id = &ctx_.normal_combine_group->id;
      id_us_plus(&ctx_.normal_combine_group->id);
      /* Why extra: the combine instance owns no named grid slot per channel. */
      grid_.place_extra(*combine);
      /* A hand-assigned group only grows its instance sockets once its declaration is built;
       * this instantiates them from the group's interface without needing #Main or a whole
       * tree update. */
      nodes::update_node_declaration_and_sockets(tree, *combine);
      BlendNode blend;
      blend.node = combine;
      blend.a = bke::node_find_socket(
          *combine, SOCK_IN, UString::from_ptr_noinline(NORMAL_COMBINE_ID_A));
      blend.b = bke::node_find_socket(
          *combine, SOCK_IN, UString::from_ptr_noinline(NORMAL_COMBINE_ID_B));
      blend.factor = bke::node_find_socket(
          *combine, SOCK_IN, UString::from_ptr_noinline(NORMAL_COMBINE_ID_FACTOR));
      blend.result = bke::node_find_socket(
          *combine, SOCK_OUT, UString::from_ptr_noinline(NORMAL_COMBINE_ID_RESULT));
      if (blend.a == nullptr || blend.b == nullptr || blend.factor == nullptr ||
          blend.result == nullptr)
      {
        /* The sockets are the group's own interface; a missing one is a build error, not a shape
         * to paper over with a Mix that would silently flatten the relief. */
        BLI_assert_msg(false, "Normal Combine instance sockets were not instantiated");
        return {};
      }
      return blend;
    }
  }

  /* A blend in the runtime tier uses the shared group: its mode is then a socket value the sync
   * rewrites in place, so scrubbing the mode compiles no new shader. Every blend outside the tier
   * stays the static Mix below, which is also what a saved file is rebuilt to after loading. */
  /* The modes past the Mix node's range have no static form: the group is their only shape, so a
   * row carrying one stays in the dynamic tier while the graph exists. */
  const bool extended = paint_blend_code_is_extended(ramp_blend);
  if (ctx_.blend_group != nullptr && tree.typeinfo != nullptr &&
      tree.typeinfo->group_idname != nullptr &&
      paint_layer_blend_dynamic_eligible(ma_, row, channel) &&
      (extended || paint_layers_blend_tier_is_dynamic(ma_, row.marker, channel)))
  {
    /* Why no budget here: the tier caps nothing by design. An extended mode has no static form, so
     * it is built into the shared group whether or not the channel is being scrubbed, and every
     * instance inlines that group's whole branch tree at shader compile. Many extended rows
     * therefore grow the material's shader linearly with nothing holding it back -- acceptable
     * while the modes are rare; if a material full of one of them ever compiles slowly, the cap
     * belongs here (per row) or in a second group only extended rows instance. */
    bNode *instance = bke::node_add_node(nullptr, tree, tree.typeinfo->group_idname);
    if (instance != nullptr) {
      instance->id = &ctx_.blend_group->id;
      id_us_plus(&ctx_.blend_group->id);
      /* Why extra: the blend group instance owns no named grid slot per channel. */
      grid_.place_extra(*instance);
      /* A hand-assigned group only grows its instance sockets once its declaration is built; this
       * instantiates them from the group's interface without needing #Main or a whole tree update. */
      nodes::update_node_declaration_and_sockets(tree, *instance);

      BlendNode blend;
      blend.node = instance;
      blend.factor = paint_layers_blend_group_socket(*instance, "Factor", BLEND_GROUP_ID_FACTOR);
      blend.a = paint_layers_blend_group_socket(*instance, "A", BLEND_GROUP_ID_A);
      blend.b = paint_layers_blend_group_socket(*instance, "B", BLEND_GROUP_ID_B);
      bNodeSocket *mode = paint_layers_blend_group_socket(*instance, "Mode", BLEND_GROUP_ID_MODE);
      blend.result = paint_layers_blend_group_socket(*instance, "Result", BLEND_GROUP_ID_RESULT);
      if (blend.factor == nullptr || blend.a == nullptr || blend.b == nullptr ||
          mode == nullptr || blend.result == nullptr)
      {
        /* The sockets are the group's own interface; a missing one is a build error, not a shape
         * to paper over with a Mix that would silently flatten the mode. */
        BLI_assert_msg(false, "Blend group instance sockets were not instantiated");
        return {};
      }
      BLI_assert(mode->type == SOCK_INT && mode->default_value != nullptr);
      /* One branch per code the group builds: the Mix node's range, then the modes of
       * #eMaterialPaintBlend. A code outside both has no branch to select, so clamp rather than
       * write a Mode that silently falls through to no blend. */
      BLI_assert(ramp_blend >= MA_RAMP_BLEND && ramp_blend <= MA_PAINT_BLEND_DARKER_COLOR);
      static_cast<bNodeSocketValueInt *>(mode->default_value)->value = std::clamp(
          ramp_blend, int(MA_RAMP_BLEND), int(MA_PAINT_BLEND_DARKER_COLOR));
      /* The same key as the static Mix: the sync finds this node by it and only rewrites `Mode`,
       * and the group's node count keeps counting both forms. */
      char marker[UUID_STRING_SIZE];
      BLI_uuid_format(marker, row.marker);
      char blend_key[128];
      SNPRINTF(blend_key, "B:%s:%d", marker, channel);
      prop_string_set(instance->system_properties, BLEND_NODE_KEY_PROP, blend_key);
      return blend;
    }
  }

  if (extended) {
    /* No group, no static form: an assertion rather than a Mix node that would show a different
     * mode than the description names. The caller's `blend_group` is only null when the shared
     * group could not be created at all, which is a build failure of its own. */
    BLI_assert_msg(false, "A blend mode with no Mix-node form has no group to build in");
    return {};
  }

  bNode *mix = mix_node_add(tree, ramp_blend, 0.0f, 0.0f);
  if (mix == nullptr) {
    return {};
  }
  /* The sync finds this node by its key and updates the mode in place, so a blend edit never
   * rebuilds the group. */
  char marker[UUID_STRING_SIZE];
  BLI_uuid_format(marker, row.marker);
  char blend_key[128];
  SNPRINTF(blend_key, "B:%s:%d", marker, channel);
  prop_string_set(mix->system_properties, BLEND_NODE_KEY_PROP, blend_key);
  /* Why grid: the row's own Mix sits in the free Output rows. */
  grid_.place(*mix, layout::Column::Output, 6);
  BlendNode blend;
  blend.node = mix;
  blend.a = socket_in(*mix, "A_Color");
  blend.b = socket_in(*mix, "B_Color");
  blend.factor = socket_in(*mix, "Factor_Float");
  blend.result = socket_out(*mix, "Result_Color");
  if (blend.a == nullptr || blend.b == nullptr || blend.factor == nullptr ||
      blend.result == nullptr)
  {
    return {};
  }
  return blend;
}

void blend_inputs_link(bNodeTree &tree,
                       const BlendNode &blend,
                       const NodeOutput below,
                       const NodeOutput source,
                       const NodeOutput factor)
{
  bke::node_add_link(tree, *below.node, *below.socket, *blend.node, *blend.a);
  bke::node_add_link(tree, *source.node, *source.socket, *blend.node, *blend.b);
  if (factor.socket != nullptr) {
    bke::node_add_link(tree, *factor.node, *factor.socket, *blend.node, *blend.factor);
  }
  else if (blend.factor->default_value != nullptr) {
    /* No opacity input and no map alpha: the row covers fully. */
    static_cast<bNodeSocketValueFloat *>(blend.factor->default_value)->value = 1.0f;
  }
}

/** A Mix node in float mode: `mix(A, B, factor)`, the coverage fold of an isolated row. */
bNode *mix_float_node_add(bNodeTree &tree)
{
  bNode *mix = bke::node_add_static_node(nullptr, tree, SH_NODE_MIX);
  if (mix == nullptr) {
    return nullptr;
  }
  NodeShaderMix *storage = static_cast<NodeShaderMix *>(mix->storage);
  storage->data_type = SOCK_FLOAT;
  storage->factor_mode = NODE_MIX_MODE_UNIFORM;
  storage->clamp_factor = true;
  storage->clamp_result = false;
  return mix;
}

/**
 * A Math node of \a operation over \a a and \a b: a null socket of \a a reads \a a_default instead.
 * Empty when the node cannot be made, in which case nothing is left behind.
 */
NodeOutput math_node_add(bNodeTree &tree,
                         layout::LayoutGrid &grid,
                         Vector<bNode *> &r_nodes,
                         const int operation,
                         const NodeOutput a,
                         const NodeOutput b,
                         const float a_default)
{
  bNode *node = bke::node_add_static_node(nullptr, tree, SH_NODE_MATH);
  if (node == nullptr) {
    return {};
  }
  bNodeSocket *a_in = socket_in(*node, "Value");
  bNodeSocket *b_in = socket_in(*node, "Value_001");
  bNodeSocket *out = socket_out(*node, "Value");
  if (a_in == nullptr || b_in == nullptr || out == nullptr || b.socket == nullptr) {
    bke::node_remove_node(nullptr, tree, *node, true, false);
    return {};
  }
  node->custom1 = operation;
  grid.place_extra(*node);
  if (a.socket != nullptr) {
    bke::node_add_link(tree, *a.node, *a.socket, *node, *a_in);
  }
  else if (a_in->default_value != nullptr) {
    static_cast<bNodeSocketValueFloat *>(a_in->default_value)->value = a_default;
  }
  bke::node_add_link(tree, *b.node, *b.socket, *node, *b_in);
  r_nodes.append(node);
  return {node, out};
}

bool filter_result_mix_add(bNodeTree &tree,
                           layout::LayoutGrid &grid,
                           Vector<bNode *> &r_nodes,
                           NodeOutput &content,
                           const NodeOutput filtered,
                           const NodeOutput strength,
                           const char *frame_name)
{
  bNode *mix = mix_node_add(tree, MA_RAMP_BLEND, 0.0f, 0.0f);
  bNodeSocket *a = (mix != nullptr) ? socket_in(*mix, "A_Color") : nullptr;
  bNodeSocket *b = (mix != nullptr) ? socket_in(*mix, "B_Color") : nullptr;
  bNodeSocket *fac = (mix != nullptr) ? socket_in(*mix, "Factor_Float") : nullptr;
  bNodeSocket *out = (mix != nullptr) ? socket_out(*mix, "Result_Color") : nullptr;
  if (mix == nullptr || a == nullptr || b == nullptr || fac == nullptr || out == nullptr) {
    if (mix != nullptr) {
      bke::node_remove_node(nullptr, tree, *mix, true, false);
    }
    return false;
  }
  r_nodes.append(mix);
  grid.place_extra(*mix);
  bke::node_add_link(tree, *content.node, *content.socket, *mix, *a);
  bke::node_add_link(tree, *filtered.node, *filtered.socket, *mix, *b);
  bke::node_add_link(tree, *strength.node, *strength.socket, *mix, *fac);
  content = {mix, out};
  layout::frame_add(tree, frame_name, r_nodes);
  return true;
}

bool PaintLayersTreeBuilder::correction_lay(bNodeTree &tree,
                                            LayerGroup &group,
                                            const MaterialPaintLayer &effect,
                                            const int channel,
                                            NodeOutput &content,
                                            NodeOutput &coverage,
                                            NodeOutput *content_alpha)
{
  if (paint_layer_effect_is_filter(effect)) {
    if (paint_layer_effect_is_cpu_computed(effect)) {
      /* A CPU-computed effect reads its result outside the graph (a Blur's neighbourhood, a Noise's
       * hash), which no chain of nodes expresses: the correction is left out of the live tree, and
       * the row is baked for it (the planner forces a row that carries one). Until the bake lands
       * the row shows without the effect, the way an unbaked heavy row shows without its weight.
       *
       * A row no bake can hold the effect for (a Material row) keeps the effect's result in a map
       * of the effect's own instead: laid here as `Mix(content, map, opacity)`, the CPU composite's
       * lerp. The map is read at the canvas UV with no mapping of its own -- the result is already
       * after the row's mapping -- and the content alpha and the coverage stay as the row has them.
       * Visibility is the opacity input's value, so a toggle moves no node. */
      Image *result = paint_layer_is_owned_effect(ma_, effect) ?
                          paint_layer_owned_effect_bake_map(ma_, effect, channel) :
                          nullptr;
      Map<int, bNodeTreeInterfaceSocket *> *result_inputs = effect_opacity_inputs_.lookup_ptr(
          &effect);
      bNodeTreeInterfaceSocket **result_iface = (result_inputs != nullptr) ?
                                                    result_inputs->lookup_ptr(channel) :
                                                    nullptr;
      bNodeSocket *result_opacity = (result_iface != nullptr) ?
                                        group_input_socket(group, **result_iface) :
                                        nullptr;
      if (result == nullptr || result_opacity == nullptr || content.socket == nullptr ||
          !paint_layer_effect_filters(ma_, effect, channel))
      {
        return false;
      }
      bNode *result_map = this->image_map_node_add(tree, *result);
      if (result_map == nullptr) {
        return false;
      }
      map_node_key_set(*result_map, effect, channel);
      grid_.place_extra(*result_map);
      Vector<bNode *> result_nodes;
      result_nodes.append(result_map);
      const MapRead result_read = this->map_read_apply(
          tree, effect, *result_map, result_nodes, channel);
      if (result_read.color.socket == nullptr) {
        this->nodes_discard(tree, result_nodes);
        return false;
      }
      NodeOutput strength = {group.group_input, result_opacity};
      NodeOutput coverage_joined;
      NodeOutput alpha_joined;
      if (paint_layer_kind_result_has_alpha(effect)) {
        /* The result is a layer with an alpha of its own (a Drop Shadow): a Normal correction with
         * a map alpha, the CPU composite's formula for it. With `f = opacity * alpha(map)`:
         *   a'  = a + f * (1 - a)
         *   S'  = lerp(S, colour, f / a')
         * where the colour is the layer's own (a Normal blend over it is the colour itself), so the
         * layer shows where the row covers nothing and the coverage and content alpha follow. */
        if (result_read.alpha.socket == nullptr) {
          this->nodes_discard(tree, result_nodes);
          return false;
        }
        const NodeOutput factor = math_node_add(tree,
                                                grid_,
                                                result_nodes,
                                                NODE_MATH_MULTIPLY,
                                                {group.group_input, result_opacity},
                                                result_read.alpha);
        strength = factor;
        if (coverage.socket != nullptr) {
          const NodeOutput one_minus = math_node_add(
              tree, grid_, result_nodes, NODE_MATH_SUBTRACT, {}, coverage, 1.0f);
          const NodeOutput scaled = math_node_add(
              tree, grid_, result_nodes, NODE_MATH_MULTIPLY, factor, one_minus);
          coverage_joined = math_node_add(
              tree, grid_, result_nodes, NODE_MATH_ADD, coverage, scaled);
          strength = math_node_add(
              tree, grid_, result_nodes, NODE_MATH_DIVIDE, factor, coverage_joined);
        }
        if (content_alpha != nullptr && content_alpha->socket != nullptr) {
          const NodeOutput alpha_one_minus = math_node_add(
              tree, grid_, result_nodes, NODE_MATH_SUBTRACT, {}, *content_alpha, 1.0f);
          const NodeOutput alpha_scaled = math_node_add(
              tree, grid_, result_nodes, NODE_MATH_MULTIPLY, factor, alpha_one_minus);
          alpha_joined = math_node_add(
              tree, grid_, result_nodes, NODE_MATH_ADD, *content_alpha, alpha_scaled);
        }
        if (factor.node == nullptr || strength.node == nullptr ||
            (coverage.socket != nullptr && coverage_joined.node == nullptr) ||
            (content_alpha != nullptr && content_alpha->socket != nullptr &&
             alpha_joined.node == nullptr))
        {
          this->nodes_discard(tree, result_nodes);
          return false;
        }
      }
      if (!filter_result_mix_add(tree,
                                 grid_,
                                 result_nodes,
                                 content,
                                 result_read.color,
                                 strength,
                                 effect.name))
      {
        this->nodes_discard(tree, result_nodes);
        return false;
      }
      /* Only a complete layer moves the coverage and the content alpha. */
      if (coverage_joined.node != nullptr) {
        coverage = coverage_joined;
      }
      if (alpha_joined.node != nullptr) {
        *content_alpha = alpha_joined;
      }
      return true;
    }
    /* A filter lays no coverage and no content alpha: those stay as the row has them. */
    return this->filter_lay(tree, group, effect, channel, content);
  }
  const MaterialPaintLayerChannel *record = paint_layer_channel_find(effect, channel);
  /* A mesh-map correction reads the material's shared atlas; its record carries no image. */
  const bool mesh_map = effect.source == MA_PAINT_LAYER_SOURCE_MESH_MAP &&
                        paint_layer_mesh_map_image(ma_, effect) != nullptr;
  Map<int, bNodeTreeInterfaceSocket *> *by_channel = effect_opacity_inputs_.lookup_ptr(&effect);
  /* A correction that reads a material has no record: its colour and alpha are what the source
   * supplies in the channel, built the way a Material row's are. */
  const bool from_anchor = paint_layer_kind_reads_anchor_point(effect);
  const bool from_source = paint_layer_kind_has_flag(effect, PAINT_LAYER_KIND_READS_SOURCE) ||
                           from_anchor;
  const bool generates = paint_layer_kind_has_flag(effect, PAINT_LAYER_KIND_GENERATES);
  /* A Fill correction with no map in the channel is a flat colour, an input of the group; a
   * Gradient correction produces its colour; every other correction reads its map. */
  const bool flat = !from_source && !generates && record != nullptr && record->image == nullptr &&
                    paint_layer_kind_has_flag(effect, PAINT_LAYER_KIND_FLAT_VALUE);
  if (by_channel == nullptr || content.socket == nullptr ||
      (!from_source &&
       (record == nullptr || (!flat && !generates && !mesh_map && record->image == nullptr))))
  {
    return false;
  }
  bNodeTreeInterfaceSocket **opacity_iface = by_channel->lookup_ptr(channel);
  bNodeSocket *opacity = (opacity_iface != nullptr) ? group_input_socket(group, **opacity_iface) :
                                                      nullptr;
  bNode *map = nullptr;
  bNodeSocket *map_color = nullptr;
  bNode *map_color_node = nullptr;
  KindEmitResult source_emitted;
  if (from_source) {
    /* The source's colour, its content alpha (a map's own, one for a value or a graph) and the
     * coverage when its transparency is a plain value, which is all a correction lays. */
    if (opacity == nullptr) {
      return false;
    }
    const RowEmitContext emit_context{tree, group, effect, channel};
    source_emitted = from_anchor ? this->anchor_point_source_emit(emit_context) :
                                    this->material_source_emit(emit_context);
    if (source_emitted.color.socket == nullptr || source_emitted.content_alpha.socket == nullptr) {
      return false;
    }
    map_color = source_emitted.color.socket;
  }
  else if (generates) {
    /* The generator's colour in a colour channel, its scalar mix in another, and the alpha it lays
     * as the coverage, exactly what the row emits. The per-channel shape is the emission's own
     * (the Gradient's ramp covers, its scalar ends do not), so the correction path shares it
     * instead of re-deriving it. A mesh-map generator without its bake lays nothing in the channel:
     * the correction passes, the way the CPU describe refuses it. */
    if (!paint_layer_generator_lays(ma_, effect)) {
      return false;
    }
    if (opacity == nullptr) {
      return false;
    }
    const RowEmitContext emit_context{tree, group, effect, channel};
    source_emitted = this->generator_source_emit(emit_context);
    if (source_emitted.color.socket == nullptr || source_emitted.content_alpha.socket == nullptr) {
      return false;
    }
    map_color = source_emitted.color.socket;
  }
  else if (flat) {
    Map<int, bNodeTreeInterfaceSocket *> *fill_by_channel = fill_inputs_.lookup_ptr(&effect);
    bNodeTreeInterfaceSocket **fill_iface = (fill_by_channel != nullptr) ?
                                                fill_by_channel->lookup_ptr(channel) :
                                                nullptr;
    if (fill_iface == nullptr || opacity == nullptr) {
      return false;
    }
    map_color = group_input_socket(group, **fill_iface);
    if (map_color == nullptr) {
      return false;
    }
  }
  else if (mesh_map) {
    /* The material's shared atlas, sampled Extend and never through the correction's Mapping; it
     * covers by the correction's opacity alone, its alpha being data. */
    map = this->image_map_node_add(tree, *paint_layer_mesh_map_image(ma_, effect));
    if (map == nullptr) {
      return false;
    }
    if (NodeTexImage *storage = static_cast<NodeTexImage *>(map->storage)) {
      storage->extension = SHD_IMAGE_EXTENSION_EXTEND;
    }
    map_color_node = map;
    map_color = socket_out(*map, "Color");
    if (opacity == nullptr || map_color == nullptr) {
      bke::node_remove_node(nullptr, tree, *map, true, false);
      return false;
    }
    grid_.place_extra(*map);
  }
  else {
    map = this->image_map_node_add(tree, *record->image);
    if (opacity == nullptr || map == nullptr || socket_out(*map, "Color") == nullptr ||
        socket_out(*map, "Alpha") == nullptr)
    {
      if (map != nullptr) {
        bke::node_remove_node(nullptr, tree, *map, true, false);
      }
      return false;
    }
    map_node_key_set(*map, effect, channel);
    grid_.place_extra(*map);
  }
  Vector<bNode *> nodes;
  if (map != nullptr) {
    nodes.append(map);
  }
  /* A scalar atlas stores its value in R; spread it across RGB so a colour channel reads it as
   * grey and the CPU reads the same. */
  if (mesh_map && paint_layer_mesh_map_is_scalar(effect.mesh_map_type)) {
    bNode *separate = bke::node_add_node(nullptr, tree, "ShaderNodeSeparateXYZ"_ustr);
    bNode *combine = bke::node_add_node(nullptr, tree, "ShaderNodeCombineXYZ"_ustr);
    if (separate != nullptr && combine != nullptr && map_color != nullptr) {
      bNodeSocket *sep_vector = socket_in(*separate, "Vector");
      bNodeSocket *sep_x = socket_out(*separate, "X");
      bNodeSocket *combine_x = socket_in(*combine, "X");
      bNodeSocket *combine_y = socket_in(*combine, "Y");
      bNodeSocket *combine_z = socket_in(*combine, "Z");
      if (sep_vector != nullptr && sep_x != nullptr && combine_x != nullptr &&
          combine_y != nullptr && combine_z != nullptr)
      {
        separate->location[0] = map->location[0] + 80.0f;
        separate->location[1] = map->location[1];
        combine->location[0] = map->location[0] + 160.0f;
        combine->location[1] = map->location[1];
        bke::node_add_link(tree, *map, *map_color, *separate, *sep_vector);
        bke::node_add_link(tree, *separate, *sep_x, *combine, *combine_x);
        bke::node_add_link(tree, *separate, *sep_x, *combine, *combine_y);
        bke::node_add_link(tree, *separate, *sep_x, *combine, *combine_z);
        nodes.append(separate);
        nodes.append(combine);
        map_color = socket_out(*combine, "Vector");
        map_color_node = combine;
      }
    }
  }
  /* A correction's own map reads through the correction's projection or Mapping while it applies;
   * an atlas is already in the stack's UV space and is read as it is. */
  MapRead read;
  if (map != nullptr && mesh_map) {
    read.color = {map_color_node, map_color};
    read.alpha = {map, socket_out(*map, "Alpha")};
  }
  else if (map != nullptr) {
    read = this->map_read_apply(tree, effect, *map, nodes, channel);
    if (read.color.socket == nullptr || read.alpha.socket == nullptr) {
      this->nodes_discard(tree, nodes);
      return false;
    }
  }
  /* Nothing of the correction is linked to the chain until it is complete, so a failure removes
   * what was made and leaves the row as it was. */
  const auto discard = [&]() {
    this->nodes_discard(tree, nodes);
    return false;
  };
  /* The map is read as stored, like a row's own map: a colour map is un-premultiplied by the node,
   * and a data map follows the same rule a row's does, so the two cannot disagree. */
  NodeOutput color = (from_source || generates) ?
                         source_emitted.color :
                         (flat ? NodeOutput{group.group_input, map_color} : read.color);
  if (read.mapped && channel == PAINT_MATERIAL_CHANNEL_NORMAL) {
    /* The Mapping moved only the read point; the tangent-space vectors follow it. */
    color = this->normal_remap_add(tree, effect, color, &nodes);
  }
  NodeOutput alpha = (from_source || generates) ? source_emitted.content_alpha :
                                                  (flat ? NodeOutput{} : read.alpha);
  if (!from_source && !flat && !mesh_map) {
    /* A clipping UV wrap or the projection frame takes the part outside out of the map's alpha. */
    alpha = this->mapping_clip_alpha(tree, effect, alpha, nodes);
  }

  /* A Text Decal covers only where its text is: the coverage map scales whatever the channel lays,
   * a flat value or the texture dropped on it, and is read through the same mapping and frame as
   * that texture. */
  NodeOutput text_alpha;
  if (effect.source == MA_PAINT_LAYER_SOURCE_TEXT && effect.role == MA_PAINT_LAYER_ROLE_EFFECT &&
      effect.text_decal != nullptr && effect.text_decal->coverage != nullptr)
  {
    bNode *coverage_map = this->image_map_node_add(tree, *effect.text_decal->coverage);
    if (coverage_map == nullptr || socket_out(*coverage_map, "Alpha") == nullptr) {
      if (coverage_map != nullptr) {
        bke::node_remove_node(nullptr, tree, *coverage_map, true, false);
      }
      this->nodes_discard(tree, nodes);
      return false;
    }
    nodes.append(coverage_map);
    grid_.place_extra(*coverage_map);
    const MapRead coverage_read = this->map_read_apply(tree, effect, *coverage_map, nodes, channel);
    if (coverage_read.alpha.socket == nullptr) {
      this->nodes_discard(tree, nodes);
      return false;
    }
    text_alpha = this->mapping_clip_alpha(tree, effect, coverage_read.alpha, nodes);
    if (alpha.socket != nullptr) {
      text_alpha = this->multiply_nodes_add(tree, alpha, text_alpha);
      if (text_alpha.node == nullptr) {
        this->nodes_discard(tree, nodes);
        return false;
      }
      nodes.append(text_alpha.node);
    }
    alpha = text_alpha;
  }

  /* The factor sits in its own `Opacity x Factor` frame, so it stays out of this correction's. */
  bNode *factor_node_for_frame = nullptr;
  const auto frame = [&]() {
    Vector<bNode *> framed;
    for (bNode *node : nodes) {
      if (node != factor_node_for_frame) {
        framed.append(node);
      }
    }
    layout::frame_add(tree, effect.name, framed);
  };
  /* The correction's own factor: its opacity times the map's alpha. A flat colour and a mesh-map
   * atlas cover by opacity alone, as a Fill row does. */
  NodeOutput factor = {group.group_input, opacity};
  if ((!flat && !mesh_map) || text_alpha.socket != nullptr) {
    factor = this->multiply_nodes_add(tree, {group.group_input, opacity}, alpha);
    if (factor.node == nullptr) {
      return discard();
    }
    nodes.append(factor.node);
    factor_node_for_frame = factor.node;
  }
  if (from_source && source_emitted.coverage.socket != nullptr) {
    /* The source's transparency, a plain value: the correction covers by it as well. */
    factor = this->multiply_nodes_add(tree, factor, source_emitted.coverage);
    if (factor.node == nullptr) {
      return discard();
    }
    nodes.append(factor.node);
    factor_node_for_frame = factor.node;
  }

  /* The correction raises the row's content alpha by the over model, `a = a + f * (1 - a)`,
   * independently of the colour: the Mix below would lerp the alpha component instead. */
  NodeOutput alpha_joined;
  if (content_alpha != nullptr && content_alpha->socket != nullptr) {
    const NodeOutput alpha_one_minus = math_node_add(
        tree, grid_, nodes, NODE_MATH_SUBTRACT, {}, *content_alpha, 1.0f);
    const NodeOutput alpha_scaled = math_node_add(
        tree, grid_, nodes, NODE_MATH_MULTIPLY, factor, alpha_one_minus);
    alpha_joined = math_node_add(
        tree, grid_, nodes, NODE_MATH_ADD, *content_alpha, alpha_scaled);
    if (alpha_joined.node == nullptr) {
      return discard();
    }
  }

  const BlendNode blend = this->blend_node_add(
      tree,
      effect,
      channel,
      BKE_paint_layers_blend_to_ramp(
          eMaterialPaintLayerBlend(BKE_paint_layers_channel_blend_effective(effect, channel))));
  if (blend.node == nullptr) {
    return discard();
  }
  nodes.append(blend.node);

  if (coverage.socket == nullptr) {
    /* The row covers fully, so the correction is a plain blend by its factor. */
    blend_inputs_link(tree, blend, content, color, factor);
    content = {blend.node, blend.result};
    if (alpha_joined.node != nullptr) {
      *content_alpha = alpha_joined;
    }
    frame();
    return true;
  }

  /* The row has coverage `a` of its own, which may be partial or zero. A texel it does not cover
   * has no colour of its own, so the correction takes over there instead of mixing with the empty
   * (black) one:
   *   c_eff = lerp(c, blend(S, c), a)
   *   a'    = a + f * (1 - a)
   *   S'    = lerp(S, c_eff, f / a')
   * which is what the CPU composite computes per pixel, and equals the plain blend by f where
   * `a` is one. */
  NodeOutput below = content;
  if (channel == PAINT_MATERIAL_CHANNEL_NORMAL && !BKE_paint_layers_normal_replace(effect)) {
    /* The Normal Combine decodes its first input as a tangent normal, and where the row has no
     * content its colour is the map's empty black, which decodes to `(-1, -1, -1)`: the flat normal
     * stands in by the coverage, as in the CPU. */
    bNode *flat = mix_node_add(tree, MA_RAMP_BLEND, 0.0f, 0.0f);
    if (flat != nullptr) {
      nodes.append(flat);
    }
    bNodeSocket *flat_a = (flat != nullptr) ? socket_in(*flat, "A_Color") : nullptr;
    bNodeSocket *flat_b = (flat != nullptr) ? socket_in(*flat, "B_Color") : nullptr;
    bNodeSocket *flat_fac = (flat != nullptr) ? socket_in(*flat, "Factor_Float") : nullptr;
    bNodeSocket *flat_out = (flat != nullptr) ? socket_out(*flat, "Result_Color") : nullptr;
    if (flat_a == nullptr || flat_b == nullptr || flat_fac == nullptr || flat_out == nullptr ||
        flat_a->default_value == nullptr)
    {
      return discard();
    }
    grid_.place_extra(*flat);
    const float flat_normal[4] = {0.5f, 0.5f, 1.0f, 1.0f};
    copy_v4_v4(static_cast<bNodeSocketValueRGBA *>(flat_a->default_value)->value, flat_normal);
    bke::node_add_link(tree, *content.node, *content.socket, *flat, *flat_b);
    bke::node_add_link(tree, *coverage.node, *coverage.socket, *flat, *flat_fac);
    below = {flat, flat_out};
  }
  /* The blend at full weight; the weight is applied once, below, over the coverage. */
  blend_inputs_link(tree, blend, below, color, {});

  bNode *c_eff = mix_node_add(tree, MA_RAMP_BLEND, 0.0f, 0.0f);
  bNode *lay = mix_node_add(tree, MA_RAMP_BLEND, 0.0f, 0.0f);
  for (bNode *node : {c_eff, lay}) {
    if (node != nullptr) {
      nodes.append(node);
      grid_.place_extra(*node);
    }
  }
  bNodeSocket *eff_a = (c_eff != nullptr) ? socket_in(*c_eff, "A_Color") : nullptr;
  bNodeSocket *eff_b = (c_eff != nullptr) ? socket_in(*c_eff, "B_Color") : nullptr;
  bNodeSocket *eff_fac = (c_eff != nullptr) ? socket_in(*c_eff, "Factor_Float") : nullptr;
  bNodeSocket *eff_out = (c_eff != nullptr) ? socket_out(*c_eff, "Result_Color") : nullptr;
  bNodeSocket *lay_a = (lay != nullptr) ? socket_in(*lay, "A_Color") : nullptr;
  bNodeSocket *lay_b = (lay != nullptr) ? socket_in(*lay, "B_Color") : nullptr;
  bNodeSocket *lay_fac = (lay != nullptr) ? socket_in(*lay, "Factor_Float") : nullptr;
  bNodeSocket *lay_out = (lay != nullptr) ? socket_out(*lay, "Result_Color") : nullptr;
  if (eff_a == nullptr || eff_b == nullptr || eff_fac == nullptr || eff_out == nullptr ||
      lay_a == nullptr || lay_b == nullptr || lay_fac == nullptr || lay_out == nullptr)
  {
    return discard();
  }
  bke::node_add_link(tree, *color.node, *color.socket, *c_eff, *eff_a);
  bke::node_add_link(tree, *blend.node, *blend.result, *c_eff, *eff_b);
  bke::node_add_link(tree, *coverage.node, *coverage.socket, *c_eff, *eff_fac);

  /* `a' = a + f * (1 - a)`, then the weight of the correction in the colour, `f / a'`. */
  const NodeOutput one_minus = math_node_add(
      tree, grid_, nodes, NODE_MATH_SUBTRACT, {}, coverage, 1.0f);
  const NodeOutput scaled = math_node_add(
      tree, grid_, nodes, NODE_MATH_MULTIPLY, factor, one_minus);
  const NodeOutput joined = math_node_add(tree, grid_, nodes, NODE_MATH_ADD, coverage, scaled);
  const NodeOutput weight = math_node_add(tree, grid_, nodes, NODE_MATH_DIVIDE, factor, joined);
  if (one_minus.node == nullptr || scaled.node == nullptr || joined.node == nullptr ||
      weight.node == nullptr)
  {
    return discard();
  }
  bke::node_add_link(tree, *content.node, *content.socket, *lay, *lay_a);
  bke::node_add_link(tree, *c_eff, *eff_out, *lay, *lay_b);
  bke::node_add_link(tree, *weight.node, *weight.socket, *lay, *lay_fac);

  content = {lay, lay_out};
  coverage = joined;
  if (alpha_joined.node != nullptr) {
    *content_alpha = alpha_joined;
  }
  frame();
  return true;
}

/** Give a live Image Texture the sampling its source node has, so it reads the map as the source
 * does. */
static void live_image_settings_copy(bNode &map, const bNode *source_node)
{
  NodeTexImage *dst = static_cast<NodeTexImage *>(map.storage);
  const NodeTexImage *src = (source_node != nullptr) ?
                                static_cast<const NodeTexImage *>(source_node->storage) :
                                nullptr;
  if (dst != nullptr && src != nullptr) {
    dst->interpolation = src->interpolation;
    dst->extension = src->extension;
  }
}

NodeOutput PaintLayersTreeBuilder::transform_normal_remap_apply(bNodeTree &tree,
                                                                const MaterialPaintLayer &row,
                                                                NodeOutput color,
                                                                Vector<bNode *> *r_nodes)
{
  const Vector<const MaterialPaintLayer *, 4> transforms =
      BKE_paint_layers_active_uv_transform_effects(ma_, row);
  for (const int index : transforms.index_range()) {
    const MaterialPaintLayer &effect = *transforms[transforms.size() - 1 - index];
    color = this->normal_remap_add(tree, effect, color, r_nodes);
  }
  return color;
}

void PaintLayersTreeBuilder::source_group_mapping_wire(bNodeTree &tree,
                                                       const MaterialPaintLayer &layer,
                                                       bNode &instance)
{
  /* The wrapper carries the row's own mapping, and one set of inputs per transform effect: a row
   * without a mapping of its own still wires its effects' values in. */
  const Vector<const MaterialPaintLayer *, 4> transform_effects =
      BKE_paint_layers_active_uv_transform_effects(ma_, layer);
  if (!BKE_paint_layers_mapping_remaps(ma_, layer) && transform_effects.is_empty()) {
    return;
  }
  bNode *group_input = nullptr;
  for (bNode &node : tree.nodes) {
    if (node.is_group_input()) {
      group_input = &node;
      break;
    }
  }
  if (group_input == nullptr || instance.id == nullptr || GS(instance.id->name) != ID_NT) {
    return;
  }
  nodes::update_node_declaration_and_sockets(tree, *group_input);
  nodes::update_node_declaration_and_sockets(tree, instance);
  /* The instance's sockets carry the wrapper's identifiers, not the row group's: the same role
   * names the socket on each side. */
  const std::pair<Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> *, const char *>
      wires[4] = {
          {&mapping_offset_inputs_, SOURCE_GROUP_ROLE_MAPPING_OFFSET},
          {&mapping_scale_inputs_, SOURCE_GROUP_ROLE_MAPPING_SCALE},
          {&mapping_rotation_inputs_, SOURCE_GROUP_ROLE_MAPPING_ROTATION},
          {&mapping_mirror_center_inputs_, SOURCE_GROUP_ROLE_MAPPING_MIRROR_CENTER},
      };
  for (const auto &[inputs, role] : wires) {
    bNodeTreeInterfaceSocket *const *iface = inputs->lookup_ptr(&layer);
    if (iface != nullptr) {
      mapping_input_relay(tree, *group_input, *iface, instance, role);
    }
  }
  /* The transform effects' values travel into their own wrapper inputs, the roles the effect's
   * marker names, exactly as the row's own four do. */
  for (const MaterialPaintLayer *effect_ptr : transform_effects) {
    const MaterialPaintLayer &effect = *effect_ptr;
    const std::pair<Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> *, const char *>
        effect_wires[4] = {
            {&mapping_offset_inputs_, SOURCE_GROUP_ROLE_MAPPING_OFFSET},
            {&mapping_scale_inputs_, SOURCE_GROUP_ROLE_MAPPING_SCALE},
            {&mapping_rotation_inputs_, SOURCE_GROUP_ROLE_MAPPING_ROTATION},
            {&mapping_mirror_center_inputs_, SOURCE_GROUP_ROLE_MAPPING_MIRROR_CENTER},
        };
    for (const auto &[inputs, base_role] : effect_wires) {
      bNodeTreeInterfaceSocket *const *iface = inputs->lookup_ptr(&effect);
      if (iface == nullptr) {
        continue;
      }
      const std::string role = source_group_effect_mapping_role(base_role, effect);
      mapping_input_relay(tree, *group_input, *iface, instance, role.c_str());
    }
  }
}

NodeOutput PaintLayersTreeBuilder::source_group_output_get(bNodeTree &tree,
                                                           const MaterialPaintLayer &layer,
                                                           const int channel)
{
  std::pair<bNode *, bNodeTree *> *found = source_group_instances_.lookup_ptr(&layer);
  if (found == nullptr) {
    std::pair<bNode *, bNodeTree *> made{nullptr, nullptr};
    bNodeTree *group = ctx_.source_group_get ? ctx_.source_group_get(layer) : nullptr;
    if (group != nullptr && tree_.typeinfo != nullptr && tree_.typeinfo->group_idname != nullptr) {
      bNode *instance = bke::node_add_node(nullptr, tree, tree_.typeinfo->group_idname);
      if (instance != nullptr) {
        instance->id = &group->id;
        /* The factory group has no users; assigning the id makes this instance its only one. */
        id_us_plus(&group->id);
        STRNCPY_UTF8(instance->label, layer.material->id.name + 2);
        nodes::update_node_declaration_and_sockets(tree, *instance);
        /* The row's mapping values travel into the wrapper's own Mapping. Every channel of the
         * row shares this instance, so the wiring is idempotent. */
        this->source_group_mapping_wire(tree, layer, *instance);
        grid_.place(*instance, layout::Column::Source, 0);
        made = {instance, group};
      }
    }
    found = &source_group_instances_.lookup_or_add(&layer, made);
  }
  if (found->first == nullptr) {
    return {};
  }
  bNodeSocket *socket = source_group_output(*found->second, *found->first, channel);
  if (socket == nullptr) {
    return {};
  }
  return {found->first, socket};
}

KindEmitResult PaintLayersTreeBuilder::material_source_emit(const RowEmitContext &ctx)
{
  bNodeTree &tree = ctx.tree;
  LayerGroup &group = ctx.group;
  KindEmitResult out;
  Vector<bNode *> source_nodes;
  const auto discard = [&]() {
    this->nodes_discard(tree, source_nodes);
    return KindEmitResult{};
  };

  /* The colour: the source's plain value (a live input), its plain texture, or the map rendered
   * from it. The content alpha of a value is one; of a map, the map's own. */
  const PaintLayerMaterialSource source = paint_layer_material_channel_source(
      ma_, ctx.layer, ctx.channel);
  switch (source.kind) {
    case PaintLayerMaterialSourceKind::LiveConstant: {
      bNodeTreeInterfaceSocket *const *live = nullptr;
      if (Map<int, bNodeTreeInterfaceSocket *> *by_channel = live_constant_inputs_.lookup_ptr(
              &ctx.layer))
      {
        live = by_channel->lookup_ptr(ctx.channel);
      }
      if (live == nullptr) {
        return {};
      }
      out.color = {ctx.group.group_input, group_input_socket(group, **live)};
      bNode *one = bke::node_add_static_node(nullptr, tree, SH_NODE_VALUE);
      bNodeSocket *one_out = (one != nullptr) ? socket_out(*one, "Value") : nullptr;
      if (one_out == nullptr || one_out->default_value == nullptr) {
        return discard();
      }
      source_nodes.append(one);
      static_cast<bNodeSocketValueFloat *>(one_out->default_value)->value = 1.0f;
      grid_.place(*one, layout::Column::Source, 1);
      out.content_alpha = {one, one_out};
      break;
    }
    case PaintLayerMaterialSourceKind::SourceGroup: {
      /* The source's graph itself, evaluated by the shader: its colour, and a content alpha of one
       * since a shader graph has no alpha of its own. */
      NodeOutput shown = this->source_group_output_get(tree, ctx.layer, ctx.channel);
      Image *rendered = nullptr;
      if (shown.socket == nullptr &&
          paint_layer_row_material_map(ma_, ctx.layer, ctx.channel, &rendered))
      {
        /* The group has no output for the channel (its graph is reached through a Group node):
         * the map rendered from it stands in. */
        bNode *map = this->image_map_node_add(tree, *rendered);
        bNodeSocket *map_color = (map != nullptr) ? socket_out(*map, "Color") : nullptr;
        if (map_color == nullptr) {
          return discard();
        }
        source_nodes.append(map);
        grid_.place(*map, layout::Column::Source, 0);
        const bool mapped = this->mapping_apply(tree, ctx.layer, *map, source_nodes);
        shown = {map, map_color};
        if (mapped && ctx.channel == PAINT_MATERIAL_CHANNEL_NORMAL) {
          shown = this->normal_remap_add(tree, ctx.layer, shown, &source_nodes);
          shown = this->transform_normal_remap_apply(tree, ctx.layer, shown, &source_nodes);
        }
      }
      if (shown.socket == nullptr) {
        /* Neither the group nor a render of the source feeds the channel: the row lays nothing. */
        printf("[paint-layers source group] row '%s': channel %d has no output and no map\n",
               ctx.layer.name,
               ctx.channel);
        return discard();
      }
      bNode *one = bke::node_add_static_node(nullptr, tree, SH_NODE_VALUE);
      bNodeSocket *one_out = (one != nullptr) ? socket_out(*one, "Value") : nullptr;
      if (one_out == nullptr || one_out->default_value == nullptr) {
        return discard();
      }
      source_nodes.append(one);
      static_cast<bNodeSocketValueFloat *>(one_out->default_value)->value = 1.0f;
      grid_.place(*one, layout::Column::Source, 1);
      out.color = shown;
      out.content_alpha = {one, one_out};
      break;
    }
    case PaintLayerMaterialSourceKind::LiveImage: {
      bNode *map = this->image_map_node_add(tree, *source.image);
      if (map == nullptr) {
        return {};
      }
      source_nodes.append(map);
      bNodeSocket *color_out = socket_out(*map, "Color");
      bNodeSocket *alpha_out = socket_out(*map, "Alpha");
      if (color_out == nullptr || alpha_out == nullptr) {
        return discard();
      }
      live_image_settings_copy(*map, source.node);
      grid_.place(*map, layout::Column::Source, 0);
      /* A live row reads its source at the row's UV: the plain texture takes the row Mapping, the
       * transform effects' steps in front of it. A live row never projects (see
       * #paint_layer_projection_payload_supported), so the plain mapping is the whole read. */
      const bool mapped = this->mapping_apply(tree, ctx.layer, *map, source_nodes);
      out.color = {map, color_out};
      if (mapped && ctx.channel == PAINT_MATERIAL_CHANNEL_NORMAL) {
        out.color = this->normal_remap_add(tree, ctx.layer, out.color, &source_nodes);
        out.color = this->transform_normal_remap_apply(tree, ctx.layer, out.color, &source_nodes);
      }
      out.content_alpha = {map, alpha_out};
      break;
    }
    case PaintLayerMaterialSourceKind::Baked: {
      bNode *map = this->image_map_node_add(tree, *source.image);
      if (map == nullptr) {
        return {};
      }
      source_nodes.append(map);
      /* Which map this node shows, so a re-render of the canvas is a pointer write
       * (#paint_layers_maps_sync) rather than a rebuild: a canvas row's maps are the same
       * datablocks re-filled in place whenever the canvas keeps its shape. A narrowed Live row
       * reads the same rendered result, so it is keyed too; both resolve through
       * #paint_layer_material_canvas_image. A FULL live row has no record for its baked map, so a
       * key there would make the sync fail instead of following the map. */
      if (BKE_paint_layers_material_row_reads_render(ctx.layer))
      {
        map_node_key_set(*map, ctx.layer, ctx.channel);
      }
      bNodeSocket *color_out = socket_out(*map, "Color");
      bNodeSocket *alpha_out = socket_out(*map, "Alpha");
      if (color_out == nullptr || alpha_out == nullptr) {
        return discard();
      }
      grid_.place(*map, layout::Column::Source, 0);
      /* A canvas row reads its baked map like an image: the same read a Fill's map takes -- the
       * row Mapping in UV, the projection frame wrapped over it when one applies
       * (#paint_layer_projection_payload_supported lets a canvas row project), the transform
       * effects' steps in front. */
      const MapRead read = this->map_read_apply(tree, ctx.layer, *map, source_nodes, ctx.channel);
      if (read.color.socket == nullptr || read.alpha.socket == nullptr) {
        return discard();
      }
      out.color = read.color;
      if (read.mapped && ctx.channel == PAINT_MATERIAL_CHANNEL_NORMAL) {
        out.color = this->normal_remap_add(tree, ctx.layer, out.color, &source_nodes);
        out.color = this->transform_normal_remap_apply(tree, ctx.layer, out.color, &source_nodes);
      }
      out.content_alpha = read.alpha;
      break;
    }
    case PaintLayerMaterialSourceKind::None:
      return {};
  }

  /* The coverage: the source's transparency, which is not the colour map's alpha. */
  const PaintLayerMaterialCoverage coverage = paint_layer_material_coverage_source(ma_, ctx.layer);
  switch (coverage.kind) {
    case PaintLayerMaterialCoverageKind::Full:
      break;
    case PaintLayerMaterialCoverageKind::LiveConstant: {
      const auto live = live_coverage_inputs_.lookup_ptr(&ctx.layer);
      if (live == nullptr) {
        return discard();
      }
      out.coverage = {ctx.group.group_input, group_input_socket(group, **live)};
      break;
    }
    case PaintLayerMaterialCoverageKind::SourceGroup: {
      out.coverage = this->source_group_output_get(tree, ctx.layer, PAINT_MATERIAL_CHANNEL_ALPHA);
      if (out.coverage.socket == nullptr && paint_layer_row_material_shown(ma_, ctx.layer) &&
          ctx.layer.bake->coverage != nullptr)
      {
        /* The group has no Alpha output (its graph is reached through a Group node): the coverage
         * map rendered from it stands in, read as the Baked kind reads it. */
        bNode *map = this->image_map_node_add(tree, *ctx.layer.bake->coverage);
        bNodeSocket *map_color = (map != nullptr) ? socket_out(*map, "Color") : nullptr;
        if (map_color == nullptr) {
          return discard();
        }
        source_nodes.append(map);
        grid_.place(*map, layout::Column::Source, 2);
        this->mapping_apply(tree, ctx.layer, *map, source_nodes);
        out.coverage = this->rgb_mean_nodes_add(tree, {map, map_color}, source_nodes);
      }
      if (out.coverage.socket == nullptr) {
        return discard();
      }
      break;
    }
    case PaintLayerMaterialCoverageKind::LiveAlpha:
    case PaintLayerMaterialCoverageKind::Baked: {
      bNode *map = this->image_map_node_add(tree, *coverage.image);
      if (map == nullptr) {
        return discard();
      }
      source_nodes.append(map);
      grid_.place(*map, layout::Column::Source, 2);
      /* The source's transparency is read at the same UV as its colour: the same read the colour
       * map takes, the projection frame included, so a projected row's coverage follows its
       * frame. */
      const MapRead coverage_read = this->map_read_apply(
          tree, ctx.layer, *map, source_nodes, ctx.channel);
      if (coverage_read.node == nullptr) {
        return discard();
      }
      if (coverage.kind == PaintLayerMaterialCoverageKind::LiveAlpha) {
        live_image_settings_copy(*map, coverage.node);
        if (coverage_read.alpha.socket == nullptr) {
          return discard();
        }
        out.coverage = coverage_read.alpha;
      }
      else {
        /* The rendered coverage stores the scalar in grey RGB: its factor is the mean of the three
         * channels, exactly as the CPU reads it. */
        out.coverage = this->rgb_mean_nodes_add(tree, coverage_read.color, source_nodes);
        if (out.coverage.socket == nullptr) {
          return discard();
        }
      }
      break;
    }
    case PaintLayerMaterialCoverageKind::Pending:
      return discard();
  }

  /* A clipped UV wrap leaves through the coverage factor for a Material row: its transparency is
   * the source's Alpha, never the colour map's own alpha, so clipping the map's alpha would not
   * hide the row. The same factor clips the content alpha, so a channel that tracks it agrees.
   * The mapping applies only to a source that reads the UVs, and the CPU clips on that same
   * condition (#composite_row_source_describe), so the two never disagree on the row. The
   * transform effects clip over their own chains' lookups, the factors multiplied in like the
   * CPU's per-step clip does. */
  const Vector<const MaterialPaintLayer *, 4> transform_effects =
      BKE_paint_layers_active_uv_transform_effects(ma_, ctx.layer);
  /* A projecting canvas row clips on its frame, the way a projected Fill's coverage does
   * (#mapping_clip_alpha picks the frame for a projecting row): the frame's factor leaves the
   * part outside out of the coverage and of the content alpha, which a Material row's colour
   * map's own alpha does not carry. */
  if (BKE_paint_layers_mapping_remaps(ma_, ctx.layer) || !transform_effects.is_empty() ||
      BKE_paint_layers_projection_applies(ma_, ctx.layer))
  {
    const auto multiply = [&](const NodeOutput value, const NodeOutput mask) -> NodeOutput {
      bNode *product = bke::node_add_static_node(nullptr, tree, SH_NODE_MATH);
      bNodeSocket *a = (product != nullptr) ? socket_in(*product, "Value") : nullptr;
      bNodeSocket *b = (product != nullptr) ? socket_in(*product, "Value_001") : nullptr;
      bNodeSocket *result = (product != nullptr) ? socket_out(*product, "Value") : nullptr;
      if (product == nullptr || a == nullptr || b == nullptr || result == nullptr ||
          value.node == nullptr || value.socket == nullptr || mask.node == nullptr ||
          mask.socket == nullptr)
      {
        return {};
      }
      product->custom1 = NODE_MATH_MULTIPLY;
      grid_.place_extra(*product);
      source_nodes.append(product);
      bke::node_add_link(tree, *value.node, *value.socket, *product, *a);
      bke::node_add_link(tree, *mask.node, *mask.socket, *product, *b);
      return {product, result};
    };
    const auto fold = [&](const NodeOutput mask) {
      if (mask.node == nullptr || mask.socket == nullptr) {
        return;
      }
      if (out.coverage.socket != nullptr) {
        const NodeOutput clipped = multiply(out.coverage, mask);
        if (clipped.socket != nullptr) {
          out.coverage = clipped;
        }
      }
      else {
        out.coverage = mask;
      }
      if (out.content_alpha.socket != nullptr) {
        const NodeOutput clipped = multiply(out.content_alpha, mask);
        if (clipped.socket != nullptr) {
          out.content_alpha = clipped;
        }
      }
    };
    fold(this->mapping_clip_factor(tree, ctx.layer, source_nodes));
    if (BKE_paint_layers_projection_applies(ma_, ctx.layer)) {
      fold(this->projection_clip_factor(tree, ctx.layer, source_nodes));
    }
    for (const MaterialPaintLayer *effect : transform_effects) {
      fold(this->mapping_clip_factor(tree, *effect, source_nodes));
    }
  }
  layout::frame_add(tree, "Source", source_nodes);
  return out;
}

/** `AnchorPoint <marker> <suffix>`: the one place the tap socket names are made. */
static void anchor_point_socket_name(char *r_name,
                                     const size_t size,
                                     const bUUID &marker,
                                     const char *suffix)
{
  char marker_str[UUID_STRING_SIZE];
  BLI_uuid_format(marker_str, marker);
  BLI_snprintf(r_name, size, "AnchorPoint %s %s", marker_str, suffix);
}

const AnchorPointTap *PaintLayersTreeBuilder::anchor_point_tap_find(const LayerGroup &group,
                                                                    const bUUID &point,
                                                                    const int channel) const
{
  for (const AnchorPointTap &tap : anchor_point_taps_) {
    if (tap.group == &group && tap.channel == channel && BLI_uuid_equal(tap.point, point)) {
      return &tap;
    }
  }
  return nullptr;
}

bool PaintLayersTreeBuilder::anchor_point_content_tap_add(bNodeTree &tree,
                                                          LayerGroup &group,
                                                          const MaterialPaintLayer &point,
                                                          const int channel,
                                                          const NodeOutput color,
                                                          const NodeOutput coverage,
                                                          const NodeOutput alpha)
{
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
      eMaterialPaintChannel(channel));
  char suffix[128];
  char name[192];
  const auto socket_add = [&](const char *type, const char *label) -> bNodeSocket * {
    SNPRINTF(suffix, "%s %s", label, info.ui_name);
    anchor_point_socket_name(name, sizeof(name), point.marker, suffix);
    bNodeTreeInterfaceSocket *iface = layer_group_add_socket(
        group, name, type, NODE_INTERFACE_SOCKET_OUTPUT);
    if (iface == nullptr) {
      return nullptr;
    }
    return bke::node_find_socket(
        *group.group_output, SOCK_IN, UString::from_ptr_noinline(iface->identifier));
  };
  /* Checked before the sockets exist: a half-made tap would leave outputs a reader in another row
   * links to and finds unconnected. */
  if (color.socket == nullptr || coverage.socket == nullptr) {
    return false;
  }
  bNodeSocket *color_out = socket_add("NodeSocketColor", "Color");
  bNodeSocket *coverage_out = socket_add("NodeSocketFloat", "Coverage");
  bNodeSocket *alpha_out = (alpha.socket != nullptr) ? socket_add("NodeSocketFloat", "Alpha") :
                                                       nullptr;
  if (color_out == nullptr || coverage_out == nullptr) {
    return false;
  }
  bke::node_add_link(tree, *color.node, *color.socket, *group.group_output, *color_out);
  bke::node_add_link(tree, *coverage.node, *coverage.socket, *group.group_output, *coverage_out);
  if (alpha_out != nullptr) {
    bke::node_add_link(tree, *alpha.node, *alpha.socket, *group.group_output, *alpha_out);
  }
  AnchorPointTap tap;
  tap.point = point.marker;
  tap.channel = channel;
  tap.group = &group;
  tap.color = color;
  tap.coverage = coverage;
  tap.alpha = alpha;
  anchor_point_taps_.append(tap);
  return true;
}

bool PaintLayersTreeBuilder::anchor_point_mask_tap_add(bNodeTree &tree,
                                                       LayerGroup &group,
                                                       const MaterialPaintLayer &point,
                                                       const NodeOutput mask)
{
  if (mask.socket == nullptr) {
    return false;
  }
  char name[192];
  anchor_point_socket_name(name, sizeof(name), point.marker, "Mask");
  bNodeTreeInterfaceSocket *iface = layer_group_add_socket(
      group, name, "NodeSocketFloat", NODE_INTERFACE_SOCKET_OUTPUT);
  if (iface == nullptr) {
    return false;
  }
  bNodeSocket *out = bke::node_find_socket(
      *group.group_output, SOCK_IN, UString::from_ptr_noinline(iface->identifier));
  if (out == nullptr) {
    return false;
  }
  bke::node_add_link(tree, *mask.node, *mask.socket, *group.group_output, *out);
  AnchorPointTap tap;
  tap.point = point.marker;
  tap.channel = -1;
  tap.group = &group;
  tap.color = mask;
  tap.coverage = mask;
  tap.alpha = mask;
  anchor_point_taps_.append(tap);
  return true;
}

/** The output socket of \a group's instance named \a name, or null. */
static bNodeSocket *anchor_point_instance_output(LayerGroup &group,
                                                 const char *name,
                                                 const char *type)
{
  bNodeTreeInterfaceSocket *iface = layer_group_socket_find(group, name, type, false);
  if (iface == nullptr || group.instance == nullptr) {
    return nullptr;
  }
  return bke::node_find_socket(
      *group.instance, SOCK_OUT, UString::from_ptr_noinline(iface->identifier));
}

bool PaintLayersTreeBuilder::anchor_point_reader_link(LayerGroup &reader_group,
                                                     const MaterialPaintLayer &reader,
                                                     const int channel,
                                                     const bool create_inputs,
                                                     KindEmitResult *r_out)
{
  if (reader_group.instance == nullptr || reader_group.group_input == nullptr) {
    return false;
  }
  const PaintLayerAnchorPointRef ref = paint_layer_anchor_point_resolve(ma_, reader);
  if (ref.issue != PaintLayerAnchorPointIssue::None || ref.point == nullptr ||
      ref.source_row == nullptr)
  {
    return false;
  }
  LayerGroup **source_group_found = layer_groups_.lookup_ptr(ref.source_row);
  if (source_group_found == nullptr || *source_group_found == nullptr ||
      (*source_group_found)->instance == nullptr)
  {
    return false;
  }
  LayerGroup *source_group = *source_group_found;
  if (source_group == &reader_group) {
    /* The reader sits in the point's own row; it reads the tap directly and never through its own
     * instance, which would link the group to itself. */
    return false;
  }
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
      eMaterialPaintChannel(channel));

  /* One input of the reader's group per tap output of the source group, linked in the root tree. A
   * reader's nodes live in its own tree and cannot name a socket of the source's tree directly. */
  const auto wire = [&](const char *suffix,
                        const char *type,
                        bNodeSocket *source_socket) -> bNodeSocket * {
    if (source_socket == nullptr) {
      return nullptr;
    }
    char name[192];
    anchor_point_socket_name(name, sizeof(name), ref.point->marker, suffix);
    bNodeTreeInterfaceSocket *iface = nullptr;
    if (create_inputs) {
      iface = layer_group_add_socket(reader_group, name, type, NODE_INTERFACE_SOCKET_INPUT);
      refresh_layer_group(reader_group);
    }
    else {
      iface = layer_group_socket_find(reader_group, name, type, true);
    }
    if (iface == nullptr || iface->identifier == nullptr) {
      return nullptr;
    }
    bNodeSocket *instance_in = bke::node_find_socket(
        *reader_group.instance, SOCK_IN, UString::from_ptr_noinline(iface->identifier));
    bNodeSocket *group_in = bke::node_find_socket(
        *reader_group.group_input, SOCK_OUT, UString::from_ptr_noinline(iface->identifier));
    if (instance_in == nullptr || group_in == nullptr) {
      return nullptr;
    }
    /* A rebuild can run the same link twice (create_inputs false after a reused group). Linking an
     * already linked input again adds a duplicate edge with the same source, which the group node
     * then evaluates twice. `tosock->link` is not set until the tree is updated, so the check walks
     * the links that are actually in the tree. */
    const bool already_linked = [&]() {
      for (const bNodeLink &link : tree_.links) {
        if (link.fromnode == source_group->instance && link.fromsock == source_socket &&
            link.tonode == reader_group.instance && link.tosock == instance_in)
        {
          return true;
        }
      }
      return false;
    }();
    if (!already_linked) {
      bke::node_add_link(
          tree_, *source_group->instance, *source_socket, *reader_group.instance, *instance_in);
    }
    return group_in;
  };

  if (ref.target == PaintLayerAnchorPointTarget::Mask) {
    char name[192];
    anchor_point_socket_name(name, sizeof(name), ref.point->marker, "Mask");
    bNodeSocket *source_socket = anchor_point_instance_output(
        *source_group, name, "NodeSocketFloat");
    bNodeSocket *group_in = wire("Mask", "NodeSocketFloat", source_socket);
    if (group_in == nullptr) {
      return false;
    }
    NodeOutput scalar = {reader_group.group_input, group_in};
    r_out->color = scalar;
    r_out->coverage = scalar;
    r_out->content_alpha = scalar;
    return true;
  }

  char color_suffix[128];
  char coverage_suffix[128];
  char name[192];
  SNPRINTF(color_suffix, "Color %s", info.ui_name);
  SNPRINTF(coverage_suffix, "Coverage %s", info.ui_name);
  anchor_point_socket_name(name, sizeof(name), ref.point->marker, color_suffix);
  bNodeSocket *source_color = anchor_point_instance_output(
      *source_group, name, "NodeSocketColor");
  anchor_point_socket_name(name, sizeof(name), ref.point->marker, coverage_suffix);
  bNodeSocket *source_coverage = anchor_point_instance_output(
      *source_group, name, "NodeSocketFloat");
  if (source_color == nullptr || source_coverage == nullptr) {
    return false;
  }
  bNodeSocket *color_in = wire(color_suffix, "NodeSocketColor", source_color);
  bNodeSocket *coverage_in = wire(coverage_suffix, "NodeSocketFloat", source_coverage);
  if (color_in == nullptr || coverage_in == nullptr) {
    return false;
  }
  char suffix[128];
  r_out->color = {reader_group.group_input, color_in};
  r_out->coverage = {reader_group.group_input, coverage_in};
  if (BKE_paint_material_channel_tracks_content_alpha(eMaterialPaintChannel(channel))) {
    SNPRINTF(suffix, "Alpha %s", info.ui_name);
    anchor_point_socket_name(name, sizeof(name), ref.point->marker, suffix);
    bNodeSocket *source_alpha = anchor_point_instance_output(
        *source_group, name, "NodeSocketFloat");
    if (source_alpha != nullptr) {
      bNodeSocket *alpha_in = wire(suffix, "NodeSocketFloat", source_alpha);
      if (alpha_in != nullptr) {
        r_out->content_alpha = {reader_group.group_input, alpha_in};
      }
    }
  }
  return true;
}

KindEmitResult PaintLayersTreeBuilder::anchor_point_source_emit(const RowEmitContext &ctx)
{
  bNodeTree &tree = ctx.tree;
  KindEmitResult out;
  const PaintLayerAnchorPointRef ref = paint_layer_anchor_point_resolve(ma_, ctx.layer);
  if (ref.issue != PaintLayerAnchorPointIssue::None || ref.source_row == nullptr ||
      ref.point == nullptr)
  {
    return {};
  }
  if (ref.target == PaintLayerAnchorPointTarget::Mask) {
    /* A mask point read as content: a grey, opaque, covering fully. */
    NodeOutput mask;
    if (const AnchorPointTap *tap = anchor_point_tap_find(ctx.group, ref.point->marker, -1)) {
      mask = tap->color;
    }
    else {
      KindEmitResult linked;
      if (!this->anchor_point_reader_link(ctx.group, ctx.layer, ctx.channel, true, &linked)) {
        return {};
      }
      mask = linked.color;
    }
    if (mask.socket == nullptr) {
      return {};
    }
    Vector<bNode *> created;
    const NodeOutput color = grey_combine_add(tree, grid_, created, mask);
    if (color.node == nullptr) {
      return {};
    }
    /* The reader's nodes sit with the source row's, not in the Extra column the helper claims. */
    grid_.place(*color.node, layout::Column::Source, 0);
    bNode *one = bke::node_add_static_node(nullptr, tree, SH_NODE_VALUE);
    bNodeSocket *one_out = (one != nullptr) ? socket_out(*one, "Value") : nullptr;
    if (one_out == nullptr || one_out->default_value == nullptr) {
      if (one != nullptr) {
        bke::node_remove_node(nullptr, tree, *one, true, false);
      }
      this->nodes_discard(tree, created);
      return {};
    }
    static_cast<bNodeSocketValueFloat *>(one_out->default_value)->value = 1.0f;
    grid_.place(*one, layout::Column::Source, 1);
    out.color = color;
    out.coverage = {one, one_out};
    out.content_alpha = {one, one_out};
    return out;
  }

  if (const AnchorPointTap *tap = anchor_point_tap_find(ctx.group, ref.point->marker, ctx.channel)) {
    out.color = tap->color;
    out.coverage = tap->coverage;
    out.content_alpha = tap->alpha;
  }
  else if (!this->anchor_point_reader_link(ctx.group, ctx.layer, ctx.channel, true, &out)) {
    return {};
  }
  if (out.content_alpha.socket == nullptr) {
    /* A channel that tracks no content alpha (Normal among them) publishes none, while a
     * correction multiplies its opacity by one and drops itself without it: the slice is opaque. */
    bNode *one = bke::node_add_static_node(nullptr, tree, SH_NODE_VALUE);
    bNodeSocket *one_out = (one != nullptr) ? socket_out(*one, "Value") : nullptr;
    if (one_out == nullptr || one_out->default_value == nullptr) {
      if (one != nullptr) {
        bke::node_remove_node(nullptr, tree, *one, true, false);
      }
      return {};
    }
    static_cast<bNodeSocketValueFloat *>(one_out->default_value)->value = 1.0f;
    grid_.place(*one, layout::Column::Source, 1);
    out.content_alpha = {one, one_out};
  }
  return out;
}

NodeOutput PaintLayersTreeBuilder::anchor_point_mask_item_emit(LayerGroup &group,
                                                               const MaterialPaintLayer &item)
{
  const PaintLayerAnchorPointRef ref = paint_layer_anchor_point_resolve(ma_, item);
  if (ref.issue != PaintLayerAnchorPointIssue::None || ref.point == nullptr ||
      ref.source_row == nullptr)
  {
    return {};
  }
  if (ref.target == PaintLayerAnchorPointTarget::Mask) {
    if (const AnchorPointTap *tap = anchor_point_tap_find(group, ref.point->marker, -1)) {
      return tap->color;
    }
    KindEmitResult linked;
    if (!this->anchor_point_reader_link(group, item, PAINT_MATERIAL_CHANNEL_BASE_COLOR, true,
                                        &linked))
    {
      return {};
    }
    return linked.color;
  }
  /* A content point read as coverage: the coverage the slice lays in the channel the CPU composite
   * reads it from (the first one the source takes part in). The row's mask is built once, with the
   * first channel this row takes part in, so when that channel is not built yet the first tap the
   * point has stands in; the mask is the same for every channel. */
  const int channel = paint_layer_anchor_point_mask_read_channel(ma_, item);
  if (const AnchorPointTap *tap = anchor_point_tap_find(group, ref.point->marker, channel)) {
    return tap->coverage;
  }
  for (const AnchorPointTap &tap : anchor_point_taps_) {
    if (tap.group == &group && tap.channel >= 0 && BLI_uuid_equal(tap.point, ref.point->marker)) {
      return tap.coverage;
    }
  }
  KindEmitResult linked;
  if (!this->anchor_point_reader_link(group, item, channel, true, &linked)) {
    return {};
  }
  return linked.coverage;
}

KindEmitResult PaintLayersTreeBuilder::row_source_emit(const RowEmitContext &ctx)
{
  bNodeTree &tree = ctx.tree;
  LayerGroup &group = ctx.group;
  bNode *group_input = group.group_input;
  KindEmitResult out;

  if (ctx.folder) {
    /* The straightened result of what the folder holds. */
    out.color = {group_input, ctx.folder_color};
    out.content_alpha = {group_input, ctx.folder_alpha};
  }
  else if (ctx.adjustment) {
    /* The filter at full strength over what is below; the row's factor and blend lay it. A filter
     * changes the colour and nothing else: the alpha it lays is the one below. */
    NodeOutput filtered = {group_input, ctx.below};
    if (!this->filter_lay(tree, group, ctx.layer, ctx.channel, filtered, true)) {
      return {};
    }
    out.color = filtered;
    out.content_alpha = {group_input, ctx.below_alpha};
  }
  else if (ctx.empty_base) {
    /* An empty base: the corrections replace the colour wherever they cover, so its own is a flat
     * zero with a coverage of zero. */
    bNode *zero = bke::node_add_static_node(nullptr, tree, SH_NODE_RGB);
    bNodeSocket *zero_out = (zero != nullptr) ? socket_out(*zero, "Color") : nullptr;
    if (zero_out == nullptr) {
      return {};
    }
    if (zero_out->default_value != nullptr) {
      zero_v4(static_cast<bNodeSocketValueRGBA *>(zero_out->default_value)->value);
    }
    grid_.place(*zero, layout::Column::Source, 0);
    out.color = {zero, zero_out};

    bNode *no_coverage = bke::node_add_static_node(nullptr, tree, SH_NODE_VALUE);
    bNodeSocket *no_coverage_out = (no_coverage != nullptr) ? socket_out(*no_coverage, "Value") :
                                                              nullptr;
    if (no_coverage_out == nullptr) {
      return {};
    }
    if (no_coverage_out->default_value != nullptr) {
      static_cast<bNodeSocketValueFloat *>(no_coverage_out->default_value)->value = 0.0f;
    }
    grid_.place(*no_coverage, layout::Column::Source, 1);
    out.coverage = {no_coverage, no_coverage_out};
    out.content_alpha = out.coverage;
  }
  else if (paint_layer_kind_reads_anchor_point(ctx.layer) && !ctx.folder) {
    out = this->anchor_point_source_emit(ctx);
  }
  else if (ctx.baked_color == nullptr &&
           paint_layer_kind_has_flag(ctx.layer, PAINT_LAYER_KIND_GENERATES))
  {
    /* A mesh-map generator without its bake lays nothing in the channel: the row passes, exactly
     * what the CPU describe refuses it with (#composite_generator_describe). */
    if (!paint_layer_generator_lays(ma_, ctx.layer)) {
      return {};
    }
    /* The flag is the kind schema's word that the row generates; which generator and how is the
     * table's (#generator_source_emit). */
    out = this->generator_source_emit(ctx);
  }
  else if (ctx.baked_color == nullptr &&
           paint_layer_kind_has_flag(ctx.layer, PAINT_LAYER_KIND_READS_SOURCE))
  {
    out = this->material_source_emit(ctx);
  }
  else if (ctx.baked_color != nullptr) {
    /* The row's bake: its colour map, whose alpha is the content alpha the live row had, and the
     * shared coverage map, a grey holding `mask x opacity`. The factor the chain builds from this is
     * `visibility x coverage (x content alpha, when the live row had content of its own)`, which is
     * what the live row's factor was. */
    bNode *color_map = this->image_map_node_add(tree, *ctx.baked_color);
    bNode *coverage_map = this->image_map_node_add(tree, *ctx.layer.bake->coverage);
    bNodeSocket *color_out = (color_map != nullptr) ? socket_out(*color_map, "Color") : nullptr;
    bNodeSocket *alpha_out = (color_map != nullptr) ? socket_out(*color_map, "Alpha") : nullptr;
    bNodeSocket *coverage_out = (coverage_map != nullptr) ? socket_out(*coverage_map, "Color") :
                                                            nullptr;
    Vector<bNode *> source_nodes;
    for (bNode *node : {color_map, coverage_map}) {
      if (node != nullptr) {
        source_nodes.append(node);
      }
    }
    if (color_out == nullptr || alpha_out == nullptr || coverage_out == nullptr) {
      this->nodes_discard(tree, source_nodes);
      return {};
    }
    /* A per-object bake is one tiled image: the object's Attribute index offsets the UV into its
     * own tile. A shared (UV) bake is a plain image and keeps the UV untouched. */
    if (ctx.baked_color->source == IMA_SRC_TILED) {
      const NodeOutput tile_uv = this->bake_tile_uv_add(tree, source_nodes);
      bNodeSocket *color_vector = socket_in(*color_map, "Vector");
      bNodeSocket *coverage_vector = socket_in(*coverage_map, "Vector");
      if (tile_uv.node == nullptr || tile_uv.socket == nullptr || color_vector == nullptr ||
          coverage_vector == nullptr)
      {
        this->nodes_discard(tree, source_nodes);
        return {};
      }
      bke::node_add_link(tree, *tile_uv.node, *tile_uv.socket, *color_map, *color_vector);
      bke::node_add_link(tree, *tile_uv.node, *tile_uv.socket, *coverage_map, *coverage_vector);
    }
    grid_.place(*color_map, layout::Column::Source, 0);
    grid_.place(*coverage_map, layout::Column::Source, 1);
    out.color = {color_map, color_out};
    /* The coverage map stores the scalar in grey RGB, so the factor is the mean of the three
     * channels, exactly as the CPU reads it. */
    const NodeOutput common = this->rgb_mean_nodes_add(tree, {coverage_map, coverage_out}, source_nodes);
    if (common.socket == nullptr) {
      this->nodes_discard(tree, source_nodes);
      return {};
    }
    out.coverage = common;
    /* Multiplying the bake's colour alpha back keeps the baked factor the factor the live row
     * had; a scalar or own-colour generator baked an alpha of one, so the product is its old
     * self there. */
    const bool live_content = paint_layer_bake_color_alpha_is_coverage(ctx.layer, ctx.record);
    if (live_content) {
      const NodeOutput covered = this->multiply_nodes_add(tree, common, {color_map, alpha_out});
      if (covered.socket != nullptr) {
        out.coverage = covered;
      }
    }
    out.content_alpha = {color_map, alpha_out};
    layout::frame_add(tree, "Source", source_nodes);
  }
  else if (ctx.layer.source == MA_PAINT_LAYER_SOURCE_MESH_MAP &&
           paint_layer_mesh_map_image(ma_, ctx.layer) != nullptr)
  {
    /* A geometry map of the owning object: the material's shared atlas, sampled with Extend (the
     * CPU's bilinear resample clamps at the border), never through the row's Mapping. The atlas
     * covers fully -- its alpha is data, not painted coverage -- so the row's factor stays its
     * opacity and mask. */
    Image *atlas = paint_layer_mesh_map_image(ma_, ctx.layer);
    bNode *map = this->image_map_node_add(tree, *atlas);
    if (map == nullptr) {
      return {};
    }
    if (NodeTexImage *storage = static_cast<NodeTexImage *>(map->storage)) {
      storage->extension = SHD_IMAGE_EXTENSION_EXTEND;
    }
    grid_.place(*map, layout::Column::Source, 0);
    Vector<bNode *> source_nodes;
    source_nodes.append(map);
    NodeOutput color = {map, socket_out(*map, "Color")};
    if (color.socket == nullptr) {
      this->nodes_discard(tree, source_nodes);
      return {};
    }
    if (paint_layer_mesh_map_is_scalar(ctx.layer.mesh_map_type)) {
      /* A scalar atlas stores its value in R; spread it across RGB so a colour channel reads it
       * as grey and the CPU reads the same. */
      bNode *separate = bke::node_add_node(nullptr, tree, "ShaderNodeSeparateXYZ"_ustr);
      bNode *combine = bke::node_add_node(nullptr, tree, "ShaderNodeCombineXYZ"_ustr);
      if (separate != nullptr && combine != nullptr) {
        bNodeSocket *sep_vector = socket_in(*separate, "Vector");
        bNodeSocket *sep_x = socket_out(*separate, "X");
        bNodeSocket *combine_x = socket_in(*combine, "X");
        bNodeSocket *combine_y = socket_in(*combine, "Y");
        bNodeSocket *combine_z = socket_in(*combine, "Z");
        if (sep_vector != nullptr && sep_x != nullptr && combine_x != nullptr &&
            combine_y != nullptr && combine_z != nullptr)
        {
          separate->location[0] = map->location[0] + 80.0f;
          separate->location[1] = map->location[1];
          combine->location[0] = map->location[0] + 160.0f;
          combine->location[1] = map->location[1];
          bke::node_add_link(tree, *map, *color.socket, *separate, *sep_vector);
          bke::node_add_link(tree, *separate, *sep_x, *combine, *combine_x);
          bke::node_add_link(tree, *separate, *sep_x, *combine, *combine_y);
          bke::node_add_link(tree, *separate, *sep_x, *combine, *combine_z);
          source_nodes.append(separate);
          source_nodes.append(combine);
          color = {combine, socket_out(*combine, "Vector")};
        }
      }
    }
    out.color = color;
    /* Opaque: the content alpha is one and the atlas contributes no coverage of its own. */
    bNode *one = bke::node_add_static_node(nullptr, tree, SH_NODE_VALUE);
    bNodeSocket *one_out = (one != nullptr) ? socket_out(*one, "Value") : nullptr;
    if (one == nullptr || one_out == nullptr || one_out->default_value == nullptr) {
      this->nodes_discard(tree, source_nodes);
      return {};
    }
    static_cast<bNodeSocketValueFloat *>(one_out->default_value)->value = 1.0f;
    grid_.place(*one, layout::Column::Source, 2);
    source_nodes.append(one);
    out.content_alpha = {one, one_out};
    layout::frame_add(tree, "Source", source_nodes);
  }
  else if (ctx.record != nullptr && ctx.record->image != nullptr) {
    /* A map covers by its own alpha, so a texel it leaves transparent shows what is below. */
    bNode *map = this->image_map_node_add(tree, *ctx.record->image);
    if (map == nullptr) {
      return {};
    }
    /* Which map this node shows, so swapping the row's image is a pointer write (see
     * #paint_layers_maps_sync) instead of a rebuild: an Image Texture against another Image
     * Texture is the same node. */
    map_node_key_set(*map, ctx.layer, ctx.channel);
    /* Why grid: the row source opens the Source column at the origin. */
    grid_.place(*map, layout::Column::Source, 0);
    Vector<bNode *> source_nodes;
    source_nodes.append(map);
    const MapRead read = this->map_read_apply(tree, ctx.layer, *map, source_nodes, ctx.channel);
    if (read.color.socket == nullptr || read.alpha.socket == nullptr) {
      this->nodes_discard(tree, source_nodes);
      return {};
    }
    out.color = read.color;
    if (ctx.channel == PAINT_MATERIAL_CHANNEL_NORMAL && out.color.socket != nullptr &&
        !read.projected && (ctx.record->flag & MA_PAINT_LAYER_CHANNEL_NORMAL_DIRECTX) != 0)
    {
      /* A DirectX map has its green pointing down; the Normal Map node reads OpenGL, so the green
       * is flipped in nodes the user can see in the Shader Editor. Alpha stays the map's. Done
       * before the remap below, which expects OpenGL vectors, as the composite and the GPU
       * preview do. A projected read flips inside #map_read_apply instead, where the frame
       * conversion consumes the stored vectors. */
      const NodeOutput flipped = this->normal_green_flip_nodes_add(
          tree, out.color, source_nodes);
      if (flipped.node != nullptr) {
        out.color = flipped;
      }
    }
    if (read.mapped && ctx.channel == PAINT_MATERIAL_CHANNEL_NORMAL &&
        out.color.socket != nullptr) {
      /* The Mapping moved only the read point; the tangent-space vectors follow it. The row's own
       * chain's inverse acts first, then the transform effects' in reverse list order: the
       * composition the CPU resample applies to the same steps. */
      out.color = this->normal_remap_add(tree, ctx.layer, out.color, &source_nodes);
      out.color = this->transform_normal_remap_apply(tree, ctx.layer, out.color, &source_nodes);
    }
    /* A projected read has already re-expressed its vectors inside #map_read_apply (it needs the
     * stored vectors, not the re-expressed ones); nothing follows it here. */
    if (out.color.socket != nullptr &&
        paint_layer_map_encoding_get(*ctx.record) != MA_PAINT_LAYER_MAP_ENCODING_CHANNEL)
    {
      /* What the map stores (a glossiness, a specular colour) read as the channel's value, in
       * nodes the user sees: the CPU composite and the GPU preview run the same formulas where
       * they read the map. */
      const NodeOutput converted = this->map_encoding_nodes_add(
          tree, *ctx.record, out.color, source_nodes);
      if (converted.node != nullptr) {
        out.color = converted;
      }
    }
    /* The spec-gloss packing leaves the coverage unwired: the map's alpha is glossiness data, not
     * coverage, and the row covers by its opacity and mask alone, as the CPU and GPU descriptions
     * say with `color_alpha_coverage = false`. An unwired coverage is the factor's one. */
    if (!paint_layer_map_alpha_is_data(ctx.record)) {
      /* A clipping UV wrap or the projection frame takes the part outside out of the coverage, and
       * with it the content alpha, which starts from the coverage. The transform effects clip the
       * same way, each over its own chain's lookup, exactly as the CPU's per-step clip does. */
      out.coverage = this->mapping_clip_alpha(tree, ctx.layer, read.alpha, source_nodes);
      /* A projected row's steps already clipped inside #map_read_apply, over their own per-face
       * chains: the UV chains of the effects do not exist for it. */
      if (!read.projected) {
        for (const MaterialPaintLayer *effect :
             BKE_paint_layers_active_uv_transform_effects(ma_, ctx.layer))
        {
          out.coverage = this->mapping_clip_alpha(tree, *effect, out.coverage, source_nodes);
        }
      }
      out.content_alpha = out.coverage;
    }
    layout::frame_add(tree, "Source", source_nodes);
  }
  else {
    /* The constant the row's group takes as an input; it covers fully, and its alpha is an input
     * of its own. */
    bNodeTreeInterfaceSocket *const *fill_iface = nullptr;
    if (Map<int, bNodeTreeInterfaceSocket *> *by_channel = fill_inputs_.lookup_ptr(&ctx.layer)) {
      fill_iface = by_channel->lookup_ptr(ctx.channel);
    }
    if (fill_iface == nullptr) {
      return {};
    }
    out.color = {group_input, group_input_socket(group, **fill_iface)};
    if (Map<int, bNodeTreeInterfaceSocket *> *alpha_by_channel = fill_alpha_inputs_.lookup_ptr(
            &ctx.layer))
    {
      if (bNodeTreeInterfaceSocket **alpha_iface = alpha_by_channel->lookup_ptr(ctx.channel)) {
        out.content_alpha = {group_input, group_input_socket(group, **alpha_iface)};
      }
    }
  }

  if (out.color.socket == nullptr) {
    return {};
  }
  /* A channel that tracks a content alpha needs the kind to have one; the rest has none. */
  if (!ctx.track_alpha) {
    out.content_alpha = {};
  }
  else if (out.content_alpha.socket == nullptr) {
    return {};
  }
  return out;
}

RowResult PaintLayersTreeBuilder::build_row(const MaterialPaintLayer &layer,
                                            LayerGroup &group,
                                            const int channel,
                                            const bool isolated)
{
  bNodeTree &tree = *group.tree;
  bNode *group_input = group.group_input;
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
      eMaterialPaintChannel(channel));
  bNodeTreeInterfaceSocket *coverage_iface = nullptr;
  const MaterialPaintLayerChannel *record = paint_layer_channel_find(layer, channel);
  /* A row whose bake stands in is built from the bake's maps alone: it holds nothing it would lay
   * itself, so it is built like a leaf whatever it is. A bake of the row's *content* alone (a row
   * carrying a CPU-computed effect) is the one exception: its mask stays live over the map, exactly
   * as the CPU composite lays it. */
  Image *baked_color = nullptr;
  const bool substituted = paint_layer_row_baked_channel(ma_, layer, channel, &baked_color);
  const bool content_bake =
      substituted && paint_layer_bake_scope(layer, false) == PaintLayerBakeScope::ContentOnly;
  /* The row's mask is exposed once, for the viewport's Mask pass. A bake of the whole row already
   * holds its mask inside, so such a row keeps no separate mask output. */
  if (!substituted || content_bake) {
    this->mask_output_ensure(group, layer);
  }
  /* A Material row is laid like a painted row whose content is what its source supplies in the
   * channel: it keeps its corrections and its mask, which the bake of a subtree would have held.
   */
  const bool material_source = !substituted && paint_layer_row_reads_source(ma_, layer, channel);
  /* An Anchor Point Reader lays the slice its point publishes, with its own opacity and blend. */
  const bool anchor_point_source = !substituted && paint_layer_kind_reads_anchor_point(layer) &&
                                   paint_layer_row_reads_anchor_point(ma_, layer, channel);
  /* A folder owns no record: its source is the isolated result of what it holds. */
  const bool folder = BKE_paint_layers_is_folder(layer) && !substituted;
  /* A Paint row with no map and no value alpha takes part only for the corrections laid over it:
   * its own content covers nothing. */
  const bool empty_base = !folder && !substituted && paint_layer_row_empty_base(ma_, layer, channel);
  /* An adjustment changes the stack below it, so it has no source of its own. Inside an isolating
   * folder the accumulation is pre-multiplied and partly covered, which a filter of the colour
   * cannot read; the row is left out there, as the CPU composite leaves it out. */
  const bool adjustment = paint_layer_adjustment_acts(ma_, layer, channel);
  if (adjustment && isolated) {
    return {};
  }
  if (record == nullptr && !folder && !empty_base && !adjustment && !substituted &&
      !material_source && !anchor_point_source)
  {
    return {};
  }

  /* The group's contract for this channel: what is below, and the row laid over it. */
  char socket_name[192];
  SNPRINTF(socket_name, "Below %s", info.ui_name);
  bNodeTreeInterfaceSocket *below_iface = layer_group_add_socket(
      group, socket_name, "NodeSocketColor", NODE_INTERFACE_SOCKET_INPUT);
  SNPRINTF(socket_name, "Result %s", info.ui_name);
  bNodeTreeInterfaceSocket *result_iface = layer_group_add_socket(
      group, socket_name, "NodeSocketColor", NODE_INTERFACE_SOCKET_OUTPUT);
  if (below_iface == nullptr || result_iface == nullptr) {
    return {};
  }
  bNodeSocket *below = bke::node_find_socket(
      *group_input, SOCK_OUT, UString::from_ptr_noinline(below_iface->identifier));
  bNodeSocket *result_out = bke::node_find_socket(
      *group.group_output, SOCK_IN, UString::from_ptr_noinline(result_iface->identifier));
  if (below == nullptr || result_out == nullptr) {
    return {};
  }

  /* Inside a folder the contract carries the coverage next to the colour. */
  bNodeTreeInterfaceSocket *below_coverage_iface = nullptr;
  bNodeTreeInterfaceSocket *result_coverage_iface = nullptr;
  bNodeSocket *below_coverage = nullptr;
  bNodeSocket *result_coverage_out = nullptr;
  if (isolated) {
    SNPRINTF(socket_name, "Below Coverage %s", info.ui_name);
    below_coverage_iface = layer_group_add_socket(
        group, socket_name, "NodeSocketFloat", NODE_INTERFACE_SOCKET_INPUT);
    SNPRINTF(socket_name, "Result Coverage %s", info.ui_name);
    result_coverage_iface = layer_group_add_socket(
        group, socket_name, "NodeSocketFloat", NODE_INTERFACE_SOCKET_OUTPUT);
    if (below_coverage_iface == nullptr || result_coverage_iface == nullptr) {
      return {};
    }
    below_coverage = bke::node_find_socket(
        *group_input, SOCK_OUT, UString::from_ptr_noinline(below_coverage_iface->identifier));
    result_coverage_out = bke::node_find_socket(
        *group.group_output, SOCK_IN, UString::from_ptr_noinline(result_coverage_iface->identifier));
    if (below_coverage == nullptr || result_coverage_out == nullptr) {
      return {};
    }
  }

  /* A folder takes the straightened result of its contents and the coverage they accumulated. */
  bNodeTreeInterfaceSocket *folder_color_iface = nullptr;
  bNodeTreeInterfaceSocket *folder_coverage_iface = nullptr;
  bNodeSocket *folder_color = nullptr;
  bNodeSocket *folder_coverage = nullptr;
  if (folder) {
    SNPRINTF(socket_name, "Folder Color %s", info.ui_name);
    folder_color_iface = layer_group_add_socket(
        group, socket_name, "NodeSocketColor", NODE_INTERFACE_SOCKET_INPUT);
    SNPRINTF(socket_name, "Folder Coverage %s", info.ui_name);
    folder_coverage_iface = layer_group_add_socket(
        group, socket_name, "NodeSocketFloat", NODE_INTERFACE_SOCKET_INPUT);
    if (folder_color_iface == nullptr || folder_coverage_iface == nullptr) {
      return {};
    }
    folder_color = bke::node_find_socket(
        *group_input, SOCK_OUT, UString::from_ptr_noinline(folder_color_iface->identifier));
    folder_coverage = bke::node_find_socket(
        *group_input, SOCK_OUT, UString::from_ptr_noinline(folder_coverage_iface->identifier));
    if (folder_color == nullptr || folder_coverage == nullptr) {
      return {};
    }
  }

  /* The content alpha of a channel that tracks one rides next to the colour: what is below, and the
   * row laid over it. Inside a folder it is pre-multiplied like the colour (`P_a`), and a folder
   * takes the straightened alpha of what it holds. See #BKE_paint_material_channel_tracks_content_alpha
   * for what the quantity is for. */
  const bool track_alpha = BKE_paint_material_channel_tracks_content_alpha(
      eMaterialPaintChannel(channel));
  bNodeTreeInterfaceSocket *below_alpha_iface = nullptr;
  bNodeTreeInterfaceSocket *result_alpha_iface = nullptr;
  bNodeTreeInterfaceSocket *folder_alpha_iface = nullptr;
  bNodeSocket *below_alpha = nullptr;
  bNodeSocket *result_alpha_out = nullptr;
  bNodeSocket *folder_alpha = nullptr;
  if (track_alpha) {
    SNPRINTF(socket_name, "Below Content Alpha %s", info.ui_name);
    below_alpha_iface = layer_group_add_socket(
        group, socket_name, "NodeSocketFloat", NODE_INTERFACE_SOCKET_INPUT);
    SNPRINTF(socket_name, "Result Content Alpha %s", info.ui_name);
    result_alpha_iface = layer_group_add_socket(
        group, socket_name, "NodeSocketFloat", NODE_INTERFACE_SOCKET_OUTPUT);
    if (below_alpha_iface == nullptr || result_alpha_iface == nullptr) {
      return {};
    }
    below_alpha = bke::node_find_socket(
        *group_input, SOCK_OUT, UString::from_ptr_noinline(below_alpha_iface->identifier));
    result_alpha_out = bke::node_find_socket(
        *group.group_output, SOCK_IN, UString::from_ptr_noinline(result_alpha_iface->identifier));
    if (folder) {
      SNPRINTF(socket_name, "Folder Content Alpha %s", info.ui_name);
      folder_alpha_iface = layer_group_add_socket(
          group, socket_name, "NodeSocketFloat", NODE_INTERFACE_SOCKET_INPUT);
      if (folder_alpha_iface == nullptr) {
        return {};
      }
      folder_alpha = bke::node_find_socket(
          *group_input, SOCK_OUT, UString::from_ptr_noinline(folder_alpha_iface->identifier));
    }
    if (below_alpha == nullptr || result_alpha_out == nullptr ||
        (folder && folder_alpha == nullptr))
    {
      return {};
    }
  }

  /* What the row's own kind lays: its colour, the coverage that colour has and, in a channel that
   * tracks one, its content alpha. The one place that tells the kinds apart for a row. */
  RowEmitContext emit_context{tree,
                              group,
                              layer,
                              channel,
                              folder,
                              adjustment,
                              empty_base,
                              track_alpha,
                              record,
                              below,
                              below_alpha,
                              folder_color,
                              folder_alpha,
                              baked_color};
  const KindEmitResult emitted = this->row_source_emit(emit_context);
  if (emitted.color.socket == nullptr) {
    return {};
  }
  bNode *source_node = emitted.color.node;
  bNodeSocket *source = emitted.color.socket;
  NodeOutput row_coverage = emitted.coverage;
  NodeOutput content_alpha = emitted.content_alpha;

  /* Content corrections lay their maps over the colour before the row's own blend, and raise the
   * coverage the row lays with. A folder's colour is the straightened result of what it holds and
   * its coverage what that accumulated, so the correction works on those two exactly as it does on
   * a row's map and alpha. */
  NodeOutput folder_cover = {group_input, folder_coverage};
  {
    NodeOutput content = {source_node, source};
    NodeOutput &coverage_in_out = folder ? folder_cover : row_coverage;
    /* The bake already holds the corrections laid over the row. */
    for (const MaterialPaintLayer &effect : layer.effects) {
      if (substituted) {
        break;
      }
      if (paint_layer_kind_is_anchor_point_marker(effect)) {
        /* Publish the content after the corrections above the marker: the tap is the row's slice
         * and is emitted whether or not the row itself is visible. */
        if (paint_layer_anchor_point_is_read(ma_, effect.marker)) {
          this->anchor_point_content_tap_add(tree,
                                             group,
                                             effect,
                                             channel,
                                             content,
                                             coverage_in_out,
                                             track_alpha ? content_alpha : NodeOutput{});
        }
        continue;
      }
      this->correction_lay(tree,
                           group,
                           effect,
                           channel,
                           content,
                           coverage_in_out,
                           track_alpha ? &content_alpha : nullptr);
    }
    source_node = content.node;
    source = content.socket;
  }

  /* The factor is the row's opacity times its content coverage. A constant covers by its opacity
   * alone. */
  bNode *factor_node = nullptr;
  bNodeSocket *factor = nullptr;
  if (Map<int, bNodeTreeInterfaceSocket *> *by_channel = opacity_inputs_.lookup_ptr(&layer)) {
    if (bNodeTreeInterfaceSocket **opacity_iface = by_channel->lookup_ptr(channel)) {
      factor_node = group_input;
      factor = group_input_socket(group, **opacity_iface);
    }
  }
  if (row_coverage.socket != nullptr) {
    if (factor == nullptr) {
      factor_node = row_coverage.node;
      factor = row_coverage.socket;
    }
    else {
      const NodeOutput product = this->multiply_nodes_add(
          tree, {factor_node, factor}, row_coverage);
      if (product.node != nullptr) {
        factor_node = product.node;
        factor = product.socket;
      }
    }
  }

  /* A folder covers by the coverage its contents accumulated: where nothing of them reaches, the
   * folder shows what is below however opaque its own factor is. */
  if (folder) {
    if (factor == nullptr) {
      factor_node = folder_cover.node;
      factor = folder_cover.socket;
    }
    else {
      const NodeOutput product = this->multiply_nodes_add(
          tree, {factor_node, factor}, folder_cover);
      if (product.node != nullptr) {
        factor_node = product.node;
        factor = product.socket;
      }
    }
  }

  /* The row's mask lays its own factor over the row's, the same for every channel. */
  /* The bake of a whole row holds its mask too, so it is laid once, not twice; a bake of the content
   * alone does not, and the mask is laid here over it. */
  const NodeOutput mask = (substituted && !content_bake) ?
                              NodeOutput{} :
                              this->mask_factor_ensure(tree, group, layer);
  if (mask.node != nullptr) {
    if (factor == nullptr) {
      factor_node = mask.node;
      factor = mask.socket;
    }
    else {
      const NodeOutput product = this->multiply_nodes_add(tree, {factor_node, factor}, mask);
      if (product.node != nullptr) {
        factor_node = product.node;
        factor = product.socket;
      }
    }
  }

  /* The object mask is one more factor, the same place the row's mask acts: a hidden row is exactly
   * a row at zero opacity. The CPU composite knows no object, so it stays as the visible case. */
  const NodeOutput object_visible = this->object_mask_visible_ensure(tree, layer);
  if (object_visible.node != nullptr) {
    if (factor == nullptr) {
      factor_node = object_visible.node;
      factor = object_visible.socket;
    }
    else {
      const NodeOutput product = this->multiply_nodes_add(
          tree, {factor_node, factor}, object_visible);
      if (product.node != nullptr) {
        factor_node = product.node;
        factor = product.socket;
      }
    }
  }

  /* A Compare Height record decides the row's visibility everywhere else: where its height lost,
   * nothing of the row shows in any channel. The won mask was built by the Height pass, which the
   * build runs before every other channel (see #build), so it is already there. */
  if (channel != PAINT_MATERIAL_CHANNEL_HEIGHT) {
    if (const NodeOutput *won = height_won_.lookup_ptr(&layer)) {
      if (won->socket != nullptr) {
        if (factor == nullptr) {
          factor_node = won->node;
          factor = won->socket;
        }
        else {
          const NodeOutput product = this->multiply_nodes_add(tree, {factor_node, factor}, *won);
          if (product.node != nullptr) {
            factor_node = product.node;
            factor = product.socket;
          }
        }
      }
    }
  }

  /* A channel that publishes a blend-independent coverage exposes what this row lays: its factor.
   * The root chain accumulates that as `a' = a + f * (1 - a)`. A folder's factor already holds the
   * coverage of what it contains, so the same expression serves it. */
  if (channel_tracks_coverage(channel)) {
    char coverage_name[192];
    SNPRINTF(coverage_name, "Coverage %s", info.ui_name);
    coverage_iface = layer_group_add_socket(
        group, coverage_name, "NodeSocketFloat", NODE_INTERFACE_SOCKET_OUTPUT);
    bNodeSocket *coverage_out =
        (coverage_iface != nullptr && coverage_iface->identifier != nullptr) ?
            bke::node_find_socket(*group.group_output,
                                  SOCK_IN,
                                  UString::from_ptr_noinline(coverage_iface->identifier)) :
            nullptr;
    if (coverage_out == nullptr) {
      return {};
    }
    bNode *cover_source = factor_node;
    bNodeSocket *cover_socket = factor;
    if (cover_source == nullptr || cover_socket == nullptr) {
      /* No factor at all: the row covers fully. */
      cover_source = bke::node_add_static_node(nullptr, tree, SH_NODE_VALUE);
      cover_socket = (cover_source != nullptr) ? socket_out(*cover_source, "Value") : nullptr;
      if (cover_socket == nullptr) {
        return {};
      }
      if (cover_socket->default_value != nullptr) {
        static_cast<bNodeSocketValueFloat *>(cover_socket->default_value)->value = 1.0f;
      }
      grid_.place_extra(*cover_source);
    }
    bke::node_add_link(
        tree, *cover_source, *cover_socket, *group.group_output, *coverage_out);
  }

  /* The blend over Below. Normal combines two tangent-space maps rather than interpolating their
   * encoded values, which would flatten the relief; everything else uses the channel's blend. A
   * Height record whose effective mode is not Inherit takes the delta-space chain instead of a
   * Mix. */
  const int height_blend =
      (channel == PAINT_MATERIAL_CHANNEL_HEIGHT) ?
          BKE_paint_layers_channel_height_blend_effective(layer, channel) :
          int(MA_PAINT_LAYER_HEIGHT_BLEND_INHERIT);
  const BlendNode blend =
      (height_blend == MA_PAINT_LAYER_HEIGHT_BLEND_INHERIT) ?
          this->blend_node_add(
              tree,
              layer,
              channel,
              BKE_paint_layers_blend_to_ramp(eMaterialPaintLayerBlend(
                  BKE_paint_layers_channel_blend_effective(layer, channel)))) :
          BlendNode{};
  if (height_blend == MA_PAINT_LAYER_HEIGHT_BLEND_INHERIT && blend.node == nullptr) {
    return {};
  }
  if (!isolated) {
    NodeOutput laid;
    if (height_blend != MA_PAINT_LAYER_HEIGHT_BLEND_INHERIT) {
      laid = this->height_blend_chain_add(tree,
                                          group,
                                          layer,
                                          {group_input, below},
                                          {source_node, source},
                                          {factor_node, factor},
                                          height_blend);
      if (laid.socket == nullptr) {
        return {};
      }
    }
    else {
      blend_inputs_link(tree,
                        blend,
                        {group_input, below},
                        {source_node, source},
                        {factor_node, factor});
      laid = {blend.node, blend.result};
    }
    bke::node_add_link(tree, *laid.node, *laid.socket, *group.group_output, *result_out);
    if (height_blend == MA_PAINT_LAYER_HEIGHT_BLEND_INHERIT) {
      Vector<bNode *> blend_nodes;
      blend_nodes.append(blend.node);
      layout::frame_add(tree, "Blend", blend_nodes);
    }
  }
  else {
    /* Inside a folder `below` is the pre-multiplied accumulation `P` and `below_coverage` its
     * coverage `a`. With `S = P / a` the straight colour so far and `f` this row's factor:
     *   c_eff = lerp(c, blend(S, c), a)   (where nothing is below yet the row is its own colour)
     *   P'    = lerp(P, c_eff, f)
     *   a'    = lerp(a, 1, f)
     * which is what the CPU's isolated accumulation computes row by row. */
    bNode *divide = bke::node_add_node(nullptr, tree, "ShaderNodeVectorMath"_ustr);
    bNode *c_eff = mix_node_add(tree, MA_RAMP_BLEND, 0.0f, 0.0f);
    bNode *premul = mix_node_add(tree, MA_RAMP_BLEND, 0.0f, 0.0f);
    bNode *coverage = mix_float_node_add(tree);
    if (divide == nullptr || c_eff == nullptr || premul == nullptr || coverage == nullptr) {
      return {};
    }
    divide->custom1 = NODE_VECTOR_MATH_DIVIDE;
    grid_.place(*divide, layout::Column::Output, 7);
    grid_.place(*c_eff, layout::Column::Output, 8);
    grid_.place(*premul, layout::Column::Output, 9);
    grid_.place(*coverage, layout::Column::Output, 10);

    bNodeSocket *divide_a = socket_in(*divide, "Vector");
    bNodeSocket *divide_b = socket_in(*divide, "Vector_001");
    bNodeSocket *divide_out = socket_out(*divide, "Vector");
    bNodeSocket *eff_a = socket_in(*c_eff, "A_Color");
    bNodeSocket *eff_b = socket_in(*c_eff, "B_Color");
    bNodeSocket *eff_fac = socket_in(*c_eff, "Factor_Float");
    bNodeSocket *eff_out = socket_out(*c_eff, "Result_Color");
    bNodeSocket *premul_a = socket_in(*premul, "A_Color");
    bNodeSocket *premul_b = socket_in(*premul, "B_Color");
    bNodeSocket *premul_fac = socket_in(*premul, "Factor_Float");
    bNodeSocket *premul_out = socket_out(*premul, "Result_Color");
    bNodeSocket *cover_a = socket_in(*coverage, "A_Float");
    bNodeSocket *cover_b = socket_in(*coverage, "B_Float");
    bNodeSocket *cover_fac = socket_in(*coverage, "Factor_Float");
    bNodeSocket *cover_out = socket_out(*coverage, "Result_Float");
    const std::array<const bNodeSocket *, 16> sockets = {divide_a,
                                                         divide_b,
                                                         divide_out,
                                                         eff_a,
                                                         eff_b,
                                                         eff_fac,
                                                         eff_out,
                                                         premul_a,
                                                         premul_b,
                                                         premul_fac,
                                                         premul_out,
                                                         cover_a,
                                                         cover_b,
                                                         cover_fac,
                                                         cover_out,
                                                         below_coverage};
    if (std::find(sockets.begin(), sockets.end(), nullptr) != sockets.end()) {
      return {};
    }

    bke::node_add_link(tree, *group_input, *below, *divide, *divide_a);
    bke::node_add_link(tree, *group_input, *below_coverage, *divide, *divide_b);
    /* The row blends over the straightened accumulation at full factor; the factor is applied
     * after, to the whole colour. A Height chain takes the same straightened below. */
    NodeOutput blended = {};
    if (height_blend != MA_PAINT_LAYER_HEIGHT_BLEND_INHERIT) {
      blended = this->height_blend_chain_add(tree,
                                             group,
                                             layer,
                                             {divide, divide_out},
                                             {source_node, source},
                                             {},
                                             height_blend);
      if (blended.socket == nullptr) {
        return {};
      }
    }
    else {
      blend_inputs_link(tree, blend, {divide, divide_out}, {source_node, source}, {});
      blended = {blend.node, blend.result};
    }
    bke::node_add_link(tree, *source_node, *source, *c_eff, *eff_a);
    bke::node_add_link(tree, *blended.node, *blended.socket, *c_eff, *eff_b);
    bke::node_add_link(tree, *group_input, *below_coverage, *c_eff, *eff_fac);

    bke::node_add_link(tree, *group_input, *below, *premul, *premul_a);
    bke::node_add_link(tree, *c_eff, *eff_out, *premul, *premul_b);
    bke::node_add_link(tree, *group_input, *below_coverage, *coverage, *cover_a);
    static_cast<bNodeSocketValueFloat *>(cover_b->default_value)->value = 1.0f;
    if (factor != nullptr) {
      bke::node_add_link(tree, *factor_node, *factor, *premul, *premul_fac);
      bke::node_add_link(tree, *factor_node, *factor, *coverage, *cover_fac);
    }
    else {
      /* No factor at all: the row covers fully. */
      static_cast<bNodeSocketValueFloat *>(premul_fac->default_value)->value = 1.0f;
      static_cast<bNodeSocketValueFloat *>(cover_fac->default_value)->value = 1.0f;
    }
    bke::node_add_link(tree, *premul, *premul_out, *group.group_output, *result_out);
    bke::node_add_link(
        tree, *coverage, *cover_out, *group.group_output, *result_coverage_out);

    Vector<bNode *> blend_nodes = {blend.node, divide, c_eff, premul, coverage};
    if (height_blend != MA_PAINT_LAYER_HEIGHT_BLEND_INHERIT) {
      /* The height chain adds its own frame; the Mix it stands in for is not there. Order of the
       * rest does not matter to the frame, so the cheap removal is fine. */
      blend_nodes.remove_and_reorder(0);
    }
    layout::frame_add(tree, "Isolated Blend", blend_nodes);
  }

  /* The content alpha follows the colour by the same model, as a scalar: a Mix row lays its alpha
   * by the row's factor, every other blend keeps the alpha below, exactly as the CPU's `ramp_blend`
   * treats the fourth component. Inside a folder it is accumulated pre-multiplied like `P`, with
   * `S_a = P_a / a` where a blend other than Mix reads the straight alpha below. Both models are
   * built and the row's Is Mix input picks one, so a blend edit is a value, not a new shape. */
  bNodeSocket *blend_is_mix_socket = nullptr;
  if (track_alpha) {
    if (Map<int, bNodeTreeInterfaceSocket *> *by_channel = blend_mix_inputs_.lookup_ptr(&layer)) {
      if (bNodeTreeInterfaceSocket **input = by_channel->lookup_ptr(channel)) {
        blend_is_mix_socket = group_input_socket(group, **input);
      }
    }
    if (blend_is_mix_socket == nullptr) {
      return {};
    }
    Vector<bNode *> alpha_nodes;
    /* `mix(a, b, fac)` as a float Mix node; an empty \a fac covers fully. */
    const auto alpha_mix = [&](const NodeOutput a,
                               const NodeOutput b,
                               const NodeOutput fac) -> NodeOutput {
      bNode *node = mix_float_node_add(tree);
      bNodeSocket *a_in = (node != nullptr) ? socket_in(*node, "A_Float") : nullptr;
      bNodeSocket *b_in = (node != nullptr) ? socket_in(*node, "B_Float") : nullptr;
      bNodeSocket *fac_in = (node != nullptr) ? socket_in(*node, "Factor_Float") : nullptr;
      bNodeSocket *out = (node != nullptr) ? socket_out(*node, "Result_Float") : nullptr;
      if (a_in == nullptr || b_in == nullptr || fac_in == nullptr || out == nullptr ||
          a.socket == nullptr || b.socket == nullptr)
      {
        if (node != nullptr) {
          bke::node_remove_node(nullptr, tree, *node, true, false);
        }
        return {};
      }
      grid_.place_extra(*node);
      bke::node_add_link(tree, *a.node, *a.socket, *node, *a_in);
      bke::node_add_link(tree, *b.node, *b.socket, *node, *b_in);
      if (fac.socket != nullptr) {
        bke::node_add_link(tree, *fac.node, *fac.socket, *node, *fac_in);
      }
      else if (fac_in->default_value != nullptr) {
        static_cast<bNodeSocketValueFloat *>(fac_in->default_value)->value = 1.0f;
      }
      alpha_nodes.append(node);
      return {node, out};
    };
    const NodeOutput below_a = {group_input, below_alpha};
    const NodeOutput row_factor = {factor_node, factor};
    const NodeOutput is_mix = {group_input, blend_is_mix_socket};
    NodeOutput result_a;
    if (!isolated) {
      /* Mix lays the row's alpha by the row's factor; every other mode keeps the alpha below. */
      const NodeOutput mixed_a = alpha_mix(below_a, content_alpha, row_factor);
      result_a = alpha_mix(below_a, mixed_a, is_mix);
    }
    else {
      const NodeOutput below_cov = {group_input, below_coverage};
      /* c_eff_a = lerp(c_a, S_a, a): the straight alpha below shows where the row covers. */
      const NodeOutput straight_a = math_node_add(
          tree, grid_, alpha_nodes, NODE_MATH_DIVIDE, below_a, below_cov);
      const NodeOutput kept_a = alpha_mix(content_alpha, straight_a, below_cov);
      const NodeOutput lay_a = alpha_mix(kept_a, content_alpha, is_mix);
      result_a = alpha_mix(below_a, lay_a, row_factor);
    }
    if (result_a.socket == nullptr) {
      return {};
    }
    bke::node_add_link(
        tree, *result_a.node, *result_a.socket, *group.group_output, *result_alpha_out);
    if (!alpha_nodes.is_empty()) {
      layout::frame_add(tree, "Content Alpha", alpha_nodes);
    }
  }

  RowResult result;
  result.valid = true;
  result.instance = group.instance;
  result.below = bke::node_find_socket(
      *group.instance, SOCK_IN, UString::from_ptr_noinline(below_iface->identifier));
  result.result = bke::node_find_socket(
      *group.instance, SOCK_OUT, UString::from_ptr_noinline(result_iface->identifier));
  if (result.below == nullptr || result.result == nullptr) {
    return {};
  }
  if (coverage_iface != nullptr) {
    result.coverage_factor = bke::node_find_socket(
        *group.instance, SOCK_OUT, UString::from_ptr_noinline(coverage_iface->identifier));
    if (result.coverage_factor == nullptr) {
      return {};
    }
  }
  if (isolated) {
    result.below_coverage = bke::node_find_socket(
        *group.instance, SOCK_IN, UString::from_ptr_noinline(below_coverage_iface->identifier));
    result.result_coverage = bke::node_find_socket(
        *group.instance, SOCK_OUT, UString::from_ptr_noinline(result_coverage_iface->identifier));
    if (result.below_coverage == nullptr || result.result_coverage == nullptr) {
      return {};
    }
  }
  if (folder) {
    result.folder_color = bke::node_find_socket(
        *group.instance, SOCK_IN, UString::from_ptr_noinline(folder_color_iface->identifier));
    result.folder_coverage = bke::node_find_socket(
        *group.instance, SOCK_IN, UString::from_ptr_noinline(folder_coverage_iface->identifier));
    if (result.folder_color == nullptr || result.folder_coverage == nullptr) {
      return {};
    }
  }
  if (track_alpha) {
    result.below_alpha = bke::node_find_socket(
        *group.instance, SOCK_IN, UString::from_ptr_noinline(below_alpha_iface->identifier));
    result.result_alpha = bke::node_find_socket(
        *group.instance, SOCK_OUT, UString::from_ptr_noinline(result_alpha_iface->identifier));
    if (result.below_alpha == nullptr || result.result_alpha == nullptr) {
      return {};
    }
    if (folder) {
      result.folder_alpha = bke::node_find_socket(
          *group.instance, SOCK_IN, UString::from_ptr_noinline(folder_alpha_iface->identifier));
      if (result.folder_alpha == nullptr) {
        return {};
      }
    }
  }
  built_channels_.lookup_or_add_default(&layer).add(channel);
  return result;
}

RowResult PaintLayersTreeBuilder::row_link_reused(const MaterialPaintLayer &layer,
                                                  LayerGroup &group,
                                                  const int channel,
                                                  const bool isolated)
{
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
      eMaterialPaintChannel(channel));
  char socket_name[192];
  SNPRINTF(socket_name, "Below %s", info.ui_name);
  bNodeTreeInterfaceSocket *below_iface = layer_group_socket_find(
      group, socket_name, "NodeSocketColor", true);
  SNPRINTF(socket_name, "Result %s", info.ui_name);
  bNodeTreeInterfaceSocket *result_iface = layer_group_socket_find(
      group, socket_name, "NodeSocketColor", false);
  if (below_iface == nullptr || result_iface == nullptr) {
    return {};
  }
  RowResult result;
  result.valid = true;
  result.instance = group.instance;
  result.below = bke::node_find_socket(
      *group.instance, SOCK_IN, UString::from_ptr_noinline(below_iface->identifier));
  result.result = bke::node_find_socket(
      *group.instance, SOCK_OUT, UString::from_ptr_noinline(result_iface->identifier));
  if (result.below == nullptr || result.result == nullptr) {
    return {};
  }
  /* The same extra sockets build_row adds, found by the names it gives them. */
  const auto instance_input = [&](const char *prefix, const StringRef type, const bool input)
      -> bNodeSocket * {
    SNPRINTF(socket_name, "%s %s", prefix, info.ui_name);
    bNodeTreeInterfaceSocket *iface = layer_group_socket_find(group, socket_name, type, input);
    if (iface == nullptr) {
      return nullptr;
    }
    return bke::node_find_socket(
        *group.instance, input ? SOCK_IN : SOCK_OUT, UString::from_ptr_noinline(iface->identifier));
  };
  if (isolated) {
    result.below_coverage = instance_input("Below Coverage", "NodeSocketFloat", true);
    result.result_coverage = instance_input("Result Coverage", "NodeSocketFloat", false);
    if (result.below_coverage == nullptr || result.result_coverage == nullptr) {
      return {};
    }
  }
  if (channel_tracks_coverage(channel)) {
    result.coverage_factor = instance_input("Coverage", "NodeSocketFloat", false);
    if (result.coverage_factor == nullptr) {
      return {};
    }
  }
  /* A folder built from its bake has no sockets for what it holds. */
  const bool folder_sockets = BKE_paint_layers_is_folder(layer) &&
                              !paint_layer_row_baked_channel(ma_, layer, channel, nullptr);
  if (folder_sockets) {
    result.folder_color = instance_input("Folder Color", "NodeSocketColor", true);
    result.folder_coverage = instance_input("Folder Coverage", "NodeSocketFloat", true);
    if (result.folder_color == nullptr || result.folder_coverage == nullptr) {
      return {};
    }
  }
  if (BKE_paint_material_channel_tracks_content_alpha(eMaterialPaintChannel(channel))) {
    result.below_alpha = instance_input("Below Content Alpha", "NodeSocketFloat", true);
    result.result_alpha = instance_input("Result Content Alpha", "NodeSocketFloat", false);
    if (result.below_alpha == nullptr || result.result_alpha == nullptr) {
      return {};
    }
    if (folder_sockets) {
      result.folder_alpha = instance_input("Folder Content Alpha", "NodeSocketFloat", true);
      if (result.folder_alpha == nullptr) {
        return {};
      }
    }
  }
  if (paint_layer_kind_reads_anchor_point(layer)) {
    /* A kept reader group already holds its nodes; only the links from the source instance into
     * its instance have to be made again in the root tree. A missing input means the group predates
     * a target change; the topology hash treats that as a structural change, so a failure here is a
     * real error and the row is left out rather than rebuilt on top of its own nodes. */
    KindEmitResult ignored;
    if (!this->anchor_point_reader_link(group, layer, channel, false, &ignored)) {
      return {};
    }
  }
  /* A reader that is a correction or a mask item of a kept group has its inputs in that group, and
   * the root links into them went with the cleared tree: make them again. A content reader links
   * once per channel it lays in; the mask is built once for the row, so its readers link once, with
   * the first channel the row takes part in. */
  int first_channel = -1;
  for (int c = 0; c < PAINT_MATERIAL_CHANNEL_NUM; c++) {
    if (paint_layer_row_participates(ma_, layer, c)) {
      first_channel = c;
      break;
    }
  }
  for (const MaterialPaintLayer &effect : layer.effects) {
    if (!paint_layer_kind_reads_anchor_point(effect) ||
        !paint_layer_effect_lays(ma_, effect, channel))
    {
      continue;
    }
    const PaintLayerAnchorPointRef ref = paint_layer_anchor_point_resolve(ma_, effect);
    /* A point of this very row is read straight from its tap, with nothing to link. */
    if (ref.issue != PaintLayerAnchorPointIssue::None || ref.source_row == &layer) {
      continue;
    }
    if (ref.target == PaintLayerAnchorPointTarget::Mask && channel != first_channel) {
      continue;
    }
    KindEmitResult ignored;
    /* A kept group that predates this reader's input cannot be linked: the row is not valid here,
     * and the caller rebuilds the group (#row_rebuild_kept). */
    if (!this->anchor_point_reader_link(group, effect, channel, false, &ignored)) {
      return {};
    }
  }
  if (channel == first_channel) {
    for (const MaterialPaintLayer &item : layer.mask_stack) {
      if (!paint_layer_kind_reads_anchor_point(item) || paint_layer_mask_item_bakes_effect(item) ||
          !paint_layer_mask_item_lays(ma_, item))
      {
        /* A baked mask effect that reads an Anchor Point (a Normal to Mask) takes no tap input: its
         * grey is the bake's, laid by a map read, and a link into it would find no socket and fail
         * the kept-group rebuild. */
        continue;
      }
      const PaintLayerAnchorPointRef ref = paint_layer_anchor_point_resolve(ma_, item);
      if (ref.issue != PaintLayerAnchorPointIssue::None || ref.source_row == &layer) {
        continue;
      }
      KindEmitResult ignored;
      const int read_channel = (ref.target == PaintLayerAnchorPointTarget::Mask) ?
                                   int(PAINT_MATERIAL_CHANNEL_BASE_COLOR) :
                                   paint_layer_anchor_point_mask_read_channel(ma_, item);
      if (!this->anchor_point_reader_link(group, item, read_channel, false, &ignored)) {
        return {};
      }
    }
  }
  built_channels_.lookup_or_add_default(&layer).add(channel);
  return result;
}

void PaintLayersTreeBuilder::row_caches_forget(const MaterialPaintLayer &layer,
                                               const LayerGroup &group)
{
  /* The layer's own row and every correction or mask item built into the same group: their map
   * nodes live in its tree and are about to be cleared. A child row has a group of its own and
   * its caches stay valid. */
  const auto forget_row = [&](const MaterialPaintLayer &row) {
    mask_factors_.remove(&row);
    object_mask_visible_.remove(&row);
    mapping_nodes_.remove(&row);
    mapping_clip_masks_.remove(&row);
    source_group_instances_.remove(&row);
  };
  forget_row(layer);
  for (const MaterialPaintLayer &effect : layer.effects) {
    forget_row(effect);
  }
  for (const MaterialPaintLayer &item : layer.mask_stack) {
    forget_row(item);
  }
  anchor_point_taps_.remove_if(
      [&](const AnchorPointTap &tap) { return tap.group == &group; });
}

RowResult PaintLayersTreeBuilder::row_rebuild_kept(const MaterialPaintLayer &layer,
                                                   LayerGroup &group,
                                                   const int channel,
                                                   const bool isolated,
                                                   bool &r_group_ok)
{
  r_group_ok = false;
  if (ctx_.bmain == nullptr || group.tree == nullptr || tree_.typeinfo == nullptr ||
      tree_.typeinfo->group_idname == nullptr)
  {
    return {};
  }
  /* The caches name nodes inside this group: drop them before the clear, or the next channel
   * would follow dangling pointers. */
  this->row_caches_forget(layer, group);
  /* The interface stays: it is what describes the row, and recreating its sockets would duplicate
   * them. Only the nodes that implemented the previous shape are thrown away. The instance in the
   * root stays too: every channel already chained through it keeps its links, and the channel
   * rebuilt below fills the group again. Removing it would silently cut those channels off. */
  tree_clear_nodes(*ctx_.bmain, *group.tree);
  /* The keyed blend nodes went with the nodes; the commit after the build recounts them. The same
   * goes for the keyed curves nodes. */
  prop_int_set(group.tree->id.properties, BLEND_NODE_COUNT_PROP, -1);
  prop_int_set(group.tree->id.properties, CURVES_NODE_COUNT_PROP, -1);
  if (!layer_group_io_nodes_add(group)) {
    return {};
  }
  refresh_layer_group(group);
  create_value_inputs(group, layer);

  /* The clear took the nodes of every channel this row had already built, including the ones
   * before \a channel. Rebuild those and the current one here, once: the later channels are built
   * as their turn comes (#built_channels_), never twice. */
  Set<int> built;
  if (const Set<int> *found = built_channels_.lookup_ptr(&layer)) {
    built = *found;
  }
  RowResult result;
  bool all_built = true;
  for (const int other_channel : wired_channels_) {
    if (other_channel != channel && !built.contains(other_channel)) {
      continue;
    }
    RowResult built_row = this->build_row(layer, group, other_channel, isolated);
    if (other_channel == channel) {
      result = built_row;
    }
    else if (!built_row.valid) {
      /* A channel the group held before the rebuild could not be restored: treat the whole
       * rebuild as failed so the next pass starts the group from its description. */
      all_built = false;
    }
  }
  r_group_ok = all_built;
  return all_built ? result : RowResult{};
}

}  // namespace bke::paint_layers
}  // namespace blender
