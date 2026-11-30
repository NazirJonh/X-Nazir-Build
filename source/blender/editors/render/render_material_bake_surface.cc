/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup edrend
 *
 * The per-object side of the material bake: a proxy mesh that carries a surface's original
 * coordinates into a render of the material, and the retargeting that makes the material's
 * coordinate sources read them.
 *
 * A material baked on its own is rendered on a unit quad with nothing but its UVs; anything the
 * shader derives from the object's position, generated coordinate, normal or tangent frame is then
 * a constant of that quad. A per-object bake needs those to be the object's own, which a mesh
 * attribute carries into the shader. The proxy is the quad's place: its screen positions are still
 * the surface's UV square, so the camera and the pixel-to-texel mapping of the ordinary bake are
 * unchanged, while its attributes hold the original surface.
 *
 * #bake_surface_coordinates_retarget rewrites the material copy's Texture Coordinate consumers
 * into Attribute nodes, so the graph that was authored for the object now reads the attributes.
 */

#include "ED_material_bake.hh"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>

#include "BKE_attribute.hh"
#include "BKE_image.hh"
#include "BKE_lib_id.hh"
#include "BKE_mesh.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BKE_node_tree_update.hh"

#include "BLI_index_range.hh"
#include "BLI_listbase_iterator.hh"
#include "BLI_math_matrix.hh"
#include "BLI_math_vector_types.hh"
#include "BLI_set.hh"
#include "BLI_span.hh"
#include "BLI_string.h"
#include "BLI_string_ref.hh"
#include "BLI_ustring.hh"
#include "BLI_utildefines.h"
#include "BLI_vector.hh"

#include "DNA_material_types.h"
#include "DNA_node_types.h"

