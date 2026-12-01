/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "testing/testing.h"

#include "MEM_guardedalloc.h"

#include "BKE_appdir.hh"
#include "BKE_attribute.h"
#include "BKE_attribute.hh"
#include "BKE_blender.hh"
#include "BKE_brush.hh"
#include "BKE_global.hh"
#include "BKE_brush_material_correction.hh"
#include "BKE_colortools.hh"
#include "BKE_gtest_base.hh"
#include "BKE_idtype.hh"
#include "BKE_image.hh"
#include "BKE_lib_id.hh"
#include "BKE_main.hh"
#include "BKE_material.hh"
#include "BKE_mesh.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_object.hh"
#include "BKE_paint.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_composite.hh"
#include "BKE_paint_layers_generate.hh"
#include "BKE_paint_layers_target.hh"
#include "BKE_paint_material_composite.hh"
#include "BKE_paint_material_sync.hh"
#include "BKE_paint_types.hh"
#include "BKE_scene.hh"
#include "BKE_texture.h"

#include "RNA_access.hh"
#include "RNA_prototypes.hh"

#include "BLI_fileops.h"
#include "BLI_index_range.hh"
#include "BLI_listbase.h"
#include "BLI_math_constants.h"
#include "BLI_math_vector.h"
#include "BLI_path_utils.hh"
#include "BLI_rect.h"
#include "BLI_string.h"
#include "BLI_uuid.h"

#include "BLO_readfile.hh"
#include "BLO_writefile.hh"

#include "DNA_brush_enums.h"
#include "DNA_brush_types.h"
#include "DNA_image_types.h"
#include "DNA_material_types.h"
#include "DNA_mesh_types.h"
#include "DNA_node_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"
#include "DNA_texture_types.h"

/* For #IMB_BlendMode, which #BKE_paint_material_channel_blend_mode returns as a `short`. */
#include "IMB_colormanagement.hh"
#include "IMB_imbuf.hh"
#include "IMB_imbuf_types.hh"

namespace blender {

static int paint_material_channel_test_default_visibility()
{
  return (1 << PAINT_MATERIAL_CHANNEL_BASE_COLOR) | (1 << PAINT_MATERIAL_CHANNEL_METALLIC) |
         (1 << PAINT_MATERIAL_CHANNEL_ROUGHNESS) | (1 << PAINT_MATERIAL_CHANNEL_SPECULAR) |
         (1 << PAINT_MATERIAL_CHANNEL_NORMAL) | (1 << PAINT_MATERIAL_CHANNEL_HEIGHT) |
         (1 << PAINT_MATERIAL_CHANNEL_ALPHA) | (1 << PAINT_MATERIAL_CHANNEL_AO) |
         (1 << PAINT_MATERIAL_CHANNEL_EMISSION);
}

class PaintMaterialChannelTest : public bke::BlenderGTestBase {
 public:
  Main *bmain = nullptr;

  void SetUp() override
  {
    bmain = BKE_main_new();
    BKE_blender_globals_main_replace(bmain);
    BKE_tempdir_init(nullptr);
  }

  void TearDown() override
  {
    G_MAIN = nullptr;
    BKE_main_free(bmain);
    BKE_tempdir_session_purge();
  }

  Object *add_mesh_object(const char *name)
  {
    Object *ob = BKE_object_add_only_object(bmain, OB_MESH, name);
    Mesh *mesh = BKE_mesh_add(bmain, name);
    ob->data = id_cast<ID *>(mesh);
    return ob;
  }

  Material *add_material_with_principled(Object &ob, const char *name)
  {
    Material *ma = BKE_material_add(bmain, name);
    bNodeTree &ntree = *ma->nodetree;

    bNode *principled = bke::node_add_static_node(nullptr, ntree, SH_NODE_BSDF_PRINCIPLED);
    bNode *output = bke::node_add_static_node(nullptr, ntree, SH_NODE_OUTPUT_MATERIAL);
    bke::node_add_link(ntree,
                       *principled,
                       *bke::node_find_socket(*principled, SOCK_OUT, "BSDF"_ustr),
                       *output,
                       *bke::node_find_socket(*output, SOCK_IN, "Surface"_ustr));

    BKE_object_material_assign(bmain, &ob, ma, 1, BKE_MAT_ASSIGN_OBJECT);
    ob.actcol = 1;
    return ma;
  }

  Image *add_image(const char *name)
  {
    return static_cast<Image *>(BKE_id_new(bmain, ID_IM, name));
  }

  /** An enabled "Correction Image" on \a channel, with the DNA defaults otherwise untouched. */
  BrushMaterialPaintCorrection &ensure_correction(BrushMaterialPaint &paint,
                                                  const eMaterialPaintChannel channel)
  {
    BrushMaterialPaintCorrection *correction =
        BKE_brush_material_paint_correction_ensure(paint.channels[channel]);
    correction->flag |= BRUSH_MATERIAL_PAINT_CORRECTION_ENABLED;
    return *correction;
  }

  bNode *add_image_texture(bNodeTree &ntree, Image &image)
  {
    bNode *tex = bke::node_add_static_node(nullptr, ntree, SH_NODE_TEX_IMAGE);
    tex->id = &image.id;
    return tex;
  }

  void link_image_to_socket(Material &ma, Image &image, const char *socket)
  {
    bNodeTree &ntree = *ma.nodetree;
    bNode *principled = nullptr;
    for (bNode &node : ntree.nodes) {
      if (node.type_legacy == SH_NODE_BSDF_PRINCIPLED) {
        principled = &node;
        break;
      }
    }
    BLI_assert(principled != nullptr);
    bNode *tex = add_image_texture(ntree, image);
    bke::node_add_link(ntree,
                       *tex,
                       *bke::node_find_socket(*tex, SOCK_OUT, "Color"_ustr),
                       *principled,
                       *bke::node_find_socket(*principled, SOCK_IN, UString(socket)));
  }
};

TEST(paint_material_channel, default_value_metallic_is_zero)
{
  EXPECT_FLOAT_EQ(BKE_paint_material_channel_default_value(PAINT_MATERIAL_CHANNEL_METALLIC), 0.0f);
}

TEST(paint_material_channel, default_value_roughness_is_half)
{
  EXPECT_FLOAT_EQ(BKE_paint_material_channel_default_value(PAINT_MATERIAL_CHANNEL_ROUGHNESS),
                  0.5f);
}

TEST(paint_material_channel, default_value_specular_is_half)
{
  EXPECT_FLOAT_EQ(BKE_paint_material_channel_default_value(PAINT_MATERIAL_CHANNEL_SPECULAR), 0.5f);
}

TEST(paint_material_channel, default_value_normal_is_flat_z)
{
  EXPECT_FLOAT_EQ(BKE_paint_material_channel_default_value(PAINT_MATERIAL_CHANNEL_NORMAL), 1.0f);
}

TEST(paint_material_channel, every_channel_publishes_coverage)
{
  for (const int channel : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
    EXPECT_TRUE(BKE_paint_material_channel_tracks_coverage(eMaterialPaintChannel(channel)))
        << "channel " << channel;
  }
  EXPECT_FALSE(BKE_paint_material_channel_tracks_coverage(eMaterialPaintChannel(-1)));
  EXPECT_FALSE(BKE_paint_material_channel_tracks_coverage(
      eMaterialPaintChannel(PAINT_MATERIAL_CHANNEL_NUM)));
}

TEST(pbr_normal, pack_flat_tangent_byte)
{
  const float n[3] = {0.0f, 0.0f, 1.0f};
  float packed[3];
  BKE_pbr_normal_pack(n, false, packed);
  EXPECT_NEAR(packed[0], 0.5f, 1e-6f);
  EXPECT_NEAR(packed[1], 0.5f, 1e-6f);
  EXPECT_NEAR(packed[2], 1.0f, 1e-6f);
}

TEST(pbr_normal, blend_mix_renormalizes)
{
  const float current_packed[3] = {0.5f, 0.5f, 1.0f}; /* Flat tangent, byte-packed. */
  const float target[3] = {1.0f, 0.0f, 0.0f};
  float result[3];
  BKE_pbr_normal_blend_mix(current_packed, target, 0.5f, false, result);
  float unpacked[3] = {result[0] * 2.0f - 1.0f, result[1] * 2.0f - 1.0f, result[2] * 2.0f - 1.0f};
  EXPECT_NEAR(len_v3(unpacked), 1.0f, 1e-5f);
}

TEST_F(PaintMaterialChannelTest, channel_helpers)
{
  PaintModeSettings mode_settings{};
  const int visible_channels = paint_material_channel_test_default_visibility();
  BrushMaterialPaint brush_paint{};
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_METALLIC].use = 1;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].use = 0;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_SPECULAR].use = 1;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_CUSTOM].use = 1;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_METALLIC].value[0] = 0.25f;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].value[0] = 0.5f;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_SPECULAR].value[0] = 0.75f;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_CUSTOM].value[0] = 0.1f;
  mode_settings.channel_custom_range[0] = 0.0f;
  mode_settings.channel_custom_range[1] = 1.0f;
  BLI_strncpy(mode_settings.channel_layer_bindings[PAINT_MATERIAL_CHANNEL_CUSTOM].attribute_name,
              "my_attr",
              sizeof(mode_settings.channel_layer_bindings[PAINT_MATERIAL_CHANNEL_CUSTOM]
                         .attribute_name));

  EXPECT_TRUE(BKE_paint_material_channel_is_enabled(
      brush_paint, mode_settings, visible_channels, PAINT_MATERIAL_CHANNEL_METALLIC));
  EXPECT_FALSE(BKE_paint_material_channel_is_enabled(
      brush_paint, mode_settings, visible_channels, PAINT_MATERIAL_CHANNEL_ROUGHNESS));
  EXPECT_TRUE(BKE_paint_material_channel_is_enabled(
      brush_paint, mode_settings, visible_channels, PAINT_MATERIAL_CHANNEL_SPECULAR));
  EXPECT_TRUE(BKE_paint_material_channel_is_enabled(
      brush_paint, mode_settings, visible_channels, PAINT_MATERIAL_CHANNEL_CUSTOM));

  EXPECT_FLOAT_EQ(BKE_paint_material_channel_value(
                      brush_paint, mode_settings, PAINT_MATERIAL_CHANNEL_METALLIC),
                  0.25f);
  EXPECT_FLOAT_EQ(BKE_paint_material_channel_value(
                      brush_paint, mode_settings, PAINT_MATERIAL_CHANNEL_SPECULAR),
                  0.75f);
  EXPECT_FLOAT_EQ(
      BKE_paint_material_channel_value(brush_paint, mode_settings, PAINT_MATERIAL_CHANNEL_CUSTOM),
      0.1f);

  EXPECT_EQ(
      BKE_paint_material_channel_attribute_name(mode_settings, PAINT_MATERIAL_CHANNEL_METALLIC),
      "material_metallic");
  EXPECT_EQ(
      BKE_paint_material_channel_attribute_name(mode_settings, PAINT_MATERIAL_CHANNEL_ROUGHNESS),
      "material_roughness");
  EXPECT_EQ(
      BKE_paint_material_channel_attribute_name(mode_settings, PAINT_MATERIAL_CHANNEL_SPECULAR),
      "material_specular");
  EXPECT_EQ(
      BKE_paint_material_channel_attribute_name(mode_settings, PAINT_MATERIAL_CHANNEL_CUSTOM),
      "my_attr");

  mode_settings.channel_layer_bindings[PAINT_MATERIAL_CHANNEL_CUSTOM].attribute_name[0] = '\0';
  EXPECT_FALSE(BKE_paint_material_channel_is_enabled(
      brush_paint, mode_settings, visible_channels, PAINT_MATERIAL_CHANNEL_CUSTOM));
}

TEST_F(PaintMaterialChannelTest, channel_layer_binding_overrides_fixed_attribute_name)
{
  PaintModeSettings mode_settings{};

  /* No override set: falls back to the fixed name, exactly like today. */
  EXPECT_EQ(
      BKE_paint_material_channel_attribute_name(mode_settings, PAINT_MATERIAL_CHANNEL_METALLIC),
      "material_metallic");

  BLI_strncpy(mode_settings.channel_layer_bindings[PAINT_MATERIAL_CHANNEL_METALLIC].attribute_name,
              "PBR_Metallic_Layer2",
              sizeof(mode_settings.channel_layer_bindings[PAINT_MATERIAL_CHANNEL_METALLIC]
                         .attribute_name));

  EXPECT_EQ(
      BKE_paint_material_channel_attribute_name(mode_settings, PAINT_MATERIAL_CHANNEL_METALLIC),
      "PBR_Metallic_Layer2");

  /* A different channel's override must not leak into this one. */
  EXPECT_EQ(
      BKE_paint_material_channel_attribute_name(mode_settings, PAINT_MATERIAL_CHANNEL_ROUGHNESS),
      "material_roughness");

  /* Clearing the override restores the fixed-name fallback. */
  mode_settings.channel_layer_bindings[PAINT_MATERIAL_CHANNEL_METALLIC].attribute_name[0] = '\0';
  EXPECT_EQ(
      BKE_paint_material_channel_attribute_name(mode_settings, PAINT_MATERIAL_CHANNEL_METALLIC),
      "material_metallic");
}

TEST_F(PaintMaterialChannelTest, channel_layer_binding_is_the_custom_attribute_name)
{
  PaintModeSettings mode_settings{};

  /* Custom has no fixed name of its own, so its slot in the shared array *is* the attribute
   * name, not an override on top of a fallback: unconfigured must resolve to empty. */
  EXPECT_EQ(
      BKE_paint_material_channel_attribute_name(mode_settings, PAINT_MATERIAL_CHANNEL_CUSTOM),
      "");

  BLI_strncpy(mode_settings.channel_layer_bindings[PAINT_MATERIAL_CHANNEL_CUSTOM].attribute_name,
              "my_attr",
              sizeof(mode_settings.channel_layer_bindings[PAINT_MATERIAL_CHANNEL_CUSTOM]
                         .attribute_name));

  EXPECT_EQ(
      BKE_paint_material_channel_attribute_name(mode_settings, PAINT_MATERIAL_CHANNEL_CUSTOM),
      "my_attr");

  /* Custom's slot must not leak into (or be affected by) a fixed channel's. */
  EXPECT_EQ(
      BKE_paint_material_channel_attribute_name(mode_settings, PAINT_MATERIAL_CHANNEL_METALLIC),
      "material_metallic");
}

TEST_F(PaintMaterialChannelTest, channel_blend_mode_only_base_color_is_blendable)
{
  BrushMaterialPaint brush_paint{};
  /* Every channel stores a non-Mix mode, so a channel that reports Mix genuinely ignored it
   * rather than merely reading back a default. */
  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    brush_paint.channels[info.channel].blend = IMB_BLEND_MUL;
  }

  /* Base Color and Emission are color channels, so blend modes apply to them. */
  EXPECT_EQ(
      BKE_paint_material_channel_blend_mode(brush_paint, PAINT_MATERIAL_CHANNEL_BASE_COLOR, false),
      IMB_BLEND_MUL);
  EXPECT_EQ(
      BKE_paint_material_channel_blend_mode(brush_paint, PAINT_MATERIAL_CHANNEL_EMISSION, false),
      IMB_BLEND_MUL);

  /* The scalar channels are data: blending them as if they were light is meaningless, so they
   * always interpolate with Mix no matter what is stored. */
  for (const eMaterialPaintChannel channel : {PAINT_MATERIAL_CHANNEL_METALLIC,
                                              PAINT_MATERIAL_CHANNEL_ROUGHNESS,
                                              PAINT_MATERIAL_CHANNEL_SPECULAR,
                                              PAINT_MATERIAL_CHANNEL_CUSTOM,
                                              PAINT_MATERIAL_CHANNEL_HEIGHT})
  {
    EXPECT_EQ(BKE_paint_material_channel_blend_mode(brush_paint, channel, false), IMB_BLEND_MIX)
        << "scalar channel " << BKE_paint_material_channel_info(channel).ui_name
        << " must always blend with Mix";
  }
}

TEST_F(PaintMaterialChannelTest, channel_blend_mode_normal_and_invert_are_forced)
{
  BrushMaterialPaint brush_paint{};
  /* A stored mode that must be ignored, to prove the override is not just reading a default. */
  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    brush_paint.channels[info.channel].blend = IMB_BLEND_MUL;
  }

  /* Normal must renormalize, so it always uses the dedicated mode -- including while erasing,
   * where blending toward the flat tangent still has to produce a unit vector. */
  EXPECT_EQ(
      BKE_paint_material_channel_blend_mode(brush_paint, PAINT_MATERIAL_CHANNEL_NORMAL, false),
      IMB_BLEND_NORMAL_MIX);
  EXPECT_EQ(
      BKE_paint_material_channel_blend_mode(brush_paint, PAINT_MATERIAL_CHANNEL_NORMAL, true),
      IMB_BLEND_NORMAL_MIX);

  /* Erasing interpolates toward the channel default, which only plain Mix expresses. This is the
   * one case where Base Color drops its stored mode too. */
  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    if (info.channel == PAINT_MATERIAL_CHANNEL_NORMAL) {
      continue;
    }
    EXPECT_EQ(BKE_paint_material_channel_blend_mode(brush_paint, info.channel, true),
              IMB_BLEND_MIX)
        << "channel " << info.ui_name << " should erase with Mix";
  }
}

TEST_F(PaintMaterialChannelTest, channel_table_is_indexable)
{
  const Span<MaterialPaintChannelInfo> channels = BKE_paint_material_channels();
  EXPECT_EQ(channels.size(), PAINT_MATERIAL_CHANNEL_NUM);
  for (const int i : channels.index_range()) {
    /* Call sites index the table by channel, so the rows must stay in enum order. */
    EXPECT_EQ(int(channels[i].channel), i);
    EXPECT_EQ(&BKE_paint_material_channel_info(channels[i].channel), &channels[i]);
  }

  /* Base Color and Emission are color channels; only the vertex-only channel lacks a socket. */
  EXPECT_TRUE(BKE_paint_material_channel_info(PAINT_MATERIAL_CHANNEL_BASE_COLOR).is_color);
  EXPECT_TRUE(BKE_paint_material_channel_info(PAINT_MATERIAL_CHANNEL_EMISSION).is_color);
  EXPECT_STREQ(BKE_paint_material_channel_info(PAINT_MATERIAL_CHANNEL_NORMAL).ui_name, "Normal");
  EXPECT_STREQ(BKE_paint_material_channel_info(PAINT_MATERIAL_CHANNEL_NORMAL).attribute_name,
               "material_paint_normal");
  EXPECT_STREQ(BKE_paint_material_channel_info(PAINT_MATERIAL_CHANNEL_NORMAL).socket_name,
               "Normal");
  EXPECT_EQ(BKE_paint_material_channel_info(PAINT_MATERIAL_CHANNEL_CUSTOM).socket_name, nullptr);
  EXPECT_EQ(BKE_paint_material_channel_info(PAINT_MATERIAL_CHANNEL_CUSTOM).attribute_name,
            nullptr);
}

TEST_F(PaintMaterialChannelTest, channel_from_attribute_name)
{
  EXPECT_EQ(BKE_paint_material_channel_from_attribute_name("material_metallic"),
            PAINT_MATERIAL_CHANNEL_METALLIC);
  EXPECT_EQ(BKE_paint_material_channel_from_attribute_name("Color"),
            PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  /* An unrelated attribute that merely resembles a channel must not match, otherwise the draw
   * engines would switch shading on ordinary geometry-nodes data. */
  EXPECT_EQ(BKE_paint_material_channel_from_attribute_name("roughness"), std::nullopt);
  EXPECT_EQ(BKE_paint_material_channel_from_attribute_name(""), std::nullopt);
}

TEST_F(PaintMaterialChannelTest, channel_descriptor_invariants)
{
  /* The one statement of which channels are colours: everything keyed on "colour vs data"
   * (colorspaces, ramps, attribute storage) reads this flag, so its membership is the contract. */
  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    EXPECT_EQ(info.is_color,
              ELEM(info.channel,
                   PAINT_MATERIAL_CHANNEL_BASE_COLOR,
                   PAINT_MATERIAL_CHANNEL_EMISSION,
                   PAINT_MATERIAL_CHANNEL_SPECULAR_TINT))
        << "channel " << info.ui_name;
    /* A colour channel has a per-vertex (or per-channel) home and a map target; a channel with a
     * Principled socket can always resolve a map to paint through. */
    if (info.is_color) {
      EXPECT_NE(info.attribute_name, nullptr) << "channel " << info.ui_name;
      EXPECT_TRUE(info.supports_image_paint) << "channel " << info.ui_name;
    }
    if (info.socket_name != nullptr) {
      EXPECT_TRUE(info.supports_image_paint) << "channel " << info.ui_name;
    }
  }
}

TEST_F(PaintMaterialChannelTest, channel_pass_lists_carry_every_channel)
{
  /* A channel the pass lists forget is one the user can never select or see; the lists are the
   * "8 new channels" copied by hand that R2 warned about. The exceptions are the ones the lists
   * document: Custom has no pass anywhere, Combined leads the
   * display list. */
  const Span<int> view_passes = BKE_paint_layers_view_passes();
  const Span<int> composite_passes = BKE_paint_material_composite_passes();
  const Span<int> display_passes = BKE_paint_material_display_passes();
  const Span<eMaterialPaintChannel> preview_order = BKE_paint_material_channel_preview_order();

  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    if (info.channel != PAINT_MATERIAL_CHANNEL_CUSTOM) {
      EXPECT_TRUE(view_passes.contains(info.channel)) << "channel " << info.ui_name;
    }
    EXPECT_TRUE(preview_order.contains(info.channel)) << "channel " << info.ui_name;
    if (info.channel != PAINT_MATERIAL_CHANNEL_CUSTOM) {
      EXPECT_TRUE(composite_passes.contains(info.channel)) << "channel " << info.ui_name;
      EXPECT_TRUE(display_passes.contains(info.channel)) << "channel " << info.ui_name;
    }
  }
  /* Every list carries each channel once: Combined plus the table plus the mask, with the two
   * exceptions above taken out of the shading and display lists. */
  EXPECT_EQ(view_passes.size(), PAINT_MATERIAL_CHANNEL_NUM + 1);
  EXPECT_EQ(composite_passes.size(), PAINT_MATERIAL_CHANNEL_NUM);
  EXPECT_EQ(display_passes[0], PAINT_LAYER_PASS_COMBINED);
  EXPECT_EQ(preview_order.size(), PAINT_MATERIAL_CHANNEL_NUM);
}

TEST_F(PaintMaterialChannelTest, channel_default_value_matches_the_principled_socket)
{
  /* The stored default of every scalar socket-bearing channel has to be the socket's own: the brush
   * starts where the shader starts. Colour and direction channels keep a storage neutral that
   * differs from the socket on purpose (see #BKE_paint_material_combined_default_value), and
   * channels without a Principled socket (Custom, Height, AO) own their defaults elsewhere. */
  Object *ob = add_mesh_object("PrincipledDefaults");
  Material *ma = add_material_with_principled(*ob, "PrincipledDefaultsMat");
  bNode *principled = nullptr;
  for (bNode &node : ma->nodetree->nodes) {
    if (node.type_legacy == SH_NODE_BSDF_PRINCIPLED) {
      principled = &node;
      break;
    }
  }
  ASSERT_NE(principled, nullptr);

  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    if (info.socket_name == nullptr) {
      continue;
    }
    const bNodeSocket *socket = bke::node_find_socket(
        *principled, SOCK_IN, UString(info.socket_name));
    ASSERT_NE(socket, nullptr) << "channel " << info.ui_name;
    ASSERT_NE(socket->default_value, nullptr) << "channel " << info.ui_name;
    const float stored = BKE_paint_material_channel_default_value(info.channel);
    switch (socket->type) {
      case SOCK_FLOAT:
        EXPECT_FLOAT_EQ(
            static_cast<const bNodeSocketValueFloat *>(socket->default_value)->value, stored)
            << "channel " << info.ui_name;
        break;
      case SOCK_VECTOR:
      case SOCK_RGBA:
        /* A colour or a direction cannot be one scalar: the stored value is a paint *storage*
         * neutral (black for Base Color, the flat tangent's Z for Normal), and the Principled
         * preview defaults differ on purpose (see #BKE_paint_material_combined_default_value). */
        break;
      default:
        FAIL() << "channel " << info.ui_name << " resolves to an unexpected socket type";
    }
  }
}

