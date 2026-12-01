/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * Helpers shared by the paint-layer generator's translation units: ID property access, socket
 * lookup, which channels a description wires, and the routing of the generated group into the
 * material's Principled BSDF.
 */

#include "paint_layers_generate_intern.hh"

#include <algorithm>
#include <array>
#include <cstring>

#include "BLI_index_range.hh"
#include "BLI_listbase.h"
#include "BLI_math_base.h"
#include "BLI_math_vector.h"
#include "BLI_set.hh"
#include "BLI_string.h"
#include "BLI_ustring.hh"
#include "BLI_utildefines.h"
#include "BLI_uuid.h"
#include "BLI_vector.hh"

#include "BKE_idprop.hh"
#include "BKE_lib_id.hh"
#include "BKE_library.hh"
#include "BKE_main.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BKE_node_tree_interface.hh"
#include "BKE_node_tree_update.hh"
#include "BKE_paint.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_frozen.hh"
#include "BKE_paint_material_composite.hh"
#include "BKE_paint_material_resolve.hh"

#include "paint_layers_intern.hh"

#include "DNA_ID.h"
#include "DNA_image_types.h"
#include "DNA_material_types.h"
#include "DNA_node_tree_interface_types.h"
#include "DNA_node_types.h"
#include "DNA_scene_types.h"
#include "DNA_uuid_types.h"