namespace blender::ed::material_bake {

/** The attribute names the proxy mesh carries and the retarget reads. */
static constexpr const char *SURFACE_ATTR_POSITION = "paint_bake_position";
static constexpr const char *SURFACE_ATTR_WORLD_POSITION = "paint_bake_world_position";
static constexpr const char *SURFACE_ATTR_GENERATED = "paint_bake_generated";
static constexpr const char *SURFACE_ATTR_NORMAL = "paint_bake_normal";
static constexpr const char *SURFACE_ATTR_TANGENT = "paint_bake_tangent";
static constexpr const char *SURFACE_ATTR_TANGENT_SIGN = "paint_bake_tangent_sign";
static constexpr const char *SURFACE_ATTR_UV = "paint_bake_uv";

/** The texel row-major index the proxy vertex at (\a x, \a y) samples, edges clamped. A vertex on
 * the grid line between two texels takes the one to its right and above; the far edge takes the
 * last texel. */
static int64_t proxy_texel_index(const int x, const int y, const int width, const int height)
{
  const int texel_x = std::clamp(x, 0, width - 1);
  const int texel_y = std::clamp(y, 0, height - 1);
  return int64_t(texel_y) * width + texel_x;
}

Mesh *bake_surface_proxy_mesh(Main &bmain, const PaintMaterialCompositeSurface &surface)
{
  /* The proxy is built from the surface's arrays and is worthless for an empty surface or one
   * larger than the caller is willing to pay for. A null answer sends the caller to the CPU
   * path. */
  if (surface.width <= 0 || surface.height <= 0 || surface.width > BAKE_SURFACE_PROXY_MAX_SIDE ||
      surface.height > BAKE_SURFACE_PROXY_MAX_SIDE)
  {
    return nullptr;
  }
  if (surface.positions.is_empty() || surface.valid.size() < int64_t(surface.width) * surface.height)
  {
    return nullptr;
  }

  const int width = surface.width;
  const int height = surface.height;
  const int side_x = width + 1;
  const int side_y = height + 1;
  const int vert_num = side_x * side_y;

  /* Cells whose four corner texels are all valid. A cell touching the space outside the UV
   * islands would blend the island's edge with zeros on the proxy, which shows up in the bake as a
   * darkened or shifted seam; the surface's padding already widens the island for that reason. */
  int face_num = 0;
  const auto cell_is_valid = [&](const int x, const int y) {
    for (const int dy : {0, 1}) {
      for (const int dx : {0, 1}) {
        const int64_t texel = proxy_texel_index(x + dx, y + dy, width, height);
        if (texel >= int64_t(surface.valid.size()) || surface.valid[texel] == 0) {
          return false;
        }
      }
    }
    return true;
  };
  for (const int y : IndexRange(height)) {
    for (const int x : IndexRange(width)) {
      if (cell_is_valid(x, y)) {
        face_num++;
      }
    }
  }
  if (face_num == 0) {
    return nullptr;
  }

  Mesh *mesh_src = BKE_mesh_new_nomain(vert_num, 0, face_num, face_num * 4);
  MutableSpan<float3> vert_positions = mesh_src->vert_positions_for_write();
  const float2 tile_origin = BKE_image_get_tile_uv_origin(surface.tile_number);

  bke::MutableAttributeAccessor attributes = mesh_src->attributes_for_write();
  bke::SpanAttributeWriter<float3> positions = attributes.lookup_or_add_for_write_only_span<float3>(
      SURFACE_ATTR_POSITION, bke::AttrDomain::Point);
  bke::SpanAttributeWriter<float3> world_positions =
      attributes.lookup_or_add_for_write_only_span<float3>(SURFACE_ATTR_WORLD_POSITION,
                                                           bke::AttrDomain::Point);
  bke::SpanAttributeWriter<float3> generated = attributes.lookup_or_add_for_write_only_span<float3>(
      SURFACE_ATTR_GENERATED, bke::AttrDomain::Point);
  bke::SpanAttributeWriter<float3> normals = attributes.lookup_or_add_for_write_only_span<float3>(
      SURFACE_ATTR_NORMAL, bke::AttrDomain::Point);
  bke::SpanAttributeWriter<float3> tangents = attributes.lookup_or_add_for_write_only_span<float3>(
      SURFACE_ATTR_TANGENT, bke::AttrDomain::Point);
  bke::SpanAttributeWriter<float> tangent_signs =
      attributes.lookup_or_add_for_write_only_span<float>(SURFACE_ATTR_TANGENT_SIGN,
                                                          bke::AttrDomain::Point);
  bke::SpanAttributeWriter<float2> uv = attributes.lookup_or_add_for_write_only_span<float2>(
      "UVMap", bke::AttrDomain::Corner);
  bke::SpanAttributeWriter<float3> attr_uv = attributes.lookup_or_add_for_write_only_span<float3>(
      SURFACE_ATTR_UV, bke::AttrDomain::Point);

  const auto position_at = [&](const int64_t texel) {
    return texel < int64_t(surface.positions.size()) ? surface.positions[texel] : float3(0.0f);
  };
  const auto normal_at = [&](const int64_t texel) {
    return texel < int64_t(surface.normals.size()) ? surface.normals[texel] : float3(0.0f);
  };
  const auto tangent_at = [&](const int64_t texel) {
    return texel < int64_t(surface.tangents.size()) ? surface.tangents[texel].xyz() :
                                                      float3(0.0f);
  };
  const auto tangent_sign_at = [&](const int64_t texel) {
    return texel < int64_t(surface.tangents.size()) ? surface.tangents[texel].w : 1.0f;
  };

  for (const int y : IndexRange(side_y)) {
    for (const int x : IndexRange(side_x)) {
      const int vertex = y * side_x + x;
      /* The vertex sits on a texel corner of the [-1, 1] square; the cell centers between them are
       * the texel centers the render samples. */
      vert_positions[vertex] = float3(2.0f * float(x) / float(width) - 1.0f,
                                      2.0f * float(y) / float(height) - 1.0f,
                                      0.0f);
      const float2 vertex_uv = tile_origin + float2(float(x) / float(width),
                                                    float(y) / float(height));
      attr_uv.span[vertex] = float3(vertex_uv.x, vertex_uv.y, 0.0f);

      const int64_t texel = proxy_texel_index(x, y, width, height);
      const bool texel_valid = texel < int64_t(surface.valid.size()) && surface.valid[texel] != 0;
      const float3 position = position_at(texel);
      positions.span[vertex] = texel_valid ? position : float3(0.0f);
      world_positions.span[vertex] = texel_valid ?
                                         math::transform_point(surface.object_to_world, position) :
                                         float3(0.0f);
      normals.span[vertex] = texel_valid ? normal_at(texel) : float3(0.0f);
      tangents.span[vertex] = texel_valid ? tangent_at(texel) : float3(0.0f);
      tangent_signs.span[vertex] = texel_valid ? tangent_sign_at(texel) : 1.0f;

      float3 generated_coordinate = float3(0.5f);
      if (texel_valid) {
        if (texel < int64_t(surface.generated_positions.size())) {
          generated_coordinate = surface.generated_positions[texel] * 0.5f + 0.5f;
        }
        else if (surface.generated_bbox_valid) {
          surface.normalize_generated(position, generated_coordinate);
        }
      }
      generated.span[vertex] = generated_coordinate;
    }
  }

  /* One quad per kept cell, with its corners in the cell's own UV order. */
  MutableSpan<int> face_offsets = mesh_src->face_offsets_for_write();
  MutableSpan<int> corner_verts = mesh_src->corner_verts_for_write();
  int face = 0;
  int corner = 0;
  for (const int y : IndexRange(height)) {
    for (const int x : IndexRange(width)) {
      if (!cell_is_valid(x, y)) {
        continue;
      }
      face_offsets[face] = corner;
      const int v00 = y * side_x + x;
      const int v10 = v00 + 1;
      const int v11 = v10 + side_x;
      const int v01 = v00 + side_x;
      corner_verts[corner + 0] = v00;
      corner_verts[corner + 1] = v10;
      corner_verts[corner + 2] = v11;
      corner_verts[corner + 3] = v01;
      uv.span[corner + 0] = float2(attr_uv.span[v00].x, attr_uv.span[v00].y);
      uv.span[corner + 1] = float2(attr_uv.span[v10].x, attr_uv.span[v10].y);
      uv.span[corner + 2] = float2(attr_uv.span[v11].x, attr_uv.span[v11].y);
      uv.span[corner + 3] = float2(attr_uv.span[v01].x, attr_uv.span[v01].y);
      corner += 4;
      face++;
    }
  }
  face_offsets[face_num] = corner;

  positions.finish();
  world_positions.finish();
  generated.finish();
  normals.finish();
  tangents.finish();
  tangent_signs.finish();
  uv.finish();
  attr_uv.finish();
  mesh_src->uv_maps_active_set("UVMap");
  mesh_src->uv_maps_default_set("UVMap");

  bke::mesh_calc_edges(*mesh_src, false, false);

  /* Move the geometry into a data-block \a bmain owns, freeing `mesh_src`. */
  Mesh *mesh = BKE_mesh_add(&bmain, "PBR Paint Bake Proxy");
  BKE_mesh_nomain_to_mesh(mesh_src, mesh, nullptr);
  return mesh;
}

/* -------------------------------------------------------------------- */
/** \name Coordinate Retarget
 * \{ */

/** What a linked coordinate output of a shader node becomes in a proxy bake. */
struct CoordinateOutputMapping {
  enum class Kind {
    /** Leave the link where it is. */
    Keep,
    /** Relink the consumers to a `paint_bake_*` attribute node. */
    Attribute,
    /**
     * Wrap the output in the inline TBN remap that turns a tangent-space normal into the surface's
     * world-space normal (#tbn_normal_remap_add).
     */
    TangentRemap,
    /** The output cannot be expressed on the proxy; the retarget fails. */
    Unsupported,
  };
  Kind kind = Kind::Keep;
  const char *attribute = nullptr;
};

static CoordinateOutputMapping tex_coord_output_mapping(const StringRef identifier)
{
  if (identifier == "Object") {
    return {CoordinateOutputMapping::Kind::Attribute, SURFACE_ATTR_POSITION};
  }
  if (identifier == "Generated") {
    return {CoordinateOutputMapping::Kind::Attribute, SURFACE_ATTR_GENERATED};
  }
  if (identifier == "Normal") {
    return {CoordinateOutputMapping::Kind::Attribute, SURFACE_ATTR_NORMAL};
  }
  if (identifier == "UV") {
    return {CoordinateOutputMapping::Kind::Attribute, SURFACE_ATTR_UV};
  }
  /* A camera ray or a reflection vector is a property of the render, not of the surface, and a
   * window coordinate is the render's own: none can be carried by a proxy attribute. */
  return {CoordinateOutputMapping::Kind::Unsupported, nullptr};
}

static CoordinateOutputMapping uv_map_output_mapping(const bNode &node)
{
  const NodeShaderUVMap *storage = static_cast<const NodeShaderUVMap *>(node.storage);
  if (storage == nullptr || storage->uv_map[0] != 0) {
    /* A named map is one the proxy does not carry; an unnamed one means the active map, which the
     * surface's UV attribute is. */
    return {};
  }
  return {CoordinateOutputMapping::Kind::Attribute, SURFACE_ATTR_UV};
}

static CoordinateOutputMapping geometry_output_mapping(const StringRef identifier)
{
  if (identifier == "Position") {
    /* Geometry Position is world space; the object-space attribute would be wrong for a moved or
     * rotated object. */
    return {CoordinateOutputMapping::Kind::Attribute, SURFACE_ATTR_WORLD_POSITION};
  }
  if (identifier == "Normal") {
    return {CoordinateOutputMapping::Kind::Attribute, SURFACE_ATTR_NORMAL};
  }
  if (identifier == "Tangent") {
    /* EEVEE's New Geometry Tangent is the orco-radial tangent
     * (`gpu_shader_material_geometry.glsl`), not the surface's UV tangent the proxy attribute
     * carries. The proxy has no orco frame to offer, so the whole retarget refuses it. */
    return {CoordinateOutputMapping::Kind::Unsupported, nullptr};
  }
  /* Incoming, Parametric and the scalar outputs read the proxy mesh's own geometry, which is an
   * identity plane rather than the surface: a bake would be silently wrong, so the whole retarget
   * refuses it instead. */
  return {CoordinateOutputMapping::Kind::Unsupported, nullptr};
}

/**
 * A tangent-space Normal Map's output is a set of coefficients in the surface's TBN frame, so the
 * proxy's own (identity-plane) frame has to be replaced by the real one. A world-space map is an
 * absolute direction and survives on the proxy as it is; an object-space one is not a direction
 * the proxy's plane can carry, so it stays a refusal.
 */
static CoordinateOutputMapping normal_map_output_mapping(const bNode &node)
{
  const NodeShaderNormalMap *storage = static_cast<const NodeShaderNormalMap *>(node.storage);
  if (storage == nullptr) {
    return {CoordinateOutputMapping::Kind::Unsupported, nullptr};
  }
  if (storage->space == SHD_SPACE_WORLD || storage->space == SHD_SPACE_BLENDER_WORLD) {
    return {};
  }
  if (storage->space != SHD_SPACE_TANGENT) {
    return {CoordinateOutputMapping::Kind::Unsupported, nullptr};
  }
  return {CoordinateOutputMapping::Kind::TangentRemap, nullptr};
}

/** Whether any link in \a tree ends at \a socket. The sockets' own `link` pointer is runtime state
 * that a copied tree may not have re-initialized yet, so the link list is the authority here. */
static bool socket_is_linked(const bNodeTree &tree, const bNodeSocket &socket)
{
  for (const bNodeLink &link : tree.links) {
    if (link.tosock == &socket) {
      return true;
    }
  }
  return false;
}

/**
 * A Bump node produces tangent-space coefficients only when its Normal input is unconnected: its
 * output is then the proxy plane's +Z perturbed by the height gradient. With a linked Normal input
 * it perturbs that input instead, which on the proxy is already world space (the upstream Normal
 * Map is remapped, or the link reads a world attribute), so reinterpreting it as coefficients
 * would double-apply the frame. Such a Bump falls back to the CPU path.
 */
static CoordinateOutputMapping bump_output_mapping(const bNodeTree &tree, const bNode &node)
{
  const bNodeSocket *normal_input = bke::node_find_socket(node, SOCK_IN, "Normal"_ustr);
  if (normal_input != nullptr && socket_is_linked(tree, *normal_input)) {
    return {CoordinateOutputMapping::Kind::Unsupported, nullptr};
  }
  return {CoordinateOutputMapping::Kind::TangentRemap, nullptr};
}

/**
 * Only the Tangent node's UV-map mode names the surface's UV tangent. The radial/orco mode builds a
 * tangent from the orco axes, and a named map cannot be checked against the surface's single map
 * here, so neither is the attribute #bake_surface_proxy_mesh writes; both stay refusals.
 */
static CoordinateOutputMapping tangent_node_output_mapping(const bNode &node)
{
  const NodeShaderTangent *storage = static_cast<const NodeShaderTangent *>(node.storage);
  if (storage == nullptr || storage->direction_type != SHD_TANGENT_UVMAP ||
      storage->uv_map[0] != 0)
  {
    return {CoordinateOutputMapping::Kind::Unsupported, nullptr};
  }
  return {CoordinateOutputMapping::Kind::Attribute, SURFACE_ATTR_TANGENT};
}

/** The mapping of \a link's output, which is what the retarget of one link decides. */
static CoordinateOutputMapping coordinate_link_mapping(const bNodeTree &tree, const bNodeLink &link)
{
  const bNode &node = *link.fromnode;
  const StringRef identifier = StringRef(link.fromsock->identifier);
  if (node.type_legacy == SH_NODE_TEX_COORD) {
    return tex_coord_output_mapping(identifier);
  }
  if (node.type_legacy == SH_NODE_UVMAP) {
    return identifier == "UV" ? uv_map_output_mapping(node) : CoordinateOutputMapping{};
  }
  if (node.type_legacy == SH_NODE_NEW_GEOMETRY) {
    return geometry_output_mapping(identifier);
  }
  if (node.type_legacy == SH_NODE_NORMAL_MAP) {
    return normal_map_output_mapping(node);
  }
  if (node.type_legacy == SH_NODE_BUMP) {
    return bump_output_mapping(tree, node);
  }
  if (node.type_legacy == SH_NODE_TANGENT) {
    return tangent_node_output_mapping(node);
  }
  return {};
}

/** One link to relink and what its consumers should read instead. */
struct CoordinateRewire {
  /** The node and socket the link starts at; the node keys the shared replacement. */
  bNode *source = nullptr;
  bNodeSocket *from = nullptr;
  bNodeSocket *to = nullptr;
  /** Set for #CoordinateOutputMapping::Kind::Attribute. */
  const char *attribute = nullptr;
  /** Set for #CoordinateOutputMapping::Kind::TangentRemap. */
  bool tangent_remap = false;
};

/** A geometry Attribute node reading \a name, or null when it cannot be made. */
static bNode *attribute_node_add(bNodeTree &tree, const char *name)
{
  bNode *node = bke::node_add_static_node(nullptr, tree, SH_NODE_ATTRIBUTE);
  if (node == nullptr || node->storage == nullptr) {
    return nullptr;
  }
  NodeShaderAttribute *storage = static_cast<NodeShaderAttribute *>(node->storage);
  storage->type = SHD_ATTRIBUTE_GEOMETRY;
  STRNCPY(storage->name, name);
  return node;
}

/** A Vector Math node with \a operation, or null when it cannot be made. */
static bNode *vector_math_node_add(bNodeTree &tree, const int operation)
{
  bNode *node = bke::node_add_static_node(nullptr, tree, SH_NODE_VECTOR_MATH);
  if (node == nullptr) {
    return nullptr;
  }
  node->custom1 = operation;
  return node;
}

static bNodeSocket *socket_or_null(bNode *node,
                                   const eNodeSocketInOut in_out,
                                   const UString identifier)
{
  return node != nullptr ? bke::node_find_socket(*node, in_out, identifier) : nullptr;
}

/** The three attribute nodes one tree's TBN remaps read. */
struct TangentFrameAttributes {
  bNode *tangent_node = nullptr;
  bNode *normal_node = nullptr;
  bNode *sign_node = nullptr;
  bNodeSocket *tangent = nullptr;
  bNodeSocket *normal = nullptr;
  bNodeSocket *sign = nullptr;

