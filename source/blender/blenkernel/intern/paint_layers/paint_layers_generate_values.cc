/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * The values half of the paint-layer generator.
 *
 * The generated topology (the channel chains, the row groups, the interface) is a function of the
 * description's *structure* alone; a row's animatable values -- its opacity and a Fill row's
 * constant -- are inputs of that row's group. This file copies the current values from the
 * description into those inputs, without touching a single node, so a slider move never rebuilds a
 * group. #BKE_paint_layers_values_sync is called on every value edit and from the material's
 * evaluation, where an animated value has to reach the evaluated copy.
 */

#include "BKE_paint_layers_generate.hh"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "BLI_index_range.hh"
#include "BLI_listbase_iterator.hh"
#include "BLI_math_base.h"
#include "BLI_math_constants.h"
#include "BLI_math_matrix.h"
#include "BLI_math_rotation.h"
#include "BLI_math_vector.h"
#include "BLI_string.h"
#include "BLI_ustring.hh"
#include "BLI_uuid.h"

#include "BKE_colortools.hh"
#include "BKE_lib_id.hh"
#include "BKE_material.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BKE_node_tree_interface.hh"
#include "BKE_node_tree_update.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_frozen.hh"
#include "BKE_paint_layers_generator.hh"
#include "BKE_paint_layers_gradient.hh"
#include "BKE_paint_material_composite.hh"

#include "DEG_depsgraph.hh"
#include "DEG_depsgraph_build.hh"

#include "NOD_socket.hh"

#include "DNA_ID.h"
#include "DNA_image_types.h"
#include "DNA_material_types.h"
#include "DNA_node_tree_interface_types.h"
#include "DNA_node_types.h"
#include "DNA_object_types.h"

#include "paint_layers_generate_intern.hh"
#include "paint_layers_intern.hh"
#include "paint_layers_kind.hh"
#include "paint_material_generator_group_ids.hh"

