/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * The root of the generated tree: the interface, one group per row, and the chain of those groups
 * for every channel the description wires. The nodes inside a row's group are built in
 * `paint_layers_generate_build_chain.cc`; a generator row's source is built in
 * `paint_layers_generate_build_generator.cc`.
 */

#include "BKE_paint_layers_generate.hh"

#include <array>
#include <atomic>
#include <utility>

#include "BLI_index_range.hh"
#include "BLI_listbase_iterator.hh"
#include "BLI_math_vector.h"
#include "BLI_math_constants.h"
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
#include "BKE_paint_layers_generator.hh"
#include "BKE_paint_layers_gradient.hh"
#include "BKE_paint_material_composite.hh"

#include "NOD_socket.hh"

#include "DNA_ID.h"
#include "DNA_material_types.h"
#include "DNA_node_tree_interface_types.h"
#include "DNA_node_types.h"
#include "DNA_scene_types.h"

#include "paint_layers_generate_build_intern.hh"
#include "paint_layers_generate_intern.hh"
#include "paint_layers_generate_layout.hh"
#include "paint_layers_intern.hh"
#include "paint_layers_kind.hh"

namespace blender {
namespace bke::paint_layers {

void refresh_layer_group(LayerGroup &group)
{
  if (group.tree == nullptr) {
    return;
  }
  if (group.group_input != nullptr) {
    nodes::update_node_declaration_and_sockets(*group.tree, *group.group_input);
  }
  if (group.group_output != nullptr) {
    nodes::update_node_declaration_and_sockets(*group.tree, *group.group_output);
  }
  if (group.instance != nullptr && group.parent_tree != nullptr) {
    nodes::update_node_declaration_and_sockets(*group.parent_tree, *group.instance);
  }
}

bNodeTreeInterfaceSocket *layer_group_socket_find(const LayerGroup &group,
                                                  const char *name,
                                                  const StringRef socket_type,
                                                  const bool input)
{
  if (group.tree == nullptr || name == nullptr) {
    return nullptr;
  }
  bNodeTreeInterfaceSocket *found = nullptr;
  group.tree->tree_interface.foreach_item([&](const bNodeTreeInterfaceItem &item) {
    if (item.item_type != NodeTreeInterfaceItemType::Socket) {
      return true;
    }
    const auto &socket = reinterpret_cast<const bNodeTreeInterfaceSocket &>(item);
    if (((socket.flag & NODE_INTERFACE_SOCKET_INPUT) != 0) != input) {
      return true;
    }
    if (socket.name != nullptr && STREQ(socket.name, name) && socket.socket_type != nullptr &&
        StringRef(socket.socket_type) == socket_type)
    {
      found = const_cast<bNodeTreeInterfaceSocket *>(&socket);
      return false;
    }
    return true;
  });
  return found;
}

bNodeTreeInterfaceSocket *layer_group_add_socket(LayerGroup &group,
                                                 const char *base,
                                                 const StringRef socket_type,
                                                 const NodeTreeInterfaceSocketFlag flag)
{
  /* Find before adding: a group whose interface was kept across a rebuild hands the same socket
   * back, so re-running the build never grows the interface with a duplicate. */
  if (bNodeTreeInterfaceSocket *existing = layer_group_socket_find(
          group, base, socket_type, (flag & NODE_INTERFACE_SOCKET_INPUT) != 0))
  {
    return existing;
  }
  char name[256];
  interface_name_unique(group.tree->tree_interface, base, name, sizeof(name));
  bNodeTreeInterfaceSocket *socket = group.tree->tree_interface.add_socket(
      name, "", socket_type, flag, nullptr);
  if (socket != nullptr) {
    refresh_layer_group(group);
  }
  return socket;
}

bNodeTreeInterfaceSocket *layer_group_value_input(LayerGroup &group,
                                                  const char *base,
                                                  const StringRef socket_type,
                                                  const char *role,
                                                  const bUUID &marker,
                                                  const int channel)
{
  bNodeTreeInterfaceSocket *socket = layer_group_add_socket(
      group, base, socket_type, NODE_INTERFACE_SOCKET_INPUT);
  if (socket == nullptr) {
    return nullptr;
  }
  uid_prop_set(socket->properties, INPUT_MARKER_PROP, marker);
  prop_string_set(socket->properties, INPUT_ROLE_PROP, role);
  prop_int_set(socket->properties, INPUT_CHANNEL_PROP, channel);
  return socket;
}

bNodeSocket *PaintLayersTreeBuilder::group_input_socket(
    const LayerGroup &group, const bNodeTreeInterfaceSocket &iface) const
{
  if (group.group_input == nullptr || iface.identifier == nullptr) {
    return nullptr;
  }
  return bke::node_find_socket(
      *group.group_input, SOCK_OUT, UString::from_ptr_noinline(iface.identifier));
}

/**
 * The name an effect's generated inputs carry: the row, the effect's kind label, and the effect
 * instance's marker. The marker keeps two effects of one kind on a row from sharing sockets (the
 * find-by-name reuse in #layer_group_add_socket would hand the first effect's socket to the
 * second, whose default write then clobbers the value the first effect's graph reads), while a
 * rebuild of the same effect still finds its own sockets again.
 */
static void effect_input_label(const char *layer_name,
                               const MaterialPaintLayer &effect,
                               const char *suffix,
                               char *r_name,
                               const size_t name_size)
{
  char marker[40];
  BLI_uuid_format(marker, effect.marker);
  if (suffix == nullptr || suffix[0] == '\0') {
    BLI_snprintf(
        r_name, name_size, "%s %s %s", layer_name, paint_layer_effect_label(effect), marker);
  }
  else {
    BLI_snprintf(r_name,
                 name_size,
                 "%s %s %s %s",
                 layer_name,
                 paint_layer_effect_label(effect),
                 suffix,
                 marker);
  }
}

/** Write a default into \a iface and into the instance socket that was built from it. */
template<typename SocketValueT, typename WriteFn>
static void group_input_default_write(const LayerGroup &group,
                                      bNodeTreeInterfaceSocket &iface,
                                      const WriteFn &write)
{
  if (iface.socket_data != nullptr) {
    write(*static_cast<SocketValueT *>(iface.socket_data));
  }
  /* The instance was declared before the value was known, and an unlinked group input reads the
   * default of the instance's own socket. */
  if (group.instance != nullptr && iface.identifier != nullptr) {
    bNodeSocket *socket = bke::node_find_socket(
        *group.instance, SOCK_IN, UString::from_ptr_noinline(iface.identifier));
    if (socket != nullptr && socket->default_value != nullptr) {
      write(*static_cast<SocketValueT *>(socket->default_value));
    }
  }
}

void group_input_default_set(const LayerGroup &group,
                             bNodeTreeInterfaceSocket &iface,
                             const float value)
{
  group_input_default_write<bNodeSocketValueFloat>(
      group, iface, [&](bNodeSocketValueFloat &socket_value) { socket_value.value = value; });
}

void group_input_default_set(const LayerGroup &group,
                             bNodeTreeInterfaceSocket &iface,
                             const float value[4])
{
  group_input_default_write<bNodeSocketValueRGBA>(
      group, iface, [&](bNodeSocketValueRGBA &socket_value) {
        copy_v4_v4(socket_value.value, value);
      });
}

void group_input_vector_default_set(const LayerGroup &group,
                                    bNodeTreeInterfaceSocket &iface,
                                    const float value[3])
{
  group_input_default_write<bNodeSocketValueVector>(
      group, iface, [&](bNodeSocketValueVector &socket_value) {
        copy_v3_v3(socket_value.value, value);
      });
}

void PaintLayersTreeBuilder::mapping_inputs_create(LayerGroup &group,
                                                   const MaterialPaintLayer &row,
                                                   const char *label)
{
  /* The one predicate the topology hash builds by, so the interface and the hash agree. A
   * projected row needs its frame values even when the 2D UV mapping itself is off. */
  const bool mapping = BKE_paint_layers_mapping_remaps(ma_, row);
  const bool projection = BKE_paint_layers_projection_applies(ma_, row);
  if (!mapping && !projection) {
    return;
  }
  if (mapping) {
    struct MappingInput {
      const char *suffix;
      const char *role;
      float value[3];
      Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> &store;
    };
    /* The mapping chain reads three Vectors: the offset in x, y; the scale in x, y; the angle in
     * z (fed to the Vector Rotate in front of the Mapping node). */
    float effective_offset[2];
    BKE_paint_layers_transform_effective_offset(row, effective_offset);
    const MappingInput inputs[3] = {
        {"Offset",
         ROLE_MAPPING_OFFSET,
         {effective_offset[0], effective_offset[1], 0.0f},
         mapping_offset_inputs_},
        {"Scale",
         ROLE_MAPPING_SCALE,
         {BKE_paint_layers_mapping_scale_normalize(row.mapping.scale[0]),
          BKE_paint_layers_mapping_scale_normalize(row.mapping.scale[1]),
          1.0f},
         mapping_scale_inputs_},
        {"Rotation",
         ROLE_MAPPING_ROTATION,
         {0.0f, 0.0f, row.mapping.rotation},
         mapping_rotation_inputs_},
    };
    for (const MappingInput &input : inputs) {
      char base[200];
      SNPRINTF(base, "%s Mapping %s", label, input.suffix);
      bNodeTreeInterfaceSocket *socket = layer_group_value_input(
          group, base, "NodeSocketVector", input.role, row.marker, -1);
      if (socket != nullptr) {
        group_input_vector_default_set(group, *socket, input.value);
        input.store.add(&row, socket);
      }
    }
  }
  if (projection) {
    const MaterialPaintLayerProjection &payload = *row.projection;
    /* The interface default is the value an instance starts with: the same effective extents the
     * value sync writes, so a rebuilt group does not flash the ignored inline size. */
    float effective_size[3];
    BKE_paint_layers_projection_size_effective(row, effective_size);
    float frame_normal[3];
    BKE_paint_layers_projection_normal_get(row, frame_normal);
    float initial_rotation[3];
    BKE_paint_layers_projection_frame_euler(frame_normal, payload.roll, initial_rotation);
    struct ProjectionVectorInput {
      const char *suffix;
      const char *role;
      float value[3];
      Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> &store;
    };
    const ProjectionVectorInput vector_inputs[3] = {
        {"Center", ROLE_PROJECTION_CENTER,
         {payload.center[0], payload.center[1], payload.center[2]}, projection_center_inputs_},
        {"Size",
         ROLE_PROJECTION_SIZE,
         {effective_size[0], effective_size[1], effective_size[2]},
         projection_size_inputs_},
        {"Rotation",
         ROLE_PROJECTION_ROTATION,
         {initial_rotation[0], initial_rotation[1], initial_rotation[2]},
         projection_rotation_inputs_},
    };
    for (const ProjectionVectorInput &input : vector_inputs) {
      char base[200];
      SNPRINTF(base, "%s Projection %s", label, input.suffix);
      bNodeTreeInterfaceSocket *socket = layer_group_value_input(
          group, base, "NodeSocketVector", input.role, row.marker, -1);
      if (socket != nullptr) {
        group_input_vector_default_set(group, *socket, input.value);
        input.store.add(&row, socket);
      }
    }
    struct ProjectionFloatInput {
      const char *suffix;
      const char *role;
      float value;
      Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> &store;
    };
    /* The depth toggle and the facing weight ride on the factor's always-built nodes, so a toggle
     * or a slider drag only syncs their values. */
    const ProjectionFloatInput float_inputs[3] = {
        {"Blend", ROLE_PROJECTION_BLEND, payload.blend, projection_blend_inputs_},
        {"Clip",
         ROLE_PROJECTION_CLIP,
         (payload.flag & MA_PAINT_LAYER_PROJECTION_CLIP) != 0 ? 1.0f : 0.0f,
         projection_clip_inputs_},
        {"Depth",
         ROLE_PROJECTION_DEPTH,
         (payload.flag & MA_PAINT_LAYER_PROJECTION_DEPTH) != 0 ? 1.0f : 0.0f,
         projection_depth_inputs_},
    };
    for (const ProjectionFloatInput &input : float_inputs) {
      char base[200];
      SNPRINTF(base, "%s Projection %s", label, input.suffix);
      bNodeTreeInterfaceSocket *socket = layer_group_value_input(
          group, base, "NodeSocketFloat", input.role, row.marker, -1);
      if (socket != nullptr) {
        group_input_default_set(group, *socket, input.value);
        input.store.add(&row, socket);
      }
    }
    struct ProjectionVector3Input {
      const char *suffix;
      const char *role;
      float value[3];
      Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> &store;
    };
    /* The facing weight's baked scale/offset/toggle and the world-space direction the world normal
     * reads against, plus the image-aspect fit: all synced without a rebuild. The direction is
     * unused while the row has no controller (the Vector Transform node names the shaded object
     * instead), but carrying it keeps the row group one shape. */
    const ProjectionVector3Input factor_inputs[4] = {
        {"Facing", ROLE_PROJECTION_FACING, {1.0f, 0.0f, 0.0f}, projection_facing_inputs_},
        {"Facing Direction",
         ROLE_PROJECTION_FACING_DIR,
         {0.0f, 0.0f, 1.0f},
         projection_facing_dir_inputs_},
        {"Aspect", ROLE_PROJECTION_ASPECT, {1.0f, 1.0f, 1.0f}, projection_aspect_inputs_},
        {"Tiling", ROLE_PROJECTION_TILING, {1.0f, 1.0f, 1.0f}, projection_tiling_inputs_},
    };
    for (const ProjectionVector3Input &input : factor_inputs) {
      char base[200];
      SNPRINTF(base, "%s Projection %s", label, input.suffix);
      bNodeTreeInterfaceSocket *socket = layer_group_value_input(
          group, base, "NodeSocketVector", input.role, row.marker, -1);
      if (socket != nullptr) {
        group_input_vector_default_set(group, *socket, input.value);
        input.store.add(&row, socket);
      }
    }
  }
  /* The fold center rides the group's inputs the same way, while the folded axes themselves are
   * the chain's shape and never a value. */
  if (BKE_paint_layers_mapping_mirror_applies(ma_, row)) {
    char base[200];
    SNPRINTF(base, "%s Mapping Mirror Center", label);
    bNodeTreeInterfaceSocket *socket = layer_group_value_input(group,
                                                               base,
                                                               "NodeSocketVector",
                                                               ROLE_MAPPING_MIRROR_CENTER,
                                                               row.marker,
                                                               -1);
    if (socket != nullptr) {
      const float value[3] = {row.mapping.mirror_center[0], row.mapping.mirror_center[1], 0.0f};
      group_input_vector_default_set(group, *socket, value);
      mapping_mirror_center_inputs_.add(&row, socket);
    }
  }
}

bNode *PaintLayersTreeBuilder::uv_coordinate_ensure(bNodeTree &tree)
{
  /* One source per tree: every Mapping of the group reads the same `UV` output. */
  for (bNode &node : tree.nodes) {
    if (node.type_legacy == SH_NODE_TEX_COORD) {
      return &node;
    }
  }
  bNode *coord = bke::node_add_static_node(nullptr, tree, SH_NODE_TEX_COORD);
  if (coord != nullptr) {
    grid_.place_extra(*coord);
  }
  return coord;
}

/** The socket of \a group_input that stands for \a iface, or null. */
static bNodeSocket *mapping_group_input_socket(bNode *group_input,
                                               const bNodeTreeInterfaceSocket *const *iface)
{
  if (group_input == nullptr || iface == nullptr || *iface == nullptr ||
      (*iface)->identifier == nullptr)
  {
    return nullptr;
  }
  return bke::node_find_socket(
      *group_input, SOCK_OUT, UString::from_ptr_noinline((*iface)->identifier));
}

NodeOutput PaintLayersTreeBuilder::input_transforms_source_ensure(
    bNodeTree &tree, const MaterialPaintLayer &row, Vector<bNode *> &r_nodes)
{
  bNode *coord = this->uv_coordinate_ensure(tree);
  bNodeSocket *uv = (coord != nullptr) ? socket_out(*coord, "UV") : nullptr;
  if (coord == nullptr || uv == nullptr) {
    return {};
  }
  NodeOutput source = {coord, uv};
  /* The effects first, in the list's order: the one closest to the coordinate is the one the
   * row's reads go through first, the order the CPU resample composes the same steps in. Each
   * chain reads the previous one's output, so a fold's side signs and a clip factor of a later
   * step are evaluated where that step's fold acts. */
  for (const MaterialPaintLayer *effect : BKE_paint_layers_active_uv_transform_effects(ma_, row)) {
    /* The chain starts from the previous effect's output, not from the raw coordinate: without it
     * every effect would restart from the UV and only the last one would show. */
    bNode *mapping = this->mapping_node_ensure(tree, *effect, r_nodes, &source);
    if (mapping == nullptr) {
      continue;
    }
    bNodeSocket *out = socket_out(*mapping, "Vector");
    if (out == nullptr) {
      continue;
    }
    source = {mapping, out};
  }
  return source;
}

bNode *PaintLayersTreeBuilder::mapping_node_ensure(bNodeTree &tree,
                                                   const MaterialPaintLayer &row,
                                                   Vector<bNode *> &r_nodes,
                                                   const NodeOutput *effect_source)
{
  if (!BKE_paint_layers_mapping_remaps(ma_, row)) {
    return nullptr;
  }
  if (bNode **found = mapping_nodes_.lookup_ptr(&row)) {
    return *found;
  }
  /* A transform effect builds from \a effect_source, the previous effect's output (the raw
   * coordinate for the first one); any other row builds from its transform effects' composed
   * output, so the row's own chain and the clip factor and the Normal remap read the same composed
   * UV every map of the row reads. */
  NodeOutput source = {nullptr, nullptr};
  if (paint_layer_kind_transforms_input(row)) {
    if (effect_source != nullptr) {
      source = *effect_source;
    }
    else {
      bNode *coord = this->uv_coordinate_ensure(tree);
      source = (coord != nullptr) ? NodeOutput{coord, socket_out(*coord, "UV")} : NodeOutput{};
    }
  }
  else {
    source = this->input_transforms_source_ensure(tree, row, r_nodes);
  }
  if (source.node == nullptr || source.socket == nullptr) {
    return nullptr;
  }
  /* The values ride the row group's inputs; an input missing here leaves the socket at its
   * identity default instead. */
  bNode *group_input = nullptr;
  for (bNode &node : tree.nodes) {
    if (node.is_group_input()) {
      group_input = &node;
      break;
    }
  }
  const auto value_socket =
      [&](Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> &inputs) {
        bNodeTreeInterfaceSocket *const *iface = inputs.lookup_ptr(&row);
        return mapping_group_input_socket(group_input, iface);
      };
  bNodeSocket *center_socket = value_socket(mapping_mirror_center_inputs_);
  const int16_t mirror_axes = (center_socket != nullptr) ?
                                  BKE_paint_layers_mapping_mirror_get(row) :
                                  int16_t(0);
  const MappingChain chain = mapping_chain_add(tree,
                                               *source.node,
                                               *source.socket,
                                               group_input,
                                               value_socket(mapping_offset_inputs_),
                                               value_socket(mapping_scale_inputs_),
                                               value_socket(mapping_rotation_inputs_),
                                               group_input,
                                               center_socket,
                                               mirror_axes);
  if (chain.mapping == nullptr) {
    return nullptr;
  }
  grid_.place_extra(*chain.mapping);
  grid_.place_extra(*chain.rotate);
  for (bNode *fold : chain.fold_nodes) {
    grid_.place_extra(*fold);
    r_nodes.append(fold);
  }
  mapping_nodes_.add(&row, chain.mapping);
  if (chain.side_sign != nullptr) {
    mapping_side_signs_.add(&row, {chain.side_sign_node, chain.side_sign});
  }
  r_nodes.append(chain.mapping);
  r_nodes.append(chain.rotate);
  return chain.mapping;
}

bool PaintLayersTreeBuilder::mapping_apply(bNodeTree &tree,
                                           const MaterialPaintLayer &row,
                                           bNode &map,
                                           Vector<bNode *> &r_nodes)
{
  const bool own = BKE_paint_layers_mapping_remaps(ma_, row);
  /* A row without a mapping of its own still reads through its transform effects: the composed
   * source is what its maps take instead. */
  const bool transforms = !own &&
                          !BKE_paint_layers_active_uv_transform_effects(ma_, row).is_empty();
  if (!own && !transforms) {
    return false;
  }
  bNodeSocket *vector = socket_in(map, "Vector");
  if (vector == nullptr) {
    return false;
  }
  bNodeSocket *source_out = nullptr;
  bNode *source_node = nullptr;
  if (own) {
    bNode *mapping = this->mapping_node_ensure(tree, row, r_nodes);
    if (mapping == nullptr) {
      return false;
    }
    source_node = mapping;
    source_out = socket_out(*mapping, "Vector");
  }
  else {
    const NodeOutput source = this->input_transforms_source_ensure(tree, row, r_nodes);
    source_node = source.node;
    source_out = source.socket;
  }
  if (source_out == nullptr) {
    return false;
  }
  if (NodeTexImage *storage = static_cast<NodeTexImage *>(map.storage)) {
    storage->extension = SHD_IMAGE_EXTENSION_REPEAT;
  }
  bke::node_add_link(tree, *source_node, *source_out, map, *vector);
  return true;
}

/** A Math node of \a operation placed on the grid; null when it cannot be made. */
static bNode *clip_math_add(bNodeTree &tree, layout::LayoutGrid &grid, const int operation);

bNode *PaintLayersTreeBuilder::content_crop_rect_mapping_add(bNodeTree &tree,
                                                            const float location[2],
                                                            const float scale[2],
                                                            bNode &map,
                                                            Vector<bNode *> &r_nodes)
{
  bNodeSocket *vector = socket_in(map, "Vector");
  if (vector == nullptr) {
    return nullptr;
  }
  bNode *mapping = bke::node_add_static_node(nullptr, tree, SH_NODE_MAPPING);
  if (mapping == nullptr) {
    return nullptr;
  }
  const auto fail = [&]() -> bNode * {
    bke::node_remove_node(nullptr, tree, *mapping, true, false);
    return nullptr;
  };
  bNodeSocket *mapping_vector = socket_in(*mapping, "Vector");
  bNodeSocket *location_socket = socket_in(*mapping, "Location");
  bNodeSocket *scale_socket = socket_in(*mapping, "Scale");
  bNodeSocket *mapping_out = socket_out(*mapping, "Vector");
  if (mapping_vector == nullptr || location_socket == nullptr || scale_socket == nullptr ||
      mapping_out == nullptr || location_socket->default_value == nullptr ||
      scale_socket->default_value == nullptr)
  {
    return fail();
  }
  mapping->custom1 = NODE_MAPPING_TYPE_POINT;
  auto *location_value = static_cast<bNodeSocketValueVector *>(location_socket->default_value);
  location_value->value[0] = location[0];
  location_value->value[1] = location[1];
  location_value->value[2] = 0.0f;
  auto *scale_value = static_cast<bNodeSocketValueVector *>(scale_socket->default_value);
  scale_value->value[0] = scale[0];
  scale_value->value[1] = scale[1];
  scale_value->value[2] = 1.0f;
  /* The crop composes the raw content UV. An unlinked Mapping Vector is not the UV but its
   * constant (0,0,0), which would make every cropped map sample one fixed point, so the Mapping
   * always reads the object's UV. */
  bNode *coord = this->uv_coordinate_ensure(tree);
  bNodeSocket *uv = (coord != nullptr) ? socket_out(*coord, "UV") : nullptr;
  if (uv == nullptr) {
    return fail();
  }
  bke::node_add_link(tree, *coord, *uv, *mapping, *mapping_vector);
  bke::node_remove_socket_links(tree, *vector);
  bNodeLink &crop_link = bke::node_add_link(tree, *mapping, *mapping_out, map, *vector);
  if (crop_link.fromsock != mapping_out || crop_link.tosock != vector) {
    bke::node_remove_link(&tree, crop_link);
    return fail();
  }
  if (NodeTexImage *storage = static_cast<NodeTexImage *>(map.storage)) {
    storage->extension = SHD_IMAGE_EXTENSION_CLIP;
  }
  grid_.place_extra(*mapping);
  r_nodes.append(mapping);
  return mapping;
}

bNode *PaintLayersTreeBuilder::content_crop_mapping_add(bNodeTree &tree,
                                                       const MaterialPaintLayer &row,
                                                       bNode &map,
                                                       Vector<bNode *> &r_nodes)
{
  /* The crop composes the raw content UV with the rectangle the map was stored for. A projection
   * or a transform effect addresses the map through coordinates of its own, so the rectangle no
   * longer says where its pixels sit; those rows read their maps uncropped. */
  if (BKE_paint_layers_projection_applies(ma_, row)) {
    return nullptr;
  }
  if (!BKE_paint_layers_active_uv_transform_effects(ma_, row).is_empty()) {
    return nullptr;
  }
  float rect[4];
  if (!BKE_paint_layers_content_rect_get(ma_, row, rect)) {
    return nullptr;
  }
  const float size_x = rect[2] - rect[0];
  const float size_y = rect[3] - rect[1];
  if (!(size_x > 0.0f) || !(size_y > 0.0f)) {
    return nullptr;
  }
  const float location[2] = {-rect[0] / size_x, -rect[1] / size_y};
  const float scale[2] = {1.0f / size_x, 1.0f / size_y};
  return this->content_crop_rect_mapping_add(tree, location, scale, map, r_nodes);
}

NodeOutput PaintLayersTreeBuilder::content_crop_mask_mapping_add(
    bNodeTree &tree, const float logical_rect[4], Vector<bNode *> &r_nodes)
{
  const float size_x = logical_rect[2] - logical_rect[0];
  const float size_y = logical_rect[3] - logical_rect[1];
  if (!(size_x > 0.0f) || !(size_y > 0.0f)) {
    return {};
  }
  /* The atlas branch's storage Mapping leaves its output in atlas UV, so the region test cannot
   * read it: this Mapping normalizes the *logical* rectangle to the unit square, fed by the same
   * object UV, and the unit-square test over its output is the region's logical footprint. */
  const float location[2] = {-logical_rect[0] / size_x, -logical_rect[1] / size_y};
  const float scale[2] = {1.0f / size_x, 1.0f / size_y};
  bNode *mapping = bke::node_add_static_node(nullptr, tree, SH_NODE_MAPPING);
  if (mapping == nullptr) {
    return {};
  }
  const auto fail = [&]() -> NodeOutput {
    bke::node_remove_node(nullptr, tree, *mapping, true, false);
    return {};
  };
  bNodeSocket *mapping_vector = socket_in(*mapping, "Vector");
  bNodeSocket *location_socket = socket_in(*mapping, "Location");
  bNodeSocket *scale_socket = socket_in(*mapping, "Scale");
  bNodeSocket *mapping_out = socket_out(*mapping, "Vector");
  if (mapping_vector == nullptr || location_socket == nullptr || scale_socket == nullptr ||
      mapping_out == nullptr || location_socket->default_value == nullptr ||
      scale_socket->default_value == nullptr)
  {
    return fail();
  }
  mapping->custom1 = NODE_MAPPING_TYPE_POINT;
  auto *location_value = static_cast<bNodeSocketValueVector *>(location_socket->default_value);
  location_value->value[0] = location[0];
  location_value->value[1] = location[1];
  location_value->value[2] = 0.0f;
  auto *scale_value = static_cast<bNodeSocketValueVector *>(scale_socket->default_value);
  scale_value->value[0] = scale[0];
  scale_value->value[1] = scale[1];
  scale_value->value[2] = 1.0f;
  bNode *coord = this->uv_coordinate_ensure(tree);
  bNodeSocket *uv = (coord != nullptr) ? socket_out(*coord, "UV") : nullptr;
  if (uv == nullptr) {
    return fail();
  }
  bke::node_add_link(tree, *coord, *uv, *mapping, *mapping_vector);
  grid_.place_extra(*mapping);
  r_nodes.append(mapping);
  return {mapping, mapping_out};
}

MapRead PaintLayersTreeBuilder::content_crop_apply_atlas(bNodeTree &tree,
                                                         const MaterialPaintLayer &row,
                                                         MapRead read,
                                                         Vector<bNode *> &r_nodes)
{
  /* Atlas branches place one atlas read per region and mask it by the region's logical footprint.
   * A projection or a transform effect addresses the map through coordinates of its own, and only
   * an Image Texture can be re-pointed region by region: the other map kinds read uncropped. */
  if (BKE_paint_layers_projection_applies(ma_, row)) {
    return read;
  }
  if (!BKE_paint_layers_active_uv_transform_effects(ma_, row).is_empty()) {
    return read;
  }
  if (read.node == nullptr || read.node->type_legacy != SH_NODE_TEX_IMAGE) {
    return read;
  }
  PaintLayerContentRegions regions;
  if (!BKE_paint_layers_content_regions_get(ma_, row, regions) ||
      regions.layout != MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS || regions.region_num < 1)
  {
    return read;
  }

  NodeOutput color_acc;
  NodeOutput alpha_acc;
  for (const int i : IndexRange(regions.region_num)) {
    const PaintLayerContentRegion &region = regions.regions[i];
    const float *logical = region.logical_rect;
    const float *storage = region.storage_rect;
    const float logical_size[2] = {logical[2] - logical[0], logical[3] - logical[1]};
    const float storage_size[2] = {storage[2] - storage[0], storage[3] - storage[1]};
    if (!(logical_size[0] > 0.0f) || !(logical_size[1] > 0.0f) ||
        !(storage_size[0] > 0.0f) || !(storage_size[1] > 0.0f))
    {
      return read;
    }

    /* Every region reads the same stored atlas; the first branch re-points the row's own map
     * node, the others get a copy of it. */
    bNode *image = read.node;
    if (i > 0) {
      Map<const bNodeSocket *, bNodeSocket *> socket_map;
      image = bke::node_copy_with_mapping(
          &tree, *read.node, 0, std::nullopt, std::nullopt, socket_map);
      if (image == nullptr) {
        return read;
      }
      grid_.place_extra(*image);
      r_nodes.append(image);
    }

    /* uv_storage = uv * S.size / R.size + (S.min - R.min * S.size / R.size): the logical
     * rectangle lands on the region's storage rectangle inside the atlas. */
    const float scale[2] = {storage_size[0] / logical_size[0],
                            storage_size[1] / logical_size[1]};
    const float location[2] = {storage[0] - logical[0] * scale[0],
                               storage[1] - logical[1] * scale[1]};
    if (this->content_crop_rect_mapping_add(tree, location, scale, *image, r_nodes) == nullptr) {
      return read;
    }
    /* The mask is the region's logical footprint, what the storage Mapping consumed. */
    const NodeOutput mask_mapped = this->content_crop_mask_mapping_add(tree, logical, r_nodes);
    if (mask_mapped.node == nullptr) {
      return read;
    }
    const NodeOutput inside = this->unit_inside_add(tree, mask_mapped, true, true, r_nodes);
    if (inside.node == nullptr || inside.socket == nullptr) {
      return read;
    }

    bNodeSocket *image_color = socket_out(*image, "Color");
    bNodeSocket *image_alpha = socket_out(*image, "Alpha");
    if (image_color == nullptr || image_alpha == nullptr) {
      return read;
    }

    /* alpha_i = map alpha x inside_i. */
    bNode *alpha_product = clip_math_add(tree, grid_, NODE_MATH_MULTIPLY);
    bNodeSocket *alpha_a = (alpha_product != nullptr) ? socket_in(*alpha_product, "Value") :
                                                        nullptr;
    bNodeSocket *alpha_b = (alpha_product != nullptr) ? socket_in(*alpha_product, "Value_001") :
                                                        nullptr;
    bNodeSocket *alpha_out = (alpha_product != nullptr) ? socket_out(*alpha_product, "Value") :
                                                          nullptr;
    if (alpha_product == nullptr || alpha_a == nullptr || alpha_b == nullptr ||
        alpha_out == nullptr)
    {
      return read;
    }
    bke::node_add_link(tree, *image, *image_alpha, *alpha_product, *alpha_a);
    bke::node_add_link(tree, *inside.node, *inside.socket, *alpha_product, *alpha_b);
    r_nodes.append(alpha_product);

    /* color_i = mix(black, map color, inside_i), the CPU's zero outside the region. */
    bNode *color_mix = mix_node_add(tree, MA_RAMP_BLEND, 0.0f, 0.0f);
    if (color_mix == nullptr) {
      return read;
    }
    grid_.place_extra(*color_mix);
    r_nodes.append(color_mix);
    bNodeSocket *color_factor = socket_in(*color_mix, "Factor_Float");
    bNodeSocket *color_a = socket_in(*color_mix, "A_Color");
    bNodeSocket *color_b = socket_in(*color_mix, "B_Color");
    bNodeSocket *color_out = socket_out(*color_mix, "Result_Color");
    if (color_factor == nullptr || color_a == nullptr || color_b == nullptr ||
        color_out == nullptr)
    {
      return read;
    }
    if (color_a->default_value != nullptr) {
      zero_v4(static_cast<bNodeSocketValueRGBA *>(color_a->default_value)->value);
    }
    bke::node_add_link(tree, *inside.node, *inside.socket, *color_mix, *color_factor);
    bke::node_add_link(tree, *image, *image_color, *color_mix, *color_b);

    if (color_acc.node == nullptr) {
      color_acc = {color_mix, color_out};
      alpha_acc = {alpha_product, alpha_out};
      continue;
    }

    /* The regions do not intersect, so the factor picks the one branch that covers the texel. */
    bNode *combined = mix_node_add(tree, MA_RAMP_BLEND, 0.0f, 0.0f);
    if (combined == nullptr) {
      return read;
    }
    grid_.place_extra(*combined);
    r_nodes.append(combined);
    bNodeSocket *combine_factor = socket_in(*combined, "Factor_Float");
    bNodeSocket *combine_a = socket_in(*combined, "A_Color");
    bNodeSocket *combine_b = socket_in(*combined, "B_Color");
    bNodeSocket *combine_out = socket_out(*combined, "Result_Color");
    if (combine_factor == nullptr || combine_a == nullptr || combine_b == nullptr ||
        combine_out == nullptr)
    {
      return read;
    }
    bke::node_add_link(tree, *inside.node, *inside.socket, *combined, *combine_factor);
    bke::node_add_link(tree, *color_acc.node, *color_acc.socket, *combined, *combine_a);
    bke::node_add_link(tree, *color_mix, *color_out, *combined, *combine_b);
    color_acc = {combined, combine_out};

    bNode *alpha_add = clip_math_add(tree, grid_, NODE_MATH_ADD);
    bNodeSocket *add_a = (alpha_add != nullptr) ? socket_in(*alpha_add, "Value") : nullptr;
    bNodeSocket *add_b = (alpha_add != nullptr) ? socket_in(*alpha_add, "Value_001") : nullptr;
    bNodeSocket *add_out = (alpha_add != nullptr) ? socket_out(*alpha_add, "Value") : nullptr;
    if (alpha_add == nullptr || add_a == nullptr || add_b == nullptr || add_out == nullptr) {
      return read;
    }
    bke::node_add_link(tree, *alpha_acc.node, *alpha_acc.socket, *alpha_add, *add_a);
    bke::node_add_link(tree, *alpha_product, *alpha_out, *alpha_add, *add_b);
    r_nodes.append(alpha_add);
    alpha_acc = {alpha_add, add_out};
  }

  if (color_acc.node == nullptr || alpha_acc.node == nullptr) {
    return read;
  }
  /* The combined colour Mix has no Alpha output; consumers must read read.alpha. */
  read.node = color_acc.node;
  read.color = color_acc;
  read.alpha = alpha_acc;
  return read;
}

/** A Math node of \a operation placed on the grid; null when it cannot be made. */
static bNode *clip_math_add(bNodeTree &tree, layout::LayoutGrid &grid, const int operation)
{
  bNode *node = bke::node_add_static_node(nullptr, tree, SH_NODE_MATH);
  if (node != nullptr) {
    node->custom1 = operation;
    grid.place_extra(*node);
  }
  return node;
}

MapRead PaintLayersTreeBuilder::content_crop_apply(bNodeTree &tree,
                                                   const MaterialPaintLayer &row,
                                                   MapRead read,
                                                   Vector<bNode *> &r_nodes)
{
  /* An atlas row reads one branch per region, not one crop of the whole map. The layout is
   * checked against the stored maps inside #content_crop_apply_atlas; this unchecked read only
   * decides which path to take, so a payload that no reader accepts falls back to the stage-A
   * crop below. */
  PaintLayerContentRegions regions;
  if (BKE_paint_layers_content_regions_get_unchecked(ma_, row, regions) &&
      regions.layout == MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS)
  {
    return this->content_crop_apply_atlas(tree, row, read, r_nodes);
  }
  bNode *mapping = this->content_crop_mapping_add(tree, row, *read.node, r_nodes);
  if (mapping == nullptr) {
    return read;
  }
  bNodeSocket *mapping_out = socket_out(*mapping, "Vector");
  if (mapping_out == nullptr) {
    return read;
  }
  /* The crop's Mapping already scales the rectangle to the unit square, so the unit-square test
   * over its output is exactly the stored rectangle. */
  const NodeOutput inside = this->unit_inside_add(
      tree, {mapping, mapping_out}, true, true, r_nodes);
  if (inside.node == nullptr || inside.socket == nullptr || read.alpha.node == nullptr ||
      read.alpha.socket == nullptr)
  {
    return read;
  }

  /* Alpha carries the row's coverage for a colour map, and the Normal channel's coverage too; a
   * zero here drops every texel the crop removed. */
  bNode *alpha_product = clip_math_add(tree, grid_, NODE_MATH_MULTIPLY);
  bNodeSocket *alpha_a = (alpha_product != nullptr) ? socket_in(*alpha_product, "Value") : nullptr;
  bNodeSocket *alpha_b = (alpha_product != nullptr) ? socket_in(*alpha_product, "Value_001") :
                                                      nullptr;
  bNodeSocket *alpha_out = (alpha_product != nullptr) ? socket_out(*alpha_product, "Value") :
                                                        nullptr;
  if (alpha_product != nullptr && alpha_a != nullptr && alpha_b != nullptr && alpha_out != nullptr) {
    bke::node_add_link(tree, *read.alpha.node, *read.alpha.socket, *alpha_product, *alpha_a);
    bke::node_add_link(tree, *inside.node, *inside.socket, *alpha_product, *alpha_b);
    read.alpha = {alpha_product, alpha_out};
    r_nodes.append(alpha_product);
  }

  /* The CPU resample writes zero RGBA outside a clipping read, and the tiled Image Texture's
   * missing-tile fallback is the magenta (1,0,1,1). Mixing the colour to black by the same factor
   * keeps the two paths equal; the alpha above is what actually removes the texel for a colour
   * channel, the colour matters for the data channels that read it without alpha as coverage. */
  bNode *mix = mix_node_add(tree, MA_RAMP_BLEND, 0.0f, 0.0f);
  if (mix != nullptr) {
    grid_.place_extra(*mix);
    bNodeSocket *factor = socket_in(*mix, "Factor_Float");
    bNodeSocket *a_color = socket_in(*mix, "A_Color");
    bNodeSocket *b_color = socket_in(*mix, "B_Color");
    bNodeSocket *result = socket_out(*mix, "Result_Color");
    if (factor != nullptr && a_color != nullptr && b_color != nullptr && result != nullptr &&
        read.color.node != nullptr && read.color.socket != nullptr)
    {
      /* The node's A_Color default is mid-grey; the mix must be toward transparent black instead,
       * so the result is `color * inside` and matches the CPU's zero outside. */
      if (a_color->default_value != nullptr) {
        zero_v4(static_cast<bNodeSocketValueRGBA *>(a_color->default_value)->value);
      }
      bke::node_add_link(tree, *inside.node, *inside.socket, *mix, *factor);
      bke::node_add_link(tree, *read.color.node, *read.color.socket, *mix, *b_color);
      read.color = {mix, result};
      r_nodes.append(mix);
    }
    else {
      bke::node_remove_node(nullptr, tree, *mix, true, false);
    }
  }
  return read;
}

NodeOutput PaintLayersTreeBuilder::mapping_clip_factor(bNodeTree &tree,
                                                       const MaterialPaintLayer &row,
                                                       Vector<bNode *> &r_nodes,
                                                       const bool create_mapping)
{
  bool repeat_u = true;
  bool repeat_v = true;
  BKE_paint_layers_mapping_wrap_axes(BKE_paint_layers_mapping_wrap_get(row), repeat_u, repeat_v);
  if ((repeat_u && repeat_v) || !BKE_paint_layers_mapping_remaps(ma_, row)) {
    return {};
  }
  if (const NodeOutput *cached = mapping_clip_masks_.lookup_ptr(&row)) {
    return *cached;
  }

  bNode *mapping = nullptr;
  if (bNode **found = mapping_nodes_.lookup_ptr(&row)) {
    mapping = *found;
  }
  else if (create_mapping) {
    mapping = this->mapping_node_ensure(tree, row, r_nodes);
  }
  if (mapping == nullptr) {
    return {};
  }
  const NodeOutput inside = this->mapping_clip_inside_add(
      tree, row, {mapping, socket_out(*mapping, "Vector")}, r_nodes);
  if (inside.node != nullptr) {
    mapping_clip_masks_.add(&row, inside);
  }
  return inside;
}

NodeOutput PaintLayersTreeBuilder::mapping_clip_inside_add(bNodeTree &tree,
                                                           const MaterialPaintLayer &row,
                                                           const NodeOutput mapped,
                                                           Vector<bNode *> &r_nodes)
{
  bool repeat_u = true;
  bool repeat_v = true;
  BKE_paint_layers_mapping_wrap_axes(BKE_paint_layers_mapping_wrap_get(row), repeat_u, repeat_v);
  if (repeat_u && repeat_v) {
    return {};
  }
  return this->unit_inside_add(tree, mapped, !repeat_u, !repeat_v, r_nodes);
}

NodeOutput PaintLayersTreeBuilder::unit_inside_add(bNodeTree &tree,
                                                   const NodeOutput mapped,
                                                   const bool clip_u,
                                                   const bool clip_v,
                                                   Vector<bNode *> &r_nodes)
{
  if (!clip_u && !clip_v) {
    return {};
  }
  /* An axis is inside the unit square exactly when `floor(a) == 0`; Compare with an epsilon of
   * one half reads that without a pair of range tests, the CPU's `0 <= a < 1`. Everything made
   * is kept apart until the factor is complete, so a failure leaves nothing behind. */
  Vector<bNode *> made;
  const auto fail = [&]() {
    for (bNode *node : made) {
      bke::node_remove_node(nullptr, tree, *node, true, false);
    }
    return NodeOutput{};
  };
  bNode *mapping = mapped.node;
  bNodeSocket *mapping_out = mapped.socket;
  if (mapping == nullptr || mapping_out == nullptr) {
    return {};
  }
  bNode *separate = bke::node_add_node(nullptr, tree, "ShaderNodeSeparateXYZ"_ustr);
  if (separate != nullptr) {
    made.append(separate);
  }
  bNodeSocket *separate_in = (separate != nullptr) ? socket_in(*separate, "Vector") : nullptr;
  if (mapping_out == nullptr || separate_in == nullptr) {
    return fail();
  }
  grid_.place_extra(*separate);
  bke::node_add_link(tree, *mapping, *mapping_out, *separate, *separate_in);
  const bool clipped[2] = {clip_u, clip_v};
  const char *axis_names[2] = {"X", "Y"};
  NodeOutput inside;
  for (const int axis : IndexRange(2)) {
    if (!clipped[axis]) {
      continue;
    }
    bNode *floor_node = clip_math_add(tree, grid_, NODE_MATH_FLOOR);
    if (floor_node != nullptr) {
      made.append(floor_node);
    }
    bNode *compare = clip_math_add(tree, grid_, NODE_MATH_COMPARE);
    if (compare != nullptr) {
      made.append(compare);
    }
    bNodeSocket *from = socket_out(*separate, axis_names[axis]);
    bNodeSocket *floor_in = (floor_node != nullptr) ? socket_in(*floor_node, "Value") : nullptr;
    bNodeSocket *floor_out = (floor_node != nullptr) ? socket_out(*floor_node, "Value") : nullptr;
    bNodeSocket *compare_in = (compare != nullptr) ? socket_in(*compare, "Value") : nullptr;
    bNodeSocket *compare_target = (compare != nullptr) ? socket_in(*compare, "Value_001") : nullptr;
    bNodeSocket *compare_epsilon = (compare != nullptr) ? socket_in(*compare, "Value_002") :
                                                          nullptr;
    bNodeSocket *compare_out = (compare != nullptr) ? socket_out(*compare, "Value") : nullptr;
    if (from == nullptr || floor_in == nullptr || floor_out == nullptr || compare_in == nullptr ||
        compare_target == nullptr || compare_epsilon == nullptr || compare_out == nullptr ||
        compare_target->default_value == nullptr || compare_epsilon->default_value == nullptr)
    {
      return fail();
    }
    static_cast<bNodeSocketValueFloat *>(compare_target->default_value)->value = 0.0f;
    static_cast<bNodeSocketValueFloat *>(compare_epsilon->default_value)->value = 0.5f;
    bke::node_add_link(tree, *separate, *from, *floor_node, *floor_in);
    bke::node_add_link(tree, *floor_node, *floor_out, *compare, *compare_in);
    if (inside.node == nullptr) {
      inside = {compare, compare_out};
      continue;
    }
    /* Both axes clip: inside is the product of the two tests. */
    bNode *both = clip_math_add(tree, grid_, NODE_MATH_MULTIPLY);
    if (both != nullptr) {
      made.append(both);
    }
    bNodeSocket *both_a = (both != nullptr) ? socket_in(*both, "Value") : nullptr;
    bNodeSocket *both_b = (both != nullptr) ? socket_in(*both, "Value_001") : nullptr;
    bNodeSocket *both_out = (both != nullptr) ? socket_out(*both, "Value") : nullptr;
    if (both_a == nullptr || both_b == nullptr || both_out == nullptr) {
      return fail();
    }
    bke::node_add_link(tree, *inside.node, *inside.socket, *both, *both_a);
    bke::node_add_link(tree, *compare, *compare_out, *both, *both_b);
    inside = {both, both_out};
  }
  if (inside.node == nullptr) {
    return fail();
  }
  for (bNode *node : made) {
    r_nodes.append(node);
  }
  return inside;
}

NodeOutput PaintLayersTreeBuilder::mapping_clip_alpha(bNodeTree &tree,
                                                      const MaterialPaintLayer &row,
                                                      const NodeOutput alpha,
                                                      Vector<bNode *> &r_nodes)
{
  const bool projection = BKE_paint_layers_projection_applies(ma_, row);
  if (alpha.node == nullptr || alpha.socket == nullptr ||
      (!projection && !BKE_paint_layers_mapping_remaps(ma_, row)))
  {
    return alpha;
  }
  /* A projected row clips on the frame, not on the UV square: its per-face UVs are not the
   * Mapping chain's input, so the UV factor would be meaningless here. The map's own extension
   * still handles the unit square. */
  const NodeOutput mask = projection ?
                              this->projection_clip_factor(tree, row, r_nodes) :
                              this->mapping_clip_factor(tree, row, r_nodes, false);
  if (mask.node == nullptr || mask.socket == nullptr) {
    return alpha;
  }

  bNode *product = clip_math_add(tree, grid_, NODE_MATH_MULTIPLY);
  bNodeSocket *product_a = (product != nullptr) ? socket_in(*product, "Value") : nullptr;
  bNodeSocket *product_b = (product != nullptr) ? socket_in(*product, "Value_001") : nullptr;
  bNodeSocket *product_out = (product != nullptr) ? socket_out(*product, "Value") : nullptr;
  if (product_a == nullptr || product_b == nullptr || product_out == nullptr) {
    if (product != nullptr) {
      bke::node_remove_node(nullptr, tree, *product, true, false);
    }
    return alpha;
  }
  bke::node_add_link(tree, *alpha.node, *alpha.socket, *product, *product_a);
  bke::node_add_link(tree, *mask.node, *mask.socket, *product, *product_b);
  r_nodes.append(product);
  return {product, product_out};
}

void PaintLayersTreeBuilder::nodes_discard(bNodeTree &tree, Span<bNode *> nodes)
{
  /* A removed Mapping or clip factor must not stay in the lookups, or a retry of the row would link
   * to freed memory. */
  Vector<const MaterialPaintLayer *> stale;
  for (const auto item : mapping_nodes_.items()) {
    if (nodes.contains(item.value)) {
      stale.append(item.key);
    }
  }
  for (const MaterialPaintLayer *row : stale) {
    mapping_nodes_.remove(row);
    mapping_side_signs_.remove(row);
  }
  stale.clear();
  for (const auto item : mapping_clip_masks_.items()) {
    if (nodes.contains(item.value.node)) {
      stale.append(item.key);
    }
  }
  for (const MaterialPaintLayer *row : stale) {
    mapping_clip_masks_.remove(row);
  }
  stale.clear();
  for (const auto item : projection_nodes_.items()) {
    const ProjectionNodes &projection = item.value;
    bool removed = nodes.contains(projection.tex_coord) || nodes.contains(projection.position) ||
                   nodes.contains(projection.normal) || nodes.contains(projection.clip) ||
                   nodes.contains(projection.tile_origin);
    for (int i = 0; i < 3 && !removed; i++) {
      removed = nodes.contains(projection.uv[i]) || nodes.contains(projection.weight[i]);
    }
    if (removed) {
      stale.append(item.key);
    }
  }
  for (const MaterialPaintLayer *row : stale) {
    projection_nodes_.remove(row);
  }
  for (bNode *node : nodes) {
    bke::node_remove_node(nullptr, tree, *node, true, false);
  }
}

NodeOutput PaintLayersTreeBuilder::normal_remap_add(bNodeTree &tree,
                                                    const MaterialPaintLayer &row,
                                                    const NodeOutput color,
                                                    Vector<bNode *> *r_nodes)
{
  bNode **found = mapping_nodes_.lookup_ptr(&row);
  if (found == nullptr || *found == nullptr || color.node == nullptr || color.socket == nullptr) {
    return color;
  }
  bNode &mapping = **found;
  /* Rotation and Scale come from the very sockets feeding the row's chain. Links are read from
   * the tree because `bNodeSocket::link` can be stale. The rotation feeds the Vector Rotate that
   * sits before the Mapping node, not the Mapping node itself. */
  const bNodeSocket *mapping_vector = socket_in(mapping, "Vector");
  const bNodeSocket *mapping_scale = socket_in(mapping, "Scale");
  bNode *chain_rotate = nullptr;
  for (bNodeLink &link : tree.links) {
    if (link.tosock == mapping_vector) {
      chain_rotate = link.fromnode;
    }
  }
  const bNodeSocket *mapping_rotation = (chain_rotate != nullptr) ?
                                            socket_in(*chain_rotate, "Rotation") :
                                            nullptr;
  NodeOutput rotation;
  NodeOutput scale;
  for (bNodeLink &link : tree.links) {
    if (link.tosock == mapping_rotation) {
      rotation = {link.fromnode, link.fromsock};
    }
    else if (link.tosock == mapping_scale) {
      scale = {link.fromnode, link.fromsock};
    }
  }
  bNode *side_sign_node = nullptr;
  bNodeSocket *side_sign = nullptr;
  if (const auto *sign_pair = mapping_side_signs_.lookup_ptr(&row)) {
    side_sign_node = sign_pair->first;
    side_sign = sign_pair->second;
  }

  Vector<bNode *> made;
  bNode *encode_node = nullptr;
  bNodeSocket *encoded = normal_remap_nodes_add(tree,
                                                *color.node,
                                                *color.socket,
                                                rotation.node,
                                                rotation.socket,
                                                scale.node,
                                                scale.socket,
                                                side_sign_node,
                                                side_sign,
                                                made,
                                                encode_node);
  if (encoded == nullptr) {
    return color;
  }
  for (bNode *node : made) {
    grid_.place_extra(*node);
    if (r_nodes != nullptr) {
      r_nodes->append(node);
    }
  }
  return {encode_node, encoded};
}

void PaintLayersTreeBuilder::generator_row_inputs_create(LayerGroup &group,
                                                         const MaterialPaintLayer &row,
                                                         const char *label)
{
  /* The line inputs a Gradient row reads and the generator inputs the parametric kinds read: the
   * pair every generating element (a row, an effect, a mask item) carries, so one call makes both.
   * Each is a no-op for the element that reads none of it -- a Gradient has no generator
   * parameters, a Noise no line. */
  this->gradient_line_inputs_create(group, row, label);
  this->generator_inputs_create(group, row, label);
}

void PaintLayersTreeBuilder::generator_inputs_create(LayerGroup &group,
                                                     const MaterialPaintLayer &row,
                                                     const char *label)
{
  if (paint_layer_generator_kind_of(row) == MA_PAINT_LAYER_GENERATOR_GRADIENT) {
    return;
  }
  /* The three vectors of the mapping chain in front of the pattern: the same rotate-then-scale-then
   * move the CPU evaluator applies, in the order the chain's own nodes read them. The turn travels as
   * radians, because that is what a Vector Rotate node turns by. */
  const float offset_value[3] = {paint_layer_kind_param_get(row, PAINT_LAYER_GEN_OFFSET_X),
                                 paint_layer_kind_param_get(row, PAINT_LAYER_GEN_OFFSET_Y),
                                 0.0f};
  const float scale_value[3] = {1.0f, paint_layer_generator_scale_y_ratio(row), 1.0f};
  const float rotation_value[3] = {
      0.0f,
      0.0f,
      DEG2RADF(paint_layer_kind_param_get(row, PAINT_LAYER_GEN_ROTATION))};
  struct PlacementInput {
    const float *value;
    const char *suffix;
    const char *role;
    Map<const MaterialPaintLayer *, bNodeTreeInterfaceSocket *> *store;
  };
  const PlacementInput placement[3] = {
      {offset_value, "Offset", ROLE_GENERATOR_OFFSET, &generator_offset_inputs_},
      {scale_value, "Scale", ROLE_GENERATOR_SCALE, &generator_scale_inputs_},
      {rotation_value, "Rotation", ROLE_GENERATOR_ROTATION, &generator_rotation_inputs_},
  };
  for (const PlacementInput &input : placement) {
    char base[200];
    SNPRINTF(base, "%s Generator %s", label, input.suffix);
    bNodeTreeInterfaceSocket *socket = layer_group_value_input(
        group, base, "NodeSocketVector", input.role, row.marker, -1);
    if (socket != nullptr) {
      group_input_vector_default_set(group, *socket, input.value);
      input.store->add(&row, socket);
    }
  }

  /* One float per parameter the pattern's node reads through a socket of its own, at its place in
   * the schema. The rest decide which nodes the build makes, so the topology hash reads them; a
   * socket the node's signature leaves out for the feature chosen now gets no input, because there
   * is nothing to link it to. */
  const PaintLayerKindInfo *kind = paint_layer_kind_of(row);
  if (kind == nullptr) {
    return;
  }
  for (const int i : IndexRange(kind->params_num)) {
    if (paint_layer_generator_param_is_placement(i)) {
      continue;
    }
    /* A value parameter without a node socket -- the compound noise's turn and offsets -- still
     * rides a row group input the build reads through its own transform nodes. */
    if (paint_layer_generator_param_socket(row, i) == nullptr &&
        !paint_layer_generator_param_is_value(row, i))
    {
      continue;
    }
    char base[200];
    SNPRINTF(base, "%s Generator %s", label, kind->params[i].label);
    /* The input is typed as the socket it feeds is: a vector or a color parameter links into a
     * vector or an RGBA socket, and a float input would be a link the tree refuses. */
    bNodeTreeInterfaceSocket *param = nullptr;
    switch (kind->params[i].type) {
      case PaintLayerKindParamType::Color: {
        param = layer_group_value_input(
            group, base, "NodeSocketColor", ROLE_PARAM, row.marker, -1);
        if (param != nullptr) {
          float color[4] = {0.0f, 0.0f, 0.0f, 1.0f};
          paint_layer_kind_param_color_get(row, i, color);
          group_input_default_set(group, *param, color);
        }
        break;
      }
      case PaintLayerKindParamType::Vector: {
        param = layer_group_value_input(
            group, base, "NodeSocketVector", ROLE_PARAM, row.marker, -1);
        if (param != nullptr) {
          float vector[3];
          paint_layer_kind_param_vector_get(row, i, vector);
          group_input_vector_default_set(group, *param, vector);
        }
        break;
      }
      default: {
        param = layer_group_value_input(
            group, base, "NodeSocketFloat", ROLE_PARAM, row.marker, -1);
        if (param != nullptr) {
          group_input_default_set(group, *param, paint_layer_kind_param_get(row, i));
        }
        break;
      }
    }
    if (param != nullptr) {
      prop_int_set(param->properties, INPUT_PARAM_PROP, i);
    }
    /* Kept even when null, so the builder sees the set is incomplete and builds nothing. */
    generator_param_inputs_.lookup_or_add_default(&row).add(i, param);
  }
}

void PaintLayersTreeBuilder::gradient_line_inputs_create(LayerGroup &group,
                                                         const MaterialPaintLayer &row,
                                                         const char *label)
{
  if (row.gradient == nullptr) {
    return;
  }
  char base[200];
  SNPRINTF(base, "%s Gradient Start", label);
  bNodeTreeInterfaceSocket *start = layer_group_value_input(
      group, base, "NodeSocketVector", ROLE_GRADIENT_START, row.marker, -1);
  if (start != nullptr) {
    const float value[3] = {row.gradient->start[0],
                            row.gradient->start[1],
                            BKE_paint_layers_gradient_line_z(*row.gradient, row.gradient->start[2])};
    group_input_vector_default_set(group, *start, value);
    gradient_start_inputs_.add(&row, start);
  }
  SNPRINTF(base, "%s Gradient End", label);
  bNodeTreeInterfaceSocket *end = layer_group_value_input(
      group, base, "NodeSocketVector", ROLE_GRADIENT_END, row.marker, -1);
  if (end != nullptr) {
    const float value[3] = {row.gradient->end[0],
                            row.gradient->end[1],
                            BKE_paint_layers_gradient_line_z(*row.gradient, row.gradient->end[2])};
    group_input_vector_default_set(group, *end, value);
    gradient_end_inputs_.add(&row, end);
  }
  SNPRINTF(base, "%s Gradient Midpoint", label);
  bNodeTreeInterfaceSocket *midpoint = layer_group_value_input(
      group, base, "NodeSocketFloat", ROLE_GRADIENT_MIDPOINT, row.marker, -1);
  if (midpoint != nullptr) {
    group_input_default_set(
        group, *midpoint, BKE_paint_layers_gradient_midpoint_effective(*row.gradient));
    gradient_midpoint_inputs_.add(&row, midpoint);
  }
  SNPRINTF(base, "%s Gradient Type", label);
  bNodeTreeInterfaceSocket *type = layer_group_value_input(
      group, base, "NodeSocketFloat", ROLE_GRADIENT_TYPE, row.marker, -1);
  if (type != nullptr) {
    group_input_default_set(group, *type, float(row.gradient->type));
    gradient_type_inputs_.add(&row, type);
  }
  SNPRINTF(base, "%s Gradient Repeat", label);
  bNodeTreeInterfaceSocket *repeat = layer_group_value_input(
      group, base, "NodeSocketFloat", ROLE_GRADIENT_REPEAT, row.marker, -1);
  if (repeat != nullptr) {
    group_input_default_set(group, *repeat, float(row.gradient->repeat));
    gradient_repeat_inputs_.add(&row, repeat);
  }
}

void PaintLayersTreeBuilder::create_value_inputs(LayerGroup &group,
                                                 const MaterialPaintLayer &layer)
{
  const char *layer_name = layer.name[0] != '\0' ? layer.name : "Layer";
  /* Set for a row built from a bake of its content alone: the map gives its colour and the alpha of
   * the row's own source, mapping and corrections are no inputs, while the mask and the opacity are.
   */
  bool substituted_content = false;
  /* The Height record's own scale, one input for the whole row: the height modes' chain multiplies
   * the record's distance from the neutral level by it, and a scale edit is then a value. A row
   * built from its bake lays the same chain over its baked map, so the input follows the bake. */
  if (BKE_paint_layers_channel_height_blend_effective(layer, PAINT_MATERIAL_CHANNEL_HEIGHT) !=
          MA_PAINT_LAYER_HEIGHT_BLEND_INHERIT &&
      (row_participates(ma_, layer, PAINT_MATERIAL_CHANNEL_HEIGHT) ||
       paint_layer_row_baked_channel(ma_, layer, PAINT_MATERIAL_CHANNEL_HEIGHT, nullptr)))
  {
    char base[200];
    SNPRINTF(base, "%s Height Scale", layer_name);
    bNodeTreeInterfaceSocket *scale = layer_group_value_input(
        group,
        base,
        "NodeSocketFloat",
        ROLE_HEIGHT_SCALE,
        layer.marker,
        PAINT_MATERIAL_CHANNEL_HEIGHT);
    if (scale != nullptr) {
      group_input_default_set(
          group,
          *scale,
          BKE_paint_layers_channel_height_scale(layer, PAINT_MATERIAL_CHANNEL_HEIGHT));
      height_scale_inputs_.add(&layer, scale);
    }
  }
  if (paint_layer_row_substituted(ma_, layer)) {
    /* A row whose bake holds its content alone keeps its mask, its opacity and its blend live over
     * the map, so its group is built as a live row's from here on -- only its own source, its
     * mapping and its corrections have no inputs, being what the bake exists to fold. */
    const bool content_bake = paint_layer_bake_scope(layer, false) ==
                              PaintLayerBakeScope::ContentOnly;
    /* A row built from its bake has one input per channel it has a map in: its opacity, live for a
     * content bake and the bare visibility for a bake of the whole row. Its own object mask is
     * applied by the nodes that read the object, not by an input. */
    for (const int channel : wired_channels_) {
      if (!paint_layer_row_baked_channel(ma_, layer, channel, nullptr)) {
        continue;
      }
      const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
          eMaterialPaintChannel(channel));
      char base[200];
      SNPRINTF(base, "%s %s Opacity", layer_name, info.ui_name);
      bNodeTreeInterfaceSocket *opacity = layer_group_value_input(
          group, base, "NodeSocketFloat", ROLE_OPACITY, layer.marker, channel);
      if (opacity != nullptr) {
        const float scale = forms_.lookup_default(&layer, {}).pass_through_scale;
        if (!content_bake) {
          prop_int_set(opacity->properties, INPUT_SUBSTITUTED_PROP, 1);
        }
        group_input_default_set(
            group,
            *opacity,
            paint_layer_row_opacity_input_value(layer, channel, scale, !content_bake));
        opacity_inputs_.lookup_or_add_default(&layer).add(channel, opacity);
      }
    }
    /* The alpha model input follows the row's participation, not only its baked channels: a channel
     * the bake has no map for still builds a row from the live description. */
    for (const int channel : wired_channels_) {
      if (row_participates(ma_, layer, channel)) {
        this->blend_mix_input_create(group, layer, channel, layer_name);
      }
    }
    if (!content_bake) {
      return;
    }
    substituted_content = true;
  }
  if (!substituted_content) {
    this->mapping_inputs_create(group, layer, layer_name);
  }
  const bool generates = paint_layer_kind_has_flag(layer, PAINT_LAYER_KIND_GENERATES) &&
                         !substituted_content;
  if (generates) {
    /* The gradient's line and shape are values of the row, shared by all of its channels. */
    this->generator_row_inputs_create(group, layer, layer_name);
  }
  for (const int channel : wired_channels_) {
    /* The channel values of a live row. A content bake samples its own map instead: its opacity
     * input was made above, and its colour needs no fill, no source and no mapping. */
    if (substituted_content || !row_participates(ma_, layer, channel)) {
      continue;
    }
    const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
        eMaterialPaintChannel(channel));
    char base[200];
    SNPRINTF(base, "%s %s Opacity", layer_name, info.ui_name);
    bNodeTreeInterfaceSocket *opacity = layer_group_value_input(
        group, base, "NodeSocketFloat", ROLE_OPACITY, layer.marker, channel);
    if (opacity != nullptr) {
      const float scale = forms_.lookup_default(&layer, {}).pass_through_scale;
      group_input_default_set(
          group, *opacity, paint_layer_row_opacity_input_value(layer, channel, scale, false));
      opacity_inputs_.lookup_or_add_default(&layer).add(channel, opacity);
    }
    /* The alpha model of the channel: a value, so a blend edit never rewires the alpha chain. */
    this->blend_mix_input_create(group, layer, channel, layer_name);

