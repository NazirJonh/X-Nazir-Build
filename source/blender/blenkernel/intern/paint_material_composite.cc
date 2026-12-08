/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 */

#include "BKE_paint_material_composite.hh"

#include "BKE_attribute.hh"
#include "BKE_colorband.hh"
#include "BKE_customdata.hh"
#include "BKE_idprop.hh"
#include "BKE_image.hh"
#include "BKE_main.hh"
#include "BKE_material.hh"
#include "BKE_mesh.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BKE_node_tree_update.hh"
#include "BKE_object.hh"
#include "BKE_paint.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_composite.hh"
#include "BKE_paint_layers_gradient_surface.hh"
#include "BKE_paint_perf_debug.hh"
#include "BKE_paint_material_resolve.hh"

#include "BLI_array.hh"
#include "BLI_hash.hh"
#include "BLI_index_range.hh"
#include "BLI_listbase.h"
#include "BLI_map.hh"
#include "BLI_math_base.h"
#include "BLI_math_color_blend.h"
#include "BLI_math_half.hh"
#include "BLI_math_interp.hh"
#include "BLI_math_color.h"
#include "BLI_math_geom.h"
#include "BLI_math_matrix.h"
#include "BLI_math_matrix.hh"
#include "BLI_math_rotation.h"
#include "BLI_math_vector.h"
#include "BLI_math_vector.hh"
#include "BLI_rect.h"
#include "BLI_string.h"
#include "BLI_enumerable_thread_specific.hh"
#include "BLI_task.hh"
#include "BLI_time.h"
#include "BLI_utildefines.h"
#include "BLI_uuid.h"
#include "BLI_virtual_array.hh"

#include "BLT_translation.hh"

#include "CLG_log.h"

#include "paint_layers/paint_layers_intern.hh"
#include "paint_layers/paint_layers_kind.hh"

#include "paint_layers/paint_material_generator_group_ids.hh"
#include "paint_material_composite_internal.hh"
#include "paint_material_composite_projection_internal.hh"

#include "DNA_image_types.h"
#include "DNA_material_types.h"
#include "DNA_mesh_types.h"
#include "DNA_node_tree_interface_types.h"
#include "DNA_node_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"

#include "IMB_colormanagement.hh"
#include "IMB_imbuf.hh"
#include "IMB_imbuf_types.hh"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <iterator>
#include <memory>

#include "paint_layers/paint_layers_cache_budgets.hh"
#include "paint_material_cache_common.hh"