TEST_F(PaintMaterialChannelTest, custom_channel_range_clamps_value)
{
  PaintModeSettings mode_settings{};
  BrushMaterialPaint brush_paint{};
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_CUSTOM].use = 1;
  BLI_strncpy(mode_settings.channel_layer_bindings[PAINT_MATERIAL_CHANNEL_CUSTOM].attribute_name,
              "my_attr",
              sizeof(mode_settings.channel_layer_bindings[PAINT_MATERIAL_CHANNEL_CUSTOM]
                         .attribute_name));

  mode_settings.channel_custom_range[0] = -2.0f;
  mode_settings.channel_custom_range[1] = 3.0f;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_CUSTOM].value[0] = 5.0f;
  EXPECT_FLOAT_EQ(
      BKE_paint_material_channel_value(brush_paint, mode_settings, PAINT_MATERIAL_CHANNEL_CUSTOM),
      3.0f);

  const float2 range = BKE_paint_material_channel_range(mode_settings,
                                                        PAINT_MATERIAL_CHANNEL_CUSTOM);
  EXPECT_FLOAT_EQ(range.x, -2.0f);
  EXPECT_FLOAT_EQ(range.y, 3.0f);

  /* An inverted range set through the API must not produce an empty clamp interval. */
  mode_settings.channel_custom_range[0] = 4.0f;
  mode_settings.channel_custom_range[1] = 1.0f;
  const float2 fixed = BKE_paint_material_channel_range(mode_settings,
                                                        PAINT_MATERIAL_CHANNEL_CUSTOM);
  EXPECT_FLOAT_EQ(fixed.x, 1.0f);
  EXPECT_FLOAT_EQ(fixed.y, 4.0f);

  /* The fixed channels ignore the custom range. */
  const float2 metallic = BKE_paint_material_channel_range(mode_settings,
                                                           PAINT_MATERIAL_CHANNEL_METALLIC);
  EXPECT_FLOAT_EQ(metallic.x, 0.0f);
  EXPECT_FLOAT_EQ(metallic.y, 1.0f);
}

TEST_F(PaintMaterialChannelTest, preferred_display_image_prefers_base_color)
{
  Object *ob = add_mesh_object("PrefBaseOb");
  Material *ma = add_material_with_principled(*ob, "PrefBaseMat");
  Image *base = add_image("PrefBaseColor");
  Image *metallic = add_image("PrefMetallic");
  Image *normal = add_image("PrefNormal");
  link_image_to_socket(*ma, *base, "Base Color");
  link_image_to_socket(*ma, *metallic, "Metallic");
  link_image_to_socket(*ma, *normal, "Normal");

  EXPECT_EQ(BKE_paint_material_preferred_display_image(*ob), base);
}

TEST_F(PaintMaterialChannelTest, preferred_display_image_skips_missing_base_color)
{
  Object *ob = add_mesh_object("PrefSkipBaseOb");
  Material *ma = add_material_with_principled(*ob, "PrefSkipBaseMat");
  Image *metallic = add_image("PrefSkipMetallic");
  Image *normal = add_image("PrefSkipNormal");
  link_image_to_socket(*ma, *metallic, "Metallic");
  link_image_to_socket(*ma, *normal, "Normal");

  EXPECT_EQ(BKE_paint_material_preferred_display_image(*ob), metallic);
}

TEST_F(PaintMaterialChannelTest, preferred_display_image_normal_before_alpha)
{
  Object *ob = add_mesh_object("PrefNormalAlphaOb");
  Material *ma = add_material_with_principled(*ob, "PrefNormalAlphaMat");
  Image *normal = add_image("PrefOnlyNormal");
  Image *alpha = add_image("PrefOnlyAlpha");
  link_image_to_socket(*ma, *normal, "Normal");
  link_image_to_socket(*ma, *alpha, "Alpha");

  EXPECT_EQ(BKE_paint_material_preferred_display_image(*ob), normal);
}

TEST_F(PaintMaterialChannelTest, preferred_display_image_alpha_when_only_map)
{
  Object *ob = add_mesh_object("PrefAlphaOb");
  Material *ma = add_material_with_principled(*ob, "PrefAlphaMat");
  Image *alpha = add_image("PrefSoloAlpha");
  link_image_to_socket(*ma, *alpha, "Alpha");

  EXPECT_EQ(BKE_paint_material_preferred_display_image(*ob), alpha);
}

TEST_F(PaintMaterialChannelTest, preferred_display_image_none_without_maps)
{
  Object *ob = add_mesh_object("PrefEmptyOb");
  add_material_with_principled(*ob, "PrefEmptyMat");

  EXPECT_EQ(BKE_paint_material_preferred_display_image(*ob), nullptr);
}

TEST_F(PaintMaterialChannelTest, principled_direct_image_found)
{
  Object *ob = add_mesh_object("DirectImageOb");
  Material *ma = add_material_with_principled(*ob, "DirectImageMat");
  Image *image = add_image("MetallicMap");
  bNodeTree &ntree = *ma->nodetree;

  bNode *principled = nullptr;
  for (bNode &node : ntree.nodes) {
    if (node.type_legacy == SH_NODE_BSDF_PRINCIPLED) {
      principled = &node;
      break;
    }
  }
  ASSERT_NE(principled, nullptr);

  bNode *tex = add_image_texture(ntree, *image);
  bke::node_add_link(ntree,
                     *tex,
                     *bke::node_find_socket(*tex, SOCK_OUT, "Color"_ustr),
                     *principled,
                     *bke::node_find_socket(*principled, SOCK_IN, "Metallic"_ustr));

  Image *resolved_image = nullptr;
  ImageUser *resolved_iuser = nullptr;
  EXPECT_TRUE(BKE_paint_principled_channel_image_get(
      *ob, PAINT_MATERIAL_CHANNEL_METALLIC, &resolved_image, &resolved_iuser));
  EXPECT_EQ(resolved_image, image);
  ASSERT_NE(resolved_iuser, nullptr);
  EXPECT_EQ(resolved_iuser, &static_cast<NodeTexImage *>(tex->storage)->iuser);
}

TEST_F(PaintMaterialChannelTest, cache_returns_same_image_as_uncached_lookup)
{
  Object *ob = add_mesh_object("CacheImageOb");
  Material *ma = add_material_with_principled(*ob, "CacheImageMat");
  Image *image = add_image("BaseColorMap");
  bNodeTree &ntree = *ma->nodetree;

  bNode *principled = nullptr;
  for (bNode &node : ntree.nodes) {
    if (node.type_legacy == SH_NODE_BSDF_PRINCIPLED) {
      principled = &node;
      break;
    }
  }
  ASSERT_NE(principled, nullptr);

  bNode *tex = add_image_texture(ntree, *image);
  bke::node_add_link(ntree,
                     *tex,
                     *bke::node_find_socket(*tex, SOCK_OUT, "Color"_ustr),
                     *principled,
                     *bke::node_find_socket(*principled, SOCK_IN, "Base Color"_ustr));

  Image *first = nullptr;
  ImageUser *first_iuser = nullptr;
  EXPECT_TRUE(BKE_paint_principled_channel_image_get(
      *ob, PAINT_MATERIAL_CHANNEL_BASE_COLOR, &first, &first_iuser));
  Image *second = nullptr;
  ImageUser *second_iuser = nullptr;
  EXPECT_TRUE(BKE_paint_principled_channel_image_get(
      *ob, PAINT_MATERIAL_CHANNEL_BASE_COLOR, &second, &second_iuser));
  EXPECT_EQ(first, second);
  EXPECT_EQ(first_iuser, second_iuser);
}

TEST_F(PaintMaterialChannelTest, principled_image_through_math_not_found)
{
  Object *ob = add_mesh_object("MathImageOb");
  Material *ma = add_material_with_principled(*ob, "MathImageMat");
  Image *image = add_image("MetallicMapMath");
  bNodeTree &ntree = *ma->nodetree;

  bNode *principled = nullptr;
  for (bNode &node : ntree.nodes) {
    if (node.type_legacy == SH_NODE_BSDF_PRINCIPLED) {
      principled = &node;
      break;
    }
  }
  ASSERT_NE(principled, nullptr);

  bNode *tex = add_image_texture(ntree, *image);
  bNode *math = bke::node_add_static_node(nullptr, ntree, SH_NODE_MATH);
  bke::node_add_link(ntree,
                     *tex,
                     *bke::node_find_socket(*tex, SOCK_OUT, "Color"_ustr),
                     *math,
                     *bke::node_find_socket(*math, SOCK_IN, "Value"_ustr));
  bke::node_add_link(ntree,
                     *math,
                     *bke::node_find_socket(*math, SOCK_OUT, "Value"_ustr),
                     *principled,
                     *bke::node_find_socket(*principled, SOCK_IN, "Metallic"_ustr));

  Image *resolved_image = nullptr;
  ImageUser *resolved_iuser = nullptr;
  EXPECT_FALSE(BKE_paint_principled_channel_image_get(
      *ob, PAINT_MATERIAL_CHANNEL_METALLIC, &resolved_image, &resolved_iuser));
  EXPECT_EQ(resolved_image, nullptr);
  EXPECT_EQ(resolved_iuser, nullptr);
}

TEST_F(PaintMaterialChannelTest, no_material_or_no_principled_not_found)
{
  Object *ob_no_mat = add_mesh_object("NoMatOb");
  Image *resolved_image = nullptr;
  ImageUser *resolved_iuser = nullptr;
  EXPECT_FALSE(BKE_paint_principled_channel_image_get(
      *ob_no_mat, PAINT_MATERIAL_CHANNEL_METALLIC, &resolved_image, &resolved_iuser));
  EXPECT_EQ(resolved_image, nullptr);
  EXPECT_EQ(resolved_iuser, nullptr);

  Object *ob = add_mesh_object("EmptyTreeOb");
  Material *ma = BKE_material_add(bmain, "EmptyTreeMat");
  BKE_object_material_assign(bmain, ob, ma, 1, BKE_MAT_ASSIGN_OBJECT);
  ob->actcol = 1;

  EXPECT_FALSE(BKE_paint_principled_channel_image_get(
      *ob, PAINT_MATERIAL_CHANNEL_METALLIC, &resolved_image, &resolved_iuser));
  EXPECT_EQ(resolved_image, nullptr);
  EXPECT_EQ(resolved_iuser, nullptr);

  EXPECT_FALSE(BKE_paint_principled_channel_image_get(
      *ob, PAINT_MATERIAL_CHANNEL_CUSTOM, &resolved_image, &resolved_iuser));
}

TEST_F(PaintMaterialChannelTest, layered_material_resolves_the_active_row_map)
{
  Object *ob = add_mesh_object("LayeredResolveOb");
  Material *ma = add_material_with_principled(*ob, "LayeredResolveMat");
  Image *map = add_image("RowMap");

  MaterialPaintLayer *row = BKE_paint_layers_add(*ma, "Row", nullptr, PaintLayerPlace::Above);
  ASSERT_NE(row, nullptr);
  BKE_paint_layers_default_channels_apply(*ma, *row);
  ASSERT_TRUE(BKE_paint_layers_channel_set_image(*ma, row, PAINT_MATERIAL_CHANNEL_METALLIC, map));
  BKE_paint_layers_active_set(*ma, row->marker);

  Image *resolved_image = nullptr;
  ImageUser *resolved_iuser = nullptr;
  EXPECT_TRUE(BKE_paint_principled_channel_image_get(
      *ob, PAINT_MATERIAL_CHANNEL_METALLIC, &resolved_image, &resolved_iuser));
  EXPECT_EQ(resolved_image, map);
  /* A description map carries no per-node #ImageUser. */
  EXPECT_EQ(resolved_iuser, nullptr);

  /* A channel the row takes but has no map for yet is not a target, and another channel's map does
   * not leak into it. */
  Image *other_image = nullptr;
  ImageUser *other_iuser = nullptr;
  EXPECT_FALSE(BKE_paint_principled_channel_image_get(
      *ob, PAINT_MATERIAL_CHANNEL_ROUGHNESS, &other_image, &other_iuser));
  EXPECT_EQ(other_image, nullptr);

  /* Switching the record off keeps the map in the description but takes it out of the stroke. */
  ASSERT_TRUE(
      BKE_paint_layers_channel_set_enabled(*ma, row, PAINT_MATERIAL_CHANNEL_METALLIC, false));
  EXPECT_FALSE(BKE_paint_principled_channel_image_get(
      *ob, PAINT_MATERIAL_CHANNEL_METALLIC, &resolved_image, &resolved_iuser));
  ASSERT_TRUE(
      BKE_paint_layers_channel_set_enabled(*ma, row, PAINT_MATERIAL_CHANNEL_METALLIC, true));
  EXPECT_TRUE(BKE_paint_principled_channel_image_get(
      *ob, PAINT_MATERIAL_CHANNEL_METALLIC, &resolved_image, &resolved_iuser));

  /* With no active row there is nothing to paint into. */
  BKE_paint_layers_active_set(*ma, {});
  EXPECT_FALSE(BKE_paint_principled_channel_image_get(
      *ob, PAINT_MATERIAL_CHANNEL_METALLIC, &resolved_image, &resolved_iuser));
}

TEST_F(PaintMaterialChannelTest, layered_material_ensure_grows_the_row_not_the_node_tree)
{
  Object *ob = add_mesh_object("LayeredEnsureOb");
  Material *ma = add_material_with_principled(*ob, "LayeredEnsureMat");

  MaterialPaintLayer *row = BKE_paint_layers_add(*ma, "Row", nullptr, PaintLayerPlace::Above);
  ASSERT_NE(row, nullptr);
  BKE_paint_layers_default_channels_apply(*ma, *row);
  BKE_paint_layers_active_set(*ma, row->marker);
  const int records_before = row->channels_num;

  PaintModeSettings mode_settings{};
  mode_settings.new_channel_image_size = PAINT_NEW_CHANNEL_IMAGE_SIZE_256;
  const int visible_channels = paint_material_channel_test_default_visibility();

  /* Specular is written by the brush but the row has no record for it: the row's channels are the
   * user's choice, so a stroke neither adds the record nor a map. */
  BrushMaterialPaint brush_paint{};
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_METALLIC].use = 1;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_SPECULAR].use = 1;

  const PaintMaterialImagesEnsureResult ensure_result = BKE_paint_material_images_ensure_writable(
      *bmain, *ob, brush_paint, mode_settings, visible_channels);
  EXPECT_EQ(ensure_result.created, 1);
  EXPECT_FALSE(ensure_result.conflicting_layer_ids);
  EXPECT_EQ(row->channels_num, records_before);

  Image *metallic_map = nullptr;
  for (int i = 0; i < row->channels_num; i++) {
    if (row->channels[i].channel == PAINT_MATERIAL_CHANNEL_METALLIC) {
      metallic_map = row->channels[i].image;
    }
  }
  ASSERT_NE(metallic_map, nullptr);
  /* The record is the map's only user, and no layer id tags a description map. */
  EXPECT_EQ(metallic_map->id.us, 1);
  EXPECT_TRUE(BLI_uuid_is_nil(metallic_map->paint_layer_id));

  /* Nothing was wired into the shader graph: the Principled BSDF's Metallic socket stays exactly as
   * unconnected as it started, since the description is what the generated group is built from. */
  bNode *principled = nullptr;
  for (bNode &node : ma->nodetree->nodes) {
    if (node.type_legacy == SH_NODE_BSDF_PRINCIPLED) {
      principled = &node;
      break;
    }
  }
  ASSERT_NE(principled, nullptr);
  bNodeSocket *socket = bke::node_find_socket(*principled, SOCK_IN, "Metallic"_ustr);
  ASSERT_NE(socket, nullptr);
  bool has_link = false;
  for (bNodeLink &link : ma->nodetree->links) {
    if (link.tosock == socket) {
      has_link = true;
      break;
    }
  }
  EXPECT_FALSE(has_link);

  /* The stroke target list resolves to the row's map, with no #ImageUser. */
  const Vector<PaintMaterialImageTarget> targets = BKE_paint_material_image_targets_get(
      *ob, mode_settings, &brush_paint, visible_channels);
  ASSERT_EQ(targets.size(), 1);
  EXPECT_EQ(targets[0].image, metallic_map);
  EXPECT_EQ(targets[0].iuser, nullptr);

  /* A second call finds the map and creates nothing. */
  const PaintMaterialImagesEnsureResult again = BKE_paint_material_images_ensure_writable(
      *bmain, *ob, brush_paint, mode_settings, visible_channels);
  EXPECT_EQ(again.created, 0);
}

TEST_F(PaintMaterialChannelTest, layered_ensure_copies_a_shared_map_before_the_stroke)
{
  Object *ob = add_mesh_object("SharedEnsureOb");
  Material *ma = add_material_with_principled(*ob, "SharedEnsureMat");

  MaterialPaintLayer *row = BKE_paint_layers_add(*ma, "Row", nullptr, PaintLayerPlace::Above);
  ASSERT_NE(row, nullptr);
  BKE_paint_layers_default_channels_apply(*ma, *row);
  BKE_paint_layers_active_set(*ma, row->marker);

  PaintModeSettings mode_settings{};
  mode_settings.new_channel_image_size = PAINT_NEW_CHANNEL_IMAGE_SIZE_256;
  const int visible_channels = paint_material_channel_test_default_visibility();

  BrushMaterialPaint brush_paint{};
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_METALLIC].use = 1;

  /* The first run grows the row's map. */
  BKE_paint_material_images_ensure_writable(
      *bmain, *ob, brush_paint, mode_settings, visible_channels);
  Image *shared = nullptr;
  for (int i = 0; i < row->channels_num; i++) {
    if (row->channels[i].channel == PAINT_MATERIAL_CHANNEL_METALLIC) {
      shared = row->channels[i].image;
    }
  }
  ASSERT_NE(shared, nullptr);
  ASSERT_EQ(shared->id.us, 1);

  /* Another row shares the map: the next stroke must copy it instead of painting into it. A raw
   * extra user is not a holder the stack can see (the painted record and the generated graph do
   * not count), so the second row holds the map through its own channel record. */
  MaterialPaintLayer *twin = BKE_paint_layers_add(*ma, "Twin", nullptr, PaintLayerPlace::Above);
  ASSERT_NE(twin, nullptr);
  BKE_paint_layers_default_channels_apply(*ma, *twin);
  ASSERT_TRUE(
      BKE_paint_layers_channel_set_image(*ma, twin, PAINT_MATERIAL_CHANNEL_METALLIC, shared));
  ASSERT_EQ(shared->id.us, 2);
  BKE_paint_layers_active_set(*ma, row->marker);

  const PaintMaterialImagesEnsureResult result = BKE_paint_material_images_ensure_writable(
      *bmain, *ob, brush_paint, mode_settings, visible_channels);
  /* A copy-on-paint is not a new map. */
  EXPECT_EQ(result.created, 0);

  Image *owned = nullptr;
  for (int i = 0; i < row->channels_num; i++) {
    if (row->channels[i].channel == PAINT_MATERIAL_CHANNEL_METALLIC) {
      owned = row->channels[i].image;
    }
  }
  ASSERT_NE(owned, nullptr);
  EXPECT_NE(owned, shared);
  EXPECT_EQ(owned->id.us, 1);
  EXPECT_EQ(shared->id.us, 1);

  /* The stroke's target list resolves to the copy, not to the shared map. */
  const Vector<PaintMaterialImageTarget> targets = BKE_paint_material_image_targets_get(
      *ob, mode_settings, &brush_paint, visible_channels);
  ASSERT_EQ(targets.size(), 1);
  EXPECT_EQ(targets[0].image, owned);
}

TEST_F(PaintMaterialChannelTest, layered_ensure_without_base_color_still_grows_the_other_channels)
{
  Object *ob = add_mesh_object("NoBaseEnsureOb");
  Material *ma = add_material_with_principled(*ob, "NoBaseEnsureMat");

  MaterialPaintLayer *row = BKE_paint_layers_add(*ma, "Row", nullptr, PaintLayerPlace::Above);
  ASSERT_NE(row, nullptr);
  BKE_paint_layers_default_channels_apply(*ma, *row);
  BKE_paint_layers_active_set(*ma, row->marker);
  /* Base Color leaves the set: the row keeps its record and map slot, but takes no further part. */
  ASSERT_TRUE(BKE_paint_layers_channel_set_enable(*ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, false));

  PaintModeSettings mode_settings{};
  mode_settings.new_channel_image_size = PAINT_NEW_CHANNEL_IMAGE_SIZE_256;
  const int visible_channels = paint_material_channel_test_default_visibility();

  /* The brush still writes Base Color as well. That channel must neither get a map nor stop the
   * channels after it: Base Color comes first, so an early return used to leave Metallic mapless. */
  BrushMaterialPaint brush_paint{};
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].use = 1;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_METALLIC].use = 1;

  const PaintMaterialImagesEnsureResult res = BKE_paint_material_images_ensure_writable(
      *bmain, *ob, brush_paint, mode_settings, visible_channels);
  EXPECT_EQ(res.created, 1);

  const MaterialPaintLayerChannel *base_record = nullptr;
  Image *metallic_map = nullptr;
  for (int i = 0; i < row->channels_num; i++) {
    if (row->channels[i].channel == PAINT_MATERIAL_CHANNEL_BASE_COLOR) {
      base_record = &row->channels[i];
    }
    else if (row->channels[i].channel == PAINT_MATERIAL_CHANNEL_METALLIC) {
      metallic_map = row->channels[i].image;
    }
  }
  ASSERT_NE(base_record, nullptr);
  EXPECT_EQ(base_record->image, nullptr);
  ASSERT_NE(metallic_map, nullptr);

  /* A channel outside the set is not a target; the ones inside it are. */
  PaintLayersTarget base;
  EXPECT_FALSE(BKE_paint_layers_target_get(*ma, PAINT_MATERIAL_CHANNEL_BASE_COLOR, base));
  PaintLayersTarget metallic;
  ASSERT_TRUE(BKE_paint_layers_target_get(*ma, PAINT_MATERIAL_CHANNEL_METALLIC, metallic));
  EXPECT_EQ(BKE_paint_layers_target_image(metallic), metallic_map);
}
TEST_F(PaintMaterialChannelTest, image_paint_layer_id_defaults_to_nil)
{
  Image *image = add_image("LayerIdDefault");
  EXPECT_TRUE(BLI_uuid_is_nil(image->paint_layer_id));
}

TEST_F(PaintMaterialChannelTest, image_paint_layer_id_ensure_is_idempotent)
{
  Image *image = add_image("LayerIdEnsure");

  BKE_image_paint_layer_id_ensure(image);
  const bUUID first = image->paint_layer_id;
  EXPECT_FALSE(BLI_uuid_is_nil(first));

  BKE_image_paint_layer_id_ensure(image);
  EXPECT_TRUE(BLI_uuid_equal(first, image->paint_layer_id));
}