    if (generates) {
      /* Both a colour and a scalar channel read a ColorRamp built from the description; neither
       * needs a value input beyond the shared factor. */
      continue;
    }

    if (paint_layer_kind_has_flag(layer, PAINT_LAYER_KIND_READS_SOURCE)) {
      /* A Material row has no record: a plain value of its source is an input, filled from the
       * source and kept current by the value sync, so editing it in the source never rebuilds. */
      const PaintLayerMaterialSource source = paint_layer_material_channel_source(
          ma_, layer, channel);
      if (source.kind == PaintLayerMaterialSourceKind::LiveConstant) {
        SNPRINTF(base, "%s %s Source", layer_name, info.ui_name);
        bNodeTreeInterfaceSocket *live = layer_group_value_input(
            group, base, "NodeSocketColor", ROLE_LIVE_CONSTANT, layer.marker, channel);
        if (live != nullptr) {
          group_input_default_set(group, *live, source.constant);
          live_constant_inputs_.lookup_or_add_default(&layer).add(channel, live);
        }
      }
      continue;
    }
    const MaterialPaintLayerChannel *record = paint_layer_channel_find(layer, channel);
    /* An empty base builds a flat zero instead of its record's value, so it has no fill input. */
    if (record == nullptr || record->image != nullptr ||
        paint_layer_row_empty_base(ma_, layer, channel))
    {
      continue;
    }
    /* A channel with no map: its flat value is an input of the row, so a change to it is a value
     * and not a different shape of graph. */
    SNPRINTF(base, "%s %s", layer_name, info.ui_name);
    bNodeTreeInterfaceSocket *fill = layer_group_value_input(
        group, base, "NodeSocketColor", ROLE_FILL, layer.marker, channel);
    if (fill != nullptr) {
      group_input_default_set(group, *fill, record->value);
      fill_inputs_.lookup_or_add_default(&layer).add(channel, fill);
    }
    /* The constant's alpha is the content alpha the row lays, which the colour socket cannot hand
     * over: a scalar of its own, on the channels that track one. */
    if (BKE_paint_material_channel_tracks_content_alpha(eMaterialPaintChannel(channel))) {
      SNPRINTF(base, "%s %s Alpha", layer_name, info.ui_name);
      bNodeTreeInterfaceSocket *fill_alpha = layer_group_value_input(
          group, base, "NodeSocketFloat", ROLE_FILL_ALPHA, layer.marker, channel);
      if (fill_alpha != nullptr) {
        group_input_default_set(group, *fill_alpha, record->value[3]);
        fill_alpha_inputs_.lookup_or_add_default(&layer).add(channel, fill_alpha);
      }
    }
  }