namespace blender::bke::paint_layers {

/* -------------------------------------------------------------------- */
/** \name ID property access
 * \{ */

IDProperty *properties_ensure(IDProperty *&properties)
{
  if (properties == nullptr) {
    IDPropertyTemplate val = {0};
    properties = IDP_New(IDP_GROUP, &val, "RNA");
  }
  return properties;
}

void prop_string_set(IDProperty *&properties, const char *key, const char *value)
{
  IDProperty *group = properties_ensure(properties);
  IDProperty *prop = IDP_GetPropertyTypeFromGroup(group, key, IDP_STRING);
  if (prop != nullptr) {
    IDP_AssignString(prop, value);
    return;
  }
  IDP_AddToGroup(group, IDP_NewString(value, key));
}

void prop_int_set(IDProperty *&properties, const char *key, const int value)
{
  IDProperty *group = properties_ensure(properties);
  IDProperty *prop = IDP_GetPropertyTypeFromGroup(group, key, IDP_INT);
  if (prop != nullptr) {
    IDP_int_set(prop, value);
    return;
  }
  IDP_AddToGroup(group, IDP_NewInt(value, key));
}

const char *prop_string_get(const IDProperty *properties, const char *key)
{
  if (properties == nullptr) {
    return nullptr;
  }
  const IDProperty *prop = IDP_GetPropertyTypeFromGroup(properties, key, IDP_STRING);
  return (prop != nullptr) ? IDP_string_get(prop) : nullptr;
}

int prop_int_get(const IDProperty *properties, const char *key, const int fallback)
{
  if (properties == nullptr) {
    return fallback;
  }
  const IDProperty *prop = IDP_GetPropertyTypeFromGroup(properties, key, IDP_INT);
  return (prop != nullptr) ? IDP_int_get(prop) : fallback;
}

void uid_prop_set(IDProperty *&properties, const char *key, const bUUID &uid)
{
  char formatted[UUID_STRING_SIZE];
  BLI_uuid_format(formatted, uid);
  prop_string_set(properties, key, formatted);
}

bool uid_prop_get(const IDProperty *properties, const char *key, bUUID &r_uid)
{
  const char *formatted = prop_string_get(properties, key);
  if (formatted == nullptr) {
    return false;
  }
  return BLI_uuid_parse_string(&r_uid, formatted);
}

bool source_group_row_get(const bNodeTree &tree, bUUID &r_marker)
{
  return uid_prop_get(tree.id.properties, TREE_SOURCE_ROW_PROP, r_marker);
}

void source_group_row_set(bNodeTree &tree, const bUUID &marker)
{
  uid_prop_set(tree.id.properties, TREE_SOURCE_ROW_PROP, marker);
}

bUUID tree_owner_uid_get(const bNodeTree &tree)
{
  bUUID uid = BLI_uuid_nil();
  uid_prop_get(tree.id.properties, TREE_OWNER_PROP, uid);
  return uid;
}

void tree_owner_uid_set(bNodeTree &tree, const bUUID &uid)
{
  uid_prop_set(tree.id.properties, TREE_OWNER_PROP, uid);
}

void instance_uid_set(bNode &node, const bUUID &uid)
{
  uid_prop_set(node.prop, INSTANCE_OWNER_PROP, uid);
}

bool layer_tree_marker_get(const bNodeTree &tree, bUUID &r_marker)
{
  return uid_prop_get(tree.id.properties, TREE_LAYER_PROP, r_marker);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Small helpers
 * \{ */

bNodeSocket *socket_out(bNode &node, const StringRefNull name)
{
  return bke::node_find_socket(node, SOCK_OUT, UString::from_ptr_noinline(name.c_str()));
}

bNodeSocket *socket_in(bNode &node, const char *name)
{
  return bke::node_find_socket(node, SOCK_IN, UString::from_ptr_noinline(name));
}

/**
 * A `ShaderNodeMix` in RGBA mode: the shader's `ramp_blend`, with the factor clamped to 0..1 and
 * the result left unclamped -- exactly the CPU's `ramp_blend`, so Add can exceed one and the byte
 * encode is what finally clamps.
 */
bNode *mix_node_add(bNodeTree &tree,
                    const int ramp_blend,
                    const float location_x,
                    const float location_y)
{
  bNode *node = bke::node_add_static_node(nullptr, tree, SH_NODE_MIX);
  if (node == nullptr) {
    return nullptr;
  }
  NodeShaderMix *storage = static_cast<NodeShaderMix *>(node->storage);
  storage->data_type = SOCK_RGBA;
  storage->factor_mode = NODE_MIX_MODE_UNIFORM;
  storage->blend_type = ramp_blend;
  storage->clamp_factor = true;
  storage->clamp_result = false;
  node->location[0] = location_x;
  node->location[1] = location_y;
  return node;
}

bNodeSocket *paint_layers_blend_group_socket(bNode &instance,
                                             const char *name,
                                             const char *identifier)
{
  const UString id = UString::from_ptr_noinline(identifier);
  if (bNodeSocket *socket = bke::node_find_socket(instance, SOCK_IN, id)) {
    return socket;
  }
  if (bNodeSocket *socket = bke::node_find_socket(instance, SOCK_OUT, id)) {
    return socket;
  }
  for (bNodeSocket &socket : instance.inputs) {
    if (STREQ(socket.name, name)) {
      return &socket;
    }
  }
  for (bNodeSocket &socket : instance.outputs) {
    if (STREQ(socket.name, name)) {
      return &socket;
    }
  }
  return nullptr;
}

/** A unique interface name for \a base, so a renamed or duplicated layer never collides. */
void interface_name_unique(const bNodeTreeInterface &interface,
                           const char *base,
                           char *r_buffer,
                           const size_t buffer_size)
{
  auto name_taken = [&](const char *name) {
    bool taken = false;
    interface.foreach_item([&](const bNodeTreeInterfaceItem &item) {
      if (item.item_type == NodeTreeInterfaceItemType::Socket) {
        const auto &socket = reinterpret_cast<const bNodeTreeInterfaceSocket &>(item);
        if (socket.name != nullptr && STREQ(socket.name, name)) {
          taken = true;
          return false;
        }
      }
      return true;
    });
    return taken;
  };
  BLI_snprintf(r_buffer, buffer_size, "%s", base);
  for (int suffix = 2; name_taken(r_buffer); suffix++) {
    BLI_snprintf(r_buffer, buffer_size, "%s %d", base, suffix);
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Participation
 * \{ */

bool leaf_participates(const Material &ma, const MaterialPaintLayer &layer, const int channel)
{
  return paint_layer_row_participates(ma, layer, channel);
}

bool row_participates(const Material &ma, const MaterialPaintLayer &layer, const int channel)
{
  /* A row whose bake stands in takes part through the bake's map and nothing else, whatever it
   * holds: the generator builds a source from that map alone, and so does the CPU composite. */
  if (paint_layer_row_substituted(ma, layer)) {
    return paint_layer_row_baked_channel(ma, layer, channel, nullptr);
  }
  if (!BKE_paint_layers_is_folder(layer)) {
    return leaf_participates(ma, layer, channel);
  }
  /* A folder takes part through what it holds, and through the corrections laid over its result. */
  if (paint_layer_effects_lay(ma, layer, channel)) {
    return true;
  }
  for (const MaterialPaintLayer &child : layer.children) {
    if (row_participates(ma, child, channel)) {
      return true;
    }
  }
  return false;
}

bool paint_layer_blend_dynamic_eligible(const Material &ma,
                                        const MaterialPaintLayer &layer,
                                        const int channel)
{
  /* Normal combines normals in its own group instead of building a Mix node, so neither tier
   * exists for it. */
  if (channel < 0 || channel >= PAINT_MATERIAL_CHANNEL_NUM ||
      channel == PAINT_MATERIAL_CHANNEL_NORMAL)
  {
    return false;
  }
  /* A mask item's blend is the type of its coverage Mix, which is built by the mask chain and
   * never served by the dynamic blend group; a tier record for it would only force a pointless
   * rebuild when it expires. */
  if (layer.role == MA_PAINT_LAYER_ROLE_MASK_ITEM) {
    return false;
  }
  /* An inlined folder builds no row of its own, so its blend has no node to be dynamic. */
  if (BKE_paint_layers_folder_is_pass_through(layer)) {
    return false;
  }
  /* A Height record on a delta-space mode is laid by the static height chain, which has no blend
   * group to scrub; only the Inherit-over-Mix path builds the ordinary blend node. */
  if (channel == PAINT_MATERIAL_CHANNEL_HEIGHT &&
      BKE_paint_layers_channel_height_blend_effective(layer, channel) !=
          MA_PAINT_LAYER_HEIGHT_BLEND_INHERIT)
  {
    return false;
  }
  /* A content correction may lay in fewer channels than its owner: only the channels it really
   * builds blend nodes in are eligible. */
  if (layer.role == MA_PAINT_LAYER_ROLE_EFFECT) {
    return paint_layer_effect_lays(ma, layer, channel);
  }
  return row_participates(ma, layer, channel);
}

uint64_t paint_layer_blend_dynamic_mask(const Material &ma, const MaterialPaintLayer &layer)
{
  uint64_t mask = 0;
  for (int channel = 0; channel < PAINT_MATERIAL_CHANNEL_NUM; channel++) {
    if (!paint_layer_blend_dynamic_eligible(ma, layer, channel)) {
      continue;
    }
    if (paint_layers_blend_tier_is_dynamic(ma, layer.marker, channel)) {
      mask |= uint64_t(1) << channel;
    }
  }
  return mask;
}

bool paint_layers_blend_any_dynamic(const Material &ma)
{
  bool any = false;
  /* #BKE_paint_layers_foreach visits rows and folders only; a correction of a row builds its own
   * blend node and is walked here explicitly. */
  BKE_paint_layers_foreach(
      ma, [&](const MaterialPaintLayer &layer, const MaterialPaintLayer * /*parent*/) -> bool {
        if (paint_layer_blend_dynamic_mask(ma, layer) != 0) {
          any = true;
          return false;
        }
        for (const MaterialPaintLayer &effect : layer.effects) {
          if (paint_layer_blend_dynamic_mask(ma, effect) != 0) {
            any = true;
            return false;
          }
        }
        return true;
      });
  return any;
}

static void form_map_add(const ListBaseT<MaterialPaintLayer> &list,
                         const PaintLayerForm &form,
                         PaintLayerFormMap &r_forms)
{
  for (const MaterialPaintLayer &row : list) {
    r_forms.add(&row, form);
    /* A correction is built into its row's group and scaled like it. */
    for (const MaterialPaintLayer &effect : row.effects) {
      r_forms.add(&effect, form);
    }
    if (!BKE_paint_layers_is_folder(row)) {
      continue;
    }
    PaintLayerForm inner = form;
    if (BKE_paint_layers_folder_is_pass_through(row)) {
      /* A hidden Pass Through folder has no row of its own to carry its visibility, so it reaches
       * its rows as a zero factor on their opacity. */
      if ((row.flag & MA_PAINT_LAYER_ENABLED) == 0) {
        inner.pass_through_scale = 0.0f;
      }
    }
    else {
      inner.in_isolating_folder = true;
    }
    form_map_add(row.children, inner, r_forms);
  }
}

PaintLayerFormMap paint_layers_form_map(const Material &ma)
{
  PaintLayerFormMap forms;
  form_map_add(ma.paint_layers, {}, forms);
  return forms;
}

bool source_channel_adoptable(const int channel)
{
  if (channel < 0 || channel >= PAINT_MATERIAL_CHANNEL_NUM) {
    return false;
  }
  return !ELEM(channel, PAINT_MATERIAL_CHANNEL_NORMAL, PAINT_MATERIAL_CHANNEL_HEIGHT);
}

Vector<int> paint_layers_wired_channels(const Material &ma)
{
  Vector<int> wired;
  /* A material without a stack is driven by its own graph, not by a channel set. */
  if (!BKE_paint_layers_is_layered(ma)) {
    return wired;
  }
  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    /* A folder owns no records, so a channel is wired exactly when some leaf, at any depth, takes
     * part in it. */
    bool wires = false;
    BKE_paint_layers_foreach(
        ma, [&](const MaterialPaintLayer &layer, const MaterialPaintLayer * /*parent*/) -> bool {
          wires = leaf_participates(ma, layer, int(info.channel));
          return !wires;
        });
    if (wires) {
      wired.append(int(info.channel));
    }
  }
  /* A stack that composites over the material's own graph wires every channel of its set: each one
   * needs a `Source <channel>` interface input and a chain lane, even where no row takes part, or
   * the graph's contribution to a channel the set offers would be dropped instead of passed
   * through to the Principled.
   *
   * A stack with no participating row at all -- a fresh material's empty Paint row, every row
   * switched off -- gets the same treatment: without a lane the generated group would expose no
   * result and the Principled would stay fed by its own socket values, unconnected to the stack.
   * The set's channels are wired from the channel bottom instead. */
  const bool source_graph = (ma.paint_layers_flag & MA_PAINT_LAYERS_SOURCE_GRAPH) != 0;
  if (source_graph || wired.is_empty()) {
    const uint32_t set = BKE_paint_layers_channel_set_mask_get(ma);
    for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
      const int channel = int(info.channel);
      if ((set & (uint32_t(1) << channel)) == 0 || wired.contains(channel)) {
        continue;
      }
      /* CUSTOM has no Principled socket and AO is never routed; a chain for them would build
       * nothing to wire. */
      if (info.socket_name == nullptr || !source_channel_adoptable(channel)) {
        continue;
      }
      /* The loop above follows the canonical channel table, so appending here keeps that order
       * without a sort. */
      wired.append(channel);
    }
  }
  return wired;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Generated trees
 * \{ */

bNode *instance_find(const Material &ma, const bUUID &owner_uid)
{
  if (ma.nodetree == nullptr) {
    return nullptr;
  }
  for (bNode &node : ma.nodetree->nodes) {
    bUUID node_uid = BLI_uuid_nil();
    if (uid_prop_get(node.prop, INSTANCE_OWNER_PROP, node_uid) &&
        BLI_uuid_equal(node_uid, owner_uid))
    {
      return &node;
    }
  }
  return nullptr;
}

void tree_clear_nodes(Main &bmain, bNodeTree &tree)
{
  /* An undo can free an ID a node names (the source's image, a bake map) while the runtime tree
   * still holds the pointer. Removing such a node would decrement the freed ID's user count: drop
   * the stale reference first, the rebuild then names the current IDs. */
  const bool any_named = [&]() {
    for (const bNode &node : tree.nodes) {
      if (node.id != nullptr) {
        return true;
      }
    }
    return false;
  }();
  Set<const ID *> live_ids;
  if (any_named) {
    ID *main_id = nullptr;
    FOREACH_MAIN_ID_BEGIN (&bmain, main_id) {
      live_ids.add(main_id);
    }
    FOREACH_MAIN_ID_END;
  }

  Vector<bNode *> nodes;
  for (bNode &node : tree.nodes) {
    if (any_named && node.id != nullptr && !live_ids.contains(node.id)) {
      node.id = nullptr;
    }
    nodes.append(&node);
  }
  for (bNode *node : nodes) {
    bke::node_remove_node(&bmain, tree, *node, true);
  }
}

void tree_clear(Main &bmain, bNodeTree &tree)
{
  tree_clear_nodes(bmain, tree);
  tree.tree_interface.clear_items();
}

void layer_trees_copy(Main *bmain,
                      bNodeTree &tree,
                      const bUUID &src_owner,
                      const bUUID &dst_owner)
{
  for (bNode &node : tree.nodes) {
    if (!node.is_group() || node.id == nullptr || GS(node.id->name) != ID_NT) {
      continue;
    }
    bNodeTree *group = id_cast<bNodeTree *>(node.id);
    if (group == nullptr || !BLI_uuid_equal(tree_owner_uid_get(*group), src_owner)) {
      continue;
    }
    bUUID marker = BLI_uuid_nil();
    if (!layer_tree_marker_get(*group, marker) && !source_group_row_get(*group, marker)) {
      continue;
    }
    bNodeTree *group_copy = id_cast<bNodeTree *>(BKE_id_copy(bmain, &group->id));
    if (group_copy == nullptr) {
      continue;
    }
    /* #BKE_id_copy hands back a reference of its own; the node below is the user. */
    id_us_min(&group_copy->id);
    id_us_min(node.id);
    node.id = &group_copy->id;
    id_us_plus(&group_copy->id);
    tree_owner_uid_set(*group_copy, dst_owner);
    layer_trees_copy(bmain, *group_copy, src_owner, dst_owner);
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Routing into the material
 * \{ */

/** The Material Output node of \a ma's embedded tree, or null. */
bNode *material_output_find(Material &ma)
{
  if (ma.nodetree == nullptr) {
    return nullptr;
  }
  for (bNode &node : ma.nodetree->nodes) {
    if (node.type_legacy == SH_NODE_OUTPUT_MATERIAL) {
      return &node;
    }
  }
  return nullptr;
}

/** The Principled input a channel routes into, or null when there is none. */
bNodeSocket *principled_channel_socket(Material &ma, const int channel)
{
  ChannelUnavailableReason reason = ChannelUnavailableReason::None;
  const bNode *principled = BKE_paint_material_principled_find(ma, reason);
  if (principled == nullptr) {
    return nullptr;
  }
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
      eMaterialPaintChannel(channel));
  if (info.socket_name == nullptr) {
    return nullptr;
  }
  return bke::node_find_socket(
      const_cast<bNode &>(*principled), SOCK_IN, UString::from_ptr_noinline(info.socket_name));
}

bNode *response_node_find(Material &ma, const char *key)
{
  if (ma.nodetree == nullptr) {
    return nullptr;
  }
  for (bNode &node : ma.nodetree->nodes) {
    const char *found = prop_string_get(node.system_properties, RESPONSE_NODE_KEY_PROP);
    if (found != nullptr && STREQ(found, key)) {
      return &node;
    }
  }
  return nullptr;
}

const bNode *response_node_find(const Material &ma, const char *key)
{
  /* The tree itself is not const (a material owns a mutable pointer), so the mutable search is the
   * one walk; the const overload only narrows the answer back to what a reader may do with it. */
  return response_node_find(const_cast<Material &>(ma), key);
}

bool node_is_generator_owned(const bNode &node)
{
  return prop_string_get(node.system_properties, RESPONSE_NODE_KEY_PROP) != nullptr;
}

void response_nodes_created_record(bNodeTree &tree, const bNode &node)
{
  const char *current = prop_string_get(tree.id.properties, RESPONSE_NODE_CREATED_PROP);
  std::string record = (current != nullptr && current[0] != '\0') ?
                           std::string(current) + "," + std::to_string(node.identifier) :
                           std::to_string(node.identifier);
  prop_string_set(tree.id.properties, RESPONSE_NODE_CREATED_PROP, record.c_str());
}

bool response_node_is_created(const bNodeTree &tree, const bNode &node)
{
  const char *record = prop_string_get(tree.id.properties, RESPONSE_NODE_CREATED_PROP);
  if (record == nullptr) {
    return false;
  }
  /* Identifiers are positive integers, so a comma never occurs inside an entry: a walk over the
   * comma-separated list is the whole parse. */
  const std::string wanted = std::to_string(node.identifier);
  const char *begin = record;
  while (*begin != '\0') {
    const char *end = strchr(begin, ',');
    const size_t len = (end != nullptr) ? size_t(end - begin) : strlen(begin);
    if (len == wanted.size() && strncmp(begin, wanted.c_str(), len) == 0) {
      return true;
    }
    begin = (end != nullptr) ? end + 1 : begin + len;
  }
  return false;
}

void response_nodes_created_clear(bNodeTree &tree)
{
  IDProperty *root = tree.id.properties;
  if (root == nullptr) {
    return;
  }
  if (IDProperty *prop = IDP_GetPropertyFromGroup(root, RESPONSE_NODE_CREATED_PROP)) {
    IDP_FreeFromGroup(root, prop);
  }
}

/** The float an input socket of \a node carries, or \a fallback when it has no such socket. */
static float response_socket_value_get(const bNode &node, const char *name, const float fallback)
{
  const bNodeSocket *socket = socket_in(const_cast<bNode &>(node), name);
  if (socket == nullptr || socket->type != SOCK_FLOAT || socket->default_value == nullptr) {
    return fallback;
  }
  return static_cast<const bNodeSocketValueFloat *>(socket->default_value)->value;
}

/**
 * The name of the stack's \a channel result output, as #wire_instance_to_material makes it.
 *
 * \param r_name: the caller's buffer. Taken as an array rather than as a pointer: #SNPRINTF sizes
 *                the destination from the array itself.
 */
static void response_result_name(char (&r_name)[64], const int channel)
{
  SNPRINTF(r_name,
           "Result %s",
           BKE_paint_material_channel_info(eMaterialPaintChannel(channel)).ui_name);
}

/**
 * The socket of the generated root group node that publishes \a result_name, or null.
 *
 * That node is the single place the stack is wired into the material through (#instance_find), so
 * a socket of it is the only thing a row's channel and the response nodes can be fed from.
 */
static bNodeSocket *response_instance_output(Material &ma, const char *result_name)
{
  bNode *instance = instance_find(ma, ma.paint_layers_owner_uid);
  if (instance == nullptr || instance->id == nullptr || GS(instance->id->name) != ID_NT) {
    return nullptr;
  }
  bNodeTree *group = id_cast<bNodeTree *>(instance->id);
  if (group == nullptr) {
    return nullptr;
  }
  return instance_output_find(*group, *instance, result_name);
}

/**
 * Whether \a node reads \a result_name of the generated stack into its \a input_name input.
 *
 * The links are read from the tree's own list rather than through a socket: an adoption runs while
 * the tree is being updated, and the topology cache is not to be asked (see the file comment of
 * `paint_layers_generate_intern.hh`).
 */
static bool response_input_reads_stack(Material &ma,
                                       const bNode &node,
                                       const char *input_name,
                                       const char *result_name)
{
  if (ma.nodetree == nullptr) {
    return false;
  }
  bNodeSocket *output = response_instance_output(ma, result_name);
  bNodeSocket *input = socket_in(const_cast<bNode &>(node), input_name);
  if (output == nullptr || input == nullptr) {
    return false;
  }
  for (const bNodeLink &link : ma.nodetree->links) {
    if (link.fromsock == output && link.tosock == input) {
      return true;
    }
  }
  return false;
}

/**
 * Whether \a bump rides over the stack's own Normal Map: the second way the generator wires a Bump
 * into the stack, its Normal input taking the Normal Map's output while that node reads
 * `Result Normal` (see #wire_instance_to_material).
 */
static bool response_bump_reads_stack_normal_map(Material &ma, const bNode &bump)
{
  if (ma.nodetree == nullptr) {
    return false;
  }
  bNodeSocket *input = socket_in(const_cast<bNode &>(bump), "Normal");
  if (input == nullptr) {
    return false;
  }
  char result_name[64];
  response_result_name(result_name, PAINT_MATERIAL_CHANNEL_NORMAL);
  for (const bNodeLink &link : ma.nodetree->links) {
    const bNode &from = *link.fromnode;
    if (link.tosock == input && from.type_legacy == SH_NODE_NORMAL_MAP &&
        response_input_reads_stack(ma, from, "Color", result_name))
    {
      return true;
    }
  }
  return false;
}

/**
 * Whether \a node is one the stack itself wired, and so may be adopted as its own. A Bump or Normal
 * Map the material's author put in the tree is not: its inputs come from their own graph, never
 * from the generated stack, and the response panel writes nothing into it.
 */
static bool response_node_is_stack_wired(Material &ma, const bNode &node, const char *key)
{
  char result_name[64];
  if (STREQ(key, RESPONSE_NODE_BUMP)) {
    response_result_name(result_name, PAINT_MATERIAL_CHANNEL_HEIGHT);
    return response_input_reads_stack(ma, node, "Height", result_name) ||
           response_bump_reads_stack_normal_map(ma, node);
  }
  if (STREQ(key, RESPONSE_NODE_NORMAL_MAP)) {
    response_result_name(result_name, PAINT_MATERIAL_CHANNEL_NORMAL);
    return response_input_reads_stack(ma, node, "Color", result_name);
  }
  return false;
}

/**
 * Read an adopted node's response values into the material's fields: the marker just made the node
 * the stack's own, and this keeps the look a hand-tuned node from a file written before the fields
 * existed had.
 *
 * Adoption happens once, right before the sync starts writing the node, so its sockets hold whatever
 * the file left there. A field that already moved off the neutral value keeps it: a slider edited
 * while the node was unmarked would otherwise be lost. The cost is that a slider set back to exactly
 * the neutral value reads as untouched.
 */
static void response_node_values_adopt(Material &ma, const bNode &node, const char *key)
{
  for (const PaintLayersResponseValueInfo &info : paint_layers_response_values()) {
    if (!STREQ(info.node_key, key)) {
      continue;
    }
    /* A slider moved while the node was still the author's is an edit the stack has to keep: the
     * node's socket would otherwise overwrite it with the value the author tuned. A field left at
     * the neutral delta reads as untouched, so the node's look is what it takes. */
    if (response_field_delta(ma, info.value) != 0.0f) {
      continue;
    }
    const float value = clamp_f(response_socket_value_get(node, info.socket, 1.0f),
                                0.0f,
                                info.maximum);
    response_field_delta(ma, info.value) = value - 1.0f;
  }
}

/**
 * The stack's own Bump (or Normal Map) node, keyed by #RESPONSE_NODE_KEY_PROP so a user's node of
 * the type is never mistaken for it: the marked one when the tree has it, one the stack itself
 * wired (and is marked then) when a tree written before the marker has one. An adopted node hands
 * its response values to the material's fields first (#response_node_values_adopt), so a file
 * written before the fields keeps the look its node had. Never creates a node.
 *
 * Adoption is a regeneration-time compatibility step and nothing else: an edit to a response value
 * must never reach into a tree that was never marked, or a material whose stack has not been
 * generated yet would see its own Bump claimed by a slider. A node the stack did not wire belongs
 * to the material's author: it keeps no marker and gets no response value, and the generator builds
 * its own node next to it.
 */
static bNode *response_node_adopt(Material &ma, const int type, const char *key)
{
  if (ma.nodetree == nullptr) {
    return nullptr;
  }
  if (bNode *marked = response_node_find(ma, key)) {
    return marked;
  }
  for (bNode &node : ma.nodetree->nodes) {
    if (node.type_legacy != type || !response_node_is_stack_wired(ma, node, key)) {
      continue;
    }
    prop_string_set(node.system_properties, RESPONSE_NODE_KEY_PROP, key);
    response_node_values_adopt(ma, node, key);
    return &node;
  }
  return nullptr;
}

/**
 * #response_node_adopt, and a new node at (\a x, \a y) when the tree holds none the stack wired.
 */
static bNode *response_node_ensure(Material &ma,
                                   const int type,
                                   const char *key,
                                   const float x,
                                   const float y)
{
  if (bNode *node = response_node_adopt(ma, type, key)) {
    return node;
  }
  if (ma.nodetree == nullptr) {
    return nullptr;
  }
  bNode *node = bke::node_add_static_node(nullptr, *ma.nodetree, type);
  if (node != nullptr) {
    node->location[0] = x;
    node->location[1] = y;
    /* Marked at creation, so a later wiring can tell the generator's helpers from the user's nodes
     * of the same type. Recorded too: the marker alone would also claim a duplicate the user made
     * of this node (system properties are copied), and only the minted ones are the revert's to
     * remove. */
    prop_string_set(node->system_properties, RESPONSE_NODE_KEY_PROP, key);
    response_nodes_created_record(*ma.nodetree, *node);
  }
  return node;
}

void response_nodes_adopt(Material &ma)
{
  response_node_adopt(ma, SH_NODE_NORMAL_MAP, RESPONSE_NODE_NORMAL_MAP);
  response_node_adopt(ma, SH_NODE_BUMP, RESPONSE_NODE_BUMP);
}

/** A Normal Map node in \a ma, created when missing. */
bNode *normal_map_ensure(Material &ma)
{
  return response_node_ensure(ma, SH_NODE_NORMAL_MAP, RESPONSE_NODE_NORMAL_MAP, 400.0f, -400.0f);
}

/** A Bump node in \a ma, created when missing. */
bNode *bump_ensure(Material &ma)
{
  return response_node_ensure(ma, SH_NODE_BUMP, RESPONSE_NODE_BUMP, 400.0f, -560.0f);
}

/** Write one float input socket of \a node when the value differs; tags nothing (see the sync). */
static void response_socket_value_set(bNode &node, const char *name, const float value)
{
  bNodeSocket *socket = socket_in(node, name);
  if (socket == nullptr || socket->type != SOCK_FLOAT || socket->default_value == nullptr) {
    return;
  }
  bNodeSocketValueFloat &current = *static_cast<bNodeSocketValueFloat *>(socket->default_value);
  if (current.value == value) {
    return;
  }
  current.value = value;
}

float &response_field_delta(Material &ma, const ePaintLayersResponseValue value)
{
  switch (value) {
    case PAINT_LAYERS_RESPONSE_BUMP_STRENGTH:
      return ma.paint_layers_bump_strength_delta;
    case PAINT_LAYERS_RESPONSE_BUMP_DISTANCE:
      return ma.paint_layers_bump_distance_delta;
    case PAINT_LAYERS_RESPONSE_NORMAL_STRENGTH:
      return ma.paint_layers_normal_strength_delta;
  }
  BLI_assert_unreachable();
  return ma.paint_layers_bump_strength_delta;
}

float response_field(const Material &ma, const ePaintLayersResponseValue value)
{
  return 1.0f + response_field_delta(const_cast<Material &>(ma), value);
}

Span<const PaintLayersResponseValueInfo> paint_layers_response_values()
{
  /* The panel's order, and the only place the socket names and the limits live: the adoption, the
   * sync and the setters all walk this table. */
  static const PaintLayersResponseValueInfo values[] = {
      {PAINT_LAYERS_RESPONSE_BUMP_STRENGTH,
       RESPONSE_NODE_BUMP,
       "Strength",
       PAINT_LAYERS_RESPONSE_STRENGTH_MAX},
      {PAINT_LAYERS_RESPONSE_BUMP_DISTANCE,
       RESPONSE_NODE_BUMP,
       "Distance",
       PAINT_LAYERS_RESPONSE_DISTANCE_MAX},
      {PAINT_LAYERS_RESPONSE_NORMAL_STRENGTH,
       RESPONSE_NODE_NORMAL_MAP,
       "Strength",
       PAINT_LAYERS_RESPONSE_STRENGTH_MAX},
  };
  return Span<const PaintLayersResponseValueInfo>(values, ARRAY_SIZE(values));
}

const PaintLayersResponseValueInfo *paint_layers_response_info(const ePaintLayersResponseValue value)
{
  for (const PaintLayersResponseValueInfo &info : paint_layers_response_values()) {
    if (info.value == value) {
      return &info;
    }
  }
  return nullptr;
}

void paint_layers_response_nodes_sync(Material &ma)
{
  if (ma.nodetree == nullptr) {
    return;
  }
  /* Frozen locks the generator-owned response nodes: their sockets are the values the snapshot was
   * taken with (see #BKE_paint_layers_frozen_response_fold), and a value sync -- including the one
   * the evaluation runs on its copy -- must not move them back to the neutral deltas. */
  if (BKE_paint_layers_is_frozen(ma)) {
    return;
  }
  /* A pure socket write: the evaluation calls this on an evaluated copy, where nothing may be
   * tagged (see #BKE_paint_layers_values_sync); the callers refresh the shading themselves. A node
   * without the marker is a user's own and is left alone. */
  for (const PaintLayersResponseValueInfo &info : paint_layers_response_values()) {
    bNode *node = response_node_find(ma, info.node_key);
    if (node == nullptr) {
      continue;
    }
    response_socket_value_set(*node, info.socket, response_field(ma, info.value));
  }
}

void principled_ensure(Material &ma, PaintLayersRegenerateReport &r_report)
{
  if (ma.nodetree == nullptr) {
    return;
  }
  ChannelUnavailableReason reason = ChannelUnavailableReason::None;
  if (BKE_paint_material_principled_find(ma, reason) != nullptr) {
    return;
  }
  bNode *output = material_output_find(ma);
  if (output == nullptr) {
    output = bke::node_add_static_node(nullptr, *ma.nodetree, SH_NODE_OUTPUT_MATERIAL);
    if (output == nullptr) {
      r_report.no_principled = true;
      return;
    }
    output->location[0] = 300.0f;
  }
  bNodeSocket *surface = socket_in(*output, "Surface");
  if (surface == nullptr) {
    r_report.no_principled = true;
    return;
  }
  /* A Surface taken by something other than a Principled is the user's graph: never replaced. The
   * tree was just updated and may have lost its topology cache. */
  ma.nodetree->ensure_topology_cache();
  if (!surface->directly_linked_links().is_empty()) {
    r_report.no_principled = true;
    return;
  }
  bNode *principled = bke::node_add_static_node(nullptr, *ma.nodetree, SH_NODE_BSDF_PRINCIPLED);
  if (principled == nullptr) {
    r_report.no_principled = true;
    return;
  }
  principled->location[0] = 0.0f;
  principled->location[1] = 0.0f;
  bke::node_add_link(
      *ma.nodetree, *principled, *socket_out(*principled, "BSDF"), *output, *surface);
  r_report.created_principled = true;
}

void input_link_restore(Material &ma,
                        bNodeSocket &input,
                        bNode &from_node,
                        bNodeSocket &from_socket,
                        PaintLayersRegenerateReport &r_report)
{
  /* Every link added or removed below dirties the topology cache, and the next call (the following
   * channel, or the second link of one) reads `directly_linked_links` through it. */
  ma.nodetree->ensure_topology_cache();
  /* The owner is read while the cache is still valid: removing the links below dirties it, and
   * #bNodeSocket::owner_node asserts without it (a Height Bump taking over a Normal Map's link to
   * the Principled Normal is the case that reaches it). */
  bNode &input_node = input.owner_node();
  const Span<bNodeLink *> links = input.directly_linked_links();
  if (!links.is_empty()) {
    if (links[0]->fromnode == &from_node && links[0]->fromsock == &from_socket) {
      return;
    }
    r_report.restored_inputs = true;
  }
  bke::node_remove_socket_links(*ma.nodetree, input);
  bke::node_add_link(*ma.nodetree, from_node, from_socket, input_node, input);
}

bool channel_tracks_coverage(const int channel)
{
  if (channel < 0 || channel >= PAINT_MATERIAL_CHANNEL_NUM) {
    return false;
  }
  /* Every channel publishes a blend-independent coverage beside its colour, so the alpha checker
   * reads what the rows laid rather than how the channel's blend treats the fourth component. */
  return BKE_paint_material_channel_tracks_coverage(eMaterialPaintChannel(channel));
}

bNodeSocket *instance_output_find(bNodeTree &tree, bNode &instance, const char *result_name)
{
  tree.ensure_interface_cache();
  for (bNodeTreeInterfaceSocket *iface : tree.interface_outputs()) {
    if (iface->name != nullptr && STREQ(iface->name, result_name) && iface->identifier != nullptr) {
      return bke::node_find_socket(
          instance, SOCK_OUT, UString::from_ptr_noinline(iface->identifier));
    }
  }
  return nullptr;
}

/** The interface input of \a tree named \a name, or null. */
static bNodeTreeInterfaceSocket *interface_input_find(bNodeTree &tree, const char *name)
{
  tree.ensure_interface_cache();
  for (bNodeTreeInterfaceSocket *iface : tree.interface_inputs()) {
    if (iface->name != nullptr && STREQ(iface->name, name) && iface->identifier != nullptr) {
      return iface;
    }
  }
  return nullptr;
}

/** The socket the interface input named \a name builds on \a instance, or null. */
bNodeSocket *instance_input_find(bNodeTree &tree, bNode &instance, const char *name)
{
  const bNodeTreeInterfaceSocket *iface = interface_input_find(tree, name);
  if (iface == nullptr) {
    return nullptr;
  }
  return bke::node_find_socket(
      instance, SOCK_IN, UString::from_ptr_noinline(iface->identifier));
}

void source_input_name_get(const MaterialPaintChannelInfo &info, char (&r_name)[64])
{
  SNPRINTF(r_name, "Source %s", info.ui_name);
}

/** Read a socket's default as the four floats the generator's bottom value is carried in. */
void socket_value_read(const bNodeSocket &socket, float r_value[4])
{
  r_value[0] = r_value[1] = r_value[2] = 0.0f;
  r_value[3] = 1.0f;
  if (socket.default_value == nullptr) {
    return;
  }
  switch (socket.type) {
    case SOCK_FLOAT:
      r_value[0] = r_value[1] = r_value[2] =
          static_cast<const bNodeSocketValueFloat *>(socket.default_value)->value;
      break;
    case SOCK_VECTOR:
      copy_v3_v3(r_value,
                 static_cast<const bNodeSocketValueVector *>(socket.default_value)->value);
      break;
    case SOCK_RGBA:
      copy_v4_v4(r_value,
                 static_cast<const bNodeSocketValueRGBA *>(socket.default_value)->value);
      break;
    default:
      break;
  }
}

/** Write \a value as the default of \a socket, keeping the socket's own type. */
void socket_value_write(bNodeSocket &socket, const float value[4])
{
  if (socket.default_value == nullptr) {
    return;
  }
  switch (socket.type) {
    case SOCK_FLOAT:
      static_cast<bNodeSocketValueFloat *>(socket.default_value)->value = value[0];
      break;
    case SOCK_VECTOR:
      copy_v3_v3(static_cast<bNodeSocketValueVector *>(socket.default_value)->value, value);
      break;
    case SOCK_RGBA:
      copy_v4_v4(static_cast<bNodeSocketValueRGBA *>(socket.default_value)->value, value);
      break;
    default:
      break;
  }
}

/** As #socket_value_write, for an interface socket, whose data is not a #bNodeSocket. */
static void interface_value_write(bNodeTreeInterfaceSocket &iface, const float value[4])
{
  if (iface.socket_data == nullptr || iface.socket_type == nullptr) {
    return;
  }
  if (STREQ(iface.socket_type, "NodeSocketFloat")) {
    static_cast<bNodeSocketValueFloat *>(iface.socket_data)->value = value[0];
  }
  else if (STREQ(iface.socket_type, "NodeSocketVector")) {
    copy_v3_v3(static_cast<bNodeSocketValueVector *>(iface.socket_data)->value, value);
  }
  else if (STREQ(iface.socket_type, "NodeSocketColor")) {
    copy_v4_v4(static_cast<bNodeSocketValueRGBA *>(iface.socket_data)->value, value);
  }
}

void source_input_value_set(bNodeTree &tree,
                            bNodeTreeInterfaceSocket *iface,
                            const float value[4],
                            bNodeSocket *instance_in)
{
  /* One value lives in three places: the interface is what a new instance is built from, the Group
   * Input node mirrors it for the chain inside the group, and the existing instance socket is what
   * the shader reads until the next rebuild. Writing all three here keeps them from drifting. */
  if (iface != nullptr) {
    interface_value_write(*iface, value);
    if (iface->identifier != nullptr) {
      for (bNode &node : tree.nodes) {
        if (!node.is_group_input()) {
          continue;
        }
        if (bNodeSocket *group_in = bke::node_find_socket(
                node, SOCK_OUT, UString::from_ptr_noinline(iface->identifier)))
        {
          socket_value_write(*group_in, value);
        }
        break;
      }
    }
  }
  if (instance_in != nullptr) {
    socket_value_write(*instance_in, value);
  }
}

/**
 * A source-graph material's channel that the graph fed by value alone: the Principled input's
 * default becomes the Source input's default, on the instance and on the interface -- the value a
 * fresh instance reads and what the CPU resolver finds at the chain's bottom.
 */
static void source_input_default_set(bNodeTree &tree,
                                     bNodeSocket &source_in,
                                     const char *source_name,
                                     const bNodeSocket &from)
{
  float value[4];
  socket_value_read(from, value);
  /* The CPU composite still starts a row from #BKE_paint_layers_channel_bottom_color -- reading a
   * graph's value there would take a bake -- so this default is what the render sees, not what a
   * 2D channel view shows underneath a row. */
  source_input_value_set(
      tree, interface_input_find(tree, source_name), value, &source_in);
}

/**
 * Take the graph's feed for a channel away from the Principled input and hand it to the generated
 * instance's `Source <channel>` input: the graph's nodes keep every connection they had, the link
 * that ended at the Principled now ends at the stack's bottom, and the stack's result takes the
 * Principled input over. A channel the graph fed by value alone keeps its value as the Source
 * input's default.
 *
 * A feed that already comes from the instance or from one of the generator's routing helpers is
 * left where it is -- that is the wiring of a material converted earlier, not a graph to adopt.
 */
static void source_input_adopt(Material &ma,
                               bNodeTree &tree,
                               bNode &instance,
                               bNodeSocket &source_in,
                               const char *source_name,
                               bNodeSocket &target,
                               PaintLayersRegenerateReport &r_report)
{
  ma.nodetree->ensure_topology_cache();
  const Span<bNodeLink *> links = target.directly_linked_links();
  if (!links.is_empty()) {
    bNode &from_node = *links[0]->fromnode;
    bNodeSocket &from_socket = *links[0]->fromsock;
    /* The instance's own outputs and the response helpers reading them are the stack's wiring, not
     * the user's graph: a conversion leaves both where they are. */
    if (&from_node == &instance || node_is_generator_owned(from_node)) {
      return;
    }
    /* Re-aim: the user's output feeds the Source input from now on. */
    bke::node_remove_socket_links(*ma.nodetree, target);
    bke::node_add_link(*ma.nodetree, from_node, from_socket, instance, source_in);
    /* A graph that reads the instance would loop the generated group's output back into one of its
     * inputs -- that is not a graph a stack can lay over, so the link goes back the way it was and
     * the channel keeps the plain-stack wiring. */
    ma.nodetree->ensure_topology_cache();
    if (ma.nodetree->has_available_link_cycle()) {
      bke::node_remove_socket_links(*ma.nodetree, source_in);
      bke::node_add_link(*ma.nodetree,
                         from_node,
                         from_socket,
                         target.owner_node(),
                         target);
      return;
    }
    r_report.adopted_source_links = true;
    return;
  }
  source_input_default_set(tree, source_in, source_name, target);
}

Vector<PaintLayersSourceLink> source_links_capture(const Material &ma)
{
  Vector<PaintLayersSourceLink> links;
  if ((ma.paint_layers_flag & MA_PAINT_LAYERS_SOURCE_GRAPH) == 0 || ma.nodetree == nullptr ||
      ma.paint_layers_tree == nullptr)
  {
    return links;
  }
  bNode *instance = instance_find(ma, ma.paint_layers_owner_uid);
  if (instance == nullptr) {
    return links;
  }
  bNodeTree &tree = *ma.nodetree;
  bNodeTree &root = *ma.paint_layers_tree;
  tree.ensure_topology_cache();
  root.ensure_interface_cache();
  /* The interface inputs are what the graph can feed: read the links off each instance socket
   * through its identifier, while the interface the socket was built from still exists. */
  for (bNodeTreeInterfaceSocket *iface : root.interface_inputs()) {
    if (iface->identifier == nullptr || iface->name == nullptr) {
      continue;
    }
    bNodeSocket *to = bke::node_find_socket(
        *instance, SOCK_IN, UString::from_ptr_noinline(iface->identifier));
    if (to == nullptr) {
      continue;
    }
    for (const bNodeLink *link : to->directly_linked_links()) {
      if (link->fromnode == nullptr || link->fromsock == nullptr) {
        continue;
      }
      links.append(PaintLayersSourceLink{
          link->fromnode->identifier, link->fromsock->identifier, std::string(iface->name)});
    }
  }
  return links;
}

void source_links_restore(Material &ma, bNode &instance, const Span<PaintLayersSourceLink> links)
{
  if (links.is_empty() || ma.nodetree == nullptr || ma.paint_layers_tree == nullptr) {
    return;
  }
  bNodeTree &tree = *ma.nodetree;
  bNodeTree &root = *ma.paint_layers_tree;
  root.ensure_interface_cache();
  for (const PaintLayersSourceLink &saved : links) {
    const bNodeTreeInterfaceSocket *iface = interface_input_find(root, saved.to_name.c_str());
    if (iface == nullptr) {
      continue;
    }
    bNodeSocket *to = bke::node_find_socket(
        instance, SOCK_IN, UString::from_ptr_noinline(iface->identifier));
    if (to == nullptr) {
      continue;
    }
    /* The author's node and socket are found again by identifier: the capture may run long before
     * the restore (a rebuild between them), and no assumption about what else happened in the
     * material's tree meanwhile is needed. */
    bNode *from_node = nullptr;
    for (bNode &node : tree.nodes) {
      if (node.identifier == saved.from_node_id) {
        from_node = &node;
        break;
      }
    }
    bNodeSocket *from_socket = (from_node != nullptr) ?
                                   bke::node_find_socket(*from_node,
                                                         SOCK_OUT,
                                                         UString::from_ptr_noinline(
                                                             saved.from_socket_identifier.c_str())) :
                                   nullptr;
    if (from_socket == nullptr) {
      continue;
    }
    tree.ensure_topology_cache();
    if (!to->directly_linked_links().is_empty()) {
      continue;
    }
    bke::node_add_link(tree, *from_node, *from_socket, instance, *to);
    /* A graph that reads the instance cannot also feed it: the link goes back out, as on the first
     * adoption. */
    tree.ensure_topology_cache();
    if (tree.has_available_link_cycle()) {
      bke::node_remove_socket_links(tree, *to);
    }
  }
}

void wire_instance_to_material(Material &ma,
                               bNodeTree &tree,
                               bNode &instance,
                               PaintLayersRegenerateReport &r_report)
{
  ChannelUnavailableReason reason = ChannelUnavailableReason::None;
  const bNode *principled_const = BKE_paint_material_principled_find(ma, reason);
  if (principled_const == nullptr) {
    r_report.no_principled = true;
    return;
  }
  bNode &principled = const_cast<bNode &>(*principled_const);
  const bool source_graph = (ma.paint_layers_flag & MA_PAINT_LAYERS_SOURCE_GRAPH) != 0;
  /* A source-graph material never adopts the author's Normal chain: their Normal Map or Bump
   * already produces the vector the Principled expects, and moving it under the stack's Normal
   * input would apply the tangent transform a second time. Only a feed the generator itself placed
   * -- a previously converted material -- may be replaced by the stack's own chain. */
  bool user_normal_chain = false;
  if (source_graph) {
    tree.ensure_topology_cache();
    if (bNodeSocket *normal = socket_in(principled, "Normal")) {
      for (const bNodeLink *link : normal->directly_linked_links()) {
        if (link->fromnode != &instance && !node_is_generator_owned(*link->fromnode)) {
          user_normal_chain = true;
          break;
        }
      }
    }
  }

  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    if (info.channel == PAINT_MATERIAL_CHANNEL_CUSTOM ||
        info.channel == PAINT_MATERIAL_CHANNEL_AO)
    {
      continue;
    }
    char result_name[64];
    SNPRINTF(result_name, "Result %s", info.ui_name);
    bNodeSocket *instance_out = instance_output_find(tree, instance, result_name);
    if (instance_out == nullptr) {
      continue;
    }
    char source_name[64];
    source_input_name_get(info, source_name);

    /* Normal and Height are never adopted from the graph (#source_channel_adoptable): the stack
     * wires its own response chain for them, and only when the author's chain does not stand. */
    if (!source_channel_adoptable(int(info.channel))) {
      if (info.channel == PAINT_MATERIAL_CHANNEL_NORMAL) {
        if (source_graph && user_normal_chain) {
          /* Leave the author's chain exactly where it is. A stack Normal row still builds, but its
           * result has no route into the material until the user removes that chain. */
          continue;
        }
        bNode *normal_map = normal_map_ensure(ma);
        if (normal_map == nullptr) {
          continue;
        }
        /* The node was just created on a tree whose topology cache predates it.
         * #input_link_restore reads a socket's owner through that cache, so refresh it before the
         * new node's sockets are used. */
        ma.nodetree->ensure_topology_cache();
        bNodeSocket *map_color = socket_in(*normal_map, "Color");
        bNodeSocket *map_normal = socket_out(*normal_map, "Normal");
        bNodeSocket *principled_normal = socket_in(principled, "Normal");
        if (map_color == nullptr || map_normal == nullptr || principled_normal == nullptr) {
          continue;
        }
        input_link_restore(ma, *map_color, instance, *instance_out, r_report);
        input_link_restore(ma, *principled_normal, *normal_map, *map_normal, r_report);
      }
      else if (info.channel == PAINT_MATERIAL_CHANNEL_HEIGHT) {
        if (source_graph && user_normal_chain) {
          /* Height rides the author's normal chain through their Bump; replacing the Principled
           * Normal with the stack's Bump would detach that chain. */
          continue;
        }
        bNode *bump = bump_ensure(ma);
        if (bump == nullptr) {
          continue;
        }
        /* See the Normal branch: the freshly created node is not in the topology cache yet. */
        ma.nodetree->ensure_topology_cache();
        bNodeSocket *bump_height = socket_in(*bump, "Height");
        bNodeSocket *bump_normal_out = socket_out(*bump, "Normal");
        bNodeSocket *principled_normal = socket_in(principled, "Normal");
        if (bump_height == nullptr || bump_normal_out == nullptr ||
            principled_normal == nullptr)
        {
          continue;
        }
        input_link_restore(ma, *bump_height, instance, *instance_out, r_report);
        /* Height rides over the Normal stack: the Bump's Normal input takes whatever currently
         * feeds the Principled Normal, be that the Normal Map or a hand-built graph. */
        bNodeSocket *bump_normal_in = socket_in(*bump, "Normal");
        if (bump_normal_in != nullptr) {
          /* The Height link just made dirtied the cache that this read goes through. */
          ma.nodetree->ensure_topology_cache();
          const Span<bNodeLink *> normal_links = principled_normal->directly_linked_links();
          /* On a regenerate the Principled Normal is already fed by this Bump: its Normal input
           * must keep the user's chain, linking it to its own output would form a cycle. */
          if (normal_links.size() == 1 && normal_links[0]->fromnode != bump) {
            input_link_restore(ma,
                               *bump_normal_in,
                               *normal_links[0]->fromnode,
                               *normal_links[0]->fromsock,
                               r_report);
          }
        }
        input_link_restore(ma, *principled_normal, *bump, *bump_normal_out, r_report);
      }
      continue;
    }

    bNodeSocket *target = principled_channel_socket(ma, info.channel);
    if (target == nullptr) {
      continue;
    }
    if (source_graph) {
      if (bNodeSocket *source_in = instance_input_find(tree, instance, source_name)) {
        source_input_adopt(ma, tree, instance, *source_in, source_name, *target, r_report);
      }
    }
    input_link_restore(ma, *target, instance, *instance_out, r_report);
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Row UV mapping nodes
 *
 * The one place the row transform exists as nodes, shared by the row group and the source-group
 * wrapper so the two cannot drift apart (nor from the CPU resample, which follows the same order).
 * \{ */

bool node_is_mapping_chain(const bNode &node)
{
  return prop_string_get(node.prop, MAPPING_CHAIN_PROP) != nullptr;
}

UvReaders uv_readers_find(bNodeTree &tree, const Set<const bNode *> *fed_elsewhere)
{
  UvReaders found;
  /* The source group's copy leaves the Principled out, so a node feeding it is linked to nothing in
   * the copy although it is part of the shader: the caller names those nodes. */
  const auto fed = [&](const bNode &node) {
    return fed_elsewhere != nullptr && fed_elsewhere->contains(&node);
  };
  /* Links are read from the list, not the per-socket caches: a tree under construction (a copy
   * the source group is filling) has stale ones, and a source tree asked from the UI is the same
   * list either way. */
  const auto linked = [&](const bNodeSocket *socket) {
    if (socket == nullptr) {
      return false;
    }
    for (const bNodeLink &link : tree.links) {
      if (link.tosock == socket || link.fromsock == socket) {
        return true;
      }
    }
    return false;
  };
  for (bNode &node : tree.nodes) {
    switch (node.type_legacy) {
      case SH_NODE_TEX_COORD:
        if (linked(socket_out(node, "UV"))) {
          found.sources.append(&node);
        }
        break;
      case SH_NODE_UVMAP: {
        /* A named layer is the source's own and is not what the row mapping moves. */
        const NodeShaderUVMap *storage = static_cast<const NodeShaderUVMap *>(node.storage);
        if (storage != nullptr && storage->uv_map[0] == '\0' && linked(socket_out(node, "UV"))) {
          found.sources.append(&node);
        }
        break;
      }
      case SH_NODE_TEX_IMAGE:
        /* An orphan texture is not part of the shader; an open Vector samples the active UV. */
        if ((fed(node) || linked(socket_out(node, "Color")) ||
             linked(socket_out(node, "Alpha"))) &&
            !linked(socket_in(node, "Vector")))
        {
          found.open_images.append(&node);
        }
        break;
      default:
        break;
    }
  }
  return found;
}

/**
 * One Vector Math node of the Mirror fold: the tag that marks it as part of the row's mapping
 * chain, the operation it computes and whether it reads a second and a third vector. #FoldNode
 * indexes the table, so the chain's shape is written down once and a new node is declared in the
 * same place as its arity.
 */
struct FoldNodeSpec {
  const char *tag;
  int operation;
  bool reads_b;
  bool reads_c;
};

/** The Mirror fold's nodes, from the fold's arithmetic to the two outputs the chain hands out. */
enum FoldNode {
  /** `uv - center`. */
  FoldSub,
  /** `|uv - center|`. */
  FoldAbs,
  /** `|uv - center| + center`. */
  FoldAdd,
  /** `(|uv - center| + center) - uv`. */
  FoldDelta,
  /** `mask * ((|uv - center| + center) - uv)`. */
  FoldMask,
  /** `uv + mask * ((|uv - center| + center) - uv)`: the folded UV the transform reads. */
  FoldOut,
  /** `(uv - center) + bias`: the side test's input, biased off the exact centre. */
  FoldBias,
  /** `sign((uv - center) + bias)`. */
  FoldSign,
  /** `mask * sign + (1 - mask)`: the per-texel side sign a tangent Normal multiplies by. */
  FoldSide,
  FoldNodeNum,
};

static constexpr std::array<FoldNodeSpec, FoldNodeNum> FOLD_NODE_SPECS = {{
    {"mirror_sub", NODE_VECTOR_MATH_SUBTRACT, true, false},
    {"mirror_abs", NODE_VECTOR_MATH_ABSOLUTE, false, false},
    /* `|uv - center| * direction + center`: the direction is +1, or -1 for the negative fold. */
    {"mirror_add", NODE_VECTOR_MATH_MULTIPLY_ADD, true, true},
    {"mirror_delta", NODE_VECTOR_MATH_SUBTRACT, true, false},
    {"mirror_mask", NODE_VECTOR_MATH_MULTIPLY, true, false},
    {"mirror_out", NODE_VECTOR_MATH_ADD, true, false},
    {"mirror_bias", NODE_VECTOR_MATH_ADD, true, false},
    {"mirror_sign", NODE_VECTOR_MATH_SIGN, false, false},
    {"mirror_side", NODE_VECTOR_MATH_MULTIPLY_ADD, true, true},
}};

/**
 * The Mirror fold of \a uv_out around \a center_socket, one chain for any set of folded axes: the
 * map is read through `uv + mask * (|uv - center| + center - uv)`, where \a mask is the folded
 * axes baked as constants (the folded axes are the chain's shape, the center is a value). Every
 * node is marked a mapping-chain node, so the value sync, the UV-reader predicate and the removal
 * see one chain. On failure nothing is left in \a tree and the result names nothing.
 *
 * #MappingChain::fold_out is the folded UV, #MappingChain::side_sign the per-texel side signs
 * `mask * sign(uv - center) + (1 - mask)` a tangent-space Normal multiplies by. They are the two
 * ends of the chain and are handed out as such, so which one a caller reads is never a matter of
 * node order.
 */
static MappingChain mapping_fold_nodes_add(bNodeTree &tree,
                                           bNode &uv_node,
                                           bNodeSocket &uv_out,
                                           bNode &center_node,
                                           bNodeSocket &center_socket,
                                           const int16_t mirror_axes)
{
  const bool fold_u = (mirror_axes & MA_PAINT_LAYER_MAPPING_MIRROR_U) != 0;
  const bool fold_v = (mirror_axes & MA_PAINT_LAYER_MAPPING_MIRROR_V) != 0;
  const bool negative_u = fold_u && (mirror_axes & MA_PAINT_LAYER_MAPPING_MIRROR_U_NEGATIVE) != 0;
  const bool negative_v = fold_v && (mirror_axes & MA_PAINT_LAYER_MAPPING_MIRROR_V_NEGATIVE) != 0;
  const float mask[3] = {fold_u ? 1.0f : 0.0f, fold_v ? 1.0f : 0.0f, 0.0f};
  const float inv_mask[3] = {fold_u ? 0.0f : 1.0f, fold_v ? 0.0f : 1.0f, 1.0f};
  /* The fold's direction per axis (the negative fold's derivative is the positive one's negated,
   * so the same signs also turn the Normal's side sign). */
  const float direction[3] = {negative_u ? -1.0f : 1.0f, negative_v ? -1.0f : 1.0f, 1.0f};
  const float side_scale[3] = {
      fold_u ? direction[0] : 0.0f, fold_v ? direction[1] : 0.0f, 0.0f};
  /**
   * A fraction of a texel added to `uv - center` before the sign. SIGN reads zero exactly at the
   * center, while #BKE_paint_layers_mapping_mirror_side and the compute shader read the side as
   * "+1 at and beyond". The bias puts the texel row on the fold line on the same side in all
   * three, which is what a mirrored Normal needs.
   */
  const float side_bias[3] = {
      BKE_PAINT_LAYERS_MIRROR_SIDE_BIAS, BKE_PAINT_LAYERS_MIRROR_SIDE_BIAS, 0.0f};

  std::array<bNode *, FoldNodeNum> nodes = {};
  const auto remove_made = [&]() {
    for (bNode *made : nodes) {
      if (made != nullptr) {
        bke::node_remove_node(nullptr, tree, *made, true, false);
      }
    }
  };
  for (const int i : IndexRange(FoldNodeNum)) {
    nodes[i] = bke::node_add_node(nullptr, tree, "ShaderNodeVectorMath"_ustr);
    if (nodes[i] == nullptr) {
      remove_made();
      return {};
    }
    nodes[i]->custom1 = FOLD_NODE_SPECS[i].operation;
    prop_string_set(nodes[i]->prop, MAPPING_CHAIN_PROP, FOLD_NODE_SPECS[i].tag);
  }

  const auto socket_a = [&](const FoldNode node) { return socket_in(*nodes[node], "Vector"); };
  const auto socket_b = [&](const FoldNode node) { return socket_in(*nodes[node], "Vector_001"); };
  const auto socket_c = [&](const FoldNode node) { return socket_in(*nodes[node], "Vector_002"); };
  const auto socket_out_of = [&](const FoldNode node) { return socket_out(*nodes[node], "Vector"); };
  const auto write_const = [&](bNodeSocket *socket, const float value[3]) {
    if (socket != nullptr && socket->default_value != nullptr) {
      copy_v3_v3(static_cast<bNodeSocketValueVector *>(socket->default_value)->value, value);
    }
  };
  /* Check the sockets the table promises before anything is wired, so a renamed socket fails here
   * rather than halfway through the chain. */
  for (const int i : IndexRange(FoldNodeNum)) {
    if (socket_a(FoldNode(i)) == nullptr || socket_out_of(FoldNode(i)) == nullptr ||
        (FOLD_NODE_SPECS[i].reads_b && socket_b(FoldNode(i)) == nullptr) ||
        (FOLD_NODE_SPECS[i].reads_c && socket_c(FoldNode(i)) == nullptr))
    {
      remove_made();
      return {};
    }
  }

  /* The folded axes ride the constants of the MULTIPLY and the MULTIPLY_ADD, so one chain shape
   * serves every combination and the center stays the only value. */
  write_const(socket_b(FoldMask), mask);
  write_const(socket_b(FoldBias), side_bias);
  write_const(socket_b(FoldAdd), direction);
  write_const(socket_b(FoldSide), side_scale);
  write_const(socket_c(FoldSide), inv_mask);

  bke::node_add_link(tree, uv_node, uv_out, *nodes[FoldSub], *socket_a(FoldSub));
  bke::node_add_link(tree, center_node, center_socket, *nodes[FoldSub], *socket_b(FoldSub));
  bke::node_add_link(tree, *nodes[FoldSub], *socket_out_of(FoldSub), *nodes[FoldAbs],
                     *socket_a(FoldAbs));
  bke::node_add_link(tree, *nodes[FoldAbs], *socket_out_of(FoldAbs), *nodes[FoldAdd],
                     *socket_a(FoldAdd));
  bke::node_add_link(tree, center_node, center_socket, *nodes[FoldAdd], *socket_c(FoldAdd));
  bke::node_add_link(tree, *nodes[FoldAdd], *socket_out_of(FoldAdd), *nodes[FoldDelta],
                     *socket_a(FoldDelta));
  bke::node_add_link(tree, uv_node, uv_out, *nodes[FoldDelta], *socket_b(FoldDelta));
  bke::node_add_link(tree, *nodes[FoldDelta], *socket_out_of(FoldDelta), *nodes[FoldMask],
                     *socket_a(FoldMask));
  bke::node_add_link(tree, uv_node, uv_out, *nodes[FoldOut], *socket_a(FoldOut));
  bke::node_add_link(tree, *nodes[FoldMask], *socket_out_of(FoldMask), *nodes[FoldOut],
                     *socket_b(FoldOut));

  bke::node_add_link(tree, *nodes[FoldSub], *socket_out_of(FoldSub), *nodes[FoldBias],
                     *socket_a(FoldBias));
  bke::node_add_link(tree, *nodes[FoldBias], *socket_out_of(FoldBias), *nodes[FoldSign],
                     *socket_a(FoldSign));
  bke::node_add_link(tree, *nodes[FoldSign], *socket_out_of(FoldSign), *nodes[FoldSide],
                     *socket_a(FoldSide));

  MappingChain chain;
  for (bNode *node : nodes) {
    chain.fold_nodes.append(node);
  }
  chain.fold_out_node = nodes[FoldOut];
  chain.fold_out = socket_out_of(FoldOut);
  chain.side_sign = socket_out_of(FoldSide);
  chain.side_sign_node = nodes[FoldSide];
  return chain;
}

MappingChain mapping_chain_add(bNodeTree &tree,
                               bNode &uv_node,
                               bNodeSocket &uv_out,
                               bNode *values_node,
                               bNodeSocket *offset,
                               bNodeSocket *scale,
                               bNodeSocket *rotation,
                               bNode *center_node,
                               bNodeSocket *center_socket,
                               const int16_t mirror_axes)
{
  MappingChain chain;
  const auto discard_fold = [&]() {
    for (bNode *fold : chain.fold_nodes) {
      bke::node_remove_node(nullptr, tree, *fold, true, false);
    }
    chain.fold_nodes.clear();
  };
  bNode *uv_source = &uv_node;
  bNodeSocket *uv_source_out = &uv_out;
  if (center_node != nullptr && center_socket != nullptr && mirror_axes != 0) {
    chain = mapping_fold_nodes_add(tree, uv_node, uv_out, *center_node, *center_socket, mirror_axes);
    if (chain.fold_out == nullptr) {
      discard_fold();
      return {};
    }
    /* The transform reads the folded UV, never the side signs the Normal remap takes. */
    uv_source = chain.fold_out_node;
    uv_source_out = chain.fold_out;
  }
  bNode *rotate = bke::node_add_static_node(nullptr, tree, SH_NODE_VECTOR_ROTATE);
  bNode *mapping = bke::node_add_static_node(nullptr, tree, SH_NODE_MAPPING);
  bNodeSocket *rotate_vector = (rotate != nullptr) ? socket_in(*rotate, "Vector") : nullptr;
  bNodeSocket *rotate_rotation = (rotate != nullptr) ? socket_in(*rotate, "Rotation") : nullptr;
  bNodeSocket *rotate_out = (rotate != nullptr) ? socket_out(*rotate, "Vector") : nullptr;
  bNodeSocket *map_vector = (mapping != nullptr) ? socket_in(*mapping, "Vector") : nullptr;
  bNodeSocket *map_location = (mapping != nullptr) ? socket_in(*mapping, "Location") : nullptr;
  bNodeSocket *map_scale = (mapping != nullptr) ? socket_in(*mapping, "Scale") : nullptr;
  if (rotate_vector == nullptr || rotate_rotation == nullptr || rotate_out == nullptr ||
      map_vector == nullptr || map_location == nullptr || map_scale == nullptr)
  {
    if (rotate != nullptr) {
      bke::node_remove_node(nullptr, tree, *rotate, true, false);
    }
    if (mapping != nullptr) {
      bke::node_remove_node(nullptr, tree, *mapping, true, false);
    }
    discard_fold();
    return {};
  }
  /* A Vector Rotate in front of the Mapping node gives `offset + scale * (R * uv)`: the Mapping
   * node alone would scale first and shear the pattern when the scale is not uniform. Point
   * mapping keeps only the scale and the offset; the rotation is the rotate node's. */
  rotate->custom1 = NODE_VECTOR_ROTATE_TYPE_EULER_XYZ;
  mapping->custom1 = NODE_MAPPING_TYPE_POINT;
  prop_string_set(rotate->prop, MAPPING_CHAIN_PROP, "rotate");
  prop_string_set(mapping->prop, MAPPING_CHAIN_PROP, "mapping");
  bke::node_add_link(tree, *uv_source, *uv_source_out, *rotate, *rotate_vector);
  bke::node_add_link(tree, *rotate, *rotate_out, *mapping, *map_vector);
  if (values_node != nullptr) {
    if (offset != nullptr) {
      bke::node_add_link(tree, *values_node, *offset, *mapping, *map_location);
    }
    if (scale != nullptr) {
      bke::node_add_link(tree, *values_node, *scale, *mapping, *map_scale);
    }
    if (rotation != nullptr) {
      bke::node_add_link(tree, *values_node, *rotation, *rotate, *rotate_rotation);
    }
  }
  chain.rotate = rotate;
  chain.mapping = mapping;
  return chain;
}

bNodeSocket *normal_remap_nodes_add(bNodeTree &tree,
                                    bNode &color_node,
                                    bNodeSocket &color_socket,
                                    bNode *rotation_node,
                                    bNodeSocket *rotation,
                                    bNode *scale_node,
                                    bNodeSocket *scale,
                                    bNode *side_sign_node,
                                    bNodeSocket *side_sign,
                                    Vector<bNode *> &r_made,
                                    bNode *&r_encode)
{
  bNode *decode = bke::node_add_node(nullptr, tree, "ShaderNodeVectorMath"_ustr);
  bNode *sign = bke::node_add_node(nullptr, tree, "ShaderNodeVectorMath"_ustr);
  bNode *flip = bke::node_add_node(nullptr, tree, "ShaderNodeVectorMath"_ustr);
  bNode *rotate = bke::node_add_static_node(nullptr, tree, SH_NODE_VECTOR_ROTATE);
  bNode *encode = bke::node_add_node(nullptr, tree, "ShaderNodeVectorMath"_ustr);
  bNode *fold = (side_sign != nullptr && side_sign_node != nullptr) ?
                    bke::node_add_node(nullptr, tree, "ShaderNodeVectorMath"_ustr) :
                    nullptr;
  const std::array<bNode *, 6> created = {decode, sign, flip, rotate, encode, fold};
  const auto discard = [&]() -> bNodeSocket * {
    for (bNode *node : created) {
      if (node != nullptr) {
        bke::node_remove_node(nullptr, tree, *node, true, false);
      }
    }
    return nullptr;
  };
  if (decode == nullptr || sign == nullptr || flip == nullptr || rotate == nullptr ||
      encode == nullptr || (side_sign != nullptr && side_sign_node != nullptr && fold == nullptr))
  {
    return discard();
  }
  decode->custom1 = NODE_VECTOR_MATH_MULTIPLY_ADD;
  encode->custom1 = NODE_VECTOR_MATH_MULTIPLY_ADD;
  sign->custom1 = NODE_VECTOR_MATH_SIGN;
  flip->custom1 = NODE_VECTOR_MATH_MULTIPLY;
  if (fold != nullptr) {
    fold->custom1 = NODE_VECTOR_MATH_MULTIPLY;
  }
  /* The UVs go through `S * R`, so a tangent normal needs its covariant counterpart
   * `R^T * S`: flip by the sign of the scale (its magnitude does not turn a direction), then
   * rotate back. */
  rotate->custom1 = NODE_VECTOR_ROTATE_TYPE_EULER_XYZ;
  rotate->custom2 = 1; /* Invert: rotation undone. */
  const auto set_madd = [](bNode &node, const float multiplier, const float addend) {
    const char *names[2] = {"Vector_001", "Vector_002"};
    const float values[2] = {multiplier, addend};
    for (const int i : IndexRange(2)) {
      bNodeSocket *socket = socket_in(node, names[i]);
      if (socket != nullptr && socket->default_value != nullptr) {
        copy_v3_fl(static_cast<bNodeSocketValueVector *>(socket->default_value)->value, values[i]);
      }
    }
  };
  set_madd(*decode, 2.0f, -1.0f);
  set_madd(*encode, 0.5f, 0.5f);

  bNodeSocket *decode_in = socket_in(*decode, "Vector");
  bNodeSocket *decode_out = socket_out(*decode, "Vector");
  bNodeSocket *sign_in = socket_in(*sign, "Vector");
  bNodeSocket *sign_out = socket_out(*sign, "Vector");
  bNodeSocket *flip_a = socket_in(*flip, "Vector");
  bNodeSocket *flip_b = socket_in(*flip, "Vector_001");
  bNodeSocket *flip_out = socket_out(*flip, "Vector");
  bNodeSocket *rotate_in = socket_in(*rotate, "Vector");
  bNodeSocket *rotate_rotation = socket_in(*rotate, "Rotation");
  bNodeSocket *rotate_out = socket_out(*rotate, "Vector");
  bNodeSocket *encode_in = socket_in(*encode, "Vector");
  bNodeSocket *encode_out = socket_out(*encode, "Vector");
  if (decode_in == nullptr || decode_out == nullptr || sign_in == nullptr || sign_out == nullptr ||
      flip_a == nullptr || flip_b == nullptr || flip_out == nullptr || rotate_in == nullptr ||
      rotate_rotation == nullptr || rotate_out == nullptr || encode_in == nullptr ||
      encode_out == nullptr)
  {
    return discard();
  }
  /* The owner nodes come from the caller: a socket's own `owner_node()` needs a topology cache
   * that a tree under construction does not have. */
  if (rotation != nullptr && rotation_node != nullptr) {
    bke::node_add_link(tree, *rotation_node, *rotation, *rotate, *rotate_rotation);
  }
  if (scale != nullptr && scale_node != nullptr) {
    bke::node_add_link(tree, *scale_node, *scale, *sign, *sign_in);
  }
  else if (sign_in->default_value != nullptr) {
    /* An unlinked scale is the Mapping's identity default. */
    copy_v3_fl(static_cast<bNodeSocketValueVector *>(sign_in->default_value)->value, 1.0f);
  }
  bke::node_add_link(tree, color_node, color_socket, *decode, *decode_in);
  if (fold != nullptr) {
    /* The Mirror fold's side signs turn the component along each folded axis per texel, on the
     * side of the center the texel reads from. They act on the canvas axes, so they sit after the
     * rotation back: the UV transform is `S * R * fold`, and a direction goes through its inverse
     * `side * R^T * S^-1`. Before the rotation they would only agree at multiples of 90 degrees. */
    bNodeSocket *fold_a = socket_in(*fold, "Vector");
    bNodeSocket *fold_b = socket_in(*fold, "Vector_001");
    bNodeSocket *fold_out = socket_out(*fold, "Vector");
    if (fold_a == nullptr || fold_b == nullptr || fold_out == nullptr) {
      return discard();
    }
    bke::node_add_link(tree, *rotate, *rotate_out, *fold, *fold_a);
    bke::node_add_link(tree, *side_sign_node, *side_sign, *fold, *fold_b);
    bke::node_add_link(tree, *fold, *fold_out, *encode, *encode_in);
  }
  else {
    bke::node_add_link(tree, *rotate, *rotate_out, *encode, *encode_in);
  }
  bke::node_add_link(tree, *decode, *decode_out, *flip, *flip_a);
  bke::node_add_link(tree, *sign, *sign_out, *flip, *flip_b);
  bke::node_add_link(tree, *flip, *flip_out, *rotate, *rotate_in);
  /* Report only the nodes this call actually made. \a fold is null when the row folds nothing,
   * and every node is fully wired by now, so a caller can place and later remove the list as is. */
  for (bNode *node : created) {
    if (node != nullptr) {
      r_made.append(node);
    }
  }
  r_encode = encode;
  return encode_out;
}

bNodeSocket *normal_frame_tangent_nodes_add(bNodeTree &tree,
                                            bNode &color_node,
                                            bNodeSocket &color_socket,
                                            bNode *rotation_node,
                                            bNodeSocket *rotation,
                                            Vector<bNode *> &r_made,
                                            bNode *&r_encode)
{
  enum NodeIndex {
    Decode,
    RotateFrame,
    TangentDir,
    TangentNormal,
    VectorToWorldTangent,
    VectorToWorldNormal,
    Cross,
    NormT,
    NormN,
    DotX,
    DotY,
    DotZ,
    Combine,
    NormalizeVec,
    Encode,
    NumNodes,
  };
  const std::array<UString, NumNodes> names = {"ShaderNodeVectorMath"_ustr,
                                                    "ShaderNodeVectorRotate"_ustr,
                                                    "ShaderNodeTangent"_ustr,
                                                    "ShaderNodeNewGeometry"_ustr,
                                                    "ShaderNodeVectorTransform"_ustr,
                                                    "ShaderNodeVectorTransform"_ustr,
                                                    "ShaderNodeVectorMath"_ustr,
                                                    "ShaderNodeVectorMath"_ustr,
                                                    "ShaderNodeVectorMath"_ustr,
                                                    "ShaderNodeVectorMath"_ustr,
                                                    "ShaderNodeVectorMath"_ustr,
                                                    "ShaderNodeVectorMath"_ustr,
                                                    "ShaderNodeCombineXYZ"_ustr,
                                                    "ShaderNodeVectorMath"_ustr,
                                                    "ShaderNodeVectorMath"_ustr};
  std::array<bNode *, NumNodes> nodes = {};
  const auto discard = [&]() -> bNodeSocket * {
    for (bNode *node : nodes) {
      if (node != nullptr) {
        bke::node_remove_node(nullptr, tree, *node, true, false);
      }
    }
    return nullptr;
  };
  for (const int i : IndexRange(NumNodes)) {
    bNode *node = bke::node_add_node(nullptr, tree, names[i]);
    if (node == nullptr) {
      return discard();
    }
    nodes[i] = node;
  }
  nodes[Decode]->custom1 = NODE_VECTOR_MATH_MULTIPLY_ADD;
  nodes[RotateFrame]->custom1 = NODE_VECTOR_ROTATE_TYPE_EULER_XYZ;
  nodes[Cross]->custom1 = NODE_VECTOR_MATH_CROSS_PRODUCT;
  nodes[NormT]->custom1 = NODE_VECTOR_MATH_NORMALIZE;
  nodes[NormN]->custom1 = NODE_VECTOR_MATH_NORMALIZE;
  nodes[DotX]->custom1 = NODE_VECTOR_MATH_DOT_PRODUCT;
  nodes[DotY]->custom1 = NODE_VECTOR_MATH_DOT_PRODUCT;
  nodes[DotZ]->custom1 = NODE_VECTOR_MATH_DOT_PRODUCT;
  nodes[NormalizeVec]->custom1 = NODE_VECTOR_MATH_NORMALIZE;
  nodes[Encode]->custom1 = NODE_VECTOR_MATH_MULTIPLY_ADD;
  /* The surface tangent basis comes from the active render UV map (an empty uv_map reads that),
   * the same UV the bake's triangle gradient walks, both as world-space directions that go to the
   * shaded object's space through the transforms. */
  if (NodeShaderTangent *tangent_storage = static_cast<NodeShaderTangent *>(
          nodes[TangentDir]->storage))
  {
    tangent_storage->direction_type = SHD_TANGENT_UVMAP;
    tangent_storage->uv_map[0] = '\0';
  }
  if (NodeShaderVectTransform *tangent_transform = static_cast<NodeShaderVectTransform *>(
          nodes[VectorToWorldTangent]->storage))
  {
    tangent_transform->type = SHD_VECT_TRANSFORM_TYPE_VECTOR;
    tangent_transform->convert_from = SHD_VECT_TRANSFORM_SPACE_WORLD;
    tangent_transform->convert_to = SHD_VECT_TRANSFORM_SPACE_OBJECT;
  }
  if (NodeShaderVectTransform *normal_transform = static_cast<NodeShaderVectTransform *>(
          nodes[VectorToWorldNormal]->storage))
  {
    normal_transform->type = SHD_VECT_TRANSFORM_TYPE_NORMAL;
    normal_transform->convert_from = SHD_VECT_TRANSFORM_SPACE_WORLD;
    normal_transform->convert_to = SHD_VECT_TRANSFORM_SPACE_OBJECT;
  }
  {
    /* decode: `rgb * 2 - 1`, encode: `rgb * 0.5 + 0.5` — the same Multiply Add pairs
     * #normal_remap_nodes_add builds. */
    const auto set_madd = [&](const NodeIndex node, const float multiplier, const float addend) {
      const char *names_in[2] = {"Vector_001", "Vector_002"};
      const float values[2] = {multiplier, addend};
      for (const int i : IndexRange(2)) {
        bNodeSocket *socket = socket_in(*nodes[node], names_in[i]);
        if (socket != nullptr && socket->default_value != nullptr) {
          copy_v3_fl(static_cast<bNodeSocketValueVector *>(socket->default_value)->value,
                     values[i]);
        }
      }
    };
    set_madd(Decode, 2.0f, -1.0f);
    set_madd(Encode, 0.5f, 0.5f);
  }
  const auto link = [&](const NodeIndex from, const char *from_name, const NodeIndex to,
                        const char *to_name) -> bool {
    bNodeSocket *from_socket = socket_out(*nodes[from], from_name);
    bNodeSocket *to_socket = socket_in(*nodes[to], to_name);
    if (from_socket == nullptr || to_socket == nullptr) {
      return false;
    }
    bke::node_add_link(tree, *nodes[from], *from_socket, *nodes[to], *to_socket);
    return true;
  };
  /* decode -> rotate (frame basis into the shaded object's space) -> dots -> combine -> normalize
   * -> encode. */
  if (!link(Decode, "Vector", RotateFrame, "Vector") ||
      !link(RotateFrame, "Vector", DotX, "Vector") ||
      !link(RotateFrame, "Vector", DotY, "Vector") ||
      !link(RotateFrame, "Vector", DotZ, "Vector") ||
      !link(DotX, "Value", Combine, "X") ||
      !link(DotY, "Value", Combine, "Y") ||
      !link(DotZ, "Value", Combine, "Z") ||
      !link(Combine, "Vector", NormalizeVec, "Vector") ||
      !link(NormalizeVec, "Vector", Encode, "Vector"))
  {
    return discard();
  }
  /* The tangent basis: tangent (world -> object), surface normal (world -> object), the
   * bitangent as the normal's cross with the tangent, the pair normalized. The dots read x along
   * the tangent, y along the bitangent, z along the surface normal. */
  if (!link(TangentDir, "Tangent", VectorToWorldTangent, "Vector") ||
      !link(VectorToWorldTangent, "Vector", NormT, "Vector") ||
      !link(TangentNormal, "Normal", VectorToWorldNormal, "Vector") ||
      !link(VectorToWorldNormal, "Vector", NormN, "Vector") ||
      !link(NormN, "Vector", Cross, "Vector") ||
      !link(NormT, "Vector", Cross, "Vector_001") ||
      !link(NormT, "Vector", DotX, "Vector_001") ||
      !link(Cross, "Vector", DotY, "Vector_001") ||
      !link(NormN, "Vector", DotZ, "Vector_001"))
  {
    return discard();
  }
  if (rotation != nullptr && rotation_node != nullptr) {
    bNodeSocket *rotate_rotation = socket_in(*nodes[RotateFrame], "Rotation");
    if (rotate_rotation == nullptr) {
      return discard();
    }
    bke::node_add_link(tree, *rotation_node, *rotation, *nodes[RotateFrame], *rotate_rotation);
  }
  bNodeSocket *decode_vector = socket_in(*nodes[Decode], "Vector");
  if (decode_vector == nullptr) {
    return discard();
  }
  bke::node_add_link(tree, color_node, color_socket, *nodes[Decode], *decode_vector);

  for (bNode *node : nodes) {
    r_made.append(node);
  }
  r_encode = nodes[Encode];
  return socket_out(*nodes[Encode], "Vector");
}

void mapping_input_relay(bNodeTree &tree,
                         bNode &group_input,
                         const bNodeTreeInterfaceSocket *from_iface,
                         bNode &instance,
                         const char *role)
{
  if (from_iface == nullptr || from_iface->identifier == nullptr || instance.id == nullptr ||
      GS(instance.id->name) != ID_NT)
  {
    return;
  }
  bNodeTree &child = *id_cast<bNodeTree *>(instance.id);
  const bNodeTreeInterfaceSocket *child_iface = source_group_mapping_input_find(child, role);
  if (child_iface == nullptr || child_iface->identifier == nullptr) {
    return;
  }
  bNodeSocket *from = bke::node_find_socket(
      group_input, SOCK_OUT, UString::from_ptr_noinline(from_iface->identifier));
  bNodeSocket *to = bke::node_find_socket(
      instance, SOCK_IN, UString::from_ptr_noinline(child_iface->identifier));
  if (from == nullptr || to == nullptr) {
    return;
  }
  for (const bNodeLink &link : tree.links) {
    if (link.tosock == to) {
      return;
    }
  }
  bke::node_add_link(tree, group_input, *from, instance, *to);
}

/** \} */

}  // namespace blender::bke::paint_layers