TEST_F(PaintMaterialChannelTest, images_ensure_stamps_one_layer_id_on_fresh_material)
{
  Object *ob = add_mesh_object("StampFreshOb");
  add_material_with_principled(*ob, "StampFreshMat");

  PaintModeSettings mode_settings{};
  mode_settings.new_channel_image_size = PAINT_NEW_CHANNEL_IMAGE_SIZE_256;
  const int visible_channels = paint_material_channel_test_default_visibility();

  BrushMaterialPaint brush_paint{};
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].use = 1;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].use = 1;

  const PaintMaterialImagesEnsureResult res = BKE_paint_material_images_ensure_writable(
      *bmain, *ob, brush_paint, mode_settings, visible_channels);

  EXPECT_GT(res.created, 0);
  EXPECT_FALSE(res.conflicting_layer_ids);

  Image *base = nullptr;
  Image *rough = nullptr;
  ImageUser *iuser = nullptr;
  ASSERT_TRUE(BKE_paint_principled_channel_image_get(
      *ob, PAINT_MATERIAL_CHANNEL_BASE_COLOR, &base, &iuser));
  ASSERT_TRUE(BKE_paint_principled_channel_image_get(
      *ob, PAINT_MATERIAL_CHANNEL_ROUGHNESS, &rough, &iuser));
  EXPECT_FALSE(BLI_uuid_is_nil(base->paint_layer_id));
  EXPECT_TRUE(BLI_uuid_equal(base->paint_layer_id, rough->paint_layer_id));
}

TEST_F(PaintMaterialChannelTest, images_ensure_joins_single_existing_layer_id)
{
  Object *ob = add_mesh_object("StampJoinOb");
  Material *ma = add_material_with_principled(*ob, "StampJoinMat");

  Image *base = add_image("StampJoinBase");
  base->paint_layer_id = BLI_uuid_generate_random();
  const bUUID existing = base->paint_layer_id;
  link_image_to_socket(*ma, *base, "Base Color");

  PaintModeSettings mode_settings{};
  mode_settings.new_channel_image_size = PAINT_NEW_CHANNEL_IMAGE_SIZE_256;
  const int visible_channels = paint_material_channel_test_default_visibility();

  BrushMaterialPaint brush_paint{};
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].use = 1;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].use = 1;

  const PaintMaterialImagesEnsureResult res = BKE_paint_material_images_ensure_writable(
      *bmain, *ob, brush_paint, mode_settings, visible_channels);

  EXPECT_GT(res.created, 0);
  EXPECT_FALSE(res.conflicting_layer_ids);
  EXPECT_TRUE(BLI_uuid_equal(base->paint_layer_id, existing)); /* untouched */

  Image *rough = nullptr;
  ImageUser *iuser = nullptr;
  ASSERT_TRUE(BKE_paint_principled_channel_image_get(
      *ob, PAINT_MATERIAL_CHANNEL_ROUGHNESS, &rough, &iuser));
  EXPECT_TRUE(BLI_uuid_equal(rough->paint_layer_id, existing));
}

TEST_F(PaintMaterialChannelTest, images_ensure_flags_conflicting_layer_ids)
{
  Object *ob = add_mesh_object("StampConflictOb");
  Material *ma = add_material_with_principled(*ob, "StampConflictMat");

  Image *base = add_image("StampConflictBase");
  base->paint_layer_id = BLI_uuid_generate_random();
  const bUUID id_a = base->paint_layer_id;
  link_image_to_socket(*ma, *base, "Base Color");

  Image *metallic = add_image("StampConflictMetallic");
  metallic->paint_layer_id = BLI_uuid_generate_random();
  const bUUID id_b = metallic->paint_layer_id;
  link_image_to_socket(*ma, *metallic, "Metallic");

  PaintModeSettings mode_settings{};
  mode_settings.new_channel_image_size = PAINT_NEW_CHANNEL_IMAGE_SIZE_256;
  const int visible_channels = paint_material_channel_test_default_visibility();

  BrushMaterialPaint brush_paint{};
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].use = 1;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_METALLIC].use = 1;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].use = 1;

  const PaintMaterialImagesEnsureResult res = BKE_paint_material_images_ensure_writable(
      *bmain, *ob, brush_paint, mode_settings, visible_channels);

  EXPECT_GT(res.created, 0);
  EXPECT_TRUE(res.conflicting_layer_ids);
  EXPECT_TRUE(BLI_uuid_equal(base->paint_layer_id, id_a));     /* untouched */
  EXPECT_TRUE(BLI_uuid_equal(metallic->paint_layer_id, id_b)); /* untouched */

  Image *rough = nullptr;
  ImageUser *iuser = nullptr;
  ASSERT_TRUE(BKE_paint_principled_channel_image_get(
      *ob, PAINT_MATERIAL_CHANNEL_ROUGHNESS, &rough, &iuser));
  EXPECT_FALSE(BLI_uuid_is_nil(rough->paint_layer_id));
  /* Smoke check of the generator, not a uniqueness proof (spec 5.2). */
  EXPECT_FALSE(BLI_uuid_equal(rough->paint_layer_id, id_a));
  EXPECT_FALSE(BLI_uuid_equal(rough->paint_layer_id, id_b));
}

TEST_F(PaintMaterialChannelTest, images_ensure_noop_run_changes_nothing)
{
  Object *ob = add_mesh_object("StampNoopOb");
  add_material_with_principled(*ob, "StampNoopMat");

  PaintModeSettings mode_settings{};
  mode_settings.new_channel_image_size = PAINT_NEW_CHANNEL_IMAGE_SIZE_256;
  const int visible_channels = paint_material_channel_test_default_visibility();

  BrushMaterialPaint brush_paint{};
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].use = 1;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_METALLIC].use = 1;

  /* First run creates the maps. */
  BKE_paint_material_images_ensure_writable(
      *bmain, *ob, brush_paint, mode_settings, visible_channels);

  Image *base = nullptr;
  Image *metallic = nullptr;
  ImageUser *iuser = nullptr;
  ASSERT_TRUE(BKE_paint_principled_channel_image_get(
      *ob, PAINT_MATERIAL_CHANNEL_BASE_COLOR, &base, &iuser));
  ASSERT_TRUE(BKE_paint_principled_channel_image_get(
      *ob, PAINT_MATERIAL_CHANNEL_METALLIC, &metallic, &iuser));
  const bUUID base_id = base->paint_layer_id;
  const bUUID metallic_id = metallic->paint_layer_id;
  const int images_before = BLI_listbase_count(&bmain->images);

  /* Second run creates nothing. */
  const PaintMaterialImagesEnsureResult res = BKE_paint_material_images_ensure_writable(
      *bmain, *ob, brush_paint, mode_settings, visible_channels);

  EXPECT_EQ(res.created, 0);
  EXPECT_FALSE(res.conflicting_layer_ids);
  EXPECT_EQ(BLI_listbase_count(&bmain->images), images_before);
  EXPECT_TRUE(BLI_uuid_equal(base->paint_layer_id, base_id));
  EXPECT_TRUE(BLI_uuid_equal(metallic->paint_layer_id, metallic_id));
}

TEST_F(PaintMaterialChannelTest, hidden_channel_is_not_enabled_for_painting)
{
  PaintModeSettings mode_settings{};
  BrushMaterialPaint brush_paint{};
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_METALLIC].use = 1;
  int visible_channels = (1 << PAINT_MATERIAL_CHANNEL_BASE_COLOR);

  EXPECT_FALSE(BKE_paint_material_channel_is_enabled(
      brush_paint, mode_settings, visible_channels, PAINT_MATERIAL_CHANNEL_METALLIC));

  visible_channels |= (1 << PAINT_MATERIAL_CHANNEL_METALLIC);
  EXPECT_TRUE(BKE_paint_material_channel_is_enabled(
      brush_paint, mode_settings, visible_channels, PAINT_MATERIAL_CHANNEL_METALLIC));
}

TEST_F(PaintMaterialChannelTest, vertex_canvas_restricts_to_supported_channels)
{
  /* The Material Paint (vertex color) canvas has no per-vertex representation for Normal,
   * Height, Emission or Custom-without-a-name; #PAINT_CANVAS_SOURCE_MATERIAL must still enable
   * them since it paints into an image/socket, not a vertex attribute. */
  PaintModeSettings mode_settings{};
  /* The rule under test is the canvas source's, not the default visibility: make every channel
   * visible, so a channel the default set hides cannot be mistaken for one the canvas excludes. */
  int visible_channels = 0;
  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    visible_channels |= (1 << info.channel);
  }
  BLI_strncpy(mode_settings.channel_layer_bindings[PAINT_MATERIAL_CHANNEL_CUSTOM].attribute_name,
              "my_attr",
              sizeof(mode_settings.channel_layer_bindings[PAINT_MATERIAL_CHANNEL_CUSTOM]
                         .attribute_name));
  BrushMaterialPaint brush_paint{};
  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    brush_paint.channels[info.channel].use = 1;
  }

  mode_settings.canvas_source = PAINT_CANVAS_SOURCE_MATERIAL;
  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    EXPECT_TRUE(BKE_paint_material_channel_is_enabled(
                    brush_paint, mode_settings, visible_channels, info.channel))
        << info.ui_name;
  }

  mode_settings.canvas_source = PAINT_CANVAS_SOURCE_MATERIAL_PAINT;
  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    EXPECT_EQ(BKE_paint_material_channel_is_enabled(
                  brush_paint, mode_settings, visible_channels, info.channel),
              info.supports_vertex_paint)
        << info.ui_name;
  }
}

TEST_F(PaintMaterialChannelTest, alpha_write_follows_alpha_map)
{
  PaintModeSettings mode_settings{};
  const int visible_channels = paint_material_channel_test_default_visibility();
  BrushMaterialPaint brush_paint{};
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_ALPHA].use = 1;

  brush_paint.use_alpha_map = 1;
  EXPECT_TRUE(BKE_paint_material_channel_writes_to_target(
      brush_paint, mode_settings, visible_channels, PAINT_MATERIAL_CHANNEL_ALPHA));

  /* The retired "Brush Mask" toggle does not turn Alpha into a stroke mask any more, so with the
   * map off the channel does not write whatever the legacy flag says. */
  brush_paint.use_alpha_map = 0;
  brush_paint.use_alpha_stroke_mask = 1;
  EXPECT_FALSE(BKE_paint_material_channel_writes_to_target(
      brush_paint, mode_settings, visible_channels, PAINT_MATERIAL_CHANNEL_ALPHA));
}

TEST_F(PaintMaterialChannelTest, height_writes_to_the_material_canvas_through_a_layer_paint)
{
  PaintModeSettings mode_settings{};
  const int visible_channels = paint_material_channel_test_default_visibility();
  BrushMaterialPaint brush_paint{};
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_HEIGHT].use = 1;

  mode_settings.canvas_source = PAINT_CANVAS_SOURCE_MATERIAL;
  EXPECT_TRUE(BKE_paint_material_channel_is_enabled(
      brush_paint, mode_settings, visible_channels, PAINT_MATERIAL_CHANNEL_HEIGHT))
      << "visibility/use still describe the channel";
  /* The Material (image) canvas can store Height: a layered row owns its map, so the canvas gate is
   * open. Which material actually has such a row is decided when the stroke resolves its targets
   * (see plain_material_never_paints_or_creates_height). */
  EXPECT_TRUE(BKE_paint_material_channel_writes_to_target(
      brush_paint, mode_settings, visible_channels, PAINT_MATERIAL_CHANNEL_HEIGHT));

  /* The vertex canvas has no per-vertex Height, so it still refuses the channel. */
  mode_settings.canvas_source = PAINT_CANVAS_SOURCE_MATERIAL_PAINT;
  EXPECT_FALSE(BKE_paint_material_channel_writes_to_target(
      brush_paint, mode_settings, visible_channels, PAINT_MATERIAL_CHANNEL_HEIGHT));
}

TEST_F(PaintMaterialChannelTest, ao_writes_to_the_material_canvas_through_a_layer_paint)
{
  PaintModeSettings mode_settings{};
  const int visible_channels = paint_material_channel_test_default_visibility();
  BrushMaterialPaint brush_paint{};
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_AO].use = 1;

  mode_settings.canvas_source = PAINT_CANVAS_SOURCE_MATERIAL;
  EXPECT_TRUE(BKE_paint_material_channel_is_enabled(
      brush_paint, mode_settings, visible_channels, PAINT_MATERIAL_CHANNEL_AO))
      << "visibility/use still describe the channel";
  /* The Material (image) canvas can store AO the same way it stores Height: a layered row owns the
   * map, so the canvas gate is open although no Principled socket resolves one. Which material
   * actually has such a row is decided when the stroke resolves its targets. */
  EXPECT_TRUE(BKE_paint_material_channel_writes_to_target(
      brush_paint, mode_settings, visible_channels, PAINT_MATERIAL_CHANNEL_AO));

  /* Unlike Height, AO has a per-vertex attribute, so the vertex canvas takes it too. */
  mode_settings.canvas_source = PAINT_CANVAS_SOURCE_MATERIAL_PAINT;
  EXPECT_TRUE(BKE_paint_material_channel_writes_to_target(
      brush_paint, mode_settings, visible_channels, PAINT_MATERIAL_CHANNEL_AO));
}

TEST_F(PaintMaterialChannelTest, layer_paint_channels_are_height_and_ao)
{
  const MaterialPaintChannelInfo &height = BKE_paint_material_channel_info(
      PAINT_MATERIAL_CHANNEL_HEIGHT);
  EXPECT_FALSE(height.supports_image_paint);
  EXPECT_FALSE(height.supports_vertex_paint);
  EXPECT_TRUE(height.supports_layer_paint);
  EXPECT_TRUE(height.stores_image());

  const MaterialPaintChannelInfo &ao = BKE_paint_material_channel_info(PAINT_MATERIAL_CHANNEL_AO);
  EXPECT_FALSE(ao.supports_image_paint);
  EXPECT_TRUE(ao.supports_vertex_paint);
  EXPECT_TRUE(ao.supports_layer_paint);
  EXPECT_TRUE(ao.stores_image());

  /* Height and AO are the only channels a layered material may paint without a Principled
   * backend. */
  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    if (ELEM(info.channel, PAINT_MATERIAL_CHANNEL_HEIGHT, PAINT_MATERIAL_CHANNEL_AO)) {
      continue;
    }
    EXPECT_FALSE(info.supports_layer_paint) << info.ui_name;
  }
}

/** A layered material whose channel set names Height, with one Paint row that takes it. */
static MaterialPaintLayer *paint_material_channel_test_add_layered_row(Main *bmain,
                                                                      Object &ob,
                                                                      Material &ma)
{
  BKE_object_material_assign(bmain, &ob, &ma, 1, BKE_MAT_ASSIGN_OBJECT);
  ob.actcol = 1;
  ma.paint_layers_channels = BKE_paint_layers_new_material_channel_set();
  MaterialPaintLayer *row = BKE_paint_layers_add(ma, "Row", nullptr, PaintLayerPlace::Above);
  if (row == nullptr) {
    return nullptr;
  }
  BKE_paint_layers_default_channels_apply(ma, *row);
  BKE_paint_layers_active_set(ma, row->marker);
  return row;
}

static Image *paint_material_channel_test_row_map(const MaterialPaintLayer &row,
                                                  const eMaterialPaintChannel channel)
{
  for (const int i : IndexRange(row.channels_num)) {
    if (row.channels[i].channel == channel) {
      return row.channels[i].image;
    }
  }
  return nullptr;
}

TEST_F(PaintMaterialChannelTest, layered_height_map_is_a_float_data_map)
{
  Object *ob = add_mesh_object("HeightMapOb");
  Material *ma = BKE_material_add(bmain, "HeightMapMat");
  MaterialPaintLayer *row = paint_material_channel_test_add_layered_row(bmain, *ob, *ma);
  ASSERT_NE(row, nullptr);
  ASSERT_TRUE(BKE_paint_layers_channel_set_mask_get(*ma) &
              (uint16_t(1) << PAINT_MATERIAL_CHANNEL_HEIGHT));

  PaintModeSettings mode_settings{};
  mode_settings.canvas_source = PAINT_CANVAS_SOURCE_MATERIAL;
  mode_settings.new_channel_image_size = PAINT_NEW_CHANNEL_IMAGE_SIZE_256;
  const int visible_channels = paint_material_channel_test_default_visibility();

  BrushMaterialPaint brush_paint{};
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_HEIGHT].use = 1;

  const PaintMaterialImagesEnsureResult res = BKE_paint_material_images_ensure_writable(
      *bmain, *ob, brush_paint, mode_settings, visible_channels);
  EXPECT_EQ(res.created, 1);

  Image *height_map = paint_material_channel_test_row_map(*row, PAINT_MATERIAL_CHANNEL_HEIGHT);
  ASSERT_NE(height_map, nullptr);

  /* A float buffer and no byte one: the map is the continuous field the channel holds, not the
   * byte factor every other scalar channel is stored in. */
  void *lock = nullptr;
  ImBuf *ibuf = BKE_image_acquire_ibuf(height_map, nullptr, &lock);
  ASSERT_NE(ibuf, nullptr);
  ASSERT_NE(ibuf->float_data(), nullptr);
  EXPECT_EQ(ibuf->byte_data(), nullptr);
  const float *p = ibuf->float_data();
  /* A fresh float map is premultiplied-transparent: (0,0,0,0), not the straight neutral, or a
   * first soft stroke over it would decode to value/alpha in the composite. The neutral the stack
   * blends around is the channel bottom, which stands in wherever the coverage is zero. */
  EXPECT_NEAR(p[0], 0.0f, 1e-4f);
  EXPECT_NEAR(p[1], 0.0f, 1e-4f);
  EXPECT_NEAR(p[2], 0.0f, 1e-4f);
  EXPECT_NEAR(p[3], 0.0f, 1e-4f);
  BKE_image_release_ibuf(height_map, ibuf, lock);

  float bottom[4];
  BKE_paint_layers_channel_bottom_color(PAINT_MATERIAL_CHANNEL_HEIGHT, bottom);
  EXPECT_FLOAT_EQ(bottom[0], 0.5f);

  /* A data colorspace: the height is a number, not a colour. */
  const char *data_space = IMB_colormanagement_role_colorspace_name_get(COLOR_ROLE_DATA);
  EXPECT_STREQ(height_map->colorspace_settings.name, data_space);
}

TEST_F(PaintMaterialChannelTest, layered_color_map_mints_transparent)
{
  Object *ob = add_mesh_object("TransparentMintOb");
  Material *ma = BKE_material_add(bmain, "TransparentMintMat");
  MaterialPaintLayer *row = paint_material_channel_test_add_layered_row(bmain, *ob, *ma);
  ASSERT_NE(row, nullptr);

  PaintModeSettings mode_settings{};
  mode_settings.canvas_source = PAINT_CANVAS_SOURCE_MATERIAL;
  mode_settings.new_channel_image_size = PAINT_NEW_CHANNEL_IMAGE_SIZE_256;
  const int visible_channels = paint_material_channel_test_default_visibility();

  BrushMaterialPaint brush_paint{};
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].use = 1;

  const PaintMaterialImagesEnsureResult res = BKE_paint_material_images_ensure_writable(
      *bmain, *ob, brush_paint, mode_settings, visible_channels);
  EXPECT_EQ(res.created, 1);
  EXPECT_EQ(res.missing_channels, 0u) << "an explicit creator grows the map it was asked for";

  Image *map = paint_material_channel_test_row_map(*row, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  ASSERT_NE(map, nullptr);
  /* A colour channel's alpha is its coverage: a fresh map is premultiplied-transparent, so the
   * stack below shows through every texel no stroke has covered. */
  void *lock = nullptr;
  ImBuf *ibuf = BKE_image_acquire_ibuf(map, nullptr, &lock);
  ASSERT_NE(ibuf, nullptr);
  ASSERT_NE(ibuf->byte_data(), nullptr);
  const uchar *p = ibuf->byte_data();
  EXPECT_EQ(p[0], 0);
  EXPECT_EQ(p[1], 0);
  EXPECT_EQ(p[2], 0);
  EXPECT_EQ(p[3], 0);
  BKE_image_release_ibuf(map, ibuf, lock);
}

TEST_F(PaintMaterialChannelTest, layered_stroke_does_not_grow_a_missing_map)
{
  Object *ob = add_mesh_object("NoGrowOb");
  Material *ma = BKE_material_add(bmain, "NoGrowMat");
  MaterialPaintLayer *row = paint_material_channel_test_add_layered_row(bmain, *ob, *ma);
  ASSERT_NE(row, nullptr);

  PaintModeSettings mode_settings{};
  mode_settings.canvas_source = PAINT_CANVAS_SOURCE_MATERIAL;
  mode_settings.new_channel_image_size = PAINT_NEW_CHANNEL_IMAGE_SIZE_256;
  const int visible_channels = paint_material_channel_test_default_visibility();

  BrushMaterialPaint brush_paint{};
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].use = 1;

  /* A caller can ask for no growth: the channel it cannot paint is reported instead of a map being
   * minted, which is what a UI check that wants the list of missing maps does. Strokes pass true. */
  const PaintMaterialImagesEnsureResult res = BKE_paint_material_images_ensure_writable(
      *bmain, *ob, brush_paint, mode_settings, visible_channels, /*create_missing=*/false);
  EXPECT_EQ(res.created, 0);
  EXPECT_NE(res.missing_channels & (1u << int(PAINT_MATERIAL_CHANNEL_BASE_COLOR)), 0u);
  EXPECT_EQ(paint_material_channel_test_row_map(*row, PAINT_MATERIAL_CHANNEL_BASE_COLOR), nullptr);
}

TEST_F(PaintMaterialChannelTest, a_partial_alpha_height_texel_decodes_to_its_straight_value)
{
  Object *ob = add_mesh_object("HeightAlphaOb");
  Material *ma = BKE_material_add(bmain, "HeightAlphaMat");
  MaterialPaintLayer *row = paint_material_channel_test_add_layered_row(bmain, *ob, *ma);
  ASSERT_NE(row, nullptr);

  PaintModeSettings mode_settings{};
  mode_settings.canvas_source = PAINT_CANVAS_SOURCE_MATERIAL;
  mode_settings.new_channel_image_size = PAINT_NEW_CHANNEL_IMAGE_SIZE_256;
  const int visible_channels = paint_material_channel_test_default_visibility();

  BrushMaterialPaint brush_paint{};
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_HEIGHT].use = 1;
  ASSERT_EQ(BKE_paint_material_images_ensure_writable(
                *bmain, *ob, brush_paint, mode_settings, visible_channels)
                .created,
            1);

  Image *height_map = paint_material_channel_test_row_map(*row, PAINT_MATERIAL_CHANNEL_HEIGHT);
  ASSERT_NE(height_map, nullptr);

  /* A soft stroke edge over a fresh map: value 0.8 at coverage 0.25, blended the way the brush
   * blends, which is premultiplied ("over"). On the premultiplied-transparent fill this leaves
   * (0.2, 0.2, 0.2, 0.25); on a straight fill it would leave (0.575, ..., 0.25). */
  constexpr float value = 0.8f;
  constexpr float coverage = 0.25f;
  const int tx = 10;
  const int ty = 10;
  int size = 0;
  {
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(height_map, nullptr, &lock);
    ASSERT_NE(ibuf, nullptr);
    float *pixels = ibuf->float_data_for_write();
    ASSERT_NE(pixels, nullptr);
    size = ibuf->x;
    float *p = pixels + (int64_t(ty) * ibuf->x + tx) * 4;
    for (const int c : IndexRange(3)) {
      p[c] = p[c] * (1.0f - coverage) + value * coverage;
    }
    p[3] = p[3] * (1.0f - coverage) + coverage;
    BKE_image_release_ibuf(height_map, ibuf, lock);
  }
  ASSERT_GT(size, tx + 1);

  Vector<PaintMaterialCompositeImageLayer> layers;
  ASSERT_TRUE(
      BKE_paint_layers_composite_image_layers(*ma, PAINT_MATERIAL_CHANNEL_HEIGHT, layers));
  ASSERT_FALSE(layers.is_empty());
  rcti area;
  BLI_rcti_init(&area, 0, size, 0, size);

  /* The row's own content, before it blends with anything below: the soft texel straightens to its
   * straight value 0.8 (a straight fill would read 0.8 / 0.25 = 3.2 there). */
  Vector<float> content(int64_t(size) * size * 4);
  Vector<float> row_coverage(int64_t(size) * size);
  ASSERT_TRUE(BKE_paint_material_composite_eval_row_content(layers.first(),
                                                            content.data(),
                                                            row_coverage.data(),
                                                            &area,
                                                            int(PAINT_MATERIAL_CHANNEL_HEIGHT)));
  const float *cp = content.data() + (int64_t(ty) * size + tx) * 4;
  EXPECT_NEAR(cp[0], 0.8f, 0.02f);
  EXPECT_NEAR(cp[3], 0.25f, 0.02f);

  Vector<float> linear(int64_t(size) * size * 4);
  float bottom[4];
  BKE_paint_layers_channel_bottom_color(PAINT_MATERIAL_CHANNEL_HEIGHT, bottom);
  ASSERT_TRUE(BKE_paint_material_composite_eval_images_linear(
      layers, PaintMaterialCompositeLinearTarget::packed(linear, area), nullptr, nullptr, bottom));

  /* Composited over the neutral 0.5 at 25% coverage: 0.5 * 0.75 + 0.8 * 0.25 = 0.575. A decode of
   * 2.3 would give 0.95 instead. */
  const float *px = linear.data() + (int64_t(ty) * size + tx) * 4;
  EXPECT_NEAR(px[0], 0.5f * 0.75f + 0.8f * 0.25f, 0.02f);
}