  /* The coverage of a Material row: its source's Alpha, when that is a plain value, is an input of
   * the group like the colour values are. */
  if (paint_layer_kind_has_flag(layer, PAINT_LAYER_KIND_READS_SOURCE)) {
    const PaintLayerMaterialCoverage coverage = paint_layer_material_coverage_source(ma_, layer);
    bool any = false;
    for (const int channel : wired_channels_) {
      any |= row_participates(ma_, layer, channel);
    }
    if (any && coverage.kind == PaintLayerMaterialCoverageKind::LiveConstant) {
      char base[200];
      SNPRINTF(base, "%s Source Coverage", layer_name);
      bNodeTreeInterfaceSocket *live = layer_group_value_input(
          group, base, "NodeSocketFloat", ROLE_LIVE_COVERAGE, layer.marker, -1);
      if (live != nullptr) {
        group_input_default_set(group, *live, coverage.constant);
        live_coverage_inputs_.add(&layer, live);
      }
    }
  }

  /* A content correction has its own opacity per channel it lays in, and a Fill correction its
   * colour while it has no map there: an input like a Fill row's, so editing it is a value and not
   * a different shape. The colour's alpha is no input: a Fill covers by its opacity alone, so it
   * never reaches the graph. */
  /* A filter's parameters are inputs of the group, one set for all the channels it acts in: they
   * are values, so editing one is not a different shape of graph. */
  const auto filter_params_create = [&](const MaterialPaintLayer &filter, const bool mask_item) {
    const PaintLayerKindInfo *kind = paint_layer_kind_of(filter);
    if (!paint_layer_effect_is_filter(filter) || kind == nullptr || kind->params_num == 0) {
      return;
    }
    /* A filter in the mask works on its one coverage, in no channel. */
    bool acts = mask_item;
    for (const int channel : wired_channels_) {
      acts |= paint_layer_effect_filters(ma_, filter, channel);
    }
    for (int i = 0; acts && i < kind->params_num; i++) {
      /* A ramp is no scalar: the generator copies its band into a node, so an input for it would
       * be dead. It is the last parameter, so the indices of the others stay the schema's. The
       * curves' mapping is the same: the generator copies it into the node's storage. */
      if (ELEM(kind->params[i].type, PaintLayerKindParamType::Ramp, PaintLayerKindParamType::Curves))
      {
        continue;
      }
      if (kind->params[i].type == PaintLayerKindParamType::ColorBalance) {
        /* The balance is three vectors of values, not one float: the folded A, B and E triples,
         * each its own group input so an edit of one is a value and not a different graph. The
         * method lives in the payload, not in the graph — only the folded numbers reach the
         * MULTIPLY_ADD / MAXIMUM / POWER chain. A null payload folds the neutral one, the same
         * thing the ensure would allocate. */
        const MaterialPaintLayerColorBalance &source = paint_layer_color_balance_or_neutral(filter);
        float folded[PAINT_LAYER_COLOR_BALANCE_FOLDED_NUM];
        paint_layer_color_balance_fold(source, folded);
        for (const PaintLayerColorBalanceTriple &triple : PAINT_LAYER_COLOR_BALANCE_TRIPLES) {
          char base[200];
          effect_input_label(layer_name, filter, triple.suffix, base, sizeof(base));
          bNodeTreeInterfaceSocket *balance = layer_group_value_input(
              group, base, "NodeSocketVector", ROLE_COLOR_BALANCE, filter.marker, -1);
          if (balance != nullptr) {
            prop_int_set(balance->properties, INPUT_PARAM_PROP, triple.position);
            const float value[3] = {folded[triple.position],
                                    folded[triple.position + 1],
                                    folded[triple.position + 2]};
            group_input_vector_default_set(group, *balance, value);
          }
          /* Kept even when null, so the builder sees the set is incomplete and builds nothing. */
          effect_param_inputs_.lookup_or_add_default(&filter).append(balance);
        }
        continue;
      }
      if (kind->params[i].type == PaintLayerKindParamType::ChannelMixer) {
        /* The matrix is four vectors of values: the three rows and the constants, each its own
         * group input so an edit of one is a value and not a different graph. The monochrome switch
         * is folded into them (#paint_layer_channel_mixer_fold), so it gets no input of its own --
         * the Bool schema entry after this one is skipped below. A null payload folds the neutral
         * matrix, the same thing the ensure would allocate. */
        static const MaterialPaintLayerChannelMixer neutral = {};
        float folded[PAINT_LAYER_CHANNEL_MIXER_FOLDED_NUM];
        paint_layer_channel_mixer_fold(
            (filter.channel_mixer != nullptr) ? *filter.channel_mixer : neutral,
            paint_layer_kind_param_bool_get(filter, PAINT_LAYER_CHANNEL_MIXER_MONOCHROME),
            folded);
        for (const int vector_index : IndexRange(PAINT_LAYER_CHANNEL_MIXER_VECTOR_NUM)) {
          const PaintLayerChannelMixerVector &vector =
              PAINT_LAYER_CHANNEL_MIXER_VECTORS[vector_index];
          char base[200];
          effect_input_label(layer_name, filter, vector.suffix, base, sizeof(base));
          bNodeTreeInterfaceSocket *input = layer_group_value_input(
              group, base, "NodeSocketVector", ROLE_CHANNEL_MIXER, filter.marker, -1);
          if (input != nullptr) {
            prop_int_set(input->properties, INPUT_PARAM_PROP, vector.position);
            float value[3];
            paint_layer_channel_mixer_vector_get(folded, vector_index, value);
            group_input_vector_default_set(group, *input, value);
          }
          /* Kept even when null, so the builder sees the set is incomplete and builds nothing. */
          effect_param_inputs_.lookup_or_add_default(&filter).append(input);
        }
        continue;
      }
      if (kind->params[i].type == PaintLayerKindParamType::Bool &&
          filter.kind_subtype == MA_PAINT_LAYER_FILTER_CHANNEL_MIXER)
      {
        /* The Channel Mixer's monochrome: folded into the matrix inputs above, so an input of its
         * own would be dead. */
        continue;
      }
      char base[200];
      effect_input_label(layer_name, filter, kind->params[i].label, base, sizeof(base));
      bNodeTreeInterfaceSocket *param = layer_group_value_input(
          group, base, "NodeSocketFloat", ROLE_PARAM, filter.marker, -1);
      if (param != nullptr) {
        prop_int_set(param->properties, INPUT_PARAM_PROP, i);
        group_input_default_set(group, *param, paint_layer_kind_param_get(filter, i));
      }
      /* Kept even when null, so the builder sees the set is incomplete and builds nothing. */
      effect_param_inputs_.lookup_or_add_default(&filter).append(param);
    }
  };
  if (paint_layer_row_is_adjustment(layer)) {
    filter_params_create(layer, false);
  }
  /* The corrections of a content bake are inside the map the group samples, so they build no nodes
   * and get no inputs: their parameters reach the bake through the row's own properties. */
  if (!substituted_content) {
    for (const MaterialPaintLayer &effect : layer.effects) {
      /* A CPU-computed effect (a Blur, a Noise) is left out of the live graph (#correction_lay),
       * so it gets no inputs: its parameters and its opacity would be sockets nothing consumes,
       * dead weight in the interface and in the topology the hash is taken from. Its parameters
       * reach the bake and the effect cache through the row's system properties instead. */
      const bool cpu_computed = paint_layer_effect_is_cpu_computed(effect);
      /* A chain is laid by the row bake, not by the graph (#correction_lay has no chain case), so
       * its aggregate parameters would be inputs nothing consumes -- the same dead weight a
       * CPU-computed effect's sockets would be. */
      if (paint_layer_effect_is_chain(effect)) {
        continue;
      }
      /* One that owns its result (a bake of its own, on a row no bake can hold it for) is laid as
       * that map: only its opacity is an input, the toggle and the slider of a value. */
      const bool owns_result = cpu_computed && paint_layer_effect_owns_result(ma_, layer, effect);
      if (cpu_computed && !owns_result) {
        continue;
      }
      char effect_label[224];
      effect_input_label(layer_name, effect, nullptr, effect_label, sizeof(effect_label));
      bool effect_generates = false;
      if (!owns_result) {
        filter_params_create(effect, false);
        this->mapping_inputs_create(group, effect, effect_label);
        effect_generates = paint_layer_kind_has_flag(effect, PAINT_LAYER_KIND_GENERATES);
        if (effect_generates) {
          this->generator_row_inputs_create(group, effect, effect_label);
        }
      }
      for (const int channel : wired_channels_) {
        const bool filters = paint_layer_effect_filters(ma_, effect, channel);
        if (!filters && !paint_layer_effect_lays(ma_, effect, channel)) {
          continue;
        }
        if (owns_result && paint_layer_owned_effect_bake_map(ma_, effect, channel) == nullptr) {
          /* No result in this channel yet: the effect lays nothing there, so it gets no input. The
           * map appearing is topology (#paint_layers_layer_topology_hash), which rebuilds the group
           * with the input. */
          continue;
        }
        const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
            eMaterialPaintChannel(channel));
        char base[200];
        char suffix[96];
        SNPRINTF(suffix, "%s Opacity", info.ui_name);
        effect_input_label(layer_name, effect, suffix, base, sizeof(base));
        bNodeTreeInterfaceSocket *opacity = layer_group_value_input(
            group, base, "NodeSocketFloat", ROLE_OPACITY, effect.marker, channel);
        if (opacity != nullptr) {
          group_input_default_set(group,
                                  *opacity,
                                  BKE_paint_layers_channel_opacity_effective(effect, channel) *
                                      forms_.lookup_default(&effect, {}).pass_through_scale);
          effect_opacity_inputs_.lookup_or_add_default(&effect).add(channel, opacity);
        }
        if (filters) {
          /* A filter has no colour of its own: its opacity is its only input. */
          continue;
        }
        if (effect_generates) {
          /* Both a colour and a scalar channel read a ColorRamp built from the description,
           * exactly as a Gradient row's do. */
          continue;
        }
        if (paint_layer_kind_has_flag(effect, PAINT_LAYER_KIND_READS_SOURCE)) {
        /* A correction that reads a material has no record: a plain value of its source is an
         * input, as a Material row's is, filled from the source and kept current by the value
         * sync, so editing it in the source never rebuilds. */
          const PaintLayerMaterialSource source = paint_layer_material_channel_source(
              ma_, effect, channel);
          if (source.kind == PaintLayerMaterialSourceKind::LiveConstant) {
            SNPRINTF(suffix, "%s Source", info.ui_name);
            effect_input_label(layer_name, effect, suffix, base, sizeof(base));
            bNodeTreeInterfaceSocket *live = layer_group_value_input(
                group, base, "NodeSocketColor", ROLE_LIVE_CONSTANT, effect.marker, channel);
            if (live != nullptr) {
              group_input_default_set(group, *live, source.constant);
              live_constant_inputs_.lookup_or_add_default(&effect).add(channel, live);
            }
          }
          continue;
        }
        const MaterialPaintLayerChannel *record = paint_layer_channel_find(effect, channel);
        if (!paint_layer_kind_has_flag(effect, PAINT_LAYER_KIND_FLAT_VALUE) ||
            record->image != nullptr)
        {
          continue;
        }
        effect_input_label(layer_name, effect, info.ui_name, base, sizeof(base));
        bNodeTreeInterfaceSocket *fill = layer_group_value_input(
            group, base, "NodeSocketColor", ROLE_FILL, effect.marker, channel);
        if (fill != nullptr) {
          group_input_default_set(group, *fill, record->value);
          fill_inputs_.lookup_or_add_default(&effect).add(channel, fill);
        }
      }
      if (paint_layer_kind_has_flag(effect, PAINT_LAYER_KIND_READS_SOURCE)) {
        /* The transparency of the source, when a plain value, is one input for all the channels
         * the correction lays in. */
        bool lays = false;
        for (const int channel : wired_channels_) {
          lays |= paint_layer_effect_lays(ma_, effect, channel);
        }
        const PaintLayerMaterialCoverage coverage = paint_layer_material_coverage_source(ma_,
                                                                                         effect);
        if (lays && coverage.kind == PaintLayerMaterialCoverageKind::LiveConstant) {
          char base[200];
          effect_input_label(layer_name, effect, "Source Coverage", base, sizeof(base));
          bNodeTreeInterfaceSocket *live = layer_group_value_input(
              group, base, "NodeSocketFloat", ROLE_LIVE_COVERAGE, effect.marker, -1);
          if (live != nullptr) {
            group_input_default_set(group, *live, coverage.constant);
            live_coverage_inputs_.add(&effect, live);
          }
        }
      }
    }
  }

  /* The base mask is one for every channel of the row, so its inputs exist once per group. */
  if (const MaterialPaintLayer *mask = BKE_paint_layers_mask_base(layer)) {
    char base[200];
    SNPRINTF(base, "%s Mask", layer_name);
    this->mapping_inputs_create(group, *mask, base);
    SNPRINTF(base, "%s Mask Opacity", layer_name);
    bNodeTreeInterfaceSocket *opacity = layer_group_value_input(
        group, base, "NodeSocketFloat", ROLE_MASK_OPACITY, layer.marker, -1);
    if (opacity != nullptr) {
      group_input_default_set(group, *opacity, BKE_paint_layers_effective_opacity(*mask));
      mask_opacity_inputs_.add(&layer, opacity);
    }
    SNPRINTF(base, "%s Mask Contrast", layer_name);
    bNodeTreeInterfaceSocket *contrast = layer_group_value_input(
        group, base, "NodeSocketFloat", ROLE_MASK_CONTRAST, layer.marker, -1);
    if (contrast != nullptr) {
      group_input_default_set(group, *contrast, BKE_paint_layers_mask_contrast_get(*mask));
      mask_contrast_inputs_.add(mask, contrast);
    }
    SNPRINTF(base, "%s Mask Enabled", layer_name);
    bNodeTreeInterfaceSocket *enabled = layer_group_value_input(
        group, base, "NodeSocketFloat", ROLE_MASK_ENABLED, layer.marker, -1);
    if (enabled != nullptr) {
      group_input_default_set(
          group, *enabled, (mask->flag & MA_PAINT_LAYER_ENABLED) != 0 ? 1.0f : 0.0f);
      mask_enabled_inputs_.add(&layer, enabled);
    }
    const MaterialPaintLayerChannel *record = paint_layer_channel_find(
        *mask, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
    if (record != nullptr && record->image == nullptr) {
      /* A map is read by an Image Texture; the constant is only an input while there is none. */
      SNPRINTF(base, "%s Mask", layer_name);
      bNodeTreeInterfaceSocket *value = layer_group_value_input(
          group, base, "NodeSocketFloat", ROLE_MASK_VALUE, layer.marker, -1);
      if (value != nullptr) {
        group_input_default_set(group, *value, paint_layer_mask_constant(*record));
        mask_value_inputs_.add(&layer, value);
      }
    }
  }

  /* A mask correction has an opacity of its own and, while it has no map, its grey: inputs like the
   * base's, named by the correction's marker so the value sync finds the item they belong to. */
  for (const MaterialPaintLayer &item : layer.mask_stack) {
    if ((item.flag & MA_PAINT_LAYER_MASK_BASE) != 0 || !paint_layer_mask_item_lays(ma_, item)) {
      continue;
    }
    const MaterialPaintLayerChannel *record = paint_layer_channel_find(
        item, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
    const char *item_name = item.name[0] != '\0' ? item.name : "Mask Correction";
    char base[200];
    SNPRINTF(base, "%s %s Opacity", layer_name, item_name);
    bNodeTreeInterfaceSocket *opacity = layer_group_value_input(
        group, base, "NodeSocketFloat", ROLE_MASK_OPACITY, item.marker, -1);
    if (opacity != nullptr) {
      group_input_default_set(group, *opacity, BKE_paint_layers_effective_opacity(item));
      mask_opacity_inputs_.add(&item, opacity);
    }
    SNPRINTF(base, "%s %s Contrast", layer_name, item_name);
    bNodeTreeInterfaceSocket *contrast = layer_group_value_input(
        group, base, "NodeSocketFloat", ROLE_MASK_CONTRAST, item.marker, -1);
    if (contrast != nullptr) {
      group_input_default_set(group, *contrast, BKE_paint_layers_mask_contrast_get(item));
      mask_contrast_inputs_.add(&item, contrast);
    }
    filter_params_create(item, true);
    SNPRINTF(base, "%s %s", layer_name, item_name);
    this->mapping_inputs_create(group, item, base);
    const bool item_generates = paint_layer_kind_has_flag(item, PAINT_LAYER_KIND_GENERATES);
    if (item_generates) {
      this->generator_row_inputs_create(group, item, item_name);
    }
    if (paint_layer_kind_has_flag(item, PAINT_LAYER_KIND_READS_SOURCE)) {
      /* A mask correction that reads a material has no record: a plain value of its source's Base
       * Color is an input, and so is a plain transparency, as for a Material row. */
      const int source_channel = paint_layer_mask_source_channel(item);
      const PaintLayerMaterialSource source = paint_layer_material_channel_source(
          ma_, item, source_channel);
      if (source.kind == PaintLayerMaterialSourceKind::LiveConstant) {
        SNPRINTF(base, "%s %s Source", layer_name, item_name);
        bNodeTreeInterfaceSocket *live = layer_group_value_input(
            group,
            base,
            "NodeSocketColor",
            ROLE_LIVE_CONSTANT,
            item.marker,
            source_channel);
        if (live != nullptr) {
          group_input_default_set(group, *live, source.constant);
          live_constant_inputs_.lookup_or_add_default(&item).add(source_channel, live);
        }
      }
      const PaintLayerMaterialCoverage coverage = paint_layer_material_coverage_source(ma_, item);
      if (coverage.kind == PaintLayerMaterialCoverageKind::LiveConstant) {
        SNPRINTF(base, "%s %s Source Coverage", layer_name, item_name);
        bNodeTreeInterfaceSocket *live = layer_group_value_input(
            group, base, "NodeSocketFloat", ROLE_LIVE_COVERAGE, item.marker, -1);
        if (live != nullptr) {
          group_input_default_set(group, *live, coverage.constant);
          live_coverage_inputs_.add(&item, live);
        }
      }
      continue;
    }
    if (paint_layer_kind_is_map_coverage(item)) {
      /* The operator's tolerance and softness: values of its kind's schema, like a filter's. */
      const PaintLayerKindInfo *kind = paint_layer_kind_of(item);
      for (int i = 0; kind != nullptr && i < kind->params_num; i++) {
        char param_base[200];
        SNPRINTF(param_base, "%s %s %s", layer_name, item_name, kind->params[i].label);
        bNodeTreeInterfaceSocket *param = layer_group_value_input(
            group, param_base, "NodeSocketFloat", ROLE_PARAM, item.marker, -1);
        if (param != nullptr) {
          prop_int_set(param->properties, INPUT_PARAM_PROP, i);
          group_input_default_set(group, *param, paint_layer_kind_param_get(item, i));
        }
        /* Kept even when null, so the builder sees the set is incomplete and builds nothing. */
        effect_param_inputs_.lookup_or_add_default(&item).append(param);
      }
      /* Every colour is a value input: adding or removing one changes the count and rebuilds, but
       * editing a colour or its tick moves in place. */
      Vector<IdColorInputs> &inputs = id_color_inputs_.lookup_or_add_default(&item);
      int color_index = 0;
      for (const MaterialPaintLayerIdColor &color : item.id_colors) {
        IdColorInputs entry;
        char color_base[200];
        SNPRINTF(color_base, "%s %s Colour %d Enabled", layer_name, item_name, color_index);
        entry.enabled = layer_group_value_input(
            group, color_base, "NodeSocketFloat", ROLE_ID_COLOR_ENABLED, item.marker, -1);
        if (entry.enabled != nullptr) {
          prop_int_set(entry.enabled->properties, INPUT_ID_COLOR_PROP, color_index);
          group_input_default_set(group,
                                  *entry.enabled,
                                  (color.flag & MA_PAINT_LAYER_ID_COLOR_ENABLED) != 0 ? 1.0f :
                                                                                        0.0f);
        }
        SNPRINTF(color_base, "%s %s Colour %d", layer_name, item_name, color_index);
        entry.color = layer_group_value_input(
            group, color_base, "NodeSocketColor", ROLE_ID_COLOR, item.marker, -1);
        if (entry.color != nullptr) {
          prop_int_set(entry.color->properties, INPUT_ID_COLOR_PROP, color_index);
          float value[4] = {color.color[0], color.color[1], color.color[2], 1.0f};
          group_input_default_set(group, *entry.color, value);
        }
        if (paint_layer_mask_item_color_id_advanced(item)) {
          SNPRINTF(color_base, "%s %s Colour %d Tolerance", layer_name, item_name, color_index);
          entry.tolerance = layer_group_value_input(
              group, color_base, "NodeSocketFloat", ROLE_ID_COLOR_TOLERANCE, item.marker, -1);
          if (entry.tolerance != nullptr) {
            prop_int_set(entry.tolerance->properties, INPUT_ID_COLOR_PROP, color_index);
            group_input_default_set(group, *entry.tolerance, color.tolerance);
          }
        }
        inputs.append(entry);
        color_index++;
      }
      /* The record's value is the Gradient output scale, not a constant mask. */
      if (record != nullptr) {
        /* The output scale: one for White/Black, the item's gradient value in Gradient mode. It is
         * always built, so switching the mode or moving the value rebuilds nothing. */
        SNPRINTF(base, "%s %s Output", layer_name, item_name);
        bNodeTreeInterfaceSocket *value = layer_group_value_input(
            group, base, "NodeSocketFloat", ROLE_MASK_VALUE, item.marker, -1);
        if (value != nullptr) {
          group_input_default_set(
              group, *value, BKE_paint_layers_mask_item_output_value(item));
          mask_value_inputs_.add(&item, value);
        }
      }
      continue;
    }
    if (!item_generates && record != nullptr && record->image == nullptr) {
      SNPRINTF(base, "%s %s", layer_name, item_name);
      bNodeTreeInterfaceSocket *value = layer_group_value_input(
          group, base, "NodeSocketFloat", ROLE_MASK_VALUE, item.marker, -1);
      if (value != nullptr) {
        group_input_default_set(group, *value, paint_layer_mask_constant(*record));
        mask_value_inputs_.add(&item, value);
      }
    }
  }
}

bool PaintLayersTreeBuilder::layer_group_io_nodes_add(LayerGroup &group)
{
  group.group_input = bke::node_add_node(nullptr, *group.tree, "NodeGroupInput"_ustr);
  group.group_output = bke::node_add_node(nullptr, *group.tree, "NodeGroupOutput"_ustr);
  if (group.group_input == nullptr || group.group_output == nullptr) {
    return false;
  }
  group.group_input->location[0] = 0.0f;
  group.group_output->location[0] = float(int(layout::Column::Extra) + 1) * layout::kColumnWidth;
  return true;
}

LayerGroup *PaintLayersTreeBuilder::layer_group_ensure(const MaterialPaintLayer &layer,
                                                       const float location_x,
                                                       const float location_y)
{
  if (LayerGroup **found = layer_groups_.lookup_ptr(&layer)) {
    return *found;
  }
  bNodeTree *group_tree = ctx_.layer_tree_get(layer);
  if (group_tree == nullptr || tree_.typeinfo == nullptr || tree_.typeinfo->group_idname == nullptr)
  {
    return nullptr;
  }
  layer_group_storage_.append(std::make_unique<LayerGroup>());
  LayerGroup &group = *layer_group_storage_.last();
  layer_groups_.add(&layer, &group);
  group.tree = group_tree;
  group.parent_tree = &tree_;
  const bool reused = ctx_.layer_unchanged && ctx_.layer_unchanged(layer);
  if (reused) {
    /* The factory kept this group: its Group Input/Output nodes and value inputs are already in
     * place, so find them instead of adding a second set on top. */
    for (bNode &node : group_tree->nodes) {
      if (node.is_group_input()) {
        group.group_input = &node;
      }
      else if (node.is_group_output()) {
        group.group_output = &node;
      }
    }
    if (group.group_input == nullptr || group.group_output == nullptr) {
      return nullptr;
    }
  }
  else {
    /* A fresh (or rebuilt) tree: the Group Input/Output nodes are this build's. */
    if (!layer_group_io_nodes_add(group)) {
      return nullptr;
    }
  }
  bNode *instance = bke::node_add_node(nullptr, tree_, tree_.typeinfo->group_idname);
  if (instance == nullptr) {
    return nullptr;
  }
  instance->id = &group_tree->id;
  /* The factory tree has no users; assigning the id makes this instance its only one. */
  id_us_plus(&group_tree->id);
  STRNCPY_UTF8(instance->label, layer.name);
  instance->location[0] = location_x;
  instance->location[1] = location_y;
  group.instance = instance;
  refresh_layer_group(group);
  if (!reused) {
    create_value_inputs(group, layer);
  }
  return &group;
}

bool PaintLayersTreeBuilder::result_interface_create()
{
  /* Interface sockets are created before the group output node, so that node gets its sockets
   * immediately and can be linked right away. */
  bNodeTreeInterface &interface = tree_.tree_interface;
  /* A stack that composites over the material's own graph takes the graph's channels as inputs
   * before anything else: the wiring step re-aims the links that fed the Principled into these,
   * and every chain starts at its Group Input socket instead of a constant. */
  if ((ma_.paint_layers_flag & MA_PAINT_LAYERS_SOURCE_GRAPH) != 0) {
    for (const int channel : wired_channels_) {
      /* Normal and Height are never taken from the graph (see #source_channel_adoptable): the
       * author's chain stays on the Principled, so exposing a Source input for these would only
       * invite a second normal transform. Their chains keep the constant bottom. */
      if (!source_channel_adoptable(channel)) {
        continue;
      }
      const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
          eMaterialPaintChannel(channel));
      char source_name[64];
      source_input_name_get(info, source_name);
      const char *socket_type = info.is_color ? "NodeSocketColor" : "NodeSocketFloat";
      bNodeTreeInterfaceSocket *socket = interface.add_socket(
          source_name, "", socket_type, NODE_INTERFACE_SOCKET_INPUT, nullptr);
      if (socket != nullptr) {
        /* The neutral bottom until the wiring adopts the graph's own value or link; a channel the
         * graph never fed keeps this, which is the value a plain stack would have started at. */
        float bottom_color[4];
        BKE_paint_layers_channel_bottom_color(eMaterialPaintChannel(channel), bottom_color);
        source_input_value_set(tree_, socket, bottom_color, nullptr);
        source_inputs_.add(channel, socket);
      }
    }
  }
  for (const int channel : wired_channels_) {
    const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
        eMaterialPaintChannel(channel));
    char result_name[64];
    SNPRINTF(result_name, "Result %s", info.ui_name);
    bNodeTreeInterfaceSocket *socket = interface.add_socket(
        result_name, "", "NodeSocketColor", NODE_INTERFACE_SOCKET_OUTPUT, nullptr);
    if (socket != nullptr) {
      result_outputs_.add(channel, socket);
    }
  }
  /* The content alpha rides next to the colour as a float, the same amount the colour's fourth
   * component carries: what the paint-mode alpha checker reads as the channel's coverage. A channel
   * that tracks none (Normal) gets no output and so no checker. */
  for (const int channel : wired_channels_) {
    if (!BKE_paint_material_channel_tracks_content_alpha(eMaterialPaintChannel(channel))) {
      continue;
    }
    const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
        eMaterialPaintChannel(channel));
    char result_name[64];
    SNPRINTF(result_name, "Result Content Alpha %s", info.ui_name);
    bNodeTreeInterfaceSocket *socket = interface.add_socket(
        result_name, "", "NodeSocketFloat", NODE_INTERFACE_SOCKET_OUTPUT, nullptr);
    if (socket != nullptr) {
      result_alpha_outputs_.add(channel, socket);
    }
  }
  /* A blend-independent coverage, for every channel that publishes one. It is what the alpha
   * checker reads: the amount the rows laid, whatever the channel's own blend does with the fourth
   * component. */
  for (const int channel : wired_channels_) {
    if (!channel_tracks_coverage(channel)) {
      continue;
    }
    const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
        eMaterialPaintChannel(channel));
    char result_name[64];
    SNPRINTF(result_name, "Result Coverage %s", info.ui_name);
    bNodeTreeInterfaceSocket *socket = interface.add_socket(
        result_name, "", "NodeSocketFloat", NODE_INTERFACE_SOCKET_OUTPUT, nullptr);
    if (socket != nullptr) {
      result_coverage_outputs_.add(channel, socket);
    }
  }
  /* The active row's mask, exposed next to the channels for the viewport's Mask pass. It is linked
   * after the channels (the active row's group may be built by any of them). */
  mask_output_ = interface.add_socket(
      "Result Mask", "", "NodeSocketColor", NODE_INTERFACE_SOCKET_OUTPUT, nullptr);
  mask_coverage_output_ = interface.add_socket(
      "Result Mask Coverage", "", "NodeSocketFloat", NODE_INTERFACE_SOCKET_OUTPUT, nullptr);
  if (!source_inputs_.is_empty()) {
    group_input_ = bke::node_add_node(nullptr, tree_, "NodeGroupInput"_ustr);
    if (group_input_ == nullptr) {
      return false;
    }
    group_input_->location[0] = -600;
    group_input_->location[1] = 0.0f;
  }
  group_output_ = bke::node_add_node(nullptr, tree_, "NodeGroupOutput"_ustr);
  if (group_output_ == nullptr) {
    return false;
  }
  group_output_->location[0] = 600;
  return true;
}

