/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/** \file
 * Fixture of the Paint Layers generator tests: a layered material on a fresh #Main, plus the
 * helpers that add rows backed by maps and look the generated groups up again.
 */

#include "testing/testing.h"

#include "BKE_global.hh"
#include "BKE_gtest_base.hh"
#include "BKE_idprop.hh"
#include "BKE_image.hh"
#include "BKE_lib_id.hh"
#include "BKE_main.hh"
#include "BKE_material.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BKE_paint.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_generate.hh"
#include "BKE_paint_layers_source_graph.hh"
#include "BKE_paint_material_composite.hh"
#include "BKE_paint_material_resolve.hh"

#include "../paint_layers_generate_intern.hh"
#include "../../paint_material_composite_internal.hh"

#include "BLI_listbase.h"
#include "BLI_math_vector_types.hh"
#include "BLI_string.h"
#include "BLI_string_ref.hh"
#include "BLI_ustring.hh"
#include "BLI_uuid.h"
#include "BLI_vector.hh"

#include "DNA_image_types.h"
#include "DNA_material_types.h"
#include "DNA_node_types.h"
#include "DNA_scene_types.h"

#include <algorithm>
#include <string>

namespace blender::bke::tests {

class PaintLayersGenerateTest : public bke::BlenderGTestBase {
 public:
  Main *bmain = nullptr;
  Material *ma = nullptr;

  void SetUp() override
  {
    /* The runtime blend tier is file-static state: a record from an earlier test must not decide
     * whether this test's first blend edit is a tier transition. */
    BKE_paint_layers_blend_tier_clear();
    bmain = BKE_main_new();
    G_MAIN = bmain;
    ma = BKE_material_add(bmain, "Layered");
    ma->paint_layers_flag |= MA_PAINT_LAYERED;
  }

  void TearDown() override
  {
    BKE_paint_layers_blend_tier_clear();
    BKE_paint_layers_source_memo_free_all();
    BKE_paint_layers_source_cache_failure_free_all();
    BKE_main_free(bmain);
    G_MAIN = nullptr;
  }