TEST_F(PaintMaterialChannelTest, layered_height_is_a_stroke_target_beside_the_other_channels)
{
  Object *ob = add_mesh_object("HeightTargetOb");
  Material *ma = BKE_material_add(bmain, "HeightTargetMat");
  MaterialPaintLayer *row = paint_material_channel_test_add_layered_row(bmain, *ob, *ma);
  ASSERT_NE(row, nullptr);

  PaintModeSettings mode_settings{};
  mode_settings.canvas_source = PAINT_CANVAS_SOURCE_MATERIAL;
  mode_settings.new_channel_image_size = PAINT_NEW_CHANNEL_IMAGE_SIZE_256;
  const int visible_channels = paint_material_channel_test_default_visibility();

  BrushMaterialPaint brush_paint{};
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_METALLIC].use = 1;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_HEIGHT].use = 1;
  /* A depressed relief: the target must carry the stored form, not the signed value. */
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_HEIGHT].value[0] = -0.4f;

  const PaintMaterialImagesEnsureResult res = BKE_paint_material_images_ensure_writable(
      *bmain, *ob, brush_paint, mode_settings, visible_channels);
  EXPECT_EQ(res.created, 2);

  Image *height_map = paint_material_channel_test_row_map(*row, PAINT_MATERIAL_CHANNEL_HEIGHT);
  Image *metallic_map = paint_material_channel_test_row_map(*row, PAINT_MATERIAL_CHANNEL_METALLIC);
  ASSERT_NE(height_map, nullptr);
  ASSERT_NE(metallic_map, nullptr);

  const Vector<PaintMaterialImageTarget> targets = BKE_paint_material_image_targets_get(
      *ob, mode_settings, &brush_paint, visible_channels);
  ASSERT_EQ(targets.size(), 2);

  const PaintMaterialImageTarget *height_target = nullptr;
  const PaintMaterialImageTarget *metallic_target = nullptr;
  for (const PaintMaterialImageTarget &target : targets) {
    if (target.channel == PAINT_MATERIAL_CHANNEL_HEIGHT) {
      height_target = &target;
    }
    else if (target.channel == PAINT_MATERIAL_CHANNEL_METALLIC) {
      metallic_target = &target;
    }
  }
  /* Height is a target beside the others, pointing at the row's own Height map; the channels the
   * brush did not enable stay out. */
  ASSERT_NE(height_target, nullptr);
  EXPECT_EQ(height_target->image, height_map);
  /* Relief -0.4 is stored 0.3: the seam converted on the way into the target, so the writers
   * below it never see a signed value. */
  EXPECT_NEAR(height_target->value, 0.3f, 1e-6f);
  ASSERT_NE(metallic_target, nullptr);
  EXPECT_EQ(metallic_target->image, metallic_map);

  /* The other channel keeps the byte map its factor is stored in; only Height is float. */
  void *lock = nullptr;
  ImBuf *metallic_ibuf = BKE_image_acquire_ibuf(metallic_map, nullptr, &lock);
  ASSERT_NE(metallic_ibuf, nullptr);
  EXPECT_NE(metallic_ibuf->byte_data(), nullptr);
  EXPECT_EQ(metallic_ibuf->float_data(), nullptr);
  BKE_image_release_ibuf(metallic_map, metallic_ibuf, lock);
}

TEST_F(PaintMaterialChannelTest, plain_material_never_paints_or_creates_height)
{
  Object *ob = add_mesh_object("PlainHeightOb");
  Material *ma = add_material_with_principled(*ob, "PlainHeightMat");
  ASSERT_FALSE(BKE_paint_layers_is_layered(*ma));

  PaintModeSettings mode_settings{};
  mode_settings.canvas_source = PAINT_CANVAS_SOURCE_MATERIAL;
  mode_settings.new_channel_image_size = PAINT_NEW_CHANNEL_IMAGE_SIZE_256;
  const int visible_channels = paint_material_channel_test_default_visibility();

  BrushMaterialPaint brush_paint{};
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_HEIGHT].use = 1;

  /* Height is the only enabled channel: the stroke has nothing else to fall back to. */
  const auto count_image_nodes = [&]() {
    int count = 0;
    for (const bNode &node : ma->nodetree->nodes) {
      count += (node.type_legacy == SH_NODE_TEX_IMAGE) ? 1 : 0;
    }
    return count;
  };
  const int images_before = count_image_nodes();

  /* No Principled socket resolves a Height map, and a plain material has no row to own one, so the
   * stroke neither creates a map nor resolves a target. */
  const PaintMaterialImagesEnsureResult res = BKE_paint_material_images_ensure_writable(
      *bmain, *ob, brush_paint, mode_settings, visible_channels);
  EXPECT_EQ(res.created, 0);
  EXPECT_EQ(count_image_nodes(), images_before);

  const Vector<PaintMaterialImageTarget> targets = BKE_paint_material_image_targets_get(
      *ob, mode_settings, &brush_paint, visible_channels);
  EXPECT_TRUE(targets.is_empty());
}

TEST_F(PaintMaterialChannelTest, height_eraser_returns_to_the_neutral_mid)
{
  /* The 2D and 3D engines erase a scalar channel by mixing toward its default value, and force Mix
   * for the erase so no other blend mode can fight it. Height's default is the neutral mid, so an
   * erase flattens the relief back to 0.5 instead of carving to zero. */
  BrushMaterialPaint brush_paint{};
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_HEIGHT].use = 1;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_HEIGHT].blend = IMB_BLEND_ADD;
  EXPECT_FLOAT_EQ(BKE_paint_material_channel_default_value(PAINT_MATERIAL_CHANNEL_HEIGHT), 0.5f);
  EXPECT_EQ(BKE_paint_material_channel_blend_mode(
                brush_paint, PAINT_MATERIAL_CHANNEL_HEIGHT, /*invert=*/true),
            IMB_BLEND_MIX);
}

TEST_F(PaintMaterialChannelTest, fresh_brush_height_value_is_the_relief_neutral)
{
  Brush *brush = BKE_brush_add(bmain, "FreshHeightBrush", OB_MODE_SCULPT);
  ASSERT_NE(brush, nullptr);
  BKE_brush_material_paint_ensure(brush);
  ASSERT_NE(brush->material_paint, nullptr);
  /* The channel is opt-in, and its authored value is a signed relief whose 0 is flat: enabling it
   * neither raises nor carves until the user moves the value. */
  EXPECT_FALSE(brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_HEIGHT].use);
  EXPECT_FLOAT_EQ(brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_HEIGHT].value[0], 0.0f);
}

TEST_F(PaintMaterialChannelTest, enabling_height_keeps_the_saved_value_unchanged)
{
  Scene *scene = static_cast<Scene *>(BKE_id_new(bmain, ID_SCE, "HeightEnableScene"));
  Sculpt *sculpt_data = MEM_new<Sculpt>(__func__);
  scene->toolsettings->sculpt = sculpt_data;
  sculpt_data->paint.runtime = MEM_new<bke::PaintRuntime>(__func__);
  Brush *brush = BKE_brush_add(bmain, "HeightEnableBrush", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush);
  sculpt_data->paint.brush = brush;

  /* A brush saved with the signed range keeps its value: 0.0 is the relief neutral, not a legacy
   * encoding to migrate, and a deliberately depressed value must not be raised. */
  brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_HEIGHT].use = 0;
  brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_HEIGHT].value[0] = 0.0f;
  BKE_paint_material_enable_added_visible_channels(
      sculpt_data->paint, 1 << PAINT_MATERIAL_CHANNEL_HEIGHT);
  EXPECT_TRUE(brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_HEIGHT].use);
  EXPECT_FLOAT_EQ(brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_HEIGHT].value[0], 0.0f);

  /* Any other saved value is left as it is too, including a deep dent. */
  brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_HEIGHT].use = 0;
  brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_HEIGHT].value[0] = -0.8f;
  BKE_paint_material_enable_added_visible_channels(
      sculpt_data->paint, 1 << PAINT_MATERIAL_CHANNEL_HEIGHT);
  EXPECT_TRUE(brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_HEIGHT].use);
  EXPECT_FLOAT_EQ(brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_HEIGHT].value[0], -0.8f);

  BKE_id_free(bmain, scene);
}

TEST_F(PaintMaterialChannelTest, BaseColorEnabledAndName)
{
  PaintModeSettings mode_settings;
  int visible_channels = (1 << PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  BrushMaterialPaint brush_paint;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].use = 1;
  EXPECT_TRUE(BKE_paint_material_channel_is_enabled(
      brush_paint, mode_settings, visible_channels, PAINT_MATERIAL_CHANNEL_BASE_COLOR));
  EXPECT_EQ(
      BKE_paint_material_channel_attribute_name(mode_settings, PAINT_MATERIAL_CHANNEL_BASE_COLOR),
      "Color");
}

TEST_F(PaintMaterialChannelTest, BaseColorGetRespectsInvert)
{
  BrushMaterialPaint brush_paint;
  copy_v3_fl3(brush_paint.base_color, 0.2f, 0.4f, 0.6f);

  Paint paint{};
  paint.runtime = MEM_new<bke::PaintRuntime>(__func__);
  paint.runtime->ob_mode = OB_MODE_SCULPT;

  Brush brush{};
  copy_v3_fl3(brush.secondary_color, 0.1f, 0.3f, 0.5f);
  /* Sculpt paints with the unified color, so the inverted value is read from the unified
   * settings, not from the brush's own secondary color (#BKE_brush_secondary_color_get). */
  copy_v3_fl3(paint.unified_paint_settings.secondary_color, 0.1f, 0.3f, 0.5f);

  const float3 non_invert = BKE_paint_material_base_color_get(brush_paint, paint, brush, false);
  EXPECT_FLOAT_EQ(non_invert.x, 0.2f);
  EXPECT_FLOAT_EQ(non_invert.y, 0.4f);
  EXPECT_FLOAT_EQ(non_invert.z, 0.6f);

  const float3 inverted = BKE_paint_material_base_color_get(brush_paint, paint, brush, true);
  EXPECT_FLOAT_EQ(inverted.x, 0.1f);
  EXPECT_FLOAT_EQ(inverted.y, 0.3f);
  EXPECT_FLOAT_EQ(inverted.z, 0.5f);

  MEM_delete(paint.runtime);
}

TEST_F(PaintMaterialChannelTest, ChannelColorGetEmissionUsesChannelValueNotBaseColor)
{
  BrushMaterialPaint brush_paint;
  copy_v3_fl3(brush_paint.base_color, 1.0f, 0.0f, 0.0f);
  copy_v3_fl3(brush_paint.channels[PAINT_MATERIAL_CHANNEL_EMISSION].value, 0.2f, 0.4f, 0.8f);

  Paint paint{};
  paint.runtime = MEM_new<bke::PaintRuntime>(__func__);
  paint.runtime->ob_mode = OB_MODE_SCULPT;
  Brush brush{};
  copy_v3_fl3(brush.secondary_color, 0.0f, 1.0f, 0.0f);

  const float3 emission = BKE_paint_material_channel_color_get(
      brush_paint, paint, brush, PAINT_MATERIAL_CHANNEL_EMISSION, false);
  EXPECT_FLOAT_EQ(emission.x, 0.2f);
  EXPECT_FLOAT_EQ(emission.y, 0.4f);
  EXPECT_FLOAT_EQ(emission.z, 0.8f);

  const float3 emission_erase = BKE_paint_material_channel_color_get(
      brush_paint, paint, brush, PAINT_MATERIAL_CHANNEL_EMISSION, true);
  EXPECT_FLOAT_EQ(emission_erase.x, 0.0f);
  EXPECT_FLOAT_EQ(emission_erase.y, 0.0f);
  EXPECT_FLOAT_EQ(emission_erase.z, 0.0f);

  const float3 base = BKE_paint_material_channel_color_get(
      brush_paint, paint, brush, PAINT_MATERIAL_CHANNEL_BASE_COLOR, false);
  EXPECT_FLOAT_EQ(base.x, 1.0f);
  EXPECT_FLOAT_EQ(base.y, 0.0f);
  EXPECT_FLOAT_EQ(base.z, 0.0f);

  MEM_delete(paint.runtime);
}

TEST_F(PaintMaterialChannelTest, EnsureMaterialColorAttribute)
{
  Object *ob = add_mesh_object("Mesh");
  Mesh &mesh = *id_cast<Mesh *>(ob->data);
  bool created = false;
  EXPECT_EQ(BKE_paint_mesh_material_color_attribute_ensure(
                mesh, PAINT_MATERIAL_CHANNEL_BASE_COLOR, &created),
            MaterialPaintAttributeStatus::Ok);
  EXPECT_TRUE(created);
  created = false;
  EXPECT_EQ(BKE_paint_mesh_material_color_attribute_ensure(
                mesh, PAINT_MATERIAL_CHANNEL_BASE_COLOR, &created),
            MaterialPaintAttributeStatus::Ok);
  EXPECT_FALSE(created);
}

TEST_F(PaintMaterialChannelTest, EnsureMaterialColorAttributeEmissionOwnStorage)
{
  /* Regression test: Emission is a color channel (is_color = true) but must not alias Base
   * Color's "Color" attribute, and must not become the mesh's active color attribute. */
  Object *ob = add_mesh_object("Mesh");
  Mesh &mesh = *id_cast<Mesh *>(ob->data);
  bool created = false;
  EXPECT_EQ(BKE_paint_mesh_material_color_attribute_ensure(
                mesh, PAINT_MATERIAL_CHANNEL_EMISSION, &created),
            MaterialPaintAttributeStatus::Ok);
  EXPECT_TRUE(created);

  const StringRef base_color_name =
      BKE_paint_material_channel_info(PAINT_MATERIAL_CHANNEL_BASE_COLOR).attribute_name;
  const StringRef emission_name =
      BKE_paint_material_channel_info(PAINT_MATERIAL_CHANNEL_EMISSION).attribute_name;
  EXPECT_NE(base_color_name, emission_name);

  bke::AttributeAccessor attrs = mesh.attributes();
  EXPECT_TRUE(attrs.contains(emission_name));
  EXPECT_FALSE(attrs.contains(base_color_name));
  EXPECT_NE(BKE_id_attributes_active_color_name(&mesh.id), emission_name);
}

TEST_F(PaintMaterialChannelTest, EnsureMaterialColorAttributeNamedCreatesArbitraryAttribute)
{
  Object *ob = add_mesh_object("Mesh");
  Mesh &mesh = *id_cast<Mesh *>(ob->data);
  bool created = false;
  EXPECT_EQ(BKE_paint_mesh_material_color_attribute_ensure_named(
                mesh, "PBR_Metallic_Layer2", &created),
            MaterialPaintAttributeStatus::Ok);
  EXPECT_TRUE(created);

  bke::AttributeAccessor attrs = mesh.attributes();
  EXPECT_TRUE(attrs.contains("PBR_Metallic_Layer2"));

  created = false;
  EXPECT_EQ(BKE_paint_mesh_material_color_attribute_ensure_named(
                mesh, "PBR_Metallic_Layer2", &created),
            MaterialPaintAttributeStatus::Ok);
  EXPECT_FALSE(created);
}

TEST_F(PaintMaterialChannelTest, EnsureMaterialColorAttributeNamedDoesNotTouchActiveColor)
{
  /* Regression test for the §1b fix: creating a layer attribute must never make it the mesh's
   * active/default color attribute - that would fight over a single mesh-wide flag every time a
   * new layer is created. */
  Object *ob = add_mesh_object("Mesh");
  Mesh &mesh = *id_cast<Mesh *>(ob->data);
  bool created = false;
  EXPECT_EQ(BKE_paint_mesh_material_color_attribute_ensure_named(
                mesh, "PBR_Metallic_Layer2", &created),
            MaterialPaintAttributeStatus::Ok);
  EXPECT_TRUE(created);
  EXPECT_NE(BKE_id_attributes_active_color_name(&mesh.id), "PBR_Metallic_Layer2");
}

TEST_F(PaintMaterialChannelTest, EnsureMaterialColorAttributeNamedRejectsIncompatibleType)
{
  Object *ob = add_mesh_object("Mesh");
  Mesh &mesh = *id_cast<Mesh *>(ob->data);
  bke::MutableAttributeAccessor attrs = mesh.attributes_for_write();
  attrs.add<float>("PBR_Metallic_Layer2", bke::AttrDomain::Point, bke::AttributeInitDefaultValue());

  bool created = false;
  EXPECT_EQ(BKE_paint_mesh_material_color_attribute_ensure_named(
                mesh, "PBR_Metallic_Layer2", &created),
            MaterialPaintAttributeStatus::TypeMismatch);
  EXPECT_FALSE(created);
}

TEST_F(PaintMaterialChannelTest, EnsureMaterialAttributeReportsConflicts)
{
  Object *ob = add_mesh_object("ScalarMesh");
  Mesh &mesh = *id_cast<Mesh *>(ob->data);

  bool created = false;
  EXPECT_EQ(BKE_paint_mesh_material_attribute_ensure(mesh, "material_metallic", &created),
            MaterialPaintAttributeStatus::Ok);
  EXPECT_TRUE(created);

  created = false;
  EXPECT_EQ(BKE_paint_mesh_material_attribute_ensure(mesh, "material_metallic", &created),
            MaterialPaintAttributeStatus::Ok);
  EXPECT_FALSE(created);

  /* An unconfigured Custom channel must be reported rather than creating a nameless attribute. */
  EXPECT_EQ(BKE_paint_mesh_material_attribute_ensure(mesh, "", &created),
            MaterialPaintAttributeStatus::InvalidName);

  /* A name taken by an incompatible attribute is reported, not silently painted into. */
  mesh.attributes_for_write().add<int>(
      "occupied", bke::AttrDomain::Face, bke::AttributeInitDefaultValue());
  EXPECT_EQ(BKE_paint_mesh_material_attribute_ensure(mesh, "occupied", &created),
            MaterialPaintAttributeStatus::TypeMismatch);
}

TEST_F(PaintMaterialChannelTest, face_active_slot_routing)
{
  Object *ob = add_mesh_object("MultiMatOb");
  add_material_with_principled(*ob, "MatA");
  Material *ma_b = BKE_material_add(bmain, "MatB");
  BKE_object_material_assign(bmain, ob, ma_b, 2, BKE_MAT_ASSIGN_OBJECT);

  ob->actcol = 1;
  EXPECT_TRUE(BKE_paint_material_face_matches_active_slot(*ob, 0));
  EXPECT_FALSE(BKE_paint_material_face_matches_active_slot(*ob, 1));

  ob->actcol = 2;
  EXPECT_FALSE(BKE_paint_material_face_matches_active_slot(*ob, 0));
  EXPECT_TRUE(BKE_paint_material_face_matches_active_slot(*ob, 1));

  /* Single-slot objects skip per-face filtering. */
  Object *single = add_mesh_object("SingleMatOb");
  add_material_with_principled(*single, "OnlyMat");
  EXPECT_TRUE(BKE_paint_material_face_matches_active_slot(*single, 0));
  EXPECT_TRUE(BKE_paint_material_face_matches_active_slot(*single, 1));
}

TEST_F(PaintMaterialChannelTest, principled_normal_map_image_found)
{
  Object *ob = add_mesh_object("NormalMapOb");
  Material *ma = add_material_with_principled(*ob, "NormalMapMat");
  Image *image = add_image("NormalMap");
  bNodeTree &ntree = *ma->nodetree;

  bNode *principled = nullptr;
  for (bNode &node : ntree.nodes) {
    if (node.type_legacy == SH_NODE_BSDF_PRINCIPLED) {
      principled = &node;
      break;
    }
  }
  ASSERT_NE(principled, nullptr);

  bNode *tex = add_image_texture(ntree, *image);
  bNode *nor_map = bke::node_add_static_node(nullptr, ntree, SH_NODE_NORMAL_MAP);
  bke::node_add_link(ntree,
                     *tex,
                     *bke::node_find_socket(*tex, SOCK_OUT, "Color"_ustr),
                     *nor_map,
                     *bke::node_find_socket(*nor_map, SOCK_IN, "Color"_ustr));
  bke::node_add_link(ntree,
                     *nor_map,
                     *bke::node_find_socket(*nor_map, SOCK_OUT, "Normal"_ustr),
                     *principled,
                     *bke::node_find_socket(*principled, SOCK_IN, "Normal"_ustr));

  Image *resolved_image = nullptr;
  ImageUser *resolved_iuser = nullptr;
  EXPECT_TRUE(BKE_paint_principled_channel_image_get(
      *ob, PAINT_MATERIAL_CHANNEL_NORMAL, &resolved_image, &resolved_iuser));
  EXPECT_EQ(resolved_image, image);
  ASSERT_NE(resolved_iuser, nullptr);
  EXPECT_EQ(resolved_iuser, &static_cast<NodeTexImage *>(tex->storage)->iuser);
}

TEST_F(PaintMaterialChannelTest, cache_refresh_after_invalidate)
{
  Object *ob = add_mesh_object("InvalidateOb");
  Material *ma = add_material_with_principled(*ob, "InvalidateMat");
  Image *image_a = add_image("MapA");
  Image *image_b = add_image("MapB");
  bNodeTree &ntree = *ma->nodetree;

  bNode *principled = nullptr;
  for (bNode &node : ntree.nodes) {
    if (node.type_legacy == SH_NODE_BSDF_PRINCIPLED) {
      principled = &node;
      break;
    }
  }
  ASSERT_NE(principled, nullptr);

  bNode *tex = add_image_texture(ntree, *image_a);
  bke::node_add_link(ntree,
                     *tex,
                     *bke::node_find_socket(*tex, SOCK_OUT, "Color"_ustr),
                     *principled,
                     *bke::node_find_socket(*principled, SOCK_IN, "Metallic"_ustr));

  Image *resolved = nullptr;
  ImageUser *resolved_iuser = nullptr;
  EXPECT_TRUE(BKE_paint_principled_channel_image_get(
      *ob, PAINT_MATERIAL_CHANNEL_METALLIC, &resolved, &resolved_iuser));
  EXPECT_EQ(resolved, image_a);

  BKE_paint_material_channel_cache_invalidate(ma);
  tex->id = &image_b->id;

  EXPECT_TRUE(BKE_paint_principled_channel_image_get(
      *ob, PAINT_MATERIAL_CHANNEL_METALLIC, &resolved, &resolved_iuser));
  EXPECT_EQ(resolved, image_b);
}