void PaintLayersTreeBuilder::blend_mix_input_create(LayerGroup &group,
                                                    const MaterialPaintLayer &layer,
                                                    const int channel,
                                                    const char *layer_name)
{
  if (!BKE_paint_material_channel_tracks_content_alpha(eMaterialPaintChannel(channel))) {
    return;
  }
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
      eMaterialPaintChannel(channel));
  char base[200];
  SNPRINTF(base, "%s %s Is Mix", layer_name, info.ui_name);
  bNodeTreeInterfaceSocket *input = layer_group_value_input(
      group, base, "NodeSocketFloat", ROLE_BLEND_IS_MIX, layer.marker, channel);
  if (input == nullptr) {
    return;
  }
  const int blend = BKE_paint_layers_channel_blend_effective(layer, channel);
  const bool is_mix = BKE_paint_layers_blend_to_ramp(eMaterialPaintLayerBlend(blend)) ==
                      MA_RAMP_BLEND;
  group_input_default_set(group, *input, is_mix ? 1.0f : 0.0f);
  blend_mix_inputs_.lookup_or_add_default(&layer).add(channel, input);
}

NodeOutput PaintLayersTreeBuilder::channel_bottom_add(const int channel, const float location_y)
{
  /* A stack that composites over the material's own graph starts its chain at the interface input
   * the wiring step feeds: the graph's value for the channel, or its constant when it fed none. No
   * node of the chain belongs to the build here, so there is nothing to place. */
  if (bNodeTreeInterfaceSocket *const *iface = source_inputs_.lookup_ptr(channel)) {
    if (group_input_ != nullptr && (*iface)->identifier != nullptr) {
      bNodeSocket *source_out = bke::node_find_socket(
          *group_input_, SOCK_OUT, UString::from_ptr_noinline((*iface)->identifier));
      if (source_out != nullptr) {
        return {group_input_, source_out};
      }
    }
  }
  /* The bottom of every chain is a constant rather than the first layer's own map: a chain that
   * started at a bare image would have no Mix node of its own, and the layer's opacity could not
   * be applied at all. The RGBA is the display bottom, the same the CPU display composite starts
   * from, so a partially covered row fades towards the same colour on both sides and an uncovered
   * texel starts as "nothing laid" for the alpha checker. */
  bNode *bottom_node = bke::node_add_static_node(nullptr, tree_, SH_NODE_RGB);
  if (bottom_node == nullptr) {
    return {};
  }
  bottom_node->location[0] = 0.0f;
  bottom_node->location[1] = location_y;
  bNodeSocket *bottom_out = socket_out(*bottom_node, "Color");
  if (bottom_out == nullptr) {
    return {};
  }
  float bottom_color[4];
  BKE_paint_layers_channel_display_bottom_color(eMaterialPaintChannel(channel), bottom_color);
  if (bNodeSocketValueRGBA *value = static_cast<bNodeSocketValueRGBA *>(bottom_out->default_value))
  {
    copy_v4_v4(value->value, bottom_color);
  }
  return {bottom_node, bottom_out};
}