  Image *add_image(const char *name)
  {
    const float color[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    return BKE_image_add_generated(
        bmain, 8, 8, name, 32, false, IMA_GENTYPE_BLANK, color, false, false, false);
  }

  /** A row on top of the stack with a map on its enabled \a channel. */
  MaterialPaintLayer *add_paint_layer(const char *name,
                                      Image *image,
                                      const eMaterialPaintChannel channel =
                                          PAINT_MATERIAL_CHANNEL_BASE_COLOR)
  {
    MaterialPaintLayer *layer = BKE_paint_layers_add(*ma, name, nullptr, PaintLayerPlace::Above);
    EXPECT_NE(layer, nullptr);
    add_channel(*layer, channel, image);
    return layer;
  }

  /** An enabled \a channel of \a layer backed by \a image. */
  void add_channel(MaterialPaintLayer &layer, const eMaterialPaintChannel channel, Image *image)
  {
    EXPECT_NE(BKE_paint_layers_channel_add(*ma, &layer, channel), nullptr);
    EXPECT_TRUE(BKE_paint_layers_channel_set_image(*ma, &layer, channel, image));
  }

  /** An enabled \a channel of \a layer without a map and with the flat \a value. */
  void add_constant_channel(MaterialPaintLayer &layer,
                            const eMaterialPaintChannel channel,
                            const float value[4])
  {
    EXPECT_NE(BKE_paint_layers_channel_add(*ma, &layer, channel), nullptr);
    EXPECT_TRUE(BKE_paint_layers_channel_set_value(*ma, &layer, channel, value));
  }

  bNodeTree *make_tree(const char *name)
  {
    return bke::node_tree_add_tree(bmain, name, "ShaderNodeTree");
  }

  /** The layer-tree factory the build requires: an empty tree per row on the fixture's #Main. */
  bNodeTree *layer_tree_for(const MaterialPaintLayer &layer)
  {
    char name[64];
    BLI_snprintf(
        name, sizeof(name), ".PL Layer %s", layer.name[0] != '\0' ? layer.name : "Layer");
    return make_tree(name);
  }

  /** The pure build of the fixture's material into \a tree, with the fixture's factory. */
  void build_into(bNodeTree &tree, bNodeTree *normal_combine_group = nullptr)
  {
    PaintLayersBuildContext ctx;
    ctx.normal_combine_group = normal_combine_group;
    auto factory = [this](const MaterialPaintLayer &layer) { return layer_tree_for(layer); };
    ctx.layer_tree_get = factory;
    BKE_paint_layers_tree_build(*ma, tree, ctx);
  }

  /** The `.PL Layer <name>` group in \a bmain, or null. */
  static bNodeTree *layer_tree_find(Main &bmain, const char *layer_name)
  {
    char full[96];
    BLI_snprintf(full, sizeof(full), ".PL Layer %s", layer_name);
    for (bNodeTree &tree : bmain.nodetrees) {
      if (STREQ(tree.id.name + 2, full)) {
        return &tree;
      }
    }
    return nullptr;
  }

  static int layer_tree_count(Main &bmain)
  {
    int count = 0;
    for (bNodeTree &tree : bmain.nodetrees) {
      if (StringRef(tree.id.name + 2).startswith(".PL Layer ")) {
        count++;
      }
    }
    return count;
  }

  /** The instance of \a group directly in \a parent, or null. */
  static bNode *group_instance_find(bNodeTree &parent, bNodeTree &group)
  {
    for (bNode &node : parent.nodes) {
      if (node.is_group() && node.id == &group.id) {
        return &node;
      }
    }
    return nullptr;
  }

  static bool interface_has_socket(bNodeTree &tree, const char *name, const bool output)
  {
    tree.ensure_interface_cache();
    const Span<bNodeTreeInterfaceSocket *> sockets = output ? tree.interface_outputs() :
                                                              tree.interface_inputs();
    for (const bNodeTreeInterfaceSocket *socket : sockets) {
      if (socket->name != nullptr && STREQ(socket->name, name)) {
        return true;
      }
    }
    return false;
  }

  /** The interface socket named \a name of \a tree's inputs, or null. */
  static const bNodeTreeInterfaceSocket *interface_input_find(bNodeTree &tree, const char *name)
  {
    tree.ensure_interface_cache();
    for (const bNodeTreeInterfaceSocket *socket : tree.interface_inputs()) {
      if (socket->name != nullptr && STREQ(socket->name, name)) {
        return socket;
      }
    }
    return nullptr;
  }

  /** Count nodes of \a type, descending into nested layer groups so the shape is seen whole. */
  static int count_type(const bNodeTree &tree, const int type)
  {
    int count = 0;
    for (const bNode &node : tree.nodes) {
      if (node.type_legacy == type) {
        count++;
      }
      if (node.is_group() && node.id != nullptr && GS(node.id->name) == ID_NT &&
          !BKE_paint_material_is_normal_combine_group(node))
      {
        count += count_type(*reinterpret_cast<const bNodeTree *>(node.id), type);
      }
    }
    return count;
  }

  /** The Principled input \a socket_name of \a ma's Principled BSDF, or null. */
  bNodeSocket *principled_input(const char *socket_name)
  {
    ChannelUnavailableReason reason = ChannelUnavailableReason::None;
    const bNode *principled = BKE_paint_material_principled_find(*ma, reason);
    if (principled == nullptr) {
      return nullptr;
    }
    return bke::node_find_socket(
        const_cast<bNode &>(*principled), SOCK_IN, UString::from_ptr_noinline(socket_name));
  }

  /** The instance of the material's generated group in its embedded tree, or null. */
  bNode *instance_find()
  {
    if (ma->nodetree == nullptr || ma->paint_layers_tree == nullptr) {
      return nullptr;
    }
    return group_instance_find(*ma->nodetree, *ma->paint_layers_tree);
  }

  /* The three helpers below are shared by the generator's tests and the source-graph tests. */

  /** The one link feeding \a input, or null when it has none or more than one. */
  static const bNodeLink *fed_by_one(const bNodeTree &tree, const bNodeSocket &input)
  {
    tree.ensure_topology_cache();
    const Span<const bNodeLink *> links = input.directly_linked_links();
    return links.size() == 1 ? links.first() : nullptr;
  }

  /** A Principled BSDF into a Material Output, for the tests that generate into a material the
   * author already wired. */
  static bNode *principled_with_output_add(bNodeTree &tree)
  {
    bNode *principled = bke::node_add_static_node(nullptr, tree, SH_NODE_BSDF_PRINCIPLED);
    bNode *output = bke::node_add_static_node(nullptr, tree, SH_NODE_OUTPUT_MATERIAL);
    bke::node_add_link(tree,
                       *principled,
                       *bke::node_find_socket(*principled, SOCK_OUT, "BSDF"_ustr),
                       *output,
                       *bke::node_find_socket(*output, SOCK_IN, "Surface"_ustr));
    return principled;
  }

  /** The one map of \a row's content, or null: the first channel record that carries one. */
  static Image *row_content_image(MaterialPaintLayer &row)
  {
    for (int i = 0; i < row.channels_num; i++) {
      if (row.channels[i].image != nullptr) {
        return row.channels[i].image;
      }
    }
    return nullptr;
  }

  /** Every Image Texture node of \a bmain's layer groups that reads \a image. */
  Vector<bNode *> image_nodes_of(Main &bmain, const Image &image)
  {
    Vector<bNode *> images;
    for (bNodeTree &tree : bmain.nodetrees) {
      if (!StringRef(tree.id.name + 2).startswith(".PL Layer ")) {
        continue;
      }
      for (bNode &node : tree.nodes) {
        if (node.type_legacy == SH_NODE_TEX_IMAGE && node.id == &image.id) {
          images.append(&node);
        }
      }
    }
    return images;
  }

  /** The Image Texture nodes the generated tree holds for \a row's map: K for an ATLAS row. */
  Vector<bNode *> row_image_nodes(MaterialPaintLayer &row)
  {
    Image *image = row_content_image(row);
    if (image == nullptr) {
      return {};
    }
    return image_nodes_of(*bmain, *image);
  }

  /** Count the Mapping nodes in the layer groups that read \a row's map. */
  int count_mapping_nodes(MaterialPaintLayer &row)
  {
    Image *image = row_content_image(row);
    if (image == nullptr) {
      return 0;
    }
    int count = 0;
    for (bNodeTree &tree : bmain->nodetrees) {
      if (!StringRef(tree.id.name + 2).startswith(".PL Layer ")) {
        continue;
      }
      bool reads_row = false;
      for (bNode &node : tree.nodes) {
        if (node.type_legacy == SH_NODE_TEX_IMAGE && node.id == &image->id) {
          reads_row = true;
          break;
        }
      }
      if (!reads_row) {
        continue;
      }
      for (bNode &node : tree.nodes) {
        if (node.type_legacy == SH_NODE_MAPPING) {
          count++;
        }
      }
    }
    return count;
  }

  /** The one input node feeding \a input_name of \a node, or null when it has none or many. */
  static bNode *linked_node(bNodeTree &tree, bNode &node, const char *input_name)
  {
    bNodeSocket *input = bke::node_find_socket(
        node, SOCK_IN, UString::from_ptr_noinline(input_name));
    if (input == nullptr) {
      return nullptr;
    }
    tree.ensure_topology_cache();
    const Span<const bNodeLink *> links = input->directly_linked_links();
    return links.size() == 1 ? links.first()->fromnode : nullptr;
  }

  /** The topology hash over every row of \a material, in stack order. */
  static uint64_t material_topology_hash(Material &material)
  {
    const paint_layers::PaintLayerFormMap forms = paint_layers::paint_layers_form_map(material);
    uint64_t hash = 0;
    BKE_paint_layers_foreach(
        material, [&](MaterialPaintLayer &row, MaterialPaintLayer * /*parent*/) {
          Vector<int> wired;
          for (int i = 0; i < row.channels_num; i++) {
            wired.append(row.channels[i].channel);
          }
          hash = paint_layers::topology_hash_mix(
              hash, paint_layers::paint_layers_layer_topology_hash(material, row, wired, forms));
          return true;
        });
    return hash;
  }

  /** Regenerate \a material's generated tree through the production path. */
  bool build_material_tree(Material &material)
  {
    return BKE_paint_layers_regenerate(*bmain, material);
  }

  /** A Curve Patch effect row on a fresh owner layer, with one Base Color map of \a width x
   * \a height. */
  MaterialPaintLayer *add_curve_patch_row(const char *owner_name,
                                          const char *map_name,
                                          const int width,
                                          const int height)
  {
    const float color[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    Image *map = BKE_image_add_generated(
        bmain, width, height, map_name, 32, false, IMA_GENTYPE_BLANK, color, false, false, false);
    EXPECT_NE(map, nullptr);
    MaterialPaintLayer *owner = add_paint_layer(owner_name, add_image(owner_name));
    EXPECT_NE(owner, nullptr);
    if (owner == nullptr || map == nullptr) {
      return nullptr;
    }
    MaterialPaintLayer *effect = BKE_paint_layers_curve_patch_effect_add(
        *ma, owner, "Patch", *bmain);
    EXPECT_NE(effect, nullptr);
    if (effect == nullptr) {
      return nullptr;
    }
    EXPECT_TRUE(BKE_paint_layers_channel_set_image(
        *ma, effect, PAINT_MATERIAL_CHANNEL_BASE_COLOR, map));
    return effect;
  }

  /** The two-region atlas of the graph tests: 256x128 logical islands in a 512x256 atlas. */
  static PaintLayerContentRegions two_region_atlas()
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

  /** A Curve Patch row stored as a two-region atlas (512x256, K = 2). */
  MaterialPaintLayer *make_atlas_region_row()
  {
    ma->paint_layers_image_size = 1024;
    MaterialPaintLayer *row = add_curve_patch_row("AtlasBase", "AtlasMap", 1024, 1024);
    EXPECT_NE(row, nullptr);
    if (row == nullptr) {
      return nullptr;
    }
    const float4 clear{0.0f, 0.0f, 0.0f, 0.0f};
    EXPECT_TRUE(BKE_paint_layers_content_maps_resize(
        *ma, *row, int2(512, 256), int2(0), int2(0), int2(512, 256), clear));
    const PaintLayerContentRegions atlas = two_region_atlas();
    BKE_paint_layers_content_regions_set(*ma, *row, atlas);
    PaintLayerContentRegions check;
    EXPECT_TRUE(BKE_paint_layers_content_regions_get(*ma, *row, check));
    EXPECT_EQ(check.layout, MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS);
    return row;
  }

  /** A Curve Patch row cropped the stage-A way: one region, storage `[0,1]²`. */
  MaterialPaintLayer *make_single_crop_row()
  {
    ma->paint_layers_image_size = 1024;
    MaterialPaintLayer *row = add_curve_patch_row("SingleBase", "SingleMap", 512, 512);
    EXPECT_NE(row, nullptr);
    if (row == nullptr) {
      return nullptr;
    }
    const float rect[4] = {0.25f, 0.25f, 0.75f, 0.75f};
    BKE_paint_layers_content_rect_set(*ma, *row, rect);
    float stored[4];
    EXPECT_TRUE(BKE_paint_layers_content_rect_get(*ma, *row, stored));
    return row;
  }

  /** The channel set of the Normal and Height tests: Base Color, Normal and Height. */
  static uint32_t normal_and_height_set()
  {
    return uint32_t(uint32_t(1) << PAINT_MATERIAL_CHANNEL_BASE_COLOR |
                    uint32_t(1) << PAINT_MATERIAL_CHANNEL_NORMAL |
                    uint32_t(1) << PAINT_MATERIAL_CHANNEL_HEIGHT);
  }
};

}  // namespace blender::bke::tests