namespace blender {
using namespace bke::paint_layers;

namespace {

/**
 * Write one value socket of \a instance from its row. \return false when the socket names a value
 * the description no longer carries (or vice versa), which the caller treats as "the tree was
 * hand-edited": it rebuilds rather than silently keeping a stale value. A socket with no role is a
 * contract socket (Below/Result), not a value, and is left alone.
 */
bool values_sync_socket(Material &ma,
                        const PaintLayerFormMap &forms,
                        const bNodeTreeInterfaceSocket &iface,
                        bNodeSocket &socket)
{
  const char *role = prop_string_get(iface.properties, INPUT_ROLE_PROP);
  if (role == nullptr) {
    return true;
  }
  bUUID marker = BLI_uuid_nil();
  if (!uid_prop_get(iface.properties, INPUT_MARKER_PROP, marker)) {
    return false;
  }
  const MaterialPaintLayer *layer = BKE_paint_layers_find(ma, marker);
  if (layer == nullptr) {
    return false;
  }
  const int channel = prop_int_get(iface.properties, INPUT_CHANNEL_PROP, -1);

  if (STREQ(role, ROLE_OPACITY)) {
    if (socket.default_value == nullptr) {
      return false;
    }
    /* A group built from the bake of the whole row holds the row's visibility alone; one built
     * live, or from a bake of the row's *content* alone, holds the full opacity -- over a content
     * bake the opacity is laid live, mask and blend with it. If the row's state moved since (a
     * pixel edit made the bake invalid, or the row changed which of the three shapes it is built
     * in) the group has the wrong shape and cannot be fixed by a value, so the caller rebuilds. */
    const bool built_visibility_only = prop_int_get(iface.properties, INPUT_SUBSTITUTED_PROP, 0) !=
                                       0;
    const bool visibility_only = paint_layer_row_substituted(ma, *layer) &&
                                 paint_layer_bake_scope(*layer, false) ==
                                     PaintLayerBakeScope::WholeRow;
    if (built_visibility_only != visibility_only) {
      return false;
    }
    const float scale = forms.lookup_default(layer, {}).pass_through_scale;
    const float value = paint_layer_row_opacity_input_value(
        *layer, channel, scale, visibility_only);
    static_cast<bNodeSocketValueFloat *>(socket.default_value)->value = value;
    if (iface.socket_data != nullptr) {
      static_cast<bNodeSocketValueFloat *>(iface.socket_data)->value = value;
    }
    return true;
  }
  if (STREQ(role, ROLE_BLEND_IS_MIX)) {
    if (socket.default_value == nullptr || channel < 0 || channel >= PAINT_MATERIAL_CHANNEL_NUM) {
      return false;
    }
    /* The alpha model follows the channel's mode: Mix lays the row's alpha by its factor, every
     * other mode keeps the alpha below. Both are built; this input picks one. */
    const int ramp = BKE_paint_layers_blend_to_ramp(eMaterialPaintLayerBlend(
        BKE_paint_layers_channel_blend_effective(*layer, channel)));
    const float value = (ramp == MA_RAMP_BLEND) ? 1.0f : 0.0f;
    static_cast<bNodeSocketValueFloat *>(socket.default_value)->value = value;
    if (iface.socket_data != nullptr) {
      static_cast<bNodeSocketValueFloat *>(iface.socket_data)->value = value;
    }
    return true;
  }
  if (STREQ(role, ROLE_HEIGHT_SCALE)) {
    if (socket.default_value == nullptr) {
      return false;
    }
    /* The Height record's scale is the one value the height modes read; the channel is Height by
     * the role's own contract. */
    const float value = BKE_paint_layers_channel_height_scale(*layer,
                                                               PAINT_MATERIAL_CHANNEL_HEIGHT);
    static_cast<bNodeSocketValueFloat *>(socket.default_value)->value = value;
    if (iface.socket_data != nullptr) {
      static_cast<bNodeSocketValueFloat *>(iface.socket_data)->value = value;
    }
    return true;
  }
  if (STREQ(role, ROLE_PARAM)) {
    /* The position names the parameter in the row's kind schema; a row whose kind lost it (a
     * hand-edited tree) cannot be trusted, so the caller rebuilds. A color or a vector parameter
     * rides a typed socket of its own, written whole the way the scalar is. */
    const PaintLayerKindInfo *kind = paint_layer_kind_of(*layer);
    const int index = prop_int_get(iface.properties, INPUT_PARAM_PROP, -1);
    if (kind == nullptr || index < 0 || index >= kind->params_num || socket.default_value == nullptr)
    {
      return false;
    }
    switch (kind->params[index].type) {
      case PaintLayerKindParamType::Color: {
        float color[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        paint_layer_kind_param_color_get(*layer, index, color);
        copy_v4_v4(static_cast<bNodeSocketValueRGBA *>(socket.default_value)->value, color);
        if (iface.socket_data != nullptr) {
          copy_v4_v4(static_cast<bNodeSocketValueRGBA *>(iface.socket_data)->value, color);
        }
        return true;
      }
      case PaintLayerKindParamType::Vector: {
        float vector[3];
        paint_layer_kind_param_vector_get(*layer, index, vector);
        copy_v3_v3(static_cast<bNodeSocketValueVector *>(socket.default_value)->value, vector);
        if (iface.socket_data != nullptr) {
          copy_v3_v3(static_cast<bNodeSocketValueVector *>(iface.socket_data)->value, vector);
        }
        return true;
      }
      default: {
        const float value = paint_layer_kind_param_get(*layer, index);
        static_cast<bNodeSocketValueFloat *>(socket.default_value)->value = value;
        if (iface.socket_data != nullptr) {
          static_cast<bNodeSocketValueFloat *>(iface.socket_data)->value = value;
        }
        return true;
      }
    }
  }
  if (STREQ(role, ROLE_MASK_OPACITY) || STREQ(role, ROLE_MASK_VALUE) ||
      STREQ(role, ROLE_MASK_ENABLED) || STREQ(role, ROLE_MASK_CONTRAST))
  {
    /* The marker names the owner row, and the item is whatever base mask it carries now; a mask
     * correction's inputs name the correction itself. */
    const MaterialPaintLayer *mask = (layer->role == MA_PAINT_LAYER_ROLE_MASK_ITEM) ?
                                         layer :
                                         BKE_paint_layers_mask_base(*layer);
    if (mask == nullptr || socket.default_value == nullptr) {
      return false;
    }
    float value = 0.0f;
    if (STREQ(role, ROLE_MASK_OPACITY)) {
      value = BKE_paint_layers_effective_opacity(*mask);
    }
    else if (STREQ(role, ROLE_MASK_CONTRAST)) {
      value = BKE_paint_layers_mask_contrast_get(*mask);
    }
    else if (STREQ(role, ROLE_MASK_ENABLED)) {
      value = (mask->flag & MA_PAINT_LAYER_ENABLED) != 0 ? 1.0f : 0.0f;
    }
    else if (paint_layer_kind_is_map_coverage(*mask)) {
      /* Gradient carries the item's standard value; White/Black read one. */
      value = BKE_paint_layers_mask_item_output_value(*mask);
    }
    else {
      const MaterialPaintLayerChannel *record = paint_layer_channel_find(
          *mask, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
      if (record == nullptr) {
        return false;
      }
      value = paint_layer_mask_constant(*record);
    }
    static_cast<bNodeSocketValueFloat *>(socket.default_value)->value = value;
    if (iface.socket_data != nullptr) {
      static_cast<bNodeSocketValueFloat *>(iface.socket_data)->value = value;
    }
    return true;
  }
  if (STREQ(role, ROLE_MAPPING_OFFSET) || STREQ(role, ROLE_MAPPING_SCALE) ||
      STREQ(role, ROLE_MAPPING_ROTATION) || STREQ(role, ROLE_MAPPING_MIRROR_CENTER))
  {
    /* The Mapping's three Vector inputs and the Mirror fold's center; the marker names the row
     * that owns the mapping. The scale goes through the helper the CPU shares, so an old file's
     * zero axis reads as one on both. */
    if (socket.default_value == nullptr) {
      return false;
    }
    float value[3] = {0.0f, 0.0f, 0.0f};
    if (STREQ(role, ROLE_MAPPING_OFFSET)) {
      BKE_paint_layers_transform_effective_offset(*layer, value);
    }
    else if (STREQ(role, ROLE_MAPPING_SCALE)) {
      value[0] = BKE_paint_layers_mapping_scale_normalize(layer->mapping.scale[0]);
      value[1] = BKE_paint_layers_mapping_scale_normalize(layer->mapping.scale[1]);
      value[2] = 1.0f;
    }
    else if (STREQ(role, ROLE_MAPPING_MIRROR_CENTER)) {
      value[0] = layer->mapping.mirror_center[0];
      value[1] = layer->mapping.mirror_center[1];
    }
    else {
      value[2] = layer->mapping.rotation;
    }
    copy_v3_v3(static_cast<bNodeSocketValueVector *>(socket.default_value)->value, value);
    if (iface.socket_data != nullptr) {
      copy_v3_v3(static_cast<bNodeSocketValueVector *>(iface.socket_data)->value, value);
    }
    return true;
  }
  if (STREQ(role, ROLE_GRADIENT_START) || STREQ(role, ROLE_GRADIENT_END)) {
    if (layer->gradient == nullptr || socket.default_value == nullptr) {
      return false;
    }
    const float *source = STREQ(role, ROLE_GRADIENT_START) ? layer->gradient->start :
                                                             layer->gradient->end;
    /* A UV line is 2D: the socket carries Z = 0 so the shader ignores whatever the payload holds. */
    const bool is_uv = layer->gradient->space == MA_PAINT_LAYER_GRADIENT_SPACE_UV;
    const float value[3] = {source[0], source[1], is_uv ? 0.0f : source[2]};
    copy_v3_v3(static_cast<bNodeSocketValueVector *>(socket.default_value)->value, value);
    if (iface.socket_data != nullptr) {
      copy_v3_v3(static_cast<bNodeSocketValueVector *>(iface.socket_data)->value, value);
    }
    return true;
  }
  if (STREQ(role, ROLE_COLOR_BALANCE)) {
    /* The folded triple the MULTIPLY_ADD / MAXIMUM / POWER chain reads; the position names which
     * one (0: A, 4: B, 8: E). The method the payload carries is invisible here — both fold into the
     * same numbers — and a null payload reads as the neutral one, so the socket keeps the
     * identity's values. */
    const int position = prop_int_get(iface.properties, INPUT_PARAM_PROP, -1);
    const auto triple_matches = [position]() {
      for (const auto &triple : PAINT_LAYER_COLOR_BALANCE_TRIPLES) {
        if (triple.position == position) {
          return true;
        }
      }
      return false;
    };
    if (!triple_matches() || socket.default_value == nullptr) {
      return false;
    }
    const MaterialPaintLayerColorBalance &balance = paint_layer_color_balance_or_neutral(*layer);
    float folded[PAINT_LAYER_COLOR_BALANCE_FOLDED_NUM];
    paint_layer_color_balance_fold(balance, folded);
    const float value[3] = {folded[position], folded[position + 1], folded[position + 2]};
    copy_v3_v3(static_cast<bNodeSocketValueVector *>(socket.default_value)->value, value);
    if (iface.socket_data != nullptr) {
      copy_v3_v3(static_cast<bNodeSocketValueVector *>(iface.socket_data)->value, value);
    }
    return true;
  }
  if (STREQ(role, ROLE_CHANNEL_MIXER)) {
    /* One of the matrix's four vectors: a row (position 0, 4 or 8) or the constants (position 3).
     * The monochrome switch is folded in here too, so flipping it is a value edit like the matrix
     * itself, and a null payload reads as the neutral identity. */
    const int position = prop_int_get(iface.properties, INPUT_PARAM_PROP, -1);
    if (socket.default_value == nullptr) {
      return false;
    }
    int vector_index = -1;
    for (const int i : IndexRange(PAINT_LAYER_CHANNEL_MIXER_VECTOR_NUM)) {
      if (PAINT_LAYER_CHANNEL_MIXER_VECTORS[i].position == position) {
        vector_index = i;
        break;
      }
    }
    if (vector_index < 0) {
      return false;
    }
    static const MaterialPaintLayerChannelMixer neutral = {};
    float folded[PAINT_LAYER_CHANNEL_MIXER_FOLDED_NUM];
    paint_layer_channel_mixer_fold(
        layer->channel_mixer != nullptr ? *layer->channel_mixer : neutral,
        paint_layer_kind_param_bool_get(*layer, PAINT_LAYER_CHANNEL_MIXER_MONOCHROME),
        folded);
    float value[3];
    paint_layer_channel_mixer_vector_get(folded, vector_index, value);
    copy_v3_v3(static_cast<bNodeSocketValueVector *>(socket.default_value)->value, value);
    if (iface.socket_data != nullptr) {
      copy_v3_v3(static_cast<bNodeSocketValueVector *>(iface.socket_data)->value, value);
    }
    return true;
  }
  if (STREQ(role, ROLE_PROJECTION_CENTER) || STREQ(role, ROLE_PROJECTION_SIZE) ||
      STREQ(role, ROLE_PROJECTION_ROTATION))
  {
    if (socket.default_value == nullptr) {
      return false;
    }
    float value[3] = {0.0f, 0.0f, 0.0f};
    if (layer->projection != nullptr) {
      if (STREQ(role, ROLE_PROJECTION_CENTER)) {
        copy_v3_v3(value, layer->projection->center);
      }
      else if (STREQ(role, ROLE_PROJECTION_SIZE)) {
        /* Shared with the CPU composite and the gizmo: one means the controller's scale is the
         * frame's scale, so the inline extents are not applied twice. */
        BKE_paint_layers_projection_size_effective(*layer, value);
      }
      else {
        float normal[3];
        BKE_paint_layers_projection_normal_get(*layer, normal);
        BKE_paint_layers_projection_frame_euler(normal, layer->projection->roll, value);
      }
    }
    else if (STREQ(role, ROLE_PROJECTION_SIZE)) {
      /* A group kept across a switch back to UV still carries the inputs; a stale one reads the
       * identity rather than failing the sync and rebuilding forever. */
      value[0] = value[1] = value[2] = 1.0f;
    }
    copy_v3_v3(static_cast<bNodeSocketValueVector *>(socket.default_value)->value, value);
    if (iface.socket_data != nullptr) {
      copy_v3_v3(static_cast<bNodeSocketValueVector *>(iface.socket_data)->value, value);
    }
    return true;
  }
  if (STREQ(role, ROLE_GRADIENT_MIDPOINT) || STREQ(role, ROLE_GRADIENT_TYPE) ||
      STREQ(role, ROLE_GRADIENT_REPEAT))
  {
    if (layer->gradient == nullptr || socket.default_value == nullptr) {
      return false;
    }
    float value = BKE_paint_layers_gradient_midpoint_effective(*layer->gradient);
    if (STREQ(role, ROLE_GRADIENT_TYPE)) {
      value = float(layer->gradient->type);
    }
    else if (STREQ(role, ROLE_GRADIENT_REPEAT)) {
      value = float(layer->gradient->repeat);
    }
    static_cast<bNodeSocketValueFloat *>(socket.default_value)->value = value;
    if (iface.socket_data != nullptr) {
      static_cast<bNodeSocketValueFloat *>(iface.socket_data)->value = value;
    }
    return true;
  }
  if (STREQ(role, ROLE_GENERATOR_OFFSET) || STREQ(role, ROLE_GENERATOR_SCALE) ||
      STREQ(role, ROLE_GENERATOR_ROTATION))
  {
    /* The placement chain's three Vector inputs, at the same places the build seeded them: a row
     * that is not a pattern generator has no such values, and the caller rebuilds. The kind decides,
     * not the Gradient payload: a row switched away from a Gradient keeps that payload. */
    if (socket.default_value == nullptr ||
        !paint_layer_kind_has_flag(*layer, PAINT_LAYER_KIND_GENERATES))
    {
      return false;
    }
    if (paint_layer_generator_kind_of(*layer) == MA_PAINT_LAYER_GENERATOR_GRADIENT) {
      return false;
    }
    float value[3];
    if (STREQ(role, ROLE_GENERATOR_OFFSET)) {
      value[0] = paint_layer_kind_param_get(*layer, PAINT_LAYER_GEN_OFFSET_X);
      value[1] = paint_layer_kind_param_get(*layer, PAINT_LAYER_GEN_OFFSET_Y);
      value[2] = 0.0f;
    }
    else if (STREQ(role, ROLE_GENERATOR_SCALE)) {
      value[0] = 1.0f;
      value[1] = paint_layer_generator_scale_y_ratio(*layer);
      value[2] = 1.0f;
    }
    else {
      value[0] = 0.0f;
      value[1] = 0.0f;
      value[2] = DEG2RADF(paint_layer_kind_param_get(*layer, PAINT_LAYER_GEN_ROTATION));
    }
    copy_v3_v3(static_cast<bNodeSocketValueVector *>(socket.default_value)->value, value);
    if (iface.socket_data != nullptr) {
      copy_v3_v3(static_cast<bNodeSocketValueVector *>(iface.socket_data)->value, value);
    }
    return true;
  }
  if (STREQ(role, ROLE_PROJECTION_BLEND) || STREQ(role, ROLE_PROJECTION_CLIP)) {
    if (socket.default_value == nullptr) {
      return false;
    }
    const float value = (layer->projection == nullptr) ?
                            (STREQ(role, ROLE_PROJECTION_CLIP) ? 1.0f : 0.0f) :
                        STREQ(role, ROLE_PROJECTION_BLEND) ?
                            layer->projection->blend :
                            ((layer->projection->flag & MA_PAINT_LAYER_PROJECTION_CLIP) != 0) ?
                                1.0f :
                                0.0f;
    static_cast<bNodeSocketValueFloat *>(socket.default_value)->value = value;
    if (iface.socket_data != nullptr) {
      static_cast<bNodeSocketValueFloat *>(iface.socket_data)->value = value;
    }
    return true;
  }
  if (STREQ(role, ROLE_PROJECTION_DEPTH)) {
    if (socket.default_value == nullptr) {
      return false;
    }
    const float value = (layer->projection == nullptr) ?
                            1.0f :
                            ((layer->projection->flag & MA_PAINT_LAYER_PROJECTION_DEPTH) != 0) ?
                                1.0f :
                                0.0f;
    static_cast<bNodeSocketValueFloat *>(socket.default_value)->value = value;
    if (iface.socket_data != nullptr) {
      static_cast<bNodeSocketValueFloat *>(iface.socket_data)->value = value;
    }
    return true;
  }
  if (STREQ(role, ROLE_PROJECTION_FACING)) {
    if (socket.default_value == nullptr) {
      return false;
    }
    /* The hermite runs as one clamped Multiply Add (scale, offset) followed by the graph's two
     * products, from the frame-space normal component along the axis. The band and the Flip Facing
     * sign are baked out of the limit by the helper the CPU bakes with, so a drag or a flip only
     * syncs these three floats. */
    float value[3] = {1.0f, 0.0f, 1.0f};
    if (layer->projection != nullptr) {
      const float angle = BKE_paint_layers_projection_angle_get(*layer);
      const bool invert = BKE_paint_layers_projection_facing_invert_get(*layer);
      BKE_paint_layers_projection_facing_weights(angle, invert, value[0], value[1]);
      value[2] = ((layer->projection->flag & MA_PAINT_LAYER_PROJECTION_FACING) != 0) ? 1.0f : 0.0f;
    }
    copy_v3_v3(static_cast<bNodeSocketValueVector *>(socket.default_value)->value, value);
    if (iface.socket_data != nullptr) {
      copy_v3_v3(static_cast<bNodeSocketValueVector *>(iface.socket_data)->value, value);
    }
    return true;
  }
  if (STREQ(role, ROLE_PROJECTION_FACING_DIR)) {
    if (socket.default_value == nullptr) {
      return false;
    }
    /* The world-space direction the world normal reads against: the controller's world-to-object
     * is the one matrix a live node chain cannot name, so the sync bakes it, and the material's
     * evaluation re-runs this sync, which keeps a turned or animated controller facing exactly.
     * Keeps the faces that look toward the frame's +Z axis; Flip keeps the ones that look away.
     * Without a controller the graph reads the shaded object through a Vector Transform node and
     * this input stays at its identity default. */
    float value[3] = {0.0f, 0.0f, 1.0f};
    if (layer->projection != nullptr && layer->projection_object != nullptr) {
      float w2c[3][3];
      const float4x4 w2c_mat = layer->projection_object->world_to_object();
      for (const int i : IndexRange(3)) {
        for (const int j : IndexRange(3)) {
          w2c[i][j] = w2c_mat[i][j];
        }
      }
      float inv_w2c[3][3];
      invert_m3_m3(inv_w2c, w2c);
      const int8_t axis = BKE_paint_layers_projection_axis_get(*layer);
      value[0] = value[1] = value[2] = 0.0f;
      value[axis] = 1.0f;
      float frame_normal[3];
      BKE_paint_layers_projection_normal_get(*layer, frame_normal);
      float rot[3][3];
      BKE_paint_layers_projection_frame_matrix(frame_normal, layer->projection->roll, rot);
      mul_m3_v3(rot, value);
      mul_m3_v3(inv_w2c, value);
      normalize_v3(value);
    }
    copy_v3_v3(static_cast<bNodeSocketValueVector *>(socket.default_value)->value, value);
    if (iface.socket_data != nullptr) {
      copy_v3_v3(static_cast<bNodeSocketValueVector *>(iface.socket_data)->value, value);
    }
    return true;
  }
  if (STREQ(role, ROLE_PROJECTION_ASPECT)) {
    if (socket.default_value == nullptr) {
      return false;
    }
    /* The fit scales the frame-space coordinates before the UV square and the frame factor read
     * them, so one multiply per axis serves both. The factors sit on the row's two footprint axes
     * (which depend on the projection axis) and the depth axis keeps one, so the slab is untouched:
     * X projects y and z, Y projects x and z, Z projects x and y. */
    float value[3] = {1.0f, 1.0f, 1.0f};
    if (layer->projection != nullptr &&
        (layer->projection->flag & MA_PAINT_LAYER_PROJECTION_FIT_ASPECT) != 0)
    {
      float factors[2];
      const Image *image = BKE_paint_layers_projection_aspect_image(ma, *layer);
      BKE_paint_layers_projection_aspect_factors(image, factors);
      const int8_t axis = BKE_paint_layers_projection_axis_get(*layer);
      const int u_index = (axis == MA_PAINT_LAYER_PROJECTION_AXIS_X) ? 1 : 0;
      const int v_index = (axis == MA_PAINT_LAYER_PROJECTION_AXIS_Z) ? 1 : 2;
      value[u_index] = factors[0];
      value[v_index] = factors[1];
    }
    copy_v3_v3(static_cast<bNodeSocketValueVector *>(socket.default_value)->value, value);
    if (iface.socket_data != nullptr) {
      copy_v3_v3(static_cast<bNodeSocketValueVector *>(iface.socket_data)->value, value);
    }
    return true;
  }
  if (STREQ(role, ROLE_PROJECTION_TILING)) {
    if (socket.default_value == nullptr) {
      return false;
    }
    /* A projected row has no UV Adjust; its mapping scale is the tiling of the map over the frame,
     * one per UV axis, and a zeroed scale reads as one like everywhere else. */
    const float value[3] = {BKE_paint_layers_mapping_scale_normalize(layer->mapping.scale[0]),
                            BKE_paint_layers_mapping_scale_normalize(layer->mapping.scale[1]),
                            1.0f};
    copy_v3_v3(static_cast<bNodeSocketValueVector *>(socket.default_value)->value, value);
    if (iface.socket_data != nullptr) {
      copy_v3_v3(static_cast<bNodeSocketValueVector *>(iface.socket_data)->value, value);
    }
    return true;
  }
  if (STREQ(role, ROLE_LIVE_CONSTANT) || STREQ(role, ROLE_LIVE_COVERAGE)) {
    /* A plain value of the row's source. A source that stopped supplying one here is a different
     * shape of group, which only a rebuild can make right. */
    if (socket.default_value == nullptr) {
      return false;
    }
    if (STREQ(role, ROLE_LIVE_COVERAGE)) {
      const PaintLayerMaterialCoverage coverage = paint_layer_material_coverage_source(ma, *layer);
      if (coverage.kind != PaintLayerMaterialCoverageKind::LiveConstant) {
        return false;
      }
      static_cast<bNodeSocketValueFloat *>(socket.default_value)->value = coverage.constant;
      if (iface.socket_data != nullptr) {
        static_cast<bNodeSocketValueFloat *>(iface.socket_data)->value = coverage.constant;
      }
      return true;
    }
    const PaintLayerMaterialSource source = paint_layer_material_channel_source(
        ma, *layer, channel);
    if (source.kind != PaintLayerMaterialSourceKind::LiveConstant) {
      return false;
    }
    copy_v4_v4(static_cast<bNodeSocketValueRGBA *>(socket.default_value)->value, source.constant);
    if (iface.socket_data != nullptr) {
      copy_v4_v4(static_cast<bNodeSocketValueRGBA *>(iface.socket_data)->value, source.constant);
    }
    return true;
  }
  if (STREQ(role, ROLE_FILL_ALPHA)) {
    const MaterialPaintLayerChannel *record = paint_layer_channel_find(*layer,
                                                                      eMaterialPaintChannel(channel));
    if (record == nullptr || socket.default_value == nullptr) {
      return false;
    }
    static_cast<bNodeSocketValueFloat *>(socket.default_value)->value = record->value[3];
    if (iface.socket_data != nullptr) {
      static_cast<bNodeSocketValueFloat *>(iface.socket_data)->value = record->value[3];
    }
    return true;
  }
  if (STREQ(role, ROLE_FILL)) {
    const MaterialPaintLayerChannel *record = paint_layer_channel_find(*layer,
                                                                      eMaterialPaintChannel(channel));
    if (record == nullptr || socket.default_value == nullptr) {
      return false;
    }
    copy_v4_v4(static_cast<bNodeSocketValueRGBA *>(socket.default_value)->value, record->value);
    if (iface.socket_data != nullptr) {
      copy_v4_v4(static_cast<bNodeSocketValueRGBA *>(iface.socket_data)->value, record->value);
    }
    return true;
  }
  if (STREQ(role, ROLE_ID_COLOR_ENABLED) || STREQ(role, ROLE_ID_COLOR) ||
      STREQ(role, ROLE_ID_COLOR_TOLERANCE))
  {
    /* One colour of a Color ID item's list, named by its position; a list that shrank under the
     * tree is a hand edit, so the caller rebuilds rather than keeping a stale colour. */
    const int index = prop_int_get(iface.properties, INPUT_ID_COLOR_PROP, -1);
    if (index < 0 || socket.default_value == nullptr) {
      return false;
    }
    const MaterialPaintLayerIdColor *color = nullptr;
    int position = 0;
    for (const MaterialPaintLayerIdColor &entry : layer->id_colors) {
      if (position == index) {
        color = &entry;
        break;
      }
      position++;
    }
    if (color == nullptr) {
      return false;
    }
    if (STREQ(role, ROLE_ID_COLOR_ENABLED)) {
      const float value = (color->flag & MA_PAINT_LAYER_ID_COLOR_ENABLED) != 0 ? 1.0f : 0.0f;
      static_cast<bNodeSocketValueFloat *>(socket.default_value)->value = value;
      if (iface.socket_data != nullptr) {
        static_cast<bNodeSocketValueFloat *>(iface.socket_data)->value = value;
      }
    }
    else if (STREQ(role, ROLE_ID_COLOR_TOLERANCE)) {
      static_cast<bNodeSocketValueFloat *>(socket.default_value)->value = color->tolerance;
      if (iface.socket_data != nullptr) {
        static_cast<bNodeSocketValueFloat *>(iface.socket_data)->value = color->tolerance;
      }
    }
    else {
      float value[4] = {color->color[0], color->color[1], color->color[2], 1.0f};
      copy_v4_v4(static_cast<bNodeSocketValueRGBA *>(socket.default_value)->value, value);
      if (iface.socket_data != nullptr) {
        copy_v4_v4(static_cast<bNodeSocketValueRGBA *>(iface.socket_data)->value, value);
      }
    }
    return true;
  }
  return false;
}

}  // namespace

bool BKE_paint_layers_values_sync(Material &ma)
{
  /* The owned response nodes of the material's own tree follow the description the same way, and
   * they outlive the generated root (a material whose tree was pruned keeps its Bump), so this runs
   * before the root is asked for. */
  paint_layers_response_nodes_sync(ma);
  bNodeTree *root = ma.paint_layers_tree;
  if (root == nullptr) {
    return true;
  }
  /* The value inputs live on the row groups' own interfaces and on their instances in this root.
   * The shader reads the instance sockets, so those are what must agree with the description. */
  bool ok = true;
  const PaintLayerFormMap forms = paint_layers_form_map(ma);
  for (bNode &node : root->nodes) {
    if (!node.is_group() || node.id == nullptr || GS(node.id->name) != ID_NT) {
      continue;
    }
    bNodeTree *group_tree = id_cast<bNodeTree *>(node.id);
    if (group_tree == nullptr) {
      continue;
    }
    bUUID marker = BLI_uuid_nil();
    if (!layer_tree_marker_get(*group_tree, marker)) {
      continue;
    }
    if (BKE_paint_layers_find(ma, marker) == nullptr) {
      continue;
    }
    group_tree->ensure_interface_cache();
    for (bNodeTreeInterfaceSocket *iface : group_tree->interface_inputs()) {
      if (iface->identifier == nullptr) {
        continue;
      }
      bNodeSocket *socket = bke::node_find_socket(
          node, SOCK_IN, UString::from_ptr_noinline(iface->identifier));
      if (socket == nullptr) {
        /* A value input the description owns with no socket on the instance is a hand-edited tree;
         * report it so the caller can fall back to a full regeneration. */
        if (prop_string_get(iface->properties, INPUT_ROLE_PROP) != nullptr) {
          ok = false;
        }
        continue;
      }
      ok = values_sync_socket(ma, forms, *iface, *socket) && ok;
    }
  }
  return ok;
}

namespace {

/** Parse the key of #BLEND_NODE_KEY_PROP into its row marker, channel and mask-item flag. */
bool blend_node_key_parse(const char *key, bUUID &r_marker, int &r_channel, bool &r_mask)
{
  if (key == nullptr || key[0] == '\0' || key[1] != ':') {
    return false;
  }
  if (key[0] == 'M') {
    r_mask = true;
    r_channel = -1;
    return BLI_uuid_parse_string(&r_marker, key + 2);
  }
  if (key[0] != 'B') {
    return false;
  }
  r_mask = false;
  const char *rest = key + 2;
  const char *sep = std::strrchr(rest, ':');
  if (sep == nullptr || sep == rest || sep[1] == '\0') {
    return false;
  }
  const size_t marker_len = size_t(sep - rest);
  if (marker_len >= UUID_STRING_SIZE) {
    return false;
  }
  char marker[UUID_STRING_SIZE];
  std::memcpy(marker, rest, marker_len);
  marker[marker_len] = '\0';
  if (!BLI_uuid_parse_string(&r_marker, marker)) {
    return false;
  }
  r_channel = std::atoi(sep + 1);
  return true;
}

int blend_nodes_count(bNodeTree &group)
{
  int count = 0;
  for (bNode &node : group.nodes) {
    if (prop_string_get(node.system_properties, BLEND_NODE_KEY_PROP) != nullptr) {
      count++;
    }
  }
  return count;
}

/** The curves counterpart of #blend_nodes_count: nodes carrying #CURVES_NODE_KEY_PROP. */
int curves_nodes_count(bNodeTree &group)
{
  int count = 0;
  for (bNode &node : group.nodes) {
    if (prop_string_get(node.system_properties, CURVES_NODE_KEY_PROP) != nullptr) {
      count++;
    }
  }
  return count;
}

}  // namespace

namespace bke::paint_layers {

void paint_layers_blend_nodes_commit(Material &ma)
{
  bNodeTree *root = ma.paint_layers_tree;
  if (root == nullptr) {
    return;
  }
  for (bNode &instance : root->nodes) {
    if (!instance.is_group() || instance.id == nullptr || GS(instance.id->name) != ID_NT) {
      continue;
    }
    bNodeTree *group = id_cast<bNodeTree *>(instance.id);
    if (group == nullptr) {
      continue;
    }
    bUUID marker = BLI_uuid_nil();
    if (!layer_tree_marker_get(*group, marker)) {
      continue;
    }
    if (BKE_paint_layers_find(ma, marker) == nullptr) {
      continue;
    }
    /* A kept group keeps its count: recounting it would hide a node the user deleted from it. Only
     * a group this pass cleared (marked -1) or made fresh gets a new one. */
    if (prop_int_get(group->id.properties, BLEND_NODE_COUNT_PROP, -1) >= 0) {
      continue;
    }
    prop_int_set(group->id.properties, BLEND_NODE_COUNT_PROP, blend_nodes_count(*group));
  }
}

void paint_layers_curves_nodes_commit(Material &ma)
{
  bNodeTree *root = ma.paint_layers_tree;
  if (root == nullptr) {
    return;
  }
  for (bNode &instance : root->nodes) {
    if (!instance.is_group() || instance.id == nullptr || GS(instance.id->name) != ID_NT) {
      continue;
    }
    bNodeTree *group = id_cast<bNodeTree *>(instance.id);
    if (group == nullptr) {
      continue;
    }
    bUUID marker = BLI_uuid_nil();
    if (!layer_tree_marker_get(*group, marker)) {
      continue;
    }
    if (BKE_paint_layers_find(ma, marker) == nullptr) {
      continue;
    }
    /* Same rule as the blend count: a kept group keeps its number, a cleared or fresh one gets
     * recounted, so a node the user deleted stays noticed. */
    if (prop_int_get(group->id.properties, CURVES_NODE_COUNT_PROP, -1) >= 0) {
      continue;
    }
    prop_int_set(group->id.properties, CURVES_NODE_COUNT_PROP, curves_nodes_count(*group));
  }
}

void ramp_node_key_set(bNode &ramp, const MaterialPaintLayer &row, const int channel)
{
  char marker[UUID_STRING_SIZE];
  BLI_uuid_format(marker, row.marker);
  char key[128];
  SNPRINTF(key, "R:%s:%d", marker, channel);
  prop_string_set(ramp.system_properties, RAMP_NODE_KEY_PROP, key);
}

/** Parse the key of #RAMP_NODE_KEY_PROP into its row marker and channel (-1 for a colour ramp). */
bool ramp_node_key_parse(const char *key, bUUID &r_marker, int &r_channel)
{
  if (key == nullptr || key[0] != 'R' || key[1] != ':') {
    return false;
  }
  const char *rest = key + 2;
  const char *sep = std::strrchr(rest, ':');
  if (sep == nullptr || sep == rest || sep[1] == '\0') {
    return false;
  }
  const size_t marker_len = size_t(sep - rest);
  if (marker_len >= UUID_STRING_SIZE) {
    return false;
  }
  char marker[UUID_STRING_SIZE];
  std::memcpy(marker, rest, marker_len);
  marker[marker_len] = '\0';
  if (!BLI_uuid_parse_string(&r_marker, marker)) {
    return false;
  }
  r_channel = std::atoi(sep + 1);
  return true;
}

}  // namespace bke::paint_layers

/* Public entry points: they must live in `blender`, outside the generator's namespace. */
const char *BKE_paint_layers_ramp_node_key(const bNode &node)
{
  using namespace bke::paint_layers;
  return prop_string_get(node.system_properties, RAMP_NODE_KEY_PROP);
}

const ColorBand *BKE_paint_layers_ramp_find(const Material &ma, const char *key)
{
  using namespace bke::paint_layers;
  const bNodeTree *root = ma.paint_layers_tree;
  if (root == nullptr || key == nullptr) {
    return nullptr;
  }
  for (const bNode &instance : root->nodes) {
    if (!instance.is_group() || instance.id == nullptr || GS(instance.id->name) != ID_NT) {
      continue;
    }
    const bNodeTree *group = id_cast<const bNodeTree *>(instance.id);
    if (group == nullptr) {
      continue;
    }
    for (const bNode &node : group->nodes) {
      const char *node_key = prop_string_get(node.system_properties, RAMP_NODE_KEY_PROP);
      if (node_key != nullptr && STREQ(node_key, key) && node.type_legacy == SH_NODE_VALTORGB &&
          node.storage != nullptr)
      {
        return static_cast<const ColorBand *>(node.storage);
      }
    }
  }
  return nullptr;
}

namespace bke::paint_layers {

bool paint_layers_gradient_ramp_sync(Material &ma, Main &bmain)
{
  bNodeTree *root = ma.paint_layers_tree;
  if (root == nullptr) {
    return true;
  }
  bool ok = true;
  bool any_changed = false;
  for (bNode &instance : root->nodes) {
    if (!instance.is_group() || instance.id == nullptr || GS(instance.id->name) != ID_NT) {
      continue;
    }
    bNodeTree *group = id_cast<bNodeTree *>(instance.id);
    if (group == nullptr) {
      continue;
    }
    bUUID group_marker = BLI_uuid_nil();
    if (!layer_tree_marker_get(*group, group_marker)) {
      continue;
    }
    if (BKE_paint_layers_find(ma, group_marker) == nullptr) {
      continue;
    }

    bool group_changed = false;
    for (bNode &node : group->nodes) {
      const char *key = prop_string_get(node.system_properties, RAMP_NODE_KEY_PROP);
      if (key == nullptr) {
        continue;
      }
      bUUID row_marker = BLI_uuid_nil();
      int channel = -1;
      if (!ramp_node_key_parse(key, row_marker, channel)) {
        ok = false;
        continue;
      }
      const MaterialPaintLayer *layer = BKE_paint_layers_find(ma, row_marker);
      if (layer == nullptr) {
        ok = false;
        continue;
      }
      const ColorBand *wanted = nullptr;
      if (channel < 0) {
        /* The band the builder copied into this node: a Gradient's own, the row's Ramp parameter for
         * any other kind (#PaintLayersTreeBuilder::generator_ramp_ensure decides the same way). A
         * row that is not a generator at all (a Color Ramp filter) reports the Gradient kind, so the
         * kind only counts for a generator. */
        if (paint_layer_kind_has_flag(*layer, PAINT_LAYER_KIND_GENERATES) &&
            paint_layer_generator_kind_of(*layer) == MA_PAINT_LAYER_GENERATOR_GRADIENT)
        {
          if (layer->gradient != nullptr) {
            wanted = &layer->gradient->ramp;
          }
        }
        else {
          wanted = BKE_paint_layers_ramp_get(*layer);
        }
      }
      else {
        const MaterialPaintLayerChannel *record = paint_layer_channel_find(*layer, channel);
        if (record != nullptr && record->gradient_ramp != nullptr) {
          wanted = record->gradient_ramp;
        }
      }
      if (wanted == nullptr || node.type_legacy != SH_NODE_VALTORGB || node.storage == nullptr) {
        ok = false;
        continue;
      }
      ColorBand *storage = static_cast<ColorBand *>(node.storage);
      if (BKE_paint_layers_gradient_ramp_shape_hash(*storage) !=
          BKE_paint_layers_gradient_ramp_shape_hash(*wanted))
      {
        /* A different shader function, not a data edit: only a rebuild makes this node. */
        ok = false;
        continue;
      }
      if (BKE_paint_layers_gradient_ramp_hash(*storage) ==
          BKE_paint_layers_gradient_ramp_hash(*wanted))
      {
        continue;
      }
      /* The stop positions and colors are uniforms or the band texture: write them into the node
       * and let the GPU material re-extract. The shader source does not move. */
      *storage = *wanted;
      BKE_ntree_update_tag_node_property(group, &node);
      group_changed = true;
    }
    if (group_changed) {
      BKE_ntree_update_after_single_tree_change(bmain, *group);
      DEG_id_tag_update(&group->id, ID_RECALC_SYNC_TO_EVAL);
      any_changed = true;
    }
  }
  if (any_changed) {
    DEG_id_tag_update(&ma.id, ID_RECALC_SHADING | ID_RECALC_SYNC_TO_EVAL);
  }
  return ok;
}

bool paint_layers_maps_sync(Material &ma, Main &bmain)
{
  bNodeTree *root = ma.paint_layers_tree;
  if (root == nullptr) {
    return true;
  }
  bool ok = true;
  bool any_changed = false;
  for (bNode &instance : root->nodes) {
    if (!instance.is_group() || instance.id == nullptr || GS(instance.id->name) != ID_NT) {
      continue;
    }
    bNodeTree *group = id_cast<bNodeTree *>(instance.id);
    if (group == nullptr) {
      continue;
    }
    bUUID group_marker = BLI_uuid_nil();
    if (!layer_tree_marker_get(*group, group_marker)) {
      continue;
    }
    if (BKE_paint_layers_find(ma, group_marker) == nullptr) {
      continue;
    }

    bool group_changed = false;
    for (bNode &node : group->nodes) {
      const char *key = prop_string_get(node.system_properties, MAP_NODE_KEY_PROP);
      if (key == nullptr) {
        continue;
      }
      bUUID marker = BLI_uuid_nil();
      int channel = -1;
      bool mask = false;
      if (!blend_node_key_parse(key, marker, channel, mask) || mask || channel < 0 ||
          channel >= PAINT_MATERIAL_CHANNEL_NUM)
      {
        ok = false;
        continue;
      }
      const MaterialPaintLayer *layer = BKE_paint_layers_find(ma, marker);
      if (layer == nullptr) {
        ok = false;
        continue;
      }
      const MaterialPaintLayerChannel *record = paint_layer_channel_find(*layer, channel);
      Image *wanted = (record != nullptr) ? record->image : nullptr;
      if (wanted == nullptr &&
          paint_layer_kind_has_flag(*layer, PAINT_LAYER_KIND_READS_SOURCE) &&
          BKE_paint_layers_material_row_reads_render(*layer))
      {
        /* A canvas Material row (a row, a correction, a mask item) shows the canvas map its bake
         * holds; the role decides which channel that map is rendered into. A narrowed Live row
         * reads the same rendered result, so its image nodes follow it too. */
        wanted = paint_layer_material_canvas_image(ma, *layer, channel);
      }
      if (wanted == nullptr && layer->role == MA_PAINT_LAYER_ROLE_MASK_ITEM) {
        /* A mask effect item shows the grey its bake holds and owns no map of its own. */
        wanted = paint_layer_mask_effect_bake_map(ma, *layer);
      }
      if (wanted == nullptr && layer->role == MA_PAINT_LAYER_ROLE_EFFECT) {
        /* An effect that owns its result shows the map its bake holds in this channel. */
        wanted = paint_layer_owned_effect_bake_map(ma, *layer, channel);
      }
      if (wanted == nullptr) {
        /* The map was removed: that is a different node, and the topology hash should have rebuilt
         * the group instead of leaving this sync to fail. */
        ok = false;
        continue;
      }
      if (node.id == &wanted->id) {
        continue;
      }
      if (node.id != nullptr) {
        id_us_min(node.id);
      }
      node.id = &wanted->id;
      id_us_plus(node.id);
      BKE_ntree_update_tag_node_property(group, &node);
      group_changed = true;
    }
    if (group_changed) {
      BKE_ntree_update_after_single_tree_change(bmain, *group);
      DEG_id_tag_update(&group->id, ID_RECALC_SYNC_TO_EVAL);
      any_changed = true;
    }
  }
  if (any_changed) {
    /* The maps are IDs the depsgraph tracks: a swap replaces one relation with another. */
    DEG_relations_tag_update(&bmain);
    DEG_id_tag_update(&ma.id, ID_RECALC_SHADING | ID_RECALC_SYNC_TO_EVAL);
  }
  return ok;
}

bool paint_layers_blend_sync(Material &ma, Main &bmain)
{
  bNodeTree *root = ma.paint_layers_tree;
  if (root == nullptr) {
    return true;
  }
  bool ok = true;
  Vector<bNodeTree *> changed_groups;
  for (bNode &instance : root->nodes) {
    if (!instance.is_group() || instance.id == nullptr || GS(instance.id->name) != ID_NT) {
      continue;
    }
    bNodeTree *group = id_cast<bNodeTree *>(instance.id);
    if (group == nullptr) {
      continue;
    }
    bUUID group_marker = BLI_uuid_nil();
    if (!layer_tree_marker_get(*group, group_marker)) {
      continue;
    }
    if (BKE_paint_layers_find(ma, group_marker) == nullptr) {
      continue;
    }
    /* A tree without the count was built before the nodes were keyed (or by a hand edit that
     * removed the property): it cannot be trusted to carry every blend, so the caller rebuilds. */
    const int expected = prop_int_get(group->id.properties, BLEND_NODE_COUNT_PROP, -1);
    if (expected < 0) {
      /* Drop the stored shape too, so the rebuild below cannot keep this group as it is. */
      tree_hash_clear(*group);
      ok = false;
      continue;
    }
    int found = 0;
    bool group_ok = true;
    bool group_changed = false;
    for (bNode &node : group->nodes) {
      const char *key = prop_string_get(node.system_properties, BLEND_NODE_KEY_PROP);
      if (key == nullptr) {
        continue;
      }
      found++;
      bUUID marker = BLI_uuid_nil();
      int channel = -1;
      bool mask = false;
      if (!blend_node_key_parse(key, marker, channel, mask)) {
        group_ok = false;
        continue;
      }
      MaterialPaintLayer *row = BKE_paint_layers_find(ma, marker);
      if (row == nullptr) {
        group_ok = false;
        continue;
      }
      if (!mask && (channel < 0 || channel >= PAINT_MATERIAL_CHANNEL_NUM)) {
        group_ok = false;
        continue;
      }
      const int blend = mask ? row->blend :
                               BKE_paint_layers_channel_blend_effective(*row, channel);
      const int ramp = BKE_paint_layers_blend_to_ramp(eMaterialPaintLayerBlend(blend));
      if (node.type_legacy == SH_NODE_MIX && node.storage != nullptr &&
          paint_blend_code_is_extended(ramp))
      {
        /* A keyed Mix node cannot hold one of the modes past its range: the tree has to be rebuilt
         * with the shared group, which is the only shape that carries them. */
        group_ok = false;
        continue;
      }
      if (node.type_legacy == SH_NODE_MIX && node.storage != nullptr) {
        NodeShaderMix *storage = static_cast<NodeShaderMix *>(node.storage);
        if (storage->blend_type != ramp) {
          storage->blend_type = ramp;
          BKE_ntree_update_tag_node_property(group, &node);
          group_changed = true;
        }
      }
      else if (BKE_paint_material_is_blend_group(node)) {
        /* The dynamic group carries the mode as an integer input: the whole blend is built once
         * inside the group, so writing this value recompiles no shader. A missing or mistyped
         * socket means this is not the group the generator makes, and the tree is rebuilt. */
        bNodeSocket *mode_socket = bke::paint_layers::paint_layers_blend_group_socket(
            node, "Mode", BLEND_GROUP_ID_MODE);
        if (mode_socket == nullptr || mode_socket->type != SOCK_INT ||
            mode_socket->default_value == nullptr || ramp < MA_RAMP_BLEND ||
            ramp > MA_PAINT_BLEND_DARKER_COLOR || ramp == int(CompositeBlend::NormalCombine))
        {
          group_ok = false;
          continue;
        }
        auto &mode_value = *static_cast<bNodeSocketValueInt *>(mode_socket->default_value);
        if (mode_value.value != ramp) {
          mode_value.value = ramp;
          BKE_ntree_update_tag_node_property(group, &node);
          group_changed = true;
        }
      }
      else {
        /* A keyed node of any other type is a hand edit or a tree from an older layout: neither
         * can be trusted to carry the description's blend. */
        group_ok = false;
        continue;
      }
    }
    if (!group_ok || found != expected) {
      /* The group carries an incomplete or foreign set of blend nodes: drop its stored shape so
       * the rebuild that follows clears and builds it again, rather than keeping it by its hash. */
      tree_hash_clear(*group);
      ok = false;
    }
    if (group_changed) {
      changed_groups.append(group);
    }
  }
  /* The updates run after the walk: a tree update can touch the instances the loop is reading. */
  for (bNodeTree *group : changed_groups) {
    BKE_ntree_update_after_single_tree_change(bmain, *group);
    DEG_id_tag_update(&group->id, ID_RECALC_SYNC_TO_EVAL);
  }
  if (!changed_groups.is_empty()) {
    BKE_paint_layers_values_tag_trees(ma);
  }
  return ok;
}

bool paint_layers_curves_sync(Material &ma, Main &bmain)
{
  bNodeTree *root = ma.paint_layers_tree;
  if (root == nullptr) {
    return true;
  }
  bool ok = true;
  Vector<bNodeTree *> changed_groups;
  for (bNode &instance : root->nodes) {
    if (!instance.is_group() || instance.id == nullptr || GS(instance.id->name) != ID_NT) {
      continue;
    }
    bNodeTree *group = id_cast<bNodeTree *>(instance.id);
    if (group == nullptr) {
      continue;
    }
    bUUID group_marker = BLI_uuid_nil();
    if (!layer_tree_marker_get(*group, group_marker)) {
      continue;
    }
    if (BKE_paint_layers_find(ma, group_marker) == nullptr) {
      continue;
    }
    /* A tree without the count was built before the curves nodes were keyed (or by a hand edit
     * that removed the property): it cannot be trusted to carry every curves node, so the caller
     * rebuilds. */
    const int expected = prop_int_get(group->id.properties, CURVES_NODE_COUNT_PROP, -1);
    if (expected < 0) {
      /* Drop the stored shape too, so the rebuild below cannot keep this group as it is. */
      tree_hash_clear(*group);
      ok = false;
      continue;
    }
    int found = 0;
    bool group_ok = true;
    bool group_changed = false;
    for (bNode &node : group->nodes) {
      const char *key = prop_string_get(node.system_properties, CURVES_NODE_KEY_PROP);
      if (key == nullptr) {
        continue;
      }
      found++;
      bUUID marker = BLI_uuid_nil();
      if (!BLI_uuid_parse_string(&marker, key)) {
        group_ok = false;
        continue;
      }
      MaterialPaintLayer *row = BKE_paint_layers_find(ma, marker);
      if (row == nullptr) {
        group_ok = false;
        continue;
      }
      const CurveMapping *row_mapping = BKE_paint_layers_curves_get(*row);
      if (node.type_legacy != SH_NODE_CURVE_RGB || node.storage == nullptr ||
          row_mapping == nullptr)
      {
        /* A keyed node of any other type, a storage-less one, or a row whose curves payload is
         * gone: none can be trusted to carry the description's curves. */
        group_ok = false;
        continue;
      }
      auto *node_mapping = static_cast<CurveMapping *>(node.storage);
      /* The hash covers exactly what an evaluation reads (points, slopes, levels, tone), so equal
       * hashes are an equal shape and the node is left alone; a mismatch re-copies the row's
       * mapping into the storage, deep, tables included — the same copy the build made. */
      if (paint_layer_curves_hash(*node_mapping) != paint_layer_curves_hash(*row_mapping)) {
        BKE_curvemapping_free_data(node_mapping);
        BKE_curvemapping_copy_data(node_mapping, row_mapping);
        BKE_ntree_update_tag_node_property(group, &node);
        group_changed = true;
      }
    }
    if (!group_ok || found != expected) {
      /* The group carries an incomplete or foreign set of curves nodes: drop its stored shape so
       * the rebuild that follows clears and builds it again, rather than keeping it by its hash. */
      tree_hash_clear(*group);
      ok = false;
    }
    if (group_changed) {
      changed_groups.append(group);
    }
  }
  /* The updates run after the walk: a tree update can touch the instances the loop is reading. */
  for (bNodeTree *group : changed_groups) {
    BKE_ntree_update_after_single_tree_change(bmain, *group);
    DEG_id_tag_update(&group->id, ID_RECALC_SYNC_TO_EVAL);
  }
  if (!changed_groups.is_empty()) {
    BKE_paint_layers_values_tag_trees(ma);
  }
  return ok;
}

}  // namespace bke::paint_layers

void BKE_paint_layers_values_tag_trees(Material &ma)
{
  bNodeTree *root = ma.paint_layers_tree;
  if (root == nullptr) {
    return;
  }
  /* Every row's group is a data-block of its own, and so is the root holding their instances: the
   * evaluated copy the shader reads is only refreshed when that tree is tagged, tagging the
   * material alone leaves it on the old value. Kept apart from #BKE_paint_layers_values_sync,
   * which the evaluation itself calls on an evaluated copy and must therefore tag nothing. */
  for (bNode &node : root->nodes) {
    if (node.is_group() && node.id != nullptr && GS(node.id->name) == ID_NT) {
      DEG_id_tag_update(node.id, ID_RECALC_SYNC_TO_EVAL);
    }
  }
  DEG_id_tag_update(&root->id, ID_RECALC_SYNC_TO_EVAL);
}

/* -------------------------------------------------------------------- */
/** \name Normal & Height response
 * \{ */

bool BKE_paint_layers_has_bump(const Material &ma)
{
  return response_node_find(ma, RESPONSE_NODE_BUMP) != nullptr;
}

const bNode *BKE_paint_layers_bump_owned_find(const Material &ma)
{
  return response_node_find(ma, RESPONSE_NODE_BUMP);
}

bool BKE_paint_layers_has_normal_map(const Material &ma)
{
  return response_node_find(ma, RESPONSE_NODE_NORMAL_MAP) != nullptr;
}

float BKE_paint_layers_bump_strength(const Material &ma)
{
  return response_field(ma, PAINT_LAYERS_RESPONSE_BUMP_STRENGTH);
}

float BKE_paint_layers_bump_distance(const Material &ma)
{
  return response_field(ma, PAINT_LAYERS_RESPONSE_BUMP_DISTANCE);
}

float BKE_paint_layers_normal_strength(const Material &ma)
{
  return response_field(ma, PAINT_LAYERS_RESPONSE_NORMAL_STRENGTH);
}

/**
 * Store \a new_value as the response value \a value names, clamped to its range, and pass it on
 * to the owned nodes.
 *
 * The value is stored whether or not the tree already carries the node: a material whose stack has
 * not been generated yet keeps the value for the sync to write once the node exists. Adopting a
 * node here instead would let a slider claim a Bump that is the user's own.
 */
static bool paint_layers_response_value_set(Material &ma,
                                            const ePaintLayersResponseValue value,
                                            const float new_value)
{
  if (!BKE_paint_layers_is_layered(ma)) {
    return false;
  }
  /* The response values belong to the frozen snapshot while Frozen; the setters are stack edits. */
  if (!BKE_paint_layers_edit_guard(ma, nullptr)) {
    return false;
  }
  const PaintLayersResponseValueInfo *info = paint_layers_response_info(value);
  if (info == nullptr) {
    return false;
  }
  response_field_delta(ma, value) = clamp_f(new_value, 0.0f, info->maximum) - 1.0f;
  paint_layers_response_nodes_sync(ma);
  DEG_id_tag_update(&ma.id, ID_RECALC_SHADING | ID_RECALC_SYNC_TO_EVAL);
  return true;
}

bool BKE_paint_layers_bump_strength_set(Material &ma, const float strength)
{
  return paint_layers_response_value_set(ma, PAINT_LAYERS_RESPONSE_BUMP_STRENGTH, strength);
}

bool BKE_paint_layers_bump_distance_set(Material &ma, const float distance)
{
  return paint_layers_response_value_set(ma, PAINT_LAYERS_RESPONSE_BUMP_DISTANCE, distance);
}

bool BKE_paint_layers_normal_strength_set(Material &ma, const float strength)
{
  return paint_layers_response_value_set(ma, PAINT_LAYERS_RESPONSE_NORMAL_STRENGTH, strength);
}

uint64_t BKE_material_paint_layers_topology_generation(const Material &ma)
{
  bNodeTree *root = ma.paint_layers_tree;
  if (root == nullptr) {
    return 0;
  }
  /* The stored root hash is rewritten by every full rebuild and left alone by a value sync, which
   * makes it exactly the "which tree do these socket names belong to" token. */
  uint64_t stored = 0;
  return tree_root_hash_get(*root, stored) ? stored : 0;
}

/** \} */

}  // namespace blender