TEST_F(PaintMaterialChannelTest, principled_image_target_follows_actcol)
{
  Object *ob = add_mesh_object("ActcolImageOb");
  Material *ma_a = add_material_with_principled(*ob, "ActcolMatA");
  Image *image_a = add_image("BaseColorA");
  Material *ma_b = BKE_material_add(bmain, "ActcolMatB");
  /* #BKE_material_add creates the embedded tree empty; the surface nodes are the caller's, as
   * in #add_material_with_principled. */
  bNode *principled_b = bke::node_add_static_node(
      nullptr, *ma_b->nodetree, SH_NODE_BSDF_PRINCIPLED);
  bNode *output_b = bke::node_add_static_node(nullptr, *ma_b->nodetree, SH_NODE_OUTPUT_MATERIAL);
  bke::node_add_link(*ma_b->nodetree,
                     *principled_b,
                     *bke::node_find_socket(*principled_b, SOCK_OUT, "BSDF"_ustr),
                     *output_b,
                     *bke::node_find_socket(*output_b, SOCK_IN, "Surface"_ustr));
  BKE_object_material_assign(bmain, ob, ma_b, 2, BKE_MAT_ASSIGN_OBJECT);
  Image *image_b = add_image("BaseColorB");

  auto link_base_color = [&](Material *ma, Image *image) {
    bNodeTree &ntree = *ma->nodetree;
    bNode *principled = nullptr;
    for (bNode &node : ntree.nodes) {
      if (node.type_legacy == SH_NODE_BSDF_PRINCIPLED) {
        principled = &node;
        break;
      }
    }
    ASSERT_NE(principled, nullptr);
    bNode *tex = add_image_texture(ntree, *image);
    bke::node_add_link(ntree,
                       *tex,
                       *bke::node_find_socket(*tex, SOCK_OUT, "Color"_ustr),
                       *principled,
                       *bke::node_find_socket(*principled, SOCK_IN, "Base Color"_ustr));
  };
  link_base_color(ma_a, image_a);
  link_base_color(ma_b, image_b);

  Image *resolved = nullptr;
  ImageUser *resolved_iuser = nullptr;

  ob->actcol = 1;
  EXPECT_TRUE(BKE_paint_principled_channel_image_get(
      *ob, PAINT_MATERIAL_CHANNEL_BASE_COLOR, &resolved, &resolved_iuser));
  EXPECT_EQ(resolved, image_a);

  ob->actcol = 2;
  EXPECT_TRUE(BKE_paint_principled_channel_image_get(
      *ob, PAINT_MATERIAL_CHANNEL_BASE_COLOR, &resolved, &resolved_iuser));
  EXPECT_EQ(resolved, image_b);
}

TEST(material_paint_value_ramp_math, gradient_mode)
{
  EXPECT_EQ(BKE_paint_material_value_gradient_mode(0.0f, 1.0f),
            MaterialPaintValueGradientMode::Unipolar);
  EXPECT_EQ(BKE_paint_material_value_gradient_mode(-1.0f, 1.0f),
            MaterialPaintValueGradientMode::Bipolar);
}

TEST(material_paint_value_ramp_math, unipolar_endpoints)
{
  float rgb[3];
  BKE_paint_material_value_gradient_color(0.0f, 1.0f, 0.0f, rgb);
  EXPECT_FLOAT_EQ(rgb[0], 0.0f);
  EXPECT_FLOAT_EQ(rgb[1], 0.0f);
  EXPECT_FLOAT_EQ(rgb[2], 0.0f);
  BKE_paint_material_value_gradient_color(0.0f, 1.0f, 1.0f, rgb);
  EXPECT_FLOAT_EQ(rgb[0], 1.0f);
  EXPECT_FLOAT_EQ(rgb[1], 1.0f);
  EXPECT_FLOAT_EQ(rgb[2], 1.0f);
}

TEST(material_paint_value_ramp_math, bipolar_center_black)
{
  float rgb[3];
  BKE_paint_material_value_gradient_color(-1.0f, 1.0f, 0.5f, rgb);
  EXPECT_FLOAT_EQ(rgb[0], 0.0f);
  EXPECT_FLOAT_EQ(rgb[1], 0.0f);
  EXPECT_FLOAT_EQ(rgb[2], 0.0f);
  BKE_paint_material_value_gradient_color(-1.0f, 1.0f, 0.0f, rgb);
  EXPECT_FLOAT_EQ(rgb[0], 1.0f);
  BKE_paint_material_value_gradient_color(-1.0f, 1.0f, 1.0f, rgb);
  EXPECT_FLOAT_EQ(rgb[0], 1.0f);
}

TEST(material_paint_value_ramp_math, t_value_roundtrip)
{
  EXPECT_FLOAT_EQ(BKE_paint_material_value_from_t(0.0f, 1.0f, 0.25f), 0.25f);
  EXPECT_FLOAT_EQ(BKE_paint_material_t_from_value(0.0f, 1.0f, 0.25f), 0.25f);
  EXPECT_FLOAT_EQ(BKE_paint_material_value_from_t(-1.0f, 1.0f, 0.5f), 0.0f);
  EXPECT_FLOAT_EQ(BKE_paint_material_t_from_value(-1.0f, 1.0f, 0.0f), 0.5f);
}

TEST(material_paint_value_ramp_math, invert_mirror)
{
  EXPECT_FLOAT_EQ(BKE_paint_material_value_invert(0.0f, 1.0f, 0.25f), 0.75f);
  EXPECT_FLOAT_EQ(BKE_paint_material_value_invert(-1.0f, 1.0f, -0.3f), 0.3f);
  EXPECT_FLOAT_EQ(BKE_paint_material_value_invert(-1.0f, 1.0f, 0.0f), 0.0f);
}

TEST(material_paint_channel, height_descriptor)
{
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
      PAINT_MATERIAL_CHANNEL_HEIGHT);
  EXPECT_STREQ(info.ui_name, "Height");
  EXPECT_STREQ(info.attribute_name, "material_height");
  EXPECT_EQ(info.socket_name, nullptr);
  /* Authored relief is signed; storage is the encode/decode pair's business. */
  EXPECT_FLOAT_EQ(info.value_min, -1.0f);
  EXPECT_FLOAT_EQ(info.value_max, 1.0f);
  EXPECT_FLOAT_EQ(info.stored_bias, PAINT_HEIGHT_NEUTRAL);
  EXPECT_FLOAT_EQ(info.stored_scale, 0.5f);
  EXPECT_EQ(BKE_paint_material_value_gradient_mode(info.value_min, info.value_max),
            MaterialPaintValueGradientMode::Bipolar);
  EXPECT_FALSE(info.is_color);
  EXPECT_EQ(BKE_paint_material_channels().size(), PAINT_MATERIAL_CHANNEL_NUM);
}

TEST(material_paint_channel, height_encode_decode_round_trip)
{
  /* relief -1..1 maps to stored 0..1 around the neutral. */
  EXPECT_FLOAT_EQ(BKE_paint_material_channel_value_encode(PAINT_MATERIAL_CHANNEL_HEIGHT, -1.0f),
                  0.0f);
  EXPECT_FLOAT_EQ(BKE_paint_material_channel_value_encode(PAINT_MATERIAL_CHANNEL_HEIGHT, 0.0f),
                  PAINT_HEIGHT_NEUTRAL);
  EXPECT_FLOAT_EQ(BKE_paint_material_channel_value_encode(PAINT_MATERIAL_CHANNEL_HEIGHT, 1.0f),
                  1.0f);
  for (const float relief : {-1.0f, -0.5f, -0.1f, 0.0f, 0.25f, 0.9f, 1.0f}) {
    EXPECT_NEAR(BKE_paint_material_channel_value_decode(
                    PAINT_MATERIAL_CHANNEL_HEIGHT,
                    BKE_paint_material_channel_value_encode(PAINT_MATERIAL_CHANNEL_HEIGHT, relief)),
                relief,
                1e-6f);
  }
}

TEST(material_paint_channel, height_encode_clamps_to_the_authored_range)
{
  /* Out-of-range input is stopped at the single encode seam, not in each consumer. */
  EXPECT_FLOAT_EQ(BKE_paint_material_channel_value_encode(PAINT_MATERIAL_CHANNEL_HEIGHT, -3.0f),
                  0.0f);
  EXPECT_FLOAT_EQ(BKE_paint_material_channel_value_encode(PAINT_MATERIAL_CHANNEL_HEIGHT, 4.0f),
                  1.0f);
}

TEST(material_paint_channel, unsigned_channels_encode_as_the_identity)
{
  /* An identity channel passes through untouched: its caller already clamped to the right range
   * (Custom's range lives per scene, so the descriptor range must not narrow it). */
  EXPECT_FLOAT_EQ(BKE_paint_material_channel_value_encode(PAINT_MATERIAL_CHANNEL_ROUGHNESS, 0.3f),
                  0.3f);
  EXPECT_FLOAT_EQ(BKE_paint_material_channel_value_encode(PAINT_MATERIAL_CHANNEL_ROUGHNESS, 3.0f),
                  3.0f);
  EXPECT_FLOAT_EQ(BKE_paint_material_channel_value_decode(PAINT_MATERIAL_CHANNEL_ROUGHNESS, 0.3f),
                  0.3f);
}

TEST(material_paint_channel, height_from_attribute_name)
{
  EXPECT_EQ(BKE_paint_material_channel_from_attribute_name("material_height"),
            PAINT_MATERIAL_CHANNEL_HEIGHT);
}

TEST(material_paint_channel, height_default_value)
{
  /* The neutral the layered stack blends around, so a fresh map starts flat and the eraser
   * flattens back to it rather than carving down to zero. */
  EXPECT_FLOAT_EQ(BKE_paint_material_channel_default_value(PAINT_MATERIAL_CHANNEL_HEIGHT), 0.5f);
}

TEST(material_paint_channel, alpha_descriptor)
{
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
      PAINT_MATERIAL_CHANNEL_ALPHA);
  EXPECT_STREQ(info.ui_name, "Alpha");
  EXPECT_STREQ(info.attribute_name, "material_alpha");
  EXPECT_STREQ(info.socket_name, "Alpha");
  EXPECT_FLOAT_EQ(info.value_min, 0.0f);
  EXPECT_FLOAT_EQ(info.value_max, 1.0f);
  EXPECT_FALSE(info.is_color);
}

TEST(material_paint_channel, alpha_default_value)
{
  EXPECT_FLOAT_EQ(BKE_paint_material_channel_default_value(PAINT_MATERIAL_CHANNEL_ALPHA), 1.0f);
}

TEST(material_paint_channel, ao_descriptor)
{
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
      PAINT_MATERIAL_CHANNEL_AO);
  EXPECT_STREQ(info.ui_name, "AO");
  EXPECT_STREQ(info.attribute_name, "material_ao");
  EXPECT_EQ(info.socket_name, nullptr);
  EXPECT_FLOAT_EQ(info.value_min, 0.0f);
  EXPECT_FLOAT_EQ(info.value_max, 1.0f);
  EXPECT_FALSE(info.is_color);
}

TEST(material_paint_channel, ao_default_value)
{
  EXPECT_FLOAT_EQ(BKE_paint_material_channel_default_value(PAINT_MATERIAL_CHANNEL_AO), 1.0f);
}

TEST(material_paint_channel, emission_descriptor)
{
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
      PAINT_MATERIAL_CHANNEL_EMISSION);
  EXPECT_STREQ(info.ui_name, "Emission");
  EXPECT_STREQ(info.attribute_name, "material_emission");
  EXPECT_STREQ(info.socket_name, "Emission Color");
  EXPECT_FLOAT_EQ(info.value_min, 0.0f);
  EXPECT_FLOAT_EQ(info.value_max, 1.0f);
  EXPECT_TRUE(info.is_color);
}

TEST(material_paint_channel, emission_default_value)
{
  EXPECT_FLOAT_EQ(BKE_paint_material_channel_default_value(PAINT_MATERIAL_CHANNEL_EMISSION), 0.0f);
}

/**
 * The eight channels after Emission are map-only Principled inputs: the same rule the earlier
 * channels follow, checked against the socket names the Principled declaration uses, because a
 * typo there reads as a channel that simply never has a map.
 */
TEST(material_paint_channel, principled_extension_descriptors)
{
  struct Expected {
    eMaterialPaintChannel channel;
    const char *socket_name;
    const char *attribute_name;
    bool is_color;
    float default_value;
  };
  static const Expected expected[] = {
      {PAINT_MATERIAL_CHANNEL_EMISSION_STRENGTH,
       "Emission Strength",
       "material_emission_strength",
       false,
       0.0f},
      {PAINT_MATERIAL_CHANNEL_TRANSMISSION,
       "Transmission Weight",
       "material_transmission",
       false,
       0.0f},
      {PAINT_MATERIAL_CHANNEL_SUBSURFACE,
       "Subsurface Weight",
       "material_subsurface",
       false,
       0.0f},
      {PAINT_MATERIAL_CHANNEL_COAT, "Coat Weight", "material_coat", false, 0.0f},
      {PAINT_MATERIAL_CHANNEL_COAT_ROUGHNESS,
       "Coat Roughness",
       "material_coat_roughness",
       false,
       0.03f},
      {PAINT_MATERIAL_CHANNEL_SHEEN, "Sheen Weight", "material_sheen", false, 0.0f},
      {PAINT_MATERIAL_CHANNEL_SPECULAR_TINT,
       "Specular Tint",
       "material_specular_tint",
       true,
       1.0f},
      {PAINT_MATERIAL_CHANNEL_ANISOTROPIC,
       "Anisotropic",
       "material_anisotropic",
       false,
       0.0f},
  };
  for (const Expected &want : expected) {
    const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(want.channel);
    EXPECT_EQ(info.channel, want.channel);
    EXPECT_STREQ(info.socket_name, want.socket_name);
    EXPECT_STREQ(info.attribute_name, want.attribute_name);
    EXPECT_EQ(info.is_color, want.is_color);
    /* Map-only: the vertex canvas neither creates nor paints these. */
    EXPECT_FALSE(info.supports_vertex_paint);
    EXPECT_TRUE(info.supports_image_paint);
    EXPECT_TRUE(info.stores_image());
    EXPECT_FALSE(info.supports_layer_paint);
    /* A factor of the Principled is a continuous quantity a generator ramps through; a colour of
     * it stays a byte texture like the material's other colour maps. */
    EXPECT_EQ(info.bake_float, !want.is_color);
    EXPECT_FALSE(info.map_float);
    /* Direct storage, unlike Height's encoded relief. */
    EXPECT_FLOAT_EQ(info.stored_bias, 0.0f);
    EXPECT_FLOAT_EQ(info.stored_scale, 1.0f);
    EXPECT_FLOAT_EQ(info.value_min, 0.0f);
    EXPECT_FLOAT_EQ(info.value_max, 1.0f);
    EXPECT_FLOAT_EQ(BKE_paint_material_channel_default_value(want.channel), want.default_value);
    /* The encode of a channel's own default is inside its range. */
    EXPECT_FLOAT_EQ(BKE_paint_material_channel_value_encode(
                        want.channel, BKE_paint_material_channel_default_value(want.channel)),
                    want.default_value);
  }
}

/** The new channels are outside both visibility defaults, so an existing file shows what it showed. */
TEST(material_paint_channel, principled_extensions_are_not_visible_by_default)
{
  EXPECT_EQ(PAINT_MATERIAL_CHANNELS_VISIBLE_DEFAULT & (1 << PAINT_MATERIAL_CHANNEL_COAT), 0);
  EXPECT_EQ(PAINT_MATERIAL_CHANNELS_SHADER_VISIBLE_DEFAULT &
                (1 << PAINT_MATERIAL_CHANNEL_TRANSMISSION),
            0);
  /* Every channel still has a bit in the "show all" mask. */
  for (const int channel : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
    EXPECT_NE(PAINT_MATERIAL_CHANNELS_VISIBLE_ALL & (1 << channel), 0);
  }
}

TEST(material_paint_channel, brush_channel_defaults_are_the_channel_defaults)
{
  /* A fresh brush starts each new channel at the value the composite also treats as neutral. */
  BrushMaterialPaint *settings = BKE_brush_material_paint_create_default();
  for (const int channel : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
    if (channel < PAINT_MATERIAL_CHANNEL_EMISSION_STRENGTH) {
      continue;
    }
    const BrushMaterialPaintChannel &brush_channel = settings->channels[channel];
    EXPECT_EQ(brush_channel.use, 0);
    EXPECT_FLOAT_EQ(brush_channel.value[0],
                    BKE_paint_material_channel_default_value(eMaterialPaintChannel(channel)));
  }
  MEM_delete(settings);
}

TEST_F(PaintMaterialChannelTest, source_mtex_defaults)
{
  Brush *brush = BKE_brush_add(bmain, "SourceDefaults", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush);

  for (const int i : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
    const MTex &mtex = brush->material_paint->channels[i].source_mtex;
    /* A zeroed MTex would sample nothing: size 0 collapses the texture and map mode 0 is not a
     * valid brush mapping. The in-class DNA initializers must survive brush creation. */
    EXPECT_EQ(mtex.tex, nullptr);
    EXPECT_EQ(mtex.brush_map_mode, MTEX_MAP_MODE_VIEW);
    EXPECT_FLOAT_EQ(mtex.size[0], 1.0f);
    EXPECT_FLOAT_EQ(mtex.size[1], 1.0f);
    EXPECT_FLOAT_EQ(mtex.size[2], 1.0f);
  }
}

TEST_F(PaintMaterialChannelTest, source_image_set_does_not_mutate_shared_tex)
{
  Brush *brush = BKE_brush_add(bmain, "SharedSourceBrush", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush);
  Brush *other = BKE_brush_add(bmain, "SharedSourceOther", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(other);

  Image *image_a = add_image("SharedSourceA");
  Image *image_b = add_image("SharedSourceB");
  Tex *tex = BKE_texture_add(bmain, "SharedSourceTex");
  tex->type = TEX_IMAGE;
  tex->ima = image_a;
  id_us_plus(&image_a->id);

  BrushMaterialPaintChannel &channel =
      brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR];
  channel.source_mtex.tex = tex;
  id_us_plus(&tex->id);
  channel.source_mtex.size[0] = 2.0f;
  channel.source_mtex.ofs[0] = 0.25f;
  channel.source_mtex.rot = 0.5f;
  channel.source_mtex.brush_map_mode = MTEX_MAP_MODE_AREA;
  channel.source_mtex.random_angle = 0.75f;

  /* A second owner makes the Tex shared: assigning an image must duplicate it instead of editing
   * the texture the other brush still reads. */
  other->material_paint->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].source_mtex.tex = tex;
  id_us_plus(&tex->id);
  ASSERT_GT(ID_REAL_USERS(&tex->id), 1);

  PointerRNA channel_ptr = RNA_pointer_create_discrete(
      &brush->id, RNA_BrushMaterialPaintChannel, &channel);
  RNA_pointer_set(&channel_ptr, "source_image", RNA_id_pointer_create(&image_b->id));

  EXPECT_EQ(tex->ima, image_a) << "the shared Tex must keep its image";
  ASSERT_NE(channel.source_mtex.tex, tex);
  EXPECT_EQ(channel.source_mtex.tex->ima, image_b);
  EXPECT_EQ(other->material_paint->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].source_mtex.tex,
            tex);

  /* The replacement inherits the slot's mapping instead of resetting it. */
  EXPECT_FLOAT_EQ(channel.source_mtex.size[0], 2.0f);
  EXPECT_FLOAT_EQ(channel.source_mtex.ofs[0], 0.25f);
  EXPECT_FLOAT_EQ(channel.source_mtex.rot, 0.5f);
  EXPECT_EQ(channel.source_mtex.brush_map_mode, MTEX_MAP_MODE_AREA);
  EXPECT_FLOAT_EQ(channel.source_mtex.random_angle, 0.75f);
}

TEST_F(PaintMaterialChannelTest, source_image_clear_keeps_shared_tex_image)
{
  Brush *brush = BKE_brush_add(bmain, "ClearSharedBrush", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush);
  Brush *other = BKE_brush_add(bmain, "ClearSharedOther", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(other);

  Image *image_a = add_image("ClearSharedA");
  Tex *tex = BKE_texture_add(bmain, "ClearSharedTex");
  tex->type = TEX_IMAGE;
  tex->ima = image_a;
  id_us_plus(&image_a->id);

  BrushMaterialPaintChannel &channel =
      brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR];
  channel.source_mtex.tex = tex;
  id_us_plus(&tex->id);
  other->material_paint->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].source_mtex.tex = tex;
  id_us_plus(&tex->id);
  ASSERT_GT(ID_REAL_USERS(&tex->id), 1);

  PointerRNA channel_ptr = RNA_pointer_create_discrete(
      &brush->id, RNA_BrushMaterialPaintChannel, &channel);
  RNA_pointer_set(&channel_ptr, "source_image", PointerRNA_NULL);

  /* Only this brush lets go: the other owner (a copied brush or a Curve Patch snapshot) still
   * reads the Tex, so its image must survive the clear. */
  EXPECT_EQ(channel.source_mtex.tex, nullptr);
  EXPECT_EQ(tex->ima, image_a) << "the shared Tex must keep its image";
  EXPECT_EQ(other->material_paint->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].source_mtex.tex,
            tex);
}

TEST_F(PaintMaterialChannelTest, source_image_clear_releases_unshared_tex_image)
{
  Brush *brush = BKE_brush_add(bmain, "ClearSoleBrush", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush);

  Image *image_a = add_image("ClearSoleA");
  Tex *tex = BKE_texture_add(bmain, "ClearSoleTex");
  tex->type = TEX_IMAGE;
  tex->ima = image_a;
  id_us_plus(&image_a->id);
  const int image_users_before = image_a->id.us;

  /* The Tex's creation user is the channel's own reference: it is the sole real user. */
  BrushMaterialPaintChannel &channel =
      brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR];
  channel.source_mtex.tex = tex;
  ASSERT_EQ(ID_REAL_USERS(&tex->id), 1);

  PointerRNA channel_ptr = RNA_pointer_create_discrete(
      &brush->id, RNA_BrushMaterialPaintChannel, &channel);
  RNA_pointer_set(&channel_ptr, "source_image", PointerRNA_NULL);

  EXPECT_EQ(channel.source_mtex.tex, nullptr);
  /* The orphaned Tex is not freed by the user-count drop alone, so its release is observable. */
  EXPECT_EQ(tex->ima, nullptr);
  EXPECT_EQ(image_a->id.us, image_users_before - 1);
}

TEST_F(PaintMaterialChannelTest, normal_from_sample_flat)
{
  /* #8080FF, the neutral tangent normal stored by every normal map. */
  const float rgb[3] = {0.5f, 0.5f, 1.0f};
  float normal[3];
  EXPECT_TRUE(BKE_paint_material_normal_from_sample(rgb, normal));
  EXPECT_NEAR(normal[0], 0.0f, 1e-5f);
  EXPECT_NEAR(normal[1], 0.0f, 1e-5f);
  EXPECT_NEAR(normal[2], 1.0f, 1e-5f);
}

TEST_F(PaintMaterialChannelTest, normal_from_sample_is_normalized)
{
  /* An off-axis sample whose unpacked vector is not unit length. */
  const float rgb[3] = {1.0f, 1.0f, 1.0f};
  float normal[3];
  EXPECT_TRUE(BKE_paint_material_normal_from_sample(rgb, normal));
  EXPECT_NEAR(len_v3(normal), 1.0f, 1e-5f);
}

TEST_F(PaintMaterialChannelTest, normal_from_sample_degenerate_rejected)
{
  /* Mid gray unpacks to the zero vector; normalizing it would produce NaN, so callers must be
   * told to fall back to the channel's slider value instead. */
  const float rgb[3] = {0.5f, 0.5f, 0.5f};
  float normal[3];
  EXPECT_FALSE(BKE_paint_material_normal_from_sample(rgb, normal));
}

