/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * Paint Layers generator tests: the pure build, regeneration into a material, the ownership of the
 * generated groups across a copy, and the undo hooks.
 *
 * The fixture lives in `paint_layers_generate_test_fixture.hh`.
 */

#include "paint_layers_generate_test_fixture.hh"

#include "BKE_idprop.hh"
#include "BKE_node_tree_interface.hh"
#include "BKE_object.hh"

#include "BKE_paint_layers_composite.hh"
#include "BKE_paint_layers_edit.hh"
#include "BKE_paint_layers_gradient.hh"
#include "BKE_paint_layers_source_graph.hh"

#include "BLI_math_vector.h"

#include "../paint_layers_generate_intern.hh"
#include "../paint_layers_generate_layout.hh"
#include "../paint_material_generator_group_ids.hh"

#include "DNA_object_types.h"

namespace blender::bke::tests {

/* -------------------------------------------------------------------- */
/** \name Pure build
 * \{ */

TEST_F(PaintLayersGenerateTest, color_chain_builds_one_mix_over_two_maps)
{
  add_paint_layer("Bottom", add_image("Bottom"));
  add_paint_layer("Top", add_image("Top"));

  bNodeTree *tree = make_tree("PBR Layers A");
  ASSERT_NE(tree, nullptr);
  build_into(*tree);

  /* One Color channel is wired here (Base Color). The two maps are two Image Textures, each over
   * what is below through one Mix of its own, plus the two alpha-model Mix nodes of the channel
   * (the mixed alpha and the selector), plus one coverage Mix per row. */
  EXPECT_EQ(count_type(*tree, SH_NODE_TEX_IMAGE), 2);
  EXPECT_EQ(count_type(*tree, SH_NODE_MIX), 8);
  EXPECT_TRUE(interface_has_socket(*tree, "Result Base Color", true));
}

TEST_F(PaintLayersGenerateTest, build_is_deterministic)
{
  add_paint_layer("Bottom", add_image("Bottom"));
  add_paint_layer("Top", add_image("Top"));

  bNodeTree *first = make_tree("PBR Layers First");
  bNodeTree *second = make_tree("PBR Layers Second");
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);
  build_into(*first);
  build_into(*second);

  EXPECT_EQ(count_type(*first, SH_NODE_TEX_IMAGE), count_type(*second, SH_NODE_TEX_IMAGE));
  EXPECT_EQ(count_type(*first, SH_NODE_MIX), count_type(*second, SH_NODE_MIX));
  EXPECT_EQ(count_type(*first, SH_NODE_MATH), count_type(*second, SH_NODE_MATH));
}

TEST_F(PaintLayersGenerateTest, pure_build_instantiates_normal_combine_with_links)
{
  MaterialPaintLayer *layer = add_paint_layer("Bottom", add_image("Bottom"));
  add_channel(*layer, PAINT_MATERIAL_CHANNEL_NORMAL, add_image("Normal"));

  bNodeTree *tree = make_tree("PBR Layers Normal");
  ASSERT_NE(tree, nullptr);
  bNodeTree *normal_combine = BKE_paint_material_normal_combine_group_ensure(*bmain);
  ASSERT_NE(normal_combine, nullptr);
  /* No #Main reachable from the build itself: the group sockets come from the node declaration. */
  build_into(*tree, normal_combine);

  /* The combine lives inside the layer group, so walk the tree recursively. */
  int combines = 0;
  auto visit = [&](auto &self, bNodeTree &t) -> void {
    t.ensure_topology_cache();
    for (bNode &node : t.nodes) {
      if (BKE_paint_material_is_normal_combine_group(node)) {
        combines++;
        bNodeSocket *a = bke::node_find_socket(
            node, SOCK_IN, UString::from_ptr_noinline(NORMAL_COMBINE_ID_A));
        ASSERT_NE(a, nullptr);
        EXPECT_FALSE(a->directly_linked_links().is_empty());
      }
      else if (node.is_group() && node.id != nullptr && GS(node.id->name) == ID_NT) {
        self(self, *reinterpret_cast<bNodeTree *>(node.id));
      }
    }
  };
  visit(visit, *tree);
  EXPECT_EQ(combines, 1);
}

TEST_F(PaintLayersGenerateTest, pure_build_matches_regenerate_topology)
{
  MaterialPaintLayer *bottom = add_paint_layer("Bottom", add_image("Bottom"));
  add_channel(*bottom, PAINT_MATERIAL_CHANNEL_NORMAL, add_image("Normal"));
  MaterialPaintLayer *top = add_paint_layer("Top", add_image("Top"));
  add_channel(*top, PAINT_MATERIAL_CHANNEL_NORMAL, add_image("TopNormal"));
  const float grey[4] = {0.5f, 0.5f, 0.5f, 1.0f};
  add_constant_channel(*top, PAINT_MATERIAL_CHANNEL_ROUGHNESS, grey);

  bNodeTree *pure = make_tree("PBR Layers Pure");
  ASSERT_NE(pure, nullptr);
  build_into(*pure, BKE_paint_material_normal_combine_group_ensure(*bmain));

  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  ASSERT_NE(ma->paint_layers_tree, nullptr);

  /* The multiset of node types is the same, group by group, down the whole tree. */
  auto idnames = [](auto &self, const bNodeTree &tree, Vector<std::string> &r_names) -> void {
    for (const bNode &node : tree.nodes) {
      r_names.append(std::string(node.idname));
      if (node.is_group() && node.id != nullptr && GS(node.id->name) == ID_NT &&
          !BKE_paint_material_is_normal_combine_group(node))
      {
        self(self, *reinterpret_cast<const bNodeTree *>(node.id), r_names);
      }
    }
  };
  Vector<std::string> pure_names;
  Vector<std::string> regen_names;
  idnames(idnames, *pure, pure_names);
  idnames(idnames, *ma->paint_layers_tree, regen_names);
  std::sort(pure_names.begin(), pure_names.end());
  std::sort(regen_names.begin(), regen_names.end());
  EXPECT_EQ(pure_names, regen_names);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Regeneration into a material
 * \{ */

TEST_F(PaintLayersGenerateTest, regenerate_builds_group_instance_and_principled)
{
  add_paint_layer("Bottom", add_image("Bottom"));

  PaintLayersRegenerateReport report;
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma, &report));
  ASSERT_NE(ma->paint_layers_tree, nullptr);
  EXPECT_TRUE(report.created_principled);

  ASSERT_NE(instance_find(), nullptr);
  EXPECT_TRUE(interface_has_socket(*ma->paint_layers_tree, "Result Base Color", true));

  bNodeSocket *base_color = principled_input("Base Color");
  ASSERT_NE(base_color, nullptr);
  EXPECT_FALSE(base_color->directly_linked_links().is_empty());
  EXPECT_EQ(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0);
  EXPECT_FALSE(BLI_uuid_is_nil(ma->paint_layers_owner_uid));
}

TEST_F(PaintLayersGenerateTest, unpainted_default_channels_wire_the_stack_from_the_bottom)
{
  MaterialPaintLayer *layer = BKE_paint_layers_add(
      *ma, "Paint", nullptr, PaintLayerPlace::Above);
  ASSERT_NE(layer, nullptr);
  BKE_paint_layers_default_channels_apply(*ma, *layer);
  ASSERT_GT(layer->channels_num, 0);

  /* Records with no map and no coverage lay nothing down, but the stack still drives the material's
   * set channels from their bottom: an empty stack must not leave the Principled fed by its own
   * socket values, unconnected to the stack. No row group is built -- no row participates. */
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  ASSERT_NE(ma->paint_layers_tree, nullptr);
  ma->paint_layers_tree->ensure_interface_cache();
  EXPECT_TRUE(interface_has_socket(*ma->paint_layers_tree, "Result Base Color", true));
  EXPECT_TRUE(interface_has_socket(*ma->paint_layers_tree, "Result Roughness", true));
  EXPECT_EQ(layer_tree_count(*bmain), 0);
  bNodeSocket *base_color = principled_input("Base Color");
  ASSERT_NE(base_color, nullptr);
  EXPECT_FALSE(base_color->directly_linked_links().is_empty());

  /* A value with coverage is a row that takes part: its channel alone is wired, with no map behind
   * it, and the other set channels stop being wired from the bottom. */
  const float value[4] = {0.2f, 0.4f, 0.6f, 1.0f};
  ASSERT_TRUE(BKE_paint_layers_channel_set_value(
      *ma, layer, PAINT_MATERIAL_CHANNEL_BASE_COLOR, value));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  EXPECT_TRUE(interface_has_socket(*ma->paint_layers_tree, "Result Base Color", true));
  EXPECT_FALSE(interface_has_socket(*ma->paint_layers_tree, "Result Roughness", true));
  EXPECT_EQ(count_type(*ma->paint_layers_tree, SH_NODE_TEX_IMAGE), 0);
  EXPECT_EQ(layer_tree_count(*bmain), 1);
  base_color = principled_input("Base Color");
  ASSERT_NE(base_color, nullptr);
  EXPECT_FALSE(base_color->directly_linked_links().is_empty());
  bNodeSocket *roughness = principled_input("Roughness");
  ASSERT_NE(roughness, nullptr);
  EXPECT_TRUE(roughness->directly_linked_links().is_empty());
}

TEST_F(PaintLayersGenerateTest, row_values_are_inputs_of_the_row_group)
{
  MaterialPaintLayer *layer = BKE_paint_layers_add(*ma, "Paint", nullptr, PaintLayerPlace::Above);
  ASSERT_NE(layer, nullptr);
  const float value[4] = {0.2f, 0.4f, 0.6f, 1.0f};
  add_constant_channel(*layer, PAINT_MATERIAL_CHANNEL_BASE_COLOR, value);
  ASSERT_TRUE(BKE_paint_layers_set_opacity(*ma, layer, 0.4f));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  bNodeTree *group = layer_tree_find(*bmain, "Paint");
  ASSERT_NE(group, nullptr);
  bNode *instance = group_instance_find(*ma->paint_layers_tree, *group);
  ASSERT_NE(instance, nullptr);

  const bNodeTreeInterfaceSocket *opacity_iface = interface_input_find(
      *group, "Paint Base Color Opacity");
  const bNodeTreeInterfaceSocket *fill_iface = interface_input_find(*group, "Paint Base Color");
  ASSERT_NE(opacity_iface, nullptr);
  ASSERT_NE(fill_iface, nullptr);
  bNodeSocket *opacity = bke::node_find_socket(
      *instance, SOCK_IN, UString::from_ptr_noinline(opacity_iface->identifier));
  bNodeSocket *fill = bke::node_find_socket(
      *instance, SOCK_IN, UString::from_ptr_noinline(fill_iface->identifier));
  ASSERT_NE(opacity, nullptr);
  ASSERT_NE(fill, nullptr);
  EXPECT_FLOAT_EQ(static_cast<bNodeSocketValueFloat *>(opacity->default_value)->value, 0.4f);
  const float *color = static_cast<bNodeSocketValueRGBA *>(fill->default_value)->value;
  EXPECT_FLOAT_EQ(color[0], 0.2f);
  EXPECT_FLOAT_EQ(color[1], 0.4f);
  EXPECT_FLOAT_EQ(color[2], 0.6f);
  EXPECT_FLOAT_EQ(color[3], 1.0f);

  /* A switched-off row stays in the graph with no opacity. */
  ASSERT_TRUE(BKE_paint_layers_set_enabled(*ma, layer, false));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  group = layer_tree_find(*bmain, "Paint");
  ASSERT_NE(group, nullptr);
  instance = group_instance_find(*ma->paint_layers_tree, *group);
  ASSERT_NE(instance, nullptr);
  opacity_iface = interface_input_find(*group, "Paint Base Color Opacity");
  ASSERT_NE(opacity_iface, nullptr);
  opacity = bke::node_find_socket(
      *instance, SOCK_IN, UString::from_ptr_noinline(opacity_iface->identifier));
  ASSERT_NE(opacity, nullptr);
  EXPECT_FLOAT_EQ(static_cast<bNodeSocketValueFloat *>(opacity->default_value)->value, 0.0f);
}

TEST_F(PaintLayersGenerateTest, mask_constant_and_opacity_are_inputs_of_the_row_group)
{
  MaterialPaintLayer *layer = add_paint_layer("Paint", add_image("Paint"));
  MaterialPaintLayer *mask = BKE_paint_layers_mask_add(*ma, layer, 0.4f);
  ASSERT_NE(mask, nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  bNodeTree *group = layer_tree_find(*bmain, "Paint");
  ASSERT_NE(group, nullptr);
  const bNodeTreeInterfaceSocket *value_iface = interface_input_find(*group, "Paint Mask");
  const bNodeTreeInterfaceSocket *opacity_iface = interface_input_find(*group,
                                                                       "Paint Mask Opacity");
  ASSERT_NE(value_iface, nullptr);
  ASSERT_NE(opacity_iface, nullptr);
  /* The map of the row, the Mix of its blend and its two alpha-model Mix nodes, plus the Mix of
   * the mask and the one gating it by the base's switch, and no second map. */
  EXPECT_EQ(count_type(*group, SH_NODE_TEX_IMAGE), 1);
  EXPECT_EQ(count_type(*group, SH_NODE_MIX), 5);

  bNode *instance = group_instance_find(*ma->paint_layers_tree, *group);
  ASSERT_NE(instance, nullptr);
  bNodeSocket *value = bke::node_find_socket(
      *instance, SOCK_IN, UString::from_ptr_noinline(value_iface->identifier));
  ASSERT_NE(value, nullptr);
  EXPECT_FLOAT_EQ(static_cast<bNodeSocketValueFloat *>(value->default_value)->value, 0.4f);
}

TEST_F(PaintLayersGenerateTest, mask_edits_are_value_only_until_the_item_gets_a_map)
{
  MaterialPaintLayer *layer = add_paint_layer("Paint", add_image("Paint"));
  MaterialPaintLayer *mask = BKE_paint_layers_mask_add(*ma, layer, 0.4f);
  ASSERT_NE(mask, nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  ASSERT_EQ(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0);

  /* The constant and the switch reach the instance without any rebuild. */
  const float half[4] = {0.5f, 0.5f, 0.5f, 1.0f};
  ASSERT_TRUE(BKE_paint_layers_channel_set_value(
      *ma, mask, PAINT_MATERIAL_CHANNEL_BASE_COLOR, half));
  ASSERT_TRUE(BKE_paint_layers_set_enabled(*ma, mask, false));
  EXPECT_EQ(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0);

  bNodeTree *group = layer_tree_find(*bmain, "Paint");
  ASSERT_NE(group, nullptr);
  bNode *instance = group_instance_find(*ma->paint_layers_tree, *group);
  ASSERT_NE(instance, nullptr);
  const bNodeTreeInterfaceSocket *value_iface = interface_input_find(*group, "Paint Mask");
  const bNodeTreeInterfaceSocket *opacity_iface = interface_input_find(*group,
                                                                       "Paint Mask Opacity");
  ASSERT_NE(value_iface, nullptr);
  ASSERT_NE(opacity_iface, nullptr);
  bNodeSocket *value = bke::node_find_socket(
      *instance, SOCK_IN, UString::from_ptr_noinline(value_iface->identifier));
  bNodeSocket *opacity = bke::node_find_socket(
      *instance, SOCK_IN, UString::from_ptr_noinline(opacity_iface->identifier));
  ASSERT_NE(value, nullptr);
  ASSERT_NE(opacity, nullptr);
  EXPECT_FLOAT_EQ(static_cast<bNodeSocketValueFloat *>(value->default_value)->value, 0.5f);
  EXPECT_FLOAT_EQ(static_cast<bNodeSocketValueFloat *>(opacity->default_value)->value, 0.0f);

  /* A map is nodes: the constant input goes and an Image Texture takes its place. */
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, mask, PAINT_MATERIAL_CHANNEL_BASE_COLOR, add_image("MaskMap")));
  EXPECT_NE(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  group = layer_tree_find(*bmain, "Paint");
  ASSERT_NE(group, nullptr);
  EXPECT_EQ(count_type(*group, SH_NODE_TEX_IMAGE), 2);
  EXPECT_EQ(interface_input_find(*group, "Paint Mask"), nullptr);
  EXPECT_NE(interface_input_find(*group, "Paint Mask Opacity"), nullptr);
}

TEST_F(PaintLayersGenerateTest, removing_the_mask_drops_its_inputs)
{
  MaterialPaintLayer *layer = add_paint_layer("Paint", add_image("Paint"));
  ASSERT_NE(BKE_paint_layers_mask_add(*ma, layer, 0.4f), nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  bNodeTree *group = layer_tree_find(*bmain, "Paint");
  ASSERT_NE(group, nullptr);
  ASSERT_NE(interface_input_find(*group, "Paint Mask"), nullptr);

  ASSERT_TRUE(BKE_paint_layers_mask_remove(*ma, layer));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  group = layer_tree_find(*bmain, "Paint");
  ASSERT_NE(group, nullptr);
  EXPECT_EQ(interface_input_find(*group, "Paint Mask"), nullptr);
  EXPECT_EQ(interface_input_find(*group, "Paint Mask Opacity"), nullptr);
  /* The row is back to its one map, its blend and its two alpha-model Mix nodes. */
  EXPECT_EQ(count_type(*group, SH_NODE_MIX), 3);
}

TEST_F(PaintLayersGenerateTest, leaf_group_has_the_layer_contract)
{
  add_paint_layer("Bottom", add_image("Bottom"));
  add_paint_layer("Top", add_image("Top"));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  bNodeTree *bottom = layer_tree_find(*bmain, "Bottom");
  bNodeTree *top = layer_tree_find(*bmain, "Top");
  ASSERT_NE(bottom, nullptr);
  ASSERT_NE(top, nullptr);

  for (bNodeTree *group : {bottom, top}) {
    EXPECT_TRUE(interface_has_socket(*group, "Below Base Color", false));
    EXPECT_TRUE(interface_has_socket(*group, "Result Base Color", true));
    /* The tree is marked as that layer's own group. */
    const IDProperty *props = IDP_GetProperties(&group->id);
    ASSERT_NE(props, nullptr);
    EXPECT_NE(IDP_GetPropertyTypeFromGroup(props, "pbr_paint_layers_layer_tree", IDP_STRING),
              nullptr);
  }

  /* One instance per layer, and nothing else that is a group, in the root tree. */
  int instances = 0;
  for (bNode &node : ma->paint_layers_tree->nodes) {
    if (node.is_group() && node.id != nullptr && GS(node.id->name) == ID_NT &&
        (node.id == &bottom->id || node.id == &top->id))
    {
      instances++;
    }
  }
  EXPECT_EQ(instances, 2);
}

TEST_F(PaintLayersGenerateTest, regenerate_reuses_layer_trees)
{
  Image *bottom_image = add_image("Bottom");
  Image *top_image = add_image("Top");
  add_paint_layer("Bottom", bottom_image);
  add_paint_layer("Top", top_image);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  bNodeTree *root = ma->paint_layers_tree;
  bNodeTree *bottom = layer_tree_find(*bmain, "Bottom");
  bNodeTree *top = layer_tree_find(*bmain, "Top");
  ASSERT_NE(bottom, nullptr);
  ASSERT_NE(top, nullptr);
  EXPECT_EQ(layer_tree_count(*bmain), 2);
  EXPECT_EQ(ID_REAL_USERS(&bottom->id), 1);
  EXPECT_EQ(ID_REAL_USERS(&top->id), 1);
  const int bottom_image_users = ID_REAL_USERS(&bottom_image->id);
  const int top_image_users = ID_REAL_USERS(&top_image->id);
  EXPECT_GT(bottom_image_users, 1);
  EXPECT_GT(top_image_users, 1);

  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  EXPECT_EQ(ma->paint_layers_tree, root);
  EXPECT_EQ(layer_tree_find(*bmain, "Bottom"), bottom);
  EXPECT_EQ(layer_tree_find(*bmain, "Top"), top);
  EXPECT_EQ(layer_tree_count(*bmain), 2);
  /* A rebuild takes and drops its own user references; the groups and the maps keep exactly the
   * users they had, or every regeneration would leak one. */
  EXPECT_EQ(ID_REAL_USERS(&bottom->id), 1);
  EXPECT_EQ(ID_REAL_USERS(&top->id), 1);
  EXPECT_EQ(ID_REAL_USERS(&bottom_image->id), bottom_image_users);
  EXPECT_EQ(ID_REAL_USERS(&top_image->id), top_image_users);
}

TEST_F(PaintLayersGenerateTest, removed_layer_drops_its_tree)
{
  MaterialPaintLayer *bottom = add_paint_layer("Bottom", add_image("Bottom"));
  add_paint_layer("Top", add_image("Top"));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  bNodeTree *top_tree = layer_tree_find(*bmain, "Top");
  ASSERT_NE(layer_tree_find(*bmain, "Bottom"), nullptr);
  ASSERT_NE(top_tree, nullptr);

  ASSERT_TRUE(BKE_paint_layers_remove(*ma, bottom));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  EXPECT_EQ(layer_tree_find(*bmain, "Bottom"), nullptr);
  EXPECT_EQ(layer_tree_count(*bmain), 1);
  EXPECT_EQ(layer_tree_find(*bmain, "Top"), top_tree);
}

TEST_F(PaintLayersGenerateTest, renamed_layer_keeps_its_tree)
{
  MaterialPaintLayer *bottom = add_paint_layer("Bottom", add_image("Bottom"));
  add_paint_layer("Top", add_image("Top"));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  bNodeTree *bottom_tree = layer_tree_find(*bmain, "Bottom");
  ASSERT_NE(bottom_tree, nullptr);

  ASSERT_TRUE(BKE_paint_layers_rename(*ma, bottom, "Renamed"));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  EXPECT_EQ(layer_tree_find(*bmain, "Renamed"), bottom_tree);
  EXPECT_EQ(layer_tree_find(*bmain, "Bottom"), nullptr);
}

TEST_F(PaintLayersGenerateTest, foreign_tree_is_replaced_not_overwritten)
{
  bNodeTree *foreign = make_tree("Foreign Tree");
  ASSERT_NE(foreign, nullptr);
  ma->paint_layers_tree = foreign;
  add_paint_layer("Bottom", add_image("Bottom"));

  PaintLayersRegenerateReport report;
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma, &report));
  EXPECT_TRUE(report.replaced_foreign_tree);
  EXPECT_NE(ma->paint_layers_tree, foreign);
  EXPECT_EQ(count_type(*foreign, SH_NODE_TEX_IMAGE), 0);
}