ChainEnd PaintLayersTreeBuilder::channel_chain_build(const int channel,
                                                     const ChainEnd below,
                                                     const float location_y,
                                                     float &location_x)
{
  ChainEnd start = below;
  /* A coverage chain starts at nothing covered. The root accumulates each row's factor into it;
   * an isolating folder below it receives the same running value through its Below Coverage. */
  if (channel_tracks_coverage(channel) && start.coverage.socket == nullptr) {
    bNode *zero = bke::node_add_static_node(nullptr, tree_, SH_NODE_VALUE);
    bNodeSocket *zero_out = (zero != nullptr) ? socket_out(*zero, "Value") : nullptr;
    if (zero != nullptr && zero_out != nullptr) {
      if (zero_out->default_value != nullptr) {
        static_cast<bNodeSocketValueFloat *>(zero_out->default_value)->value = 0.0f;
      }
      zero->location[0] = 0.0f;
      zero->location[1] = location_y - 480.0f;
      start.coverage = {zero, zero_out};
    }
  }
  return this->list_build(ma_.paint_layers, start, channel, location_y, location_x, false);
}

/**
 * A Vector Math node of \a operation at (\a x, \a y). A Multiply Add gets \a scale and \a offset
 * as its second and third vectors, which is how it decodes or encodes a normal.
 */