  bool valid() const
  {
    return tangent != nullptr && normal != nullptr && sign != nullptr;
  }
};

static bool tangent_frame_attributes_add(bNodeTree &tree, TangentFrameAttributes &r_frame)
{
  r_frame.tangent_node = attribute_node_add(tree, SURFACE_ATTR_TANGENT);
  r_frame.normal_node = attribute_node_add(tree, SURFACE_ATTR_NORMAL);
  r_frame.sign_node = attribute_node_add(tree, SURFACE_ATTR_TANGENT_SIGN);
  r_frame.tangent = socket_or_null(r_frame.tangent_node, SOCK_OUT, "Vector"_ustr);
  r_frame.normal = socket_or_null(r_frame.normal_node, SOCK_OUT, "Vector"_ustr);
  /* A float attribute reads through the `Fac` output. */
  r_frame.sign = socket_or_null(r_frame.sign_node, SOCK_OUT, "Fac"_ustr);
  return r_frame.valid();
}

/** A node and one of its sockets: #bke::node_add_link needs the node, not just the socket. */
struct BakeSocket {
  bNode *node = nullptr;
  bNodeSocket *socket = nullptr;

  bool valid() const
  {
    return node != nullptr && socket != nullptr;
  }
};

/**
 * Build `normalize(T * Np.x + B * Np.y + N * Np.z)` with `B = sign * cross(N, T)` from
 * \a normal_output, and return the resulting world-space normal socket.
 *
 * \a normal_output is the node's output as it stands on the proxy: the tangent-space coefficients
 * lifted by the proxy plane's own identity TBN, which is exactly the coefficient vector itself. For
 * a Normal Map that is exact; a Bump's height derivatives are taken in proxy UV space rather than
 * divided by the original |dPdu|/|dPdv|, so its strength is an approximation (the direction after
 * the remap is not). The three attributes are shared by every remap of the tree.
 */
static BakeSocket tbn_normal_remap_add(bNodeTree &tree,
                                       const TangentFrameAttributes &frame,
                                       bNode &source,
                                       bNodeSocket &normal_output)
{
  /* B = sign * cross(N, T). */
  bNode *cross = vector_math_node_add(tree, NODE_VECTOR_MATH_CROSS_PRODUCT);
  bNodeSocket *cross_a = socket_or_null(cross, SOCK_IN, "Vector"_ustr);
  bNodeSocket *cross_b = socket_or_null(cross, SOCK_IN, "Vector_001"_ustr);
  bNodeSocket *cross_out = socket_or_null(cross, SOCK_OUT, "Vector"_ustr);
  if (cross_a == nullptr || cross_b == nullptr || cross_out == nullptr) {
    return {};
  }
  bke::node_add_link(tree, *frame.normal_node, *frame.normal, *cross, *cross_a);
  bke::node_add_link(tree, *frame.tangent_node, *frame.tangent, *cross, *cross_b);

  bNode *bitangent = vector_math_node_add(tree, NODE_VECTOR_MATH_SCALE);
  bNodeSocket *bitangent_vector = socket_or_null(bitangent, SOCK_IN, "Vector"_ustr);
  bNodeSocket *bitangent_scale = socket_or_null(bitangent, SOCK_IN, "Scale"_ustr);
  bNodeSocket *bitangent_out = socket_or_null(bitangent, SOCK_OUT, "Vector"_ustr);
  if (bitangent_vector == nullptr || bitangent_scale == nullptr || bitangent_out == nullptr) {
    return {};
  }
  bke::node_add_link(tree, *cross, *cross_out, *bitangent, *bitangent_vector);
  bke::node_add_link(tree, *frame.sign_node, *frame.sign, *bitangent, *bitangent_scale);

  /* Np, the node's output split into the three coefficients. */
  bNode *separate = bke::node_add_static_node(nullptr, tree, SH_NODE_SEPXYZ);
  bNodeSocket *separate_in = socket_or_null(separate, SOCK_IN, "Vector"_ustr);
  bNodeSocket *np_x = socket_or_null(separate, SOCK_OUT, "X"_ustr);
  bNodeSocket *np_y = socket_or_null(separate, SOCK_OUT, "Y"_ustr);
  bNodeSocket *np_z = socket_or_null(separate, SOCK_OUT, "Z"_ustr);
  if (separate_in == nullptr || np_x == nullptr || np_y == nullptr || np_z == nullptr) {
    return {};
  }
  bke::node_add_link(tree, source, normal_output, *separate, *separate_in);

  /* T * Np.x, B * Np.y and N * Np.z, each a Vector Math Scale, then the two adds and the
   * normalize. */
  using Ref = BakeSocket;
  const auto scale = [&](const Ref from, const Ref factor) -> Ref {
    Ref ref;
    ref.node = vector_math_node_add(tree, NODE_VECTOR_MATH_SCALE);
    bNodeSocket *vector_in = socket_or_null(ref.node, SOCK_IN, "Vector"_ustr);
    bNodeSocket *scale_in = socket_or_null(ref.node, SOCK_IN, "Scale"_ustr);
    ref.socket = socket_or_null(ref.node, SOCK_OUT, "Vector"_ustr);
    if (vector_in == nullptr || scale_in == nullptr || !ref.valid()) {
      return {};
    }
    bke::node_add_link(tree, *from.node, *from.socket, *ref.node, *vector_in);
    bke::node_add_link(tree, *factor.node, *factor.socket, *ref.node, *scale_in);
    return ref;
  };
  const auto add = [&](const Ref a, const Ref b) -> Ref {
    Ref ref;
    ref.node = vector_math_node_add(tree, NODE_VECTOR_MATH_ADD);
    bNodeSocket *a_in = socket_or_null(ref.node, SOCK_IN, "Vector"_ustr);
    bNodeSocket *b_in = socket_or_null(ref.node, SOCK_IN, "Vector_001"_ustr);
    ref.socket = socket_or_null(ref.node, SOCK_OUT, "Vector"_ustr);
    if (a_in == nullptr || b_in == nullptr || !ref.valid()) {
      return {};
    }
    bke::node_add_link(tree, *a.node, *a.socket, *ref.node, *a_in);
    bke::node_add_link(tree, *b.node, *b.socket, *ref.node, *b_in);
    return ref;
  };

  const Ref term_tangent = scale({frame.tangent_node, frame.tangent}, {separate, np_x});
  const Ref term_bitangent = scale({bitangent, bitangent_out}, {separate, np_y});
  const Ref term_normal = scale({frame.normal_node, frame.normal}, {separate, np_z});
  if (!term_tangent.valid() || !term_bitangent.valid() || !term_normal.valid()) {
    return {};
  }
  const Ref sum_tangent_bitangent = add(term_tangent, term_bitangent);
  if (!sum_tangent_bitangent.valid()) {
    return {};
  }
  const Ref sum = add(sum_tangent_bitangent, term_normal);
  if (!sum.valid()) {
    return {};
  }

  Ref normalized;
  normalized.node = vector_math_node_add(tree, NODE_VECTOR_MATH_NORMALIZE);
  bNodeSocket *normalize_in = socket_or_null(normalized.node, SOCK_IN, "Vector"_ustr);
  normalized.socket = socket_or_null(normalized.node, SOCK_OUT, "Vector"_ustr);
  if (normalize_in == nullptr || !normalized.valid()) {
    return {};
  }
  bke::node_add_link(tree, *sum.node, *sum.socket, *normalized.node, *normalize_in);
  return normalized;
}

/**
 * Rewrite the coordinate sources of one tree, which the caller has already pre-scanned for
 * unsupported outputs.
 *
 * The links are collected before anything is changed, so a failure in this tree leaves it
 * untouched. One Attribute node is made per distinct (source node, attribute) pair and one TBN
 * remap per distinct (side node output), which keeps a coordinate output feeding several consumers
 * shared.
 */
static bool node_tree_coordinates_retarget(Main &bake_main, bNodeTree &tree)
{
  Vector<CoordinateRewire> rewires;
  bool needs_tangent_frame = false;
  for (bNodeLink &link : tree.links) {
    if (link.fromnode == nullptr || link.fromsock == nullptr || link.tosock == nullptr) {
      continue;
    }
    const CoordinateOutputMapping mapping = coordinate_link_mapping(tree, link);
    if (mapping.kind == CoordinateOutputMapping::Kind::Unsupported) {
      return false;
    }
    if (mapping.kind == CoordinateOutputMapping::Kind::Keep) {
      continue;
    }
    CoordinateRewire rewire;
    rewire.source = link.fromnode;
    rewire.from = link.fromsock;
    rewire.to = link.tosock;
    rewire.attribute = mapping.attribute;
    rewire.tangent_remap = mapping.kind == CoordinateOutputMapping::Kind::TangentRemap;
    needs_tangent_frame |= rewire.tangent_remap;
    rewires.append(rewire);
  }
  if (rewires.is_empty()) {
    return true;
  }

  /* Per source node and attribute: the Attribute node both share. */
  struct AttributeSlot {
    bNode *source = nullptr;
    const char *attribute = nullptr;
    bNode *node = nullptr;
    bNodeSocket *output = nullptr;
  };
  Vector<AttributeSlot> slots;
  for (const CoordinateRewire &rewire : rewires) {
    if (rewire.tangent_remap) {
      continue;
    }
    const bool existing = std::any_of(slots.begin(), slots.end(), [&](const AttributeSlot &slot) {
      return slot.source == rewire.source && STREQ(slot.attribute, rewire.attribute);
    });
    if (existing) {
      continue;
    }
    AttributeSlot slot;
    slot.source = rewire.source;
    slot.attribute = rewire.attribute;
    slot.node = attribute_node_add(tree, rewire.attribute);
    slot.output = socket_or_null(slot.node, SOCK_OUT, "Vector"_ustr);
    if (slot.output == nullptr) {
      return false;
    }
    slots.append(slot);
  }

  /* The three attributes every TBN remap of this tree reads, made once. */
  TangentFrameAttributes frame;
  if (needs_tangent_frame && !tangent_frame_attributes_add(tree, frame)) {
    return false;
  }

  /* Per source node output: one remap, shared by every consumer of that output. */
  struct RemapSlot {
    bNode *source = nullptr;
    bNodeSocket *from = nullptr;
    BakeSocket output;
  };
  Vector<RemapSlot> remaps;
  for (const CoordinateRewire &rewire : rewires) {
    if (!rewire.tangent_remap) {
      continue;
    }
    const bool existing = std::any_of(remaps.begin(), remaps.end(), [&](const RemapSlot &slot) {
      return slot.source == rewire.source && slot.from == rewire.from;
    });
    if (existing) {
      continue;
    }
    RemapSlot slot;
    slot.source = rewire.source;
    slot.from = rewire.from;
    slot.output = tbn_normal_remap_add(tree, frame, *rewire.source, *rewire.from);
    if (!slot.output.valid()) {
      return false;
    }
    remaps.append(slot);
  }

  /* All nodes and their internal links exist by now, so the consumer links are found again instead
   * of holding a pointer into a link array that the additions above may have reallocated. */
  for (const CoordinateRewire &rewire : rewires) {
    bNode *replacement_node = nullptr;
    bNodeSocket *replacement = nullptr;
    if (rewire.tangent_remap) {
      for (const RemapSlot &slot : remaps) {
        if (slot.source == rewire.source && slot.from == rewire.from) {
          replacement_node = slot.output.node;
          replacement = slot.output.socket;
          break;
        }
      }
    }
    else {
      for (const AttributeSlot &slot : slots) {
        if (slot.source == rewire.source && STREQ(slot.attribute, rewire.attribute)) {
          replacement_node = slot.node;
          replacement = slot.output;
          break;
        }
      }
    }
    if (replacement == nullptr) {
      return false;
    }
    /* A node input takes one link, so the consumer link of this rewire is a single one. It is
     * found by its socket pair rather than held from the collection pass: the TBN chain above may
     * have reallocated the link array. */
    bNode *to_node = nullptr;
    bNodeSocket *to_socket = nullptr;
    for (bNodeLink &link : tree.links) {
      if (link.fromsock == rewire.from && link.tosock == rewire.to) {
        to_node = link.tonode;
        to_socket = link.tosock;
        bke::node_remove_link(&tree, link);
        break;
      }
    }
    if (to_socket == nullptr) {
      return false;
    }
    bke::node_add_link(tree, *replacement_node, *replacement, *to_node, *to_socket);
  }

  BKE_ntree_update_after_single_tree_change(bake_main, tree);
  return true;
}

/** Retarget \a tree and every group tree it reaches, once each. */
static bool node_tree_coordinates_retarget_recursive(Main &bake_main,
                                                     bNodeTree &tree,
                                                     Set<const bNodeTree *> &visited)
{
  if (!visited.add(&tree)) {
    return true;
  }
  if (!node_tree_coordinates_retarget(bake_main, tree)) {
    return false;
  }
  for (bNode &node : tree.nodes) {
    /* Only a group node holds a #bNodeTree in its `id`; a Texture Image node holds an #Image and
     * an Object Info node an #Object, and casting those would be wrong. */
    if (!node.is_group() || node.id == nullptr) {
      continue;
    }
    bNodeTree *group_tree = id_cast<bNodeTree *>(node.id);
    if (group_tree != nullptr && !node_tree_coordinates_retarget_recursive(
                                    bake_main, *group_tree, visited))
    {
      return false;
    }
  }
  return true;
}

/**
 * Whether \a tree, or any group tree it reaches, has a linked output the proxy cannot carry.
 *
 * Read-only, and run over every reachable tree before the retarget mutates anything: a bake that
 * fails after the root was rewritten would leave a half-retargeted copy, and the caller's fallback
 * to the CPU path relies on "false means untouched".
 */
static bool node_tree_coordinates_unsupported(const bNodeTree &tree,
                                              Set<const bNodeTree *> &visited)
{
  if (!visited.add(&tree)) {
    return false;
  }
  for (const bNodeLink &link : tree.links) {
    if (link.fromnode == nullptr || link.fromsock == nullptr) {
      continue;
    }
    if (coordinate_link_mapping(tree, link).kind == CoordinateOutputMapping::Kind::Unsupported) {
      /* The link refuses the retarget: a Bump with a linked Normal, an object-space Normal Map, a
       * radial Tangent and the like. The caller falls back to the CPU composite. */
      return true;
    }
  }
  for (const bNode &node : tree.nodes) {
    if (!node.is_group() || node.id == nullptr) {
      continue;
    }
    const bNodeTree *group_tree = id_cast<const bNodeTree *>(node.id);
    if (group_tree != nullptr && node_tree_coordinates_unsupported(*group_tree, visited)) {
      return true;
    }
  }
  return false;
}

bool bake_surface_coordinates_supported(const Material &material)
{
  if (material.nodetree == nullptr) {
    return false;
  }
  Set<const bNodeTree *> visited;
  return !node_tree_coordinates_unsupported(*material.nodetree, visited);
}

bool bake_surface_coordinates_retarget(Main &bake_main, Material &material)
{
  if (!bake_surface_coordinates_supported(material)) {
    return false;
  }
  Set<const bNodeTree *> visited;
  return node_tree_coordinates_retarget_recursive(bake_main, *material.nodetree, visited);
}

/** \} */

}  // namespace blender::ed::material_bake