namespace blender {

static CLG_LogRef LOG_HEIGHT_COMPARE = {"bke.paint_layers"};

/* -------------------------------------------------------------------- */
/** \name Node group markers
 * \{ */

/** The key shared by every group this module marks; only the value says which group it is. */
static constexpr const char *NODE_GROUP_MARKER_PROP = "pbr_paint_node_group";

/** The marker value on \a tree_id, or null when unmarked. */
static const char *node_group_marker_get(const ID &tree_id)
{
  const IDProperty *properties = IDP_GetProperties(const_cast<ID *>(&tree_id));
  if (properties == nullptr) {
    return nullptr;
  }
  const IDProperty *marker = IDP_GetPropertyTypeFromGroup(
      properties, NODE_GROUP_MARKER_PROP, IDP_STRING);
  return (marker != nullptr) ? IDP_string_get(marker) : nullptr;
}

bool paint_material_group_has_marker(const bNode &node, const char *marker_value)
{
  if (!node.is_group() || node.id == nullptr || GS(node.id->name) != ID_NT) {
    return false;
  }
  const char *marker = node_group_marker_get(*node.id);
  return marker != nullptr && STREQ(marker, marker_value);
}

bNodeTree *paint_material_group_find(Main &bmain, const char *marker_value)
{
  for (bNodeTree &ntree : bmain.nodetrees) {
    const char *marker = node_group_marker_get(ntree.id);
    if (marker != nullptr && STREQ(marker, marker_value)) {
      return &ntree;
    }
  }
  return nullptr;
}

void paint_material_group_marker_set(bNodeTree &group, const char *marker_value)
{
  IDProperty *properties = IDP_EnsureProperties(&group.id);
  IDPropertyTemplate value = {0};
  value.string.str = const_cast<char *>(marker_value);
  value.string.len = int(strlen(marker_value)) + 1;
  value.string.subtype = IDP_STRING_SUB_UTF8;
  IDP_AddToGroup(properties, IDP_New(IDP_STRING, &value, NODE_GROUP_MARKER_PROP));
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Stack Derivation
 *
 * Recognizes the one graph shape this module can reproduce: image layers stacked with Mix nodes.
 * Everything here only reads the tree, so it is as cheap as the resolver and may run on a redraw.
 * \{ */

/** The subset of Mix blend modes that the legacy graph-as-truth reader reproduces exactly. The
 * description path (a layered material) is not limited by this: it reads the row's blend through
 * #BKE_paint_layers_blend_to_ramp and #blend_row_linear handles every Mix mode. */
static bool composite_blend_from_ramp_blend(const int ramp_blend, CompositeBlend &r_blend)
{
  switch (ramp_blend) {
    case MA_RAMP_BLEND:
      r_blend = CompositeBlend::Mix;
      return true;
    case MA_RAMP_MULT:
      r_blend = CompositeBlend::Multiply;
      return true;
    case MA_RAMP_OVERLAY:
      r_blend = CompositeBlend::Overlay;
      return true;
    case MA_RAMP_ADD:
      r_blend = CompositeBlend::Add;
      return true;
    default:
      /* The legacy reader only takes the modes it always did; a chain using any other falls to the
       * bake, which evaluates it properly, rather than being read as a stack that the old byte path
       * would approximate. */
      return false;
  }
}

/** The inputs of \a node when it is a colour Mix node, in either the legacy or the current form.
 */
struct CompositeMixNode {
  const bNodeSocket *factor = nullptr;
  /** What is below in the stack. */
  const bNodeSocket *bottom = nullptr;
  /** The layer itself. */
  const bNodeSocket *top = nullptr;
  CompositeBlend blend = CompositeBlend::Mix;
};

static bool composite_mix_node_read(const bNode &node, CompositeMixNode &r_mix)
{
  if (BKE_paint_material_is_normal_combine_group(node)) {
    /* Sockets by name: the group is the engine's own, and its interface names are the contract
     * an add-on wiring it up sees. */
    r_mix.factor = bke::node_find_socket(node, SOCK_IN, "Factor"_ustr);
    r_mix.bottom = bke::node_find_socket(node, SOCK_IN, "A"_ustr);
    r_mix.top = bke::node_find_socket(node, SOCK_IN, "B"_ustr);
    r_mix.blend = CompositeBlend::NormalCombine;
    return r_mix.factor != nullptr && r_mix.bottom != nullptr && r_mix.top != nullptr;
  }
  if (BKE_paint_material_is_blend_group(node)) {
    /* The mode is a value on the group rather than a node type: the group exists so that changing
     * a layer's blend mode is one integer edit instead of a rewire. */
    const bNodeSocket *mode = bke::node_find_socket(
        node, SOCK_IN, UString::from_ptr_noinline(BLEND_GROUP_ID_MODE));
    if (mode == nullptr || mode->type != SOCK_INT || mode->default_value == nullptr) {
      return false;
    }
    /* Strictly the int socket's own storage. A blend mode is a `MA_RAMP_*` code that indexes the
     * group's branches, so reading it through any other value type -- a float socket that happens
     * to sit in its place -- would silently round it to a neighbouring mode. */
    const int mode_value = static_cast<const bNodeSocketValueInt *>(mode->default_value)->value;
    if (!composite_blend_from_ramp_blend(mode_value, r_mix.blend)) {
      return false;
    }
    r_mix.factor = bke::node_find_socket(
        node, SOCK_IN, UString::from_ptr_noinline(BLEND_GROUP_ID_FACTOR));
    r_mix.bottom = bke::node_find_socket(
        node, SOCK_IN, UString::from_ptr_noinline(BLEND_GROUP_ID_A));
    r_mix.top = bke::node_find_socket(
        node, SOCK_IN, UString::from_ptr_noinline(BLEND_GROUP_ID_B));
    return r_mix.factor != nullptr && r_mix.bottom != nullptr && r_mix.top != nullptr;
  }
  if (node.type_legacy == SH_NODE_MIX_RGB_LEGACY) {
    if (!composite_blend_from_ramp_blend(node.custom1, r_mix.blend)) {
      return false;
    }
    r_mix.factor = bke::node_find_socket(node, SOCK_IN, "Fac"_ustr);
    r_mix.bottom = bke::node_find_socket(node, SOCK_IN, "Color1"_ustr);
    r_mix.top = bke::node_find_socket(node, SOCK_IN, "Color2"_ustr);
    return r_mix.factor != nullptr && r_mix.bottom != nullptr && r_mix.top != nullptr;
  }
  if (node.type_legacy == SH_NODE_MIX) {
    const NodeShaderMix *storage = static_cast<const NodeShaderMix *>(node.storage);
    if (storage == nullptr || storage->data_type != SOCK_RGBA) {
      return false;
    }
    /* A per-component factor is three independent mixes, which the byte blend functions do not
     * express. */
    if (storage->factor_mode != NODE_MIX_MODE_UNIFORM) {
      return false;
    }
    if (!composite_blend_from_ramp_blend(storage->blend_type, r_mix.blend)) {
      return false;
    }
    r_mix.factor = bke::node_find_socket(node, SOCK_IN, "Factor_Float"_ustr);
    r_mix.bottom = bke::node_find_socket(node, SOCK_IN, "A_Color"_ustr);
    r_mix.top = bke::node_find_socket(node, SOCK_IN, "B_Color"_ustr);
    return r_mix.factor != nullptr && r_mix.bottom != nullptr && r_mix.top != nullptr;
  }
  return false;
}

/**
 * The image driving \a socket, or false when its source is not a plain sampleable image.
 *
 * The same rule as the resolver's image case: only a #ShaderNodeTexImage counts, and a tiled
 * (UDIM) image has no single buffer to composite.
 */
static bool composite_image_from_socket(const bNodeSocket &socket,
                                        Image *&r_image,
                                        const ImageUser *&r_iuser,
                                        bool *r_from_alpha = nullptr)
{
  const bNodeSocket *source = BKE_paint_material_source_socket(socket);
  if (source == nullptr) {
    return false;
  }
  if (r_from_alpha != nullptr) {
    /* Which output the link left the node by. A layer stack drives the factor from the layer's
     * Alpha, and reading its Color there instead would modulate the layer by its own brightness
     * -- the difference between a stack that covers correctly and one that does not. */
    *r_from_alpha = source->identifier_ustr() == "Alpha"_ustr;
  }
  const bNode &node = source->owner_node();
  if (node.type_legacy != SH_NODE_TEX_IMAGE || node.id == nullptr || GS(node.id->name) != ID_IM) {
    return false;
  }
  const NodeTexImage *storage = static_cast<const NodeTexImage *>(node.storage);
  if (storage == nullptr) {
    return false;
  }
  Image *image = id_cast<Image *>(node.id);
  if (image->source == IMA_SRC_TILED) {
    return false;
  }
  r_image = image;
  r_iuser = &storage->iuser;
  return true;
}

/**
 * The node feeding \a socket, skipping reroutes and muted nodes but never entering a group.
 *
 * #BKE_paint_material_source_socket answers "what value arrives here", which for a group means the
 * node inside it. This answers "what node produced it", which is what a group used as an operation
 * -- the normal combine -- has to be recognized by.
 */
static const bNode *composite_source_node_shallow(const bNodeSocket &socket)
{
  const bNodeSocket *current = &socket;
  /* A malformed tree can in principle cycle; bound the walk rather than trust the data. */
  for (int step = 0; step < 64; step++) {
    if (current->directly_linked_links().is_empty()) {
      return nullptr;
    }
    const bNodeLink *link = current->directly_linked_links()[0];
    if (!link->is_available() || link->is_muted()) {
      return nullptr;
    }
    const bNode &from_node = *link->fromnode;
    if (from_node.is_reroute()) {
      current = static_cast<const bNodeSocket *>(from_node.inputs.first);
      continue;
    }
    if (from_node.is_muted()) {
      const bNodeLink *internal = nullptr;
      for (const bNodeLink &candidate : from_node.internal_links()) {
        if (candidate.tosock == link->fromsock) {
          internal = &candidate;
          break;
        }
      }
      if (internal == nullptr) {
        return nullptr;
      }
      current = internal->fromsock;
      continue;
    }
    return &from_node;
  }
  return nullptr;
}

/**
 * Collect the stack feeding \a socket into \a r_layers, bottom first.
 *
 * Recurses down the Mix chain first so that the deepest image -- the bottom of the stack -- is
 * appended before anything that covers it.
 */
static bool composite_stack_collect(const bNodeSocket &socket,
                                    Vector<PaintMaterialCompositeImageLayer> &r_layers,
                                    const int depth)
{
  /* A malformed tree can cycle, and a very deep chain is not worth compositing anyway. */
  if (depth > 64) {
    return false;
  }

  /* A group that is itself an operation -- the normal combine, the PBR blend -- has to be
   * recognized before the socket walk resolves through it: #BKE_paint_material_source_socket
   * descends into a group and reports the node inside that happens to feed the output, which says
   * nothing about what the group as a whole does. Both groups are therefore read at the shallow
   * node. A blend mode this reader does not reproduce makes #composite_mix_node_read fail, and the
   * caller keeps its bake fallback: the group evaluates every mode correctly in the shader, so
   * widening the fast path mode by mode would only duplicate that arithmetic and let the two
   * disagree about a layer's blend. */
  const bNode *shallow_source = composite_source_node_shallow(socket);
  const bool is_operation_group =
      shallow_source != nullptr &&
      (BKE_paint_material_is_normal_combine_group(*shallow_source) ||
       BKE_paint_material_is_blend_group(*shallow_source));

  if (!is_operation_group) {
    const bNodeSocket *source = BKE_paint_material_source_socket(socket);
    if (source == nullptr) {
      /* An unlinked input is a constant. Nothing to composite and nothing to paint on. */
      return false;
    }
    const bNode &node = source->owner_node();
    if (node.type_legacy == SH_NODE_TEX_IMAGE) {
      PaintMaterialCompositeImageLayer layer;
      if (!composite_image_from_socket(socket, layer.color_image, layer.color_iuser)) {
        return false;
      }
      /* The bottom layer has nothing under it: its own blend and opacity would have no meaning. */
      r_layers.append(layer);
      return true;
    }
    shallow_source = &node;
  }

  CompositeMixNode mix;
  if (!composite_mix_node_read(*shallow_source, mix)) {
    return false;
  }
  if (!composite_stack_collect(*mix.bottom, r_layers, depth + 1)) {
    return false;
  }

  PaintMaterialCompositeImageLayer layer;
  layer.blend = mix.blend;
  if (!composite_image_from_socket(*mix.top, layer.color_image, layer.color_iuser)) {
    return false;
  }
  if (BKE_paint_material_source_socket(*mix.factor) != nullptr) {
    /* A linked factor is a mask, and only an image one can be sampled per pixel. */
    if (!composite_image_from_socket(
            *mix.factor, layer.mask_image, layer.mask_iuser, &layer.mask_from_alpha))
    {
      return false;
    }
  }
  else {
    layer.opacity = static_cast<const bNodeSocketValueFloat *>(mix.factor->default_value)->value;
  }
  r_layers.append(layer);
  return true;
}

/**
 * The stack \a channel is wired as in \a ma's node tree, or false when it is not wired as one.
 */
static bool composite_stack_from_graph(const Material &ma,
                                       const int channel,
                                       Vector<PaintMaterialCompositeImageLayer> &r_layers)
{
  r_layers.clear();

  if (channel < 0 || channel >= PAINT_MATERIAL_CHANNEL_NUM) {
    /* #PAINT_LAYER_MAP_MASK and "none" are not channels and have no socket to start from. */
    return false;
  }
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
      eMaterialPaintChannel(channel));
  if (info.socket_name == nullptr) {
    return false;
  }
  ChannelUnavailableReason reason = ChannelUnavailableReason::None;
  const bNode *principled = BKE_paint_material_principled_find(ma, reason);
  if (principled == nullptr) {
    return false;
  }
  const bNodeSocket *socket = bke::node_find_socket(
      *principled, SOCK_IN, UString::from_ptr_noinline(info.socket_name));
  if (socket == nullptr) {
    return false;
  }

  if (channel == PAINT_MATERIAL_CHANNEL_NORMAL) {
    /* The Principled Normal input carries an already transformed vector, which no stack of maps
     * can be recovered from. The maps themselves sit one node earlier, on the Normal Map node's
     * Color input, in the same encoded space a stroke paints -- so that is where the chain is
     * read from, exactly as the resolver reads a single normal map from there. */
    const bNodeSocket *normal_source = BKE_paint_material_source_socket(*socket);
    if (normal_source == nullptr || normal_source->owner_node().type_legacy != SH_NODE_NORMAL_MAP)
    {
      return false;
    }
    socket = bke::node_find_socket(normal_source->owner_node(), SOCK_IN, "Color"_ustr);
    if (socket == nullptr) {
      return false;
    }
  }

  if (!composite_stack_collect(*socket, r_layers, 0)) {
    r_layers.clear();
    return false;
  }
  return !r_layers.is_empty();
}

/**
 * The images that carry a paint layer tag at all, which is the whole of what a map lookup can
 * match.
 *
 * Gathered once for a stack rather than re-scanned per layer. The lookup below is asked once per
 * layer per channel, and it used to walk every image in the file each time: a resolve that a
 * redraw performs is then O(layers x images), on a path whose entire purpose is to stay
 * proportional to what the user just painted. Almost no image in a file is tagged, so the filtered
 * list is short and the scan happens once.
 */
static void composite_layer_map_candidates_gather(const Main &bmain, Vector<Image *> &r_images)
{
  r_images.clear();
  for (Image &image : const_cast<Main &>(bmain).images) {
    if (image.paint_layer_channel == PAINT_LAYER_MAP_NONE) {
      continue;
    }
    if (BLI_uuid_is_nil(image.paint_layer_id)) {
      /* The tag is only meaningful together with the layer it names. */
      continue;
    }
    r_images.append(&image);
  }
}

/** The image tagged as \a channel of the paint layer \a layer_id, or null. */
static Image *composite_layer_map_find(Span<Image *> candidates,
                                       const bUUID &layer_id,
                                       const int channel)
{
  for (Image *image : candidates) {
    if (image->paint_layer_channel != channel) {
      continue;
    }
    if (BLI_uuid_equal(image->paint_layer_id, layer_id)) {
      return image;
    }
  }
  return nullptr;
}

/**
 * Assemble \a channel from the paint layers themselves rather than from the graph.
 *
 * For a channel the shader has no input for -- Ambient Occlusion, a layer mask -- there is no
 * chain to walk, but the layers still exist and are still stacked in a definite order. That order,
 * and how each layer blends, is a property of the layer stack rather than of any one channel, so
 * it is taken from \a reference_layers (the channel that *is* wired) and each layer's own map for
 * \a channel is looked up by its #Image.paint_layer_id.
 *
 * A layer with no map for this channel contributes nothing and is skipped, rather than failing the
 * whole stack: a user who baked AO for one layer only should still see that layer's AO.
 */
static bool composite_stack_from_layer_maps(
    const Main &bmain,
    const int channel,
    Span<PaintMaterialCompositeImageLayer> reference_layers,
    Vector<PaintMaterialCompositeImageLayer> &r_layers)
{
  r_layers.clear();
  Vector<Image *> candidates;
  composite_layer_map_candidates_gather(bmain, candidates);
  for (const PaintMaterialCompositeImageLayer &reference : reference_layers) {
    if (reference.color_image == nullptr || BLI_uuid_is_nil(reference.color_image->paint_layer_id))
    {
      continue;
    }
    Image *map = composite_layer_map_find(
        candidates, reference.color_image->paint_layer_id, channel);
    if (map == nullptr) {
      continue;
    }
    PaintMaterialCompositeImageLayer layer = reference;
    layer.color_image = map;
    /* The reference layer's #ImageUser belongs to its own Image Texture node; this map has no node
     * of its own to take one from, so the default applies. */
    layer.color_iuser = nullptr;
    if (reference.mask_image == reference.color_image) {
      /* The reference masked itself -- a layer stack driving the factor from its own alpha. The
       * same relationship holds for this channel's map. */
      layer.mask_image = map;
      layer.mask_iuser = nullptr;
    }
    r_layers.append(layer);
  }
  return !r_layers.is_empty();
}

bool BKE_paint_material_composite_stack_from_material(
    const Main &bmain,
    const Material &ma,
    const int channel,
    Vector<PaintMaterialCompositeImageLayer> &r_layers,
    const bool allow_layer_map_fallback)
{
  /* A display mode, not a role: there is no channel to walk and no layer map to fall back to.
   * Answered here so that a caller which reaches this by mistake degrades to the plain image
   * rather than resolving Base Color's layers under a wrong name. */
  if (channel == PAINT_LAYER_PASS_COMBINED) {
    r_layers.clear();
    return false;
  }

  if (composite_stack_from_graph(ma, channel, r_layers)) {
    return true;
  }
  if (!allow_layer_map_fallback) {
    /* Everything below walks the graph again, once per channel until one resolves, and then reads
     * the file's images. A caller that opted out is in a loop over materials and cannot afford it.
     */
    r_layers.clear();
    return false;
  }

  /* No chain for this channel. The layers are still there, so ask the channel that does have one
   * for the stack's shape. Base Color first: it is the one a layered material always wires. */
  Vector<PaintMaterialCompositeImageLayer> reference_layers;
  bool has_reference = composite_stack_from_graph(
      ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, reference_layers);
  if (!has_reference) {
    for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
      if (composite_stack_from_graph(ma, info.channel, reference_layers)) {
        has_reference = true;
        break;
      }
    }
  }
  if (!has_reference) {
    r_layers.clear();
    return false;
  }

  return composite_stack_from_layer_maps(bmain, channel, reference_layers, r_layers);
}

Span<int> BKE_paint_material_composite_passes()
{
  /* Base Color first, then the scalars and colours a PBR material is normally authored with, in
   * Principled's own order, then the two roles that are not Principled inputs at all. Ambient
   * Occlusion is baked by the user rather than wired, and a mask belongs to the layer, not to the
   * shader.
   * Height is listed although no shader socket takes it: it is the relief the layers lay (a Normal
   * to Mask or a Height To Normal reads it), so the Image Editor has to show it. The Combined
   * preview does not shade with it. */
  static const int passes[] = {
      PAINT_MATERIAL_CHANNEL_BASE_COLOR,
      PAINT_MATERIAL_CHANNEL_METALLIC,
      PAINT_MATERIAL_CHANNEL_ROUGHNESS,
      PAINT_MATERIAL_CHANNEL_SPECULAR,
      PAINT_MATERIAL_CHANNEL_NORMAL,
      PAINT_MATERIAL_CHANNEL_HEIGHT,
      PAINT_MATERIAL_CHANNEL_AO,
      PAINT_MATERIAL_CHANNEL_ALPHA,
      PAINT_MATERIAL_CHANNEL_EMISSION,
      PAINT_MATERIAL_CHANNEL_SUBSURFACE,
      PAINT_MATERIAL_CHANNEL_SPECULAR_TINT,
      PAINT_MATERIAL_CHANNEL_ANISOTROPIC,
      PAINT_MATERIAL_CHANNEL_TRANSMISSION,
      PAINT_MATERIAL_CHANNEL_COAT,
      PAINT_MATERIAL_CHANNEL_COAT_ROUGHNESS,
      PAINT_MATERIAL_CHANNEL_SHEEN,
      PAINT_MATERIAL_CHANNEL_EMISSION_STRENGTH,
      PAINT_LAYER_MAP_MASK,
  };
  return Span<int>(passes, ARRAY_SIZE(passes));
}

Span<int> BKE_paint_material_display_passes()
{
  /* Combined leads, as it does in the Compositor. Kept out of #BKE_paint_material_composite_passes
   * because every consumer of that list treats its values as roles -- indexing a per-channel
   * array, looking the value up in the channel descriptor table, resolving a layer map -- and none
   * of those is meaningful for a display mode. A second list means no existing loop has to learn
   * about it. */
  static const int passes[] = {
      PAINT_LAYER_PASS_COMBINED,
      PAINT_MATERIAL_CHANNEL_BASE_COLOR,
      PAINT_MATERIAL_CHANNEL_METALLIC,
      PAINT_MATERIAL_CHANNEL_ROUGHNESS,
      PAINT_MATERIAL_CHANNEL_SPECULAR,
      PAINT_MATERIAL_CHANNEL_NORMAL,
      PAINT_MATERIAL_CHANNEL_HEIGHT,
      PAINT_MATERIAL_CHANNEL_AO,
      PAINT_MATERIAL_CHANNEL_ALPHA,
      PAINT_MATERIAL_CHANNEL_EMISSION,
      PAINT_MATERIAL_CHANNEL_SUBSURFACE,
      PAINT_MATERIAL_CHANNEL_SPECULAR_TINT,
      PAINT_MATERIAL_CHANNEL_ANISOTROPIC,
      PAINT_MATERIAL_CHANNEL_TRANSMISSION,
      PAINT_MATERIAL_CHANNEL_COAT,
      PAINT_MATERIAL_CHANNEL_COAT_ROUGHNESS,
      PAINT_MATERIAL_CHANNEL_SHEEN,
      PAINT_MATERIAL_CHANNEL_EMISSION_STRENGTH,
      PAINT_LAYER_MAP_MASK,
  };
  return Span<int>(passes, ARRAY_SIZE(passes));
}

void BKE_paint_material_layer_maps_get(const Main &bmain,
                                       const Material &ma,
                                       const bUUID &layer_id,
                                       MutableSpan<Image *> r_maps)
{
  r_maps.fill(nullptr);
  if (BLI_uuid_is_nil(layer_id)) {
    return;
  }

  /* A wired channel already says which image belongs to which layer, so its map is read from the
   * stack rather than from a tag an add-on may never have written. */
  Vector<PaintMaterialCompositeImageLayer> layers;
  for (const int role : BKE_paint_material_composite_passes()) {
    if (!composite_stack_from_graph(ma, role, layers)) {
      continue;
    }
    for (const PaintMaterialCompositeImageLayer &layer : layers) {
      if (layer.color_image != nullptr &&
          BLI_uuid_equal(layer.color_image->paint_layer_id, layer_id))
      {
        r_maps[role] = layer.color_image;
        break;
      }
    }
  }

  /* #Image.paint_layer_channel answers the rest: a baked Ambient Occlusion map and the layer's
   * mask are part of the layer without being part of the shader graph. */
  for (Image &image : const_cast<Main &>(bmain).images) {
    if (!r_maps.index_range().contains(image.paint_layer_channel)) {
      continue;
    }
    if (r_maps[image.paint_layer_channel] == nullptr &&
        BLI_uuid_equal(image.paint_layer_id, layer_id))
    {
      r_maps[image.paint_layer_channel] = &image;
    }
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Evaluation
 * \{ */

/**
 * Layer buffers are required to be byte RGBA.
 *
 * A float buffer is not rejected for lack of a conversion but for lack of a *correct* one: its
 * values are scene-referred, and turning them into the display-referred bytes the composite is
 * made of is a colour management step, not a multiply. Converting the #Image in place, as the
 * only cheap alternative, would also mutate data the compositing caller does not own. A material
 * whose layers are float therefore goes to the bake, which renders through the display pipeline
 * anyway.
 */
static bool composite_ibuf_is_byte_rgba(const ImBuf *ibuf, const int width, const int height)
{
  if (ibuf == nullptr || ibuf->byte_buffer.data == nullptr) {
    return false;
  }
  if (ibuf->x != width || ibuf->y != height) {
    return false;
  }
  return ELEM(ibuf->channels, 0, 4);
}

/** Masks are read as a factor, so a float mask needs no colour transform and is accepted. */
static bool composite_mask_ibuf_is_valid(const ImBuf *ibuf, const int width, const int height)
{
  if (ibuf == nullptr) {
    return false;
  }
  if (ibuf->x != width || ibuf->y != height) {
    return false;
  }
  if (ibuf->byte_buffer.data != nullptr) {
    return true;
  }
  if (ibuf->float_buffer.data != nullptr) {
    /* #composite_decode_tile reads a float mask as a grey (one channel) or RGBA; two and three
     * channels have no branch and would read past the texel. */
    return ELEM(ibuf->channels, 0, 1, 4);
  }
  return false;
}

float BKE_paint_material_coverage_match(const int16_t map_coverage,
                                        const float rgb[3],
                                        const float tolerance,
                                        const float softness,
                                        const Span<PaintMaterialCompositeIdColor> colors)
{
  if (map_coverage == MA_PAINT_LAYER_FILTER_UV_ISLAND) {
    /* The island mask is a scalar packed in the red channel of a data map. */
    return clamp_f(rgb[0], 0.0f, 1.0f);
  }
  if (map_coverage != MA_PAINT_LAYER_FILTER_COLOR_ID) {
    return 0.0f;
  }
  const float tol = max_ff(0.0f, tolerance);
  const float soft = max_ff(0.0f, softness);
  float match = 0.0f;
  for (const PaintMaterialCompositeIdColor &entry : colors) {
    if (!entry.enabled) {
      continue;
    }
    /* The max-channel distance, like the picker's tolerance: a per-channel mean would let a colour
     * differ wildly in one channel and still read as near. */
    const float dist = max_ff(max_ff(fabsf(rgb[0] - entry.color[0]), fabsf(rgb[1] - entry.color[1])),
                              fabsf(rgb[2] - entry.color[2]));
    /* Advanced mode gives each colour its own tolerance and drops the shared softness: the edge is
     * hard, as there is one tolerance per colour and no per-colour softness. */
    const float entry_tol = entry.own_tolerance ? max_ff(0.0f, entry.tolerance) : tol;
    const float entry_soft = entry.own_tolerance ? 0.0f : soft;
    /* `1 - smoothstep(tol, tol + soft, dist)`: one inside the tolerance, zero past the falloff. A
     * zero softness is a hard edge, but #smoothstep with equal edges reads anything at them as
     * outside, so the inside-of-tolerance half is written out by hand (an exact match at a zero
     * tolerance must match). */
    const float entry_match = (dist <= entry_tol) ?
                                  1.0f :
                                  1.0f - smoothstep(entry_tol, entry_tol + entry_soft, dist);
    match = max_ff(match, entry_match);
  }
  return match;
}

/**
 * Lay the tangent-space normal \a top over \a bottom, both encoded in [0, 1].
 *
 * The whiteout blend: decode both, add the detail map's slope to the base map's, keep the product
 * of their z, renormalize. \a fac interpolates in normal space rather than on the encoded bytes,
 * so a partial factor tilts the result towards the base normal instead of towards grey.
 */
static void blend_normal_combine(const float bottom[4], const float top[4], float r_rgb[3])
{
  const float3 base = float3(bottom[0], bottom[1], bottom[2]) * 2.0f - 1.0f;
  const float3 detail = float3(top[0], top[1], top[2]) * 2.0f - 1.0f;
  const float3 combined = math::normalize(
      float3(base.x + detail.x, base.y + detail.y, base.z * detail.z));
  copy_v3_v3(r_rgb, combined * 0.5f + 0.5f);
}

bool BKE_paint_material_composite_area_get(
    const int width, const int height, const rcti *region, rcti &r_area)
{
  BLI_rcti_init(&r_area, 0, width, 0, height);
  if (region == nullptr) {
    return true;
  }
  rcti clipped = *region;
  return BLI_rcti_isect(&r_area, &clipped, &r_area);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Linear Evaluation
 *
 * The scene-linear float pipeline: decodes every source into scene linear first and mixes the way
 * the shader does, so a CPU composite and the render agree beyond a rounding step.
 * \{ */

/** Whether \a ibuf is a byte or float RGBA buffer of the stack's dimensions. */
static bool composite_ibuf_is_rgba(const ImBuf *ibuf, const int width, const int height)
{
  if (ibuf == nullptr || ibuf->x != width || ibuf->y != height) {
    return false;
  }
  if (!ELEM(ibuf->channels, 0, 4)) {
    return false;
  }
  return ibuf->byte_buffer.data != nullptr || ibuf->float_buffer.data != nullptr;
}

/**
 * A coverage buffer: the live slice's scalar plane (one float per texel) or an RGBA one from a map
 * or a bake. The tile decode reads the first channel for either and expands a one-channel buffer
 * as a grey, so both layouts are valid. A zero channel count is the unset ImBuf default, which the
 * decode reads as four (#composite_decode_tile), and is accepted as an RGBA buffer here.
 */
static bool composite_ibuf_is_coverage(const ImBuf *ibuf, const int width, const int height)
{
  if (ibuf == nullptr || ibuf->x != width || ibuf->y != height) {
    return false;
  }
  if (!ELEM(ibuf->channels, 0, 1, 4)) {
    return false;
  }
  return ibuf->byte_buffer.data != nullptr || ibuf->float_buffer.data != nullptr;
}

/**
 * Whether \a ibuf is a readable RGBA buffer that a CPU-computed effect can be sampled from: the
 * stack's own dimensions for a whole-canvas result, or a cropped one whose origin places it inside
 * the stack. A cropped buffer is only ever sampled inside its covered rectangle.
 */
static bool composite_effect_ibuf_is_valid(const ImBuf *ibuf,
                                           const bool cropped,
                                           const int origin[2],
                                           const int width,
                                           const int height)
{
  if (ibuf == nullptr || !ELEM(ibuf->channels, 0, 4)) {
    return false;
  }
  if (ibuf->byte_buffer.data == nullptr && ibuf->float_buffer.data == nullptr) {
    return false;
  }
  if (!cropped) {
    return ibuf->x == width && ibuf->y == height;
  }
  return origin[0] >= 0 && origin[1] >= 0 && origin[0] + ibuf->x <= width &&
         origin[1] + ibuf->y <= height;
}

/** The colorspace name of \a ibuf's own buffer, or null when its buffer names none. */
static const char *composite_buffer_colorspace_name(const ImBuf *ibuf)
{
  const ColorSpace *colorspace = (ibuf->byte_buffer.data != nullptr) ?
                                     ibuf->byte_buffer.colorspace :
                                     ibuf->float_buffer.colorspace;
  if (colorspace == nullptr) {
    return nullptr;
  }
  return IMB_colormanagement_colorspace_get_name(colorspace);
}

/**
 * Decode one tile of \a ibuf into \a dst as straight scene-linear RGBA: `tw * th * 4` floats.
 *
 * A byte buffer is straight already; a float one is premultiplied and is straightened here, before
 * the colorspace conversion, and the conversion is one buffer call per tile rather than a per-pixel
 * one -- what keeps a 4K map cheap. A data or scene-linear space is left as it is.
 */
static void composite_decode_tile(const ImBuf *ibuf,
                                  const char *colorspace_name,
                                  const rcti &tile,
                                  float *dst)
{
  const int tw = BLI_rcti_size_x(&tile);
  const int th = BLI_rcti_size_y(&tile);
  const bool is_float = ibuf->byte_buffer.data == nullptr && ibuf->float_buffer.data != nullptr;
  const int channels = ibuf->channels == 0 ? 4 : ibuf->channels;
  const bool four = channels == 4;
  const bool grey = channels == 1;
  for (int ty = 0; ty < th; ty++) {
    const int y = tile.ymin + ty;
    for (int tx = 0; tx < tw; tx++) {
      const int x = tile.xmin + tx;
      float *out = dst + (int64_t(ty) * tw + tx) * 4;
      if (!is_float) {
        const uchar *pixel = ibuf->byte_data() + (int64_t(y) * ibuf->x + x) * 4;
        out[0] = float(pixel[0]) / 255.0f;
        out[1] = float(pixel[1]) / 255.0f;
        out[2] = float(pixel[2]) / 255.0f;
        out[3] = float(pixel[3]) / 255.0f;
      }
      else {
        const float *pixel = ibuf->float_buffer.data + (int64_t(y) * ibuf->x + x) * channels;
        out[0] = pixel[0];
        /* A one-channel buffer is a grey: the other channels read its only one, not the next texel. */
        out[1] = grey ? pixel[0] : pixel[1];
        out[2] = grey ? pixel[0] : pixel[2];
        out[3] = four ? pixel[3] : 1.0f;
      }
    }
  }
  if (is_float) {
    /* A float buffer is premultiplied: straighten it before anything reads the colour. */
    for (int64_t i = 0; i < int64_t(tw) * th; i++) {
      const float alpha = dst[i * 4 + 3];
      if (alpha > 0.0f) {
        const float inv = 1.0f / alpha;
        dst[i * 4 + 0] *= inv;
        dst[i * 4 + 1] *= inv;
        dst[i * 4 + 2] *= inv;
      }
    }
  }
  /* The name is resolved by the acquisition path from the buffer it hands over; a stack built by
   * hand (a test) leaves it null, and the buffer's own colorspace is then the right answer. */
  const ColorSpace *colorspace = (colorspace_name != nullptr) ?
                                     IMB_colormanagement_space_get_named(colorspace_name) :
                                     nullptr;
  if (colorspace == nullptr) {
    colorspace = (ibuf->byte_buffer.data != nullptr) ? ibuf->byte_buffer.colorspace :
                                                       ibuf->float_buffer.colorspace;
  }
  if (BKE_paint_material_composite_colorspace_is_converted(colorspace)) {
    IMB_colormanagement_colorspace_to_scene_linear(dst, tw, th, 4, colorspace, false);
  }
}

/**
 * Decode one tile of a CPU-computed effect's result into \a dst, accounting for a cropped buffer.
 *
 * \a origin is where the buffer's (0, 0) sits on the canvas, so the canvas \a tile is read at
 * `tile - origin`. Texels outside the buffer are written transparent: a cropped result is only
 * meant to be sampled inside its covered rectangle, and the guard keeps a caller that asks past it
 * from reading out of bounds. A whole-canvas result (not \a cropped) takes the plain decode, so the
 * every-texel path costs no branch.
 */
static void composite_decode_effect_tile(const ImBuf *ibuf,
                                         const char *colorspace_name,
                                         const rcti &tile,
                                         const bool cropped,
                                         const int origin[2],
                                         float *dst)
{
  if (!cropped) {
    composite_decode_tile(ibuf, colorspace_name, tile, dst);
    return;
  }
  const int64_t count = int64_t(BLI_rcti_size_x(&tile)) * BLI_rcti_size_y(&tile);
  rcti local;
  BLI_rcti_init(&local,
                tile.xmin - origin[0],
                tile.xmax - origin[0],
                tile.ymin - origin[1],
                tile.ymax - origin[1]);
  memset(dst, 0, size_t(count) * sizeof(float[4]));
  rcti bounds;
  BLI_rcti_init(&bounds, 0, ibuf->x, 0, ibuf->y);
  rcti isect;
  if (!BLI_rcti_isect(&local, &bounds, &isect)) {
    return;
  }
  if (isect.xmin == local.xmin && isect.ymin == local.ymin && isect.xmax == local.xmax &&
      isect.ymax == local.ymax)
  {
    /* The whole tile lies inside the buffer: decode it in place. */
    composite_decode_tile(ibuf, colorspace_name, local, dst);
    return;
  }
  Vector<float> decoded(int64_t(BLI_rcti_size_x(&isect)) * BLI_rcti_size_y(&isect) * 4);
  composite_decode_tile(ibuf, colorspace_name, isect, decoded.data());
  const int tile_width = BLI_rcti_size_x(&tile);
  const int isect_width = BLI_rcti_size_x(&isect);
  for (int y = isect.ymin; y < isect.ymax; y++) {
    float *row = dst + (int64_t(y - local.ymin) * tile_width + (isect.xmin - local.xmin)) * 4;
    memcpy(row,
           decoded.data() + int64_t(y - isect.ymin) * isect_width * 4,
           size_t(isect_width) * sizeof(float[4]));
  }
}

/* -------------------------------------------------------------------- */
/* The CPU arithmetic of the paint blend codes moved to its own translation unit
 * (`paint_blend.cc`, the shared #BKE_paint_blend_apply both paint stacks run). */

/**
 * Blend one scene-linear pixel: the paint stack's own blend codes (#BKE_paint_blend_apply
 * covers the Mix node's modes and the six past them), and the whiteout for
 * #CompositeBlend::NormalCombine, which no Mix node expresses.
 *
 * \a top carries the row's coverage in its alpha: Mix mixes all four components like the node does,
 * the other modes keep the destination's alpha.
 * Nothing is clamped beyond the factor: the encode step is where a byte output is finally clamped.
 */
static void blend_row_linear(float dst[4],
                             const float top[4],
                             const CompositeBlend blend,
                             const float factor)
{
  const float fac = clamp_f(factor, 0.0f, 1.0f);
  if (blend == CompositeBlend::NormalCombine) {
    float combined[3];
    blend_normal_combine(dst, top, combined);
    for (const int i : IndexRange(3)) {
      dst[i] = dst[i] * (1.0f - fac) + combined[i] * fac;
    }
    /* The fourth component is the blend's own here: the blend-independent coverage a Normal row
     * publishes is laid by #composite_row_blend, so Combine and Replace agree. */
    return;
  }
  /* Every other mode is a paint blend code, and CompositeBlend holds the very code the description
   * stores, so this is the one CPU statement of it -- the Mix node's own arithmetic for the modes
   * the node has, the formulas above for the six it does not. */
  BKE_paint_blend_apply(int(blend), dst, fac, top);
}

/**
 * The Height record's own blend: the delta-space formula every height mode works in. The red
 * component is the height (the graph reads the same channel through a Separate Color), the
 * distance from the neutral level of the record is scaled by \a scale and the whole step is
 * weighted by \a factor exactly the way #blend_row_linear weights its modes:
 *
 *   d_below = below - neutral,  d_layer = (c - neutral) * scale
 *   Mix:       d_out = d_below * (1 - f) + d_layer * f
 *   Add:       d_out = d_below + f * d_layer
 *   Subtract:  d_out = d_below - f * d_layer
 *   Compare:   won = d_below < d_layer;  d_out = d_below + (d_layer - d_below) * won * f
 *
 * Compare is the Ucupaint `~yPL Height Compare` group node for node (`won` a LESS_THAN over the
 * two heights, the step a mix by `won * f`); the row's other channels take the mask as a factor
 * of their own, which the description renders (see the won mask of an image layer). Nothing
 * clamps: the encode step is where a byte output is finally clamped, and a float buffer
 * keeps the overshoot.
 *
 * The fourth component is not the height's: the generated chain writes only the scalar and the
 * row's content alpha is accumulated apart, by the channel's own blend (#blend_row_linear's Mix
 * rule). \a channel_is_mix carries that answer, so the alpha cannot start following the height
 * mode instead of the channel's blend.
 */
static void blend_row_height(float dst[4],
                             const float top[4],
                             const int16_t height_blend,
                             const float scale,
                             const float factor,
                             const bool channel_is_mix)
{
  const float fac = clamp_f(factor, 0.0f, 1.0f);
  const float out = height_blend_step(height_blend, dst[0], top[0], scale, fac);
  /* The height is a scalar the whole colour carries; the fourth component follows the Mix model
   * the ordinary blends read (a Mix row lays its alpha by its factor, the rest keeps what is
   * below), indexed by the channel's blend rather than by the height mode. */
  dst[0] = dst[1] = dst[2] = out;
  if (channel_is_mix) {
    dst[3] = dst[3] * (1.0f - fac) + top[3] * fac;
  }
}

float height_blend_step(const int height_blend,
                        const float below,
                        const float layer,
                        const float scale,
                        const float factor)
{
  const float fac = clamp_f(factor, 0.0f, 1.0f);
  const float d_below = below - PAINT_HEIGHT_NEUTRAL;
  const float d_layer = (layer - PAINT_HEIGHT_NEUTRAL) * scale;
  float d_out;
  switch (height_blend) {
    case MA_PAINT_LAYER_HEIGHT_BLEND_MIX:
      d_out = d_below * (1.0f - fac) + d_layer * fac;
      break;
    case MA_PAINT_LAYER_HEIGHT_BLEND_ADD:
      d_out = d_below + fac * d_layer;
      break;
    case MA_PAINT_LAYER_HEIGHT_BLEND_SUBTRACT:
      d_out = d_below - fac * d_layer;
      break;
    case MA_PAINT_LAYER_HEIGHT_BLEND_COMPARE: {
      const float won = height_compare_won(d_below, d_layer) ? 1.0f : 0.0f;
      d_out = d_below + (d_layer - d_below) * won * fac;
      break;
    }
    default:
      /* The caller picks the ordinary blend for an unset mode (#composite_row_blend); anything
       * else is a corrupt description, and a plain mix keeps the buffer sane rather than laying
       * garbage. */
      d_out = d_below * (1.0f - fac) + d_layer * fac;
      break;
  }
  return d_out + PAINT_HEIGHT_NEUTRAL;
}

/**
 * Lay \a top over \a dst by what the row describes: the Height record's own delta-space step when
 * it has a mode (#blend_row_height), the ordinary blend otherwise (#blend_row_linear). The one
 * place the choice is made, so the top-level stack and a folder's isolated accumulation cannot
 * pick differently for the same row.
 *
 * \param coverage_alpha: overwrite the fourth component with the row's coverage `a + f * (1 - a)`
 *                        whatever the blend wrote, so no mode accumulates it twice. The display
 *                        passes set it; a bake reads the content alpha and leaves it false.
 */
static void composite_row_blend(float dst[4],
                                const float top[4],
                                const CompositeBlend blend,
                                const int16_t height_blend,
                                const float height_scale,
                                const float factor,
                                const bool coverage_alpha)
{
  const float coverage_below = dst[3];
  if (height_blend != MA_PAINT_LAYER_HEIGHT_BLEND_INHERIT) {
    blend_row_height(dst, top, height_blend, height_scale, factor, blend == CompositeBlend::Mix);
  }
  else {
    blend_row_linear(dst, top, blend, factor);
  }
  if (coverage_alpha) {
    const float fac = clamp_f(factor, 0.0f, 1.0f);
    dst[3] = coverage_below + fac * (1.0f - coverage_below);
  }
}

/* The shared dispatcher (#paint_layer_filter_apply) reads the material's own filter codes. */
static_assert(int(MA_PAINT_LAYER_FILTER_INVERT) == int(PAINT_LAYER_FILTER_CODE_INVERT));
static_assert(int(MA_PAINT_LAYER_FILTER_LEVELS) == int(PAINT_LAYER_FILTER_CODE_LEVELS));
static_assert(int(MA_PAINT_LAYER_FILTER_HSL) == int(PAINT_LAYER_FILTER_CODE_HSL));
static_assert(int(MA_PAINT_LAYER_FILTER_BRIGHTNESS_CONTRAST) ==
              int(PAINT_LAYER_FILTER_CODE_BRIGHTNESS_CONTRAST));
static_assert(int(MA_PAINT_LAYER_FILTER_POSTERIZE) == int(PAINT_LAYER_FILTER_CODE_POSTERIZE));
static_assert(int(MA_PAINT_LAYER_FILTER_MATH) == int(PAINT_LAYER_FILTER_CODE_MATH));
static_assert(int(MA_PAINT_LAYER_FILTER_THRESHOLD) == int(PAINT_LAYER_FILTER_CODE_THRESHOLD));
static_assert(int(MA_PAINT_LAYER_FILTER_CLAMP) == int(PAINT_LAYER_FILTER_CODE_CLAMP));
static_assert(int(MA_PAINT_LAYER_FILTER_EXPOSURE) == int(PAINT_LAYER_FILTER_CODE_EXPOSURE));
static_assert(int(MA_PAINT_LAYER_FILTER_CHANNEL_MIXER) ==
              int(PAINT_LAYER_FILTER_CODE_CHANNEL_MIXER));

/**
 * Render one layer onto tile-sized buffers: its straight colour in \a r_color and the coverage it
 * blends by in \a r_factor, before the layer's own opacity.
 *
 * The coverage is the mask times the layer's own content coverage: a map's alpha for a painted
 * channel map, or full. A mask is decoded like any map, in one tile call.
 *
 * A folder has no map: \a folder_color is the straight colour of its contents and \a folder_coverage
 * the coverage they accumulated, which stand in for the map and for its alpha.
 */
/**
 * The result of filter \a filter on \a rgb at full strength, written back into it. The one place the
 * CPU knows the filters, for a correction (which then mixes it in by its opacity) and for an
 * adjustment (whose row lays it by its own factor). An unknown filter leaves the colour alone.
 * Returns the multiplier of the filter's strength: 1, except for a Color Ramp that uses its stops'
 * alpha.
 */
static float composite_filter_color(const int16_t filter,
                                    const float *params,
                                    const ColorBand *ramp,
                                    const CurveMapping *curves,
                                    const int texel_xy[2],
                                    float rgb[3])
{
  switch (filter) {
    case MA_PAINT_LAYER_FILTER_DEBAND:
      paint_layer_deband_apply(rgb, params, texel_xy);
      break;
    case MA_PAINT_LAYER_FILTER_NORMAL_CONVERT:
      paint_layer_normal_convert_apply(rgb, params);
      break;
    case MA_PAINT_LAYER_FILTER_HISTOGRAM_SCAN:
      for (const int k : IndexRange(3)) {
        rgb[k] = paint_layer_histogram_scan_apply(
            rgb[k],
            params[PAINT_LAYER_HISTOGRAM_SCAN_POSITION],
            params[PAINT_LAYER_HISTOGRAM_SCAN_CONTRAST],
            params[PAINT_LAYER_HISTOGRAM_SCAN_INVERT] > 0.5f);
      }
      break;
    case MA_PAINT_LAYER_FILTER_HISTOGRAM_SHIFT:
      for (const int k : IndexRange(3)) {
        rgb[k] = paint_layer_histogram_shift_apply(
            rgb[k], params[PAINT_LAYER_HISTOGRAM_SHIFT_POSITION]);
      }
      break;
    case MA_PAINT_LAYER_FILTER_SMOOTHSTEP:
      for (const int k : IndexRange(3)) {
        rgb[k] = paint_layer_smoothstep_apply(rgb[k],
                                              params[PAINT_LAYER_SMOOTHSTEP_MINIMUM],
                                              params[PAINT_LAYER_SMOOTHSTEP_MAXIMUM]);
      }
      break;
    case MA_PAINT_LAYER_FILTER_CONTRAST_LUMINOSITY:
      for (const int k : IndexRange(3)) {
        rgb[k] = paint_layer_contrast_luminosity_apply(
            rgb[k],
            params[PAINT_LAYER_CONTRAST_LUMINOSITY_CONTRAST],
            params[PAINT_LAYER_CONTRAST_LUMINOSITY_LUMINOSITY]);
      }
      break;
    case MA_PAINT_LAYER_FILTER_HEIGHT_ADJUST:
      for (const int k : IndexRange(3)) {
        rgb[k] = paint_layer_height_adjust_apply(
            rgb[k],
            params[PAINT_LAYER_HEIGHT_ADJUST_INVERT] > 0.5f,
            params[PAINT_LAYER_HEIGHT_ADJUST_OFFSET],
            params[PAINT_LAYER_HEIGHT_ADJUST_MULTIPLY]);
      }
      break;
    case MA_PAINT_LAYER_FILTER_HSL_PERSPECTIVE:
      paint_layer_hsl_perspective_apply(rgb, params);
      break;
    case MA_PAINT_LAYER_FILTER_COLOR_BALANCE:
      /* `pow(max(rgb * A + B, 0), E)` per channel, the folded triples the CPU description, the
       * graph and the GPU share (#paint_layer_color_balance_fold). No payload pointer: the folded
       * numbers are all the balance is here. */
      for (const int k : IndexRange(3)) {
        rgb[k] = powf(std::max(rgb[k] * params[PAINT_LAYER_COLOR_BALANCE_A + k] +
                                   params[PAINT_LAYER_COLOR_BALANCE_B + k],
                               0.0f),
                      params[PAINT_LAYER_COLOR_BALANCE_E + k]);
      }
      break;
    case MA_PAINT_LAYER_FILTER_COLOR_RAMP:
      if (ramp != nullptr) {
        return paint_layer_color_ramp_apply(
            *ramp, params[PAINT_LAYER_COLOR_RAMP_AFFECT_ALPHA] > 0.5f, rgb);
      }
      break;
    case MA_PAINT_LAYER_FILTER_CURVES:
      if (curves != nullptr) {
        paint_layer_curves_apply(*curves, rgb);
      }
      break;
    default:
      /* The pointwise filters both stacks share (their codes are pinned equal to the shared
       * ones); a code only the material has was handled above. */
      paint_layer_filter_apply(int(filter), params, rgb);
      break;
  }
  return 1.0f;
}

float BKE_paint_material_mask_factor_eval(const Span<PaintMaterialCompositeMaskBuffer> items,
                                          const Span<const float *> item_samples,
                                          const Span<const uint16_t *> item_half_samples,
                                          const Span<const float *> coverage_samples,
                                          const int64_t pixel_index,
                                          const PaintMaterialCompositeTexel &texel)
{
  float mask_factor = 1.0f;
  /* The texel this mask reads: a per-texel filter (Deband) wants its position, the others ignore
   * it. The mask eval is one pixel, so it is computed once here. */
  const int mask_texel_xy[2] = {texel.x, texel.y};
  for (const int item_i : items.index_range()) {
    const PaintMaterialCompositeMaskBuffer &item = items[item_i];
    if (item.opacity <= 0.0f) {
      continue;
    }
    const float opacity = clamp_f(item.opacity, 0.0f, 1.0f);
    if (item.map_coverage != 0) {
      /* A map-driven coverage operator lays `match` from its own map: `M = M * lerp(1, match,
       * opacity)`, so opacity zero is a pass-through and a full match leaves M alone. A missing map
       * samples as `match = 0`, which is not a pass-through but a full restriction; the operator
       * takes part whenever its element is enabled. */
      float match = 0.0f;
      if (coverage_samples[item_i] != nullptr) {
        match = BKE_paint_material_coverage_match(item.map_coverage,
                                                  coverage_samples[item_i] + pixel_index * 4,
                                                  item.coverage_tolerance,
                                                  item.coverage_softness,
                                                  item.coverage_colors.as_span());
      }
      if (item.invert) {
        match = 1.0f - match;
      }
      /* White/Black carry one here; Gradient carries the item's standard value. */
      match *= item.coverage_output;
      /* The item's own contrast, reshaping its match around the half like the graph's nodes do. */
      match = BKE_paint_layers_mask_contrast_apply(match, item.contrast);
      mask_factor *= 1.0f + (match - 1.0f) * opacity;
      continue;
    }
    if (item.filter != 0) {
      /* A filter works on the factor so far as a grey, `M = lerp(M, f(M), opacity)`; its function is
       * the one a correction applies to a colour. */
      mask_factor = paint_layer_mask_filter_apply(mask_factor, opacity, [&](float grey[3]) {
        composite_filter_color(item.filter,
                               item.filter_params,
                               item.filter_ramp,
                               item.filter_curves,
                               mask_texel_xy,
                               grey);
      });
      /* The filter's result is the coverage the item leaves; the contrast reshapes it like any
       * item's, exactly as the graph wraps the filter's output in the same chain. */
      mask_factor = BKE_paint_layers_mask_contrast_apply(mask_factor, item.contrast);
      continue;
    }
    const float *sample = item_samples[item_i];
    const uint16_t *half_sample = item_i < item_half_samples.size() ?
                                      item_half_samples[item_i] :
                                      nullptr;
    if (item.effect_filter != 0 && sample == nullptr && half_sample == nullptr) {
      /* A CPU-computed effect whose grey is not there (a size the tile does not match, a bake not
       * written yet): the mask stays as it is below, instead of the constant replacing it. */
      continue;
    }
    /* A Gradient has no map: its ramp is computed at the texel, so no canvas-sized buffer of it
     * exists. A texel outside the surface's islands samples as zero, which covers nothing. */
    float gradient_rgba[4];
    float half_rgba[4];
    const float *c = nullptr;
    if (item.gradient.enabled) {
      BKE_paint_material_generator_sample(item.gradient,
                                         texel.x,
                                         texel.y,
                                         texel.width > 0 ? texel.width : item.gradient.width,
                                         texel.height > 0 ? texel.height : item.gradient.height,
                                         gradient_rgba);
      c = gradient_rgba;
    }
    else if (sample != nullptr) {
      c = sample + pixel_index * 4;
    }
    else if (half_sample != nullptr) {
      /* The resting FP16 texel, decoded here: the slice is never materialized for the mask. */
      const uint16_t *pixel = half_sample + pixel_index * 4;
      half_rgba[0] = math::half_to_float(pixel[0]);
      half_rgba[1] = math::half_to_float(pixel[1]);
      half_rgba[2] = math::half_to_float(pixel[2]);
      half_rgba[3] = math::half_to_float(pixel[3]);
      c = half_rgba;
    }
    float gray = clamp_f(item.constant_gray, 0.0f, 1.0f);
    float weight = opacity;
    if (c != nullptr) {
      if (item.is_mesh_map) {
        /* A MESH_MAP atlas' R is the grey; its alpha is data, not coverage. */
        gray = clamp_f(item.is_mesh_map_scalar ? c[0] : (c[0] + c[1] + c[2]) / 3.0f, 0.0f, 1.0f);
      }
      else {
        gray = clamp_f((c[0] + c[1] + c[2]) / 3.0f, 0.0f, 1.0f);
        weight = clamp_f(c[3], 0.0f, 1.0f) * opacity;
      }
    }
    /* The grey only: a transparent texel is still one the item does not cover. */
    if (item.invert) {
      gray = 1.0f - gray;
    }
    /* The item's own contrast, reshaping its grey around the half like the graph's nodes do. */
    gray = BKE_paint_layers_mask_contrast_apply(gray, item.contrast);
    /* The factor is a grey colour to the blend, as it is in the graph's Mix node. */
    float value[4] = {mask_factor, mask_factor, mask_factor, mask_factor};
    const float top[4] = {gray, gray, gray, gray};
    blend_row_linear(value, top, item.blend, weight);
    mask_factor = value[0];
  }
  return mask_factor;
}

float BKE_paint_material_mask_factor_eval(const Span<PaintMaterialCompositeMaskBuffer> items,
                                          const Span<const float *> item_samples,
                                          const Span<const float *> coverage_samples,
                                          const int64_t pixel_index,
                                          const PaintMaterialCompositeTexel &texel)
{
  return BKE_paint_material_mask_factor_eval(
      items, item_samples, {}, coverage_samples, pixel_index, texel);
}

static void composite_layer_render(const PaintMaterialCompositeLayer &layer,
                                   const rcti &tile,
                                   const float *folder_color,
                                   const float *folder_coverage,
                                   float *r_color,
                                   float *r_factor)
{
  const int64_t count = int64_t(BLI_rcti_size_x(&tile)) * BLI_rcti_size_y(&tile);

  if (layer.is_folder) {
    BLI_assert(folder_color != nullptr && folder_coverage != nullptr);
    memcpy(r_color, folder_color, size_t(count) * 4 * sizeof(float));
  }
  else if (layer.adjustment_filter != 0) {
    /* The colour is the filtered stack below, which only the caller holds: it filled r_color. */
  }
  else if (layer.gradient.enabled) {
    /* A Gradient row has no map: each texel evaluates the same line and ramp the shader reads. The
     * fourth component carries the ramp's alpha for a colour channel and one for a scalar. */
    for (int ty = 0; ty < BLI_rcti_size_y(&tile); ty++) {
      for (int tx = 0; tx < BLI_rcti_size_x(&tile); tx++) {
        float *p = r_color + (int64_t(ty) * BLI_rcti_size_x(&tile) + tx) * 4;
        BKE_paint_material_generator_sample(layer.gradient, tile.xmin + tx, tile.ymin + ty, p);
      }
    }
  }
  else if (layer.color_slice != nullptr || layer.color_ibuf != nullptr) {
    if (layer.color_slice != nullptr) {
      paint_layer_slice_color_decode_tile(*layer.color_slice, tile, r_color);
    }
    else {
      composite_decode_tile(layer.color_ibuf, layer.color_colorspace_name, tile, r_color);
    }
    if (layer.normal_directx) {
      for (int64_t i = 0; i < count; i++) {
        r_color[i * 4 + 1] = 1.0f - r_color[i * 4 + 1];
      }
    }
    if (layer.map_encoding != int8_t(MA_PAINT_LAYER_MAP_ENCODING_CHANNEL)) {
      /* What the map stores (glossiness, an F0 colour) read as the channel's value, before the
       * coverage and any correction see the texel. The generated graph and the GPU preview run
       * the same conversion from the same helper's formulas. */
      const eMaterialPaintLayerMapEncoding encoding = eMaterialPaintLayerMapEncoding(
          layer.map_encoding);
      for (int64_t i = 0; i < count; i++) {
        paint_layer_map_to_channel_value(encoding, r_color + i * 4);
      }
    }
  }
  else {
    /* The stack was validated: a layer without a map is a constant. */
    BLI_assert(layer.has_constant_color);
    for (int64_t i = 0; i < count; i++) {
      copy_v4_v4(r_color + i * 4, layer.constant_color);
    }
  }

  Vector<float> mask_storage;
  const float *mask = nullptr;
  if (layer.mask_ibuf != nullptr) {
    mask_storage.resize(count * 4);
    composite_decode_tile(layer.mask_ibuf, layer.mask_colorspace_name, tile, mask_storage.data());
    mask = mask_storage.data();
  }

  /* The content coverage: what the row's own content covers, before the mask. A layer whose factor
   * is its own alpha, with no mask map to say otherwise, and a painted map both cover by the map's
   * alpha; a transparent texel shows what is below. */
  for (int64_t i = 0; i < count; i++) {
    const bool own_alpha = (layer.color_alpha_coverage && (layer.color_ibuf != nullptr ||
                                                          layer.color_slice != nullptr)) ||
                           (mask == nullptr && layer.mask_from_alpha);
    float content = own_alpha ? clamp_f(r_color[i * 4 + 3], 0.0f, 1.0f) : 1.0f;
    if (layer.gradient.enabled) {
      /* A gradient covers by the alpha the evaluation left: the ramp's alpha for a colour channel,
       * one for a valid scalar texel and zero outside the UV islands. */
      content = clamp_f(r_color[i * 4 + 3], 0.0f, 1.0f);
    }
    else if (layer.is_folder) {
      /* A folder covers by what its contents covered, not by the alpha of the colour it reads. */
      content = clamp_f(folder_coverage[i], 0.0f, 1.0f);
    }
    else if (layer.empty_base) {
      /* An unpainted row kept for its corrections covers nothing until they bring coverage in. */
      content = 0.0f;
    }
    r_factor[i] = content;
  }

  /* An Anchor Point slice carries its coverage beside the colour: the content the slice covers, not
   * the alpha of its colour buffer (which is the content alpha). */
  Vector<float> anchor_coverage_storage;
  if (layer.anchor_point_coverage != nullptr) {
    anchor_coverage_storage.resize(count * 4);
    composite_decode_tile(
        layer.anchor_point_coverage.get(), nullptr, tile, anchor_coverage_storage.data());
    for (int64_t i = 0; i < count; i++) {
      const float *c = anchor_coverage_storage.data() + i * 4;
      r_factor[i] = clamp_f((c[0] + c[1] + c[2]) / 3.0f, 0.0f, 1.0f);
    }
  }

  /* The content corrections adjust the colour the row paints with, and the coverage it lays with.
   * With `a` the coverage so far and `f = opacity * alpha(map)`:
   *   c_eff = lerp(c, blend(S, c), a)   (where the row covers nothing, the correction is its colour)
   *   a'    = a + f * (1 - a)
   *   S'    = lerp(S, c_eff, f / a')
   * which is the plain blend by `f` where `a` is one, and what the generator builds node by node. */
  Vector<float> correction_storage;
  for (const PaintMaterialCompositeCorrectionBuffer &correction : layer.content_corrections) {
    if (correction.effect_color != nullptr) {
      /* A CPU-computed effect (a Blur) carries its result as a map the effect cache computed,
       * mixed into the colour like a filter is, `c = lerp(c, effect(c), opacity)`. The coverage
       * and the content alpha stay as they are. */
      const float weight = clamp_f(correction.opacity, 0.0f, 1.0f);
      if (weight <= 0.0f) {
        continue;
      }
      correction_storage.resize(count * 4);
      composite_decode_effect_tile(correction.effect_color,
                                   correction.effect_colorspace_name,
                                   tile,
                                   correction.effect_cropped,
                                   correction.effect_origin,
                                   correction_storage.data());
      for (int64_t i = 0; i < count; i++) {
        float *s = r_color + i * 4;
        const float *filtered = correction_storage.data() + i * 4;
        if (correction.effect_result_has_alpha) {
          /* A result that is a layer (a Drop Shadow) is a Normal correction with a map alpha, the
           * formula below: it takes over where the row covers nothing, and raises the coverage and
           * the content alpha by `f` so the Image channel shows it there. */
          const float f = clamp_f(weight * filtered[3], 0.0f, 1.0f);
          const float a = clamp_f(r_factor[i], 0.0f, 1.0f);
          const float a_new = a + f * (1.0f - a);
          const float lay_weight = (a_new > 0.0f) ? f / a_new : 0.0f;
          for (const int k : IndexRange(3)) {
            s[k] += (filtered[k] - s[k]) * lay_weight;
          }
          const float alpha = clamp_f(s[3], 0.0f, 1.0f);
          s[3] = layer.tracks_content_alpha ? alpha + f * (1.0f - alpha) : a_new;
          r_factor[i] = a_new;
          continue;
        }
        for (const int k : IndexRange(3)) {
          s[k] += (filtered[k] - s[k]) * weight;
        }
      }
      continue;
    }
    if (correction.filter != 0) {
      /* A filter changes the colour and leaves the coverage and the content alpha as they are:
       * `c = lerp(c, f(c), opacity)`, the Mix the generator builds. */
      const float weight = clamp_f(correction.opacity, 0.0f, 1.0f);
      if (weight <= 0.0f) {
        continue;
      }
      const int tile_width = BLI_rcti_size_x(&tile);
      for (int64_t i = 0; i < count; i++) {
        /* The texel's canvas position: a per-texel filter (Deband) reads it for its noise. */
        const int texel_xy[2] = {tile.xmin + int(i % tile_width), tile.ymin + int(i / tile_width)};
        float *s = r_color + i * 4;
        float filtered[3] = {s[0], s[1], s[2]};
        const float strength_mul = composite_filter_color(correction.filter,
                                                          correction.filter_params,
                                                          correction.filter_ramp,
                                                          correction.filter_curves,
                                                          texel_xy,
                                                          filtered);
        for (const int k : IndexRange(3)) {
          s[k] += (filtered[k] - s[k]) * weight * strength_mul;
        }
      }
      continue;
    }
    if ((correction.ibuf == nullptr && !correction.has_constant_color &&
         correction.grey_buffer == nullptr && correction.grey_slice == nullptr &&
         !correction.gradient.enabled) ||
        correction.opacity <= 0.0f)
    {
      continue;
    }
    Vector<float> anchor_slice_storage;
    Vector<float> anchor_coverage_tile;
    const float *anchor_slice = nullptr;
    const float *anchor_coverage = nullptr;
    if (correction.grey_slice != nullptr) {
      anchor_slice_storage.resize(count * 4);
      paint_layer_slice_color_decode_tile(
          *correction.grey_slice, tile, anchor_slice_storage.data());
      anchor_slice = anchor_slice_storage.data();
      if (correction.anchor_point_coverage != nullptr) {
        anchor_coverage_tile.resize(count * 4);
        composite_decode_tile(
            correction.anchor_point_coverage, nullptr, tile, anchor_coverage_tile.data());
        anchor_coverage = anchor_coverage_tile.data();
      }
    }
    else if (correction.grey_buffer != nullptr) {
      anchor_slice_storage.resize(count * 4);
      composite_decode_tile(
          correction.grey_buffer, nullptr, tile, anchor_slice_storage.data());
      anchor_slice = anchor_slice_storage.data();
      if (correction.anchor_point_coverage != nullptr) {
        anchor_coverage_tile.resize(count * 4);
        composite_decode_tile(
            correction.anchor_point_coverage, nullptr, tile, anchor_coverage_tile.data());
        anchor_coverage = anchor_coverage_tile.data();
      }
    }
    if (correction.anchor_point_coverage_ibuf != nullptr) {
      anchor_coverage_tile.resize(count * 4);
      composite_decode_tile(correction.anchor_point_coverage_ibuf,
                            correction.anchor_point_coverage_colorspace_name,
                            tile,
                            anchor_coverage_tile.data());
      anchor_coverage = anchor_coverage_tile.data();
    }
    if (correction.ibuf != nullptr) {
      correction_storage.resize(count * 4);
      composite_decode_tile(
          correction.ibuf, correction.colorspace_name, tile, correction_storage.data());
    }
    Vector<float> text_coverage_tile;
    if (correction.coverage_ibuf != nullptr) {
      text_coverage_tile.resize(count * 4);
      composite_decode_tile(correction.coverage_ibuf,
                            correction.coverage_colorspace_name,
                            tile,
                            text_coverage_tile.data());
    }
    const int tile_width = BLI_rcti_size_x(&tile);
    for (int64_t i = 0; i < count; i++) {
      /* A flat colour covers by its opacity alone: its alpha is content alpha, which a Fill row's
       * is too, and is no part of the factor. A Gradient covers by its ramp's alpha, as a row's
       * does. */
      float gradient_color[4];
      const float *c = nullptr;
      if (correction.gradient.enabled) {
        const int tx = int(i % tile_width);
        const int ty = int(i / tile_width);
        if (!BKE_paint_material_generator_sample(
                correction.gradient, tile.xmin + tx, tile.ymin + ty, gradient_color))
        {
          /* Outside the UV islands the correction, like a row, lays nothing. */
          continue;
        }
        c = gradient_color;
      }
      else if (anchor_slice != nullptr) {
        c = anchor_slice + i * 4;
      }
      else {
        c = (correction.ibuf != nullptr) ? correction_storage.data() + i * 4 :
                                           correction.constant_color;
      }
      float *s = r_color + i * 4;
      float correction_factor = 1.0f;
      if (anchor_coverage != nullptr) {
        /* A reader's slice covers by the coverage it was rendered with, whether the colour comes
         * live or from its bake; the colour map's own alpha is content alpha, not coverage. */
        const float *cov = anchor_coverage + i * 4;
        correction_factor = (cov[0] + cov[1] + cov[2]) / 3.0f;
      }
      else if ((correction.ibuf != nullptr && !correction.is_mesh_map) ||
               correction.gradient.enabled)
      {
        correction_factor = c[3];
      }
      if (!text_coverage_tile.is_empty()) {
        /* A Text Decal covers only where its text is, whatever colour the channel holds. */
        correction_factor *= clamp_f(text_coverage_tile[i * 4 + 3], 0.0f, 1.0f);
      }
      const float f = clamp_f(correction.opacity * correction_factor, 0.0f, 1.0f);
      const float a = clamp_f(r_factor[i], 0.0f, 1.0f);

      float blended[4] = {s[0], s[1], s[2], s[3]};
      if (correction.blend == CompositeBlend::NormalCombine) {
        /* Where the row has no content its colour is the map's empty black, which decodes to a
         * tangent of `(-1, -1, -1)`: the flat normal stands in by the coverage, as in the graph. */
        blended[0] = 0.5f + (s[0] - 0.5f) * a;
        blended[1] = 0.5f + (s[1] - 0.5f) * a;
        blended[2] = 1.0f + (s[2] - 1.0f) * a;
      }
      blend_row_linear(blended, c, correction.blend, 1.0f);

      const float a_new = a + f * (1.0f - a);
      const float weight = (a_new > 0.0f) ? f / a_new : 0.0f;
      for (const int k : IndexRange(3)) {
        const float c_eff = c[k] + (blended[k] - c[k]) * a;
        s[k] += (c_eff - s[k]) * weight;
      }
      /* The fourth component follows the over model on its own where it is a content alpha. */
      const float alpha = clamp_f(s[3], 0.0f, 1.0f);
      s[3] = layer.tracks_content_alpha ? alpha + f * (1.0f - alpha) : a_new;
      r_factor[i] = a_new;
    }
  }

  /* The mask clips the layer, corrections included. */
  for (int64_t i = 0; i < count; i++) {
    float mask_value = 1.0f;
    if (mask != nullptr) {
      const float *m = mask + i * 4;
      const float value = layer.mask_from_alpha ? m[3] : (m[0] + m[1] + m[2]) / 3.0f;
      mask_value = (1.0f - layer.mask_influence) +
                   layer.mask_influence * clamp_f(value, 0.0f, 1.0f);
    }
    r_factor[i] *= mask_value;
  }

  /* The mask stack lays its coverage over a factor `M` that starts at one, item by item, the last
   * on top: `M = blend(M, C, A * op)`, the Mix the generator builds for the same item, so a
   * correction can bring back what the base hid but never conjure content the row does not have
   * (the row's coverage is scaled by `M` afterwards). The base is the Multiply item, which over one
   * is `1 - A * op * (1 - C)`. A transparent texel (A = 0) leaves the factor alone, which is what a
   * fresh mask map must do. */
  if (!layer.mask_items.is_empty()) {
    /* Decode every item's map once for the tile, then reduce per texel through the one arithmetic
     * the strokes share (#BKE_paint_material_mask_factor_eval), so the canvas a stroke paints and
     * the canvas the render shows cannot disagree about what a mask hides. */
    const int item_count = layer.mask_items.size();
    Vector<Vector<float>> item_storage(item_count);
    Vector<Vector<float>> coverage_storage(item_count);
    Vector<const float *> item_samples(item_count, nullptr);
    Vector<const float *> coverage_samples(item_count, nullptr);
    for (const int item_i : IndexRange(item_count)) {
      const PaintMaterialCompositeMaskBuffer &item = layer.mask_items[item_i];
      if (item.grey_slice != nullptr) {
        /* A tile-sized float transient, not a full-canvas materialization. The 5-argument float
         * eval is kept on purpose: the half eval does no premultiplied straighten (this composite
         * path needs one) and reads `pixel_index * 4` with no row stride, while the tile is a
         * sub-rectangle of the full slice. */
        item_storage[item_i].resize(count * 4);
        paint_layer_slice_color_decode_tile(
            *item.grey_slice, tile, item_storage[item_i].data());
        item_samples[item_i] = item_storage[item_i].data();
      }
      else if (item.ibuf != nullptr) {
        item_storage[item_i].resize(count * 4);
        composite_decode_tile(item.ibuf, item.colorspace_name, tile, item_storage[item_i].data());
        item_samples[item_i] = item_storage[item_i].data();
      }
      if (item.coverage_ibuf != nullptr) {
        coverage_storage[item_i].resize(count * 4);
        composite_decode_tile(item.coverage_ibuf,
                              item.coverage_colorspace_name,
                              tile,
                              coverage_storage[item_i].data());
        coverage_samples[item_i] = coverage_storage[item_i].data();
      }
    }
    const int tile_width = BLI_rcti_size_x(&tile);
    for (int64_t i = 0; i < count; i++) {
      const PaintMaterialCompositeTexel texel{
          tile.xmin + int(i % tile_width), tile.ymin + int(i / tile_width)};
      r_factor[i] *= BKE_paint_material_mask_factor_eval(
          layer.mask_items.as_span(), item_samples, coverage_samples, i, texel);
    }
  }

  /* A Compare Height record decides the row's visibility everywhere else: where its height lost,
   * the row lays nothing in any channel. The description rendered the mask once (the Height
   * channel of the rows below against the row's own record); here it only clips the factor, the
   * same factor the generated graph multiplies the won node into. The Height channel itself
   * describes no mask: its own blend already carries the comparison. */
  if (layer.height_won_ibuf != nullptr) {
    Vector<float> won_storage;
    won_storage.resize(count * 4);
    composite_decode_tile(layer.height_won_ibuf, nullptr, tile, won_storage.data());
    for (int64_t i = 0; i < count; i++) {
      r_factor[i] *= clamp_f(won_storage[i * 4], 0.0f, 1.0f);
    }
  }
}

/**
 * Whether a layer paints anything: it has a map, or a flat colour. The one rule behind both the
 * validation of a hand-built stack (which refuses an empty layer) and the building of a stack from
 * image layers (which leaves one out).
 */
template<typename LayerT>
static bool composite_layer_has_content(const LayerT &layer, const bool has_map)
{
  return has_map || layer.has_constant_color || layer.adjustment_filter != 0 ||
         layer.gradient.enabled;
}

static void composite_folder_accumulate(const PaintMaterialCompositeLayer &folder,
                                        const rcti &tile,
                                        float *r_straight,
                                        float *r_coverage);

/**
 * Render \a layer to tile-sized buffers: its straight colour and the coverage it blends by, before
 * its own opacity. A folder is rendered through its isolated contents.
 */
static void composite_layer_apply(const PaintMaterialCompositeLayer &layer,
                                  const rcti &tile,
                                  float *r_color,
                                  float *r_factor)
{
  if (!layer.is_folder) {
    composite_layer_render(layer, tile, nullptr, nullptr, r_color, r_factor);
    return;
  }
  const int64_t count = int64_t(BLI_rcti_size_x(&tile)) * BLI_rcti_size_y(&tile);
  Vector<float> sub_color(count * 4);
  Vector<float> sub_coverage(count);
  composite_folder_accumulate(layer, tile, sub_color.data(), sub_coverage.data());
  composite_layer_render(
      layer, tile, sub_color.data(), sub_coverage.data(), r_color, r_factor);
}

/**
 * Accumulate a folder's contents in isolation: the pre-multiplied colour `P` and the coverage `a`
 * start at zero, and each child lays itself over them. With `S = P / a` the straight colour so far
 * and `f` the child's factor:
 *   c_eff = lerp(c, blend(S, c), a)   (where nothing is below yet a child is its own colour)
 *   P'    = lerp(P, c_eff, f)
 *   a'    = a + f * (1 - a)
 * The result is `S` and `a`, which the folder row then reads like a map and its alpha. The
 * generator builds the same nodes per row, so the two cannot disagree.
 */
static void composite_folder_accumulate(const PaintMaterialCompositeLayer &folder,
                                        const rcti &tile,
                                        float *r_straight,
                                        float *r_coverage)
{
  const int64_t count = int64_t(BLI_rcti_size_x(&tile)) * BLI_rcti_size_y(&tile);

  Vector<float> premul(count * 4, 0.0f);
  Vector<float> coverage(count, 0.0f);
  Vector<float> child_color(count * 4);
  Vector<float> child_factor(count);

  for (const PaintMaterialCompositeLayer &child : folder.children) {
    if (!child.enabled) {
      continue;
    }
    composite_layer_apply(child, tile, child_color.data(), child_factor.data());

    for (int64_t i = 0; i < count; i++) {
      const float f = clamp_f(child.opacity * child_factor[i], 0.0f, 1.0f);
      const float a = coverage[i];
      float straight[4] = {0.0f, 0.0f, 0.0f, 0.0f};
      if (a > 0.0f) {
        for (const int k : IndexRange(4)) {
          straight[k] = premul[i * 4 + k] / a;
        }
      }
      /* The row's blend at full factor, then the mix towards its own colour by what is there. */
      float blended[4] = {straight[0], straight[1], straight[2], straight[3]};
      /* The folder accumulates its own coverage (`coverage[i] = a + f * (1 - a)`) beside the
       * premultiplied colour, so this inner blend lays no coverage of its own. */
      composite_row_blend(blended,
                          child_color.data() + i * 4,
                          child.blend,
                          child.height_blend,
                          child.height_scale,
                          1.0f,
                          /*coverage_alpha=*/false);
      const float *c = child_color.data() + i * 4;
      for (const int k : IndexRange(4)) {
        const float c_eff = c[k] + (blended[k] - c[k]) * a;
        premul[i * 4 + k] = premul[i * 4 + k] * (1.0f - f) + c_eff * f;
      }
      coverage[i] = a + f * (1.0f - a);
    }
  }

  for (int64_t i = 0; i < count; i++) {
    const float a = coverage[i];
    if (a > 0.0f) {
      for (const int k : IndexRange(4)) {
        r_straight[i * 4 + k] = premul[i * 4 + k] / a;
      }
    }
    else {
      zero_v4(r_straight + i * 4);
    }
    r_coverage[i] = a;
  }
}

static bool composite_layers_validate_linear(Span<PaintMaterialCompositeLayer> layers,
                                             int width,
                                             int height);

/** Whether the buffers of \a layer -- and, for a folder, of everything it holds -- are usable. */
static bool composite_layer_validate_linear(const PaintMaterialCompositeLayer &layer,
                                            const int width,
                                            const int height)
{
  if (layer.is_folder) {
    /* A folder carries no buffers of its own; its contents are what has to be usable. Validated in
     * place: a stack built from copies would deep-copy every nested layer per call. */
    return composite_layers_validate_linear(
        Span<PaintMaterialCompositeLayer>(layer.children.data(), int64_t(layer.children.size())),
        width,
        height);
  }
  if (layer.gradient.enabled && (layer.gradient.width <= 0 || layer.gradient.height <= 0)) {
    /* Without a map the size has to come from the description; a zero would read every texel at
     * the same UV. */
    return false;
  }
  if (layer.color_slice != nullptr) {
    int slice_width = 0;
    int slice_height = 0;
    paint_layer_slice_color_dimensions(*layer.color_slice, slice_width, slice_height);
    if (slice_width != width || slice_height != height) {
      return false;
    }
  }
  else if (layer.color_ibuf != nullptr) {
    if (!composite_ibuf_is_rgba(layer.color_ibuf, width, height)) {
      return false;
    }
  }
  else if (!composite_layer_has_content(layer, false)) {
    return false;
  }
  if (layer.anchor_point_coverage != nullptr &&
      !composite_ibuf_is_coverage(layer.anchor_point_coverage.get(), width, height))
  {
    return false;
  }
  if (layer.mask_ibuf != nullptr &&
      !composite_mask_ibuf_is_valid(layer.mask_ibuf, width, height))
  {
    return false;
  }
  for (const PaintMaterialCompositeMaskBuffer &item : layer.mask_items) {
    if (item.ibuf != nullptr && !composite_mask_ibuf_is_valid(item.ibuf, width, height)) {
      return false;
    }
    /* A coverage operator's own map: absent is fine (it samples as `match = 0`), present has to be
     * a readable buffer of the stack's dimensions like any mask. */
    if (item.coverage_ibuf != nullptr &&
        !composite_mask_ibuf_is_valid(item.coverage_ibuf, width, height))
    {
      return false;
    }
    if (item.grey_slice != nullptr) {
      int slice_width = 0;
      int slice_height = 0;
      paint_layer_slice_color_dimensions(*item.grey_slice, slice_width, slice_height);
      if (slice_width != width || slice_height != height) {
        return false;
      }
    }
    else if (item.grey_buffer != nullptr &&
             !composite_mask_ibuf_is_valid(item.grey_buffer, width, height))
    {
      return false;
    }
  }
  for (const PaintMaterialCompositeCorrectionBuffer &correction : layer.content_corrections) {
    if (correction.ibuf != nullptr && !composite_ibuf_is_rgba(correction.ibuf, width, height)) {
      return false;
    }
    if (correction.coverage_ibuf != nullptr &&
        !composite_ibuf_is_rgba(correction.coverage_ibuf, width, height))
    {
      return false;
    }
    if (correction.effect_color != nullptr &&
        !composite_effect_ibuf_is_valid(correction.effect_color,
                                        correction.effect_cropped,
                                        correction.effect_origin,
                                        width,
                                        height))
    {
      return false;
    }
    if (correction.grey_slice != nullptr) {
      int slice_width = 0;
      int slice_height = 0;
      paint_layer_slice_color_dimensions(*correction.grey_slice, slice_width, slice_height);
      if (slice_width != width || slice_height != height) {
        return false;
      }
    }
    else if (correction.grey_buffer != nullptr &&
             !composite_ibuf_is_rgba(correction.grey_buffer, width, height))
    {
      return false;
    }
    if (correction.anchor_point_coverage != nullptr &&
        !composite_ibuf_is_coverage(correction.anchor_point_coverage, width, height))
    {
      return false;
    }
    /* A baked reader's coverage map is read tile by tile like the colour map: a bake of another
     * size or format would be read past its end. */
    if (correction.anchor_point_coverage_ibuf != nullptr &&
        !composite_ibuf_is_rgba(correction.anchor_point_coverage_ibuf, width, height))
    {
      return false;
    }
  }
  return true;
}

static bool composite_layers_validate_linear(const Span<PaintMaterialCompositeLayer> layers,
                                             const int width,
                                             const int height)
{
  bool any_enabled = false;
  for (const PaintMaterialCompositeLayer &layer : layers) {
    if (!layer.enabled) {
      continue;
    }
    if (!composite_layer_validate_linear(layer, width, height)) {
      return false;
    }
    any_enabled = true;
  }
  return any_enabled;
}

static bool composite_stack_validate_linear(const PaintMaterialCompositeStack &stack)
{
  if (stack.width <= 0 || stack.height <= 0 || stack.layers.is_empty()) {
    return false;
  }
  return composite_layers_validate_linear(stack.layers, stack.width, stack.height);
}

/** One 256x256 tile: the scratch a layer is decoded and mixed in, never a full-size copy. */
static constexpr int COMPOSITE_TILE_SIZE = 256;

PaintMaterialCompositeLinearTarget PaintMaterialCompositeLinearTarget::frame(
    const MutableSpan<float> storage, const int width)
{
  PaintMaterialCompositeLinearTarget target;
  target.pixels = storage;
  target.row_stride = int64_t(width) * 4;
  return target;
}

PaintMaterialCompositeLinearTarget PaintMaterialCompositeLinearTarget::packed(
    const MutableSpan<float> storage, const rcti &area)
{
  PaintMaterialCompositeLinearTarget target;
  target.pixels = storage;
  target.row_stride = int64_t(BLI_rcti_size_x(&area)) * 4;
  return target;
}

PaintMaterialCompositeLinearTarget PaintMaterialCompositeLinearTarget::in_frame(
    const MutableSpan<float> storage, const int width, const rcti &area)
{
  PaintMaterialCompositeLinearTarget target;
  const int64_t offset = (int64_t(area.ymin) * width + area.xmin) * 4;
  if (offset <= storage.size()) {
    target.pixels = storage.drop_front(offset);
  }
  target.row_stride = int64_t(width) * 4;
  return target;
}

bool BKE_paint_material_composite_eval_linear(const PaintMaterialCompositeStack &stack,
                                              const PaintMaterialCompositeLinearTarget &target,
                                              const rcti *region,
                                              PaintMaterialCompositeEvalStats *r_stats)
{
  if (!composite_stack_validate_linear(stack)) {
    return false;
  }
  rcti area;
  if (!BKE_paint_material_composite_area_get(stack.width, stack.height, region, area)) {
    /* Nothing of the tagged region is inside the buffer; the composite is already correct. */
    if (r_stats != nullptr) {
      *r_stats = {};
    }
    return true;
  }

  /* Refused, never written out of bounds: a target that does not describe the area would
   * otherwise be a silent overrun. */
  const int64_t area_width = BLI_rcti_size_x(&area);
  const int64_t area_height = BLI_rcti_size_y(&area);
  if (target.row_stride < area_width * 4 ||
      target.pixels.size() < (area_height - 1) * target.row_stride + area_width * 4)
  {
    return false;
  }

  const double start_time = BLI_time_now_seconds();
  struct TileScratch {
    Vector<float> tile_storage;
    Vector<float> color_storage;
    Vector<float> factor_storage;
  };
  threading::EnumerableThreadSpecific<TileScratch> scratch_per_thread;
  std::atomic<int> layers_evaluated = 0;

  /* Tiles share nothing: each reads the layers' buffers and writes its own part of the target, so
   * they run in parallel. One tile is already enough work to be a task of its own. */
  const int tiles_x = (int(area_width) + COMPOSITE_TILE_SIZE - 1) / COMPOSITE_TILE_SIZE;
  const int tiles_y = (int(area_height) + COMPOSITE_TILE_SIZE - 1) / COMPOSITE_TILE_SIZE;
  threading::parallel_for(IndexRange(int64_t(tiles_x) * tiles_y), 1, [&](const IndexRange range) {
    TileScratch &scratch = scratch_per_thread.local();
    Vector<float> &tile_storage = scratch.tile_storage;
    Vector<float> &color_storage = scratch.color_storage;
    Vector<float> &factor_storage = scratch.factor_storage;

    for (const int64_t tile_index : range) {
      const int tile_x = area.xmin + int(tile_index % tiles_x) * COMPOSITE_TILE_SIZE;
      const int tile_y = area.ymin + int(tile_index / tiles_x) * COMPOSITE_TILE_SIZE;
      rcti tile;
      BLI_rcti_init(&tile,
                    tile_x,
                    min_ii(tile_x + COMPOSITE_TILE_SIZE, area.xmax),
                    tile_y,
                    min_ii(tile_y + COMPOSITE_TILE_SIZE, area.ymax));
      const int tw = BLI_rcti_size_x(&tile);
      const int th = BLI_rcti_size_y(&tile);
      const int64_t count = int64_t(tw) * th;
      tile_storage.resize(count * 4);
      color_storage.resize(count * 4);
      factor_storage.resize(count);
      float *tile_dst = tile_storage.data();

      /* The tile starts from the shared bottom colour and every layer, the lowest included, is
       * blended over it like any other. */
      for (int64_t i = 0; i < count; i++) {
        if (stack.has_bottom_color) {
          copy_v4_v4(tile_dst + i * 4, stack.bottom_color);
        }
        else {
          zero_v4(tile_dst + i * 4);
        }
      }

      int tile_layers_evaluated = 0;
      for (const PaintMaterialCompositeLayer &layer : stack.layers) {
        /* A layer that blends by nothing leaves the tile as it is; do not decode its buffers. */
        if (!layer.enabled || layer.opacity <= 0.0f) {
          continue;
        }
        if (layer.adjustment_filter != 0) {
          /* The adjustment's colour is the stack so far, filtered; its row then lays it as any
           * other, by its blend, opacity and mask. */
          for (int64_t i = 0; i < count; i++) {
            /* The texel's canvas position, as the correction path reads it for a per-texel filter. */
            const int texel_xy[2] = {tile.xmin + int(i % tw), tile.ymin + int(i / tw)};
            float *c = color_storage.data() + i * 4;
            copy_v4_v4(c, tile_dst + i * 4);
            float filtered[3] = {c[0], c[1], c[2]};
            const float strength_mul = composite_filter_color(layer.adjustment_filter,
                                                              layer.adjustment_params,
                                                              layer.adjustment_ramp,
                                                              layer.adjustment_curves,
                                                              texel_xy,
                                                              filtered);
            /* Applied in full unless the ramp's stop alpha lowers it; `c[3]` is left as it is. */
            for (const int k : IndexRange(3)) {
              /* The exact result at full strength, so other filters keep their bits. */
              c[k] = (strength_mul == 1.0f) ? filtered[k] :
                                              c[k] + (filtered[k] - c[k]) * strength_mul;
            }
          }
        }
        composite_layer_apply(layer, tile, color_storage.data(), factor_storage.data());
        for (int64_t i = 0; i < count; i++) {
          composite_row_blend(tile_dst + i * 4,
                              color_storage.data() + i * 4,
                              layer.blend,
                              layer.height_blend,
                              layer.height_scale,
                              layer.opacity * factor_storage[i],
                              stack.coverage_alpha);
        }
        tile_layers_evaluated++;
      }
      layers_evaluated += tile_layers_evaluated;

      /* Copy the tile back into the caller's buffer; only the region is ever touched. */
      for (int row = 0; row < th; row++) {
        float *dst_row = target.pixels.data() +
                         int64_t(tile.ymin - area.ymin + row) * target.row_stride +
                         int64_t(tile.xmin - area.xmin) * 4;
        memcpy(dst_row, tile_dst + int64_t(row) * tw * 4, size_t(tw) * 4 * sizeof(float));
      }
    }
  });

  if (r_stats != nullptr) {
    r_stats->elapsed_seconds = BLI_time_now_seconds() - start_time;
    r_stats->layers_evaluated = layers_evaluated.load();
    r_stats->pixels_processed = int64_t(BLI_rcti_size_x(&area)) * BLI_rcti_size_y(&area);
  }
  return true;
}

bool BKE_paint_material_composite_colorspace_is_converted(const ColorSpace *colorspace)
{
  return colorspace != nullptr && !IMB_colormanagement_space_is_data(colorspace) &&
         !IMB_colormanagement_space_is_scene_linear(colorspace);
}

void BKE_paint_material_composite_linear_to_byte(MutableSpan<float> linear,
                                                 const rcti &area,
                                                 ImBuf &r_dst)
{
  /* The color encoding the byte output is written in: the buffer's own colorspace, so the preview
   * and a saved map are the same pixels. Null (a plain ImBuf) leaves the scene-linear values as
   * they are, which is what a test comparing one raw pixel wants. */
  const char *colorspace_name = composite_buffer_colorspace_name(&r_dst);
  const ColorSpace *colorspace = (colorspace_name != nullptr) ?
                                     IMB_colormanagement_space_get_named(colorspace_name) :
                                     nullptr;
  const bool encode = BKE_paint_material_composite_colorspace_is_converted(colorspace);

  const int area_width = BLI_rcti_size_x(&area);
  const int rows_num = BLI_rcti_size_y(&area);
  if (area_width <= 0 || rows_num <= 0) {
    return;
  }
  uchar *pixels = r_dst.byte_data_for_write();
  if (pixels == nullptr) {
    return;
  }

  /* Rows are independent: convert and quantize them in parallel, as the evaluation above already
   * does. Each band gets its own OCIO call over its packed rows, so the conversion is spread across
   * the threads too; a CPUProcessor is immutable, so the same one may convert the bands
   * concurrently. The math per texel is the one a whole-area call would do. The source is packed to
   * the area while the destination is a window of the frame, so the row offsets differ by
   * `area.xmin` and the frame's own width. */
  const int grain = std::max(1, 65536 / std::max(area_width, 1));
  threading::parallel_for(IndexRange(rows_num), grain, [&](const IndexRange range) {
    if (encode) {
      IMB_colormanagement_scene_linear_to_colorspace(
          linear.data() + range.first() * int64_t(area_width) * 4,
          area_width,
          int(range.size()),
          4,
          colorspace);
    }
    for (const int row_index : range) {
      const float *row = linear.data() + int64_t(row_index) * area_width * 4;
      uchar *out = pixels + (int64_t(area.ymin + row_index) * r_dst.x + area.xmin) * 4;
      for (int64_t i = 0; i < int64_t(area_width) * 4; i++) {
        out[i] = uchar(clamp_i(int(row[i] * 255.0f + 0.5f), 0, 255));
      }
    }
  });
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Image Layer Acquisition
 * \{ */

/* Test-only hooks: how often a stack acquired its buffers, and how often a Compare mask had to be
 * resampled onto another grid. Both count work that a caller can all too easily pay once per
 * region instead of once per stack, so the tests assert the counts rather than guess them from a
 * timer. */
static std::atomic<int> composite_acquire_calls = 0;
static std::atomic<int> composite_height_won_resamples = 0;

int paint_material_composite_acquire_call_count()
{
  return composite_acquire_calls;
}

void paint_material_composite_acquire_call_count_reset()
{
  composite_acquire_calls = 0;
}

int paint_material_composite_height_won_resample_count()
{
  return composite_height_won_resamples;
}

void paint_material_composite_height_won_resample_count_reset()
{
  composite_height_won_resamples = 0;
}

static ImBuf *composite_image_acquire(Image *image,
                                      const ImageUser *iuser,
                                      Vector<CompositeImageLock> &r_locks,
                                      const int fallback_tile = 0)
{
  if (image == nullptr) {
    return nullptr;
  }
  /* Acquiring writes to the #ImageUser, and the material's copy is not this code's to mutate. */
  ImageUser iuser_local;
  if (iuser != nullptr) {
    iuser_local = *iuser;
  }
  else {
    BKE_imageuser_default(&iuser_local);
  }
  /* A projected row bakes one UDIM tile at a time and reads the same tile of its source map. */
  if (fallback_tile > 0 && image->source == IMA_SRC_TILED &&
      (iuser == nullptr || iuser_local.tile == 0))
  {
    iuser_local.tile = fallback_tile;
  }

  CompositeImageLock entry;
  entry.image = image;
  entry.ibuf = BKE_image_acquire_ibuf(image, &iuser_local, &entry.lock);
  if (entry.ibuf == nullptr) {
    return nullptr;
  }
  /* A buffer restored by an undo (or reloaded beside its image) can come back without the
   * colorspace pointer its pixels were stored in. The image's own setting is the authority, and
   * without it the evaluator would read an sRGB buffer as scene linear -- the double-encoded
   * result a Blur then writes. Fill it in rather than guess from the values. */
  if (image->colorspace_settings.name[0] != '\0') {
    const bool byte_missing =
        entry.ibuf->byte_buffer.data != nullptr && entry.ibuf->byte_buffer.colorspace == nullptr;
    const bool float_missing =
        entry.ibuf->float_buffer.data != nullptr && entry.ibuf->float_buffer.colorspace == nullptr;
    if (byte_missing) {
      IMB_colormanagement_assign_byte_colorspace(entry.ibuf, image->colorspace_settings.name);
    }
    else if (float_missing) {
      IMB_colormanagement_assign_float_colorspace(entry.ibuf, image->colorspace_settings.name);
    }
  }
  r_locks.append(entry);
  return entry.ibuf;
}

static void composite_images_release(Span<CompositeImageLock> locks)
{
  for (const CompositeImageLock &entry : locks) {
    if (entry.image == nullptr) {
      /* An owned buffer (a resample), not an acquisition. */
      IMB_freeImBuf(entry.ibuf);
    }
    else {
      BKE_image_release_ibuf(entry.image, entry.ibuf, entry.lock);
    }
  }
}

/** Hand \a ibuf, a buffer this evaluation made, to \a r_locks to be freed with the acquisitions. */
static void composite_image_own(ImBuf *ibuf, Vector<CompositeImageLock> &r_locks)
{
  CompositeImageLock entry;
  entry.ibuf = ibuf;
  r_locks.append(entry);
}

/**
 * The chain a map read goes through: \a row's own mapping last, the transform effects' steps
 * first in \a input_steps' order, only the enabled ones. The row's mapping joins only when it is
 * enabled, so a row that maps through its effects alone composes them alone.
 */
CompositeMappingChain composite_mapping_chain_build(
    const PaintMaterialCompositeMapping &mapping,
    const Span<PaintMaterialCompositeMapping> input_steps)
{
  CompositeMappingChain chain;
  chain.tangent_normal = mapping.tangent_normal;
  for (const PaintMaterialCompositeMapping &step : input_steps) {
    if (chain.steps_num == CompositeMappingChain::MAX_STEPS) {
      break;
    }
    /* A Decal-space step has no UV form: #composite_resample_effect_space reads it, and a read
     * that cannot (no frame to build, a coverage clip) leaves it out rather than folding UVs. */
    if (composite_mapping_step_is_decal(step)) {
      continue;
    }
    chain.steps[chain.steps_num++] = CompositeMappingTransform(step);
    /* A tangent-space Normal follows every step that moved its read point, not only the row's own
     * mapping: a row that remaps nothing (an identity Repeat mapping) still folds through its
     * Mirror effect, whose step owes the vector the same covariant flip the graph's side-sign
     * vector gives it (#BKE_paint_layers_input_transforms_get sets the step's flag). */
    chain.tangent_normal = chain.tangent_normal || step.tangent_normal;
  }
  if (mapping.enabled && chain.steps_num < CompositeMappingChain::MAX_STEPS) {
    chain.steps[chain.steps_num++] = CompositeMappingTransform(mapping);
  }
  return chain;
}

/**
 * Resample \a src onto a \a ref_width x \a ref_height grid through a composed UV mapping, as a
 * float RGBA premultiplied scene-linear ImBuf the caller owns.
 *
 * Each reference texel centre `((x + 0.5) / W, (y + 0.5) / H)` is transformed exactly like the
 * generated node chain does -- the transform effects' fold and rotate/scale/offset steps first,
 * the row's own mapping last, the composed lookup repeating at the end -- and the source is read
 * bilinearly at `u * W_src - 0.5` with Repeat edges, the texel-centre convention of the Image
 * Texture node. The taps are decoded to linear and filtered premultiplied, the way that node
 * filters before it un-premultiplies; the evaluator straightens the result on read, like every
 * float map. The grey a mask reduces (mean) is therefore read after the mapping.
 */
ImBuf *composite_resample_mapped(const ImBuf *src,
                                 const int ref_width,
                                 const int ref_height,
                                 const CompositeMappingChain &chain)
{
  if (src == nullptr || ref_width <= 0 || ref_height <= 0 || src->x <= 0 || src->y <= 0) {
    return nullptr;
  }
  bke::paint_perf::ScopedTimer perf_timer("composite_resample_mapped");
  perf_timer.note("src=%dx%d -> %dx%d steps=%d",
                  src->x,
                  src->y,
                  ref_width,
                  ref_height,
                  chain.steps_num);
  const bool src_is_float = src->byte_buffer.data == nullptr && src->float_buffer.data != nullptr;
  if (!src_is_float && src->byte_buffer.data == nullptr) {
    return nullptr;
  }
  const int src_channels = src->channels == 0 ? 4 : src->channels;
  ImBuf *dst = IMB_allocImBuf(uint(ref_width), uint(ref_height), ImBufFlags::FloatData);
  if (dst == nullptr || dst->float_data() == nullptr) {
    if (dst != nullptr) {
      IMB_freeImBuf(dst);
    }
    return nullptr;
  }
  dst->channels = 4;
  float *out = dst->float_data_for_write();
  /* The buffer's own colorspace, like the evaluator reads: a data buffer filters as stored. */
  const ColorSpace *colorspace = src_is_float ? src->float_buffer.colorspace :
                                                src->byte_buffer.colorspace;
  const bool decode = BKE_paint_material_composite_colorspace_is_converted(colorspace);
  /* A byte sRGB map is decoded by a table: the colour-management call per tap costs about as much
   * as everything else a tap does together, and a 4K map has 67 million of them. Any other
   * converted space keeps the call. */
  static const std::array<float, 256> srgb_byte_to_linear = []() {
    std::array<float, 256> table;
    for (const int i : IndexRange(256)) {
      table[i] = srgb_to_linearrgb(float(i) * (1.0f / 255.0f));
    }
    return table;
  }();
  const bool decode_by_table = decode && !src_is_float && colorspace != nullptr &&
                               IMB_colormanagement_space_name_is_srgb(
                                   IMB_colormanagement_colorspace_get_name(colorspace));
  /* One straight-linear tap at texel (tx, ty), re-premultiplied for the filter below: byte buffers
   * are straight-stored, float buffers premultiplied-stored, the convention the tile decode
   * assumes. */
  auto tap_straight = [&](const int tx, const int ty, float r_tap[4]) {
    if (!src_is_float) {
      const uchar *pixel = src->byte_data() + (int64_t(ty) * src->x + tx) * 4;
      if (decode_by_table) {
        r_tap[0] = srgb_byte_to_linear[pixel[0]];
        r_tap[1] = srgb_byte_to_linear[pixel[1]];
        r_tap[2] = srgb_byte_to_linear[pixel[2]];
      }
      else {
        r_tap[0] = float(pixel[0]) / 255.0f;
        r_tap[1] = float(pixel[1]) / 255.0f;
        r_tap[2] = float(pixel[2]) / 255.0f;
      }
      r_tap[3] = float(pixel[3]) / 255.0f;
    }
    else {
      const float *pixel = src->float_buffer.data + (int64_t(ty) * src->x + tx) * src_channels;
      r_tap[0] = pixel[0];
      /* A one-channel float buffer is a grey, the convention the tile decode reads it by: the
       * resample has to keep that, or a mask resampled onto another grid would read a third of
       * its value. */
      r_tap[1] = src_channels == 1 ? pixel[0] : (src_channels > 1 ? pixel[1] : 0.0f);
      r_tap[2] = src_channels == 1 ? pixel[0] : (src_channels > 2 ? pixel[2] : 0.0f);
      r_tap[3] = src_channels == 4 ? pixel[3] : 1.0f;
      if (r_tap[3] > 0.0f) {
        const float inv = 1.0f / r_tap[3];
        r_tap[0] *= inv;
        r_tap[1] *= inv;
        r_tap[2] *= inv;
      }
    }
    if (decode && !decode_by_table) {
      IMB_colormanagement_colorspace_to_scene_linear_v4(r_tap, false, colorspace);
    }
    r_tap[0] *= r_tap[3];
    r_tap[1] *= r_tap[3];
    r_tap[2] *= r_tap[3];
  };
  auto wrap_texel = [](const int i, const int n) {
    const int r = i % n;
    return r < 0 ? r + n : r;
  };
  const auto resample_row = [&](const int y) {
    const float v = (float(y) + 0.5f) / float(ref_height);
    for (int x = 0; x < ref_width; x++) {
      const float u = (float(x) + 0.5f) / float(ref_width);
      /* The transform effects' steps first, the row's own mapping last: rotate first, then scale
       * along the canvas axes, the transform the gizmo's rectangle shows, which keeps a
       * non-uniform scale from shearing the pattern. An axis that clips reads transparent outside
       * [0, 1); the row covers by the map's own alpha, so the texel leaves the coverage there,
       * which is what the generated graph's clip factor does to the map's Alpha. The composed
       * lookup repeats at the end, the way the graph's Image Texture extension does. */
      float uu;
      float vv;
      float step_sides[CompositeMappingChain::MAX_STEPS][2];
      const bool inside = chain.apply(u, v, uu, vv, step_sides);
      float *p = out + (int64_t(y) * ref_width + x) * 4;
      if (!inside) {
        p[0] = p[1] = p[2] = p[3] = 0.0f;
        continue;
      }
      const float su = uu * float(src->x) - 0.5f;
      const float sv = vv * float(src->y) - 0.5f;
      const int x0 = int(floorf(su));
      const int y0 = int(floorf(sv));
      const float a = su - float(x0);
      const float b = sv - float(y0);
      float t00[4], t10[4], t01[4], t11[4];
      tap_straight(wrap_texel(x0, src->x), wrap_texel(y0, src->y), t00);
      tap_straight(wrap_texel(x0 + 1, src->x), wrap_texel(y0, src->y), t10);
      tap_straight(wrap_texel(x0, src->x), wrap_texel(y0 + 1, src->y), t01);
      tap_straight(wrap_texel(x0 + 1, src->x), wrap_texel(y0 + 1, src->y), t11);
      for (const int k : IndexRange(4)) {
        p[k] = (1.0f - a) * (1.0f - b) * t00[k] + a * (1.0f - b) * t10[k] +
               (1.0f - a) * b * t01[k] + a * b * t11[k];
      }
      if (chain.tangent_normal && p[3] > 0.0f) {
        /* The mapping moved only the read point; the tangent-space vectors follow it. Each step's
         * inverse on a direction is `side * R^T * S^-1` (flipped by the scale's sign, then rotated
         * back), the covariant counterpart of that step's `S * R * fold`; the magnitude of the
         * scale does not turn a direction. A Mirror fold turns the component along each folded
         * axis per texel, by the side of its center the coordinate entering the step reads from --
         * the same per-texel flip the graph's side-sign vector does. The last step's inverse acts
         * first. Un-premultiply first so the alpha does not skew the decode. */
        const float inv_alpha = 1.0f / p[3];
        float normal_xy[2] = {2.0f * p[0] * inv_alpha - 1.0f, 2.0f * p[1] * inv_alpha - 1.0f};
        const float nz = 2.0f * p[2] * inv_alpha - 1.0f;
        chain.remap_tangent_normal(step_sides, normal_xy);
        p[0] = (0.5f * normal_xy[0] + 0.5f) * p[3];
        p[1] = (0.5f * normal_xy[1] + 0.5f) * p[3];
        p[2] = (0.5f * nz + 0.5f) * p[3];
      }
    }
  };
  /* The source is only read and every row writes its own output texels, so rows run unsynchronized;
   * a slider drag rebuilds the composite, and this is the cost of each step. */
  threading::parallel_for(IndexRange(ref_height), 8, [&](const IndexRange rows) {
    for (const int y : rows) {
      resample_row(y);
    }
  });
  /* Premultiplied scene-linear, like every float map the evaluator straightens on read. A fresh
   * ImBuf's float colorspace is null, so it is assigned rather than written through. */
  IMB_colormanagement_assign_float_colorspace(
      dst, IMB_colormanagement_role_colorspace_name_get(COLOR_ROLE_SCENE_LINEAR));
  return dst;
}

/**
 * Resample \a src (a MESH_MAP atlas) onto a \a ref_width x \a ref_height grid, as a float RGBA
 * scene-linear ImBuf the caller owns.
 *
 * The mapping matches the generator's Image Texture sampling: the reference texel centre
 * `(x + 0.5) / W_ref` is looked up in the atlas at `u * W_atlas - 0.5`, bilinearly filtered with
 * Extend clamping, so a differently sized atlas agrees between the graph and the CPU, including at
 * the borders. The atlas is Non-Color and its alpha is ignored (alpha 1). A scalar atlas
 * (#scalar) contributes its R spread across the RGB, the grey the generator's Separate/Combine
 * pair builds; an RGB atlas passes its stored RGB through.
 */
static ImBuf *composite_resample_mesh_map(const ImBuf *src,
                                          const int ref_width,
                                          const int ref_height,
                                          const bool scalar)
{
  if (src == nullptr || ref_width <= 0 || ref_height <= 0) {
    return nullptr;
  }
  ImBuf *dst = IMB_allocImBuf(uint(ref_width), uint(ref_height), ImBufFlags::FloatData);
  if (dst == nullptr || dst->float_data() == nullptr) {
    if (dst != nullptr) {
      IMB_freeImBuf(dst);
    }
    return nullptr;
  }
  dst->channels = 4;
  float *out = dst->float_data_for_write();
  const bool src_is_float = src->byte_buffer.data == nullptr && src->float_buffer.data != nullptr;
  const int channels = src->channels == 0 ? 4 : src->channels;
  for (int y = 0; y < ref_height; y++) {
    const float v = (float(y) + 0.5f) / float(ref_height);
    const float sv = v * float(src->y) - 0.5f;
    for (int x = 0; x < ref_width; x++) {
      const float u = (float(x) + 0.5f) / float(ref_width);
      const float su = u * float(src->x) - 0.5f;
      float *p = out + (int64_t(y) * ref_width + x) * 4;
      if (!src_is_float) {
        const uchar4 c = math::interpolate_bilinear_byte(src->byte_data(), src->x, src->y, su, sv);
        p[0] = float(c.x) / 255.0f;
        p[1] = float(c.y) / 255.0f;
        p[2] = float(c.z) / 255.0f;
      }
      else {
        const float *data = src->float_buffer.data;
        if (channels == 4) {
          const float4 c = math::interpolate_bilinear_fl(data, src->x, src->y, su, sv);
          p[0] = c.x;
          p[1] = c.y;
          p[2] = c.z;
        }
        else {
          const int cx = min_ii(max_ii(int(floorf(su + 0.5f)), 0), src->x - 1);
          const int cy = min_ii(max_ii(int(floorf(sv + 0.5f)), 0), src->y - 1);
          const float *px = data + (int64_t(cy) * src->x + cx) * channels;
          p[0] = px[0];
          p[1] = px[1];
          p[2] = px[2];
        }
      }
      p[3] = 1.0f;
      if (scalar) {
        p[1] = p[0];
        p[2] = p[0];
      }
    }
  }
  /* The result is scene linear, so the evaluator's decode is the identity. */
  IMB_colormanagement_assign_float_colorspace(
      dst, IMB_colormanagement_role_colorspace_name_get(COLOR_ROLE_SCENE_LINEAR));
  return dst;
}

/** Resample a MESH_MAP atlas buffer to the reference grid, owning the result with the locks. */
static void composite_mesh_map_remap(ImBuf *&r_ibuf,
                                     const int ref_width,
                                     const int ref_height,
                                     const bool scalar,
                                     Vector<CompositeImageLock> &r_locks)
{
  if (r_ibuf == nullptr) {
    return;
  }
  if (ImBuf *resampled = composite_resample_mesh_map(r_ibuf, ref_width, ref_height, scalar)) {
    composite_image_own(resampled, r_locks);
    r_ibuf = resampled;
  }
}

/**
 * Resample a Curve Patch ATLAS through its islands onto a \a ref_width x \a ref_height grid, as a
 * float RGBA premultiplied scene-linear ImBuf the caller owns: the CPU twin of the generated
 * graph's one branch per region (#PaintLayersTreeBuilder::content_crop_apply_atlas).
 *
 * The cost is one destination buffer plus one island-sized resample per island: each island is
 * resampled onto its own destination rectangle through its storage Mapping rebased to that grid,
 * and its texels are copied only inside #logical_rect. Every island walks only its rectangle, not
 * the whole reference grid; the result is still the graph's, because the regions are disjoint, so
 * exactly one island writes any texel and no neighbour's storage spills into the gap.
 * A texel outside every island stays transparent black, the graph's Mix to black; an alpha of zero
 * inside a region stays transparent too, the map's own coverage. A read that cannot be made leaves
 * the buffer transparent rather than falling back to the raw atlas, which the generated graph
 * never lays unmasked.
 */
ImBuf *composite_content_islands_resample(const ImBuf *src,
                                          const int ref_width,
                                          const int ref_height,
                                          const Span<PaintMaterialCompositeIsland> islands)
{
  if (src == nullptr || ref_width <= 0 || ref_height <= 0 || src->x <= 0 || src->y <= 0) {
    return nullptr;
  }
  ImBuf *dst = IMB_allocImBuf(uint(ref_width), uint(ref_height), ImBufFlags::FloatData);
  if (dst == nullptr || dst->float_data() == nullptr) {
    if (dst != nullptr) {
      IMB_freeImBuf(dst);
    }
    return nullptr;
  }
  dst->channels = 4;
  float *out = dst->float_data_for_write();
  for (const PaintMaterialCompositeIsland &island : islands) {
    const float *rect = island.logical_rect;
    if (!(rect[2] > rect[0]) || !(rect[3] > rect[1])) {
      continue;
    }
    /* The texels whose centres fall in `[rect.min, rect.max)` along each axis, clamped to the
     * grid: `x >= rect.min * W - 0.5` and `x < rect.max * W - 0.5`. Only this rectangle is walked,
     * instead of the whole grid, and the half-open test below keeps the boundary rule explicit. */
    const int x0 = max_ii(0, int(std::ceil(rect[0] * float(ref_width) - 0.5f)));
    const int x1 = min_ii(ref_width, int(std::ceil(rect[2] * float(ref_width) - 0.5f)));
    const int y0 = max_ii(0, int(std::ceil(rect[1] * float(ref_height) - 0.5f)));
    const int y1 = min_ii(ref_height, int(std::ceil(rect[3] * float(ref_height) - 0.5f)));
    if (x0 >= x1 || y0 >= y1) {
      continue;
    }
    /* One destination buffer for the whole pass: the intermediate read is island-sized (this is
     * the only allocation per island), never the reference grid. */
    const int island_width = x1 - x0;
    const int island_height = y1 - y0;
    /* Rebase the island's logical->storage Mapping onto the island-sized grid. Sampling local
     * `u = (lx + 0.5) / island_width` through `scale' = scale * island_width / W_ref` and
     * `offset' = offset + x0 * scale / W_ref` reads the same storage point the full-grid sample
     * at `x0 + lx` did (up to float rounding), so the texel centres stay aligned. The projection is
     * already refused for an island row (see #composite_mapped_remap) and the fold is the row's
     * own, never an island's. */
    PaintMaterialCompositeMapping local = island.mapping;
    local.scale[0] = island.mapping.scale[0] * float(island_width) / float(ref_width);
    local.scale[1] = island.mapping.scale[1] * float(island_height) / float(ref_height);
    local.offset[0] = island.mapping.offset[0] +
                      float(x0) * island.mapping.scale[0] / float(ref_width);
    local.offset[1] = island.mapping.offset[1] +
                      float(y0) * island.mapping.scale[1] / float(ref_height);
    local.rotation = 0.0f;
    local.wrap = MA_PAINT_LAYER_MAPPING_WRAP_CLIP;
    local.mirror_axes = 0;
    local.tangent_normal = false;
    local.projection.present = false;
    const CompositeMappingChain chain = composite_mapping_chain_build(local, {});
    ImBuf *mapped = composite_resample_mapped(src, island_width, island_height, chain);
    if (mapped == nullptr || mapped->float_data() == nullptr) {
      if (mapped != nullptr) {
        IMB_freeImBuf(mapped);
      }
      continue;
    }
    const float *in = mapped->float_data();
    for (const int ly : IndexRange(island_height)) {
      const int y = y0 + ly;
      const float v = (float(y) + 0.5f) / float(ref_height);
      if (v < rect[1] || v >= rect[3]) {
        continue;
      }
      const float *source_row = in + int64_t(ly) * island_width * 4;
      float *target_row = out + (int64_t(y) * ref_width + x0) * 4;
      for (const int lx : IndexRange(island_width)) {
        const float u = (float(x0 + lx) + 0.5f) / float(ref_width);
        if (u < rect[0] || u >= rect[2]) {
          continue;
        }
        const float *source = source_row + int64_t(lx) * 4;
        /* A region texel the map leaves transparent shows what is below, like any clipped map. */
        if (!(source[3] > 0.0f)) {
          continue;
        }
        copy_v4_v4(target_row + int64_t(lx) * 4, source);
      }
    }
    IMB_freeImBuf(mapped);
  }
  /* Premultiplied scene linear, like every float map the evaluator straightens on read. */
  IMB_colormanagement_assign_float_colorspace(
      dst, IMB_colormanagement_role_colorspace_name_get(COLOR_ROLE_SCENE_LINEAR));
  return dst;
}

/**
 * Replace an acquired map buffer by its UV-mapped resample when the row remaps it: the transform
 * effects' steps first (\a input_steps, in the effects list's order), the row's own mapping last.
 * A null resample keeps the acquired buffer, so a mapping never fails the stack, it just reads
 * unmapped. One owned buffer per mapped map, reused for every pixel and tile of the evaluation;
 * nothing is allocated per pixel. A projected read applies the effects' steps to the projected
 * map coordinate inside #composite_resample_projected, Cube inside its atlas cell. The generated
 * graph and the GPU pass lay the same steps (the GPU leaves a projected Normal row to this path).
 *
 * A non-empty \a islands means the map is a Curve Patch ATLAS: the regions are read instead of
 * \a mapping (which an atlas row never enables), and the result is transparent outside them. The
 * islands imply no transform steps too: the same row guards in the description refuse islands for
 * a row with an active UV transform effect, since a step addresses the map through coordinates the
 * regions cannot describe.
 */
static void composite_mapped_remap(ImBuf *&r_ibuf,
                                   const PaintMaterialCompositeMapping &mapping,
                                   const Span<PaintMaterialCompositeMapping> input_steps,
                                   const int ref_width,
                                   const int ref_height,
                                   Vector<CompositeImageLock> &r_locks,
                                   const Span<PaintMaterialCompositeIsland> islands = {})
{
  if (r_ibuf == nullptr) {
    return;
  }
  if (!islands.is_empty()) {
    /* Islands are plain UV regions: a projection would move their read point out of row UV. */
    BLI_assert(!mapping.projection.present);
    ImBuf *islanded = composite_content_islands_resample(r_ibuf, ref_width, ref_height, islands);
    if (islanded == nullptr) {
      /* Nothing readable: transparent, never the raw atlas, which the graph never lays. */
      islanded = composite_alloc_transparent(ref_width, ref_height);
    }
    if (islanded != nullptr) {
      composite_image_own(islanded, r_locks);
      r_ibuf = islanded;
    }
    return;
  }
  if (mapping.projection.present) {
    /* A projection bakes in the painted object's UV space. Without a recorded object (a material
     * preview with no paint context) it reads transparent rather than at the wrong UV. */
    ImBuf *projected = composite_resample_projected(
        r_ibuf, ref_width, ref_height, mapping, input_steps);
    if (projected == nullptr) {
      projected = composite_alloc_transparent(ref_width, ref_height);
    }
    if (projected != nullptr) {
      composite_image_own(projected, r_locks);
      r_ibuf = projected;
    }
    return;
  }
  if (!mapping.enabled && input_steps.is_empty()) {
    return;
  }
  /* A transform effect in its own Decal frame reads through the surface patch. A frame that cannot
   * be built (no paint context, no seed) falls through to the UV steps alone. */
  if (std::any_of(input_steps.begin(), input_steps.end(), composite_mapping_step_is_decal)) {
    if (ImBuf *mapped = composite_resample_effect_space(
            r_ibuf, ref_width, ref_height, mapping, input_steps))
    {
      composite_image_own(mapped, r_locks);
      r_ibuf = mapped;
      return;
    }
  }
  const CompositeMappingChain chain = composite_mapping_chain_build(mapping, input_steps);
  if (chain.is_identity()) {
    return;
  }
  if (ImBuf *mapped = composite_resample_mapped(r_ibuf, ref_width, ref_height, chain)) {
    /* The source buffer stays locked; the owned resample is what the evaluator reads. */
    composite_image_own(mapped, r_locks);
    r_ibuf = mapped;
  }
}

/**
 * Bring a one-channel float Compare mask onto a \a dst_width x \a dst_height grid by nearest texel
 * with an edge clamp, as a float mask the caller owns.
 *
 * The mask is binary and was rendered at the Height stack's own size, which a stack whose bottom
 * map decided a smaller one can leave below the frame's. Nearest keeps every value 0/1 -- the
 * bilinear #composite_resample_mapped would turn the seam's texels into fractions -- and the clamp
 * holds the last column and row on the source edge, where the mapping's wrap filter would read past
 * it and bleed the opposite edge into the frame. The seam of the two halves therefore lands on the
 * source texel boundary rather than on the filter's ramp.
 */
static ImBuf *composite_mask_resample_nearest(const ImBuf *src,
                                              const int dst_width,
                                              const int dst_height)
{
  if (src == nullptr || dst_width <= 0 || dst_height <= 0 || src->x <= 0 || src->y <= 0) {
    return nullptr;
  }
  /* The mask is a one-channel float buffer; anything else is not this code's to read. */
  if (src->float_buffer.data == nullptr || src->byte_buffer.data != nullptr) {
    return nullptr;
  }
  const int src_channels = src->channels == 0 ? 4 : src->channels;
  ImBuf *dst = IMB_allocImBuf(uint(dst_width), uint(dst_height), ImBufFlags::FloatData);
  if (dst == nullptr) {
    return nullptr;
  }
  /* A gate is one number per texel, like the buffer the description rendered it into. */
  dst->channels = 1;
  if (!IMB_alloc_float_pixels(dst, 1, false)) {
    IMB_freeImBuf(dst);
    return nullptr;
  }
  const float *in = src->float_buffer.data;
  float *out = dst->float_data_for_write();
  threading::parallel_for(IndexRange(dst_height), 8, [&](const IndexRange rows) {
    for (const int y : rows) {
      /* Integer division maps the target texel's whole span onto one source texel; the clamp keeps
       * the last column and row on the edge instead of sampling past it. */
      const int sy = min_ii((y * src->y) / dst_height, src->y - 1);
      for (int x = 0; x < dst_width; x++) {
        const int sx = min_ii((x * src->x) / dst_width, src->x - 1);
        out[int64_t(y) * dst_width + x] = in[(int64_t(sy) * src->x + sx) * src_channels];
      }
    }
  });
  /* The mask is data, not colour: no scene-linear role is assigned, matching the buffer the
   * description rendered it into and the decode the evaluator reads it by. */
  return dst;
}

static ImBuf *mask_map_acquire(Image *image,
                               const int tile_number,
                               const PaintMaterialCompositeMapping *mapping,
                               const int ref_width,
                               const int ref_height,
                               const char *colorspace_name)
{
  if (image == nullptr) {
    return nullptr;
  }
  /* The UDIM tile is what a mask map is sampled by, so the acquisition reads the same tile the
   * painted map of the stroke does. */
  ImageUser iuser;
  BKE_imageuser_default(&iuser);
  iuser.tile = tile_number;
  void *lock = nullptr;
  ImBuf *src = BKE_image_acquire_ibuf(image, &iuser, &lock);
  if (src == nullptr) {
    return nullptr;
  }

  /* A projection or UV-mapping resample first, exactly as the composite acquires a mapped item (no
   * effect steps: a row's transform effects move the row's content, not its mask items);
   * the decode below then straightens whatever buffer was left, the same way the evaluator reads
   * it. */
  PaintMaterialCompositeMapping tile_mapping;
  const PaintMaterialCompositeMapping *use_mapping = mapping;
  if (mapping != nullptr) {
    tile_mapping = *mapping;
    tile_mapping.projection.tile_number = tile_number;
    tile_mapping.projection.source_tiled = image->source == IMA_SRC_TILED;
    use_mapping = &tile_mapping;
  }
  const ImBuf *read = src;
  ImBuf *mapped = nullptr;
  if (use_mapping != nullptr && use_mapping->projection.present) {
    mapped = composite_resample_projected(src, ref_width, ref_height, *use_mapping, {});
    if (mapped == nullptr) {
      mapped = composite_alloc_transparent(ref_width, ref_height);
    }
    if (mapped != nullptr) {
      read = mapped;
    }
  }
  else if (use_mapping != nullptr && use_mapping->enabled) {
    const CompositeMappingChain chain = composite_mapping_chain_build(*use_mapping, {});
    mapped = composite_resample_mapped(src, ref_width, ref_height, chain);
    if (mapped != nullptr) {
      read = mapped;
    }
  }

  ImBuf *out = nullptr;
  if (read->byte_buffer.data != nullptr || read->float_buffer.data != nullptr) {
    out = IMB_allocImBuf(uint(read->x), uint(read->y), ImBufFlags::FloatData);
    if (out != nullptr && out->float_data() != nullptr) {
      out->channels = 4;
      rcti whole;
      BLI_rcti_init(&whole, 0, read->x, 0, read->y);
      composite_decode_tile(
          read,
          colorspace_name != nullptr ? colorspace_name : composite_buffer_colorspace_name(read),
          whole,
          out->float_data_for_write());
    }
    else if (out != nullptr) {
      IMB_freeImBuf(out);
      out = nullptr;
    }
  }

  if (mapped != nullptr) {
    IMB_freeImBuf(mapped);
  }
  BKE_image_release_ibuf(image, src, lock);
  return out;
}

ImBuf *BKE_paint_material_mask_map_acquire(Image *image,
                                           const int tile_number,
                                           const PaintMaterialCompositeMapping *mapping,
                                           const int ref_width,
                                           const int ref_height)
{
  return mask_map_acquire(image, tile_number, mapping, ref_width, ref_height, nullptr);
}

ImBuf *BKE_paint_material_mask_map_acquire_data(Image *image,
                                                const int tile_number,
                                                const PaintMaterialCompositeMapping *mapping,
                                                const int ref_width,
                                                const int ref_height)
{
  const char *data_name = IMB_colormanagement_role_colorspace_name_get(COLOR_ROLE_DATA);
  return mask_map_acquire(image, tile_number, mapping, ref_width, ref_height, data_name);
}

/**
 * Fold a clipping UV wrap into a row's coverage.
 *
 * A map texel outside the unit square after the mapping is transparent, and a Fill or painted row
 * drops it from the coverage through the map's own alpha. A Material row covers by its source's
 * transparency instead, which the map's alpha does not carry, so the clip has to be multiplied into
 * the coverage on its own -- the 0/1 factor the generated graph multiplies in.
 *
 * The row's existing coverage factor at each texel is kept inside the square and zeroed outside:
 * the already mapped coverage map when there is one (read grey or alpha, scaled by the row's mask
 * influence), one when the row covers fully, and one when it has no map at all. The result is one
 * owned buffer read as a grey with full influence, which the evaluator multiplies exactly like any
 * coverage map. The row's mask items still apply on top, in their usual order.
 *
 * The transform is the one #composite_resample_mapped applies: the transform effects' steps first,
 * the row's own mapping last; an axis any step clips range-tests, and the composed lookup repeats
 * at the end.
 */
static void composite_clip_coverage_fold(PaintMaterialCompositeLayer &r_layer,
                                         const PaintMaterialCompositeMapping &mapping,
                                         const Span<PaintMaterialCompositeMapping> input_steps,
                                         const int ref_width,
                                         const int ref_height,
                                         Vector<CompositeImageLock> &r_locks)
{
  const CompositeMappingChain chain = composite_mapping_chain_build(mapping, input_steps);
  if (ref_width <= 0 || ref_height <= 0 || !chain.clips()) {
    return;
  }
  const bool has_map = r_layer.mask_ibuf != nullptr;
  if (has_map && !composite_mask_ibuf_is_valid(r_layer.mask_ibuf, ref_width, ref_height)) {
    /* A coverage of another size is rejected later with the rest; do not guess its texels. */
    return;
  }
  /* One float per texel: the coverage is a grey, and the decode reads a one-channel buffer as one.
   * At 4K this is 64 MB where four channels would hold 256 MB. Every texel is written below. */
  ImBuf *clip = IMB_allocImBuf(uint(ref_width), uint(ref_height), ImBufFlags::Zero);
  if (clip == nullptr) {
    return;
  }
  if (!IMB_alloc_float_pixels(clip, 1, false) || clip->float_data() == nullptr) {
    IMB_freeImBuf(clip);
    return;
  }
  float *out = clip->float_data_for_write();
  const PaintMaterialCompositeLayer &layer = r_layer;
  /* Strips of rows, each decoding its own piece of the coverage so far the way the evaluator
   * reads it (a float buffer is straightened here like it is there): the inside of the square is
   * unchanged, and no second full-size buffer is held. */
  threading::parallel_for(IndexRange(ref_height), 16, [&](const IndexRange rows) {
    Vector<float> strip;
    if (has_map) {
      strip.resize(int64_t(ref_width) * rows.size() * 4);
      rcti tile;
      BLI_rcti_init(&tile, 0, ref_width, int(rows.first()), int(rows.one_after_last()));
      composite_decode_tile(layer.mask_ibuf, layer.mask_colorspace_name, tile, strip.data());
    }
    for (const int64_t y : rows) {
      const float v = (float(y) + 0.5f) / float(ref_height);
      for (int x = 0; x < ref_width; x++) {
        const float u = (float(x) + 0.5f) / float(ref_width);
        float uu;
        float vv;
        const bool inside = chain.apply(u, v, uu, vv);
        float value = 0.0f;
        if (inside) {
          value = 1.0f;
          if (has_map) {
            const float *m = strip.data() + ((y - rows.first()) * ref_width + x) * 4;
            const float raw = layer.mask_from_alpha ? m[3] : (m[0] + m[1] + m[2]) / 3.0f;
            value = (1.0f - layer.mask_influence) + layer.mask_influence * clamp_f(raw, 0.0f, 1.0f);
          }
        }
        out[y * ref_width + x] = value;
      }
    }
  });
  IMB_colormanagement_assign_float_colorspace(
      clip, IMB_colormanagement_role_colorspace_name_get(COLOR_ROLE_SCENE_LINEAR));
  composite_image_own(clip, r_locks);
  r_layer.mask_ibuf = clip;
  r_layer.mask_colorspace_name = composite_buffer_colorspace_name(clip);
  /* Read as a grey with full influence: the value above already holds the mask's own. */
  r_layer.mask_from_alpha = false;
  r_layer.mask_influence = 1.0f;
}

/**
 * Bring an acquired buffer onto the evaluation grid.
 *
 * A full evaluation reads every map at the stack's own size, so this only ever moves something for
 * a reduced one (#BKE_paint_material_composite_eval_images_linear's eval dims): the resample is
 * bilinear in the map's own UV, which at a power-of-two octave is the preview-grade twin of what
 * the full evaluation reads texel by texel. A borrowed buffer -- an Anchor Point slice owned by
 * the description -- is never written to; the owned resample replaces it for this evaluation alone.
 * A resample that cannot be made keeps the original, which the size validation refuses, exactly as
 * it refuses a stack of disagreeing sizes.
 */
static ImBuf *composite_buffer_to_eval_grid(ImBuf *ibuf,
                                            const int eval_width,
                                            const int eval_height,
                                            Vector<CompositeImageLock> &r_locks)
{
  if (ibuf == nullptr || eval_width <= 0 || eval_height <= 0 ||
      (ibuf->x == eval_width && ibuf->y == eval_height))
  {
    return ibuf;
  }
  const PaintMaterialCompositeMapping identity;
  const CompositeMappingChain chain = composite_mapping_chain_build(identity, {});
  ImBuf *resampled = composite_resample_mapped(ibuf, eval_width, eval_height, chain);
  if (resampled == nullptr) {
    return ibuf;
  }
  composite_image_own(resampled, r_locks);
  return resampled;
}

/**
 * Resample a half slice onto a \a dst_width x \a dst_height evaluation grid, as a half slice: the
 * identity-mapping twin of #composite_resample_mapped, bilinear with Repeat edges, no colorspace
 * (a slice is scene linear). The taps are filtered as they rest -- premultiplied, like the float
 * path filters before it straightens -- so the reduced grid keeps the octave's preview-grade read
 * without ever materializing the whole source.
 *
 * The result is FP16, so it is packed with #float_to_half_make_finite_array and saturated to
 * ±65504 with NaN read as zero, as every half rest is. The float twin #composite_resample_mapped
 * keeps such out-of-range and NaN values as they are: for an HDR or NaN source the half and float
 * descriptions of one row differ at exactly those texels, by design (the half form has to stay
 * finite for the GPU read).
 */
static PaintLayerSliceColor composite_slice_resample_eval_grid(const PaintLayerSliceColor &src,
                                                               const int dst_width,
                                                               const int dst_height)
{
  PaintLayerSliceColor result;
  const PaintLayerSliceHalf &source = *src.halfs;
  const int src_width = source.width;
  const int src_height = source.height;
  if (src_width <= 0 || src_height <= 0 || dst_width <= 0 || dst_height <= 0) {
    return result;
  }
  auto half = std::make_shared<PaintLayerSliceHalf>();
  half->width = dst_width;
  half->height = dst_height;
  half->pixels = Array<uint16_t>(int64_t(dst_width) * dst_height * 4);
  auto wrap_texel = [](const int i, const int n) {
    const int r = i % n;
    return r < 0 ? r + n : r;
  };
  Vector<float> row(int64_t(dst_width) * 4);
  for (int y = 0; y < dst_height; y++) {
    const float sv = (float(y) + 0.5f) / float(dst_height) * float(src_height) - 0.5f;
    const int y0 = int(floorf(sv));
    const float b = sv - float(y0);
    for (int x = 0; x < dst_width; x++) {
      const float su = (float(x) + 0.5f) / float(dst_width) * float(src_width) - 0.5f;
      const int x0 = int(floorf(su));
      const float a = su - float(x0);
      const int64_t t00 = int64_t(wrap_texel(y0, src_height)) * src_width +
                          wrap_texel(x0, src_width);
      const int64_t t10 = int64_t(wrap_texel(y0, src_height)) * src_width +
                          wrap_texel(x0 + 1, src_width);
      const int64_t t01 = int64_t(wrap_texel(y0 + 1, src_height)) * src_width +
                          wrap_texel(x0, src_width);
      const int64_t t11 = int64_t(wrap_texel(y0 + 1, src_height)) * src_width +
                          wrap_texel(x0 + 1, src_width);
      for (const int k : IndexRange(4)) {
        const float c00 = math::half_to_float(source.pixels[t00 * 4 + k]);
        const float c10 = math::half_to_float(source.pixels[t10 * 4 + k]);
        const float c01 = math::half_to_float(source.pixels[t01 * 4 + k]);
        const float c11 = math::half_to_float(source.pixels[t11 * 4 + k]);
        row[int64_t(x) * 4 + k] = (1.0f - a) * (1.0f - b) * c00 + a * (1.0f - b) * c10 +
                                  (1.0f - a) * b * c01 + a * b * c11;
      }
    }
    math::float_to_half_make_finite_array(
        row.data(), half->pixels.data() + int64_t(y) * dst_width * 4, size_t(dst_width) * 4);
  }
  result.halfs = std::move(half);
  return result;
}

/**
 * The half slice an evaluation reads at \a eval_width x \a eval_height: the description's own
 * storage when the grid matches, else an owned half resample held by \a r_locks. Null for a float
 * slice, which takes the ordinary #ImBuf path.
 */
static const PaintLayerSliceColor *composite_slice_to_eval_grid(
    const PaintLayerSliceColor &slice,
    const int eval_width,
    const int eval_height,
    Vector<CompositeImageLock> &r_locks)
{
  if (!slice.is_half()) {
    return nullptr;
  }
  int width = 0;
  int height = 0;
  paint_layer_slice_color_dimensions(slice, width, height);
  if (width == eval_width && height == eval_height) {
    return &slice;
  }
  PaintLayerSliceColor resampled = composite_slice_resample_eval_grid(
      slice, eval_width, eval_height);
  if (resampled.halfs == nullptr) {
    return nullptr;
  }
  CompositeImageLock lock;
  lock.slice = std::make_shared<PaintLayerSliceColor>(std::move(resampled));
  const PaintLayerSliceColor *result = lock.slice.get();
  r_locks.append(std::move(lock));
  return result;
}

/**
 * Acquire the buffers of \a image_layers into \a r_layers for the linear evaluator, which takes
 * float buffers and constant layers. A folder is acquired through its children, and left out when
 * nothing it holds paints.
 */
static bool composite_layers_acquire(Span<PaintMaterialCompositeImageLayer> image_layers,
                                     const int ref_width,
                                     const int ref_height,
                                     Vector<CompositeImageLock> &r_locks,
                                     Vector<PaintMaterialCompositeLayer> &r_layers)
{
  composite_acquire_calls++;
  for (const PaintMaterialCompositeImageLayer &image_layer : image_layers) {
    if (!image_layer.enabled) {
      continue;
    }
    PaintMaterialCompositeLayer layer;
    if (image_layer.is_folder) {
      Vector<PaintMaterialCompositeLayer> children;
      if (!composite_layers_acquire(
              Span<PaintMaterialCompositeImageLayer>(image_layer.children.data(),
                                                     int64_t(image_layer.children.size())),
              ref_width,
              ref_height,
              r_locks,
              children))
      {
        return false;
      }
      if (children.is_empty()) {
        continue;
      }
      layer.children.assign(std::make_move_iterator(children.begin()),
                            std::make_move_iterator(children.end()));
    }
    else if (!composite_layer_has_content(image_layer, image_layer.color_image != nullptr) &&
             image_layer.anchor_point_color.floats == nullptr &&
             image_layer.anchor_point_color.halfs == nullptr)
    {
      continue;
    }
    /* The colour's source buffer and what its mapping made of it, so a coverage map that is the very
     * same buffer reads the finished resample instead of repeating it (a Decal-space step resamples
     * through the surface patch, which is the dearest read there is). */
    const ImBuf *color_source = nullptr;
    ImBuf *color_mapped = nullptr;
    if (image_layer.color_image != nullptr) {
      layer.color_ibuf = composite_image_acquire(image_layer.color_image,
                                                 image_layer.color_iuser,
                                                 r_locks,
                                                 image_layer.mapping.projection.tile_number);
      if (layer.color_ibuf == nullptr) {
        return false;
      }
      color_source = layer.color_ibuf;
      composite_mapped_remap(layer.color_ibuf,
                             image_layer.mapping,
                             image_layer.input_transforms,
                             ref_width,
                             ref_height,
                             r_locks,
                             image_layer.content_islands);
      color_mapped = layer.color_ibuf;
      if (image_layer.is_mesh_map) {
        composite_mesh_map_remap(layer.color_ibuf,
                                 ref_width,
                                 ref_height,
                                 image_layer.is_mesh_map_scalar,
                                 r_locks);
      }
      layer.color_ibuf = composite_buffer_to_eval_grid(
          layer.color_ibuf, ref_width, ref_height, r_locks);
      /* The buffer's own colorspace, not the Image setting: the two can disagree, and the
       * evaluator has to decode what it is actually handed. */
      layer.color_colorspace_name = composite_buffer_colorspace_name(layer.color_ibuf);
    }
    else if (image_layer.anchor_point_color.halfs != nullptr) {
      /* A half slice: the evaluator decodes the tile it reads, and a reduced grid gets an owned
       * half resample instead of materializing the source. */
      layer.color_slice = composite_slice_to_eval_grid(
          image_layer.anchor_point_color, ref_width, ref_height, r_locks);
      if (layer.color_slice == nullptr) {
        return false;
      }
    }
    else if (image_layer.anchor_point_color.floats != nullptr) {
      /* A slice is already in canvas space and scene linear: read it as it is, with no mapping and
       * no colorspace conversion. The image-layer description owns the buffer; the evaluator's
       * layer only borrows it for this call. A reduced grid reads an owned resample of it instead,
       * the slice itself staying untouched. */
      layer.color_ibuf = composite_buffer_to_eval_grid(
          image_layer.anchor_point_color.floats.get(), ref_width, ref_height, r_locks);
      layer.color_colorspace_name = composite_buffer_colorspace_name(layer.color_ibuf);
    }
    if (image_layer.mask_image != nullptr) {
      layer.mask_ibuf = composite_image_acquire(
          image_layer.mask_image,
          image_layer.mask_iuser,
          r_locks,
          image_layer.mapping.projection.tile_number);
      if (layer.mask_ibuf == nullptr) {
        return false;
      }
      /* A source coverage map reads through the row's mapping too, the same transform the
       * generated graph applies to it, the transform effects' steps included: the coverage follows
       * the content it decides the visibility of. It is resampled on its own even when it shares
       * the colour image: the colour pass may carry the covariant Normal remap, which would
       * corrupt a coverage scalar. */
      if (image_layer.mapping.enabled || !image_layer.input_transforms.is_empty()) {
        /* The same buffer through the same steps reads the same, unless a Normal flag makes the
         * colour pass remap vectors the coverage pass must not. */
        bool normal_flag = image_layer.mapping.tangent_normal;
        for (const PaintMaterialCompositeMapping &step : image_layer.input_transforms) {
          normal_flag |= step.tangent_normal;
        }
        if (!normal_flag && color_source != nullptr && layer.mask_ibuf == color_source &&
            color_mapped != nullptr && color_mapped != color_source)
        {
          layer.mask_ibuf = color_mapped;
        }
        else {
          PaintMaterialCompositeMapping coverage_mapping = image_layer.mapping;
          coverage_mapping.tangent_normal = false;
          composite_mapped_remap(layer.mask_ibuf,
                                 coverage_mapping,
                                 image_layer.input_transforms,
                                 ref_width,
                                 ref_height,
                                 r_locks);
        }
      }
      layer.mask_ibuf = composite_buffer_to_eval_grid(
          layer.mask_ibuf, ref_width, ref_height, r_locks);
      layer.mask_colorspace_name = composite_buffer_colorspace_name(layer.mask_ibuf);
    }
    for (const PaintMaterialCompositeMaskItem &item : image_layer.mask_items) {
      PaintMaterialCompositeMaskBuffer buffer;
      buffer.constant_gray = item.constant_gray;
      buffer.opacity = item.opacity;
      buffer.contrast = item.contrast;
      buffer.blend = item.blend;
      buffer.invert = item.invert;
      buffer.filter = item.filter;
      buffer.effect_filter = item.effect_filter;
      buffer.filter_ramp = item.filter_ramp;
      buffer.filter_curves = item.filter_curves;
      std::copy(std::begin(item.filter_params),
                std::end(item.filter_params),
                std::begin(buffer.filter_params));
      if (item.image != nullptr) {
        buffer.ibuf = composite_image_acquire(
            item.image, item.iuser, r_locks, item.mapping.projection.tile_number);
        if (buffer.ibuf == nullptr) {
          return false;
        }
        buffer.is_mesh_map = item.is_mesh_map;
        buffer.is_mesh_map_scalar = item.is_mesh_map_scalar;
        if (item.is_mesh_map) {
          composite_mesh_map_remap(
              buffer.ibuf, ref_width, ref_height, item.is_mesh_map_scalar, r_locks);
        }
        else {
          /* Resampled before the grey is reduced, so the grey is read after the mapping. */
          composite_mapped_remap(buffer.ibuf, item.mapping, {}, ref_width, ref_height, r_locks);
        }
        buffer.ibuf = composite_buffer_to_eval_grid(buffer.ibuf, ref_width, ref_height, r_locks);
        buffer.colorspace_name = composite_buffer_colorspace_name(buffer.ibuf);
      }
      else if (item.grey_buffer.halfs != nullptr) {
        /* A half slice: the evaluator decodes the tile it reads; a reduced grid gets an owned half
         * resample, the slice itself staying untouched. */
        buffer.grey_slice = composite_slice_to_eval_grid(
            item.grey_buffer, ref_width, ref_height, r_locks);
        if (buffer.grey_slice == nullptr) {
          return false;
        }
      }
      else if (item.grey_buffer.floats != nullptr) {
        /* A slice is already in canvas space and scene linear; the description owns the buffer. A
         * reduced grid reads an owned resample of it, the slice itself staying untouched. */
        buffer.ibuf = composite_buffer_to_eval_grid(
            item.grey_buffer.floats.get(), ref_width, ref_height, r_locks);
        buffer.colorspace_name = composite_buffer_colorspace_name(buffer.ibuf);
      }
      buffer.map_coverage = item.map_coverage;
      buffer.coverage_tolerance = item.coverage_tolerance;
      buffer.coverage_softness = item.coverage_softness;
      buffer.coverage_output = item.coverage_output;
      buffer.coverage_colors = item.coverage_colors;
      if (item.coverage_image != nullptr) {
        buffer.coverage_ibuf = composite_image_acquire(item.coverage_image,
                                                       item.coverage_iuser,
                                                       r_locks,
                                                       item.coverage_mapping.projection.tile_number);
        if (buffer.coverage_ibuf != nullptr) {
          composite_mapped_remap(
              buffer.coverage_ibuf, item.coverage_mapping, {}, ref_width, ref_height, r_locks);
          buffer.coverage_ibuf = composite_buffer_to_eval_grid(
              buffer.coverage_ibuf, ref_width, ref_height, r_locks);
          buffer.coverage_colorspace_name = composite_buffer_colorspace_name(
              buffer.coverage_ibuf);
        }
        /* A map that cannot be read is left as absent, so it samples as `match = 0` like a missing
         * one rather than failing the whole composite; the operator still takes part. */
      }
      buffer.gradient = item.gradient;
      if (buffer.gradient.enabled) {
        if (buffer.gradient.projected) {
          /* A projected line is rendered once through the frame, the walk a projected map's
           * resample takes; the buffer takes over and the evaluator reads it like a map. A render
           * without the object or its render UV keeps the plain UV read. */
          ImBuf *projected = BKE_paint_material_gradient_projected_render(
              buffer.gradient, ref_width, ref_height, buffer.gradient.projection.tile_number);
          if (projected != nullptr) {
            composite_image_own(projected, r_locks);
            buffer.ibuf = projected;
            buffer.colorspace_name = composite_buffer_colorspace_name(buffer.ibuf);
            buffer.gradient.enabled = false;
          }
          else {
            /* The plain UV read is what is left; its texel grid is still the composite's. */
            buffer.gradient.width = ref_width;
            buffer.gradient.height = ref_height;
          }
        }
        else {
          /* The gradient has no map: its grid is the composite's, not the description's size. */
          buffer.gradient.width = ref_width;
          buffer.gradient.height = ref_height;
        }
      }
      layer.mask_items.append(buffer);
    }
    for (const PaintMaterialCompositeCorrection &correction : image_layer.content_corrections) {
      if (correction.image == nullptr && !correction.has_constant_color && correction.filter == 0 &&
          correction.grey_buffer.floats == nullptr && correction.grey_buffer.halfs == nullptr &&
          !correction.gradient.enabled)
      {
        continue;
      }
      PaintMaterialCompositeCorrectionBuffer buffer;
      buffer.filter = correction.filter;
      buffer.filter_ramp = correction.filter_ramp;
      buffer.filter_curves = correction.filter_curves;
      /* A CPU-computed effect's result is owned by the description; the evaluation borrows it. A
       * whole-canvas result is always at the stack's resolution, so a reduced grid reads an owned
       * resample of it. A cropped one is borrowed as it is -- a resample would stretch it -- and
       * its origin places it on the grid the evaluator reads. */
      if (correction.effect_cropped) {
        buffer.effect_color = correction.effect_color.get();
        buffer.effect_origin[0] = correction.effect_origin[0];
        buffer.effect_origin[1] = correction.effect_origin[1];
        buffer.effect_cropped = true;
      }
      else {
        buffer.effect_color = composite_buffer_to_eval_grid(
            correction.effect_color.get(), ref_width, ref_height, r_locks);
      }
      buffer.effect_result_has_alpha = correction.effect_result_has_alpha;
      if (correction.effect_image != nullptr) {
        /* An effect that owns its result keeps it in a map of its own: read at the composite's grid
         * like any other map, then mixed in exactly as the effect cache's buffer is. A map that
         * cannot be read fails the composite, as a correction's map does. */
        ImBuf *effect_map = composite_image_acquire(correction.effect_image, nullptr, r_locks);
        if (effect_map == nullptr) {
          return false;
        }
        buffer.effect_color = composite_buffer_to_eval_grid(
            effect_map, ref_width, ref_height, r_locks);
        buffer.effect_colorspace_name = composite_buffer_colorspace_name(buffer.effect_color);
      }
      std::copy(std::begin(correction.filter_params),
                std::end(correction.filter_params),
                std::begin(buffer.filter_params));
      buffer.blend = correction.blend;
      buffer.opacity = correction.opacity;
      if (correction.grey_buffer.halfs != nullptr) {
        /* A half slice: the evaluator decodes the tile it reads; a reduced grid gets an owned half
         * resample, the slice itself staying untouched. */
        buffer.grey_slice = composite_slice_to_eval_grid(
            correction.grey_buffer, ref_width, ref_height, r_locks);
        if (buffer.grey_slice == nullptr) {
          return false;
        }
        if (correction.anchor_point_coverage != nullptr) {
          buffer.anchor_point_coverage = composite_buffer_to_eval_grid(
              correction.anchor_point_coverage.get(), ref_width, ref_height, r_locks);
        }
      }
      else if (correction.grey_buffer.floats != nullptr) {
        /* A slice is already in canvas space and scene linear; the description owns both buffers.
         * A reduced grid reads owned resamples of them, the slices staying untouched. */
        buffer.grey_buffer = composite_buffer_to_eval_grid(
            correction.grey_buffer.floats.get(), ref_width, ref_height, r_locks);
        buffer.anchor_point_coverage = composite_buffer_to_eval_grid(
            correction.anchor_point_coverage.get(), ref_width, ref_height, r_locks);
      }
      else if (correction.image != nullptr) {
        buffer.ibuf = composite_image_acquire(correction.image,
                                              correction.iuser,
                                              r_locks,
                                              correction.mapping.projection.tile_number);
        if (buffer.ibuf == nullptr) {
          return false;
        }
        buffer.is_mesh_map = correction.is_mesh_map;
        if (correction.is_mesh_map) {
          composite_mesh_map_remap(buffer.ibuf,
                                   ref_width,
                                   ref_height,
                                   correction.is_mesh_map_scalar,
                                   r_locks);
        }
        else {
          composite_mapped_remap(buffer.ibuf,
                                 correction.mapping,
                                 {},
                                 ref_width,
                                 ref_height,
                                 r_locks,
                                 correction.content_islands);
        }
        buffer.ibuf = composite_buffer_to_eval_grid(buffer.ibuf, ref_width, ref_height, r_locks);
        buffer.colorspace_name = composite_buffer_colorspace_name(buffer.ibuf);
      }
      if (correction.coverage_image != nullptr) {
        /* The text's coverage follows the colour map's mapping and frame exactly, so the decal and
         * the texture dropped on the channel can never drift apart. The coverage map itself is not
         * tiled: the fallback tile is ignored for it and its single tile is read at every UDIM tile
         * the material bakes. */
        buffer.coverage_ibuf = composite_image_acquire(correction.coverage_image,
                                                       correction.coverage_iuser,
                                                       r_locks,
                                                       correction.mapping.projection.tile_number);
        if (buffer.coverage_ibuf == nullptr) {
          return false;
        }
        composite_mapped_remap(buffer.coverage_ibuf,
                               correction.mapping,
                               {},
                               ref_width,
                               ref_height,
                               r_locks,
                               correction.content_islands);
        buffer.coverage_ibuf = composite_buffer_to_eval_grid(
            buffer.coverage_ibuf, ref_width, ref_height, r_locks);
        buffer.coverage_colorspace_name = composite_buffer_colorspace_name(buffer.coverage_ibuf);
      }
      if (correction.anchor_point_coverage_image != nullptr) {
        buffer.anchor_point_coverage_ibuf = composite_image_acquire(
            correction.anchor_point_coverage_image,
            correction.anchor_point_coverage_iuser,
            r_locks);
        if (buffer.anchor_point_coverage_ibuf != nullptr) {
          buffer.anchor_point_coverage_ibuf = composite_buffer_to_eval_grid(
              buffer.anchor_point_coverage_ibuf, ref_width, ref_height, r_locks);
          buffer.anchor_point_coverage_colorspace_name = composite_buffer_colorspace_name(
              buffer.anchor_point_coverage_ibuf);
        }
      }
      /* The flat colour belongs to the chain above: a slice, a map or a gradient has none. */
      if (correction.grey_buffer.floats == nullptr && correction.grey_buffer.halfs == nullptr &&
          correction.image == nullptr && !correction.gradient.enabled) {
        buffer.has_constant_color = true;
        copy_v4_v4(buffer.constant_color, correction.constant_color);
      }
      buffer.gradient = correction.gradient;
      if (buffer.gradient.enabled) {
        /* The gradient has no map: its grid is the composite's, not the description's size. */
        buffer.gradient.width = ref_width;
        buffer.gradient.height = ref_height;
      }
      layer.content_corrections.append(buffer);
    }
    static_cast<PaintMaterialCompositeRowParams &>(layer) = image_layer;
    if (image_layer.height_won != nullptr) {
      /* The won mask was rendered by the description at the prefix stack's own size; the one time
       * that is not the canvas (a stack whose bottom map decided a smaller one), a nearest-texel
       * read lines it up. The mask is binary, so nearest keeps every value 0/1 and puts the seam on
       * the source texel boundary; the identity-mapping filter would turn the seam into fractions
       * and, wrapping at the edges, leak the opposite side of the mask into the frame. */
      ImBuf *won = image_layer.height_won.get();
      if (won->x != ref_width || won->y != ref_height) {
        if (ImBuf *resampled = composite_mask_resample_nearest(won, ref_width, ref_height)) {
          composite_height_won_resamples++;
          composite_image_own(resampled, r_locks);
          won = resampled;
        }
        else {
          /* A resample that cannot be made (out of memory) must not fall back to the smaller
           * buffer: decoded at the frame's coordinates it would read past its rows. The row then
           * lays without its Compare mask, said out loud like the size mismatch next door. */
          CLOG_WARN(&LOG_HEIGHT_COMPARE,
                    "Compare mask %dx%d could not be resampled to %dx%d: the row lays without it",
                    won->x,
                    won->y,
                    ref_width,
                    ref_height);
          won = nullptr;
        }
      }
      layer.height_won_ibuf = won;
    }
    layer.gradient = image_layer.gradient;
    if (layer.gradient.enabled) {
      if (layer.gradient.projected) {
        /* A projected line is rendered once through the frame into the colour buffer, the walk a
         * projected map's resample takes; the buffer takes over and the coverage is its alpha, the
         * coverage the ramp's evaluation lays. A render without the object or its render UV keeps
         * the plain UV read. */
        ImBuf *projected = BKE_paint_material_gradient_projected_render(
            layer.gradient, ref_width, ref_height, layer.gradient.projection.tile_number);
        if (projected != nullptr) {
          composite_image_own(projected, r_locks);
          layer.color_ibuf = projected;
          layer.color_colorspace_name = composite_buffer_colorspace_name(layer.color_ibuf);
          layer.color_alpha_coverage = true;
          layer.gradient.enabled = false;
        }
        else {
          /* The plain UV read is what is left; its texel grid is still the composite's. */
          layer.gradient.width = ref_width;
          layer.gradient.height = ref_height;
        }
      }
      else {
        /* The gradient has no map of its own: its UV grid is the composite's, not the size the
         * description was created at. A stack whose bottom map is smaller than the material would
         * otherwise read only part of the ramp. */
        layer.gradient.width = ref_width;
        layer.gradient.height = ref_height;
      }
    }
    /* A clipping wrap of a Material row reaches its coverage as a 0/1 factor, since the row does
     * not cover through its map's alpha. Folded after the row's own coverage is acquired and
     * before the mask items are read, which still multiply on top in the evaluator. The transform
     * effects' steps clip the coverage the same way, the whole chain being what the map reads. */
    if (image_layer.mapping_clips_coverage) {
      composite_clip_coverage_fold(layer,
                                   image_layer.mapping,
                                   image_layer.mapping.projection.present ?
                                       Span<PaintMaterialCompositeMapping>() :
                                       image_layer.input_transforms.as_span(),
                                   ref_width,
                                   ref_height,
                                   r_locks);
    }
    r_layers.append(std::move(layer));
  }
  return true;
}

static bool composite_stack_build_linear(Span<PaintMaterialCompositeImageLayer> image_layers,
                                         Vector<CompositeImageLock> &r_locks,
                                         PaintMaterialCompositeStack &r_stack,
                                         const int eval_width,
                                         const int eval_height)
{
  const bool stack_has_dimensions = BKE_paint_material_composite_stack_dimensions(
      image_layers, r_stack.width, r_stack.height);
  /* A reduced grid replaces the stack's own dimensions: every buffer is brought onto it by
   * #composite_layers_acquire, and a Gradient reads the grid's own UVs. A stack with no map-backed
   * layer (a constant-only channel) has no dimensions at all; an explicit grid is then the only
   * canvas there is. */
  if (eval_width > 0 && eval_height > 0) {
    r_stack.width = eval_width;
    r_stack.height = eval_height;
  }
  else if (!stack_has_dimensions) {
    return false;
  }
  if (!composite_layers_acquire(
          image_layers, r_stack.width, r_stack.height, r_locks, r_stack.layers))
  {
    return false;
  }
  return !r_stack.layers.is_empty();
}

bool BKE_paint_material_composite_eval_images(Span<PaintMaterialCompositeImageLayer> image_layers,
                                              ImBuf *composite_ibuf,
                                              const rcti *region,
                                              PaintMaterialCompositeEvalStats *r_stats,
                                              const float bottom_color[4],
                                              const int eval_width,
                                              const int eval_height,
                                              const bool coverage_alpha)
{
  Vector<CompositeImageLock> locks;
  PaintMaterialCompositeStack stack;
  bool ok = composite_stack_build_linear(image_layers, locks, stack, eval_width, eval_height) &&
            composite_ibuf_is_byte_rgba(composite_ibuf, stack.width, stack.height);
  stack.coverage_alpha = coverage_alpha;
  /* The target is the caller's buffer and its size is part of the contract; a mismatch is caught
   * by the check above, so this only states which of the two the evaluation writes. */
  BLI_assert(!ok || (composite_ibuf != nullptr && composite_ibuf->x == stack.width &&
                     composite_ibuf->y == stack.height));
  int64_t area_texels = 0;
  if (ok) {
    if (bottom_color != nullptr) {
      copy_v4_v4(stack.bottom_color, bottom_color);
      stack.has_bottom_color = true;
    }
    rcti area;
    if (!BKE_paint_material_composite_area_get(stack.width, stack.height, region, area)) {
      /* Nothing of the tagged region is inside the buffer; the composite is already correct. */
      if (r_stats != nullptr) {
        *r_stats = {};
      }
    }
    else {
      area_texels = int64_t(BLI_rcti_size_x(&area)) * BLI_rcti_size_y(&area);
      /* Scratch the size of the area, never of the frame: a small refresh costs the same on any
       * canvas. */
      Vector<float> linear(area_texels * 4);
      ok = BKE_paint_material_composite_eval_linear(
          stack, PaintMaterialCompositeLinearTarget::packed(linear, area), region, r_stats);
      if (ok) {
        BKE_paint_material_composite_linear_to_byte(linear, area, *composite_ibuf);
      }
    }
    if (r_stats != nullptr) {
      r_stats->gradient_items = composite_stack_generator_count(image_layers);
      r_stats->gradient_samples = int64_t(r_stats->gradient_items) * area_texels;
    }
  }
  composite_images_release(locks);
  return ok;
}

PaintMaterialCompositeLinearSession::PaintMaterialCompositeLinearSession(
    PaintMaterialCompositeLinearSession &&other)
    : locks_(std::move(other.locks_)), stack_(std::move(other.stack_)),
      gradient_items_(other.gradient_items_), ok_(other.ok_)
{
  /* The buffers are this session's to release now, and nothing is left in the one handed over. */
  other.ok_ = false;
}

PaintMaterialCompositeLinearSession &PaintMaterialCompositeLinearSession::operator=(
    PaintMaterialCompositeLinearSession &&other)
{
  if (this != &other) {
    composite_images_release(locks_);
    locks_ = std::move(other.locks_);
    stack_ = std::move(other.stack_);
    gradient_items_ = other.gradient_items_;
    ok_ = other.ok_;
    other.ok_ = false;
  }
  return *this;
}

PaintMaterialCompositeLinearSession::~PaintMaterialCompositeLinearSession()
{
  composite_images_release(locks_);
}

PaintMaterialCompositeLinearSession PaintMaterialCompositeLinearSession::session_open(
    Span<PaintMaterialCompositeImageLayer> image_layers,
    const float bottom_color[4],
    const int eval_width,
    const int eval_height,
    const bool coverage_alpha)
{
  PaintMaterialCompositeLinearSession session;
  session.gradient_items_ = composite_stack_generator_count(image_layers);
  session.ok_ = composite_stack_build_linear(
      image_layers, session.locks_, session.stack_, eval_width, eval_height);
  if (session.ok_ && bottom_color != nullptr) {
    copy_v4_v4(session.stack_.bottom_color, bottom_color);
    session.stack_.has_bottom_color = true;
  }
  session.stack_.coverage_alpha = coverage_alpha;
  return session;
}

PaintMaterialCompositeLinearSession PaintMaterialCompositeLinearSession::session_open_row(
    const PaintMaterialCompositeImageLayer &row, const int eval_width, const int eval_height)
{
  PaintMaterialCompositeLinearSession session;
  session.gradient_items_ = composite_stack_generator_count(
      Span<PaintMaterialCompositeImageLayer>(&row, 1));
  /* The stack's own size unless the caller asks for less: a bake renders at the canvas, except a
   * drag-reduced one, whose result is smaller than the canvas and would only be resampled down. */
  session.ok_ = composite_stack_build_linear(Span<PaintMaterialCompositeImageLayer>(&row, 1),
                                             session.locks_,
                                             session.stack_,
                                             eval_width,
                                             eval_height);
  return session;
}

bool PaintMaterialCompositeLinearSession::eval(const PaintMaterialCompositeLinearTarget &target,
                                              const rcti *region,
                                              PaintMaterialCompositeEvalStats *r_stats)
{
  bool ok = ok_ && BKE_paint_material_composite_eval_linear(stack_, target, region, r_stats);
  if (r_stats != nullptr) {
    r_stats->gradient_items = gradient_items_;
    if (ok) {
      rcti area;
      if (BKE_paint_material_composite_area_get(stack_.width, stack_.height, region, area)) {
        r_stats->gradient_samples = int64_t(gradient_items_) *
                                    int64_t(BLI_rcti_size_x(&area)) * BLI_rcti_size_y(&area);
      }
    }
  }
  return ok;
}

bool PaintMaterialCompositeLinearSession::eval_row_content(const rcti *region,
                                                           const int channel,
                                                           float *r_color_rgba,
                                                           float *r_coverage_gray)
{
  if (r_color_rgba == nullptr || r_coverage_gray == nullptr) {
    return false;
  }
  rcti area;
  if (!ok_ || stack_.layers.size() != 1 || !composite_stack_validate_linear(stack_) ||
      !BKE_paint_material_composite_area_get(stack_.width, stack_.height, region, area))
  {
    return false;
  }
  const PaintMaterialCompositeLayer &layer = stack_.layers.first();
  const int64_t count = int64_t(BLI_rcti_size_x(&area)) * BLI_rcti_size_y(&area);
  Vector<float> color(count * 4);
  Vector<float> factor(count);
  composite_layer_apply(layer, area, color.data(), factor.data());
  /* Normal keeps its own map alpha: its content coverage has nowhere else to live, and a
   * substituted row reads it back as `common x content`. */
  const bool keep_alpha = layer.tracks_content_alpha || channel == PAINT_MATERIAL_CHANNEL_NORMAL;
  for (int64_t i = 0; i < count; i++) {
    r_color_rgba[i * 4 + 0] = color[i * 4 + 0];
    r_color_rgba[i * 4 + 1] = color[i * 4 + 1];
    r_color_rgba[i * 4 + 2] = color[i * 4 + 2];
    /* The colour's alpha is the row's content alpha, so the generated chain can read it back after
     * substitution. A channel that tracks none stays opaque; its transparency is the coverage
     * alone. */
    r_color_rgba[i * 4 + 3] = keep_alpha ? color[i * 4 + 3] : 1.0f;
    r_coverage_gray[i] = clamp_f(layer.opacity * factor[i], 0.0f, 1.0f);
  }
  return true;
}

bool BKE_paint_material_composite_eval_images_linear(
    Span<PaintMaterialCompositeImageLayer> image_layers,
    const PaintMaterialCompositeLinearTarget &target,
    const rcti *region,
    PaintMaterialCompositeEvalStats *r_stats,
    const float bottom_color[4],
    const int eval_width,
    const int eval_height,
    const bool coverage_alpha)
{
  PaintMaterialCompositeLinearSession session = PaintMaterialCompositeLinearSession::session_open(
      image_layers, bottom_color, eval_width, eval_height, coverage_alpha);
  return session.eval(target, region, r_stats);
}

bool BKE_paint_material_composite_eval_row_content(const PaintMaterialCompositeImageLayer &row,
                                                   float *r_color_rgba,
                                                   float *r_coverage_gray,
                                                   const rcti *region,
                                                   const int channel,
                                                   const int eval_width,
                                                   const int eval_height)
{
  PaintMaterialCompositeLinearSession session =
      PaintMaterialCompositeLinearSession::session_open_row(row, eval_width, eval_height);
  return session.eval_row_content(region, channel, r_color_rgba, r_coverage_gray);
}

/**
 * Dimensions and byte colorspace of the bottom-most enabled layer.
 *
 * The colorspace is reported alongside the size because the composite has to inherit it rather
 * than take the default: the layers of a Roughness or a Normal channel are Non-Color, and a
 * composite that claimed sRGB instead would be display-transformed on its way to the screen while
 * the very same layer, opened on its own, would not. The two would then disagree about the pixels
 * a stroke is being judged against.
 *
 * \param r_byte_colorspace: name owned by the colour management configuration, so it outlives the
 *                           acquisition it is read from. Null when the layer has no byte buffer,
 *                           which the evaluator rejects anyway.
 * \param use_logical_canvas: when true, a cropped or ATLAS map sizes the stack by the logical
 *                            canvas it is a crop of (#PaintMaterialCompositeImageLayer::
 *                            content_logical_side) -- the grid the composite evaluates on. When
 *                            false, the map's own stored dimensions size it, which is the row's
 *                            bake side and the scale a bake band is carried through.
 */
static bool composite_stack_bottom_layer_info(Span<PaintMaterialCompositeImageLayer> image_layers,
                                              int &r_width,
                                              int &r_height,
                                              const char **r_byte_colorspace,
                                              const bool use_logical_canvas)
{
  r_width = 0;
  r_height = 0;
  if (r_byte_colorspace != nullptr) {
    *r_byte_colorspace = nullptr;
  }
  /* The source-graph cache sits at the bottom at its own resolution (#is_source_cache): the row
   * maps decide the canvas while they exist, and only a stack of no other content falls back to
   * the cache's own size -- that is an empty stack, whose whole content the cache is. */
  int cache_width = 0;
  int cache_height = 0;
  const char *cache_colorspace = nullptr;
  for (const PaintMaterialCompositeImageLayer &layer : image_layers) {
    if (!layer.enabled) {
      continue;
    }
    if (layer.is_source_cache) {
      if (cache_width == 0 && layer.color_image != nullptr) {
        Vector<CompositeImageLock> locks;
        const ImBuf *ibuf = composite_image_acquire(layer.color_image, layer.color_iuser, locks);
        if (ibuf != nullptr) {
          cache_width = ibuf->x;
          cache_height = ibuf->y;
          cache_colorspace = IMB_colormanagement_get_byte_colorspace(ibuf);
        }
        composite_images_release(locks);
      }
      continue;
    }
    if (layer.is_folder) {
      /* A folder is as big as what it holds: the lowest map in it decides, at the folder's place. */
      if (composite_stack_bottom_layer_info(
              Span<PaintMaterialCompositeImageLayer>(layer.children.data(),
                                                     int64_t(layer.children.size())),
              r_width,
              r_height,
              r_byte_colorspace,
              use_logical_canvas))
      {
        return true;
      }
      continue;
    }
    /* A Gradient has no map: the description carries the material's map size. */
    if (layer.gradient.enabled) {
      if (layer.gradient.width <= 0 || layer.gradient.height <= 0) {
        continue;
      }
      r_width = layer.gradient.width;
      r_height = layer.gradient.height;
      return true;
    }
    /* A row kept only for its corrections is as big as the first map it has. */
    Image *size_image = layer.color_image;
    const ImageUser *size_iuser = layer.color_iuser;
    /* The logical canvas of the map that sizes the row: a cropped or ATLAS Curve Patch map is a
     * crop of the canvas the row's Mapping places it on, so the stored size is not the canvas. */
    int logical_side = layer.content_logical_side;
    if (size_image == nullptr) {
      for (const PaintMaterialCompositeCorrection &correction : layer.content_corrections) {
        Image *own_map = correction.image != nullptr ? correction.image : correction.coverage_image;
        if (own_map != nullptr) {
          size_image = own_map;
          size_iuser = correction.iuser;
          logical_side = correction.content_logical_side;
          break;
        }
      }
    }
    if (size_image == nullptr) {
      /* A reader that rendered its slice has no map of its own: the slice is its canvas. */
      int slice_width = 0;
      int slice_height = 0;
      paint_layer_slice_color_dimensions(layer.anchor_point_color, slice_width, slice_height);
      if (slice_width > 0 && slice_height > 0) {
        r_width = slice_width;
        r_height = slice_height;
        return true;
      }
      if (layer.empty_base_size > 0) {
        r_width = r_height = layer.empty_base_size;
        return true;
      }
      /* A row kept for its corrections and carrying a Gradient has no map, but the gradient's grid
       * still decides the stack's size, as a Gradient row's does. */
      for (const PaintMaterialCompositeCorrection &correction : layer.content_corrections) {
        if (!correction.gradient.enabled) {
          continue;
        }
        r_width = correction.gradient.width;
        r_height = correction.gradient.height;
        if (r_width > 0 && r_height > 0) {
          return true;
        }
      }
      continue;
    }
    Vector<CompositeImageLock> locks;
    const ImBuf *ibuf = composite_image_acquire(size_image, size_iuser, locks);
    if (ibuf != nullptr) {
      /* The map is still acquired for its colourspace even when the canvas is the logical one: the
       * composite inherits the encoding of the map it is composited from. */
      if (r_byte_colorspace != nullptr) {
        *r_byte_colorspace = IMB_colormanagement_get_byte_colorspace(ibuf);
      }
      if (logical_side > 0 && use_logical_canvas) {
        r_width = logical_side;
        r_height = logical_side;
      }
      else {
        /* The stored map's own size: a crop or an ATLAS is measured as the buffer it is, which is
         * what a bake band's scale and a sampler of the stored map read. */
        r_width = ibuf->x;
        r_height = ibuf->y;
      }
    }
    composite_images_release(locks);
    return r_width > 0 && r_height > 0;
  }
  if (cache_width > 0 && cache_height > 0) {
    /* No row map, gradient or declared base said a size: the cache is the stack's only content. */
    r_width = cache_width;
    r_height = cache_height;
    if (r_byte_colorspace != nullptr) {
      *r_byte_colorspace = cache_colorspace;
    }
    return true;
  }
  return false;
}

bool BKE_paint_material_channel_tracks_content_alpha(const eMaterialPaintChannel channel)
{
  if (channel < 0 || channel >= PAINT_MATERIAL_CHANNEL_NUM) {
    return false;
  }
  if (channel == PAINT_MATERIAL_CHANNEL_NORMAL) {
    return false;
  }
  /* A layered material paints a channel its row owns even without a Principled backend
   * (#supports_layer_paint, Height and AO): its map's alpha is the row's coverage, so the CPU
   * composite and the generated graph must read it the same way. */
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(channel);
  return info.stores_image();
}

bool BKE_paint_material_channel_tracks_coverage(const eMaterialPaintChannel channel)
{
  /* Every channel publishes the blend-independent amount its rows laid: the display composites carry
   * it in the fourth component, whatever the channel's own blend does with it, and the generated
   * graph exposes it as `Result Coverage <channel>` for the alpha checker. */
  return channel >= 0 && channel < PAINT_MATERIAL_CHANNEL_NUM;
}

bool BKE_paint_material_composite_stack_dimensions(
    Span<PaintMaterialCompositeImageLayer> image_layers,
    int &r_width,
    int &r_height,
    const bool use_logical_canvas)
{
  return composite_stack_bottom_layer_info(
      image_layers, r_width, r_height, nullptr, use_logical_canvas);
}

/**
 * Fold \a projection into \a hash. The frame's every value and both transforms move the pixels a
 * projected read bakes, so each enters the key. The one place a projection is hashed, so a map read
 * and a projected gradient line cannot disagree on a cache entry.
 */
uint64_t composite_projection_hash(uint64_t hash, const PaintMaterialCompositeProjection &projection)
{
  BLI_assert(projection.present);
  hash = get_default_hash(
      hash, int(projection.space), int(projection.axis), int(projection.cube_layout));
  hash = get_default_hash(hash, projection.center[0], projection.center[1], projection.center[2]);
  hash = get_default_hash(hash,
                          BKE_paint_layers_projection_size_normalize(projection.size[0]),
                          BKE_paint_layers_projection_size_normalize(projection.size[1]),
                          BKE_paint_layers_projection_size_normalize(projection.size[2]));
  hash = get_default_hash(
      hash, projection.rotation[0], projection.rotation[1], projection.rotation[2]);
  /* The clip, the depth slab and the facing fade all cut pixels without moving the frame, so
   * each enters the key as well; the facing scale carries the Flip Facing sign, and the aspect
   * factors scale the coordinates the frame factor reads. */
  hash = get_default_hash(hash, projection.clip, projection.blend);
  hash = get_default_hash(hash,
                          projection.depth,
                          projection.facing,
                          projection.facing_scale,
                          projection.facing_offset);
  hash = get_default_hash(
      hash, projection.aspect[0], projection.aspect[1], projection.aspect[2]);
  hash = get_default_hash(hash, projection.tiling[0], projection.tiling[1]);
  hash = get_default_hash(hash, projection.tile_number, projection.source_tiled);
  const auto hash_object = [&](const Object *object, const bool with_matrix) {
    if (object == nullptr) {
      hash = get_default_hash(hash, 0);
      return;
    }
    hash = get_default_hash(hash, object->id.session_uid);
    if (!with_matrix) {
      return;
    }
    const float(*matrix)[4] = object->object_to_world().ptr();
    for (int i = 0; i < 4; i++) {
      for (int j = 0; j < 4; j++) {
        hash = get_default_hash(hash, matrix[i][j]);
      }
    }
  };
  /* A frame in object space does not move when the object does; a controller Empty's transform
   * does move the projection, so both transforms enter the key then. */
  if (const PaintMaterialProjectionSnapshot *snapshot = projection.snapshot) {
    /* A background bake: the same values the lines below read from the objects, taken from the
     * snapshot, so the key is the one the main thread computes and no object is dereferenced. */
    const auto hash_matrix = [&](const float4x4 &matrix) {
      for (int i = 0; i < 4; i++) {
        for (int j = 0; j < 4; j++) {
          hash = get_default_hash(hash, matrix[i][j]);
        }
      }
    };
    hash = get_default_hash(hash, snapshot->object_uid);
    if (projection.controller != nullptr) {
      hash_matrix(snapshot->object_to_world);
    }
    const PaintMaterialProjectionSnapshot::Controller *controller = snapshot->controller_find(
        projection.controller);
    if (projection.controller == nullptr) {
      hash = get_default_hash(hash, 0);
    }
    else if (controller != nullptr) {
      hash = get_default_hash(hash, controller->uid);
      hash_matrix(controller->object_to_world);
    }
    else {
      BLI_assert_unreachable();
      hash = get_default_hash(hash, 0);
    }
    for (const char c : snapshot->uv_map_name) {
      hash = get_default_hash(hash, int(c));
    }
    const Mesh &mesh = *snapshot->mesh;
    hash = get_default_hash(hash, mesh.verts_num, mesh.faces_num, mesh.corners_num);
    hash = get_default_hash(hash, snapshot->surface_identity);
    return hash;
  }
  hash_object(projection.object, projection.controller != nullptr);
  hash_object(projection.controller, true);
  if (const Mesh *bake_mesh = composite_projection_mesh(projection.object)) {
    /* The bake reads the object's render UV and topology; a UV layer switch or a topology edit
     * has to rebuild it even though neither moves the layer stack. */
    const Mesh &mesh = *bake_mesh;
    const StringRefNull uv_name_ref = BKE_paint_layers_gradient_uv_map_name(mesh);
    const char *uv_name = uv_name_ref.is_empty() ? nullptr : uv_name_ref.c_str();
    for (const char *c = uv_name; c != nullptr && *c != '\0'; c++) {
      hash = get_default_hash(hash, int(*c));
    }
    hash = get_default_hash(hash, mesh.verts_num, mesh.faces_num, mesh.corners_num);
    /* The identity holds the mesh content hash, which a sculpt stroke moves without a topology
     * change, so the effect and stack caches are not served stale. A slot moved to or from the
     * row's material changes the covered faces, not the mesh, and moves it as well. */
    hash = get_default_hash(
        hash, composite_projection_surface_identity(projection.object, projection.material));
  }
  return hash;
}

/**
 * Fold \a mapping into \a hash. A mapping slider moves pixels without changing any image, so the
 * normalized values have to move the hash, or an edit would keep serving the cached composite.
 */
uint64_t composite_mapping_hash(uint64_t hash, const PaintMaterialCompositeMapping &mapping)
{
  /* The wrap also drives a projected lookup while the 2D adjust is off. */
  if (mapping.enabled || mapping.projection.present) {
    hash = get_default_hash(hash, mapping.wrap);
  }
  if (mapping.enabled) {
    hash = get_default_hash(hash, mapping.offset[0], mapping.offset[1], mapping.rotation);
    /* The folded axes and the center move which texel a pixel reads, so they move the hash too, or
     * an edit of either would keep serving the cached composite. */
    hash = get_default_hash(
        hash, mapping.mirror_axes, mapping.mirror_center[0], mapping.mirror_center[1]);
    hash = get_default_hash(hash,
                            BKE_paint_layers_mapping_scale_normalize(mapping.scale[0]),
                            BKE_paint_layers_mapping_scale_normalize(mapping.scale[1]),
                            mapping.tangent_normal);
  }
  if (mapping.projection.present) {
    hash = composite_projection_hash(hash, mapping.projection);
  }
  return hash;
}

uint64_t BKE_paint_material_composite_stack_hash(
    Span<PaintMaterialCompositeImageLayer> image_layers)
{
  const auto hash_islands = [](uint64_t hash,
                               const Vector<PaintMaterialCompositeIsland> &islands) {
    /* An island layout moves every texel of a Curve Patch ATLAS, so its count, rectangles and
     * storage mappings move the hash like a row mapping does. */
    hash = get_default_hash(hash, islands.size());
    for (const PaintMaterialCompositeIsland &island : islands) {
      hash *= 0x100000001b3ULL;
      hash = get_default_hash(hash,
                              island.logical_rect[0],
                              island.logical_rect[1],
                              island.logical_rect[2],
                              island.logical_rect[3]);
      hash = composite_mapping_hash(get_default_hash(hash, island.mapping.enabled),
                                    island.mapping);
    }
    return hash;
  };

  uint64_t hash = get_default_hash(image_layers.size());
  for (const PaintMaterialCompositeImageLayer &layer : image_layers) {
    /* Mix the running hash multiplicatively before each layer: #get_default_hash folds its
     * arguments with XOR, which is order-independent, so two layers swapped would otherwise hash
     * the same and a reorder would not invalidate the composite. */
    hash *= 0x100000001b3ULL;
    /* Session UIDs rather than pointers: a freed image's address can come back as a different
     * one, and the hash is the only thing standing between that and a stale composite. */
    hash = get_default_hash(hash,
                            layer.color_image != nullptr ? layer.color_image->id.session_uid : 0,
                            layer.mask_image != nullptr ? layer.mask_image->id.session_uid : 0);
    hash = get_default_hash(hash,
                            int(layer.blend),
                            layer.enabled,
                            layer.mask_from_alpha,
                            layer.opacity,
                            layer.mask_influence);
    /* The height modes are another formula, and the Compare mask is another factor in every other
     * channel: both have to move the hash or an edit would keep serving the cached composite. The
     * rendered mask itself is deliberately left out: it is derived from the row and the rows
     * below, which are hashed here, and a describe-only description (which renders no mask) has to
     * hash like the full one -- the cache is keyed on this hash by both kinds of caller. */
    hash = get_default_hash(hash, int(layer.height_blend), layer.height_scale);
    hash = get_default_hash(hash, layer.height_compare);
    /* A flat colour is not backed by an image, so its value has to be hashed explicitly or the
     * cached composite would not follow an edit of it. Split rather than appended:
     * #get_default_hash mixes a fixed number of values at once. */
    hash = get_default_hash(hash,
                            layer.has_constant_color,
                            layer.constant_color[0],
                            layer.constant_color[1],
                            layer.constant_color[2],
                            layer.constant_color[3]);
    hash = get_default_hash(hash, layer.color_alpha_coverage, layer.is_folder);
    hash = get_default_hash(hash, layer.empty_base, layer.tracks_content_alpha);
    /* The read-time conversions are part of what the composite shows: a DirectX normal's green
     * flip and a map encoding that reads glossiness or an F0 colour into the channel both change
     * every texel, so either moving has to retire the cached composite. */
    hash = get_default_hash(hash, layer.normal_directx, layer.map_encoding);
    /* A slice has no Image to name its contents: the description hash keeps a stale composite from
     * surviving an edit above the marker. */
    hash = get_default_hash(hash, layer.anchor_point_hash);
    hash = composite_generator_hash(hash, layer.gradient);
    /* An adjustment is its filter and what it was told. */
    hash = get_default_hash(hash, int(layer.adjustment_filter));
    for (const float param : layer.adjustment_params) {
      hash = get_default_hash(hash, param);
    }
    if (layer.adjustment_ramp != nullptr) {
      hash = get_default_hash(hash, paint_layer_ramp_hash(*layer.adjustment_ramp));
    }
    if (layer.adjustment_curves != nullptr) {
      hash = get_default_hash(hash, paint_layer_curves_hash(*layer.adjustment_curves));
    }
    hash = composite_mapping_hash(get_default_hash(hash, layer.mapping.enabled), layer.mapping);
    /* The logical canvas a cropped map is placed on moves which texel a read lands on, so a crop
     * whose canvas was re-described must retire the cached composite. */
    hash = get_default_hash(hash, layer.content_logical_side);
    hash = hash_islands(hash, layer.content_islands);
    /* The transform effects' steps move which texel the row's own maps read, so they move the hash
     * the same way the row's own mapping does: a slider on a Transform Mapping or a Mirror is a
     * pixel edit no image uid sees. */
    for (const PaintMaterialCompositeMapping &step : layer.input_transforms) {
      hash = composite_mapping_hash(get_default_hash(hash, true), step);
    }
    /* A correction changes the colour and the coverage: its map (by session uid), its blend and its
     * opacity all have to move the hash, or an edit would keep serving the cached composite. */
    for (const PaintMaterialCompositeCorrection &correction : layer.content_corrections) {
      hash *= 0x100000001b3ULL;
      hash = get_default_hash(hash,
                              correction.image != nullptr ? correction.image->id.session_uid : 0,
                              correction.coverage_image != nullptr ?
                                  correction.coverage_image->id.session_uid :
                                  0,
                              correction.anchor_point_coverage_image != nullptr ?
                                  correction.anchor_point_coverage_image->id.session_uid :
                                  0,
                              int(correction.blend),
                              correction.opacity);
      /* Which filter it is, or none, and what it was told. */
      hash = get_default_hash(hash, int(correction.filter));
      for (const float param : correction.filter_params) {
        hash = get_default_hash(hash, param);
      }
      if (correction.filter_ramp != nullptr) {
        hash = get_default_hash(hash, paint_layer_ramp_hash(*correction.filter_ramp));
      }
      if (correction.filter_curves != nullptr) {
        hash = get_default_hash(hash, paint_layer_curves_hash(*correction.filter_curves));
      }
      if (paint_correction_is_effect(correction)) {
        /* A CPU-computed effect's result depends on the input's pixels, which the gathered images
         * watch; the hash carries the kind and the parameters. */
        hash = get_default_hash(hash, correction.effect_hash);
        /* Whether the result comes from the effect's own map, and which one: the switch from the
         * cache's buffer to the map moves the hash, its pixels are the gathered images'. */
        hash = get_default_hash(
            hash, correction.effect_image != nullptr ? correction.effect_image->id.session_uid : 0);
      }
      hash = get_default_hash(hash, correction.anchor_point_hash);
      hash = composite_mapping_hash(get_default_hash(hash, correction.mapping.enabled),
                                    correction.mapping);
      hash = get_default_hash(hash, correction.content_logical_side);
      hash = hash_islands(hash, correction.content_islands);
      hash = composite_generator_hash(hash, correction.gradient);
      /* A flat colour is not backed by an image, so its value is hashed like a row's. */
      hash = get_default_hash(hash,
                              correction.has_constant_color,
                              correction.constant_color[0],
                              correction.constant_color[1],
                              correction.constant_color[2]);
    }
    if (layer.is_folder) {
      /* The children are part of the folder's identity: the stack hash of the folder's own stack,
       * folded in as one value. */
      hash = get_default_hash(hash,
                              BKE_paint_material_composite_stack_hash(
                                  Span<PaintMaterialCompositeImageLayer>(
                                      layer.children.data(), int64_t(layer.children.size()))));
    }
    /* A mask item changes the factor: its map (by session uid, like the layer's), its constant and
     * its opacity all have to move the hash, or an edit would keep serving the cached composite. */
    for (const PaintMaterialCompositeMaskItem &item : layer.mask_items) {
      hash *= 0x100000001b3ULL;
      hash = get_default_hash(
          hash, item.image != nullptr ? item.image->id.session_uid : 0, item.opacity);
      hash = get_default_hash(hash, item.constant_gray, int(item.blend), item.invert);
      hash = get_default_hash(hash, item.contrast);
      hash = get_default_hash(hash, item.anchor_point_hash);
      hash = get_default_hash(hash, int(item.filter));
      for (const float param : item.filter_params) {
        hash = get_default_hash(hash, param);
      }
      if (item.filter_ramp != nullptr) {
        hash = get_default_hash(hash, paint_layer_ramp_hash(*item.filter_ramp));
      }
      if (item.filter_curves != nullptr) {
        hash = get_default_hash(hash, paint_layer_curves_hash(*item.filter_curves));
      }
      hash = composite_mapping_hash(get_default_hash(hash, item.mapping.enabled), item.mapping);
      hash = composite_generator_hash(hash, item.gradient);
      /* A map-coverage operator changes the factor from its own map and its colour list, none of
       * which is the laid item's map: all of it has to move the hash. */
      hash = get_default_hash(hash,
                              int(item.map_coverage),
                              item.coverage_image != nullptr ? item.coverage_image->id.session_uid : 0,
                              item.coverage_tolerance,
                              item.coverage_softness,
                              item.coverage_output);
      for (const PaintMaterialCompositeIdColor &color : item.coverage_colors) {
        hash = get_default_hash(
            hash, color.color[0], color.color[1], color.color[2], color.enabled);
        hash = get_default_hash(hash, color.tolerance, color.own_tolerance);
      }
      hash = composite_mapping_hash(get_default_hash(hash, item.coverage_mapping.enabled),
                                    item.coverage_mapping);
    }
  }
  return hash;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Composite Cache
 *
 * Keyed by the material's #ID.session_uid, like the bake cache and for the same reason: a freed
 * material hands its address to the next one, and a pointer-keyed cache would then serve the old
 * composite for the new material.
 *
 * Main thread only. Everything that reaches this -- the image editor's buffer acquisition, a
 * stroke's region tag, an image edit -- runs there, and unlike the bake there is no worker
 * writing results back.
 * \{ */

struct CompositeCacheKey {
  uint32_t material_session_uid = 0;
  int channel = 0;
  /**
   * The tile the composite is of. Every entry today is the base tile, but a caller that composites
   * a UDIM canvas tile by tile (the bake of the corrections does, an export can) asks per tile:
   * without the field those calls would collide on one buffer and show tile 1001's pixels
   * everywhere.
   */
  int tile_number = PAINT_TILE_NUMBER_BASE;
  /**
   * Byte when false, float when true. The byte canvas is display-referred: it encodes to the
   * channel's colorspace and clamps at the encode, which is what the Image Editor's channel passes
   * show. The float canvas holds the straight scene-linear evaluation unclamped, which is what the
   * Combined preview shades from -- the same scene-referred range the viewport's live graph has.
   * One channel can carry both, so the field rides the key.
   */
  bool float_format = false;

  uint64_t hash() const
  {
    return get_default_hash(
        this->material_session_uid, this->channel, this->tile_number, this->float_format);
  }

  friend bool operator==(const CompositeCacheKey &a, const CompositeCacheKey &b)
  {
    return a.material_session_uid == b.material_session_uid && a.channel == b.channel &&
           a.tile_number == b.tile_number && a.float_format == b.float_format;
  }
};

/**
 * The key of the entry of \a channel of \a ma.
 *
 * Every construction of a key goes through here, so a field added to #CompositeCacheKey cannot be
 * set by one path and forgotten by another -- the query paths
 * (#BKE_paint_material_composite_cache_contains, #BKE_paint_material_composite_cache_peek,
 * #BKE_paint_material_composite_cache_sizes_get) and the evaluating one
 * (#BKE_paint_material_composite_cache_ensure) have to agree on the whole key.
 *
 * \param tile_number: the tile to read. #PAINT_TILE_NUMBER_AUTO resolves to the base square here,
 *                     because no surface or object rides a cache call.
 * \param float_format: the byte canvas when false, the float scene-linear one when true.
 */
static CompositeCacheKey composite_cache_key(const Material &ma,
                                             const int channel,
                                             const int tile_number,
                                             const bool float_format)
{
  CompositeCacheKey key;
  key.material_session_uid = ma.id.session_uid;
  key.channel = channel;
  key.tile_number = BKE_paint_layers_tile_resolve(tile_number, nullptr, nullptr);
  key.float_format = float_format;
  return key;
}

using bke::paint_material_cache::ImBufPtr;
using bke::paint_material_cache::SubscriptionMap;

struct CompositeCacheEntry {
  ImBufPtr ibuf;
  int width = 0;
  int height = 0;
  /**
   * The canvas #width and #height are a fraction of: an interactive Gradient drag keeps the
   * composite at a power-of-two octave of it, the same scheme the Combined preview shades at.
   * Zero only before the first evaluation; a change of the canvas itself is a size change.
   */
  int canvas_width = 0;
  int canvas_height = 0;
  uint64_t stack_hash = 0;
  /** The whole buffer has to be recomputed. Set on creation, and whenever a region is unknown. */
  bool dirty_full = true;
  /** Bounding rectangle of the pixels tagged since the last evaluation. */
  rcti dirty_region = {0, 0, 0, 0};
  /**
   * One partial-update subscription per source image, maintained by
   * #bke::paint_material_cache::subscriptions_poll, which is also where the reasoning for polling
   * rather than being told lives.
   */
  SubscriptionMap partial_update_users;
  /**
   * Taken from a counter shared by the whole cache, so a consumer holding a copy of the pixels can
   * tell it is old.
   *
   * Shared rather than per entry because a consumer compares one number over time, not per
   * material and channel: the Image Editor switching from one composited pass to another is
   * looking at a different buffer, and two entries counting from one of their own would hand it
   * the same revision for both.
   */
  uint64_t revision = 0;
  /** Monotonic counter used to evict the least recently used entry. */
  int64_t last_use = 0;
};

/** A composite is one buffer per material and channel, so this is a handful of entries at most;
 * the budget only exists to bound a pathological case, not to be managed. */
static constexpr int64_t COMPOSITE_CACHE_BUDGET_BYTES =
    bke::paint_cache::composite_cache_default_bytes;

/** The live budget; the user-preference sync and tests override it, to make eviction observable
 * without 4K fixtures. Main thread only, like the cache itself. */
static int64_t g_composite_cache_budget = COMPOSITE_CACHE_BUDGET_BYTES;

/**
 * The one composite cache of the session.
 *
 * A single object rather than three loose globals, so that the counters cannot drift from the
 * entries they belong to and so that everything the cache owns is reached from one place.
 *
 * Deliberately not stored on #Main or on #Material, which is where derived data normally lives:
 * the dependency this cache exists to answer runs the wrong way. An edit reports "these pixels of
 * this image changed", and the cache is the only thing that knows which materials read that image;
 * per-material storage could not answer it without a walk over every material, from call sites --
 * a paint stroke, an image edit -- that have no #Main to walk. What per-material lifetime would
 * have bought is instead paid for explicitly, by
 * #BKE_paint_material_composite_cache_free_material.
 *
 * Main thread only. Everything that reaches it -- the image editor's buffer acquisition, a
 * stroke's region tag, an image edit -- runs there, and unlike the bake there is no worker writing
 * results back.
 */
struct CompositeCache {
  Map<CompositeCacheKey, CompositeCacheEntry> entries;
  /** Monotonic, and only ever compared: the source of #CompositeCacheEntry.last_use. */
  int64_t use_counter = 0;
  /** Never reset: a consumer compares revisions over time, across entries that come and go. */
  uint64_t revision_counter = 0;
};

static CompositeCache g_cache;

/** Bytes per RGBA texel of a byte and of a float composite canvas. */
static constexpr int64_t COMPOSITE_BYTE_TEXEL_BYTES = 4;
static constexpr int64_t COMPOSITE_FLOAT_TEXEL_BYTES = 4 * sizeof(float);

static int64_t composite_entry_size_in_bytes(const CompositeCacheEntry &entry)
{
  /* Decided from the buffer rather than remembered, so the count follows whatever the entry
   * actually holds. */
  const bool is_float = entry.ibuf != nullptr && entry.ibuf->float_data() != nullptr;
  const int64_t bytes_per_texel = is_float ? COMPOSITE_FLOAT_TEXEL_BYTES :
                                             COMPOSITE_BYTE_TEXEL_BYTES;
  return int64_t(entry.width) * entry.height * bytes_per_texel;
}

/**
 * Drop the buffer and the subscriptions of \a entry while keeping the entry itself.
 *
 * Only for a resize, which needs a new buffer of a new size and -- because the subscriptions go
 * with it -- a fresh set of them, whose first poll asks for the full rebuild a resize needs
 * anyway. Removing an entry from the cache needs no call: the handles free themselves.
 */
static void composite_entry_reset(CompositeCacheEntry &entry)
{
  entry.ibuf.reset();
  entry.partial_update_users.clear();
}

/** Bytes per texel a full channel set occupies: the color channels are the float ones. */
static int64_t composite_one_set_bytes_per_texel()
{
  int64_t bytes_per_texel = 0;
  for (const int i : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
    bytes_per_texel += BKE_paint_material_channel_info(eMaterialPaintChannel(i)).is_color ?
                           COMPOSITE_FLOAT_TEXEL_BYTES :
                           COMPOSITE_BYTE_TEXEL_BYTES;
  }
  return bytes_per_texel;
}

/**
 * The floor is the live budget, which starts at #COMPOSITE_CACHE_BUDGET_BYTES and scales with
 * #UserDef::paint_layers_cache_budget_mb. Above the floor, the budget grows to hold one composite
 * per channel and tile at the size being gathered: a larger material's whole set would otherwise
 * evict itself on every redraw, since the gather needs all of its channels resident at once.
 */
static void composite_cache_enforce_budget(const CompositeCacheKey &keep,
                                           const int width,
                                           const int height,
                                           const int2 budget_canvas)
{
  /* The floor has to cover the whole set the caller is gathering, not just the channel being
   * evaluated: a cropped Curve Patch row can make a scalar channel's stack 1088 while the Base
   * Color composite of the same preview is 4096. Computing the floor from the smaller stack would
   * evict the 4096 entry on the next channel's pass, and the gather would recompute it every
   * redraw. */
  const int floor_width = std::max(width, budget_canvas.x);
  const int floor_height = std::max(height, budget_canvas.y);
  const int64_t one_set_bytes = int64_t(floor_width) * floor_height *
                                composite_one_set_bytes_per_texel();
  const int64_t budget_bytes = std::max(g_composite_cache_budget, one_set_bytes);
  bke::paint_material_cache::enforce_budget(
      g_cache.entries, keep, budget_bytes, composite_entry_size_in_bytes);
}

void bke::paint_material_cache::composite_cache_set_budget(const int64_t bytes)
{
  g_composite_cache_budget = bytes;
}

int64_t bke::paint_material_cache::composite_cache_get_budget()
{
  /* The configured floor, not the effective `max(floor, one_set_bytes)` the enforcement takes: a
   * snapshot/restore of the budgets has to put the preference's value back, and the one-set floor
   * is a per-gather allowance, not a setting. */
  return g_composite_cache_budget;
}

int64_t bke::paint_material_cache::composite_cache_bytes()
{
  int64_t bytes = 0;
  for (const CompositeCacheEntry &entry : g_cache.entries.values()) {
    bytes += composite_entry_size_in_bytes(entry);
  }
  return bytes;
}

void BKE_paint_material_cache_budgets_sync_from_userdef()
{
  /* The composite and Combined preview are entries of the same budget table the other caches read,
   * so the one sync that applies it covers them; this entry point stays for the callers that name
   * the material caches. */
  BKE_paint_layers_cache_budgets_sync_from_userdef();
}

/** Every image the stack reads, in the order the layers are composited. */
static void composite_stack_images_gather(Span<PaintMaterialCompositeImageLayer> image_layers,
                                          Vector<Image *> &r_images)
{
  r_images.clear();
  r_images.reserve(image_layers.size() * 2);
  for (const PaintMaterialCompositeImageLayer &layer : image_layers) {
    /* Nulls and duplicates are the poll's business, not this function's. */
    r_images.append(layer.color_image);
    r_images.append(layer.mask_image);
    /* An Anchor Point slice carries no pixels in the hash; a stroke on its source reaches the cache
     * through the source's maps. */
    r_images.extend(layer.grey_input_images);
    for (const PaintMaterialCompositeMaskItem &item : layer.mask_items) {
      r_images.append(item.image);
      r_images.extend(item.grey_input_images);
      /* A coverage operator reads its own map, so an edit to it must be seen by the cache too. */
      r_images.append(item.coverage_image);
    }
    for (const PaintMaterialCompositeCorrection &correction : layer.content_corrections) {
      r_images.append(correction.image);
      r_images.append(correction.coverage_image);
      r_images.append(correction.anchor_point_coverage_image);
      r_images.extend(correction.grey_input_images);
      /* A CPU-computed effect reads the row's maps through the effect cache, no Image of its own:
       * its input's maps are carried so a stroke on one reaches the cache. */
      r_images.extend(correction.effect_images);
      r_images.append(correction.effect_image);
    }
    if (layer.is_folder) {
      /* The images a folder holds are read through it, so a stroke deep inside still reaches the
       * cache. */
      Vector<Image *> nested;
      composite_stack_images_gather(Span<PaintMaterialCompositeImageLayer>(
                                        layer.children.data(), int64_t(layer.children.size())),
                                    nested);
      r_images.extend(nested);
    }
  }
}

/**
 * The output size to evaluate at: \a output_size when the caller decided one, the canvas otherwise.
 *
 * Nothing is derived here. The octave of an interactive preview is decided once, by the gather that
 * fills every channel's composite, because the preview reads them together: an octave this cache
 * settled on per entry would differ from the next channel's whenever their histories did, and the
 * preview would drop the channel that disagreed.
 *
 * A size that is not a power-of-two fraction of the canvas is not an octave of it and is refused:
 * the buffer covers the whole canvas, and texels that do not land on that grid would sit somewhere
 * the UV mapping does not expect them. Refusing rather than resampling keeps the size mismatch
 * visible instead of silently blurring it away.
 */
static void composite_output_size_for(const int canvas_width,
                                      const int canvas_height,
                                      const int2 &output_size,
                                      int &r_width,
                                      int &r_height)
{
  r_width = canvas_width;
  r_height = canvas_height;
  if (output_size.x <= 0 || output_size.y <= 0 || output_size.x > canvas_width ||
      output_size.y > canvas_height || canvas_width % output_size.x != 0 ||
      canvas_height % output_size.y != 0 ||
      !is_power_of_2_i(canvas_width / output_size.x) ||
      !is_power_of_2_i(canvas_height / output_size.y))
  {
    return;
  }
  r_width = output_size.x;
  r_height = output_size.y;
}

ImBuf *BKE_paint_material_composite_cache_ensure(
    const Material &ma,
    const int channel,
    Span<PaintMaterialCompositeImageLayer> image_layers,
    const uint64_t stack_hash,
    uint64_t *r_revision,
    PaintMaterialCompositeEvalStats *r_stats,
    rcti *r_changed_region,
    FunctionRef<bool(Vector<PaintMaterialCompositeImageLayer> &)> full_layers,
    const int2 &output_size,
    const int tile_number,
    const bool float_output,
    const int2 &budget_canvas,
    const int2 &fallback_canvas)
{
  bke::paint_perf::ScopedTimer perf_timer("composite_cache_ensure");
  if (r_changed_region != nullptr) {
    /* Initialized before any early return, so that "nothing was recomputed" is never confused with
     * "the caller forgot to look". */
    BLI_rcti_init(r_changed_region, 0, 0, 0, 0);
  }

  int width = 0;
  int height = 0;
  const char *byte_colorspace = nullptr;
  if (!composite_stack_bottom_layer_info(image_layers, width, height, &byte_colorspace, true)) {
    /* A stack of constant rows with no map describes no dimensions: a caller that knows the canvas
     * it stands for hands it in as an explicit grid, as #BKE_paint_layers_composite_image does.
     * Without one there is nothing to allocate and the caller falls back. */
    if (fallback_canvas.x <= 0 || fallback_canvas.y <= 0) {
      return nullptr;
    }
    width = fallback_canvas.x;
    height = fallback_canvas.y;
    byte_colorspace = nullptr;
  }
  if (byte_colorspace == nullptr) {
    /* A Gradient-only stack has no image to take the encoding from: use the channel's role, the
     * same one a composited map gets. */
    const bool is_color = BKE_paint_material_channel_info(eMaterialPaintChannel(channel)).is_color;
    byte_colorspace = IMB_colormanagement_role_colorspace_name_get(
        is_color ? COLOR_ROLE_DEFAULT_BYTE : COLOR_ROLE_DATA);
  }

  /* The output size: the canvas, or the octave the caller asked for. The canvas is recorded
   * separately because the buffer may be a fraction of it. */
  int out_width = width;
  int out_height = height;

  const CompositeCacheKey key = composite_cache_key(ma, channel, tile_number, float_output);

  const bool entry_existed = g_cache.entries.contains(key);
  CompositeCacheEntry &entry = g_cache.entries.lookup_or_add_default(key);
  entry.last_use = ++g_cache.use_counter;

  composite_output_size_for(width, height, output_size, out_width, out_height);

  const bool size_changed = entry.ibuf == nullptr || entry.width != out_width ||
                            entry.height != out_height || entry.canvas_width != width ||
                            entry.canvas_height != height;
  /* Recorded unconditionally, like the Combined cache records its canvas: an octave that absorbs
   * a canvas resize -- 4096 to 2048 while the display keeps the output at 1024 -- would otherwise
   * go on reporting the old one. */
  entry.canvas_width = width;
  entry.canvas_height = height;
  if (size_changed) {
    composite_entry_reset(entry);
    entry.ibuf.reset(IMB_allocImBuf(
        uint(out_width),
        uint(out_height),
        float_output ? ImBufFlags::FloatData : ImBufFlags::ByteData));
    if (entry.ibuf == nullptr) {
      g_cache.entries.remove(key);
      return nullptr;
    }
    entry.ibuf->channels = 4;
    entry.width = out_width;
    entry.height = out_height;
  }

  /* What the source images say changed since the last call.
   *
   * Polled rather than reported: a caller that edits pixels no longer has to remember to tell this
   * cache, and -- the reason this exists -- a blanket ID tag from an unrelated subsystem can no
   * longer overwrite a precise report with "everything". Placed after the reallocation above so a
   * resize, which drops the subscriptions with the buffer, is followed by fresh ones whose first
   * poll asks for the full rebuild a resize needs anyway. */
  Vector<Image *> source_images;
  composite_stack_images_gather(image_layers, source_images);
  /* A reported rectangle arrives in the image's own texels, which are the canvas's. The composite
   * stores those texels when it is at the canvas, and a fraction of them at an octave: rounded
   * outwards, so a dab never loses its edge and leaves a stale fringe. */
  const bool entry_scaled = entry.width != width || entry.height != height;
  const auto poll_region_to_entry = [&](const rcti &region) {
    return bke::paint_material_cache::rect_scale(
        region, int2(width, height), int2(entry.width, entry.height));
  };
  const bke::paint_material_cache::PollResult poll = bke::paint_material_cache::subscriptions_poll(
      entry.partial_update_users,
      source_images,
      entry_scaled ? FunctionRef<rcti(const rcti &)>(poll_region_to_entry) :
                     FunctionRef<rcti(const rcti &)>(),
      key.tile_number);
  if (poll.needs_full_update) {
    entry.dirty_full = true;
  }
  if (!BLI_rcti_is_empty(&poll.changed_region)) {
    if (BLI_rcti_is_empty(&entry.dirty_region)) {
      entry.dirty_region = poll.changed_region;
    }
    else {
      BLI_rcti_union(&entry.dirty_region, &poll.changed_region);
    }
  }

  const bool rebuild_all = size_changed || entry.stack_hash != stack_hash || entry.dirty_full;
  const bool rebuild_region = !rebuild_all && !BLI_rcti_is_empty(&entry.dirty_region);
  perf_timer.note("channel=%d %dx%d out=%dx%d layers=%d rebuild=%s (size=%d hash=%d dirty_full=%d) "
                  "region=%dx%d existed=%d pass=%016llx entry=%016llx",
                  channel,
                  width,
                  height,
                  out_width,
                  out_height,
                  int(image_layers.size()),
                  rebuild_all ? "ALL" : (rebuild_region ? "region" : "none"),
                  int(size_changed),
                  int(entry.stack_hash != stack_hash),
                  int(entry.dirty_full),
                  BLI_rcti_size_x(&entry.dirty_region),
                  BLI_rcti_size_y(&entry.dirty_region),
                  int(entry_existed),
                  static_cast<unsigned long long>(stack_hash),
                  static_cast<unsigned long long>(entry.stack_hash));
  if (rebuild_all) {
    if (float_output) {
      /* Scene linear, so the display transform applies to it as it does to a render result. The
       * byte canvas of the channel passes encodes to the layer's colorspace instead; this one
       * holds the straight scene-linear evaluation unclamped, which is what lets the Combined
       * preview keep a filter's HDR output the way the viewport's live graph does. */
      IMB_colormanagement_assign_float_colorspace(
          entry.ibuf.get(),
          IMB_colormanagement_role_colorspace_name_get(COLOR_ROLE_SCENE_LINEAR));
    }
    else {
      /* Only with the stack: the bottom layer decides the colorspace, and a region refresh cannot
       * have changed which layer that is. Non-Color layers -- Roughness, Metallic, a normal map --
       * must not be handed on as sRGB, or the composite is display-transformed on its way to the
       * screen while the layer it is made of is not. */
      BLI_assert(byte_colorspace != nullptr);
      IMB_colormanagement_assign_byte_colorspace(entry.ibuf.get(), byte_colorspace);
    }
  }

  if (rebuild_all || rebuild_region) {
    const rcti *region = rebuild_region ? &entry.dirty_region : nullptr;
    /* A layered material's rows blend over the channel's own neutral value, so a partially
     * covered row fades towards what the material shows where nothing covers it rather than
     * towards zero; the same start the description's own composite uses. */
    float bottom_color[4];
    const bool has_bottom = BKE_paint_layers_is_layered(ma) && channel >= 0 &&
                            channel < PAINT_MATERIAL_CHANNEL_NUM;
    if (has_bottom) {
      /* The display's fourth component is the channel's coverage, not the bottom colour's alpha:
       * the stack has laid nothing until a row covers a texel. Only the display cache starts there;
       * the map/bake composite keeps the bottom alpha (see composite_channel_linear). */
      BKE_paint_layers_channel_display_bottom_color(eMaterialPaintChannel(channel), bottom_color);
    }
    /* The slices are rendered here and nowhere earlier: the description above was enough to find
     * out that nothing changed, which is what almost every call is. */
    Vector<PaintMaterialCompositeImageLayer> evaluated_layers;
    Span<PaintMaterialCompositeImageLayer> eval_layers = image_layers;
    if (full_layers) {
      if (!full_layers(evaluated_layers)) {
        g_cache.entries.remove(key);
        return nullptr;
      }
      eval_layers = evaluated_layers;
    }
    bool eval_ok;
    {
      bke::paint_perf::ScopedTimer perf_eval("composite_eval_images");
      if (float_output) {
        /* The float canvas takes the straight scene-linear evaluation directly: no encoding, and
         * no clamp -- a filter that overshoots (Exposure, Add) keeps its HDR value. The byte
         * canvas clamps at its encode instead, which is its own contract. The region still bounds
         * what gets recomputed; the target describes the whole buffer, like the byte path's. */
        float *dst_pixels = entry.ibuf->float_data_for_write();
        if (dst_pixels == nullptr) {
          g_cache.entries.remove(key);
          return nullptr;
        }
        const MutableSpan<float> storage(dst_pixels, int64_t(entry.ibuf->x) * entry.ibuf->y * 4);
        eval_ok = BKE_paint_material_composite_eval_images_linear(
            eval_layers,
            PaintMaterialCompositeLinearTarget::frame(storage, entry.ibuf->x),
            region,
            r_stats,
            has_bottom ? bottom_color : nullptr,
            out_width,
            out_height,
            /*coverage_alpha=*/true);
      }
      else {
        eval_ok = BKE_paint_material_composite_eval_images(eval_layers,
                                                           entry.ibuf.get(),
                                                           region,
                                                           r_stats,
                                                           has_bottom ? bottom_color : nullptr,
                                                           out_width,
                                                           out_height,
                                                           /*coverage_alpha=*/true);
      }
      perf_eval.note("channel=%d region=%s gradient_items=%d gradient_samples=%lld",
                     channel,
                     region != nullptr ? "partial" : "full",
                     r_stats != nullptr ? r_stats->gradient_items : 0,
                     r_stats != nullptr ? static_cast<long long>(r_stats->gradient_samples) : 0LL);
    }
    if (!eval_ok) {
      g_cache.entries.remove(key);
      return nullptr;
    }
    if (r_changed_region != nullptr) {
      /* The caller derives its own pixels from these and needs to refresh no more than what really
       * moved; a full rebuild is reported as the whole buffer rather than as "everything", so one
       * rectangle type covers both cases. Read before #dirty_region is reset below. */
      if (rebuild_all) {
        BLI_rcti_init(r_changed_region, 0, entry.ibuf->x, 0, entry.ibuf->y);
      }
      else {
        /* The dirty rectangle is rounded out to the partial-update chunks, which can be larger than
         * a small buffer; the caller indexes pixels with it, so it must stay inside the buffer. */
        rcti buffer_rect;
        BLI_rcti_init(&buffer_rect, 0, entry.ibuf->x, 0, entry.ibuf->y);
        if (!BLI_rcti_isect(&entry.dirty_region, &buffer_rect, r_changed_region)) {
          BLI_rcti_init(r_changed_region, 0, 0, 0, 0);
        }
      }
    }
    entry.stack_hash = stack_hash;
    entry.dirty_full = false;
    entry.revision = ++g_cache.revision_counter;
    BLI_rcti_init(&entry.dirty_region, 0, 0, 0, 0);
  }

  if (r_revision != nullptr) {
    *r_revision = entry.revision;
  }
  composite_cache_enforce_budget(key, width, height, budget_canvas);
  return entry.ibuf.get();
}

void BKE_paint_material_composite_cache_invalidate(const Material *ma)
{
  if (ma == nullptr) {
    for (CompositeCacheEntry &entry : g_cache.entries.values()) {
      entry.dirty_full = true;
    }
    return;
  }
  const uint32_t session_uid = ma->id.session_uid;
  for (auto item : g_cache.entries.items()) {
    if (item.key.material_session_uid == session_uid) {
      item.value.dirty_full = true;
    }
  }
}

void BKE_paint_material_composite_cache_free_material(const Material &ma)
{
  if (g_cache.entries.is_empty()) {
    /* This runs from #ID free, so it is on the path of every material in every file ever loaded,
     * almost none of which was ever composited. */
    return;
  }
  const uint32_t session_uid = ma.id.session_uid;
  Vector<CompositeCacheKey> dead_keys;
  for (auto item : g_cache.entries.items()) {
    if (item.key.material_session_uid == session_uid) {
      dead_keys.append(item.key);
    }
  }
  /* Collected first: removing from the map while iterating it would invalidate the iteration. */
  for (const CompositeCacheKey &key : dead_keys) {
    g_cache.entries.remove(key);
  }
}

void BKE_paint_material_composite_cache_free_all()
{
  /* Clearing is the whole teardown: every entry owns its buffer and its subscriptions outright. */
  g_cache.entries.clear();
}

bool BKE_paint_material_composite_cache_contains(const Material &ma,
                                                 const int channel,
                                                 const bool float_output)
{
  const CompositeCacheKey key = composite_cache_key(
      ma, channel, PAINT_TILE_NUMBER_BASE, float_output);
  return g_cache.entries.contains(key);
}

ImBuf *BKE_paint_material_composite_cache_peek(const Material &ma,
                                               const int channel,
                                               uint64_t *r_revision,
                                               const bool float_output)
{
  const CompositeCacheKey key = composite_cache_key(
      ma, channel, PAINT_TILE_NUMBER_BASE, float_output);
  CompositeCacheEntry *entry = g_cache.entries.lookup_ptr(key);
  if (entry == nullptr || entry->ibuf == nullptr) {
    return nullptr;
  }
  /* As #BKE_paint_material_combined_cache_peek: a displayed buffer is a use, but not a recompute. */
  entry->last_use = ++g_cache.use_counter;
  if (r_revision != nullptr) {
    *r_revision = entry->revision;
  }
  return entry->ibuf.get();
}

bool BKE_paint_material_composite_cache_sizes_get(const Material &ma,
                                                 const int channel,
                                                 int2 &r_canvas,
                                                 int2 &r_output,
                                                 const bool float_output)
{
  const CompositeCacheKey key = composite_cache_key(
      ma, channel, PAINT_TILE_NUMBER_BASE, float_output);
  const CompositeCacheEntry *entry = g_cache.entries.lookup_ptr(key);
  if (entry == nullptr || entry->ibuf == nullptr) {
    return false;
  }
  /* Deliberately not a use: a size query must not keep an entry alive against the budget. */
  r_canvas = int2(entry->canvas_width, entry->canvas_height);
  r_output = int2(entry->width, entry->height);
  return true;
}

/** \} */

}  // namespace blender