static bNode *vector_math_add(bNodeTree &tree,
                              const int operation,
                              const float x,
                              const float y,
                              const float scale = 0.0f,
                              const float offset = 0.0f)
{
  bNode *node = bke::node_add_node(nullptr, tree, "ShaderNodeVectorMath"_ustr);
  if (node == nullptr) {
    return nullptr;
  }
  node->custom1 = operation;
  node->location[0] = x;
  node->location[1] = y;
  if (operation == NODE_VECTOR_MATH_MULTIPLY_ADD) {
    const std::pair<const char *, float> constants[] = {{"Vector_001", scale},
                                                         {"Vector_002", offset}};
    for (const auto &[name, value] : constants) {
      bNodeSocket *socket = socket_in(*node, name);
      if (socket != nullptr && socket->default_value != nullptr) {
        copy_v3_fl(static_cast<bNodeSocketValueVector *>(socket->default_value)->value, value);
      }
    }
  }
  return node;
}

/**
 * A constant node holding zero: an RGB node (\a is_color) or a Value node. Null when it cannot be
 * made.
 */
static bNode *zero_node_add(bNodeTree &tree, const bool is_color, const float x, const float y)
{
  bNode *node = bke::node_add_static_node(nullptr, tree, is_color ? SH_NODE_RGB : SH_NODE_VALUE);
  bNodeSocket *out = (node != nullptr) ? socket_out(*node, is_color ? "Color" : "Value") : nullptr;
  if (out == nullptr) {
    return nullptr;
  }
  if (out->default_value != nullptr) {
    if (is_color) {
      zero_v4(static_cast<bNodeSocketValueRGBA *>(out->default_value)->value);
    }
    else {
      static_cast<bNodeSocketValueFloat *>(out->default_value)->value = 0.0f;
    }
  }
  node->location[0] = x;
  node->location[1] = y;
  return node;
}