TEST_F(PaintMaterialChannelTest, channel_has_source_follows_tex_pointer)
{
  Brush *brush = BKE_brush_add(bmain, "HasSource", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush);
  BrushMaterialPaintChannel &channel =
      brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS];

  EXPECT_FALSE(BKE_paint_material_channel_has_source(channel));

  Tex *tex = BKE_texture_add(bmain, "SourceTex");
  tex->type = TEX_IMAGE;
  channel.source_mtex.tex = tex;
  EXPECT_TRUE(BKE_paint_material_channel_has_source(channel));

  channel.source_mtex.tex = nullptr;
  EXPECT_FALSE(BKE_paint_material_channel_has_source(channel));
}

TEST_F(PaintMaterialChannelTest, preview_mtex_prefers_base_color_then_alpha)
{
  PaintModeSettings mode_settings{};
  const int visible_channels = paint_material_channel_test_default_visibility();
  BrushMaterialPaint brush_paint{};
  Tex *base_tex = BKE_texture_add(bmain, "PreviewBase");
  Tex *alpha_tex = BKE_texture_add(bmain, "PreviewAlpha");
  Tex *metallic_tex = BKE_texture_add(bmain, "PreviewMetallic");
  Tex *normal_tex = BKE_texture_add(bmain, "PreviewNormal");

  brush_paint.channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].use = 1;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].source_mtex.tex = base_tex;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_ALPHA].use = 1;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_ALPHA].source_mtex.tex = alpha_tex;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_METALLIC].use = 1;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_METALLIC].source_mtex.tex = metallic_tex;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_NORMAL].use = 1;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_NORMAL].source_mtex.tex = normal_tex;

  MTex preview{};
  EXPECT_TRUE(BKE_paint_material_preview_mtex_get(brush_paint, mode_settings, visible_channels, preview));
  EXPECT_EQ(preview.tex, base_tex);

  brush_paint.channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].use = 0;
  EXPECT_TRUE(BKE_paint_material_preview_mtex_get(brush_paint, mode_settings, visible_channels, preview));
  EXPECT_EQ(preview.tex, alpha_tex);

  brush_paint.channels[PAINT_MATERIAL_CHANNEL_ALPHA].use = 0;
  EXPECT_TRUE(BKE_paint_material_preview_mtex_get(brush_paint, mode_settings, visible_channels, preview));
  EXPECT_EQ(preview.tex, metallic_tex);

  brush_paint.channels[PAINT_MATERIAL_CHANNEL_METALLIC].use = 0;
  EXPECT_TRUE(BKE_paint_material_preview_mtex_get(brush_paint, mode_settings, visible_channels, preview));
  EXPECT_EQ(preview.tex, normal_tex);
}

TEST_F(PaintMaterialChannelTest, preview_mtex_normal_is_last)
{
  PaintModeSettings mode_settings{};
  const int visible_channels = paint_material_channel_test_default_visibility();
  BrushMaterialPaint brush_paint{};
  Tex *roughness_tex = BKE_texture_add(bmain, "PreviewRoughnessLast");
  Tex *normal_tex = BKE_texture_add(bmain, "PreviewNormalLast");

  brush_paint.channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].use = 1;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].source_mtex.tex = roughness_tex;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_NORMAL].use = 1;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_NORMAL].source_mtex.tex = normal_tex;

  MTex preview{};
  EXPECT_TRUE(BKE_paint_material_preview_mtex_get(brush_paint, mode_settings, visible_channels, preview));
  EXPECT_EQ(preview.tex, roughness_tex);
}

TEST_F(PaintMaterialChannelTest, MaterialPaintCopyIsIndependent)
{
  Brush *brush = BKE_brush_add(bmain, "CopySource", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush);
  Image *image = add_image("SourceTex");
  Tex *tex = BKE_texture_add(bmain, "SourceTexWrapper");
  tex->type = TEX_IMAGE;
  tex->ima = image;
  id_us_plus(&image->id);
  brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].source_mtex.tex = tex;
  id_us_plus(&tex->id);
  const int tex_users_before = tex->id.us;

  BrushMaterialPaint *copy = BKE_brush_material_paint_copy(*brush->material_paint, 0);

  ASSERT_NE(copy, nullptr);
  EXPECT_EQ(copy->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].source_mtex.tex, tex);
  EXPECT_EQ(tex->id.us, tex_users_before + 1) << "copy must take its own counted reference";

  /* Mutating the copy's channel pointer must not affect the source's. The reference the copy
   * held is released by hand here, standing in for the owning ID's unlink pass - freeing the
   * copy deliberately does not touch user counts. */
  copy->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].source_mtex.tex = nullptr;
  id_us_min(&tex->id);
  EXPECT_EQ(brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].source_mtex.tex,
            tex);

  BKE_brush_material_paint_free(copy);
  EXPECT_EQ(tex->id.us, tex_users_before);
}

TEST_F(PaintMaterialChannelTest, MaterialPaintCopyWithoutRefcountSkipsUserCounts)
{
  Brush *brush = BKE_brush_add(bmain, "NoRefcountSource", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush);
  Image *image = add_image("NoRefcountTex");
  Tex *tex = BKE_texture_add(bmain, "NoRefcountTexWrapper");
  tex->type = TEX_IMAGE;
  tex->ima = image;
  id_us_plus(&image->id);
  brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].source_mtex.tex = tex;
  id_us_plus(&tex->id);
  const int tex_users_before = tex->id.us;

  /* Copies made for evaluated/no-main data must not touch user counts, or every depsgraph
   * evaluation of the scene would inflate them. */
  BrushMaterialPaint *copy = BKE_brush_material_paint_copy(*brush->material_paint,
                                                           LIB_ID_CREATE_NO_USER_REFCOUNT);
  EXPECT_EQ(tex->id.us, tex_users_before);

  BKE_brush_material_paint_free(copy);
  EXPECT_EQ(tex->id.us, tex_users_before);
}

TEST_F(PaintMaterialChannelTest, MaterialPaintCopyIntoSwapsTexReferenceCounts)
{
  Brush *brush_a = BKE_brush_add(bmain, "SwapA", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush_a);
  Brush *brush_b = BKE_brush_add(bmain, "SwapB", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush_b);

  Image *image_a = add_image("TexA");
  Tex *tex_a = BKE_texture_add(bmain, "TexWrapperA");
  tex_a->type = TEX_IMAGE;
  tex_a->ima = image_a;
  id_us_plus(&image_a->id);
  brush_a->material_paint->channels[PAINT_MATERIAL_CHANNEL_METALLIC].source_mtex.tex = tex_a;
  id_us_plus(&tex_a->id);

  Image *image_b = add_image("TexB");
  Tex *tex_b = BKE_texture_add(bmain, "TexWrapperB");
  tex_b->type = TEX_IMAGE;
  tex_b->ima = image_b;
  id_us_plus(&image_b->id);
  brush_b->material_paint->channels[PAINT_MATERIAL_CHANNEL_METALLIC].source_mtex.tex = tex_b;
  id_us_plus(&tex_b->id);

  const int tex_a_users_before = tex_a->id.us;
  const int tex_b_users_before = tex_b->id.us;

  /* dst (brush_a's material_paint, currently referencing tex_a) adopts src's (tex_b). */
  BKE_brush_material_paint_copy_into(*brush_a->material_paint, *brush_b->material_paint);

  EXPECT_EQ(brush_a->material_paint->channels[PAINT_MATERIAL_CHANNEL_METALLIC].source_mtex.tex,
            tex_b);
  EXPECT_EQ(tex_b->id.us, tex_b_users_before + 1) << "dst now also references tex_b";
  EXPECT_EQ(tex_a->id.us, tex_a_users_before - 1) << "dst dropped its reference to tex_a";
}

TEST_F(PaintMaterialChannelTest, MaterialPaintCopyIntoSelfAssignIsNoOp)
{
  Brush *brush = BKE_brush_add(bmain, "SelfAssign", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush);
  Image *image = add_image("SelfTex");
  Tex *tex = BKE_texture_add(bmain, "SelfTexWrapper");
  tex->type = TEX_IMAGE;
  tex->ima = image;
  id_us_plus(&image->id);
  brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].source_mtex.tex = tex;
  id_us_plus(&tex->id);
  const int tex_users_before = tex->id.us;

  BKE_brush_material_paint_copy_into(*brush->material_paint, *brush->material_paint);

  EXPECT_EQ(brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].source_mtex.tex,
            tex);
  EXPECT_EQ(tex->id.us, tex_users_before) << "self-assign must not double-count or drop";
}

TEST_F(PaintMaterialChannelTest, MaterialPaintCopyDeepCopiesCorrection)
{
  Brush *brush = BKE_brush_add(bmain, "CorrectionCopy", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush);
  BrushMaterialPaint &source = *brush->material_paint;
  BrushMaterialPaintCorrection &source_correction = ensure_correction(
      source, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  source_correction.flag |= BRUSH_MATERIAL_PAINT_CORRECTION_LEVELS;
  source_correction.levels_in_white = 0.5f;
  source_correction.flag |= BRUSH_MATERIAL_PAINT_CORRECTION_HSV;
  source_correction.hsv_value = 0.75f;
  source_correction.flag |= BRUSH_MATERIAL_PAINT_CORRECTION_INVERT;

  BrushMaterialPaint *copy = BKE_brush_material_paint_copy(source, 0);

  const BrushMaterialPaintCorrection *copy_correction =
      copy->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].correction;
  ASSERT_NE(copy_correction, nullptr);
  ASSERT_NE(copy_correction, &source_correction) << "the copy must own its correction";
  EXPECT_TRUE(copy_correction->flag & BRUSH_MATERIAL_PAINT_CORRECTION_LEVELS);
  EXPECT_FLOAT_EQ(copy_correction->levels_in_white, 0.5f);
  EXPECT_FLOAT_EQ(copy_correction->hsv_value, 0.75f);
  EXPECT_TRUE(copy_correction->flag & BRUSH_MATERIAL_PAINT_CORRECTION_INVERT);

  copy->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].correction->flag &=
      short(~BRUSH_MATERIAL_PAINT_CORRECTION_INVERT);
  EXPECT_TRUE(source.channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].correction->flag &
              BRUSH_MATERIAL_PAINT_CORRECTION_INVERT)
      << "mutating the copy must not touch the source";

  BKE_brush_material_paint_free(copy);
}

TEST_F(PaintMaterialChannelTest, MaterialPaintCopyIntoDeepCopiesCorrection)
{
  Brush *brush_a = BKE_brush_add(bmain, "CorrectionIntoA", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush_a);
  Brush *brush_b = BKE_brush_add(bmain, "CorrectionIntoB", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush_b);

  BrushMaterialPaintCorrection &correction_a = ensure_correction(
      *brush_a->material_paint, PAINT_MATERIAL_CHANNEL_ROUGHNESS);
  correction_a.levels_in_black = 0.1f;
  BrushMaterialPaintCorrection &correction_b = ensure_correction(
      *brush_b->material_paint, PAINT_MATERIAL_CHANNEL_ROUGHNESS);
  correction_b.levels_in_black = 0.4f;

  BKE_brush_material_paint_copy_into(*brush_a->material_paint, *brush_b->material_paint);

  const BrushMaterialPaintCorrection *dst =
      brush_a->material_paint->channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].correction;
  const BrushMaterialPaintCorrection *src =
      brush_b->material_paint->channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].correction;
  ASSERT_NE(dst, nullptr);
  ASSERT_NE(src, nullptr);
  ASSERT_NE(dst, src) << "copy_into must not alias the source's correction";
  EXPECT_FLOAT_EQ(dst->levels_in_black, 0.4f);

  brush_a->material_paint->channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].correction->flag |=
      BRUSH_MATERIAL_PAINT_CORRECTION_INVERT;
  EXPECT_FALSE(src->flag & BRUSH_MATERIAL_PAINT_CORRECTION_INVERT)
      << "mutating the destination must not touch the source";
}

TEST_F(PaintMaterialChannelTest, BrushIdCopyDeepCopiesCorrection)
{
  Brush *brush = BKE_brush_add(bmain, "CorrectionIdCopy", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush);
  BrushMaterialPaintCorrection &source_correction = ensure_correction(
      *brush->material_paint, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  source_correction.flag |= BRUSH_MATERIAL_PAINT_CORRECTION_INVERT;

  ID *copy_id = BKE_id_copy(bmain, &brush->id);
  ASSERT_NE(copy_id, nullptr);
  Brush *copy = reinterpret_cast<Brush *>(copy_id);
  ASSERT_NE(copy->material_paint, nullptr);
  const BrushMaterialPaintCorrection *copy_correction =
      copy->material_paint->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].correction;
  ASSERT_NE(copy_correction, nullptr);
  ASSERT_NE(copy_correction, &source_correction);
  EXPECT_TRUE(copy_correction->flag & BRUSH_MATERIAL_PAINT_CORRECTION_INVERT);

  copy->material_paint->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].correction->flag &=
      short(~BRUSH_MATERIAL_PAINT_CORRECTION_INVERT);
  EXPECT_TRUE(source_correction.flag & BRUSH_MATERIAL_PAINT_CORRECTION_INVERT);

  BKE_id_free(bmain, copy_id);
}

TEST_F(PaintMaterialChannelTest, ToolSettingsCopyDeepCopiesPresetList)
{
  Scene *scene = static_cast<Scene *>(BKE_id_new(bmain, ID_SCE, "PresetScene"));
  PaintMaterialBrushPreset *preset = MEM_new<PaintMaterialBrushPreset>(__func__);
  preset->local_name = BLI_strdup("TestBrush");
  preset->material_paint = MEM_new<BrushMaterialPaint>(__func__);
  BLI_addtail(&scene->toolsettings->paint_mode.material_paint_brush_presets, preset);

  ToolSettings *copy = BKE_toolsettings_copy(scene->toolsettings, 0);

  ASSERT_FALSE(copy->paint_mode.material_paint_brush_presets.is_empty());
  PaintMaterialBrushPreset &copied_preset = *copy->paint_mode.material_paint_brush_presets.begin();
  EXPECT_NE(&copied_preset, preset) << "must be a distinct node, not the same pointer";
  EXPECT_NE(copied_preset.local_name, preset->local_name)
      << "local_name must be a distinct allocation";
  EXPECT_STREQ(copied_preset.local_name, "TestBrush");
  EXPECT_NE(copied_preset.material_paint, preset->material_paint)
      << "material_paint must be a distinct allocation";

  BKE_toolsettings_free(copy);
  EXPECT_EQ(scene->toolsettings->paint_mode.material_paint_brush_presets.count(), 1);
  PaintMaterialBrushPreset &still_there =
      *scene->toolsettings->paint_mode.material_paint_brush_presets.begin();
  EXPECT_STREQ(still_there.local_name, "TestBrush");

  BKE_id_free(bmain, scene);
}

TEST_F(PaintMaterialChannelTest, PresetFindReturnsNullBeforeEnsure)
{
  Scene *scene = static_cast<Scene *>(BKE_id_new(bmain, ID_SCE, "FindScene"));
  Brush *brush = BKE_brush_add(bmain, "Unfound", OB_MODE_SCULPT);

  EXPECT_EQ(BKE_paint_material_brush_preset_find(*scene, *brush), nullptr);

  BKE_id_free(bmain, scene);
}

TEST_F(PaintMaterialChannelTest, PresetEnsureCreatesAndFindLocatesByLocalName)
{
  Scene *scene = static_cast<Scene *>(BKE_id_new(bmain, ID_SCE, "EnsureScene"));
  Brush *brush = BKE_brush_add(bmain, "LocalBrush", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush);
  brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_METALLIC].use = 1;

  PaintMaterialBrushPreset *created = BKE_paint_material_brush_preset_ensure(*scene, *brush);

  ASSERT_NE(created, nullptr);
  ASSERT_NE(created->material_paint, nullptr);
  EXPECT_TRUE(created->material_paint->channels[PAINT_MATERIAL_CHANNEL_METALLIC].use)
      << "ensure must seed a freshly created preset from the brush's current state";
  EXPECT_EQ(BKE_paint_material_brush_preset_find(*scene, *brush), created);

  EXPECT_EQ(BKE_paint_material_brush_preset_ensure(*scene, *brush), created);
  EXPECT_EQ(scene->toolsettings->paint_mode.material_paint_brush_presets.count(), 1);

  BKE_id_free(bmain, scene);
}

TEST_F(PaintMaterialChannelTest, PresetEnsureSeedsDefaultsWhenBrushHasNoMaterialPaintYet)
{
  Scene *scene = static_cast<Scene *>(BKE_id_new(bmain, ID_SCE, "DefaultsScene"));
  Brush *brush = BKE_brush_add(bmain, "NeverTouched", OB_MODE_SCULPT);
  ASSERT_EQ(brush->material_paint, nullptr);

  PaintMaterialBrushPreset *created = BKE_paint_material_brush_preset_ensure(*scene, *brush);

  ASSERT_NE(created, nullptr);
  ASSERT_NE(created->material_paint, nullptr)
      << "must seed from BKE_brush_material_paint_ensure's own defaults, not crash on null";

  BKE_id_free(bmain, scene);
}

TEST_F(PaintMaterialChannelTest, PresetKeyDoesNotCollideBetweenTwoLocalBrushes)
{
  Scene *scene = static_cast<Scene *>(BKE_id_new(bmain, ID_SCE, "CollisionScene"));
  Brush *brush_a = BKE_brush_add(bmain, "BrushA", OB_MODE_SCULPT);
  Brush *brush_b = BKE_brush_add(bmain, "BrushB", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush_a);
  BKE_brush_material_paint_ensure(brush_b);
  brush_a->material_paint->channels[PAINT_MATERIAL_CHANNEL_METALLIC].use = 1;
  brush_b->material_paint->channels[PAINT_MATERIAL_CHANNEL_METALLIC].use = 0;

  PaintMaterialBrushPreset *preset_a = BKE_paint_material_brush_preset_ensure(*scene, *brush_a);
  PaintMaterialBrushPreset *preset_b = BKE_paint_material_brush_preset_ensure(*scene, *brush_b);

  EXPECT_NE(preset_a, preset_b);
  EXPECT_TRUE(preset_a->material_paint->channels[PAINT_MATERIAL_CHANNEL_METALLIC].use);
  EXPECT_FALSE(preset_b->material_paint->channels[PAINT_MATERIAL_CHANNEL_METALLIC].use);

  BKE_id_free(bmain, scene);
}

TEST_F(PaintMaterialChannelTest, ApplyDoesNotCreateMaterialPaintWithoutPreset)
{
  Scene *scene = static_cast<Scene *>(BKE_id_new(bmain, ID_SCE, "NoPresetApplyScene"));
  Brush *brush = BKE_brush_add(bmain, "NeverOptedIn", OB_MODE_SCULPT);
  ASSERT_EQ(brush->material_paint, nullptr);

  BKE_paint_material_brush_preset_apply(*scene, *brush);

  EXPECT_EQ(brush->material_paint, nullptr)
      << "switching onto a brush must not opt it into PBR Paint";
  EXPECT_EQ(BKE_paint_material_brush_preset_find(*scene, *brush), nullptr);

  BKE_id_free(bmain, scene);
}

TEST_F(PaintMaterialChannelTest, ApplyCopiesPresetOntoBrush)
{
  Scene *scene = static_cast<Scene *>(BKE_id_new(bmain, ID_SCE, "ApplyScene"));
  Brush *brush = BKE_brush_add(bmain, "ApplyTarget", OB_MODE_SCULPT);
  PaintMaterialBrushPreset *preset = BKE_paint_material_brush_preset_ensure(*scene, *brush);
  preset->material_paint->channels[PAINT_MATERIAL_CHANNEL_NORMAL].use = 1;
  preset->material_paint->channels[PAINT_MATERIAL_CHANNEL_NORMAL].value[2] = 0.5f;

  BKE_brush_material_paint_ensure(brush);
  brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_NORMAL].use = 0;

  BKE_paint_material_brush_preset_apply(*scene, *brush);

  ASSERT_NE(brush->material_paint, nullptr);
  EXPECT_TRUE(brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_NORMAL].use);
  EXPECT_FLOAT_EQ(brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_NORMAL].value[2], 0.5f);

  BKE_id_free(bmain, scene);
}

TEST_F(PaintMaterialChannelTest, EnableAddedVisibleChannelsSetsUse)
{
  Scene *scene = static_cast<Scene *>(BKE_id_new(bmain, ID_SCE, "VisibleUseScene"));
  Sculpt *sculpt_data = MEM_new<Sculpt>(__func__);
  scene->toolsettings->sculpt = sculpt_data;
  sculpt_data->paint.runtime = MEM_new<bke::PaintRuntime>(__func__);
  Brush *brush = BKE_brush_add(bmain, "VisibleUseBrush", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush);
  brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_ALPHA].use = 0;
  sculpt_data->paint.brush = brush;

  BKE_paint_material_enable_added_visible_channels(sculpt_data->paint,
                                                   1 << PAINT_MATERIAL_CHANNEL_ALPHA);

  EXPECT_TRUE(brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_ALPHA].use);

  BKE_id_free(bmain, scene);
}

/**
 * Scene with a Sculpt/Image Paint pair on the Material canvas, each with its own brush, ready for
 * the brush-sync entry points.
 */
