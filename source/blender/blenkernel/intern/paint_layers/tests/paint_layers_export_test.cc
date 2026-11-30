/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * The export templates' own logic: the channel-label matching a preset reads, the name resolver
 * that turns a template's pattern into a file path, the strict preset reader, and the plan's
 * diagnostics (a collision, a JPEG that would drop alpha, a slot naming an unknown map).
 */

#include "testing/testing.h"

#include "BKE_gtest_base.hh"
#include "BKE_main.hh"
#include "BKE_material.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_export.hh"

#include "BLI_fileops.h"
#include "BLI_path_utils.hh"
#include "BLI_system.h"
#include "BLI_tempfile.h"
#include "BLI_utildefines.h"

#include BLI_SYSTEM_PID_H

#include "DNA_material_types.h"
#include "DNA_scene_types.h"

#include <cstring>
#include <fstream>
#include <string>

namespace blender::bke::tests {

class PaintLayersExportTest : public BlenderGTestBase {
 protected:
  Main *bmain = nullptr;
  Material *ma = nullptr;
  std::string temp_dir;

  void SetUp() override
  {
    bmain = BKE_main_new();
    ma = BKE_material_add(bmain, "ExportTest");

    char temp_dir_c[FILE_MAX];
    BLI_temp_directory_path_get(temp_dir_c, sizeof(temp_dir_c));
    temp_dir = std::string(temp_dir_c) + SEP_STR + "blender_paint_layers_export_test_" +
               std::to_string(getpid());
    if (!BLI_exists(temp_dir.c_str())) {
      BLI_dir_create_recursive(temp_dir.c_str());
    }
  }

  void TearDown() override
  {
    if (BLI_exists(temp_dir.c_str())) {
      BLI_delete(temp_dir.c_str(), true, true);
    }
    BKE_main_free(bmain);
  }

  /** Write \a content as one preset file and read it back through the template reader. */
  bool read_preset(const std::string &file_name,
                   const std::string &content,
                   paint_layers_export::Template &r_template,
                   std::string &r_error)
  {
    const std::string path = temp_dir + SEP_STR + file_name;
    {
      std::ofstream out(path);
      out << content;
    }
    r_template = paint_layers_export::Template();
    r_error.clear();
    return paint_layers_export::template_read_file(path, r_template, r_error);
  }