static std::atomic<int> g_kept_group_rebuild_count = 0;

int paint_layers_kept_group_rebuild_count()
{
  return g_kept_group_rebuild_count.load();
}

void paint_layers_kept_group_rebuild_count_reset()
{
  g_kept_group_rebuild_count = 0;
}

/**
 * Whether an Anchor Point is part of \a layer: the row is a reader, or one of its corrections or
 * mask items is a marker or a reader. Only such a row can need its kept group rebuilt for a tap or
 * a reader input the group predates; any other row keeps the plain skip of a channel it cannot lay.
 */
static bool row_has_anchor_point(const MaterialPaintLayer &layer)
{
  if (paint_layer_kind_reads_anchor_point(layer)) {
    return true;
  }
  for (const MaterialPaintLayer &effect : layer.effects) {
    if (paint_layer_kind_reads_anchor_point(effect) ||
        paint_layer_kind_is_anchor_point_marker(effect))
    {
      return true;
    }
  }
  for (const MaterialPaintLayer &item : layer.mask_stack) {
    if (paint_layer_kind_reads_anchor_point(item) || paint_layer_kind_is_anchor_point_marker(item))
    {
      return true;
    }
  }
  return false;
}

ChainEnd PaintLayersTreeBuilder::list_build(const ListBaseT<MaterialPaintLayer> &list,
                                            ChainEnd end,
                                            const int channel,
                                            const float location_y,
                                            float &location_x,
                                            const bool isolated)
{
  for (const MaterialPaintLayer &layer : list) {
    if (!row_participates(ma_, layer, channel)) {
      continue;
    }
    if (failed_rows_.contains(&layer)) {
      /* The rebuild of this row failed on an earlier channel: the group holds no contract for
       * this one, and ensuring it again would only add a second instance to the root (or reach a
       * group whose Group Input/Output never got created). Checked before anything of the row is
       * built, so a folder's children are not built again to be thrown away. */
      continue;
    }

    /* A Pass Through folder is expanded in place: its rows are chained straight onto the parent's
     * chain, in the parent's own form, as if the folder were not there. Over is associative for the
     * Mix blend at full weight, so this equals the isolated result the predicate stands for, without
     * its group, divide and coverage nodes. A hidden one scales its rows' opacity to zero instead
     * (#PaintLayerForm::pass_through_scale), which keeps hiding a value edit. */
    if (BKE_paint_layers_folder_is_pass_through(layer)) {
      end = this->list_build(layer.children, end, channel, location_y, location_x, isolated);
      continue;
    }

    /* A folder composites what it holds in isolation: the children are chained first, over nothing
     * (pre-multiplied colour `P` and coverage `a`, both zero), and the folder row then lays the
     * straightened result `S = P / a` over what is below by its own factor times `a`. The divide is
     * safe at zero, so a folder nothing of which covers reads as no colour and no coverage. */
    NodeOutput folder_color;
    NodeOutput folder_coverage;
    NodeOutput folder_alpha;
    /* The folder's own zero/divide nodes in the root tree: kept so a failed row rebuild can drop
     * them instead of leaving orphans beside the chain. */
    bNode *folder_p_zero = nullptr;
    bNode *folder_a_zero = nullptr;
    bNode *folder_pa_zero = nullptr;
    const bool track_alpha = BKE_paint_material_channel_tracks_content_alpha(
        eMaterialPaintChannel(channel));
    /* A folder whose bake stands in builds nothing of what it holds: its row reads the bake. */
    if (BKE_paint_layers_is_folder(layer) && !paint_layer_row_baked_channel(ma_, layer, channel, nullptr))
    {
      folder_p_zero = zero_node_add(tree_, true, location_x, location_y - 140.0f);
      folder_a_zero = zero_node_add(tree_, false, location_x, location_y - 260.0f);
      /* The content alpha is accumulated pre-multiplied beside the colour, from zero. */
      folder_pa_zero = track_alpha ? zero_node_add(tree_, false, location_x, location_y - 380.0f) :
                                     nullptr;
      /* A folder that cannot be built leaves no half of it behind in the tree. */
      const auto discard = [&](bNode *extra) {
        for (bNode *node : {folder_p_zero, folder_a_zero, folder_pa_zero, extra}) {
          if (node != nullptr) {
            bke::node_remove_node(nullptr, tree_, *node, true, false);
          }
        }
        folder_p_zero = folder_a_zero = folder_pa_zero = nullptr;
      };
      if (folder_p_zero == nullptr || folder_a_zero == nullptr ||
          (track_alpha && folder_pa_zero == nullptr))
      {
        discard(nullptr);
        continue;
      }
      ChainEnd inner_start;
      inner_start.color = {folder_p_zero, socket_out(*folder_p_zero, "Color")};
      inner_start.coverage = {folder_a_zero, socket_out(*folder_a_zero, "Value")};
      if (folder_pa_zero != nullptr) {
        inner_start.alpha = {folder_pa_zero, socket_out(*folder_pa_zero, "Value")};
      }
      const ChainEnd inner = this->list_build(
          layer.children, inner_start, channel, location_y, location_x, true);
      bNode *divide = vector_math_add(
          tree_, NODE_VECTOR_MATH_DIVIDE, location_x, location_y - 140.0f);
      bNodeSocket *divide_a = (divide != nullptr) ? socket_in(*divide, "Vector") : nullptr;
      bNodeSocket *divide_b = (divide != nullptr) ? socket_in(*divide, "Vector_001") : nullptr;
      bNodeSocket *divide_out = (divide != nullptr) ? socket_out(*divide, "Vector") : nullptr;
      if (divide_out == nullptr || inner.color.socket == nullptr ||
          inner.coverage.socket == nullptr)
      {
        discard(divide);
        continue;
      }
      bke::node_add_link(tree_, *inner.color.node, *inner.color.socket, *divide, *divide_a);
      bke::node_add_link(tree_, *inner.coverage.node, *inner.coverage.socket, *divide, *divide_b);
      folder_color = {divide, divide_out};
      folder_coverage = inner.coverage;
      /* The straight alpha of what the folder holds: `S_a = P_a / a`, zero where nothing covers. */
      if (track_alpha && inner.alpha.socket != nullptr) {
        bNode *alpha_divide = bke::node_add_static_node(nullptr, tree_, SH_NODE_MATH);
        bNodeSocket *alpha_a = (alpha_divide != nullptr) ? socket_in(*alpha_divide, "Value") :
                                                           nullptr;
        bNodeSocket *alpha_b = (alpha_divide != nullptr) ? socket_in(*alpha_divide, "Value_001") :
                                                           nullptr;
        bNodeSocket *alpha_out = (alpha_divide != nullptr) ? socket_out(*alpha_divide, "Value") :
                                                             nullptr;
        if (alpha_out != nullptr) {
          alpha_divide->custom1 = NODE_MATH_DIVIDE;
          alpha_divide->location[0] = location_x;
          alpha_divide->location[1] = location_y - 320.0f;
          bke::node_add_link(
              tree_, *inner.alpha.node, *inner.alpha.socket, *alpha_divide, *alpha_a);
          bke::node_add_link(
              tree_, *inner.coverage.node, *inner.coverage.socket, *alpha_divide, *alpha_b);
          folder_alpha = {alpha_divide, alpha_out};
        }
      }
      location_x += 180.0f;
    }

    /* Folder divide/zero nodes live in the root tree and are linked into the instance below. If the
     * row is dropped they would stay as orphans: remove them the same way a failed folder build
     * discards its half-built nodes. Do not touch folder_coverage: that socket belongs to a child.
     */
    const auto discard_folder_nodes = [&]() {
      for (bNode *node :
           {folder_color.node, folder_alpha.node, folder_p_zero, folder_a_zero, folder_pa_zero})
      {
        if (node != nullptr) {
          bke::node_remove_node(nullptr, tree_, *node, true, false);
        }
      }
      folder_color = {};
      folder_coverage = {};
      folder_alpha = {};
      folder_p_zero = folder_a_zero = folder_pa_zero = nullptr;
    };
    /* Leave the row out of the chain for the rest of the pass. \a invalidate also makes the next
     * pass rebuild its group from the description, for a group that is broken and not just empty
     * of this channel. */
    const auto drop_row = [&](const bool invalidate) {
      failed_rows_.add(&layer);
      if (invalidate && ctx_.layer_invalidate) {
        ctx_.layer_invalidate(layer);
      }
      discard_folder_nodes();
    };
    const bool already_rebuilt = rebuilt_rows_.contains(&layer);
    LayerGroup *group = layer_group_ensure(layer, location_x, location_y);
    if (group == nullptr) {
      /* A kept group without its Group Input/Output cannot describe the row: let the next pass
       * build the group from its description instead of keeping a broken one forever. */
      drop_row(true);
      continue;
    }
    /* A group the factory kept already holds the row: only its instance is re-linked, so its nodes
     * are never rebuilt and a value-only pass touches nothing. A group torn down and rebuilt
     * earlier in this pass holds the channels built before it; a channel that was not built yet is
     * built now, the rest only re-link their instance sockets.
     *
     * Asked only now: the factory decides whether the group is unchanged while it hands the group
     * out (#layer_group_ensure), so asking earlier answers "changed" for the first channel of every
     * row and builds a second set of nodes into a group that is kept. */
    const bool reused = ctx_.layer_unchanged && ctx_.layer_unchanged(layer);
    RowResult row{};
    if (already_rebuilt) {
      if (group->instance == nullptr) {
        /* The rebuild of this row failed on an earlier channel, or left no instance: the group in
         * the root holds nothing to grow here. */
        drop_row(false);
        continue;
      }
      const Set<int> *built = built_channels_.lookup_ptr(&layer);
      const bool channel_built = built != nullptr && built->contains(channel);
      row = channel_built ? row_link_reused(layer, *group, channel, isolated) :
                            build_row(layer, *group, channel, isolated);
      if (!row.valid) {
        /* The rebuild left no contract for this channel: let the next pass rebuild the group from
         * its description rather than keep a group that can never grow it. */
        drop_row(true);
        continue;
      }
    }
    else if (reused) {
      row = row_link_reused(layer, *group, channel, isolated);
      if (!row.valid && !row_has_anchor_point(layer)) {
        /* Not a row an Anchor Point touches: the kept group simply does not lay this channel (a
         * channel the source supplies nothing for gives no sockets), and that has always meant
         * skipping it. Tearing the group down for it would drop the row's other channels too. */
        continue;
      }
      if (!row.valid) {
        /* A kept group whose instance cannot be re-linked predates an input this row now needs.
         * Rebuild it from an empty tree (the interface stays) rather than adding a second set
         * beside the kept nodes, or dropping the row silently. */
        g_kept_group_rebuild_count.fetch_add(1);
        if (ctx_.bmain != nullptr) {
          bool group_ok = false;
          row = row_rebuild_kept(layer, *group, channel, isolated, group_ok);
          rebuilt_rows_.add(&layer);
          if (!row.valid && group_ok) {
            /* The group is whole again and this channel is one the row cannot lay: the plain skip
             * of a channel, not a broken group. */
            discard_folder_nodes();
            continue;
          }
        }
        else {
          /* No Main: cannot rebuild. The group record stays (removing it would let the next
           * channel's ensure make a second group beside this one, losing the channels already
           * chained through it), but its instance leaves the root: a row dropped in this pass is
           * rebuilt from its description on the next one through #layer_invalidate. */
          rebuilt_rows_.add(&layer);
          if (group->instance != nullptr) {
            bke::node_remove_node(nullptr, tree_, *group->instance, true, false);
            group->instance = nullptr;
          }
        }
        if (!row.valid) {
          drop_row(true);
          continue;
        }
      }
    }
    else {
      row = build_row(layer, *group, channel, isolated);
    }
    if (!row.valid) {
      discard_folder_nodes();
      continue;
    }
    bke::node_add_link(tree_, *end.color.node, *end.color.socket, *row.instance, *row.below);
    if (isolated && row.below_coverage != nullptr && end.coverage.socket != nullptr) {
      bke::node_add_link(
          tree_, *end.coverage.node, *end.coverage.socket, *row.instance, *row.below_coverage);
    }
    if (folder_color.socket != nullptr && row.folder_color != nullptr &&
        row.folder_coverage != nullptr)
    {
      bke::node_add_link(
          tree_, *folder_color.node, *folder_color.socket, *row.instance, *row.folder_color);
      bke::node_add_link(tree_,
                         *folder_coverage.node,
                         *folder_coverage.socket,
                         *row.instance,
                         *row.folder_coverage);
    }
    if (row.below_alpha != nullptr && end.alpha.socket != nullptr) {
      bke::node_add_link(
          tree_, *end.alpha.node, *end.alpha.socket, *row.instance, *row.below_alpha);
    }
    if (row.folder_alpha != nullptr && folder_alpha.socket != nullptr) {
      bke::node_add_link(
          tree_, *folder_alpha.node, *folder_alpha.socket, *row.instance, *row.folder_alpha);
    }
    end.color = {row.instance, row.result};
    if (isolated && row.result_coverage != nullptr) {
      /* The folder's own coverage already includes what is below it and the folder's factor. */
      end.coverage = {row.instance, row.result_coverage};
    }
    else if (end.coverage.socket != nullptr && row.coverage_factor != nullptr) {
      /* `a' = a + f * (1 - a)`: the row's factor raised into the coverage so far. The Mix node
       * keeps the chain independent of how the channel's own blend treats the fourth component. */
      bNode *cover = mix_float_node_add(tree_);
      if (cover != nullptr) {
        grid_.place_extra(*cover);
      }
      bNodeSocket *cover_a = (cover != nullptr) ? socket_in(*cover, "A_Float") : nullptr;
      bNodeSocket *cover_b = (cover != nullptr) ? socket_in(*cover, "B_Float") : nullptr;
      bNodeSocket *cover_fac = (cover != nullptr) ? socket_in(*cover, "Factor_Float") : nullptr;
      bNodeSocket *cover_out = (cover != nullptr) ? socket_out(*cover, "Result_Float") : nullptr;
      if (cover_a != nullptr && cover_b != nullptr && cover_fac != nullptr && cover_out != nullptr) {
        static_cast<bNodeSocketValueFloat *>(cover_b->default_value)->value = 1.0f;
        bke::node_add_link(tree_, *end.coverage.node, *end.coverage.socket, *cover, *cover_a);
        bke::node_add_link(
            tree_, *row.instance, *row.coverage_factor, *cover, *cover_fac);
        end.coverage = {cover, cover_out};
      }
    }
    end.alpha = (row.result_alpha != nullptr) ? NodeOutput{row.instance, row.result_alpha} :
                                                NodeOutput{};
    location_x += 180.0f;
  }
  return end;
}

