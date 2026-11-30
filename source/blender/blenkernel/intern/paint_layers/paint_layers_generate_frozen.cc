/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * The frozen root tree: the snapshot's per-channel images exposed through the live generated tree's
 * interface. No row, blend, mask or filter node is built here -- the snapshot's pixels are the
 * result, and the material's own Normal Map / Bump response nodes stay in the material tree, fed
 * through `Result Normal` / `Result Height` exactly as they are while the stack is live.
 */

#include "BKE_paint_layers_generate.hh"

#include "BLI_span.hh"
#include "BLI_string.h"
#include "BLI_string_utf8.h"
#include "BLI_ustring.hh"
#include "BLI_vector.hh"

#include "BKE_lib_id.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BKE_node_tree_interface.hh"
#include "BKE_paint.hh"
#include "BKE_paint_layers_frozen.hh"

#include "DNA_ID.h"
#include "DNA_image_types.h"
#include "DNA_material_types.h"
#include "DNA_node_tree_interface_types.h"
#include "DNA_node_types.h"

#include "paint_layers_generate_build_intern.hh"
#include "paint_layers_generate_intern.hh"

namespace blender {

namespace {

/**
 * The name every frozen tree carries, before the material's name. A leading dot keeps the
 * data-block out of every ID picker and node-group list, the same convention the live generated
 * root follows.
 */
constexpr const char *FROZEN_TREE_NAME_PREFIX = ".PBR Layers Frozen";

/** The output interface socket of \a tree named \a name, or null. \a tree must have a valid
 * interface cache. */
static const bNodeTreeInterfaceSocket *frozen_interface_output_find(const bNodeTree &tree,
                                                                   const char *name)
{
  for (const bNodeTreeInterfaceSocket *socket : tree.interface_outputs()) {
    if (socket->name != nullptr && STREQ(socket->name, name)) {
      return socket;
    }
  }
  return nullptr;
}

}  // namespace

bNodeTree *BKE_paint_layers_frozen_tree_build(Main &bmain,
                                              const Material &ma,
                                              const MaterialPaintLayerFrozen &frozen)
{
  /* The interface is the live tree's, by construction: without the tree the frozen root would have
   * to invent sockets, and an instance swapped onto it would lose every link whose identifier it
   * guessed wrong. */
  const bNodeTree *live_tree = ma.paint_layers_tree;
  if (live_tree == nullptr) {
    return nullptr;
  }
  live_tree->ensure_interface_cache();

  /* The frozen tree is an ID reference the material owns (#MaterialPaintLayerFrozen::tree is walked
   * by the material's `foreach_id` and saved with it), so it is always created in the material's
   * #Main. The tree is created with one user, and that one user is the material's: the freeze
   * pipeline stores the returned pointer in the snapshot without incrementing it, or, on any later
   * failure of the freeze, frees the tree with #BKE_id_free. */
  char tree_name[MAX_ID_NAME - 2];
  SNPRINTF(tree_name, "%s (%s)", FROZEN_TREE_NAME_PREFIX, ma.id.name + 2);
  bNodeTree *tree = bke::node_tree_add_tree(&bmain, tree_name, "ShaderNodeTree");
  if (tree == nullptr) {
    return nullptr;
  }
  const auto discard = [&]() -> bNodeTree * {
    BKE_id_free(&bmain, tree);
    return nullptr;
  };

  /* A fresh tree has an empty interface of its own; copy_data takes ownership of new items, so the
   * placeholder has to go first. The copy keeps every identifier, which is what makes the instance
   * swap in the freeze pipeline link by identifier instead of by a coincidental name. */
  tree->tree_interface.free_data();
  tree->tree_interface.copy_data(live_tree->tree_interface, 0);
  tree->ensure_interface_cache();

  const Vector<int> wired_channels = bke::paint_layers::paint_layers_wired_channels(ma);
  /* The freeze pipeline validates the snapshot before it builds, so a wired channel without an
   * image means the tree would expose a stale instance default instead of the frozen result:
   * refuse the whole build rather than ship that. */
  for (const int channel : wired_channels) {
    if (!bke::paint_layers::paint_layers_channel_is_wired(channel) || channel < 0 ||
        channel >= PAINT_MATERIAL_CHANNEL_NUM)
    {
      continue;
    }
    if (frozen.channels[channel].image == nullptr) {
      return discard();
    }
  }

  bNode *group_output = nullptr;
  if (!tree->interface_outputs().is_empty()) {
    group_output = bke::node_add_node(nullptr, *tree, "NodeGroupOutput"_ustr);
    if (group_output == nullptr) {
      return discard();
    }
    group_output->location[0] = 400.0f;
    group_output->location[1] = 0.0f;
  }

  /* A per-object snapshot samples each object's own tile block: one shift chain, built with
   * Frozen's own object properties, feeds every Image Texture's Vector input. Shared scope leaves
   * the Vector inputs open, which samples the active UV. */
  const bool per_object = frozen.scope == PAINT_LAYERS_FROZEN_SCOPE_PER_OBJECT;
  Vector<bNode *> tile_nodes;
  bke::paint_layers::NodeOutput tile_uv;
  if (per_object) {
    tile_uv = bke::paint_layers::BKE_paint_layers_frozen_tile_uv_add(*tree, ma, tile_nodes);
    if (tile_uv.node == nullptr || tile_uv.socket == nullptr) {
      return discard();
    }
  }

  float location_y = 0.0f;
  for (const int channel : wired_channels) {
    if (!bke::paint_layers::paint_layers_channel_is_wired(channel) || channel < 0 ||
        channel >= PAINT_MATERIAL_CHANNEL_NUM)
    {
      continue;
    }
    Image *image = frozen.channels[channel].image;
    const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
        eMaterialPaintChannel(channel));

    /* The output is named and identified exactly as the live tree names it: the name finds the
     * live socket, and its identifier finds the socket the copy built on our Group Output. */
    char result_name[64];
    SNPRINTF(result_name, "Result %s", info.ui_name);
    const bNodeTreeInterfaceSocket *live_socket = frozen_interface_output_find(*live_tree,
                                                                               result_name);
    if (live_socket == nullptr || live_socket->identifier == nullptr || group_output == nullptr) {
      return discard();
    }
    bNodeSocket *output_socket = bke::node_find_socket(
        *group_output, SOCK_IN, UString::from_ptr_noinline(live_socket->identifier));
    if (output_socket == nullptr) {
      return discard();
    }

    bNode *image_node = bke::node_add_static_node(nullptr, *tree, SH_NODE_TEX_IMAGE);
    if (image_node == nullptr) {
      return discard();
    }
    image_node->id = &image->id;
    /* The node is the image's second user after the snapshot's own channel slot. */
    id_us_plus(&image->id);
    /* The sampling the generated map nodes use: linear filtering and a repeating tile grid, so a
     * frozen channel reads the snapshot the way the live map read its own image. */
    if (NodeTexImage *storage = static_cast<NodeTexImage *>(image_node->storage)) {
      storage->interpolation = SHD_INTERP_LINEAR;
      storage->extension = SHD_IMAGE_EXTENSION_REPEAT;
    }
    STRNCPY_UTF8(image_node->label, info.ui_name);
    image_node->location[0] = 0.0f;
    image_node->location[1] = location_y;

    /* The Vector input is left open in shared scope: an unlinked Vector samples the active UV, the
     * same coordinate the live stack reads when every row is in UV space. A per-object snapshot
     * moves it into the object's block with the frozen shift chain. */
    if (per_object) {
      bNodeSocket *vector = bke::node_find_socket(*image_node, SOCK_IN, "Vector"_ustr);
      if (vector == nullptr) {
        return discard();
      }
      bke::node_add_link(*tree, *tile_uv.node, *tile_uv.socket, *image_node, *vector);
    }
    bNodeSocket *color = bke::paint_layers::socket_out(*image_node, "Color");
    if (color == nullptr) {
      return discard();
    }
    bke::node_add_link(*tree, *image_node, *color, *group_output, *output_socket);
    location_y -= 200.0f;
  }

  /* `Result Mask` is copied with the interface but stays unlinked: view passes -- the only consumer
   * of a mask result -- are disabled while Frozen. */
  return tree;
}

}  // namespace blender