TEST_F(PaintLayersGenerateTest, tagged_regenerate_is_the_single_scheduling_point)
{
  add_paint_layer("Bottom", add_image("Bottom"));
  /* The mutator only marked the description stale; nothing generated it yet. */
  EXPECT_EQ(ma->paint_layers_tree, nullptr);
  EXPECT_NE(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0);

  BKE_paint_layers_regenerate_tagged(*bmain);
  ASSERT_NE(ma->paint_layers_tree, nullptr);
  EXPECT_EQ(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0);
  bNodeTree *tree = ma->paint_layers_tree;

  /* A new edit marks it stale again, and only the scheduling point rebuilds it. */
  add_paint_layer("Top", add_image("Top"));
  EXPECT_EQ(count_type(*tree, SH_NODE_TEX_IMAGE), 1);
  EXPECT_NE(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0);
  BKE_paint_layers_regenerate_tagged(*bmain);
  EXPECT_EQ(ma->paint_layers_tree, tree);
  EXPECT_EQ(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0);
  EXPECT_EQ(count_type(*tree, SH_NODE_TEX_IMAGE), 2);
}

TEST_F(PaintLayersGenerateTest, non_layered_material_is_not_regenerated)
{
  Material *plain = BKE_material_add(bmain, "Plain");
  BKE_paint_layers_regenerate_tagged(*bmain);
  EXPECT_EQ(plain->paint_layers_tree, nullptr);
  EXPECT_FALSE(BKE_paint_layers_regenerate(*bmain, *plain));
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Copy
 * \{ */

TEST_F(PaintLayersGenerateTest, copy_does_not_share_generated_tree)
{
  add_paint_layer("Bottom", add_image("Bottom"));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  ASSERT_NE(ma->paint_layers_tree, nullptr);

  Material *copy = id_cast<Material *>(BKE_id_copy(bmain, &ma->id));
  ASSERT_NE(copy, nullptr);
  ASSERT_NE(copy->paint_layers_tree, nullptr);
  EXPECT_NE(copy->paint_layers_tree, ma->paint_layers_tree);
  EXPECT_FALSE(BLI_uuid_equal(copy->paint_layers_owner_uid, ma->paint_layers_owner_uid));

  bNode *copy_instance = nullptr;
  for (bNode &node : copy->nodetree->nodes) {
    if (node.id == &copy->paint_layers_tree->id) {
      copy_instance = &node;
      break;
    }
  }
  EXPECT_NE(copy_instance, nullptr);

  BKE_id_free(bmain, copy);
}

TEST_F(PaintLayersGenerateTest, no_main_copy_shares_tree_and_uid)
{
  add_paint_layer("Bottom", add_image("Bottom"));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  ASSERT_NE(ma->paint_layers_tree, nullptr);
  const int trees_before = BLI_listbase_count(&bmain->nodetrees);
  const int users_before = ma->paint_layers_tree->id.us;

  /* A copy outside Main is a view of its source, not a second owner: it must not put a second
   * generated tree into Main nor take the uid the source's trees are keyed by. */
  Material *copy = id_cast<Material *>(
      BKE_id_copy_ex(bmain, &ma->id, nullptr, LIB_ID_COPY_DEFAULT | LIB_ID_CREATE_NO_MAIN));
  ASSERT_NE(copy, nullptr);
  EXPECT_EQ(copy->paint_layers_tree, ma->paint_layers_tree);
  EXPECT_TRUE(BLI_uuid_equal(copy->paint_layers_owner_uid, ma->paint_layers_owner_uid));
  EXPECT_EQ(BLI_listbase_count(&bmain->nodetrees), trees_before);

  BKE_id_free(nullptr, copy);
  EXPECT_EQ(ma->paint_layers_tree->id.us, users_before);
}

TEST_F(PaintLayersGenerateTest, copied_material_owns_its_layer_trees)
{
  add_paint_layer("Bottom", add_image("Bottom"));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  bNodeTree *bottom_tree = layer_tree_find(*bmain, "Bottom");
  ASSERT_NE(bottom_tree, nullptr);
  bNodeTree *original_root = ma->paint_layers_tree;
  const int original_images = count_type(*original_root, SH_NODE_TEX_IMAGE);

  Material *copy = id_cast<Material *>(BKE_id_copy(bmain, &ma->id));
  ASSERT_NE(copy, nullptr);
  ASSERT_NE(copy->paint_layers_tree, nullptr);
  EXPECT_NE(copy->paint_layers_tree, original_root);

  /* The copy's layer tree is its own, marked with the copy's owner. */
  bNodeTree *copy_bottom = nullptr;
  for (bNode &node : copy->paint_layers_tree->nodes) {
    if (node.is_group() && node.id != nullptr && GS(node.id->name) == ID_NT &&
        node.id != &copy->paint_layers_tree->id)
    {
      copy_bottom = id_cast<bNodeTree *>(node.id);
    }
  }
  ASSERT_NE(copy_bottom, nullptr);
  EXPECT_NE(copy_bottom, bottom_tree);
  const IDProperty *props = IDP_GetProperties(&copy_bottom->id);
  ASSERT_NE(props, nullptr);
  const IDProperty *owner = IDP_GetPropertyTypeFromGroup(
      props, "pbr_paint_layers_owner", IDP_STRING);
  ASSERT_NE(owner, nullptr);
  char formatted[UUID_STRING_SIZE];
  BLI_uuid_format(formatted, copy->paint_layers_owner_uid);
  EXPECT_STREQ(IDP_string_get(owner), formatted);

  /* Regenerating the copy leaves the original's tree and groups untouched. */
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *copy));
  EXPECT_EQ(ma->paint_layers_tree, original_root);
  EXPECT_EQ(layer_tree_find(*bmain, "Bottom"), bottom_tree);
  EXPECT_EQ(count_type(*original_root, SH_NODE_TEX_IMAGE), original_images);

  BKE_id_free(bmain, copy);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Undo
 *
 * A memfile undo decodes the data-blocks whose stored state changed and keeps the others as they
 * were; the generated trees are rewritten after an undo push, so the decode can leave a tree that
 * names a map or a group the target state does not have. No node may keep an ID that is not in
 * #Main, or the next regeneration decrements the users of freed memory.
 * \{ */

TEST_F(PaintLayersGenerateTest, undo_validate_clears_dangling_node_ids_and_regenerates)
{
  Image *image = add_image("Bottom");
  add_paint_layer("Bottom", image);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  bNodeTree *group = layer_tree_find(*bmain, "Bottom");
  ASSERT_NE(group, nullptr);

  bNode *map = nullptr;
  for (bNode &node : group->nodes) {
    if (node.type_legacy == SH_NODE_TEX_IMAGE) {
      map = &node;
    }
  }
  ASSERT_NE(map, nullptr);
  ASSERT_EQ(map->id, &image->id);

  /* An image the target state does not have: it is a real data-block, but not one of #Main's. */
  Image *stray = BKE_id_new_nomain<Image>("Stray");
  ASSERT_NE(stray, nullptr);
  map->id = &stray->id;

  EXPECT_EQ(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0);
  BKE_paint_layers_undo_validate(*bmain);
  EXPECT_EQ(map->id, nullptr);
  EXPECT_NE(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0);

  /* A pointer that is still in #Main is left alone. */
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  EXPECT_EQ(layer_tree_find(*bmain, "Bottom"), group);
  map = nullptr;
  for (bNode &node : group->nodes) {
    if (node.type_legacy == SH_NODE_TEX_IMAGE) {
      map = &node;
    }
  }
  ASSERT_NE(map, nullptr);
  EXPECT_EQ(map->id, &image->id);
  BKE_paint_layers_undo_validate(*bmain);
  EXPECT_EQ(map->id, &image->id);
  EXPECT_EQ(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0);

  BKE_id_free(nullptr, stray);
}

TEST_F(PaintLayersGenerateTest, undo_prepare_detaches_generated_data_and_the_next_pass_restores)
{
  Image *image = add_image("Bottom");
  add_paint_layer("Bottom", image);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  bNodeTree *group = layer_tree_find(*bmain, "Bottom");
  ASSERT_NE(group, nullptr);
  bNode *instance = instance_find();
  ASSERT_NE(instance, nullptr);
  ASSERT_EQ(instance->id, &ma->paint_layers_tree->id);

  BKE_paint_layers_undo_prepare(*bmain);
  EXPECT_EQ(instance->id, nullptr);
  for (bNode &node : group->nodes) {
    EXPECT_EQ(node.id, nullptr);
  }
  EXPECT_NE(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0);

  /* The scheduling point puts the derived data back, into the groups the material already owns. */
  BKE_paint_layers_regenerate_tagged(*bmain);
  EXPECT_EQ(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0);
  EXPECT_EQ(layer_tree_count(*bmain), 1);
  EXPECT_EQ(layer_tree_find(*bmain, "Bottom"), group);
  instance = instance_find();
  ASSERT_NE(instance, nullptr);
  EXPECT_EQ(instance->id, &ma->paint_layers_tree->id);
  EXPECT_EQ(count_type(*ma->paint_layers_tree, SH_NODE_TEX_IMAGE), 1);
  for (bNode &node : group->nodes) {
    if (node.type_legacy == SH_NODE_TEX_IMAGE) {
      EXPECT_EQ(node.id, &image->id);
    }
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Participation
 * \{ */

TEST_F(PaintLayersGenerateTest, participation_cpu_matches_generator)
{
  /* One predicate decides whether a row takes part, for the generated graph and for the CPU stack
   * alike: every state of a record has to give the same answer on both sides. */
  const float alphas[] = {0.0f, 0.5f};
  for (const bool enabled : {true, false}) {
    for (const bool with_map : {true, false}) {
      for (const float alpha : alphas) {
        MaterialPaintLayer *layer = BKE_paint_layers_add(
            *ma, "L", nullptr, PaintLayerPlace::Above);
        ASSERT_NE(layer, nullptr);
        ASSERT_NE(BKE_paint_layers_channel_add(*ma, layer, PAINT_MATERIAL_CHANNEL_BASE_COLOR),
                  nullptr);
        BKE_paint_layers_channel_set_enabled(
            *ma, layer, PAINT_MATERIAL_CHANNEL_BASE_COLOR, enabled);
        const float value[4] = {1.0f, 0.0f, 0.0f, alpha};
        BKE_paint_layers_channel_set_value(*ma, layer, PAINT_MATERIAL_CHANNEL_BASE_COLOR, value);
        if (with_map) {
          BKE_paint_layers_channel_set_image(
              *ma, layer, PAINT_MATERIAL_CHANNEL_BASE_COLOR, add_image("Map"));
        }

        Vector<PaintMaterialCompositeImageLayer> layers;
        const bool cpu = BKE_paint_layers_composite_image_layers(
            *ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, layers);
        EXPECT_EQ(cpu,
                  paint_layers::leaf_participates(*ma, *layer, PAINT_MATERIAL_CHANNEL_BASE_COLOR))
            << "enabled=" << enabled << " map=" << with_map << " alpha=" << alpha;
        BKE_paint_layers_remove(*ma, layer);
      }
    }
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Values and topology
 * \{ */

/** A node a test drops into a generated tree to tell whether a later pass rebuilt it. A type the
 * generator never builds: the chains create Value nodes of their own, so those would survive any
 * rebuild and the sentinel would always read "kept". */
static bool tree_sentinel_set(bNodeTree &tree)
{
  return bke::node_add_static_node(nullptr, tree, SH_NODE_BLACKBODY) != nullptr;
}

static bool tree_sentinel_get(const bNodeTree &tree)
{
  for (const bNode &node : tree.nodes) {
    if (node.type_legacy == SH_NODE_BLACKBODY) {
      return true;
    }
  }
  return false;
}

TEST_F(PaintLayersGenerateTest, value_edit_does_not_rebuild_any_group)
{
  MaterialPaintLayer *bottom = add_paint_layer("Bottom", add_image("Bottom"));
  MaterialPaintLayer *fill = BKE_paint_layers_add(*ma, "Fill", nullptr, PaintLayerPlace::Above);
  ASSERT_NE(fill, nullptr);
  ASSERT_TRUE(BKE_paint_layers_set_source(*ma, fill, MA_PAINT_LAYER_SOURCE_CONSTANT));
  const float grey[4] = {0.5f, 0.5f, 0.5f, 1.0f};
  add_constant_channel(*fill, PAINT_MATERIAL_CHANNEL_BASE_COLOR, grey);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  bNodeTree *bottom_tree = layer_tree_find(*bmain, "Bottom");
  bNodeTree *fill_tree = layer_tree_find(*bmain, "Fill");
  ASSERT_NE(bottom_tree, nullptr);
  ASSERT_NE(fill_tree, nullptr);
  ASSERT_TRUE(tree_sentinel_set(*bottom_tree));
  ASSERT_TRUE(tree_sentinel_set(*fill_tree));

  /* Opacity and a Fill constant are group inputs: they change values, not topology, and never mark
   * the stack for a rebuild. */
  ASSERT_TRUE(BKE_paint_layers_set_opacity(*ma, bottom, 0.42f));
  const float green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
  ASSERT_TRUE(BKE_paint_layers_set_fill_color(*ma, fill, green));
  EXPECT_EQ(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0);

  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  EXPECT_EQ(layer_tree_find(*bmain, "Bottom"), bottom_tree);
  EXPECT_EQ(layer_tree_find(*bmain, "Fill"), fill_tree);
  EXPECT_TRUE(tree_sentinel_get(*bottom_tree));
  EXPECT_TRUE(tree_sentinel_get(*fill_tree));
}

TEST_F(PaintLayersGenerateTest, paint_opacity_does_not_rebuild_the_group)
{
  MaterialPaintLayer *layer = add_paint_layer("Paint", add_image("Paint"));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  bNodeTree *group = layer_tree_find(*bmain, "Paint");
  ASSERT_NE(group, nullptr);
  ASSERT_TRUE(tree_sentinel_set(*group));

  ASSERT_TRUE(BKE_paint_layers_set_opacity(*ma, layer, 0.3f));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  EXPECT_EQ(layer_tree_find(*bmain, "Paint"), group);
  EXPECT_TRUE(tree_sentinel_get(*group));
}

TEST_F(PaintLayersGenerateTest, reorder_rebuilds_the_root)
{
  add_paint_layer("Bottom", add_image("Bottom"));
  add_paint_layer("Top", add_image("Top"));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  bNodeTree *root = ma->paint_layers_tree;
  ASSERT_NE(root, nullptr);
  ASSERT_TRUE(tree_sentinel_set(*root));
  const int maps_before = count_type(*root, SH_NODE_TEX_IMAGE);

  /* Row order is structure: a reorder moves a row's own group in the root's chain, so the root is
   * rebuilt (the groups themselves may be kept). */
  MaterialPaintLayer *bottom = static_cast<MaterialPaintLayer *>(ma->paint_layers.first);
  MaterialPaintLayer *top = bottom->next;
  ASSERT_NE(top, nullptr);
  ASSERT_TRUE(BKE_paint_layers_reorder(*ma, top, 0));

  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  EXPECT_EQ(ma->paint_layers_tree, root);
  EXPECT_FALSE(tree_sentinel_get(*root));
  EXPECT_EQ(count_type(*root, SH_NODE_TEX_IMAGE), maps_before);
}

TEST_F(PaintLayersGenerateTest, reorder_inside_a_folder_rebuilds_the_root)
{
  MaterialPaintLayer *first = add_paint_layer("First", add_image("First"));
  MaterialPaintLayer *second = add_paint_layer("Second", add_image("Second"));
  MaterialPaintLayer *third = add_paint_layer("Third", add_image("Third"));
  MaterialPaintLayer *members[3] = {first, second, third};
  ASSERT_NE(BKE_paint_layers_group(*ma, Span<MaterialPaintLayer *>(members, 3)), nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  bNodeTree *root = ma->paint_layers_tree;
  ASSERT_NE(root, nullptr);
  ASSERT_TRUE(tree_sentinel_set(*root));

  /* Same rows, same parent, another order: the root hash is where that has to show, or the chain is
   * kept as it was and the generated graph disagrees with the description. */
  ASSERT_TRUE(BKE_paint_layers_reorder(*ma, third, 0));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  EXPECT_EQ(ma->paint_layers_tree, root);
  EXPECT_FALSE(tree_sentinel_get(*root));

  ASSERT_TRUE(tree_sentinel_set(*root));
  ASSERT_TRUE(BKE_paint_layers_move(*ma, third, second, PaintLayerPlace::Above));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  EXPECT_FALSE(tree_sentinel_get(*root));
}

TEST_F(PaintLayersGenerateTest, root_hash_depends_on_row_order)
{
  MaterialPaintLayer *first = add_paint_layer("First", add_image("First"));
  MaterialPaintLayer *second = add_paint_layer("Second", add_image("Second"));
  MaterialPaintLayer *third = add_paint_layer("Third", add_image("Third"));
  const Vector<int> wired = paint_layers::paint_layers_wired_channels(*ma);
  const uint64_t flat = paint_layers::paint_layers_root_topology_hash(*ma, wired);

  /* A reorder at the root. */
  ASSERT_TRUE(BKE_paint_layers_reorder(*ma, third, 0));
  const uint64_t reordered = paint_layers::paint_layers_root_topology_hash(*ma, wired);
  EXPECT_NE(reordered, flat);
  ASSERT_TRUE(BKE_paint_layers_reorder(*ma, third, 2));
  EXPECT_EQ(paint_layers::paint_layers_root_topology_hash(*ma, wired), flat);

  /* A reorder inside a folder, with the folder's parent and members unchanged. */
  MaterialPaintLayer *members[3] = {first, second, third};
  ASSERT_NE(BKE_paint_layers_group(*ma, Span<MaterialPaintLayer *>(members, 3)), nullptr);
  const uint64_t grouped = paint_layers::paint_layers_root_topology_hash(*ma, wired);
  ASSERT_TRUE(BKE_paint_layers_reorder(*ma, first, 2));
  const uint64_t inner_reordered = paint_layers::paint_layers_root_topology_hash(*ma, wired);
  EXPECT_NE(inner_reordered, grouped);
  ASSERT_TRUE(BKE_paint_layers_reorder(*ma, first, 0));
  EXPECT_EQ(paint_layers::paint_layers_root_topology_hash(*ma, wired), grouped);
}

TEST_F(PaintLayersGenerateTest, set_source_rebuilds_the_row)
{
  MaterialPaintLayer *layer = add_paint_layer("Paint", add_image("Paint"));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  bNodeTree *group = layer_tree_find(*bmain, "Paint");
  ASSERT_NE(group, nullptr);
  ASSERT_TRUE(tree_sentinel_set(*group));

  /* Source is structure (it decides the row's nodes and whether it carries a map at all). */
  ASSERT_TRUE(BKE_paint_layers_set_source(*ma, layer, MA_PAINT_LAYER_SOURCE_CONSTANT));
  EXPECT_NE(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  EXPECT_EQ(layer_tree_find(*bmain, "Paint"), group);
  EXPECT_FALSE(tree_sentinel_get(*group));
}

TEST_F(PaintLayersGenerateTest, rna_opacity_is_value_only)
{
  MaterialPaintLayer *layer = add_paint_layer("Paint", add_image("Paint"));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  bNodeTree *group = layer_tree_find(*bmain, "Paint");
  ASSERT_NE(group, nullptr);

  ASSERT_TRUE(BKE_paint_layers_set_opacity(*ma, layer, 0.5f));
  /* No rebuild is pending, so the tagged scheduler leaves the group exactly as it is. */
  EXPECT_EQ(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0);
  BKE_paint_layers_regenerate_tagged(*bmain);
  EXPECT_EQ(layer_tree_find(*bmain, "Paint"), group);
}

TEST_F(PaintLayersGenerateTest, repeated_regenerate_does_not_grow_the_group)
{
  MaterialPaintLayer *layer = add_paint_layer("Paint", add_image("Paint"));
  const float grey[4] = {0.5f, 0.5f, 0.5f, 1.0f};
  add_constant_channel(*layer, PAINT_MATERIAL_CHANNEL_ROUGHNESS, grey);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  bNodeTree *group = layer_tree_find(*bmain, "Paint");
  ASSERT_NE(group, nullptr);
  group->ensure_interface_cache();
  const int inputs_before = int(group->interface_inputs().size());

  /* A value edit and a regenerate with nothing else changed keep the root, so the row's interface
   * cannot gain a duplicate input on any pass. */
  for (int i = 0; i < 3; i++) {
    ASSERT_TRUE(BKE_paint_layers_set_opacity(*ma, layer, 0.3f + 0.1f * float(i)));
    ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
    group = layer_tree_find(*bmain, "Paint");
    ASSERT_NE(group, nullptr);
    group->ensure_interface_cache();
    EXPECT_EQ(int(group->interface_inputs().size()), inputs_before);
  }
}

TEST_F(PaintLayersGenerateTest, height_regenerate_does_not_link_bump_to_itself)
{
  /* The first row freezes the build default, which has no Height: the set the dialog proposes does. */
  ASSERT_TRUE(BKE_paint_layers_channel_set_mask_set(*ma, BKE_paint_layers_new_material_channel_set()));
  MaterialPaintLayer *layer = add_paint_layer("Paint", add_image("Paint"));
  add_channel(*layer, PAINT_MATERIAL_CHANNEL_HEIGHT, add_image("Height"));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  /* The second pass finds the Principled Normal already fed by our Bump: it must not be relinked. */
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  bNode *bump = nullptr;
  for (bNode &node : ma->nodetree->nodes) {
    if (node.type_legacy == SH_NODE_BUMP) {
      bump = &node;
    }
  }
  ASSERT_NE(bump, nullptr);
  bNodeSocket *bump_normal = bke::node_find_socket(*bump, SOCK_IN, "Normal"_ustr);
  ASSERT_NE(bump_normal, nullptr);
  ma->nodetree->ensure_topology_cache();
  for (bNodeLink *link : bump_normal->directly_linked_links()) {
    EXPECT_NE(link->fromnode, bump);
  }
}

TEST_F(PaintLayersGenerateTest, height_in_set_wires_the_stack_bump)
{
  /* The set the New Layered Material dialog proposes: {Base Color, Height}, no Normal. A row with a
   * Height map reaches the stack's Bump; its Normal input stays unlinked because no Normal chain
   * feeds the row. */
  const uint16_t set = uint16_t(uint16_t(1) << PAINT_MATERIAL_CHANNEL_BASE_COLOR |
                                uint16_t(1) << PAINT_MATERIAL_CHANNEL_HEIGHT);
  ASSERT_TRUE(BKE_paint_layers_channel_set_mask_set(*ma, set));

  MaterialPaintLayer *layer = add_paint_layer("Paint", add_image("Paint"));
  add_channel(*layer, PAINT_MATERIAL_CHANNEL_HEIGHT, add_image("Height"));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  ASSERT_TRUE(BKE_paint_layers_has_bump(*ma));
  const bNode *bump = BKE_paint_layers_bump_owned_find(*ma);
  ASSERT_NE(bump, nullptr);
  ma->nodetree->ensure_topology_cache();
  bNodeSocket *height_in = bke::node_find_socket(
      const_cast<bNode &>(*bump), SOCK_IN, UString::from_ptr_noinline("Height"));
  ASSERT_NE(height_in, nullptr);
  EXPECT_FALSE(height_in->directly_linked_links().is_empty());
  bNodeSocket *normal_in = bke::node_find_socket(
      const_cast<bNode &>(*bump), SOCK_IN, UString::from_ptr_noinline("Normal"));
  ASSERT_NE(normal_in, nullptr);
  EXPECT_TRUE(normal_in->directly_linked_links().is_empty());
}

TEST_F(PaintLayersGenerateTest, a_set_without_height_wires_no_bump)
{
  const uint16_t set = uint16_t(1) << PAINT_MATERIAL_CHANNEL_BASE_COLOR;
  ASSERT_TRUE(BKE_paint_layers_channel_set_mask_set(*ma, set));
  add_paint_layer("Paint", add_image("Paint"));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  EXPECT_FALSE(BKE_paint_layers_has_bump(*ma));
  EXPECT_EQ(count_type(*ma->nodetree, SH_NODE_BUMP), 0);
}

TEST_F(PaintLayersGenerateTest, height_record_starts_at_the_neutral_mid)
{
  /* A fresh record is transparent (alpha zero), but its flat value is the neutral the stack blends
   * around, so a Fill that turns Height on lays flat instead of carving a dent. */
  MaterialPaintLayer *layer = BKE_paint_layers_add(*ma, "Paint", nullptr, PaintLayerPlace::Above);
  ASSERT_NE(layer, nullptr);
  const MaterialPaintLayerChannel *record = BKE_paint_layers_channel_add(
      *ma, layer, PAINT_MATERIAL_CHANNEL_HEIGHT);
  ASSERT_NE(record, nullptr);
  EXPECT_FLOAT_EQ(record->value[0], 0.5f);
  EXPECT_FLOAT_EQ(record->value[1], 0.5f);
  EXPECT_FLOAT_EQ(record->value[2], 0.5f);
  EXPECT_FLOAT_EQ(record->value[3], 0.0f);

  /* A Fill correction copies its Base Color to a channel switched on later; Height keeps the
   * neutral instead, so turning it on never dents the relief. */
  MaterialPaintLayer *effect = BKE_paint_layers_correction_add(
      *ma, layer, "Fill", MA_PAINT_LAYER_SOURCE_CONSTANT);
  ASSERT_NE(effect, nullptr);
  const MaterialPaintLayerChannel *effect_height = BKE_paint_layers_channel_add(
      *ma, effect, PAINT_MATERIAL_CHANNEL_HEIGHT);
  ASSERT_NE(effect_height, nullptr);
  EXPECT_FLOAT_EQ(effect_height->value[0], 0.5f);
  EXPECT_FLOAT_EQ(effect_height->value[1], 0.5f);
  EXPECT_FLOAT_EQ(effect_height->value[2], 0.5f);
}

TEST_F(PaintLayersGenerateTest, layer_channel_weight_counts_only_participating_channels)
{
  /* The row wires Base Color through its map; an empty record beside it wires nothing. */
  MaterialPaintLayer *layer = add_paint_layer("Paint", add_image("Paint"));
  EXPECT_EQ(BKE_paint_layers_layer_channel_weight(*ma, *layer), 1);

  BKE_paint_layers_channel_add(*ma, layer, PAINT_MATERIAL_CHANNEL_ROUGHNESS);
  EXPECT_EQ(BKE_paint_layers_layer_channel_weight(*ma, *layer), 1);

  /* A flat value with alpha makes the record take part, so the row weighs one more. */
  const float grey[4] = {0.5f, 0.5f, 0.5f, 1.0f};
  ASSERT_TRUE(BKE_paint_layers_channel_set_value(
      *ma, layer, PAINT_MATERIAL_CHANNEL_ROUGHNESS, grey));
  EXPECT_EQ(BKE_paint_layers_layer_channel_weight(*ma, *layer), 2);
}

TEST_F(PaintLayersGenerateTest, adding_height_to_the_set_creates_no_record_and_no_bump)
{
  ASSERT_TRUE(BKE_paint_layers_channel_set_mask_set(
      *ma, uint16_t(1) << PAINT_MATERIAL_CHANNEL_BASE_COLOR));
  MaterialPaintLayer *layer = add_paint_layer("Paint", add_image("Paint"));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  ASSERT_FALSE(BKE_paint_layers_has_bump(*ma));

  /* Switching the channel on changes the set only: no row is given a record, so nothing is wired
   * and the material looks as it did. */
  ASSERT_TRUE(BKE_paint_layers_channel_set_enable(*ma, PAINT_MATERIAL_CHANNEL_HEIGHT, true));
  for (const int i : IndexRange(layer->channels_num)) {
    EXPECT_NE(layer->channels[i].channel, PAINT_MATERIAL_CHANNEL_HEIGHT);
  }
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  EXPECT_FALSE(BKE_paint_layers_has_bump(*ma));
  EXPECT_FALSE(interface_has_socket(*ma->paint_layers_tree, "Result Height", true));
}

TEST_F(PaintLayersGenerateTest, disabling_height_leaves_the_marked_bump_off_the_channel)
{
  const uint16_t set = uint16_t(uint16_t(1) << PAINT_MATERIAL_CHANNEL_BASE_COLOR |
                                uint16_t(1) << PAINT_MATERIAL_CHANNEL_HEIGHT);
  ASSERT_TRUE(BKE_paint_layers_channel_set_mask_set(*ma, set));
  MaterialPaintLayer *layer = add_paint_layer("Paint", add_image("Paint"));
  add_channel(*layer, PAINT_MATERIAL_CHANNEL_HEIGHT, add_image("Height"));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  ASSERT_TRUE(BKE_paint_layers_has_bump(*ma));

  ASSERT_TRUE(BKE_paint_layers_channel_set_enable(*ma, PAINT_MATERIAL_CHANNEL_HEIGHT, false));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  /* The Bump the stack made stays (it is a marked node) but is no longer fed by Height: the channel
   * left the set, so the graph drops it and the row keeps its record and map untouched. */
  const bNode *bump = BKE_paint_layers_bump_owned_find(*ma);
  ASSERT_NE(bump, nullptr);
  ma->nodetree->ensure_topology_cache();
  bNodeSocket *height_in = bke::node_find_socket(
      const_cast<bNode &>(*bump), SOCK_IN, UString::from_ptr_noinline("Height"));
  ASSERT_NE(height_in, nullptr);
  EXPECT_TRUE(height_in->directly_linked_links().is_empty());
  EXPECT_FALSE(interface_has_socket(*ma->paint_layers_tree, "Result Height", true));

  const MaterialPaintLayerChannel *record = nullptr;
  for (const int i : IndexRange(layer->channels_num)) {
    if (layer->channels[i].channel == PAINT_MATERIAL_CHANNEL_HEIGHT) {
      record = &layer->channels[i];
    }
  }
  ASSERT_NE(record, nullptr);
  EXPECT_NE(record->image, nullptr);
}

/** How many nodes of \a type \a tree holds itself, without descending into its groups. */
static int direct_type_count(const bNodeTree &tree, const int type)
{
  int count = 0;
  for (const bNode &node : tree.nodes) {
    if (node.type_legacy == type) {
      count++;
    }
  }
  return count;
}

/**
 * Height rides over the Normal stack: the Bump the Height channel owns sits between the Normal Map
 * and the Principled Normal, so the relief reaches the shader through the map the stack made. The
 * second regeneration finds that Bump already in the chain and has to keep it, linking a node to
 * its own output would be a cycle.
 */
TEST_F(PaintLayersGenerateTest, height_rides_over_the_normal_map_and_the_second_pass_keeps_it)
{
  ASSERT_TRUE(BKE_paint_layers_channel_set_mask_set(*ma, normal_and_height_set()));

  MaterialPaintLayer *layer = add_paint_layer("Paint", add_image("Paint"));
  add_channel(*layer, PAINT_MATERIAL_CHANNEL_NORMAL, add_image("Normal"));
  add_channel(*layer, PAINT_MATERIAL_CHANNEL_HEIGHT, add_image("Height"));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  bNodeSocket *principled_normal = principled_input("Normal");
  ASSERT_NE(principled_normal, nullptr);
  const bNodeLink *to_principled = fed_by_one(*ma->nodetree, *principled_normal);
  ASSERT_NE(to_principled, nullptr);
  ASSERT_EQ(to_principled->fromnode->type_legacy, SH_NODE_BUMP);
  bNode *bump = const_cast<bNode *>(to_principled->fromnode);
  bNodeSocket *bump_normal = bke::node_find_socket(*bump, SOCK_IN, "Normal"_ustr);
  ASSERT_NE(bump_normal, nullptr);
  const bNodeLink *to_bump = fed_by_one(*ma->nodetree, *bump_normal);
  ASSERT_NE(to_bump, nullptr);
  ASSERT_EQ(to_bump->fromnode->type_legacy, SH_NODE_NORMAL_MAP);
  bNode *normal_map = const_cast<bNode *>(to_bump->fromnode);
  EXPECT_STREQ(to_bump->fromsock->identifier, "Normal");
  /* Both ends of the chain are fed: the map by the row's own channel, the Bump's Height by the
   * row's Height map through the stack. */
  bNodeSocket *map_color = bke::node_find_socket(*normal_map, SOCK_IN, "Color"_ustr);
  ASSERT_NE(map_color, nullptr);
  EXPECT_FALSE(map_color->directly_linked_links().is_empty());
  bNodeSocket *bump_height = bke::node_find_socket(*bump, SOCK_IN, "Height"_ustr);
  ASSERT_NE(bump_height, nullptr);
  EXPECT_FALSE(bump_height->directly_linked_links().is_empty());

  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  ma->nodetree->ensure_topology_cache();
  bNodeSocket *normal_again = principled_input("Normal");
  ASSERT_NE(normal_again, nullptr);
  const bNodeLink *to_principled_again = fed_by_one(*ma->nodetree, *normal_again);
  ASSERT_NE(to_principled_again, nullptr);
  EXPECT_EQ(to_principled_again->fromnode, bump);
  EXPECT_EQ(direct_type_count(*ma->nodetree, SH_NODE_BUMP), 1);
  EXPECT_EQ(direct_type_count(*ma->nodetree, SH_NODE_NORMAL_MAP), 1);
}

/**
 * Height turned off after a Normal + Height pass: the next pass puts the Normal Map straight back
 * on the Principled Normal. The marked Bump stays in the tree -- it is the response panel's node,
 * not the channel's -- but off the channel: its output feeds nothing, its Height input lost the
 * stack output it read, and its Normal input keeps the Normal Map the earlier pass put there.
 */
TEST_F(PaintLayersGenerateTest, disabling_height_after_normal_puts_the_normal_map_back_in_front)
{
  ASSERT_TRUE(BKE_paint_layers_channel_set_mask_set(*ma, normal_and_height_set()));

  MaterialPaintLayer *layer = add_paint_layer("Paint", add_image("Paint"));
  add_channel(*layer, PAINT_MATERIAL_CHANNEL_NORMAL, add_image("Normal"));
  add_channel(*layer, PAINT_MATERIAL_CHANNEL_HEIGHT, add_image("Height"));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  bNodeSocket *principled_normal = principled_input("Normal");
  ASSERT_NE(principled_normal, nullptr);
  const bNodeLink *to_principled = fed_by_one(*ma->nodetree, *principled_normal);
  ASSERT_NE(to_principled, nullptr);
  ASSERT_EQ(to_principled->fromnode->type_legacy, SH_NODE_BUMP);
  bNode *bump = const_cast<bNode *>(to_principled->fromnode);
  bNodeSocket *bump_normal = bke::node_find_socket(*bump, SOCK_IN, "Normal"_ustr);
  ASSERT_NE(bump_normal, nullptr);
  const bNodeLink *to_bump = fed_by_one(*ma->nodetree, *bump_normal);
  ASSERT_NE(to_bump, nullptr);
  ASSERT_EQ(to_bump->fromnode->type_legacy, SH_NODE_NORMAL_MAP);
  bNode *normal_map = const_cast<bNode *>(to_bump->fromnode);

  ASSERT_TRUE(BKE_paint_layers_channel_set_enable(*ma, PAINT_MATERIAL_CHANNEL_HEIGHT, false));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  ma->nodetree->ensure_topology_cache();

  bNodeSocket *normal_after = principled_input("Normal");
  ASSERT_NE(normal_after, nullptr);
  const bNodeLink *to_principled_after = fed_by_one(*ma->nodetree, *normal_after);
  ASSERT_NE(to_principled_after, nullptr);
  EXPECT_EQ(to_principled_after->fromnode, normal_map);
  EXPECT_STREQ(to_principled_after->fromsock->identifier, "Normal");

  const bNode *bump_left = BKE_paint_layers_bump_owned_find(*ma);
  ASSERT_NE(bump_left, nullptr);
  EXPECT_EQ(bump_left, bump) << "the marked Bump is kept, never rebuilt";
  bNodeSocket *bump_out = bke::node_find_socket(
      const_cast<bNode &>(*bump_left), SOCK_OUT, "Normal"_ustr);
  ASSERT_NE(bump_out, nullptr);
  EXPECT_TRUE(bump_out->directly_linked_links().is_empty());
  bNodeSocket *bump_normal_left = bke::node_find_socket(
      const_cast<bNode &>(*bump_left), SOCK_IN, "Normal"_ustr);
  ASSERT_NE(bump_normal_left, nullptr);
  const bNodeLink *still_fed = fed_by_one(*ma->nodetree, *bump_normal_left);
  ASSERT_NE(still_fed, nullptr);
  EXPECT_EQ(still_fed->fromnode, normal_map);
  bNodeSocket *bump_height_left = bke::node_find_socket(
      const_cast<bNode &>(*bump_left), SOCK_IN, "Height"_ustr);
  ASSERT_NE(bump_height_left, nullptr);
  EXPECT_TRUE(bump_height_left->directly_linked_links().is_empty());
  EXPECT_FALSE(interface_has_socket(*ma->paint_layers_tree, "Result Height", true));
}

/**
 * A Normal Map the author wired into the Principled Normal before the stack was generated: Height
 * takes that whole chain as the Bump's Normal input instead of replacing it, so the author's relief
 * still reaches the shader, only through the stack's own node.
 */
TEST_F(PaintLayersGenerateTest, height_rides_over_a_users_normal_map)
{
  ASSERT_TRUE(BKE_paint_layers_channel_set_mask_set(
      *ma, uint16_t(uint16_t(1) << PAINT_MATERIAL_CHANNEL_BASE_COLOR |
                   uint16_t(1) << PAINT_MATERIAL_CHANNEL_HEIGHT)));

  bNode *principled = principled_with_output_add(*ma->nodetree);
  ASSERT_NE(principled, nullptr);
  Image *user_image = add_image("UserNormal");
  bNode *user_tex = bke::node_add_static_node(nullptr, *ma->nodetree, SH_NODE_TEX_IMAGE);
  ASSERT_NE(user_tex, nullptr);
  user_tex->id = &user_image->id;
  bNode *user_map = bke::node_add_static_node(nullptr, *ma->nodetree, SH_NODE_NORMAL_MAP);
  ASSERT_NE(user_map, nullptr);
  bNodeSocket *user_map_color = bke::node_find_socket(*user_map, SOCK_IN, "Color"_ustr);
  ASSERT_NE(user_map_color, nullptr);
  bke::node_add_link(*ma->nodetree,
                     *user_tex,
                     *bke::node_find_socket(*user_tex, SOCK_OUT, "Color"_ustr),
                     *user_map,
                     *user_map_color);
  bNodeSocket *principled_normal = bke::node_find_socket(*principled, SOCK_IN, "Normal"_ustr);
  ASSERT_NE(principled_normal, nullptr);
  bke::node_add_link(*ma->nodetree,
                     *user_map,
                     *bke::node_find_socket(*user_map, SOCK_OUT, "Normal"_ustr),
                     *principled,
                     *principled_normal);

  MaterialPaintLayer *layer = add_paint_layer("Paint", add_image("Paint"));
  add_channel(*layer, PAINT_MATERIAL_CHANNEL_HEIGHT, add_image("Height"));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  const bNode *bump_const = BKE_paint_layers_bump_owned_find(*ma);
  ASSERT_NE(bump_const, nullptr);
  bNode *bump = const_cast<bNode *>(bump_const);
  const bNodeLink *to_principled = fed_by_one(*ma->nodetree, *principled_normal);
  ASSERT_NE(to_principled, nullptr);
  EXPECT_EQ(to_principled->fromnode, bump);
  bNodeSocket *bump_normal = bke::node_find_socket(*bump, SOCK_IN, "Normal"_ustr);
  ASSERT_NE(bump_normal, nullptr);
  const bNodeLink *to_bump = fed_by_one(*ma->nodetree, *bump_normal);
  ASSERT_NE(to_bump, nullptr);
  EXPECT_EQ(to_bump->fromnode, user_map);
  /* The author's own chain is untouched: their map still reads their texture. */
  const bNodeLink *user_color = fed_by_one(*ma->nodetree, *user_map_color);
  ASSERT_NE(user_color, nullptr);
  EXPECT_EQ(user_color->fromnode, user_tex);
}

/** The same as above with a Bump the author built: the stack's Bump takes the author's Bump as its
 * Normal input, so a hand-built relief is not dropped when Height is added. */
TEST_F(PaintLayersGenerateTest, height_rides_over_a_users_bump)
{
  ASSERT_TRUE(BKE_paint_layers_channel_set_mask_set(
      *ma, uint16_t(uint16_t(1) << PAINT_MATERIAL_CHANNEL_BASE_COLOR |
                   uint16_t(1) << PAINT_MATERIAL_CHANNEL_HEIGHT)));

  bNode *principled = principled_with_output_add(*ma->nodetree);
  ASSERT_NE(principled, nullptr);
  bNode *user_bump = bke::node_add_static_node(nullptr, *ma->nodetree, SH_NODE_BUMP);
  ASSERT_NE(user_bump, nullptr);
  bNode *user_noise = bke::node_add_static_node(nullptr, *ma->nodetree, SH_NODE_TEX_NOISE);
  ASSERT_NE(user_noise, nullptr);
  bke::node_add_link(*ma->nodetree,
                     *user_noise,
                     *bke::node_find_socket(*user_noise, SOCK_OUT, "Fac"_ustr),
                     *user_bump,
                     *bke::node_find_socket(*user_bump, SOCK_IN, "Height"_ustr));
  bNodeSocket *principled_normal = bke::node_find_socket(*principled, SOCK_IN, "Normal"_ustr);
  ASSERT_NE(principled_normal, nullptr);
  bke::node_add_link(*ma->nodetree,
                     *user_bump,
                     *bke::node_find_socket(*user_bump, SOCK_OUT, "Normal"_ustr),
                     *principled,
                     *principled_normal);

  MaterialPaintLayer *layer = add_paint_layer("Paint", add_image("Paint"));
  add_channel(*layer, PAINT_MATERIAL_CHANNEL_HEIGHT, add_image("Height"));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  const bNode *bump_const = BKE_paint_layers_bump_owned_find(*ma);
  ASSERT_NE(bump_const, nullptr);
  EXPECT_NE(bump_const, user_bump) << "the author's Bump is never claimed";
  bNode *bump = const_cast<bNode *>(bump_const);
  const bNodeLink *to_principled = fed_by_one(*ma->nodetree, *principled_normal);
  ASSERT_NE(to_principled, nullptr);
  EXPECT_EQ(to_principled->fromnode, bump);
  bNodeSocket *bump_normal = bke::node_find_socket(*bump, SOCK_IN, "Normal"_ustr);
  ASSERT_NE(bump_normal, nullptr);
  const bNodeLink *to_bump = fed_by_one(*ma->nodetree, *bump_normal);
  ASSERT_NE(to_bump, nullptr);
  EXPECT_EQ(to_bump->fromnode, user_bump);
  /* The author's Bump keeps its own Height. */
  bNodeSocket *user_height = bke::node_find_socket(*user_bump, SOCK_IN, "Height"_ustr);
  ASSERT_NE(user_height, nullptr);
  const bNodeLink *user_fed = fed_by_one(*ma->nodetree, *user_height);
  ASSERT_NE(user_fed, nullptr);
  EXPECT_EQ(user_fed->fromnode, user_noise);
}

TEST_F(PaintLayersGenerateTest, response_edit_reaches_the_owned_nodes_without_a_rebuild)
{
  ASSERT_TRUE(BKE_paint_layers_channel_set_mask_set(*ma, BKE_paint_layers_new_material_channel_set()));
  MaterialPaintLayer *layer = add_paint_layer("Paint", add_image("Paint"));
  add_channel(*layer, PAINT_MATERIAL_CHANNEL_HEIGHT, add_image("Height"));
  add_channel(*layer, PAINT_MATERIAL_CHANNEL_NORMAL, add_image("Normal"));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  /* The regeneration created and marked the nodes; the response panel's read-only flags agree. */
  ASSERT_TRUE(BKE_paint_layers_has_bump(*ma));
  ASSERT_TRUE(BKE_paint_layers_has_normal_map(*ma));
  bNode *bump = nullptr;
  bNode *normal_map = nullptr;
  for (bNode &node : ma->nodetree->nodes) {
    if (node.type_legacy == SH_NODE_BUMP) {
      bump = &node;
    }
    else if (node.type_legacy == SH_NODE_NORMAL_MAP) {
      normal_map = &node;
    }
  }
  ASSERT_NE(bump, nullptr);
  ASSERT_NE(normal_map, nullptr);
  const bNodeSocket *distance_socket = bke::node_find_socket(*bump, SOCK_IN, "Distance"_ustr);
  ASSERT_NE(distance_socket, nullptr);
  const float distance_before = static_cast<const bNodeSocketValueFloat *>(
                                    distance_socket->default_value)
                                    ->value;

  /* A response edit is a value: the owned nodes' sockets take it in place, and no rebuild is
   * asked for. */
  paint_layers::paint_layers_kept_group_rebuild_count_reset();
  ASSERT_TRUE(BKE_paint_layers_bump_strength_set(*ma, 0.5f));
  ASSERT_TRUE(BKE_paint_layers_bump_distance_set(*ma, 4.0f));
  ASSERT_TRUE(BKE_paint_layers_normal_strength_set(*ma, 0.25f));
  EXPECT_EQ(BKE_paint_layers_bump_strength(*ma), 0.5f);
  EXPECT_EQ(BKE_paint_layers_bump_distance(*ma), 4.0f);
  EXPECT_EQ(BKE_paint_layers_normal_strength(*ma), 0.25f);
  EXPECT_EQ(static_cast<const bNodeSocketValueFloat *>(
                bke::node_find_socket(*bump, SOCK_IN, "Strength"_ustr)->default_value)
                ->value,
            0.5f);
  EXPECT_EQ(static_cast<const bNodeSocketValueFloat *>(
                bke::node_find_socket(*bump, SOCK_IN, "Distance"_ustr)->default_value)
                ->value,
            4.0f);
  EXPECT_EQ(static_cast<const bNodeSocketValueFloat *>(
                bke::node_find_socket(*normal_map, SOCK_IN, "Strength"_ustr)->default_value)
                ->value,
            0.25f);
  EXPECT_EQ(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0);

  /* A regenerate after the edits keeps the groups (no rebuild was needed) and the values: the
   * description carries them now, the sync writes them back. */
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  EXPECT_EQ(paint_layers::paint_layers_kept_group_rebuild_count(), 0);
  EXPECT_EQ(static_cast<const bNodeSocketValueFloat *>(
                bke::node_find_socket(*bump, SOCK_IN, "Distance"_ustr)->default_value)
                ->value,
            4.0f);
  EXPECT_NE(4.0f, distance_before);
}

/**
 * A response edit never claims a node the stack did not mark. The marker is what makes a Bump or
 * Normal Map the stack's own, so a tree without it is the user's; a slider stores its value and
 * leaves the node alone until a regeneration adopts it (the compatibility path for a tree written
 * before the marker).
 */
TEST_F(PaintLayersGenerateTest, response_edit_leaves_an_unmarked_bump_alone)
{
  ASSERT_TRUE(BKE_paint_layers_channel_set_mask_set(*ma, BKE_paint_layers_new_material_channel_set()));
  MaterialPaintLayer *layer = add_paint_layer("Paint", add_image("Paint"));
  add_channel(*layer, PAINT_MATERIAL_CHANNEL_HEIGHT, add_image("Height"));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  bNode *bump = nullptr;
  for (bNode &node : ma->nodetree->nodes) {
    if (node.type_legacy == SH_NODE_BUMP) {
      bump = &node;
    }
  }
  ASSERT_NE(bump, nullptr);
  IDProperty *marker = IDP_GetPropertyFromGroup(bump->system_properties,
                                                paint_layers::RESPONSE_NODE_KEY_PROP);
  ASSERT_NE(marker, nullptr);
  IDP_FreeFromGroup(bump->system_properties, marker);
  const bNodeSocket *strength_socket = bke::node_find_socket(*bump, SOCK_IN, "Strength"_ustr);
  ASSERT_NE(strength_socket, nullptr);
  const float strength_before =
      static_cast<const bNodeSocketValueFloat *>(strength_socket->default_value)->value;

  ASSERT_TRUE(BKE_paint_layers_bump_strength_set(*ma, 0.25f));
  /* The user's node kept its value, was not marked, and is still not what the panel reads. */
  EXPECT_EQ(static_cast<const bNodeSocketValueFloat *>(strength_socket->default_value)->value,
            strength_before);
  EXPECT_FALSE(BKE_paint_layers_has_bump(*ma));
  /* The edit is stored, not dropped: the next regeneration adopts the node and writes it. */
  EXPECT_EQ(BKE_paint_layers_bump_strength(*ma), 0.25f);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  ASSERT_TRUE(BKE_paint_layers_has_bump(*ma));
  EXPECT_EQ(BKE_paint_layers_bump_strength(*ma), 0.25f);
  const bNode *owned = BKE_paint_layers_bump_owned_find(*ma);
  ASSERT_NE(owned, nullptr);
  const bNodeSocket *owned_strength = bke::node_find_socket(*owned, SOCK_IN, "Strength"_ustr);
  ASSERT_NE(owned_strength, nullptr);
  EXPECT_EQ(static_cast<const bNodeSocketValueFloat *>(owned_strength->default_value)->value,
            0.25f);
}

/**
 * Adoption reads a hand-tuned node's values once, when the stack first claims it. After that the
 * material's field is the authority: a later regeneration must not overwrite a slider edit with
 * what the socket happened to hold when the marker was removed.
 */
TEST_F(PaintLayersGenerateTest, response_adoption_reads_a_hand_tuned_node_once)
{
  ASSERT_TRUE(BKE_paint_layers_channel_set_mask_set(*ma, BKE_paint_layers_new_material_channel_set()));
  MaterialPaintLayer *layer = add_paint_layer("Paint", add_image("Paint"));
  add_channel(*layer, PAINT_MATERIAL_CHANNEL_HEIGHT, add_image("Height"));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  bNode *bump = nullptr;
  for (bNode &node : ma->nodetree->nodes) {
    if (node.type_legacy == SH_NODE_BUMP) {
      bump = &node;
    }
  }
  ASSERT_NE(bump, nullptr);
  IDProperty *marker = IDP_GetPropertyFromGroup(bump->system_properties,
                                                paint_layers::RESPONSE_NODE_KEY_PROP);
  ASSERT_NE(marker, nullptr);
  IDP_FreeFromGroup(bump->system_properties, marker);
  static_cast<bNodeSocketValueFloat *>(
      bke::node_find_socket(*bump, SOCK_IN, "Strength"_ustr)->default_value)
      ->value = 3.0f;

  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  EXPECT_FLOAT_EQ(BKE_paint_layers_bump_strength(*ma), 3.0f);

  /* The node is the stack's own now, so the next regeneration keeps the slider's value. */
  ASSERT_TRUE(BKE_paint_layers_bump_strength_set(*ma, 5.0f));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  EXPECT_FLOAT_EQ(BKE_paint_layers_bump_strength(*ma), 5.0f);
  const bNode *owned = BKE_paint_layers_bump_owned_find(*ma);
  ASSERT_NE(owned, nullptr);
  EXPECT_FLOAT_EQ(
      static_cast<const bNodeSocketValueFloat *>(
          bke::node_find_socket(*owned, SOCK_IN, "Strength"_ustr)->default_value)
          ->value,
      5.0f);
}

/**
 * A Bump the stack did not wire is the material's author's own. Adoption is what makes a node the
 * stack's own, and it only takes a node the generator itself fed -- the first node of the type is
 * what the old search took, which claimed a Bump driven by anything the author built.
 */
TEST_F(PaintLayersGenerateTest, response_never_adopts_a_users_own_bump)
{
  ASSERT_TRUE(BKE_paint_layers_channel_set_mask_set(*ma, BKE_paint_layers_new_material_channel_set()));
  MaterialPaintLayer *layer = add_paint_layer("Paint", add_image("Paint"));
  add_channel(*layer, PAINT_MATERIAL_CHANNEL_HEIGHT, add_image("Height"));

  /* The author's Bump, driven by a Noise texture rather than the stack's Height. */
  bNode *user_bump = bke::node_add_static_node(nullptr, *ma->nodetree, SH_NODE_BUMP);
  ASSERT_NE(user_bump, nullptr);
  bNode *noise = bke::node_add_static_node(nullptr, *ma->nodetree, SH_NODE_TEX_NOISE);
  ASSERT_NE(noise, nullptr);
  bke::node_add_link(*ma->nodetree,
                     *noise,
                     *bke::node_find_socket(*noise, SOCK_OUT, "Fac"_ustr),
                     *user_bump,
                     *bke::node_find_socket(*user_bump, SOCK_IN, "Height"_ustr));
  const bNodeSocket *user_strength = bke::node_find_socket(*user_bump, SOCK_IN, "Strength"_ustr);
  ASSERT_NE(user_strength, nullptr);
  static_cast<bNodeSocketValueFloat *>(user_strength->default_value)->value = 0.75f;

  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  /* The marker went to a node the stack built beside it, never to the author's. */
  EXPECT_EQ(
      paint_layers::prop_string_get(user_bump->system_properties,
                                    paint_layers::RESPONSE_NODE_KEY_PROP),
      nullptr);
  const bNode *owned = BKE_paint_layers_bump_owned_find(*ma);
  ASSERT_NE(owned, nullptr);
  EXPECT_NE(owned, user_bump);

  /* And a slider leaves the author's Strength exactly where it was. */
  ASSERT_TRUE(BKE_paint_layers_bump_strength_set(*ma, 0.25f));
  EXPECT_FLOAT_EQ(
      static_cast<const bNodeSocketValueFloat *>(user_strength->default_value)->value, 0.75f);
  EXPECT_NE(static_cast<const bNodeSocketValueFloat *>(
                bke::node_find_socket(*owned, SOCK_IN, "Strength"_ustr)->default_value)
                ->value,
            0.75f);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Layout grid
 * \{ */

TEST(PaintLayersLayoutGrid, grids_are_independent)
{
  paint_layers::layout::LayoutGrid a;
  paint_layers::layout::LayoutGrid b;
  a.at(paint_layers::layout::Column::Source, 5);
  /* A second grid starts from row zero, whatever the first one has claimed. */
  const paint_layers::layout::Cursor fresh = b.at(paint_layers::layout::Column::Source, 0);
  EXPECT_FLOAT_EQ(fresh.y, 0.0f);
  EXPECT_FLOAT_EQ(fresh.x, paint_layers::layout::kColumnWidth);
}

TEST(PaintLayersLayoutGrid, lane_starts_past_the_previous_lane)
{
  paint_layers::layout::LayoutGrid grid;
  {
    paint_layers::layout::LayoutGrid::LaneScope lane0(grid, 0);
    grid.at(paint_layers::layout::Column::Source, 3);
  }
  paint_layers::layout::LayoutGrid::LaneScope lane1(grid, 1);
  const paint_layers::layout::Cursor cursor = grid.at(paint_layers::layout::Column::Source, 0);
  /* Base of lane 1: the tallest row of lane 0 (3) plus the two-row gap. */
  EXPECT_FLOAT_EQ(cursor.y, -5.0f * paint_layers::layout::kRowPitch);
}

TEST(PaintLayersLayoutGrid, lane_scope_restores_the_previous_lane)
{
  paint_layers::layout::LayoutGrid grid;
  paint_layers::layout::LayoutGrid::LaneScope outer(grid, 0);
  grid.at(paint_layers::layout::Column::Source, 2);
  {
    paint_layers::layout::LayoutGrid::LaneScope inner(grid, 1);
  }
  /* Back in lane 0: row 0 is the lane's own first row again. */
  EXPECT_FLOAT_EQ(grid.at(paint_layers::layout::Column::Source, 0).y, 0.0f);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Global channel set
 * \{ */

TEST_F(PaintLayersGenerateTest, channel_out_of_the_set_is_not_wired)
{
  MaterialPaintLayer *layer = add_paint_layer(
      "Paint", add_image("Map"), PAINT_MATERIAL_CHANNEL_METALLIC);

  EXPECT_TRUE(paint_layers::leaf_participates(*ma, *layer, PAINT_MATERIAL_CHANNEL_METALLIC));
  Vector<int> wired = paint_layers::paint_layers_wired_channels(*ma);
  EXPECT_TRUE(std::find(wired.begin(), wired.end(), PAINT_MATERIAL_CHANNEL_METALLIC) !=
              wired.end());

  /* Dropping the channel from the set filters the row out without touching its record or map. */
  ASSERT_TRUE(BKE_paint_layers_channel_set_enable(*ma, PAINT_MATERIAL_CHANNEL_METALLIC, false));
  EXPECT_FALSE(paint_layers::leaf_participates(*ma, *layer, PAINT_MATERIAL_CHANNEL_METALLIC));
  wired = ::blender::bke::paint_layers::paint_layers_wired_channels(*ma);
  EXPECT_TRUE(std::find(wired.begin(), wired.end(), PAINT_MATERIAL_CHANNEL_METALLIC) ==
              wired.end());
  ASSERT_EQ(layer->channels_num, 1);
  EXPECT_NE(layer->channels[0].image, nullptr);

  /* Adding it back restores participation. */
  ASSERT_TRUE(BKE_paint_layers_channel_set_enable(*ma, PAINT_MATERIAL_CHANNEL_METALLIC, true));
  EXPECT_TRUE(paint_layers::leaf_participates(*ma, *layer, PAINT_MATERIAL_CHANNEL_METALLIC));
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name UV mapping
 * \{ */

/** A Fill row whose Base Color is backed by a map. */
static MaterialPaintLayer *mapping_fill_add(PaintLayersGenerateTest &test, const char *name)
{
  MaterialPaintLayer *fill = BKE_paint_layers_add(*test.ma, name, nullptr, PaintLayerPlace::Above);
  EXPECT_TRUE(BKE_paint_layers_set_source(*test.ma, fill, MA_PAINT_LAYER_SOURCE_CONSTANT));
  test.add_channel(*fill, PAINT_MATERIAL_CHANNEL_BASE_COLOR, test.add_image(name));
  return fill;
}

/** The nodes of \a tree that feed the `Vector` input of an Image Texture, by type. */
static Vector<int> image_vector_sources(const bNodeTree &tree)
{
  Vector<int> types;
  for (const bNodeLink &link : tree.links) {
    if (link.tonode->type_legacy == SH_NODE_TEX_IMAGE && STREQ(link.tosock->identifier, "Vector")) {
      types.append(link.fromnode->type_legacy);
    }
  }
  return types;
}

TEST_F(PaintLayersGenerateTest, mapping_builds_one_node_fed_by_one_coordinate_source)
{
  MaterialPaintLayer *fill = mapping_fill_add(*this, "Fill");
  /* A second map in another channel of the same row shares the one Mapping. */
  add_channel(*fill, PAINT_MATERIAL_CHANNEL_ROUGHNESS, add_image("FillRough"));
  const float offset[2] = {0.25f, 0.5f};
  ASSERT_TRUE(BKE_paint_layers_mapping_set_offset(*ma, fill, offset));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  bNodeTree *group = layer_tree_find(*bmain, "Fill");
  ASSERT_NE(group, nullptr);
  EXPECT_EQ(count_type(*group, SH_NODE_MAPPING), 1);
  EXPECT_EQ(count_type(*group, SH_NODE_TEX_COORD), 1);
  EXPECT_EQ(count_type(*group, SH_NODE_TEX_IMAGE), 2);
  const Vector<int> sources = image_vector_sources(*group);
  ASSERT_EQ(sources.size(), 2);
  EXPECT_EQ(sources[0], SH_NODE_MAPPING);
  EXPECT_EQ(sources[1], SH_NODE_MAPPING);
  EXPECT_TRUE(interface_has_socket(*group, "Fill Mapping Offset", false));
  EXPECT_TRUE(interface_has_socket(*group, "Fill Mapping Scale", false));
  EXPECT_TRUE(interface_has_socket(*group, "Fill Mapping Rotation", false));
}

TEST_F(PaintLayersGenerateTest, an_identity_mapping_builds_no_mapping_and_crossing_it_rebuilds)
{
  MaterialPaintLayer *fill = mapping_fill_add(*this, "Fill");
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  bNodeTree *group = layer_tree_find(*bmain, "Fill");
  ASSERT_NE(group, nullptr);
  EXPECT_EQ(count_type(*group, SH_NODE_MAPPING), 0)
      << "an identity mapping with Repeat reads the map as the unmapped path does";
  EXPECT_EQ(count_type(*group, SH_NODE_TEX_COORD), 0);
  EXPECT_FALSE(interface_has_socket(*group, "Fill Mapping Offset", false));

  /* Moving off identity adds the chain, which is a shape change and not a value-only sync. */
  ma->paint_layers_flag &= ~MA_PAINT_LAYERS_REGEN;
  const float offset[2] = {0.25f, 0.0f};
  ASSERT_TRUE(BKE_paint_layers_mapping_set_offset(*ma, fill, offset));
  EXPECT_NE(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  group = layer_tree_find(*bmain, "Fill");
  ASSERT_NE(group, nullptr);
  EXPECT_EQ(count_type(*group, SH_NODE_MAPPING), 1);

  /* Returning to identity takes it away again. */
  ma->paint_layers_flag &= ~MA_PAINT_LAYERS_REGEN;
  const float zero[2] = {0.0f, 0.0f};
  ASSERT_TRUE(BKE_paint_layers_mapping_set_offset(*ma, fill, zero));
  EXPECT_NE(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  group = layer_tree_find(*bmain, "Fill");
  ASSERT_NE(group, nullptr);
  EXPECT_EQ(count_type(*group, SH_NODE_MAPPING), 0);
}

TEST_F(PaintLayersGenerateTest, an_unmapped_row_builds_no_mapping_and_no_coordinate)
{
  MaterialPaintLayer *fill = mapping_fill_add(*this, "Fill");
  /* A new row is made with its mapping on: switching it off is what makes the row unmapped. */
  ASSERT_TRUE(BKE_paint_layers_mapping_set_enabled(*ma, fill, false));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  bNodeTree *group = layer_tree_find(*bmain, "Fill");
  ASSERT_NE(group, nullptr);
  EXPECT_EQ(count_type(*group, SH_NODE_MAPPING), 0);
  EXPECT_EQ(count_type(*group, SH_NODE_TEX_COORD), 0);
  EXPECT_TRUE(image_vector_sources(*group).is_empty()) << "the map keeps the implicit UV";
  EXPECT_FALSE(interface_has_socket(*group, "Fill Mapping Offset", false));

  /* Paint rows never map: strokes address the raw UV. */
  MaterialPaintLayer *painted = add_paint_layer("Painted", add_image("Painted"));
  EXPECT_FALSE(BKE_paint_layers_mapping_set_enabled(*ma, painted, true));
}

/** A square map the crop tests validate against a 1024 logical side. \a tiled builds the production
 * shape: a tiled image holding only the base tile 1001. */
static Image *crop_map_add(Main &bmain, const char *name, const bool tiled = false)
{
  const float color[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  return BKE_image_add_generated(
      &bmain, 512, 512, name, 32, false, IMA_GENTYPE_BLANK, color, false, false, tiled);
}

/** A Curve Patch effect on \a owner with \a map in Base Color and, when given, the content
 * rectangle it was cropped to. */
static MaterialPaintLayer *curve_patch_crop_effect_add(PaintLayersGenerateTest &test,
                                                       MaterialPaintLayer &owner,
                                                       Image &map,
                                                       const float *rect)
{
  MaterialPaintLayer *effect =
      BKE_paint_layers_curve_patch_effect_add(*test.ma, &owner, "Patch", *test.bmain);
  EXPECT_NE(effect, nullptr);
  if (effect == nullptr) {
    return nullptr;
  }
  EXPECT_TRUE(BKE_paint_layers_channel_set_image(
      *test.ma, effect, PAINT_MATERIAL_CHANNEL_BASE_COLOR, &map));
  if (rect != nullptr) {
    BKE_paint_layers_content_rect_set(*test.ma, *effect, rect);
  }
  return effect;
}

/** The Image Texture node of \a tree reading \a image, or null. */
static bNode *image_map_node_find(const bNodeTree &tree, const Image &image)
{
  for (const bNode &node : tree.nodes) {
    if (node.type_legacy == SH_NODE_TEX_IMAGE && node.id == &image.id) {
      return const_cast<bNode *>(&node);
    }
  }
  return nullptr;
}

/**
 * Assert \a map reads through the test rectangle's crop Mapping: a Point Mapping fed by the
 * object's UV, `location = -0.5`, `scale = 2`, onto a Clip-sampling map node.
 */
static void expect_test_rect_crop_mapping(const bNodeTree &group, const Image &map)
{
  bNode *map_node = image_map_node_find(group, map);
  ASSERT_NE(map_node, nullptr);

  /* The image reads from the crop Mapping, which itself reads the object's UV: an unlinked Mapping
   * Vector would be its constant (0,0,0), not the UV. */
  bNodeSocket *vector = bke::node_find_socket(*map_node, SOCK_IN, "Vector"_ustr);
  ASSERT_NE(vector, nullptr);
  const bNodeLink *crop_link = PaintLayersGenerateTest::fed_by_one(group, *vector);
  ASSERT_NE(crop_link, nullptr);
  bNode *crop = crop_link->fromnode;
  ASSERT_EQ(crop->type_legacy, int(SH_NODE_MAPPING));
  EXPECT_EQ(crop->custom1, NODE_MAPPING_TYPE_POINT);
  bNodeSocket *crop_vector = bke::node_find_socket(*crop, SOCK_IN, "Vector"_ustr);
  ASSERT_NE(crop_vector, nullptr);
  const bNodeLink *uv_link = PaintLayersGenerateTest::fed_by_one(group, *crop_vector);
  ASSERT_NE(uv_link, nullptr);
  ASSERT_EQ(uv_link->fromnode->type_legacy, int(SH_NODE_TEX_COORD));
  EXPECT_STREQ(uv_link->fromsock->identifier, "UV");

  bNodeSocket *location = bke::node_find_socket(*crop, SOCK_IN, "Location"_ustr);
  bNodeSocket *scale = bke::node_find_socket(*crop, SOCK_IN, "Scale"_ustr);
  ASSERT_NE(location, nullptr);
  ASSERT_NE(scale, nullptr);
  const auto *location_value = static_cast<const bNodeSocketValueVector *>(
      location->default_value);
  const auto *scale_value = static_cast<const bNodeSocketValueVector *>(scale->default_value);
  ASSERT_NE(location_value, nullptr);
  ASSERT_NE(scale_value, nullptr);
  EXPECT_FLOAT_EQ(location_value->value[0], -0.5f);
  EXPECT_FLOAT_EQ(location_value->value[1], -0.5f);
  EXPECT_FLOAT_EQ(location_value->value[2], 0.0f);
  EXPECT_FLOAT_EQ(scale_value->value[0], 2.0f);
  EXPECT_FLOAT_EQ(scale_value->value[1], 2.0f);
  EXPECT_FLOAT_EQ(scale_value->value[2], 1.0f);

  const NodeTexImage *storage = static_cast<const NodeTexImage *>(map_node->storage);
  ASSERT_NE(storage, nullptr);
  EXPECT_EQ(storage->extension, SHD_IMAGE_EXTENSION_CLIP);
}

/**
 * Assert the map's Alpha and Color are masked by the crop rectangle's own unit-square factor:
 * `Alpha = map alpha x inside`, and `Color = mix(black, map color, inside)`. The factor is the
 * product of the two Compare nodes (`floor(a) == 0`) over the crop Mapping's output, so the texels
 * outside the stored rectangle are zero even on a tiled map, whose missing UDIM tile would otherwise
 * sample the magenta fallback. This is the graph-side guarantee that the CPU resample's transparent
 * outside is matched.
 */
static void expect_test_rect_crop_mask(const bNodeTree &group, const Image &map)
{
  bNode *map_node = image_map_node_find(group, map);
  ASSERT_NE(map_node, nullptr);

  bNodeSocket *alpha = bke::node_find_socket(*map_node, SOCK_OUT, "Alpha"_ustr);
  ASSERT_NE(alpha, nullptr);
  const bNodeLink *alpha_link = PaintLayersGenerateTest::fed_by_one(group, *alpha);
  ASSERT_NE(alpha_link, nullptr);
  /* `alpha` is an output socket, so the link's consumer is `tonode`, not `fromnode` (the map). */
  bNode *alpha_mul = alpha_link->tonode;
  ASSERT_EQ(alpha_mul->type_legacy, int(SH_NODE_MATH));
  EXPECT_EQ(alpha_mul->custom1, NODE_MATH_MULTIPLY);

  bNodeSocket *alpha_a = bke::node_find_socket(*alpha_mul, SOCK_IN, "Value"_ustr);
  bNodeSocket *alpha_b = bke::node_find_socket(*alpha_mul, SOCK_IN, "Value_001"_ustr);
  ASSERT_NE(alpha_a, nullptr);
  ASSERT_NE(alpha_b, nullptr);
  bNodeSocket *mask_input = (alpha_link->tosock == alpha_a) ? alpha_b : alpha_a;
  const bNodeLink *mask_link = PaintLayersGenerateTest::fed_by_one(group, *mask_input);
  ASSERT_NE(mask_link, nullptr);
  bNode *mask_both = mask_link->fromnode;
  ASSERT_EQ(mask_both->type_legacy, int(SH_NODE_MATH));
  EXPECT_EQ(mask_both->custom1, NODE_MATH_MULTIPLY) << "both crop axes are clipped";

  /* Each axis is Compare(floor(separate(axis)), 0): the same `[0, 1)` test the CPU's clipping read
   * applies. The SeparateXYZ is fed by the crop Mapping's output. */
  for (const char *value_name : {"Value", "Value_001"}) {
    bNodeSocket *axis_mul_in = bke::node_find_socket(
        *mask_both, SOCK_IN, UString(StringRef(value_name)));
    ASSERT_NE(axis_mul_in, nullptr);
    const bNodeLink *compare_link = PaintLayersGenerateTest::fed_by_one(group, *axis_mul_in);
    ASSERT_NE(compare_link, nullptr);
    bNode *compare = compare_link->fromnode;
    ASSERT_EQ(compare->type_legacy, int(SH_NODE_MATH));
    EXPECT_EQ(compare->custom1, NODE_MATH_COMPARE);

    bNodeSocket *compare_in = bke::node_find_socket(*compare, SOCK_IN, "Value"_ustr);
    ASSERT_NE(compare_in, nullptr);
    const bNodeLink *floor_link = PaintLayersGenerateTest::fed_by_one(group, *compare_in);
    ASSERT_NE(floor_link, nullptr);
    bNode *floor_node = floor_link->fromnode;
    ASSERT_EQ(floor_node->type_legacy, int(SH_NODE_MATH));
    EXPECT_EQ(floor_node->custom1, NODE_MATH_FLOOR);

    bNodeSocket *floor_in = bke::node_find_socket(*floor_node, SOCK_IN, "Value"_ustr);
    ASSERT_NE(floor_in, nullptr);
    const bNodeLink *separate_link = PaintLayersGenerateTest::fed_by_one(group, *floor_in);
    ASSERT_NE(separate_link, nullptr);
    ASSERT_STREQ(separate_link->fromnode->idname, "ShaderNodeSeparateXYZ");

    bNodeSocket *separate_in = bke::node_find_socket(
        *separate_link->fromnode, SOCK_IN, "Vector"_ustr);
    ASSERT_NE(separate_in, nullptr);
    const bNodeLink *mapping_link = PaintLayersGenerateTest::fed_by_one(group, *separate_in);
    ASSERT_NE(mapping_link, nullptr);
    EXPECT_EQ(mapping_link->fromnode->type_legacy, int(SH_NODE_MAPPING))
        << "the mask reads the crop Mapping, not the raw UV";
  }

  /* The colour is mixed to black by the same factor, so a data channel that reads the map without
   * its alpha (glossiness alpha) does not keep the magenta missing-tile value either. */
  bNodeSocket *color = bke::node_find_socket(*map_node, SOCK_OUT, "Color"_ustr);
  ASSERT_NE(color, nullptr);
  const bNodeLink *color_link = PaintLayersGenerateTest::fed_by_one(group, *color);
  ASSERT_NE(color_link, nullptr);
  /* `color` is an output socket, so the link's consumer is `tonode`. */
  bNode *mix = color_link->tonode;
  ASSERT_EQ(mix->type_legacy, int(SH_NODE_MIX));
  const NodeShaderMix *storage = static_cast<const NodeShaderMix *>(mix->storage);
  ASSERT_NE(storage, nullptr);
  EXPECT_EQ(storage->data_type, SOCK_RGBA);
  bNodeSocket *factor = bke::node_find_socket(*mix, SOCK_IN, "Factor_Float"_ustr);
  ASSERT_NE(factor, nullptr);
  const bNodeLink *factor_link = PaintLayersGenerateTest::fed_by_one(group, *factor);
  ASSERT_NE(factor_link, nullptr);
  EXPECT_EQ(factor_link->fromnode, mask_both) << "colour and alpha share the crop factor";
}

TEST_F(PaintLayersGenerateTest, a_cropped_curve_patch_map_reads_through_a_crop_mapping)
{
  ma->paint_layers_image_size = 1024;
  MaterialPaintLayer *base = add_paint_layer("Base", add_image("BaseMap"));
  ASSERT_NE(base, nullptr);
  Image *patch_map = crop_map_add(*bmain, "CropMap");
  ASSERT_NE(patch_map, nullptr);
  const float rect[4] = {0.25f, 0.25f, 0.75f, 0.75f};
  MaterialPaintLayer *effect = curve_patch_crop_effect_add(*this, *base, *patch_map, rect);
  ASSERT_NE(effect, nullptr);
  float stored[4];
  ASSERT_TRUE(BKE_paint_layers_content_rect_get(*ma, *effect, stored));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  bNodeTree *group = layer_tree_find(*bmain, "Base");
  ASSERT_NE(group, nullptr);
  expect_test_rect_crop_mapping(*group, *patch_map);
}

/** The production shape: the cropped map is a tiled image holding only tile 1001, and the crop
 * Mapping is described exactly as for a plain generated map. */
TEST_F(PaintLayersGenerateTest, a_cropped_tiled_curve_patch_map_reads_through_a_crop_mapping)
{
  ma->paint_layers_image_size = 1024;
  MaterialPaintLayer *base = add_paint_layer("Base", add_image("BaseMap"));
  ASSERT_NE(base, nullptr);
  Image *patch_map = crop_map_add(*bmain, "CropTiledMap", true);
  ASSERT_NE(patch_map, nullptr);
  ASSERT_EQ(patch_map->source, IMA_SRC_TILED) << "the production map shape";
  ASSERT_TRUE(BKE_paint_layers_content_image_is_single_tile(*patch_map));
  const float rect[4] = {0.25f, 0.25f, 0.75f, 0.75f};
  MaterialPaintLayer *effect = curve_patch_crop_effect_add(*this, *base, *patch_map, rect);
  ASSERT_NE(effect, nullptr);
  float stored[4];
  ASSERT_TRUE(BKE_paint_layers_content_rect_get(*ma, *effect, stored));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  bNodeTree *group = layer_tree_find(*bmain, "Base");
  ASSERT_NE(group, nullptr);
  expect_test_rect_crop_mapping(*group, *patch_map);
  /* A tiled map cannot rely on the Clip extension: outside the stored rectangle its UVs address
   * another UDIM tile, and a missing tile samples magenta. The explicit crop mask is what makes
   * that region transparent. */
  expect_test_rect_crop_mask(*group, *patch_map);
}

/** A crop set on a material whose tree already exists must rebuild the tree: the crop Mapping and
 * the outside mask are structure, not values. Clearing it must rebuild them away again. */
TEST_F(PaintLayersGenerateTest, setting_and_clearing_a_crop_rebuilds_an_existing_tree)
{
  ma->paint_layers_image_size = 1024;
  MaterialPaintLayer *base = add_paint_layer("Base", add_image("BaseMap"));
  ASSERT_NE(base, nullptr);
  Image *patch_map = crop_map_add(*bmain, "CropToggledMap", true);
  ASSERT_NE(patch_map, nullptr);
  MaterialPaintLayer *effect = curve_patch_crop_effect_add(*this, *base, *patch_map, nullptr);
  ASSERT_NE(effect, nullptr);

  /* The tree exists before the crop, as it does in the user's session: the crop must not be kept
   * out by the hash gate. */
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  ASSERT_NE(ma->paint_layers_tree, nullptr);
  bNodeTree *group = layer_tree_find(*bmain, "Base");
  ASSERT_NE(group, nullptr);
  EXPECT_EQ(count_type(*group, SH_NODE_MAPPING), 0);
  bNode *map = image_map_node_find(*group, *patch_map);
  ASSERT_NE(map, nullptr);
  bNodeSocket *vector = bke::node_find_socket(*map, SOCK_IN, "Vector"_ustr);
  ASSERT_NE(vector, nullptr);
  EXPECT_EQ(PaintLayersGenerateTest::fed_by_one(*group, *vector), nullptr);

  const float rect[4] = {0.25f, 0.25f, 0.75f, 0.75f};
  BKE_paint_layers_content_rect_set(*ma, *effect, rect);
  BKE_paint_layers_regenerate_tagged(*bmain);

  group = layer_tree_find(*bmain, "Base");
  ASSERT_NE(group, nullptr);
  expect_test_rect_crop_mapping(*group, *patch_map);
  expect_test_rect_crop_mask(*group, *patch_map);

  BKE_paint_layers_content_rect_clear(*ma, *effect);
  BKE_paint_layers_regenerate_tagged(*bmain);

  group = layer_tree_find(*bmain, "Base");
  ASSERT_NE(group, nullptr);
  EXPECT_EQ(count_type(*group, SH_NODE_MAPPING), 0) << "the crop Mapping is gone";
  map = image_map_node_find(*group, *patch_map);
  ASSERT_NE(map, nullptr);
  vector = bke::node_find_socket(*map, SOCK_IN, "Vector"_ustr);
  ASSERT_NE(vector, nullptr);
  EXPECT_EQ(PaintLayersGenerateTest::fed_by_one(*group, *vector), nullptr)
      << "the map reads the raw UV again";
}

TEST_F(PaintLayersGenerateTest, an_uncropped_curve_patch_map_keeps_its_read_and_extension)
{
  ma->paint_layers_image_size = 1024;
  MaterialPaintLayer *base = add_paint_layer("Base", add_image("BaseMap"));
  ASSERT_NE(base, nullptr);
  Image *patch_map = crop_map_add(*bmain, "CropMap");
  ASSERT_NE(patch_map, nullptr);
  MaterialPaintLayer *effect = curve_patch_crop_effect_add(*this, *base, *patch_map, nullptr);
  ASSERT_NE(effect, nullptr);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  bNodeTree *group = layer_tree_find(*bmain, "Base");
  ASSERT_NE(group, nullptr);
  bNode *map = image_map_node_find(*group, *patch_map);
  ASSERT_NE(map, nullptr);
  bNodeSocket *vector = bke::node_find_socket(*map, SOCK_IN, "Vector"_ustr);
  ASSERT_NE(vector, nullptr);
  EXPECT_EQ(fed_by_one(*group, *vector), nullptr) << "no crop Mapping is inserted";
  EXPECT_EQ(count_type(*group, SH_NODE_MAPPING), 0);

  /* The extension is the map node's default, untouched by a crop that does not apply. */
  const NodeTexImage *storage = static_cast<const NodeTexImage *>(map->storage);
  ASSERT_NE(storage, nullptr);
  EXPECT_EQ(storage->extension, SHD_IMAGE_EXTENSION_REPEAT);
}

TEST_F(PaintLayersGenerateTest, a_cropped_curve_patch_row_with_a_uv_transform_effect_is_not_cropped)
{
  ma->paint_layers_image_size = 1024;
  MaterialPaintLayer *base = add_paint_layer("Base", add_image("BaseMap"));
  ASSERT_NE(base, nullptr);
  Image *patch_map = crop_map_add(*bmain, "CropMap");
  ASSERT_NE(patch_map, nullptr);
  const float rect[4] = {0.25f, 0.25f, 0.75f, 0.75f};
  MaterialPaintLayer *effect = curve_patch_crop_effect_add(*this, *base, *patch_map, rect);
  ASSERT_NE(effect, nullptr);

  /* A Curve Patch effect takes no effects through the Add path; hang the step on it directly, the
   * shape the refusal guards against, so the crop is refused before it composes a moved UV. The
   * step is made and configured on the stack row first (that is where the Add path owns it), then
   * moved under the patch. */
  MaterialPaintLayer *mirror = BKE_paint_layers_filter_add(
      *ma, base, MA_PAINT_LAYER_FILTER_MIRROR, "Mirror");
  ASSERT_NE(mirror, nullptr);
  ASSERT_TRUE(BKE_paint_layers_mapping_set_mirror(*ma, mirror, MA_PAINT_LAYER_MAPPING_MIRROR_U));
  mirror->flag |= MA_PAINT_LAYER_ENABLED;
  BLI_remlink(&base->effects, mirror);
  BLI_addtail(&effect->effects, mirror);
  ASSERT_FALSE(BKE_paint_layers_active_uv_transform_effects(*ma, *effect).is_empty());
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  /* Put the step back where the ownership walk frees it. */
  BLI_remlink(&effect->effects, mirror);
  BLI_addtail(&base->effects, mirror);

  bNodeTree *group = layer_tree_find(*bmain, "Base");
  ASSERT_NE(group, nullptr);
  bNode *map = image_map_node_find(*group, *patch_map);
  ASSERT_NE(map, nullptr);
  bNodeSocket *vector = bke::node_find_socket(*map, SOCK_IN, "Vector"_ustr);
  ASSERT_NE(vector, nullptr);
  /* The transform step's own Mapping still reads the map (mapping_apply), but no crop Mapping is
   * stacked on top of it: the crop would have added a second one and set Clip. */
  const bNodeLink *link = fed_by_one(*group, *vector);
  ASSERT_NE(link, nullptr);
  ASSERT_EQ(link->fromnode->type_legacy, int(SH_NODE_MAPPING));
  EXPECT_EQ(count_type(*group, SH_NODE_MAPPING), 1);
  bNodeSocket *location = bke::node_find_socket(*link->fromnode, SOCK_IN, "Location"_ustr);
  ASSERT_NE(location, nullptr);
  const auto *location_value = static_cast<const bNodeSocketValueVector *>(
      location->default_value);
  ASSERT_NE(location_value, nullptr);
  EXPECT_FLOAT_EQ(location_value->value[0], 0.0f) << "not the crop's -0.5";
  const NodeTexImage *storage = static_cast<const NodeTexImage *>(map->storage);
  ASSERT_NE(storage, nullptr);
  EXPECT_EQ(storage->extension, SHD_IMAGE_EXTENSION_REPEAT);
}

TEST_F(PaintLayersGenerateTest, a_curve_patch_row_cannot_project_so_the_crop_guard_has_no_input)
{
  /* The Curve Patch kind supports no projection (#paint_layer_projection_payload_supported), so no
   * public call can put a croppable row into the projected state the guard refuses. Pin that
   * precondition: the crop applies, and asking for a projection is refused. */
  ma->paint_layers_image_size = 1024;
  MaterialPaintLayer *base = add_paint_layer("Base", add_image("BaseMap"));
  ASSERT_NE(base, nullptr);
  Image *patch_map = crop_map_add(*bmain, "CropMap");
  ASSERT_NE(patch_map, nullptr);
  const float rect[4] = {0.25f, 0.25f, 0.75f, 0.75f};
  MaterialPaintLayer *effect = curve_patch_crop_effect_add(*this, *base, *patch_map, rect);
  ASSERT_NE(effect, nullptr);
  EXPECT_FALSE(BKE_paint_layers_projection_supported(*ma, *effect));
  EXPECT_FALSE(BKE_paint_layers_projection_set_space(
      *ma, effect, MA_PAINT_LAYER_MAPPING_SPACE_PLANAR));
  EXPECT_EQ(effect->mapping.space, MA_PAINT_LAYER_MAPPING_SPACE_UV);
  EXPECT_FALSE(BKE_paint_layers_projection_applies(*ma, *effect));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  bNodeTree *group = layer_tree_find(*bmain, "Base");
  ASSERT_NE(group, nullptr);
  bNode *map = image_map_node_find(*group, *patch_map);
  ASSERT_NE(map, nullptr);
  bNodeSocket *vector = bke::node_find_socket(*map, SOCK_IN, "Vector"_ustr);
  ASSERT_NE(vector, nullptr);
  const bNodeLink *crop_link = fed_by_one(*group, *vector);
  ASSERT_NE(crop_link, nullptr);
  EXPECT_EQ(crop_link->fromnode->type_legacy, int(SH_NODE_MAPPING));
}

TEST_F(PaintLayersGenerateTest, a_mask_map_under_a_cropped_owner_stays_uncropped)
{
  ma->paint_layers_image_size = 1024;
  MaterialPaintLayer *base = add_paint_layer("Base", add_image("BaseMap"));
  ASSERT_NE(base, nullptr);
  Image *patch_map = crop_map_add(*bmain, "CropMap");
  ASSERT_NE(patch_map, nullptr);
  const float rect[4] = {0.25f, 0.25f, 0.75f, 0.75f};
  MaterialPaintLayer *effect = curve_patch_crop_effect_add(*this, *base, *patch_map, rect);
  ASSERT_NE(effect, nullptr);

  ASSERT_NE(BKE_paint_layers_mask_add(*ma, base, 1.0f), nullptr);
  MaterialPaintLayer *item = BKE_paint_layers_mask_item_add(
      *ma, base, MA_PAINT_LAYER_SOURCE_CONSTANT, "MaskFill", 1.0f);
  ASSERT_NE(item, nullptr);
  Image *mask_map = add_image("MaskMap");
  ASSERT_NE(mask_map, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, item, PAINT_MATERIAL_CHANNEL_BASE_COLOR, mask_map));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  bNodeTree *group = layer_tree_find(*bmain, "Base");
  ASSERT_NE(group, nullptr);
  /* The patch map is cropped; the mask item has no curve-patch payload and keeps its own read. */
  bNode *patch_map_node = image_map_node_find(*group, *patch_map);
  bNode *mask_map_node = image_map_node_find(*group, *mask_map);
  ASSERT_NE(patch_map_node, nullptr);
  ASSERT_NE(mask_map_node, nullptr);
  bNodeSocket *patch_vector = bke::node_find_socket(*patch_map_node, SOCK_IN, "Vector"_ustr);
  bNodeSocket *mask_vector = bke::node_find_socket(*mask_map_node, SOCK_IN, "Vector"_ustr);
  ASSERT_NE(patch_vector, nullptr);
  ASSERT_NE(mask_vector, nullptr);
  const bNodeLink *patch_link = fed_by_one(*group, *patch_vector);
  ASSERT_NE(patch_link, nullptr);
  EXPECT_EQ(patch_link->fromnode->type_legacy, int(SH_NODE_MAPPING));
  EXPECT_EQ(fed_by_one(*group, *mask_vector), nullptr) << "a mask map is never cropped";
  const NodeTexImage *mask_storage = static_cast<const NodeTexImage *>(mask_map_node->storage);
  ASSERT_NE(mask_storage, nullptr);
  EXPECT_EQ(mask_storage->extension, SHD_IMAGE_EXTENSION_REPEAT);
}

TEST_F(PaintLayersGenerateTest, toggling_the_mapping_changes_the_shape_and_dragging_does_not)
{
  MaterialPaintLayer *fill = mapping_fill_add(*this, "Fill");
  /* The row is made with its mapping on; the unmapped shape is the row with it switched off. */
  ASSERT_TRUE(BKE_paint_layers_mapping_set_enabled(*ma, fill, false));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  bNodeTree *group = layer_tree_find(*bmain, "Fill");
  ASSERT_NE(group, nullptr);
  const paint_layers::PaintLayerFormMap forms = paint_layers::paint_layers_form_map(*ma);
  const Vector<int> wired = {PAINT_MATERIAL_CHANNEL_BASE_COLOR};
  const uint64_t plain = paint_layers::paint_layers_layer_topology_hash(*ma, *fill, wired, forms);

  const float offset[2] = {0.25f, 0.5f};
  ASSERT_TRUE(BKE_paint_layers_mapping_set_offset(*ma, fill, offset));
  ASSERT_TRUE(BKE_paint_layers_mapping_set_enabled(*ma, fill, true));
  const uint64_t mapped = paint_layers::paint_layers_layer_topology_hash(*ma, *fill, wired, forms);
  EXPECT_NE(mapped, plain);

  /* Offset, scale and rotation are inputs: a drag moves no hash and keeps the nodes. */
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  group = layer_tree_find(*bmain, "Fill");
  ASSERT_NE(group, nullptr);
  const int mapping_nodes = count_type(*group, SH_NODE_MAPPING);
  EXPECT_EQ(mapping_nodes, 1);
  const float scale[2] = {2.0f, 3.0f};
  ASSERT_TRUE(BKE_paint_layers_mapping_set_offset(*ma, fill, offset));
  ASSERT_TRUE(BKE_paint_layers_mapping_set_scale_lock(*ma, fill, false));
  ASSERT_TRUE(BKE_paint_layers_mapping_set_scale(*ma, fill, scale));
  ASSERT_TRUE(BKE_paint_layers_mapping_set_rotation(*ma, fill, 0.5f));
  EXPECT_EQ(paint_layers::paint_layers_layer_topology_hash(*ma, *fill, wired, forms), mapped);
  EXPECT_EQ(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0)
      << "a value edit syncs the inputs and leaves the nodes";
  EXPECT_EQ(count_type(*layer_tree_find(*bmain, "Fill"), SH_NODE_MAPPING), mapping_nodes);

  /* The inputs carry the new values. */
  group = layer_tree_find(*bmain, "Fill");
  const bNodeTreeInterfaceSocket *offset_socket = interface_input_find(*group,
                                                                       "Fill Mapping Offset");
  ASSERT_NE(offset_socket, nullptr);
  bNode *instance = group_instance_find(*ma->paint_layers_tree, *group);
  ASSERT_NE(instance, nullptr);
  const bNodeSocket *instance_offset = bke::node_find_socket(
      *instance, SOCK_IN, UString::from_ptr_noinline(offset_socket->identifier));
  ASSERT_NE(instance_offset, nullptr);
  const float *value = static_cast<const bNodeSocketValueVector *>(
                           instance_offset->default_value)->value;
  EXPECT_FLOAT_EQ(value[0], 0.25f);
  EXPECT_FLOAT_EQ(value[1], 0.5f);

  /* Switching it off again takes the nodes and the inputs away. */
  ASSERT_TRUE(BKE_paint_layers_mapping_set_enabled(*ma, fill, false));
  EXPECT_EQ(paint_layers::paint_layers_layer_topology_hash(*ma, *fill, wired, forms), plain);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  group = layer_tree_find(*bmain, "Fill");
  ASSERT_NE(group, nullptr);
  EXPECT_EQ(count_type(*group, SH_NODE_MAPPING), 0);
  EXPECT_FALSE(interface_has_socket(*group, "Fill Mapping Offset", false));
}

TEST_F(PaintLayersGenerateTest, a_channel_blend_is_a_value_inside_the_runtime_tier)
{
  MaterialPaintLayer *row = add_paint_layer("Row", add_image("Row"));
  const paint_layers::PaintLayerFormMap forms = paint_layers::paint_layers_form_map(*ma);
  const Vector<int> wired = {PAINT_MATERIAL_CHANNEL_BASE_COLOR, PAINT_MATERIAL_CHANNEL_ROUGHNESS};
  const uint64_t plain = paint_layers::paint_layers_layer_topology_hash(*ma, *row, wired, forms);

  /* The first edit after idle keeps the static Mix: a single change costs what it always did. */
  ma->paint_layers_flag &= ~(MA_PAINT_LAYERS_REGEN | MA_PAINT_LAYERS_BLEND_SYNC);
  ASSERT_TRUE(BKE_paint_layers_channel_blend_set(
      *ma, *row, PAINT_MATERIAL_CHANNEL_BASE_COLOR, MA_PAINT_LAYER_BLEND_MULTIPLY));
  EXPECT_EQ(paint_layers::paint_layers_layer_topology_hash(*ma, *row, wired, forms), plain);
  EXPECT_EQ(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0);
  EXPECT_NE(ma->paint_layers_flag & MA_PAINT_LAYERS_BLEND_SYNC, 0);

  /* The second edit inside the window is a scrub: the static Mix becomes the shared blend group,
   * so the layer's shape moves once. */
  ma->paint_layers_flag &= ~(MA_PAINT_LAYERS_REGEN | MA_PAINT_LAYERS_BLEND_SYNC);
  ASSERT_TRUE(BKE_paint_layers_channel_blend_set(
      *ma, *row, PAINT_MATERIAL_CHANNEL_BASE_COLOR, MA_PAINT_LAYER_BLEND_ADD));
  const uint64_t dynamic = paint_layers::paint_layers_layer_topology_hash(*ma, *row, wired, forms);
  EXPECT_NE(dynamic, plain);
  EXPECT_NE(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0);

  /* Inside the tier the mode is the group's Mode value: the shape does not move and only the sync
   * is asked for. */
  ma->paint_layers_flag &= ~(MA_PAINT_LAYERS_REGEN | MA_PAINT_LAYERS_BLEND_SYNC);
  ASSERT_TRUE(BKE_paint_layers_channel_blend_set(
      *ma, *row, PAINT_MATERIAL_CHANNEL_BASE_COLOR, MA_PAINT_LAYER_BLEND_MULTIPLY));
  EXPECT_EQ(paint_layers::paint_layers_layer_topology_hash(*ma, *row, wired, forms), dynamic);
  EXPECT_EQ(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0);
  EXPECT_NE(ma->paint_layers_flag & MA_PAINT_LAYERS_BLEND_SYNC, 0);

  /* Replace still swaps the Normal node for a Mix: that is structure. */
  ma->paint_layers_flag &= ~(MA_PAINT_LAYERS_REGEN | MA_PAINT_LAYERS_BLEND_SYNC);
  ASSERT_TRUE(BKE_paint_layers_channel_blend_set(
      *ma, *row, PAINT_MATERIAL_CHANNEL_NORMAL, MA_PAINT_LAYER_BLEND_NORMAL_REPLACE));
  EXPECT_NE(paint_layers::paint_layers_layer_topology_hash(*ma, *row, wired, forms), dynamic);
  EXPECT_NE(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0);
}

TEST_F(PaintLayersGenerateTest, a_channel_blend_edit_keeps_the_row_group_inside_the_tier)
{
  MaterialPaintLayer *row = add_paint_layer("Row", add_image("Row"));

  /* The second edit enters the runtime tier and rebuilds the row once, with the shared group. */
  ASSERT_TRUE(BKE_paint_layers_channel_blend_set(
      *ma, *row, PAINT_MATERIAL_CHANNEL_BASE_COLOR, MA_PAINT_LAYER_BLEND_SUBTRACT));
  ASSERT_TRUE(BKE_paint_layers_channel_blend_set(
      *ma, *row, PAINT_MATERIAL_CHANNEL_BASE_COLOR, MA_PAINT_LAYER_BLEND_MULTIPLY));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  bNodeTree *group = layer_tree_find(*bmain, "Row");
  ASSERT_NE(group, nullptr);
  bNode *blend = nullptr;
  for (bNode &node : group->nodes) {
    if (paint_layers::prop_string_get(node.system_properties, paint_layers::BLEND_NODE_KEY_PROP)) {
      blend = &node;
      break;
    }
  }
  ASSERT_NE(blend, nullptr);
  ASSERT_TRUE(BKE_paint_material_is_blend_group(*blend));

  /* A second mode inside the tier only asks for the sync: the group is not rebuilt and its Mode
   * input takes the new code. */
  ma->paint_layers_flag &= ~(MA_PAINT_LAYERS_REGEN | MA_PAINT_LAYERS_BLEND_SYNC);
  ASSERT_TRUE(BKE_paint_layers_channel_blend_set(
      *ma, *row, PAINT_MATERIAL_CHANNEL_BASE_COLOR, MA_PAINT_LAYER_BLEND_ADD));
  EXPECT_EQ(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0);
  EXPECT_NE(ma->paint_layers_flag & MA_PAINT_LAYERS_BLEND_SYNC, 0);
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  EXPECT_EQ(layer_tree_find(*bmain, "Row"), group);
  const bNodeSocket *mode = bke::node_find_socket(
      *blend, SOCK_IN, UString::from_ptr_noinline(BLEND_GROUP_ID_MODE));
  ASSERT_NE(mode, nullptr);
  ASSERT_EQ(mode->type, SOCK_INT);
  ASSERT_NE(mode->default_value, nullptr);
  EXPECT_EQ(static_cast<const bNodeSocketValueInt *>(mode->default_value)->value, MA_RAMP_ADD);
}

TEST_F(PaintLayersGenerateTest, a_mapped_correction_and_mask_item_build_their_own_mapping)
{
  MaterialPaintLayer *row = add_paint_layer("Row", add_image("Row"));
  MaterialPaintLayer *correction = BKE_paint_layers_correction_add(
      *ma, row, "Corr", MA_PAINT_LAYER_SOURCE_CONSTANT);
  ASSERT_NE(correction, nullptr);
  add_channel(*correction, PAINT_MATERIAL_CHANNEL_BASE_COLOR, add_image("CorrMap"));
  ASSERT_NE(BKE_paint_layers_mask_add(*ma, row, 1.0f), nullptr);
  MaterialPaintLayer *item = BKE_paint_layers_mask_item_add(
      *ma, row, MA_PAINT_LAYER_SOURCE_CONSTANT, "Item", 1.0f);
  ASSERT_NE(item, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, item, PAINT_MATERIAL_CHANNEL_BASE_COLOR, add_image("ItemMap")));
  ASSERT_TRUE(BKE_paint_layers_mapping_set_enabled(*ma, correction, true));
  ASSERT_TRUE(BKE_paint_layers_mapping_set_enabled(*ma, item, true));
  const float offset[2] = {0.25f, 0.0f};
  ASSERT_TRUE(BKE_paint_layers_mapping_set_offset(*ma, correction, offset));
  ASSERT_TRUE(BKE_paint_layers_mapping_set_offset(*ma, item, offset));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  bNodeTree *group = layer_tree_find(*bmain, "Row");
  ASSERT_NE(group, nullptr);
  /* Two rows map, so two Mapping nodes; they read the group's one coordinate source. */
  EXPECT_EQ(count_type(*group, SH_NODE_MAPPING), 2);
  EXPECT_EQ(count_type(*group, SH_NODE_TEX_COORD), 1);
  EXPECT_EQ(count_type(*group, SH_NODE_TEX_IMAGE), 3);
  int mapped = 0;
  for (const int source : image_vector_sources(*group)) {
    mapped += source == SH_NODE_MAPPING ? 1 : 0;
  }
  EXPECT_EQ(mapped, 2) << "the row's own Paint map keeps the implicit UV";
}

/** The Math nodes of \a operation in \a tree. */
static int math_node_count(const bNodeTree &tree, const int operation)
{
  int count = 0;
  for (const bNode &node : tree.nodes) {
    if (node.type_legacy == SH_NODE_MATH && node.custom1 == operation) {
      count++;
    }
  }
  return count;
}

TEST_F(PaintLayersGenerateTest, a_clipping_wrap_builds_one_factor_per_clipped_axis_and_repeat_none)
{
  MaterialPaintLayer *fill = mapping_fill_add(*this, "Fill");
  /* A second map in another channel shares the row's one factor. */
  add_channel(*fill, PAINT_MATERIAL_CHANNEL_ROUGHNESS, add_image("FillRough"));
  const float offset[2] = {0.25f, 0.0f};
  ASSERT_TRUE(BKE_paint_layers_mapping_set_offset(*ma, fill, offset));

  struct WrapCase {
    int16_t wrap;
    int axes;
  };
  const WrapCase cases[] = {{MA_PAINT_LAYER_MAPPING_WRAP_REPEAT, 0},
                            {MA_PAINT_LAYER_MAPPING_WRAP_REPEAT_X, 1},
                            {MA_PAINT_LAYER_MAPPING_WRAP_REPEAT_Y, 1},
                            {MA_PAINT_LAYER_MAPPING_WRAP_CLIP, 2}};
  for (const WrapCase &test : cases) {
    SCOPED_TRACE(::testing::Message() << "wrap=" << test.wrap);
    ASSERT_TRUE(BKE_paint_layers_mapping_set_wrap(*ma, fill, test.wrap));
    ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
    bNodeTree *group = layer_tree_find(*bmain, "Fill");
    ASSERT_NE(group, nullptr);
    /* A floor and a compare per clipped axis; a Mapping and its maps exist either way. */
    EXPECT_EQ(math_node_count(*group, NODE_MATH_FLOOR), test.axes);
    EXPECT_EQ(math_node_count(*group, NODE_MATH_COMPARE), test.axes);
    EXPECT_EQ(count_type(*group, SH_NODE_MAPPING), 1);
    EXPECT_EQ(count_type(*group, SH_NODE_TEX_IMAGE), 2);
  }
}

TEST_F(PaintLayersGenerateTest, the_wrap_is_topology_only_while_the_mapping_remaps)
{
  MaterialPaintLayer *fill = mapping_fill_add(*this, "Fill");
  const paint_layers::PaintLayerFormMap forms = paint_layers::paint_layers_form_map(*ma);
  const Vector<int> wired = {PAINT_MATERIAL_CHANNEL_BASE_COLOR};
  const auto row_hash = [&]() {
    return paint_layers::paint_layers_layer_topology_hash(*ma, *fill, wired, forms);
  };

  /* A wrap on a row whose mapping is switched off builds nothing: the hash is the one of Repeat. */
  ASSERT_TRUE(BKE_paint_layers_mapping_set_enabled(*ma, fill, false));
  const uint64_t plain = row_hash();
  ASSERT_TRUE(BKE_paint_layers_mapping_set_wrap(*ma, fill, MA_PAINT_LAYER_MAPPING_WRAP_CLIP));
  EXPECT_EQ(row_hash(), plain);

  ASSERT_TRUE(BKE_paint_layers_mapping_set_enabled(*ma, fill, true));
  const uint64_t clipped = row_hash();
  ASSERT_TRUE(BKE_paint_layers_mapping_set_wrap(*ma, fill, MA_PAINT_LAYER_MAPPING_WRAP_REPEAT));
  const uint64_t repeated = row_hash();
  EXPECT_NE(clipped, repeated);
  ASSERT_TRUE(BKE_paint_layers_mapping_set_wrap(*ma, fill, MA_PAINT_LAYER_MAPPING_WRAP_REPEAT_X));
  const uint64_t repeat_x = row_hash();
  EXPECT_NE(repeat_x, clipped);
  EXPECT_NE(repeat_x, repeated);
}

TEST_F(PaintLayersGenerateTest, a_fill_row_hash_ignores_a_refused_mirror)
{
  MaterialPaintLayer *fill = mapping_fill_add(*this, "Fill");
  const paint_layers::PaintLayerFormMap forms = paint_layers::paint_layers_form_map(*ma);
  const Vector<int> wired = {PAINT_MATERIAL_CHANNEL_BASE_COLOR};
  const auto row_hash = [&]() {
    return paint_layers::paint_layers_layer_topology_hash(*ma, *fill, wired, forms);
  };

  const uint64_t unfolded = row_hash();
  EXPECT_FALSE(BKE_paint_layers_mapping_set_mirror(*ma, fill, MA_PAINT_LAYER_MAPPING_MIRROR_U));
  EXPECT_EQ(row_hash(), unfolded) << "only a Mirror effect folds, so the row shape is unchanged";
}

TEST_F(PaintLayersGenerateTest, a_clipped_correction_and_mask_item_each_get_their_own_factor)
{
  MaterialPaintLayer *row = add_paint_layer("Row", add_image("Row"));
  MaterialPaintLayer *correction = BKE_paint_layers_correction_add(
      *ma, row, "Corr", MA_PAINT_LAYER_SOURCE_CONSTANT);
  ASSERT_NE(correction, nullptr);
  add_channel(*correction, PAINT_MATERIAL_CHANNEL_BASE_COLOR, add_image("CorrMap"));
  ASSERT_NE(BKE_paint_layers_mask_add(*ma, row, 1.0f), nullptr);
  MaterialPaintLayer *item = BKE_paint_layers_mask_item_add(
      *ma, row, MA_PAINT_LAYER_SOURCE_CONSTANT, "Item", 1.0f);
  ASSERT_NE(item, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, item, PAINT_MATERIAL_CHANNEL_BASE_COLOR, add_image("ItemMap")));
  for (MaterialPaintLayer *mapped : {correction, item}) {
    ASSERT_TRUE(BKE_paint_layers_mapping_set_enabled(*ma, mapped, true));
    ASSERT_TRUE(BKE_paint_layers_mapping_set_wrap(*ma, mapped, MA_PAINT_LAYER_MAPPING_WRAP_CLIP));
  }
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  bNodeTree *group = layer_tree_find(*bmain, "Row");
  ASSERT_NE(group, nullptr);
  /* Each mapped row owns a Mapping and a factor of two axes. */
  EXPECT_EQ(count_type(*group, SH_NODE_MAPPING), 2);
  EXPECT_EQ(math_node_count(*group, NODE_MATH_FLOOR), 4);
  EXPECT_EQ(math_node_count(*group, NODE_MATH_COMPARE), 4);
}

TEST_F(PaintLayersGenerateTest, gradient_space_feeds_the_matching_coordinate_output)
{
  MaterialPaintLayer *gradient = BKE_paint_layers_gradient_add(
      *ma, nullptr, nullptr, PaintLayerPlace::Above);
  ASSERT_NE(gradient, nullptr);
  const Vector<int> wired = {PAINT_MATERIAL_CHANNEL_BASE_COLOR};
  const paint_layers::PaintLayerFormMap forms = paint_layers::paint_layers_form_map(*ma);

  struct SpaceCase {
    eMaterialPaintLayerGradientSpace space;
    const char *output;
  };
  const SpaceCase cases[] = {
      {MA_PAINT_LAYER_GRADIENT_SPACE_UV, "UV"},
      {MA_PAINT_LAYER_GRADIENT_SPACE_OBJECT, "Object"},
      {MA_PAINT_LAYER_GRADIENT_SPACE_GENERATED, "Generated"},
  };
  uint64_t hashes[ARRAY_SIZE(cases)];
  for (const int i : IndexRange(ARRAY_SIZE(cases))) {
    ASSERT_TRUE(BKE_paint_layers_gradient_set_space(*ma, *gradient, cases[i].space));
    ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
    bNodeTree *group = layer_tree_find(*bmain, gradient->name);
    ASSERT_NE(group, nullptr);
    group->ensure_topology_cache();

    bNode *factor = nullptr;
    for (bNode &node : group->nodes) {
      if (node.is_group() && node.id != nullptr && BKE_paint_material_is_gradient_group(node)) {
        factor = &node;
        break;
      }
    }
    ASSERT_NE(factor, nullptr);
    bNodeSocket *coordinate = bke::node_find_socket(
        *factor, SOCK_IN, UString::from_ptr_noinline(GRADIENT_GROUP_ID_COORDINATE));
    ASSERT_NE(coordinate, nullptr);
    ASSERT_EQ(coordinate->directly_linked_links().size(), 1);
    const bNodeLink &link = *coordinate->directly_linked_links()[0];
    EXPECT_EQ(link.fromnode->type_legacy, SH_NODE_TEX_COORD);
    EXPECT_STREQ(link.fromsock->identifier, cases[i].output);

    hashes[i] = paint_layers::paint_layers_layer_topology_hash(*ma, *gradient, wired, forms);
  }
  /* The coordinate source is structure: every space is a different topology. */
  EXPECT_NE(hashes[0], hashes[1]);
  EXPECT_NE(hashes[0], hashes[2]);
  EXPECT_NE(hashes[1], hashes[2]);
}

/** \} */
/* -------------------------------------------------------------------- */
/** \name Projection
 * \{ */

TEST_F(PaintLayersGenerateTest, planar_projection_feeds_the_map_through_its_frame)
{
  MaterialPaintLayer *fill = mapping_fill_add(*this, "Fill");
  ASSERT_TRUE(BKE_paint_layers_projection_set_space(
      *ma, fill, MA_PAINT_LAYER_MAPPING_SPACE_PLANAR));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  bNodeTree *group = layer_tree_find(*bmain, "Fill");
  ASSERT_NE(group, nullptr);
  EXPECT_EQ(count_type(*group, SH_NODE_TEX_IMAGE), 1);
  EXPECT_EQ(count_type(*group, SH_NODE_TEX_COORD), 1);
  EXPECT_GE(count_type(*group, SH_NODE_VECTOR_ROTATE), 2)
      << "one rotates the position, one the facing normal";
  EXPECT_EQ(count_type(*group, SH_NODE_MAPPING), 0) << "the 2D UV adjust is off";
  const Vector<int> sources = image_vector_sources(*group);
  ASSERT_EQ(sources.size(), 1);
  EXPECT_EQ(sources[0], SH_NODE_COMBXYZ) << "the map reads the projection UV";
  EXPECT_TRUE(interface_has_socket(*group, "Fill Projection Center", false));
  EXPECT_TRUE(interface_has_socket(*group, "Fill Projection Size", false));
  EXPECT_TRUE(interface_has_socket(*group, "Fill Projection Rotation", false));
  EXPECT_TRUE(interface_has_socket(*group, "Fill Projection Blend", false));
  EXPECT_TRUE(interface_has_socket(*group, "Fill Projection Clip", false));
  EXPECT_TRUE(interface_has_socket(*group, "Fill Projection Depth", false));
  EXPECT_TRUE(interface_has_socket(*group, "Fill Projection Facing", false));
  EXPECT_TRUE(interface_has_socket(*group, "Fill Projection Facing Direction", false));
  EXPECT_TRUE(interface_has_socket(*group, "Fill Projection Aspect", false));
}

TEST_F(PaintLayersGenerateTest, mask_item_projection_is_topology_and_its_frame_is_values)
{
  MaterialPaintLayer *fill = mapping_fill_add(*this, "Fill");
  ASSERT_NE(BKE_paint_layers_mask_add(*ma, fill, 0.5f), nullptr);
  MaterialPaintLayer *item = BKE_paint_layers_mask_item_add(
      *ma, fill, MA_PAINT_LAYER_SOURCE_CONSTANT, "Proj", 1.0f);
  ASSERT_NE(item, nullptr);
  /* The user's flow: a Fill mask correction takes the map the user assigns, then projects. */
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(
      *ma, item, PAINT_MATERIAL_CHANNEL_BASE_COLOR, add_image("MaskFill")));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  const paint_layers::PaintLayerFormMap forms = paint_layers::paint_layers_form_map(*ma);
  const Vector<int> wired = {PAINT_MATERIAL_CHANNEL_BASE_COLOR};
  const uint64_t plain = paint_layers::paint_layers_layer_topology_hash(*ma, *fill, wired, forms);

  /* Switching the correction's projection is topology: the hash must move, or the regen keeps the
   * group built without the projection nodes and the correction's map reads the raw UV however the
   * frame sits. */
  ASSERT_TRUE(BKE_paint_layers_projection_set_space(
      *ma, item, MA_PAINT_LAYER_MAPPING_SPACE_PLANAR));
  const uint64_t projected = paint_layers::paint_layers_layer_topology_hash(
      *ma, *fill, wired, forms);
  EXPECT_NE(projected, plain);

  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));
  bNodeTree *group = layer_tree_find(*bmain, "Fill");
  ASSERT_NE(group, nullptr);
  EXPECT_TRUE(interface_has_socket(*group, "Fill Proj Projection Center", false));
  EXPECT_TRUE(interface_has_socket(*group, "Fill Proj Projection Size", false));
  EXPECT_TRUE(interface_has_socket(*group, "Fill Proj Projection Rotation", false));

  /* The frame values are inputs: moving the frame moves no hash and leaves the nodes. */
  const float center[3] = {0.25f, 0.5f, 1.0f};
  ASSERT_TRUE(BKE_paint_layers_projection_set_center(*ma, item, center));
  EXPECT_EQ(paint_layers::paint_layers_layer_topology_hash(*ma, *fill, wired, forms), projected);
  EXPECT_EQ(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0)
      << "a value edit syncs the inputs and leaves the nodes";
}

TEST_F(PaintLayersGenerateTest, box_projection_samples_three_faces_and_blends_them)
{
  MaterialPaintLayer *fill = mapping_fill_add(*this, "Fill");
  ASSERT_TRUE(BKE_paint_layers_projection_set_space(
      *ma, fill, MA_PAINT_LAYER_MAPPING_SPACE_BOX));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  bNodeTree *group = layer_tree_find(*bmain, "Fill");
  ASSERT_NE(group, nullptr);
  EXPECT_EQ(count_type(*group, SH_NODE_TEX_IMAGE), 3) << "one map copy per face";
  EXPECT_EQ(count_type(*group, SH_NODE_MAPPING), 0);
  EXPECT_GE(count_type(*group, SH_NODE_SEPXYZ), 1);
  EXPECT_GE(count_type(*group, SH_NODE_MIX), 2) << "Y over Z, then X over that";
  EXPECT_GE(count_type(*group, SH_NODE_MATH), 10) << "weights, clip factor and UV math";
}

TEST_F(PaintLayersGenerateTest, every_projection_mode_samples_as_its_table_row_says)
{
  /* The map reads per point come from the mode table, so a new mode is covered by adding its row. */
  MaterialPaintLayer *fill = mapping_fill_add(*this, "Fill");
  for (int space = MA_PAINT_LAYER_MAPPING_SPACE_UV + 1; space < MA_PAINT_LAYER_MAPPING_SPACE_NUM;
       space++)
  {
    ASSERT_TRUE(BKE_paint_layers_projection_set_space(*ma, fill, int16_t(space)))
        << "space " << space;
    ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma)) << "space " << space;
    bNodeTree *group = layer_tree_find(*bmain, "Fill");
    ASSERT_NE(group, nullptr) << "space " << space;
    EXPECT_EQ(count_type(*group, SH_NODE_TEX_IMAGE),
              BKE_paint_layers_projection_mode_info(int16_t(space)).samples_num)
        << "space " << space;
  }
}

TEST_F(PaintLayersGenerateTest, projection_mode_is_structure_and_the_frame_is_a_value)
{
  MaterialPaintLayer *fill = mapping_fill_add(*this, "Fill");
  const paint_layers::PaintLayerFormMap forms = paint_layers::paint_layers_form_map(*ma);
  const Vector<int> wired = {PAINT_MATERIAL_CHANNEL_BASE_COLOR};
  const uint64_t uv_hash = paint_layers::paint_layers_layer_topology_hash(*ma, *fill, wired, forms);

  ASSERT_TRUE(BKE_paint_layers_projection_set_space(
      *ma, fill, MA_PAINT_LAYER_MAPPING_SPACE_TRIPLANAR));
  const uint64_t projected_hash = paint_layers::paint_layers_layer_topology_hash(
      *ma, *fill, wired, forms);
  EXPECT_NE(projected_hash, uv_hash);

  ma->paint_layers_flag &= ~MA_PAINT_LAYERS_REGEN;
  const float center[3] = {1.0f, 2.0f, 3.0f};
  const float size[3] = {2.0f, 2.0f, 2.0f};
  const float rotation[3] = {0.1f, 0.2f, 0.3f};
  ASSERT_TRUE(BKE_paint_layers_projection_set_values_euler(*ma, fill, center, size, rotation));
  EXPECT_EQ(ma->paint_layers_flag & MA_PAINT_LAYERS_REGEN, 0)
      << "a frame drag syncs inputs and keeps the nodes";
  EXPECT_EQ(paint_layers::paint_layers_layer_topology_hash(*ma, *fill, wired, forms),
            projected_hash);

  /* The blend, the orientation and the roll are inputs as well; only the layout is structure. */
  const float side_normal[3] = {1.0f, 0.0f, 0.0f};
  ASSERT_TRUE(BKE_paint_layers_projection_set_blend(*ma, fill, 0.7f));
  ASSERT_TRUE(BKE_paint_layers_projection_set_orientation(*ma, fill, side_normal, 0.4f));
  ASSERT_TRUE(BKE_paint_layers_projection_set_roll(*ma, fill, -1.0f));
  EXPECT_EQ(paint_layers::paint_layers_layer_topology_hash(*ma, *fill, wired, forms),
            projected_hash);

  ASSERT_TRUE(BKE_paint_layers_projection_set_axis(
      *ma, fill, MA_PAINT_LAYER_PROJECTION_AXIS_X));
  EXPECT_NE(paint_layers::paint_layers_layer_topology_hash(*ma, *fill, wired, forms),
            projected_hash);

  /* The controller is topology too: the generated Texture Coordinate node names the object. */
  Object *controller = BKE_object_add_only_object(bmain, OB_EMPTY, "ProjectionTopologyController");
  ASSERT_NE(controller, nullptr);
  ASSERT_TRUE(BKE_paint_layers_projection_set_object(*ma, fill, controller));
  EXPECT_NE(paint_layers::paint_layers_layer_topology_hash(*ma, *fill, wired, forms),
            projected_hash);
}

TEST_F(PaintLayersGenerateTest, projection_size_from_controller_is_a_value_input)
{
  MaterialPaintLayer *fill = mapping_fill_add(*this, "Fill");
  ASSERT_TRUE(BKE_paint_layers_projection_set_space(
      *ma, fill, MA_PAINT_LAYER_MAPPING_SPACE_PLANAR));
  const float center[3] = {0.0f, 0.0f, 0.0f};
  const float size[3] = {2.0f, 3.0f, 4.0f};
  const float rotation[3] = {0.0f, 0.0f, 0.0f};
  ASSERT_TRUE(BKE_paint_layers_projection_set_values_euler(*ma, fill, center, size, rotation));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  const paint_layers::PaintLayerFormMap forms = paint_layers::paint_layers_form_map(*ma);
  const Vector<int> wired = {PAINT_MATERIAL_CHANNEL_BASE_COLOR};
  const uint64_t hash = paint_layers::paint_layers_layer_topology_hash(*ma, *fill, wired, forms);

  ASSERT_TRUE(BKE_paint_layers_projection_set_size_from_controller(*ma, fill, true));
  EXPECT_EQ(paint_layers::paint_layers_layer_topology_hash(*ma, *fill, wired, forms), hash)
      << "the option only changes the size input's value";
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  bNodeTree *group = layer_tree_find(*bmain, "Fill");
  ASSERT_NE(group, nullptr);
  bNode *instance = group_instance_find(*ma->paint_layers_tree, *group);
  ASSERT_NE(instance, nullptr);
  const bNodeTreeInterfaceSocket *size_iface = interface_input_find(*group,
                                                                    "Fill Projection Size");
  ASSERT_NE(size_iface, nullptr);
  bNodeSocket *size_socket = bke::node_find_socket(
      *instance, SOCK_IN, UString::from_ptr_noinline(size_iface->identifier));
  ASSERT_NE(size_socket, nullptr);
  const float *value = static_cast<bNodeSocketValueVector *>(size_socket->default_value)->value;
  EXPECT_FLOAT_EQ(value[0], 1.0f);
  EXPECT_FLOAT_EQ(value[1], 1.0f);
  EXPECT_FLOAT_EQ(value[2], 1.0f);
}

TEST_F(PaintLayersGenerateTest, projection_facing_reads_the_world_normal_in_both_branches)
{
  MaterialPaintLayer *fill = mapping_fill_add(*this, "Fill");
  ASSERT_TRUE(BKE_paint_layers_projection_set_space(
      *ma, fill, MA_PAINT_LAYER_MAPPING_SPACE_PLANAR));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  bNodeTree *group = layer_tree_find(*bmain, "Fill");
  ASSERT_NE(group, nullptr);
  /* The world normal comes from Geometry: the Texture Coordinate "Normal" output is in the
   * shaded object's space and would turn with the object twice. Without a controller the chain
   * then brings it into the frame's space live, so it is not broken by a missing link. */
  EXPECT_EQ(count_type(*group, SH_NODE_NEW_GEOMETRY), 1);
  EXPECT_EQ(count_type(*group, SH_NODE_VECT_TRANSFORM), 1)
      << "no controller: the normal is brought into object space by a live node";

  Object *controller = BKE_object_add_only_object(bmain, OB_EMPTY, "FacingController");
  ASSERT_NE(controller, nullptr);
  ASSERT_TRUE(BKE_paint_layers_projection_set_object(*ma, fill, controller));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  group = layer_tree_find(*bmain, "Fill");
  ASSERT_NE(group, nullptr);
  /* A controller names one object, whose whole rotation a live chain cannot name: the value sync
   * bakes the world-space direction the world normal reads against instead. */
  EXPECT_EQ(count_type(*group, SH_NODE_NEW_GEOMETRY), 1);
  EXPECT_EQ(count_type(*group, SH_NODE_VECT_TRANSFORM), 0);
}

TEST_F(PaintLayersGenerateTest, projection_value_sync_orientation)
{
  /* After a non-trivial orientation, the Rotation instance socket (written by value-sync) must
   * equal frame_euler(normal, roll). This verifies the graph path only; the CPU composite path
   * uses the same helper by construction (paint_layers_composite.cc calls frame_euler directly),
   * but is not covered by a separate runtime test here. */
  MaterialPaintLayer *fill = mapping_fill_add(*this, "Fill");
  ASSERT_TRUE(BKE_paint_layers_projection_set_space(
      *ma, fill, MA_PAINT_LAYER_MAPPING_SPACE_PLANAR));
  const float center[3] = {0.0f, 0.0f, 0.0f};
  const float size[3] = {1.0f, 1.0f, 1.0f};
  const float normal[3] = {1.0f, 0.0f, 0.0f};
  const float roll = 0.7f;
  ASSERT_TRUE(BKE_paint_layers_projection_set_values(*ma, fill, center, size, normal, roll));
  ASSERT_TRUE(BKE_paint_layers_regenerate(*bmain, *ma));

  bNodeTree *group = layer_tree_find(*bmain, "Fill");
  ASSERT_NE(group, nullptr);
  bNode *instance = group_instance_find(*ma->paint_layers_tree, *group);
  ASSERT_NE(instance, nullptr);
  const bNodeTreeInterfaceSocket *rot_iface = interface_input_find(*group,
                                                                   "Fill Projection Rotation");
  ASSERT_NE(rot_iface, nullptr);
  bNodeSocket *rot_socket = bke::node_find_socket(
      *instance, SOCK_IN, UString::from_ptr_noinline(rot_iface->identifier));
  ASSERT_NE(rot_socket, nullptr);
  const float *socket_value = static_cast<bNodeSocketValueVector *>(rot_socket->default_value)->value;

  float expected_euler[3];
  BKE_paint_layers_projection_frame_euler(normal, roll, expected_euler);
  for (const int i : IndexRange(3)) {
    EXPECT_NEAR(socket_value[i], expected_euler[i], 1e-5f)
        << "value-sync rotation axis " << i;
  }
}

TEST_F(PaintLayersGenerateTest, atlas_row_builds_one_image_branch_per_region)
{
  MaterialPaintLayer *row = make_atlas_region_row();
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(build_material_tree(*ma));
  bNodeTree *group = layer_tree_find(*bmain, "AtlasBase");
  ASSERT_NE(group, nullptr);

  Vector<bNode *> images = row_image_nodes(*row);
  EXPECT_EQ(images.size(), 2);
  for (bNode *image : images) {
    ASSERT_NE(image, nullptr);
    EXPECT_EQ(static_cast<NodeTexImage *>(image->storage)->extension, SHD_IMAGE_EXTENSION_CLIP);
    bNode *mapping = linked_node(*group, *image, "Vector");
    ASSERT_NE(mapping, nullptr);
    EXPECT_EQ(mapping->type_legacy, int(SH_NODE_MAPPING));
  }
  EXPECT_EQ(count_mapping_nodes(*row), 4); /* storage + mask per region */

  const uint64_t before = material_topology_hash(*ma);
  row->curve_patch->content_storage_rect[1][0] += 0.01f;
  BKE_paint_layers_tag_edited(*ma);
  EXPECT_NE(material_topology_hash(*ma), before);
}

TEST_F(PaintLayersGenerateTest, single_row_builds_no_atlas_branches)
{
  /* The stage-A crop: exactly one image node and one Mapping/mask pair. */
  MaterialPaintLayer *row = make_single_crop_row();
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(build_material_tree(*ma));
  EXPECT_EQ(row_image_nodes(*row).size(), 1);
  EXPECT_EQ(count_mapping_nodes(*row), 1);
}

/** \} */

}  // namespace blender::bke::tests