  /** The channels the plan test's slots name, so no "not active" warning can join in. */
  void enable_channel(const eMaterialPaintChannel channel)
  {
    ma->paint_layers_channels |= uint32_t(1) << int(channel);
  }
};

/* -------------------------------------------------------------------- */
/** \name Channel Labels
 * \{ */

TEST_F(PaintLayersExportTest, label_key_squeezes_case_and_separators)
{
  using namespace paint_layers_export;
  EXPECT_EQ(label_key("Base Color"), "basecolor");
  EXPECT_EQ(label_key("BaseColor"), "basecolor");
  EXPECT_EQ(label_key("base_color"), "basecolor");
  EXPECT_EQ(label_key("BASE_COLOR"), "basecolor");
  EXPECT_EQ(label_key(""), "");
}

TEST_F(PaintLayersExportTest, channel_from_label_matches_every_spelling)
{
  using namespace paint_layers_export;
  EXPECT_EQ(channel_from_label("Base Color"), PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  EXPECT_EQ(channel_from_label("BaseColor"), PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  EXPECT_EQ(channel_from_label("base_color"), PAINT_MATERIAL_CHANNEL_BASE_COLOR);
}

TEST_F(PaintLayersExportTest, channel_from_label_unknown_returns_minus_one)
{
  using namespace paint_layers_export;
  EXPECT_EQ(channel_from_label("No Such Channel"), -1);
  EXPECT_EQ(channel_from_label(""), -1);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Name Resolution
 * \{ */

TEST_F(PaintLayersExportTest, name_resolve_substitutes_tokens)
{
  using namespace paint_layers_export;
  NameContext ctx;
  ctx.project = "Project";
  ctx.mesh = "Cube";
  ctx.material = "Mat";
  ctx.channel = "Roughness";
  EXPECT_EQ(name_resolve("$mesh_$material_$channel", ctx), "Cube_Mat_Roughness");
  /* Case-insensitive, so a preset's `$MESH` reads the same as `$mesh`. A token with no value
   * resolves to nothing, and the empty segment its absence leaves is discarded. */
  EXPECT_EQ(name_resolve("$MESH/$COLORSPACE", ctx), "Cube");
  /* A token ends at a word boundary: a longer word starting with a token's letters is text. */
  EXPECT_EQ(name_resolve("$materials", ctx), "$materials");
}

TEST_F(PaintLayersExportTest, name_resolve_drops_group_without_value)
{
  using namespace paint_layers_export;
  NameContext ctx;
  ctx.project = "Project";
  ctx.material = "Project";
  ctx.udim = "";
  /* The group names a token with no value: the whole group vanishes, dot included. */
  EXPECT_EQ(name_resolve("$material(.$udim)", ctx), "Project");
  /* A group without tokens is literal text. */
  EXPECT_EQ(name_resolve("$material_(final)", ctx), "Project_(final)");
}

TEST_F(PaintLayersExportTest, name_resolve_sanitizes_segments)
{
  using namespace paint_layers_export;
  NameContext ctx;
  ctx.project = "Project";
  /* Illegal filename bytes become underscores, so two names cannot collapse into one. */
  EXPECT_EQ(name_resolve("$project:name?", ctx), "Project_name_");
  /* A Windows-style trailing dot and space are trimmed. */
  EXPECT_EQ(name_resolve("$project. ", ctx), "Project");
}

TEST_F(PaintLayersExportTest, name_resolve_splits_and_rejoins_folders)
{
  using namespace paint_layers_export;
  NameContext ctx;
  ctx.project = "Project";
  /* Nested `/` build subfolders, and empty segments are discarded rather than doubled. */
  EXPECT_EQ(name_resolve("$project//sub/$project", ctx), "Project/sub/Project");
}

TEST_F(PaintLayersExportTest, name_resolve_drops_parent_segments)
{
  using namespace paint_layers_export;
  NameContext ctx;
  ctx.project = "Project";
  /* A pattern or a name carrying ".." must not climb out of the export folder. */
  EXPECT_EQ(name_resolve("../$project", ctx), "Project");
  EXPECT_EQ(name_resolve("$project/../secret", ctx), "Project/secret");
}

TEST_F(PaintLayersExportTest, name_resolve_keeps_udim_marker)
{
  using namespace paint_layers_export;
  NameContext ctx;
  ctx.project = "Project";
  ctx.udim = "1001";
  /* `<UDIM>` is the one `<...>` spelling that survives sanitizing. */
  EXPECT_EQ(name_resolve("$project_<UDIM>", ctx), "Project_<UDIM>");
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Template Reader
 * \{ */

TEST_F(PaintLayersExportTest, template_read_file_accepts_a_valid_preset)
{
  using namespace paint_layers_export;
  Template parsed;
  std::string error;
  const bool ok = read_preset("valid.json",
                              R"({
        "name": "Test Engine",
        "outputs": [
          {
            "name_pattern": "$material_ORM",
            "file_type": "PNG",
            "file_bits": 16,
            "slot_mode": "R_G_B_A",
            "slots": {"r": "Roughness", "g": "Roughness", "b": "MESH:AO", "a": ""}
          }
        ]
      })",
                              parsed,
                              error);
  ASSERT_TRUE(ok) << error;
  EXPECT_EQ(parsed.name, "Test Engine");
  ASSERT_EQ(parsed.outputs.size(), 1);
  EXPECT_EQ(parsed.outputs[0].file_bits, 16);
  ASSERT_EQ(parsed.outputs[0].slots.size(), 4);
  EXPECT_EQ(parsed.outputs[0].slots[2].second, "MESH:AO");
  EXPECT_EQ(parsed.outputs[0].slots[3].second, SOURCE_NONE);
}

TEST_F(PaintLayersExportTest, template_read_file_refuses_unknown_format)
{
  using namespace paint_layers_export;
  Template parsed;
  std::string error;
  EXPECT_FALSE(read_preset("format.json",
                           R"({
        "name": "Bad Format",
        "outputs": [
          {"name_pattern": "$material", "file_type": "WEBP", "slots": {"rgb": "Base Color"}}
        ]
      })",
                           parsed,
                           error));
  EXPECT_NE(error.find("unknown file format"), std::string::npos) << error;
}

TEST_F(PaintLayersExportTest, template_read_file_refuses_unknown_slot_mode)
{
  using namespace paint_layers_export;
  Template parsed;
  std::string error;
  EXPECT_FALSE(read_preset("slot_mode.json",
                           R"({
        "name": "Bad Slot Mode",
        "outputs": [
          {"name_pattern": "$material", "slot_mode": "PACKED", "slots": {"x": "Base Color"}}
        ]
      })",
                           parsed,
                           error));
  EXPECT_NE(error.find("unknown slot_mode"), std::string::npos) << error;
}

TEST_F(PaintLayersExportTest, template_read_file_refuses_broken_overwrite_component)
{
  using namespace paint_layers_export;
  Template parsed;
  std::string error;
  EXPECT_FALSE(read_preset("overwrites.json",
                           R"({
        "name": "Bad Overwrite",
        "outputs": [
          {
            "name_pattern": "$material",
            "slot_mode": "RGB",
            "slots": {"rgb": "Base Color"},
            "overwrites": {"x": "Metallic"}
          }
        ]
      })",
                           parsed,
                           error));
  EXPECT_NE(error.find("overwrite of 'x'"), std::string::npos) << error;
}