static Scene *paint_material_sync_test_scene_add(Main *bmain,
                                                 const char *name,
                                                 Brush **r_sculpt_brush,
                                                 Brush **r_image_brush)
{
  Scene *scene = static_cast<Scene *>(BKE_id_new(bmain, ID_SCE, name));
  ToolSettings *ts = scene->toolsettings;
  ts->paint_mode.canvas_source = PAINT_CANVAS_SOURCE_MATERIAL;

  Sculpt *sculpt_data = MEM_new<Sculpt>(__func__);
  ts->sculpt = sculpt_data;
  sculpt_data->paint.runtime = MEM_new<bke::PaintRuntime>(__func__);
  sculpt_data->paint.runtime->ob_mode = OB_MODE_SCULPT;
  if (ts->imapaint.paint.runtime == nullptr) {
    ts->imapaint.paint.runtime = MEM_new<bke::PaintRuntime>(__func__);
  }
  ts->imapaint.paint.runtime->ob_mode = OB_MODE_TEXTURE_PAINT;

  Brush *sculpt_brush = BKE_brush_add(bmain, "SyncSculptBrush", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(sculpt_brush);
  sculpt_data->paint.brush = sculpt_brush;

  Brush *image_brush = BKE_brush_add(bmain, "SyncImageBrush", OB_MODE_TEXTURE_PAINT);
  BKE_brush_material_paint_ensure(image_brush);
  ts->imapaint.paint.brush = image_brush;

  *r_sculpt_brush = sculpt_brush;
  *r_image_brush = image_brush;
  return scene;
}

TEST_F(PaintMaterialChannelTest, VisibleChannelsAreIndependentPerPaint)
{
  Brush *sculpt_brush = nullptr;
  Brush *image_brush = nullptr;
  Scene *scene = paint_material_sync_test_scene_add(
      bmain, "IndependentScene", &sculpt_brush, &image_brush);
  ToolSettings *ts = scene->toolsettings;
  ASSERT_NE(sculpt_brush, image_brush);

  ts->sculpt->paint.visible_material_channels = (1 << PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  ts->imapaint.paint.visible_material_channels = (1 << PAINT_MATERIAL_CHANNEL_METALLIC);

  BrushMaterialPaint brush_paint{};
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].use = 1;
  brush_paint.channels[PAINT_MATERIAL_CHANNEL_METALLIC].use = 1;
  const PaintModeSettings &mode_settings = ts->paint_mode;

  EXPECT_TRUE(
      BKE_paint_material_channel_is_enabled(brush_paint,
                                            mode_settings,
                                            ts->sculpt->paint.visible_material_channels,
                                            PAINT_MATERIAL_CHANNEL_BASE_COLOR));
  EXPECT_FALSE(
      BKE_paint_material_channel_is_enabled(brush_paint,
                                            mode_settings,
                                            ts->sculpt->paint.visible_material_channels,
                                            PAINT_MATERIAL_CHANNEL_METALLIC));
  EXPECT_FALSE(
      BKE_paint_material_channel_is_enabled(brush_paint,
                                            mode_settings,
                                            ts->imapaint.paint.visible_material_channels,
                                            PAINT_MATERIAL_CHANNEL_BASE_COLOR));
  EXPECT_TRUE(
      BKE_paint_material_channel_is_enabled(brush_paint,
                                            mode_settings,
                                            ts->imapaint.paint.visible_material_channels,
                                            PAINT_MATERIAL_CHANNEL_METALLIC));

  BKE_id_free(bmain, scene);
}

TEST_F(PaintMaterialChannelTest, DirectionalBrushSyncCopiesVisibleChannels)
{
  Brush *sculpt_brush = nullptr;
  Brush *image_brush = nullptr;
  Scene *scene = paint_material_sync_test_scene_add(
      bmain, "DirectionalScene", &sculpt_brush, &image_brush);
  ToolSettings *ts = scene->toolsettings;

  ts->sculpt->paint.visible_material_channels = (1 << PAINT_MATERIAL_CHANNEL_ROUGHNESS);
  ts->imapaint.paint.visible_material_channels = (1 << PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  /* New scenes start with automatic sync on (#PaintModeSettings::material_paint_flag), so the
   * precondition of this test -- sync off -- is spelled out instead of assumed. */
  ts->paint_mode.material_paint_flag &= ~PAINT_MATERIAL_BRUSH_SYNC;

  /* The one-shot copy must work while automatic sync is off, and must leave it off. */
  ASSERT_EQ(ts->paint_mode.material_paint_flag & PAINT_MATERIAL_BRUSH_SYNC, 0);
  EXPECT_TRUE(BKE_paint_material_brush_sync_directional(
      scene, &ts->sculpt->paint, &ts->imapaint.paint));

  EXPECT_EQ(ts->imapaint.paint.visible_material_channels,
            (1 << PAINT_MATERIAL_CHANNEL_ROUGHNESS));
  EXPECT_EQ(BKE_paint_brush(&ts->imapaint.paint), sculpt_brush);
  EXPECT_EQ(ts->paint_mode.material_paint_flag & PAINT_MATERIAL_BRUSH_SYNC, 0);

  BKE_id_free(bmain, scene);
}

TEST_F(PaintMaterialChannelTest, DirectionalBrushSyncKeepsSourceBrushLiveChannels)
{
  Brush *sculpt_brush = nullptr;
  Brush *image_brush = nullptr;
  Scene *scene = paint_material_sync_test_scene_add(
      bmain, "LiveChannelScene", &sculpt_brush, &image_brush);
  ToolSettings *ts = scene->toolsettings;
  ASSERT_NE(sculpt_brush, image_brush);

  /* A preset from an earlier brush switch, with the channel still unconfigured. */
  PaintMaterialBrushPreset *stale = BKE_paint_material_brush_preset_ensure(*scene, *sculpt_brush);
  stale->material_paint->channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].use = 0;
  stale->material_paint->channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].source_mtex.tex = nullptr;

  /* What the user set up in Sculpt Mode since then. */
  Tex *roughness_tex = BKE_texture_add(bmain, "SyncRoughnessTex");
  sculpt_brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].use = 1;
  sculpt_brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].source_mtex.tex =
      roughness_tex;

  ASSERT_TRUE(BKE_paint_material_brush_sync_directional(
      scene, &ts->sculpt->paint, &ts->imapaint.paint));

  /* Syncing must not roll the source brush back to its stored preset. */
  EXPECT_TRUE(sculpt_brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].use);
  EXPECT_EQ(sculpt_brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].source_mtex.tex,
            roughness_tex);

  BKE_id_free(bmain, scene);
}

TEST_F(PaintMaterialChannelTest, DirectionalBrushSyncRejectsUnpairedPaint)
{
  Brush *sculpt_brush = nullptr;
  Brush *image_brush = nullptr;
  Scene *scene = paint_material_sync_test_scene_add(
      bmain, "UnpairedScene", &sculpt_brush, &image_brush);
  ToolSettings *ts = scene->toolsettings;
  ASSERT_NE(sculpt_brush, image_brush);

  Paint foreign_paint{};
  EXPECT_FALSE(
      BKE_paint_material_brush_sync_directional(scene, &ts->sculpt->paint, &foreign_paint));

  /* The vertex color canvas is painted by Sculpt Mode alone, so there is nothing to mirror. */
  ts->paint_mode.canvas_source = PAINT_CANVAS_SOURCE_MATERIAL_PAINT;
  EXPECT_FALSE(BKE_paint_material_brush_sync_directional(
      scene, &ts->sculpt->paint, &ts->imapaint.paint));

  BKE_id_free(bmain, scene);
}

TEST_F(PaintMaterialChannelTest, BrushSyncDisableGivesImagePaintItsOwnBrush)
{
  Brush *sculpt_brush = nullptr;
  Brush *image_brush = nullptr;
  Scene *scene = paint_material_sync_test_scene_add(
      bmain, "DisableScene", &sculpt_brush, &image_brush);
  ToolSettings *ts = scene->toolsettings;

  ASSERT_TRUE(BKE_paint_material_brush_sync_directional(
      scene, &ts->sculpt->paint, &ts->imapaint.paint));
  ASSERT_EQ(BKE_paint_brush(&ts->imapaint.paint), sculpt_brush);

  EXPECT_TRUE(BKE_paint_material_brush_sync_disable(bmain, scene));
  Brush *own_brush = BKE_paint_brush(&ts->imapaint.paint);
  EXPECT_NE(own_brush, sculpt_brush);
  EXPECT_NE(own_brush, nullptr);
  /* Splitting an already independent pair must not keep creating brushes. */
  EXPECT_FALSE(BKE_paint_material_brush_sync_disable(bmain, scene));
  EXPECT_EQ(BKE_paint_brush(&ts->imapaint.paint), own_brush);

  BKE_id_free(bmain, scene);
}

TEST_F(PaintMaterialChannelTest, SnapshotCapturesBrushOntoPreset)
{
  Scene *scene = static_cast<Scene *>(BKE_id_new(bmain, ID_SCE, "SnapshotScene"));
  Brush *brush = BKE_brush_add(bmain, "SnapshotSource", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush);
  brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].use = 1;
  brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].value[0] = 0.75f;

  BKE_paint_material_brush_preset_snapshot(*scene, *brush);

  PaintMaterialBrushPreset *preset = BKE_paint_material_brush_preset_find(*scene, *brush);
  ASSERT_NE(preset, nullptr);
  ASSERT_NE(preset->material_paint, nullptr);
  EXPECT_TRUE(preset->material_paint->channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].use);
  EXPECT_FLOAT_EQ(preset->material_paint->channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].value[0],
                  0.75f);

  BKE_id_free(bmain, scene);
}

TEST_F(PaintMaterialChannelTest, SnapshotKeepsPresetCorrectionIndependent)
{
  Scene *scene = static_cast<Scene *>(BKE_id_new(bmain, ID_SCE, "CorrectionSnapshotScene"));
  Brush *brush = BKE_brush_add(bmain, "CorrectionSnapshotBrush", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush);
  BrushMaterialPaintCorrection &brush_correction = ensure_correction(
      *brush->material_paint, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  brush_correction.flag |= BRUSH_MATERIAL_PAINT_CORRECTION_INVERT;
  brush_correction.levels_in_white = 0.25f;

  BKE_paint_material_brush_preset_snapshot(*scene, *brush);

  PaintMaterialBrushPreset *preset = BKE_paint_material_brush_preset_find(*scene, *brush);
  ASSERT_NE(preset, nullptr);
  ASSERT_NE(preset->material_paint, nullptr);
  const BrushMaterialPaintCorrection *preset_correction =
      preset->material_paint->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].correction;
  ASSERT_NE(preset_correction, nullptr);
  ASSERT_NE(preset_correction, &brush_correction) << "the snapshot must own its correction";
  EXPECT_TRUE(preset_correction->flag & BRUSH_MATERIAL_PAINT_CORRECTION_INVERT);
  EXPECT_FLOAT_EQ(preset_correction->levels_in_white, 0.25f);

  /* Editing the live brush must not rewrite the snapshot. */
  brush_correction.flag &= short(~BRUSH_MATERIAL_PAINT_CORRECTION_INVERT);
  brush_correction.levels_in_white = 0.75f;
  EXPECT_TRUE(preset_correction->flag & BRUSH_MATERIAL_PAINT_CORRECTION_INVERT);
  EXPECT_FLOAT_EQ(preset_correction->levels_in_white, 0.25f);

  /* Applying the preset copies its values onto the brush, still as an independent allocation. */
  BKE_paint_material_brush_preset_apply(*scene, *brush);
  const BrushMaterialPaintCorrection *applied =
      brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].correction;
  ASSERT_NE(applied, nullptr);
  ASSERT_NE(applied, preset_correction);
  EXPECT_TRUE(applied->flag & BRUSH_MATERIAL_PAINT_CORRECTION_INVERT);
  EXPECT_FLOAT_EQ(applied->levels_in_white, 0.25f);

  BKE_id_free(bmain, scene);
}

TEST_F(PaintMaterialChannelTest, SnapshotIsNoOpWhenBrushHasNoMaterialPaint)
{
  Scene *scene = static_cast<Scene *>(BKE_id_new(bmain, ID_SCE, "NoOpSnapshotScene"));
  Brush *brush = BKE_brush_add(bmain, "NeverUsed", OB_MODE_SCULPT);
  ASSERT_EQ(brush->material_paint, nullptr);

  BKE_paint_material_brush_preset_snapshot(*scene, *brush);

  EXPECT_EQ(BKE_paint_material_brush_preset_find(*scene, *brush), nullptr)
      << "snapshot must not create a preset from nothing";

  BKE_id_free(bmain, scene);
}

TEST_F(PaintMaterialChannelTest, ApplyThenSnapshotRoundTripsAndDoesNotLeakTexUsers)
{
  Scene *scene = static_cast<Scene *>(BKE_id_new(bmain, ID_SCE, "RoundTripScene"));
  Brush *brush = BKE_brush_add(bmain, "RoundTrip", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush);
  Image *image = add_image("RoundTripTex");
  Tex *tex = BKE_texture_add(bmain, "RoundTripTexWrapper");
  tex->type = TEX_IMAGE;
  tex->ima = image;
  id_us_plus(&image->id);
  brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].source_mtex.tex = tex;
  id_us_plus(&tex->id);
  /* The first snapshot creates the preset, which legitimately owns its own reference to the Tex;
   * the drift to test for is what the later apply/snapshot rounds add on top of it. */
  BKE_paint_material_brush_preset_snapshot(*scene, *brush);
  const int tex_users_baseline = tex->id.us;

  BKE_paint_material_brush_preset_apply(*scene, *brush);
  BKE_paint_material_brush_preset_snapshot(*scene, *brush);
  BKE_paint_material_brush_preset_apply(*scene, *brush);

  EXPECT_EQ(brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].source_mtex.tex,
            tex);
  EXPECT_EQ(tex->id.us, tex_users_baseline)
      << "repeated apply/snapshot must not drift the Tex user count";

  BKE_id_free(bmain, scene);
}

TEST_F(PaintMaterialChannelTest, BrushesEnsureDoesNotOverwriteLiveChannelEdits)
{
  Scene *scene = static_cast<Scene *>(BKE_id_new(bmain, ID_SCE, "EnsurePreservesScene"));
  Brush *brush = BKE_brush_add(bmain, "PreExisting", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush);
  brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_AO].use = 1;
  BKE_paint_material_brush_preset_snapshot(*scene, *brush);

  brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_AO].use = 0;

  Sculpt *sculpt_data = MEM_new<Sculpt>(__func__);
  scene->toolsettings->sculpt = sculpt_data;
  Paint *paint = &sculpt_data->paint;
  paint->runtime = MEM_new<bke::PaintRuntime>(__func__);
  paint->runtime->ob_mode = OB_MODE_SCULPT;
  paint->brush = brush;

  BKE_paint_brushes_ensure(bmain, scene, paint);

  EXPECT_FALSE(brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_AO].use)
      << "ensure() must not re-apply a stale preset over live channel edits";

  BKE_id_free(bmain, scene);
}

TEST_F(PaintMaterialChannelTest, BrushesEnsureAppliesPresetWhenBrushHasNoMaterialPaint)
{
  Scene *scene = static_cast<Scene *>(BKE_id_new(bmain, ID_SCE, "EnsureAppliesNullScene"));
  Brush *brush = BKE_brush_add(bmain, "NeedsPreset", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush);
  brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_AO].use = 1;
  BKE_paint_material_brush_preset_snapshot(*scene, *brush);

  BKE_brush_material_paint_free(brush->material_paint);
  brush->material_paint = nullptr;

  Sculpt *sculpt_data = MEM_new<Sculpt>(__func__);
  scene->toolsettings->sculpt = sculpt_data;
  Paint *paint = &sculpt_data->paint;
  paint->runtime = MEM_new<bke::PaintRuntime>(__func__);
  paint->runtime->ob_mode = OB_MODE_SCULPT;
  paint->brush = brush;

  BKE_paint_brushes_ensure(bmain, scene, paint);

  ASSERT_NE(brush->material_paint, nullptr);
  EXPECT_TRUE(brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_AO].use)
      << "ensure() must still apply the scene preset when the brush has no live PBR state";

  BKE_id_free(bmain, scene);
}

TEST_F(PaintMaterialChannelTest, BrushSetSyncedSnapshotsOutgoingAndAppliesIncoming)
{
  Scene *scene = static_cast<Scene *>(BKE_id_new(bmain, ID_SCE, "SyncedSetScene"));
  Sculpt *sculpt_data = MEM_new<Sculpt>(__func__);
  scene->toolsettings->sculpt = sculpt_data;
  Paint &paint = sculpt_data->paint;
  paint.runtime = MEM_new<bke::PaintRuntime>(__func__);
  paint.runtime->ob_mode = OB_MODE_SCULPT;

  Brush *brush_a = BKE_brush_add(bmain, "SyncedA", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush_a);
  brush_a->material_paint->channels[PAINT_MATERIAL_CHANNEL_METALLIC].use = 1;
  paint.brush = brush_a;

  Brush *brush_b = BKE_brush_add(bmain, "SyncedB", OB_MODE_SCULPT);
  PaintMaterialBrushPreset *preset_b = BKE_paint_material_brush_preset_ensure(*scene, *brush_b);
  preset_b->material_paint->channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].use = 1;

  ASSERT_TRUE(BKE_paint_brush_set_synced(*scene, paint, brush_b));

  EXPECT_EQ(paint.brush, brush_b);
  ASSERT_NE(brush_b->material_paint, nullptr);
  EXPECT_TRUE(brush_b->material_paint->channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].use)
      << "incoming brush must have the matching preset applied";

  PaintMaterialBrushPreset *preset_a = BKE_paint_material_brush_preset_find(*scene, *brush_a);
  ASSERT_NE(preset_a, nullptr);
  EXPECT_TRUE(preset_a->material_paint->channels[PAINT_MATERIAL_CHANNEL_METALLIC].use)
      << "outgoing brush's state must have been snapshotted before the switch";

  BKE_id_free(bmain, scene);
}

TEST_F(PaintMaterialChannelTest, BrushSetSyncedSamePointerIsNoOpForSync)
{
  Scene *scene = static_cast<Scene *>(BKE_id_new(bmain, ID_SCE, "SamePointerScene"));
  Sculpt *sculpt_data = MEM_new<Sculpt>(__func__);
  scene->toolsettings->sculpt = sculpt_data;
  Paint &paint = sculpt_data->paint;
  paint.runtime = MEM_new<bke::PaintRuntime>(__func__);
  paint.runtime->ob_mode = OB_MODE_SCULPT;

  Brush *brush = BKE_brush_add(bmain, "SameBrush", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush);
  paint.brush = brush;

  ASSERT_TRUE(BKE_paint_brush_set_synced(*scene, paint, brush));

  EXPECT_LE(scene->toolsettings->paint_mode.material_paint_brush_presets.count(), 1);

  BKE_id_free(bmain, scene);
}

TEST_F(PaintMaterialChannelTest, SnapshotAllCapturesEveryScenesActiveBrush)
{
  Scene *scene_a = static_cast<Scene *>(BKE_id_new(bmain, ID_SCE, "SnapAllSceneA"));
  Sculpt *sculpt_a = MEM_new<Sculpt>(__func__);
  scene_a->toolsettings->sculpt = sculpt_a;
  sculpt_a->paint.runtime = MEM_new<bke::PaintRuntime>(__func__);
  Brush *brush_a = BKE_brush_add(bmain, "SnapAllBrushA", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush_a);
  brush_a->material_paint->channels[PAINT_MATERIAL_CHANNEL_ALPHA].use = 1;
  sculpt_a->paint.brush = brush_a;

  Scene *scene_b = static_cast<Scene *>(BKE_id_new(bmain, ID_SCE, "SnapAllSceneB"));
  scene_b->toolsettings->imapaint.paint.runtime = MEM_new<bke::PaintRuntime>(__func__);
  Brush *brush_b = BKE_brush_add(bmain, "SnapAllBrushB", OB_MODE_TEXTURE_PAINT);
  BKE_brush_material_paint_ensure(brush_b);
  brush_b->material_paint->channels[PAINT_MATERIAL_CHANNEL_EMISSION].use = 1;
  scene_b->toolsettings->imapaint.paint.brush = brush_b;

  BKE_paint_material_brush_presets_prepare_for_save(bmain);

  PaintMaterialBrushPreset *preset_a = BKE_paint_material_brush_preset_find(*scene_a, *brush_a);
  ASSERT_NE(preset_a, nullptr);
  EXPECT_TRUE(preset_a->material_paint->channels[PAINT_MATERIAL_CHANNEL_ALPHA].use);

  PaintMaterialBrushPreset *preset_b = BKE_paint_material_brush_preset_find(*scene_b, *brush_b);
  ASSERT_NE(preset_b, nullptr);
  EXPECT_TRUE(preset_b->material_paint->channels[PAINT_MATERIAL_CHANNEL_EMISSION].use);

  EXPECT_EQ(scene_a->toolsettings->paint_mode.material_paint_brush_presets.count(), 1);
  EXPECT_EQ(scene_b->toolsettings->paint_mode.material_paint_brush_presets.count(), 1);

  BKE_id_free(bmain, scene_a);
  BKE_id_free(bmain, scene_b);
}

TEST_F(PaintMaterialChannelTest, PresetRemoveDropsMatchingPresetOnly)
{
  Scene *scene = static_cast<Scene *>(BKE_id_new(bmain, ID_SCE, "RemoveScene"));
  Brush *brush_a = BKE_brush_add(bmain, "RemoveA", OB_MODE_SCULPT);
  Brush *brush_b = BKE_brush_add(bmain, "RemoveB", OB_MODE_SCULPT);
  BKE_paint_material_brush_preset_ensure(*scene, *brush_a);
  BKE_paint_material_brush_preset_ensure(*scene, *brush_b);

  BKE_paint_material_brush_preset_remove(*scene, *brush_a);

  EXPECT_EQ(BKE_paint_material_brush_preset_find(*scene, *brush_a), nullptr);
  EXPECT_NE(BKE_paint_material_brush_preset_find(*scene, *brush_b), nullptr);
  EXPECT_EQ(scene->toolsettings->paint_mode.material_paint_brush_presets.count(), 1);

  BKE_id_free(bmain, scene);
}

TEST_F(PaintMaterialChannelTest, PresetRemoveReleasesTexUserCount)
{
  Scene *scene = static_cast<Scene *>(BKE_id_new(bmain, ID_SCE, "RemoveTexScene"));
  Brush *brush = BKE_brush_add(bmain, "RemoveTexBrush", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush);

  Image *image = add_image("RemoveTexImage");
  Tex *tex = BKE_texture_add(bmain, "RemoveTexWrapper");
  tex->type = TEX_IMAGE;
  tex->ima = image;
  id_us_plus(&image->id);
  brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_ROUGHNESS].source_mtex.tex = tex;
  id_us_plus(&tex->id);
  const int us_before_snapshot = tex->id.us;

  BKE_paint_material_brush_preset_snapshot(*scene, *brush);
  EXPECT_EQ(tex->id.us, us_before_snapshot + 1)
      << "snapshot copy_into must take a counted reference on the preset";

  BKE_paint_material_brush_preset_remove(*scene, *brush);
  EXPECT_EQ(tex->id.us, us_before_snapshot)
      << "remove must drop the preset's Tex user count; foreach_id will not run";

  BKE_id_free(bmain, scene);
}

TEST_F(PaintMaterialChannelTest, PrepareForSavePurgesPresetsOfDeletedLocalBrushes)
{
  Scene *scene = static_cast<Scene *>(BKE_id_new(bmain, ID_SCE, "PurgeScene"));
  Brush *brush = BKE_brush_add(bmain, "PurgeSurvivor", OB_MODE_SCULPT);
  BKE_paint_material_brush_preset_ensure(*scene, *brush);

  /* A preset whose local brush no longer exists, as left behind by deleting a brush, plus a
   * malformed node with no key at all - both must be dropped. */
  PaintMaterialBrushPreset *orphan = MEM_new<PaintMaterialBrushPreset>(__func__);
  orphan->local_name = BLI_strdup("GoneBrush");
  orphan->material_paint = BKE_brush_material_paint_create_default();
  BLI_addtail(&scene->toolsettings->paint_mode.material_paint_brush_presets, orphan);
  PaintMaterialBrushPreset *malformed = MEM_new<PaintMaterialBrushPreset>(__func__);
  malformed->material_paint = BKE_brush_material_paint_create_default();
  BLI_addtail(&scene->toolsettings->paint_mode.material_paint_brush_presets, malformed);

  BKE_paint_material_brush_presets_prepare_for_save(bmain);

  EXPECT_EQ(scene->toolsettings->paint_mode.material_paint_brush_presets.count(), 1);
  EXPECT_NE(BKE_paint_material_brush_preset_find(*scene, *brush), nullptr);

  BKE_id_free(bmain, scene);
}

TEST_F(PaintMaterialChannelTest, BaseColorSyncWritesImagePaintUnifiedColor)
{
  Scene *scene = static_cast<Scene *>(BKE_id_new(bmain, ID_SCE, "BaseColorSyncScene"));
  Sculpt *sculpt_data = MEM_new<Sculpt>(__func__);
  scene->toolsettings->sculpt = sculpt_data;
  sculpt_data->paint.runtime = MEM_new<bke::PaintRuntime>(__func__);
  sculpt_data->paint.runtime->ob_mode = OB_MODE_SCULPT;
  scene->toolsettings->imapaint.paint.runtime = MEM_new<bke::PaintRuntime>(__func__);
  scene->toolsettings->imapaint.paint.runtime->ob_mode = OB_MODE_TEXTURE_PAINT;

  scene->toolsettings->paint_mode.canvas_source = PAINT_CANVAS_SOURCE_MATERIAL;
  scene->toolsettings->paint_mode.material_paint_flag = PAINT_MATERIAL_BRUSH_SYNC;
  sculpt_data->paint.unified_paint_settings.flag |= UNIFIED_PAINT_COLOR;
  scene->toolsettings->imapaint.paint.unified_paint_settings.flag |= UNIFIED_PAINT_COLOR;

  Brush *brush = BKE_brush_add(bmain, "BaseColorSyncBrush", OB_MODE_SCULPT | OB_MODE_TEXTURE_PAINT);
  BKE_brush_material_paint_ensure(brush);
  brush->material_paint->use_sync_base_color_with_brush = 1;
  sculpt_data->paint.brush = brush;
  scene->toolsettings->imapaint.paint.brush = brush;

  copy_v3_v3(sculpt_data->paint.unified_paint_settings.color, float3(1.0f, 0.0f, 0.0f));
  copy_v3_v3(scene->toolsettings->imapaint.paint.unified_paint_settings.color,
             float3(0.0f, 1.0f, 0.0f));
  copy_v3_v3(brush->material_paint->base_color, float3(0.2f, 0.4f, 0.8f));

  BKE_brush_material_paint_base_color_sync_to_brush(&sculpt_data->paint, brush, scene);

  EXPECT_TRUE(equals_v3v3(sculpt_data->paint.unified_paint_settings.color,
                          brush->material_paint->base_color));
  EXPECT_TRUE(equals_v3v3(scene->toolsettings->imapaint.paint.unified_paint_settings.color,
                          brush->material_paint->base_color))
      << "Image Editor Color uses Image Paint unified settings, not only the PBR Base Color field";

  BKE_id_free(bmain, scene);
}