NodeOutput PaintLayersTreeBuilder::normal_renormalize_add(const NodeOutput from,
                                                          const float location_x,
                                                          const float location_y)
{
  bNode *decode = vector_math_add(
      tree_, NODE_VECTOR_MATH_MULTIPLY_ADD, location_x, location_y, 2.0f, -1.0f);
  bNode *normalize = vector_math_add(
      tree_, NODE_VECTOR_MATH_NORMALIZE, location_x + 180.0f, location_y);
  bNode *encode = vector_math_add(
      tree_, NODE_VECTOR_MATH_MULTIPLY_ADD, location_x + 360.0f, location_y, 0.5f, 0.5f);
  if (decode == nullptr || normalize == nullptr || encode == nullptr) {
    return from;
  }
  bNodeSocket *decode_in = socket_in(*decode, "Vector");
  bNodeSocket *decode_out = socket_out(*decode, "Vector");
  bNodeSocket *normalize_in = socket_in(*normalize, "Vector");
  bNodeSocket *normalize_out = socket_out(*normalize, "Vector");
  bNodeSocket *encode_in = socket_in(*encode, "Vector");
  bNodeSocket *encode_out = socket_out(*encode, "Vector");
  if (decode_in == nullptr || decode_out == nullptr || normalize_in == nullptr ||
      normalize_out == nullptr || encode_in == nullptr || encode_out == nullptr)
  {
    return from;
  }
  bke::node_add_link(tree_, *from.node, *from.socket, *decode, *decode_in);
  bke::node_add_link(tree_, *decode, *decode_out, *normalize, *normalize_in);
  bke::node_add_link(tree_, *normalize, *normalize_out, *encode, *encode_in);
  return {encode, encode_out};
}

void PaintLayersTreeBuilder::build()
{
  /* The factory is the single path: without it a layer has nowhere to put its nodes. */
  BLI_assert_msg(bool(ctx_.layer_tree_get),
                 "BKE_paint_layers_tree_build needs a layer-tree factory");
  if (!ctx_.layer_tree_get) {
    return;
  }
  /* Which channels the description wires at all. A channel nothing participates in gets no
   * output, so the material keeps whatever the user had on that Principled input. */
  wired_channels_ = paint_layers_wired_channels(ma_);
  if (wired_channels_.is_empty() || !this->result_interface_create()) {
    return;
  }

  /* The build order puts Height first: a Compare record's won mask is built by the Height pass
   * and multiplied into every other channel's factor of the same row, so those channels have to be
   * built after it. The root's interface and every hash stay in the canonical channel order; only
   * the order the lanes are laid out in changes. */
  Vector<int> build_order(wired_channels_.begin(), wired_channels_.end());
  const int64_t height_index = build_order.first_index_of_try(PAINT_MATERIAL_CHANNEL_HEIGHT);
  if (height_index > 0) {
    build_order.remove(height_index);
    build_order.insert(0, PAINT_MATERIAL_CHANNEL_HEIGHT);
  }

  float location_y = 0.0f;
  int lane = 0;
  for (const int channel : build_order) {
    /* Why one lane per channel: every channel's chain is built into the same row groups, so its
     * nodes must not share the grid cells of the channel before it. */
    layout::LayoutGrid::LaneScope lane_scope(grid_, lane);
    lane++;
    bNodeTreeInterfaceSocket *const *result_iface = result_outputs_.lookup_ptr(channel);
    if (result_iface == nullptr || (*result_iface)->identifier == nullptr) {
      continue;
    }
    bNodeSocket *result_socket = bke::node_find_socket(
        *group_output_, SOCK_IN, UString::from_ptr_noinline((*result_iface)->identifier));
    if (result_socket == nullptr) {
      continue;
    }

    const NodeOutput bottom = this->channel_bottom_add(channel, location_y);
    if (bottom.node == nullptr) {
      continue;
    }
    float location_x = 180.0f;
    ChainEnd start;
    start.color = bottom;
    /* The content alpha is the channel's coverage and starts empty, as the CPU display composite
     * does: the bottom colour is a value, not something the stack has laid. */
    if (BKE_paint_material_channel_tracks_content_alpha(eMaterialPaintChannel(channel))) {
      bNode *alpha_bottom = bke::node_add_static_node(nullptr, tree_, SH_NODE_VALUE);
      bNodeSocket *alpha_out = (alpha_bottom != nullptr) ? socket_out(*alpha_bottom, "Value") :
                                                          nullptr;
      if (alpha_out != nullptr) {
        /* The content alpha starts at nothing covered, whatever neutral value the channel's RGB
         * fades towards. This is the coverage the alpha checker reads: a stack with no row, or a
         * hole in a map, must read as uncovered rather than as the bottom colour being data. */
        if (alpha_out->default_value != nullptr) {
          static_cast<bNodeSocketValueFloat *>(alpha_out->default_value)->value = 0.0f;
        }
        alpha_bottom->location[0] = 0.0f;
        alpha_bottom->location[1] = location_y - 120.0f;
        start.alpha = {alpha_bottom, alpha_out};
      }
    }
    ChainEnd chain_end = this->channel_chain_build(channel, start, location_y, location_x);
    NodeOutput end = chain_end.color;
    if (channel == PAINT_MATERIAL_CHANNEL_NORMAL && end.node != bottom.node) {
      end = this->normal_renormalize_add(end, location_x, location_y);
    }
    /* The result's fourth component is the tracked content alpha, composed over the colour once:
     * the colour chain's own alpha was cut by the divides of the isolating folders. Where nothing
     * is tracked the colour links straight as before. */
    if (chain_end.alpha.socket != nullptr && end.node != bottom.node) {
      bNode *compose = bke::node_add_static_node(nullptr, tree_, SH_NODE_COMPOSE_COLOR_ALPHA);
      bNodeSocket *compose_color = (compose != nullptr) ? socket_in(*compose, "Color") : nullptr;
      bNodeSocket *compose_alpha = (compose != nullptr) ? socket_in(*compose, "Alpha") : nullptr;
      bNodeSocket *compose_out = (compose != nullptr) ? socket_out(*compose, "Color") : nullptr;
      if (compose_color != nullptr && compose_alpha != nullptr && compose_out != nullptr) {
        compose->location[0] = location_x + 180.0f;
        compose->location[1] = location_y;
        bke::node_add_link(tree_, *end.node, *end.socket, *compose, *compose_color);
        bke::node_add_link(
            tree_, *chain_end.alpha.node, *chain_end.alpha.socket, *compose, *compose_alpha);
        end = {compose, compose_out};
      }
      else if (compose != nullptr) {
        bke::node_remove_node(nullptr, tree_, *compose, true, false);
      }
    }
    /* The coverage the paint-mode alpha checker reads, beside the colour. An empty stack keeps the
     * socket's zero, which is what "nothing covered" means. */
    if (bNodeTreeInterfaceSocket *const *alpha_iface = result_alpha_outputs_.lookup_ptr(channel)) {
      if ((*alpha_iface)->identifier != nullptr) {
        bNodeSocket *alpha_socket = bke::node_find_socket(
            *group_output_, SOCK_IN, UString::from_ptr_noinline((*alpha_iface)->identifier));
        if (alpha_socket != nullptr) {
          if (bNodeSocketValueFloat *value = static_cast<bNodeSocketValueFloat *>(
                  alpha_socket->default_value))
          {
            value->value = 0.0f;
          }
          if (chain_end.alpha.node != nullptr && chain_end.alpha.socket != nullptr) {
            bke::node_add_link(tree_,
                               *chain_end.alpha.node,
                               *chain_end.alpha.socket,
                               *group_output_,
                               *alpha_socket);
          }
        }
      }
    }
    /* The blend-independent coverage, beside the colour and its content alpha. */
    if (bNodeTreeInterfaceSocket *const *coverage_iface =
            result_coverage_outputs_.lookup_ptr(channel))
    {
      if ((*coverage_iface)->identifier != nullptr) {
        bNodeSocket *coverage_socket = bke::node_find_socket(
            *group_output_, SOCK_IN, UString::from_ptr_noinline((*coverage_iface)->identifier));
        if (coverage_socket != nullptr) {
          if (bNodeSocketValueFloat *value = static_cast<bNodeSocketValueFloat *>(
                  coverage_socket->default_value))
          {
            value->value = 0.0f;
          }
          if (chain_end.coverage.node != nullptr && chain_end.coverage.socket != nullptr) {
            bke::node_add_link(tree_,
                               *chain_end.coverage.node,
                               *chain_end.coverage.socket,
                               *group_output_,
                               *coverage_socket);
          }
        }
      }
    }
    bke::node_add_link(tree_, *end.node, *end.socket, *group_output_, *result_socket);
    location_y += 240.0f;
  }

  this->root_mask_output_link();
}

void PaintLayersTreeBuilder::root_mask_output_link()
{
  if (mask_output_ == nullptr || mask_output_->identifier == nullptr || group_output_ == nullptr) {
    return;
  }
  bNodeSocket *out = bke::node_find_socket(
      *group_output_, SOCK_IN, UString::from_ptr_noinline(mask_output_->identifier));
  if (out == nullptr) {
    return;
  }
  bNodeSocket *coverage_out =
      (mask_coverage_output_ != nullptr && mask_coverage_output_->identifier != nullptr) ?
          bke::node_find_socket(*group_output_,
                                SOCK_IN,
                                UString::from_ptr_noinline(mask_coverage_output_->identifier)) :
          nullptr;
  for (const auto item : layer_groups_.items()) {
    if (!BLI_uuid_equal(item.key->marker, ma_.active_layer_marker)) {
      continue;
    }
    LayerGroup *group = item.value;
    if (group == nullptr || group->instance == nullptr || group->tree == nullptr) {
      return;
    }
    bNodeSocket *mask_out = instance_output_find(*group->tree, *group->instance, "Mask");
    if (mask_out != nullptr) {
      bke::node_add_link(tree_, *group->instance, *mask_out, *group_output_, *out);
    }
    if (coverage_out != nullptr) {
      bNodeSocket *mask_coverage = instance_output_find(
          *group->tree, *group->instance, "Mask Coverage");
      if (mask_coverage != nullptr) {
        bke::node_add_link(
            tree_, *group->instance, *mask_coverage, *group_output_, *coverage_out);
      }
    }
    return;
  }
}

}  // namespace bke::paint_layers

void BKE_paint_layers_tree_build(const Material &ma,
                                 bNodeTree &tree,
                                 const PaintLayersBuildContext &ctx)
{
  bke::paint_layers::PaintLayersTreeBuilder(ma, tree, ctx).build();
}

}  // namespace blender