TEST_F(PaintLayersExportTest, template_read_file_refuses_template_without_any_mode)
{
  using namespace paint_layers_export;
  Template parsed;
  std::string error;
  EXPECT_FALSE(read_preset("empty.json", R"({"name": "Exports Nothing"})", parsed, error));
  EXPECT_NE(error.find("neither channel_outputs nor any output"), std::string::npos) << error;
}

TEST_F(PaintLayersExportTest, template_read_file_refuses_unknown_channel_case)
{
  using namespace paint_layers_export;
  Template parsed;
  std::string error;
  EXPECT_FALSE(read_preset("channel_case.json",
                           R"({
                             "name": "Bad Case",
                             "channel_outputs": {
                               "enabled": true,
                               "channel_case": "TITLE",
                               "pattern": "$mesh_$channel"
                             }
                           })",
                           parsed,
                           error));
  EXPECT_NE(error.find("unknown channel_case"), std::string::npos) << error;
}

TEST_F(PaintLayersExportTest, template_read_file_refuses_unknown_schema)
{
  using namespace paint_layers_export;
  Template parsed;
  std::string error;
  EXPECT_FALSE(read_preset("schema.json",
                           R"({
                             "schema": 2,
                             "name": "Future",
                             "channel_outputs": {"enabled": true, "pattern": "$mesh_$channel"}
                           })",
                           parsed,
                           error));
  EXPECT_NE(error.find("unsupported schema"), std::string::npos) << error;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Plan
 * \{ */

TEST_F(PaintLayersExportTest, plan_build_flags_both_sides_of_a_collision)
{
  using namespace paint_layers_export;
  enable_channel(PAINT_MATERIAL_CHANNEL_ROUGHNESS);
  enable_channel(PAINT_MATERIAL_CHANNEL_METALLIC);

  Template template_;
  template_.name = "Collision";
  TemplateOutput first;
  first.name_pattern = "$material_ORM";
  first.slot_mode = "R_G_B";
  first.slots.append({"r", "Roughness"});
  first.slots.append({"g", "Roughness"});
  first.slots.append({"b", "Metallic"});
  template_.outputs.append(first);
  /* The same pattern again: both outputs resolve to one file and both are skipped, so the file
   * is not written with the second one's texels over the first's. */
  template_.outputs.append(first);

  const Vector<PlannedOutput> plan = plan_build(*ma, template_, "Project", "Cube", "");
  ASSERT_EQ(plan.size(), 2);
  EXPECT_TRUE(plan[0].skipped);
  EXPECT_TRUE(plan[1].skipped);
  EXPECT_EQ(plan[0].severity(), IssueSeverity::ERROR);
  EXPECT_EQ(plan[1].severity(), IssueSeverity::ERROR);
  /* The resolved slot the executor reads carries the same source as the id string. */
  ASSERT_EQ(plan[0].resolved_slots.size(), 3);
  EXPECT_EQ(plan[0].resolved_slots[0].second.kind, ResolvedSource::Kind::Channel);
  EXPECT_EQ(plan[0].resolved_slots[0].second.channel, PAINT_MATERIAL_CHANNEL_ROUGHNESS);
}

TEST_F(PaintLayersExportTest, plan_build_warns_about_jpeg_alpha)
{
  using namespace paint_layers_export;
  enable_channel(PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  enable_channel(PAINT_MATERIAL_CHANNEL_ALPHA);

  Template template_;
  template_.name = "JPEG Alpha";
  TemplateOutput output;
  output.name_pattern = "$material_color";
  output.file_type = "JPEG";
  output.slot_mode = "RGB_A";
  output.slots.append({"rgb", "Base Color"});
  output.slots.append({"a", "Alpha"});
  template_.outputs.append(output);

  const Vector<PlannedOutput> plan = plan_build(*ma, template_, "Project", "Cube", "");
  ASSERT_EQ(plan.size(), 1);
  /* A warning, not an error: the file is still written, without the alpha. */
  EXPECT_FALSE(plan[0].skipped);
  EXPECT_EQ(plan[0].severity(), IssueSeverity::WARNING);
  EXPECT_TRUE(plan[0].has_alpha_slot());
}

TEST_F(PaintLayersExportTest, plan_build_skips_an_unknown_slot_map)
{
  using namespace paint_layers_export;
  enable_channel(PAINT_MATERIAL_CHANNEL_ROUGHNESS);

  Template template_;
  template_.name = "Unknown Map";
  TemplateOutput output;
  output.name_pattern = "$material_pack";
  output.slot_mode = "R_G_B";
  output.slots.append({"r", "Roughness"});
  output.slots.append({"g", "CONV:No Such Formula"});
  output.slots.append({"b", "MESH:No Such Map"});
  template_.outputs.append(output);

  const Vector<PlannedOutput> plan = plan_build(*ma, template_, "Project", "Cube", "");
  ASSERT_EQ(plan.size(), 1);
  EXPECT_TRUE(plan[0].skipped);
  EXPECT_EQ(plan[0].severity(), IssueSeverity::ERROR);
  /* The manifest's skip reason names the first error, not whatever diagnostic came last. */
  EXPECT_FALSE(plan[0].skip_reason.empty());
  EXPECT_EQ(plan[0].skip_reason, plan[0].issues[0].second);
}

TEST_F(PaintLayersExportTest, plan_build_treats_none_as_an_unassigned_component)
{
  using namespace paint_layers_export;
  enable_channel(PAINT_MATERIAL_CHANNEL_AO);
  enable_channel(PAINT_MATERIAL_CHANNEL_ROUGHNESS);
  enable_channel(PAINT_MATERIAL_CHANNEL_METALLIC);

  Template template_;
  template_.name = "Packed With None";
  TemplateOutput output;
  output.name_pattern = "$material_ORM";
  output.slot_mode = "R_G_B_A";
  output.slots.append({"r", "AO"});
  output.slots.append({"g", "Roughness"});
  output.slots.append({"b", "Metallic"});
  output.slots.append({"a", "NONE"});
  template_.outputs.append(output);

  const Vector<PlannedOutput> plan = plan_build(*ma, template_, "Project", "Cube", "");
  ASSERT_EQ(plan.size(), 1);
  EXPECT_FALSE(plan[0].skipped) << plan[0].skip_reason;
  EXPECT_EQ(plan[0].severity(), IssueSeverity::OK);
  ASSERT_EQ(plan[0].resolved_slots.size(), 4);
  EXPECT_EQ(plan[0].resolved_slots[3].second.kind, ResolvedSource::Kind::None);
  /* An unassigned alpha must not make the file write RGBA. */
  EXPECT_FALSE(plan[0].has_alpha_slot());
}

TEST_F(PaintLayersExportTest, plan_build_writes_scalars_as_gray_and_colors_as_rgb)
{
  using namespace paint_layers_export;
  enable_channel(PAINT_MATERIAL_CHANNEL_BASE_COLOR);
  enable_channel(PAINT_MATERIAL_CHANNEL_ROUGHNESS);

  Template template_;
  template_.name = "Individual";
  template_.channel_outputs.enabled = true;
  template_.channel_outputs.pattern = "$material_$channel";

  const Vector<PlannedOutput> plan = plan_build(*ma, template_, "Project", "Cube", "");
  ASSERT_EQ(plan.size(), 2);
  for (const PlannedOutput &output : plan) {
    if (output.channel == PAINT_MATERIAL_CHANNEL_BASE_COLOR) {
      EXPECT_EQ(output.slot_mode, "RGB");
      EXPECT_TRUE(output.is_color);
    }
    else if (output.channel == PAINT_MATERIAL_CHANNEL_ROUGHNESS) {
      EXPECT_EQ(output.slot_mode, "GRAY");
      EXPECT_FALSE(output.is_color);
    }
  }
}

TEST_F(PaintLayersExportTest, plan_build_skips_rgba_without_a_primary_source)
{
  using namespace paint_layers_export;
  enable_channel(PAINT_MATERIAL_CHANNEL_ALPHA);

  Template template_;
  template_.name = "Alpha Only";
  TemplateOutput output;
  output.name_pattern = "$material_color";
  output.slot_mode = "RGB_A";
  output.slots.append({"rgb", "NONE"});
  output.slots.append({"a", "Alpha"});
  template_.outputs.append(output);

  const Vector<PlannedOutput> plan = plan_build(*ma, template_, "Project", "Cube", "");
  ASSERT_EQ(plan.size(), 1);
  EXPECT_TRUE(plan[0].skipped);
  EXPECT_NE(plan[0].skip_reason.find("rgb slot needs a map"), std::string::npos);
}

TEST_F(PaintLayersExportTest, plan_build_skips_a_mesh_map_that_was_never_baked)
{
  using namespace paint_layers_export;
  Template template_;
  template_.name = "Unbaked";
  TemplateOutput output;
  output.name_pattern = "$material_ao";
  output.slot_mode = "GRAY";
  output.slots.append({"gray", "MESH:AO"});
  template_.outputs.append(output);

  const Vector<PlannedOutput> plan = plan_build(*ma, template_, "Project", "Cube", "");
  ASSERT_EQ(plan.size(), 1);
  EXPECT_TRUE(plan[0].skipped);
  EXPECT_NE(plan[0].skip_reason.find("has not baked"), std::string::npos);
}

TEST_F(PaintLayersExportTest, plan_build_keeps_the_template_index_of_a_disabled_output)
{
  using namespace paint_layers_export;
  enable_channel(PAINT_MATERIAL_CHANNEL_ROUGHNESS);

  Template template_;
  template_.name = "Disabled First";
  TemplateOutput disabled;
  disabled.enabled = false;
  disabled.name_pattern = "$material_disabled";
  disabled.slots.append({"rgb", "Roughness"});
  template_.outputs.append(disabled);

  TemplateOutput enabled;
  enabled.name_pattern = "$material_enabled";
  enabled.slots.append({"rgb", "Roughness"});
  template_.outputs.append(enabled);

  const Vector<PlannedOutput> plan = plan_build(*ma, template_, "Project", "Cube", "");
  ASSERT_EQ(plan.size(), 1);
  /* The index addresses #Template::outputs, not the list of enabled outputs: the collision
   * message reads the pattern through it. */
  EXPECT_EQ(plan[0].output_index, 1);
}

/** \} */

}  // namespace blender::bke::tests