TEST_F(PaintMaterialChannelTest, BrushSyncAfterLoadSharesSculptBrushWithImagePaint)
{
  Scene *scene = static_cast<Scene *>(BKE_id_new(bmain, ID_SCE, "LoadSyncScene"));
  Sculpt *sculpt_data = MEM_new<Sculpt>(__func__);
  scene->toolsettings->sculpt = sculpt_data;
  sculpt_data->paint.runtime = MEM_new<bke::PaintRuntime>(__func__);
  sculpt_data->paint.runtime->ob_mode = OB_MODE_SCULPT;

  scene->toolsettings->imapaint.paint.runtime = MEM_new<bke::PaintRuntime>(__func__);
  scene->toolsettings->imapaint.paint.runtime->ob_mode = OB_MODE_TEXTURE_PAINT;

  scene->toolsettings->paint_mode.canvas_source = PAINT_CANVAS_SOURCE_MATERIAL;
  scene->toolsettings->paint_mode.material_paint_flag = PAINT_MATERIAL_BRUSH_SYNC;

  Brush *sculpt_brush = BKE_brush_add(bmain, "LoadSyncSculpt", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(sculpt_brush);
  sculpt_brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_NORMAL].use = 1;
  sculpt_data->paint.brush = sculpt_brush;

  Brush *image_brush = BKE_brush_add(bmain, "LoadSyncImage", OB_MODE_TEXTURE_PAINT);
  BKE_brush_material_paint_ensure(image_brush);
  image_brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_NORMAL].use = 0;
  scene->toolsettings->imapaint.paint.brush = image_brush;

  BKE_paint_material_brush_sync_after_load(bmain);

  EXPECT_EQ(scene->toolsettings->imapaint.paint.brush, sculpt_brush)
      << "after load, Image Paint must share the Sculpt brush so channel Use flags are the same "
         "datablock";
  EXPECT_TRUE(sculpt_brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_NORMAL].use);

  BKE_id_free(bmain, scene);
}

TEST_F(PaintMaterialChannelTest, BrushSyncAfterLoadIsNoOpWhenSyncDisabled)
{
  Scene *scene = static_cast<Scene *>(BKE_id_new(bmain, ID_SCE, "LoadSyncOffScene"));
  Sculpt *sculpt_data = MEM_new<Sculpt>(__func__);
  scene->toolsettings->sculpt = sculpt_data;
  sculpt_data->paint.runtime = MEM_new<bke::PaintRuntime>(__func__);
  sculpt_data->paint.runtime->ob_mode = OB_MODE_SCULPT;
  scene->toolsettings->imapaint.paint.runtime = MEM_new<bke::PaintRuntime>(__func__);
  scene->toolsettings->imapaint.paint.runtime->ob_mode = OB_MODE_TEXTURE_PAINT;

  scene->toolsettings->paint_mode.canvas_source = PAINT_CANVAS_SOURCE_MATERIAL;
  scene->toolsettings->paint_mode.material_paint_flag = ePaintMaterialFlag(0);

  Brush *sculpt_brush = BKE_brush_add(bmain, "LoadSyncOffSculpt", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(sculpt_brush);
  sculpt_data->paint.brush = sculpt_brush;

  Brush *image_brush = BKE_brush_add(bmain, "LoadSyncOffImage", OB_MODE_TEXTURE_PAINT);
  BKE_brush_material_paint_ensure(image_brush);
  scene->toolsettings->imapaint.paint.brush = image_brush;

  BKE_paint_material_brush_sync_after_load(bmain);

  EXPECT_EQ(scene->toolsettings->imapaint.paint.brush, image_brush);

  BKE_id_free(bmain, scene);
}

TEST_F(PaintMaterialChannelTest, LayerTargetModeSetSharesTheMaskBrushWithImagePaint)
{
  Scene *scene = BKE_id_new<Scene>(bmain, "TargetModePairScene");
  Sculpt *sculpt_data = MEM_new<Sculpt>(__func__);
  scene->toolsettings->sculpt = sculpt_data;
  Paint &sculpt_paint = sculpt_data->paint;
  sculpt_paint.runtime = MEM_new<bke::PaintRuntime>(__func__);
  sculpt_paint.runtime->ob_mode = OB_MODE_SCULPT;
  sculpt_paint.runtime->paint_mode = PaintMode::Sculpt;

  /* Image Paint reports Texture3D for this shared struct, and the pair is resolved by identity. */
  Paint &image_paint = scene->toolsettings->imapaint.paint;
  image_paint.runtime = MEM_new<bke::PaintRuntime>(__func__);
  image_paint.runtime->ob_mode = OB_MODE_TEXTURE_PAINT;
  image_paint.runtime->paint_mode = PaintMode::Texture3D;

  PaintModeSettings &mode_settings = scene->toolsettings->paint_mode;
  mode_settings.canvas_source = PAINT_CANVAS_SOURCE_MATERIAL;
  mode_settings.material_paint_flag = PAINT_MATERIAL_BRUSH_SYNC;

  Brush *content_brush = BKE_brush_add(
      bmain, "PairContent", OB_MODE_SCULPT | OB_MODE_TEXTURE_PAINT);
  BKE_brush_material_paint_ensure(content_brush);
  sculpt_paint.brush = content_brush;
  image_paint.brush = content_brush;

  BKE_paint_material_layer_target_mode_set(
      *bmain, *scene, sculpt_paint, mode_settings, PAINT_LAYER_TARGET_MASK);

  ASSERT_NE(mode_settings.mask_active_brush, nullptr);
  EXPECT_EQ(sculpt_paint.brush, mode_settings.mask_active_brush);
  EXPECT_EQ(image_paint.brush, mode_settings.mask_active_brush)
      << "the Image Editor must not keep stroking the mask with the content brush";

  BKE_paint_material_layer_target_mode_set(
      *bmain, *scene, sculpt_paint, mode_settings, PAINT_LAYER_TARGET_CONTENT);

  EXPECT_EQ(sculpt_paint.brush, content_brush);
  EXPECT_EQ(image_paint.brush, content_brush)
      << "leaving the mask must put the content brush back in both editors";

  BKE_id_free(bmain, scene);
}

TEST_F(PaintMaterialChannelTest, LocalBrushChannelDataSurvivesSaveReload)
{
  Scene *scene = static_cast<Scene *>(BKE_id_new(bmain, ID_SCE, "PersistScene"));
  Sculpt *sculpt_data = MEM_new<Sculpt>(__func__);
  scene->toolsettings->sculpt = sculpt_data;
  sculpt_data->paint.runtime = MEM_new<bke::PaintRuntime>(__func__);
  sculpt_data->paint.runtime->ob_mode = OB_MODE_SCULPT;

  Brush *brush = BKE_brush_add(bmain, "PersistBrush", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush);
  brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_HEIGHT].use = 1;
  brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_HEIGHT].value[0] = 0.42f;
  sculpt_data->paint.brush = brush;

  BKE_paint_material_brush_presets_prepare_for_save(bmain);

  char filepath[FILE_MAX];
  BLI_path_join(filepath, sizeof(filepath), BKE_tempdir_session(), "persist_test.blend");
  BlendFileWriteParams write_params{};
  ASSERT_TRUE(BLO_write_file(bmain, filepath, 0, &write_params, nullptr));

  BlendFileReadReport read_report{};
  BlendFileData *bfd = BLO_read_from_file(filepath, BLO_READ_SKIP_NONE, &read_report);
  ASSERT_NE(bfd, nullptr);

  Scene *reloaded_scene = nullptr;
  for (Scene &sce : bfd->main->scenes) {
    if (STREQ(sce.id.name + 2, "PersistScene")) {
      reloaded_scene = &sce;
      break;
    }
  }
  ASSERT_NE(reloaded_scene, nullptr);

  ASSERT_FALSE(reloaded_scene->toolsettings->paint_mode.material_paint_brush_presets.is_empty());
  PaintMaterialBrushPreset &reloaded_preset =
      *reloaded_scene->toolsettings->paint_mode.material_paint_brush_presets.begin();
  ASSERT_NE(reloaded_preset.material_paint, nullptr);
  EXPECT_TRUE(reloaded_preset.material_paint->channels[PAINT_MATERIAL_CHANNEL_HEIGHT].use);
  EXPECT_FLOAT_EQ(reloaded_preset.material_paint->channels[PAINT_MATERIAL_CHANNEL_HEIGHT].value[0],
                  0.42f);

  BLO_blendfiledata_free(bfd);
  BLI_delete(filepath, false, false);

  BKE_id_free(bmain, scene);
}

TEST(material_paint_channel, height_delta_encode_scales_without_bias_or_clamp)
{
  /* A relief difference is added to a level already stored, so only the scale applies and a delta
   * beyond the authored range is not clamped. */
  EXPECT_FLOAT_EQ(
      BKE_paint_material_channel_delta_encode(PAINT_MATERIAL_CHANNEL_HEIGHT, 0.0f), 0.0f);
  EXPECT_FLOAT_EQ(
      BKE_paint_material_channel_delta_encode(PAINT_MATERIAL_CHANNEL_HEIGHT, 2.0f), 1.0f);
  EXPECT_FLOAT_EQ(
      BKE_paint_material_channel_delta_encode(PAINT_MATERIAL_CHANNEL_HEIGHT, -0.5f), -0.25f);
  /* A channel whose storage is its relief is untouched. */
  EXPECT_FLOAT_EQ(
      BKE_paint_material_channel_delta_encode(PAINT_MATERIAL_CHANNEL_ROUGHNESS, 0.3f), 0.3f);
}

TEST(material_paint_channel, height_is_a_float_layer_map_and_the_other_scalars_stay_bytes)
{
  const MaterialPaintChannelInfo &height = BKE_paint_material_channel_info(
      PAINT_MATERIAL_CHANNEL_HEIGHT);
  EXPECT_TRUE(height.map_float);
  EXPECT_TRUE(height.stores_image());
  EXPECT_FALSE(height.supports_image_paint);
  for (const MaterialPaintChannelInfo &info : BKE_paint_material_channels()) {
    if (info.channel != PAINT_MATERIAL_CHANNEL_HEIGHT) {
      EXPECT_FALSE(info.map_float) << info.ui_name;
    }
  }
}

TEST_F(PaintMaterialChannelTest, CorrectionSurvivesSaveReloadInBrushAndPreset)
{
  Scene *scene = static_cast<Scene *>(BKE_id_new(bmain, ID_SCE, "CorrectionPersistScene"));
  Sculpt *sculpt_data = MEM_new<Sculpt>(__func__);
  scene->toolsettings->sculpt = sculpt_data;
  sculpt_data->paint.runtime = MEM_new<bke::PaintRuntime>(__func__);
  sculpt_data->paint.runtime->ob_mode = OB_MODE_SCULPT;

  Brush *brush = BKE_brush_add(bmain, "CorrectionPersistBrush", OB_MODE_SCULPT);
  BKE_brush_material_paint_ensure(brush);
  BrushMaterialPaintCorrection &source_correction = ensure_correction(
      *brush->material_paint, PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  source_correction.flag |= BRUSH_MATERIAL_PAINT_CORRECTION_LEVELS;
  source_correction.levels_in_black = 0.1f;
  source_correction.levels_in_white = 0.8f;
  source_correction.flag |= BRUSH_MATERIAL_PAINT_CORRECTION_HSV;
  source_correction.hsv_hue = 0.25f;
  source_correction.flag |= BRUSH_MATERIAL_PAINT_CORRECTION_INVERT;
  sculpt_data->paint.brush = brush;

  BKE_paint_material_brush_presets_prepare_for_save(bmain);

  char filepath[FILE_MAX];
  BLI_path_join(
      filepath, sizeof(filepath), BKE_tempdir_session(), "correction_persist_test.blend");
  BlendFileWriteParams write_params{};
  ASSERT_TRUE(BLO_write_file(bmain, filepath, 0, &write_params, nullptr));

  BlendFileReadReport read_report{};
  BlendFileData *bfd = BLO_read_from_file(filepath, BLO_READ_SKIP_NONE, &read_report);
  ASSERT_NE(bfd, nullptr);

  const Brush *reloaded_brush = nullptr;
  for (const Brush &candidate : bfd->main->brushes) {
    if (STREQ(candidate.id.name + 2, "CorrectionPersistBrush")) {
      reloaded_brush = &candidate;
      break;
    }
  }
  ASSERT_NE(reloaded_brush, nullptr);
  ASSERT_NE(reloaded_brush->material_paint, nullptr);
  const BrushMaterialPaintCorrection *reloaded_brush_correction =
      reloaded_brush->material_paint->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].correction;
  ASSERT_NE(reloaded_brush_correction, nullptr);
  EXPECT_TRUE(reloaded_brush_correction->flag & BRUSH_MATERIAL_PAINT_CORRECTION_LEVELS);
  EXPECT_FLOAT_EQ(reloaded_brush_correction->levels_in_black, 0.1f);
  EXPECT_FLOAT_EQ(reloaded_brush_correction->levels_in_white, 0.8f);
  EXPECT_TRUE(reloaded_brush_correction->flag & BRUSH_MATERIAL_PAINT_CORRECTION_HSV);
  EXPECT_FLOAT_EQ(reloaded_brush_correction->hsv_hue, 0.25f);
  EXPECT_TRUE(reloaded_brush_correction->flag & BRUSH_MATERIAL_PAINT_CORRECTION_INVERT);

  Scene *reloaded_scene = nullptr;
  for (Scene &candidate : bfd->main->scenes) {
    if (STREQ(candidate.id.name + 2, "CorrectionPersistScene")) {
      reloaded_scene = &candidate;
      break;
    }
  }
  ASSERT_NE(reloaded_scene, nullptr);
  ASSERT_FALSE(reloaded_scene->toolsettings->paint_mode.material_paint_brush_presets.is_empty());
  PaintMaterialBrushPreset &reloaded_preset =
      *reloaded_scene->toolsettings->paint_mode.material_paint_brush_presets.begin();
  ASSERT_NE(reloaded_preset.material_paint, nullptr);
  const BrushMaterialPaintCorrection *reloaded_preset_correction =
      reloaded_preset.material_paint->channels[PAINT_MATERIAL_CHANNEL_BASE_COLOR].correction;
  ASSERT_NE(reloaded_preset_correction, nullptr);
  ASSERT_NE(reloaded_preset_correction, reloaded_brush_correction)
      << "the brush and its preset must not share a correction after reload";
  EXPECT_TRUE(reloaded_preset_correction->flag & BRUSH_MATERIAL_PAINT_CORRECTION_LEVELS);
  EXPECT_FLOAT_EQ(reloaded_preset_correction->levels_in_black, 0.1f);
  EXPECT_FLOAT_EQ(reloaded_preset_correction->levels_in_white, 0.8f);
  EXPECT_TRUE(reloaded_preset_correction->flag & BRUSH_MATERIAL_PAINT_CORRECTION_HSV);
  EXPECT_FLOAT_EQ(reloaded_preset_correction->hsv_hue, 0.25f);
  EXPECT_TRUE(reloaded_preset_correction->flag & BRUSH_MATERIAL_PAINT_CORRECTION_INVERT);

  BLO_blendfiledata_free(bfd);
  BLI_delete(filepath, false, false);

  BKE_id_free(bmain, scene);
}

TEST(paint_material_correction, neutral_is_noop)
{
  BrushMaterialPaintCorrection correction;
  correction.flag |= BRUSH_MATERIAL_PAINT_CORRECTION_ENABLED;
  float rgb[3] = {0.25f, 0.5f, 1.5f};
  BKE_brush_material_paint_correction_apply_rgb(correction, rgb);
  EXPECT_FLOAT_EQ(rgb[0], 0.25f);
  EXPECT_FLOAT_EQ(rgb[1], 0.5f);
  EXPECT_FLOAT_EQ(rgb[2], 1.5f);
  EXPECT_FLOAT_EQ(BKE_brush_material_paint_correction_apply_value(correction, -1.0f, 1.0f, -0.25f),
                  -0.25f);
}

TEST(paint_material_correction, disabled_is_noop)
{
  BrushMaterialPaintCorrection correction;
  correction.flag &= short(~BRUSH_MATERIAL_PAINT_CORRECTION_ENABLED);
  correction.flag |= BRUSH_MATERIAL_PAINT_CORRECTION_INVERT;
  correction.flag |= BRUSH_MATERIAL_PAINT_CORRECTION_LEVELS;
  correction.levels_in_white = 0.5f;
  float rgb[3] = {0.25f, 0.5f, 1.5f};
  BKE_brush_material_paint_correction_apply_rgb(correction, rgb);
  EXPECT_FLOAT_EQ(rgb[0], 0.25f);
  EXPECT_FLOAT_EQ(rgb[1], 0.5f);
  EXPECT_FLOAT_EQ(rgb[2], 1.5f);
}

TEST(paint_material_correction, applies_levels_then_hsv_then_invert)
{
  BrushMaterialPaintCorrection correction;
  correction.flag |= BRUSH_MATERIAL_PAINT_CORRECTION_ENABLED;
  correction.flag |= BRUSH_MATERIAL_PAINT_CORRECTION_LEVELS;
  correction.levels_in_white = 0.5f;
  correction.levels_gamma = 1.0f;
  correction.flag |= BRUSH_MATERIAL_PAINT_CORRECTION_HSV;
  correction.hsv_hue = 0.5f;
  correction.hsv_saturation = 1.0f;
  correction.hsv_value = 0.5f;
  correction.flag |= BRUSH_MATERIAL_PAINT_CORRECTION_INVERT;

  /* 0.25 -> Levels(0..0.5) -> 0.5 -> HSV Value *0.5 -> 0.25 -> Invert -> 0.75. */
  float rgb[3] = {0.25f, 0.25f, 0.25f};
  BKE_brush_material_paint_correction_apply_rgb(correction, rgb);
  EXPECT_NEAR(rgb[0], 0.75f, 1e-6f);
  EXPECT_NEAR(rgb[1], 0.75f, 1e-6f);
  EXPECT_NEAR(rgb[2], 0.75f, 1e-6f);
}

TEST(paint_material_correction, scalar_levels_and_invert_use_the_channel_range)
{
  BrushMaterialPaintCorrection correction;
  correction.flag |= BRUSH_MATERIAL_PAINT_CORRECTION_ENABLED;
  correction.flag |= BRUSH_MATERIAL_PAINT_CORRECTION_LEVELS;
  correction.levels_in_black = 0.0f;
  correction.levels_in_white = 1.0f;
  correction.levels_gamma = 1.0f;
  correction.flag |= BRUSH_MATERIAL_PAINT_CORRECTION_INVERT;

  /* Over [0, 1]: 0.25 -> Levels identity -> 0.25 -> Invert -> 0.75. */
  EXPECT_NEAR(BKE_brush_material_paint_correction_apply_value(correction, 0.0f, 1.0f, 0.25f),
              0.75f,
              1e-6f);
  /* Over [-1, 1]: 0.5 -> Levels identity -> 0.5 -> Invert mirrors around the range. */
  EXPECT_NEAR(BKE_brush_material_paint_correction_apply_value(correction, -1.0f, 1.0f, 0.5f),
              -0.5f,
              1e-6f);
}

TEST(paint_material_correction, scalar_smoothstep_threshold_clamp)
{
  BrushMaterialPaintCorrection correction;
  correction.flag |= BRUSH_MATERIAL_PAINT_CORRECTION_ENABLED;

  /* Smoothstep over 0..1 with full softness: 0.25 -> 0.15625 (the smoothstep of 0.25). */
  correction.flag |= BRUSH_MATERIAL_PAINT_CORRECTION_SMOOTHSTEP;
  correction.smoothstep_min = 0.0f;
  correction.smoothstep_max = 1.0f;
  correction.smoothstep_softness = 1.0f;
  EXPECT_NEAR(BKE_brush_material_paint_correction_apply_value(correction, 0.0f, 1.0f, 0.25f),
              0.15625f,
              1e-6f);

  /* Threshold at 0.5: below reads 0, at or above reads 1. */
  correction.flag = short(BRUSH_MATERIAL_PAINT_CORRECTION_ENABLED |
                          BRUSH_MATERIAL_PAINT_CORRECTION_THRESHOLD);
  correction.threshold = 0.5f;
  EXPECT_FLOAT_EQ(BKE_brush_material_paint_correction_apply_value(correction, 0.0f, 1.0f, 0.25f),
                  0.0f);
  EXPECT_FLOAT_EQ(BKE_brush_material_paint_correction_apply_value(correction, 0.0f, 1.0f, 0.75f),
                  1.0f);

  /* Clamp into 0.25..0.75. */
  correction.flag = short(BRUSH_MATERIAL_PAINT_CORRECTION_ENABLED |
                          BRUSH_MATERIAL_PAINT_CORRECTION_CLAMP);
  correction.clamp_min = 0.25f;
  correction.clamp_max = 0.75f;
  EXPECT_NEAR(BKE_brush_material_paint_correction_apply_value(correction, 0.0f, 1.0f, 0.1f),
              0.25f,
              1e-6f);
  EXPECT_NEAR(BKE_brush_material_paint_correction_apply_value(correction, 0.0f, 1.0f, 0.9f),
              0.75f,
              1e-6f);
}

TEST(paint_material_correction, curve_applies_to_rgb_and_scalar)
{
  BrushMaterialPaintCorrection correction;
  correction.flag |= BRUSH_MATERIAL_PAINT_CORRECTION_ENABLED;
  correction.flag |= BRUSH_MATERIAL_PAINT_CORRECTION_CURVE;
  CurveMapping *curve = BKE_curvemapping_add(1, 0.0f, 0.0f, 1.0f, 1.0f);
  correction.curve = curve;

  /* The fresh curve is the identity, so both paths must return the input unchanged. */
  float rgb[3] = {0.25f, 0.5f, 0.75f};
  BKE_brush_material_paint_correction_apply_rgb(correction, rgb);
  EXPECT_NEAR(rgb[0], 0.25f, 1e-4f);
  EXPECT_NEAR(rgb[1], 0.5f, 1e-4f);
  EXPECT_NEAR(rgb[2], 0.75f, 1e-4f);
  EXPECT_NEAR(BKE_brush_material_paint_correction_apply_value(correction, 0.0f, 1.0f, 0.25f),
              0.25f,
              1e-4f);

  BKE_curvemapping_free(curve);
}

TEST(paint_material_correction, curve_without_mapping_is_skipped)
{
  BrushMaterialPaintCorrection correction;
  correction.flag |= BRUSH_MATERIAL_PAINT_CORRECTION_ENABLED;
  correction.flag |= BRUSH_MATERIAL_PAINT_CORRECTION_CURVE;
  correction.curve = nullptr;

  EXPECT_FLOAT_EQ(BKE_brush_material_paint_correction_apply_value(correction, 0.0f, 1.0f, 0.25f),
                  0.25f);
  float rgb[3] = {0.25f, 0.5f, 0.75f};
  BKE_brush_material_paint_correction_apply_rgb(correction, rgb);
  EXPECT_FLOAT_EQ(rgb[0], 0.25f);
  EXPECT_FLOAT_EQ(rgb[1], 0.5f);
  EXPECT_FLOAT_EQ(rgb[2], 0.75f);
}

}  // namespace blender
