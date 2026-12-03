/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * The export plan and its executor.
 *
 * The plan resolves every name and every diagnostic before the first pixel is written; the
 * executor composites, packs and saves exactly what the plan described. The two halves are one
 * file on purpose: the diagnostics read the same source table the executor resolves, so the
 * warning the user sees and the file they get cannot drift apart.
 */

#include "BKE_paint_layers_export.hh"

#include "paint_layers_export_intern.hh"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <memory>
#include <optional>
#include <utility>

#include "BLI_fileops.h"
#include "BLI_index_range.hh"
#include "BLI_listbase_iterator.hh"
#include "BLI_map.hh"
#include "BLI_math_vector.h"
#include "BLI_math_vector_types.hh"
#include "BLI_path_utils.hh"
#include "BLI_string.h"
#include "BLI_utildefines.h"

#include "BKE_global.hh"
#include "BKE_image.hh"
#include "BKE_image_format.hh"
#include "BKE_image_partial_update.hh"
#include "BKE_image_save.hh"
#include "BKE_lib_id.hh"
#include "BKE_main.hh"
#include "BKE_paint.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_composite.hh"
#include "BKE_report.hh"

#include "DNA_image_types.h"
#include "DNA_scene_types.h"

#include "IMB_colormanagement.hh"
#include "IMB_imbuf.hh"
#include "IMB_imbuf_types.hh"

namespace blender::paint_layers_export {

/* -------------------------------------------------------------------- */
/** \name Sources
 *
 * The source table: what a slot's source id resolves to, what channels it needs, and whether it
 * is a colour map. The derived maps' formulas are the Khronos spec-gloss equivalence the engine
 * presets were written against, with one adjustment for this stack: the dielectric F0 follows the
 * Principled BSDF's own rule (`f0 *= 2.0 * Specular IOR Level`, so the default 0.5 stays 0.04),
 * where the reference materials hard-code 0.04.
 * \{ */

namespace {

/** The derived map a `CONV:` source id names, from the static registry the resolved sources point
 * into. */
const ConvInfo *conv_info(const std::string &source)
{
  static const Vector<ConvInfo> registry = {
      {ConvMap::Diffuse,
       "Diffuse",
       {PAINT_MATERIAL_CHANNEL_BASE_COLOR, PAINT_MATERIAL_CHANNEL_METALLIC},
       true,
       false},
      {ConvMap::Specular,
       "Specular",
       {PAINT_MATERIAL_CHANNEL_BASE_COLOR, PAINT_MATERIAL_CHANNEL_METALLIC},
       true,
       false},
      {ConvMap::Glossiness, "Glossiness", {PAINT_MATERIAL_CHANNEL_ROUGHNESS}, false, false},
      {ConvMap::NormalOpenGL, "Normal OpenGL", {PAINT_MATERIAL_CHANNEL_NORMAL}, false, false},
      {ConvMap::NormalDirectX, "Normal DirectX", {PAINT_MATERIAL_CHANNEL_NORMAL}, false, true},
  };
  const std::string label = source.substr(strlen(CONV_PREFIX));
  for (const ConvInfo &info : registry) {
    if (label_key(info.label) == label_key(label)) {
      return &info;
    }
  }
  return nullptr;
}

/** The baked mesh map a `MESH:` source id names, or -1. */
int mesh_map_from_label(const std::string &source)
{
  const std::string key = label_key(source.substr(strlen(MESH_PREFIX)));
  struct MeshMapName {
    int type;
    Vector<const char *> labels;
  };
  static const Vector<MeshMapName> names = {
      /* The first spelling is the RNA's own; the rest are the reference vocabulary a preset may
       * have been written against. */
      {MA_MESH_MAP_AO, {"Ambient Occlusion", "AO"}},
      {MA_MESH_MAP_CURVATURE, {"Curvature"}},
      {MA_MESH_MAP_NORMAL_WORLD, {"Normal (World)", "World Space Normal"}},
      {MA_MESH_MAP_NORMAL_OBJECT, {"Normal (Object)"}},
      {MA_MESH_MAP_ID_OBJECT, {"Object ID"}},
      {MA_MESH_MAP_ID_MATERIAL, {"Material ID"}},
      {MA_MESH_MAP_EDGE, {"Edge", "Edge/Bevel"}},
      {MA_MESH_MAP_THICKNESS, {"Thickness"}},
      {MA_MESH_MAP_UV_BORDER, {"UV Border", "UV Border Distance"}},
      {MA_MESH_MAP_POSITION, {"Position"}},
      {MA_MESH_MAP_NORMAL_TANGENT, {"Normal (Tangent)", "Tangent Space Normal", "Normal"}},
      {MA_MESH_MAP_BENT_NORMAL, {"Bent Normal", "Normal (Bent)"}},
      {MA_MESH_MAP_PACKING, {"Packing", "Packed"}},
  };
  for (const MeshMapName &entry : names) {
    for (const char *label : entry.labels) {
      if (label_key(label) == key) {
        return entry.type;
      }
    }
  }
  return -1;
}

/** Whether \a text starts with \a prefix, ignoring ASCII case. */
bool starts_with_ci(const std::string &text, const char *prefix)
{
  const size_t len = strlen(prefix);
  return text.size() >= len && BLI_strncasecmp(text.c_str(), prefix, len) == 0;
}

ResolvedSource resolve_source(const std::string &source)
{
  ResolvedSource resolved;
  /* An empty string and the template vocabulary's explicit "NONE" both mean "no map": a packed map
   * regularly carries one (Godot's ORM alpha, Unreal's packed blue), and that component must read
   * as zero rather than as an unknown channel. */
  if (source.empty() || source == SOURCE_NONE || label_key(source) == "none") {
    return resolved;
  }
  if (starts_with_ci(source, CONV_PREFIX)) {
    const std::string label = source.substr(strlen(CONV_PREFIX));
    resolved.kind = ResolvedSource::Kind::Conv;
    resolved.label = label;
    resolved.conv = conv_info(source);
    if (resolved.conv == nullptr) {
      resolved.kind = ResolvedSource::Kind::Unknown;
      return resolved;
    }
    resolved.label = resolved.conv->label;
    resolved.is_color = resolved.conv->is_color;
    return resolved;
  }
  if (starts_with_ci(source, MESH_PREFIX)) {
    const std::string label = source.substr(strlen(MESH_PREFIX));
    resolved.kind = ResolvedSource::Kind::MeshMap;
    resolved.label = label;
    resolved.mesh_map_type = mesh_map_from_label(source);
    if (resolved.mesh_map_type == -1) {
      resolved.kind = ResolvedSource::Kind::Unknown;
    }
    return resolved;
  }
  resolved.kind = ResolvedSource::Kind::Channel;
  resolved.channel = channel_from_label(source);
  resolved.label = source;
  if (resolved.channel == -1) {
    resolved.kind = ResolvedSource::Kind::Unknown;
  }
  else {
    resolved.is_color =
        BKE_paint_material_channel_info(eMaterialPaintChannel(resolved.channel)).is_color;
  }
  return resolved;
}

/** The file format, normalized to the executor's own spelling. */
std::string canonical_file_type(const std::string &file_type)
{
  if (ELEM(file_type, "JPEG", "JPG")) {
    return "JPEG";
  }
  if (ELEM(file_type, "TARGA", "TGA")) {
    return "TARGA";
  }
  if (ELEM(file_type, "OPEN_EXR", "EXR")) {
    return "OPEN_EXR";
  }
  return "PNG";
}

std::string extension_of(const std::string &file_type)
{
  if (file_type == "JPEG") {
    return "jpg";
  }
  if (file_type == "TARGA") {
    return "tga";
  }
  if (file_type == "OPEN_EXR") {
    return "exr";
  }
  return "png";
}

/** The template's forced format, or empty when it leaves every output its own. */
std::string forced_file_type(const int8_t force_type)
{
  switch (force_type) {
    case MA_PAINT_EXPORT_FILE_PNG:
      return "PNG";
    case MA_PAINT_EXPORT_FILE_JPEG:
      return "JPEG";
    case MA_PAINT_EXPORT_FILE_TARGA:
      return "TARGA";
    case MA_PAINT_EXPORT_FILE_OPEN_EXR:
      return "OPEN_EXR";
    default:
      return "";
  }
}

}  // namespace

/** \} */

/* -------------------------------------------------------------------- */
/** \name Plan
 * \{ */

IssueSeverity PlannedOutput::severity() const
{
  for (const auto &[severity, message] : issues) {
    if (severity == IssueSeverity::ERROR) {
      return IssueSeverity::ERROR;
    }
  }
  return issues.is_empty() ? IssueSeverity::OK : IssueSeverity::WARNING;
}

void PlannedOutput::add_issue(const IssueSeverity severity, std::string message)
{
  if (severity == IssueSeverity::ERROR) {
    skipped = true;
    /* The first error is the reason the file is skipped; a later diagnostic may be a warning,
     * and the manifest must not name it as the cause. */
    if (skip_reason.empty()) {
      skip_reason = message;
    }
  }
  issues.append({severity, std::move(message)});
}

namespace {

/** One slot the plan resolved, with the diagnostics of its own source. */
struct PlannedSlot {
  std::string component;
  ResolvedSource source;
};

/** Whether the material owns a baked atlas for \a mesh_map_type. */
bool mesh_map_atlas_present(const Material &ma, const int mesh_map_type)
{
  for (const MaterialMeshMapSlot &slot : ma.mesh_map_slots) {
    if (slot.type == mesh_map_type && slot.image != nullptr) {
      return true;
    }
  }
  return false;
}

/** The source id a planned slot carries, as the executor re-resolves it. */
std::string source_id_of(const ResolvedSource &source)
{
  switch (source.kind) {
    case ResolvedSource::Kind::Channel:
      return channel_label(source.channel);
    case ResolvedSource::Kind::Conv:
      return std::string(CONV_PREFIX) + source.conv->label;
    case ResolvedSource::Kind::MeshMap:
      return std::string(MESH_PREFIX) + source.label;
    default:
      return std::string(SOURCE_NONE);
  }
}

/** The per-channel override of \a channel, or null. Matched like every label comparison. */
const TemplateChannelOverride *override_for(const TemplateChannelOutputs &block, const int channel)
{
  const std::string key = label_key(channel_label(channel));
  for (const TemplateChannelOverride &override : block.overrides) {
    if (label_key(override.channel) == key) {
      return &override;
    }
  }
  return nullptr;
}

/**
 * Resolve one output map into a planned file. \a pattern comes in already chosen (the per-channel
 * block names its own); \a set_channel_name true derives the name's `$channel` from the first
 * assigned slot, false keeps the caller's (a per-channel file's tokenized channel name).
 */
PlannedOutput plan_output(const Material &ma,
                          const std::string &pattern,
                          const Vector<PlannedSlot> &slots,
                          const Vector<std::pair<std::string, std::string>> &overwrites,
                          const NameContext &ctx_base,
                          const std::string &slot_mode,
                          std::string file_type,
                          int file_bits,
                          const int output_index,
                          const int channel,
                          const bool set_channel_name)
{
  PlannedOutput planned;
  planned.output_index = output_index;
  planned.channel = channel;
  planned.name_pattern = pattern;

  planned.file_type = canonical_file_type(file_type);
  planned.file_bits = file_bits;

  /* Not every format has every depth, and the save pipeline cannot invent one: a forced 32-bit PNG
   * or an 8-bit OpenEXR would either fail or silently write something other than the plan said.
   * Clamp here, once, where every output passes through. */
  if (ELEM(planned.file_type, "JPEG", "TARGA") && planned.file_bits != 8) {
    planned.add_issue(IssueSeverity::WARNING,
                      "'" + planned.file_type + "' is 8-bit only; the depth was reduced to 8");
    planned.file_bits = 8;
  }
  else if (planned.file_type == "PNG" && planned.file_bits == 32) {
    planned.add_issue(IssueSeverity::WARNING, "PNG is 8 or 16 bit; the depth was reduced to 16");
    planned.file_bits = 16;
  }
  else if (planned.file_type == "OPEN_EXR" && planned.file_bits == 8) {
    planned.add_issue(IssueSeverity::WARNING,
                      "OpenEXR is 16 or 32 bit; the depth was raised to 16");
    planned.file_bits = 16;
  }

  /* The file's colour-ness is its sources': one colour source makes it an sRGB file. */
  for (const PlannedSlot &slot : slots) {
    if (slot.source.kind != ResolvedSource::Kind::None && slot.source.is_color) {
      planned.is_color = true;
    }
  }

  NameContext ctx = ctx_base;
  ctx.colorspace = planned.is_color ? "sRGB" : "Non-Color";
  if (set_channel_name) {
    /* For a manual output map, $channel is the first slot with a map assigned: the most
     * significant one, and the one people name a file after ("_ORM" comes off the red). */
    for (const PlannedSlot &slot : slots) {
      if (slot.source.kind != ResolvedSource::Kind::None) {
        ctx.channel = slot.source.label;
        break;
      }
    }
  }

  const std::string stem = name_resolve(pattern, ctx);
  planned.relative_path = stem.empty() ? "" : stem + "." + extension_of(planned.file_type);
  if (stem.empty()) {
    planned.add_issue(IssueSeverity::ERROR, "The name resolves to an empty string");
  }

  int assigned = 0;
  for (const PlannedSlot &slot : slots) {
    switch (slot.source.kind) {
      case ResolvedSource::Kind::None:
        break;
      case ResolvedSource::Kind::Channel: {
        assigned++;
        if (!BKE_paint_layers_channel_in_set(ma, eMaterialPaintChannel(slot.source.channel))) {
          planned.add_issue(IssueSeverity::WARNING,
                            "Channel '" + slot.source.label + "' in the " + slot.component +
                                " slot is not active");
        }
        break;
      }
      case ResolvedSource::Kind::Conv: {
        assigned++;
        /* A derived map needs every channel its formula reads. */
        Vector<std::string> missing;
        for (const int required : slot.source.conv->required_channels) {
          if (!BKE_paint_layers_channel_in_set(ma, eMaterialPaintChannel(required))) {
            missing.append(channel_label(required));
          }
        }
        if (!missing.is_empty()) {
          std::string joined;
          for (const int i : missing.index_range()) {
            if (i > 0) {
              joined += ", ";
            }
            joined += missing[i];
          }
          planned.add_issue(IssueSeverity::ERROR,
                            "'" + slot.source.label + "' (" + slot.component +
                                ") needs the active channel(s): " + joined);
        }
        break;
      }
      case ResolvedSource::Kind::MeshMap: {
        assigned++;
        if (!mesh_map_atlas_present(ma, slot.source.mesh_map_type)) {
          planned.add_issue(IssueSeverity::ERROR,
                            "The " + slot.component + " slot needs the baked '" +
                                slot.source.label + "' atlas, which this material has not baked");
        }
        break;
      }
      case ResolvedSource::Kind::Unknown: {
        planned.add_issue(IssueSeverity::ERROR,
                          "The " + slot.component + " slot names an unknown map: '" +
                              slot.source.label + "'");
        break;
      }
    }
  }
  if (assigned == 0) {
    planned.add_issue(IssueSeverity::ERROR, "No slot has a map assigned");
  }

  /* The single-source modes need their one source: a file can be all-zero components, but the
   * colour of an RGB file (or the value of a GRAY one) has to come from somewhere. Without this,
   * a preset leaving that slot "NONE" would plan cleanly and crash the packing on a null buffer.
   */
  if (ELEM(slot_mode, "GRAY", "RGB", "RGB_A")) {
    const std::string primary = slot_mode == "GRAY" ? "gray" : "rgb";
    bool has_primary = false;
    for (const PlannedSlot &slot : slots) {
      if (slot.component == primary && slot.source.kind != ResolvedSource::Kind::None) {
        has_primary = true;
        break;
      }
    }
    if (!has_primary) {
      planned.add_issue(IssueSeverity::ERROR,
                        "The " + primary + " slot needs a map for a " + slot_mode + " output");
    }
  }

  /* Alpha in a format that drops it is lost in silence otherwise. */
  if (planned.file_type == "JPEG") {
    for (const PlannedSlot &slot : slots) {
      if (slot.component == "a" && slot.source.kind != ResolvedSource::Kind::None) {
        planned.add_issue(IssueSeverity::WARNING,
                          "JPEG has no alpha channel: it will be exported without it");
        break;
      }
    }
  }

  planned.slot_mode = slot_mode;
  for (const PlannedSlot &slot : slots) {
    planned.slots.append({slot.component, source_id_of(slot.source)});
    planned.resolved_slots.append({slot.component, slot.source});
  }
  for (const auto &[component, source_id] : overwrites) {
    /* The overwrite's source is validated like a slot's: an id the table does not know would
     * fail the export mid-run otherwise, where the plan had already promised the file. */
    const ResolvedSource source = resolve_source(source_id);
    if (source.kind == ResolvedSource::Kind::Unknown) {
      planned.add_issue(IssueSeverity::ERROR,
                        "The overwrite of the " + component +
                            " component names an unknown map: '" + source_id + "'");
    }
    planned.overwrites.append({component, source_id});
    planned.resolved_overwrites.append({component, source});
  }
  return planned;
}

}  // namespace

Vector<PlannedOutput> plan_build(const Material &ma,
                                 const Template &template_,
                                 const std::string &project_name,
                                 const std::string &mesh_name,
                                 const std::string &udim,
                                 const int8_t force_type,
                                 const int8_t force_bits)
{
  Vector<PlannedOutput> plan;

  const std::string forced_type = forced_file_type(force_type);
  const int forced_bits = (force_bits == MA_PAINT_EXPORT_BITS_TEMPLATE) ? 0 : int(force_bits);

  NameContext ctx_base;
  ctx_base.project = project_name;
  ctx_base.mesh = mesh_name;
  ctx_base.material = project_name;
  ctx_base.udim = udim;

  /* The per-channel block: one file per channel the material has, with its override applied. */
  const TemplateChannelOutputs &block = template_.channel_outputs;
  if (block.enabled) {
    for (const int channel : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
      if (!BKE_paint_layers_channel_in_set(ma, eMaterialPaintChannel(channel))) {
        /* The material does not use this channel: no file, and not even a warning -- an engine
         * template carries every channel its shader could read, and a material that paints half
         * of them exports exactly that half. */
        continue;
      }

      const TemplateChannelOverride *override = override_for(block, channel);
      const std::string pattern = (override != nullptr && !override->pattern.empty()) ?
                                      override->pattern :
                                      block.pattern;
      const std::string source = (override != nullptr && !override->source.empty()) ?
                                     override->source :
                                     channel_label(channel);
      const std::string file_type = !forced_type.empty() ? forced_type :
                                    (override != nullptr && !override->file_type.empty()) ?
                                                           override->file_type :
                                                           block.file_type;
      const int file_bits = forced_bits != 0 ? forced_bits :
                            (override != nullptr && override->file_bits != 0) ?
                                               override->file_bits :
                                               block.file_bits;

      NameContext ctx = ctx_base;
      ctx.channel = channel_token(channel_label(channel), block.channel_case);

      const ResolvedSource resolved = resolve_source(source);
      /* A colour or a direction needs three channels; every other channel is one scalar. A grey
       * file is then a real single-channel image rather than the same value tripled into RGB. */
      const bool needs_rgb =
          resolved.is_color ||
          (resolved.kind == ResolvedSource::Kind::Channel &&
           resolved.channel == PAINT_MATERIAL_CHANNEL_NORMAL) ||
          (resolved.kind == ResolvedSource::Kind::Conv &&
           ELEM(resolved.conv->map, ConvMap::NormalOpenGL, ConvMap::NormalDirectX));
      const std::string slot_mode = needs_rgb ? "RGB" : "GRAY";
      const std::string component = needs_rgb ? "rgb" : "gray";

      Vector<PlannedSlot> slots;
      slots.append({component, resolved});
      plan.append(plan_output(
          ma, pattern, slots, {}, ctx, slot_mode, file_type, file_bits, -1, channel, false));
    }
  }

  /* The packed outputs. */
  for (const int output_index : template_.outputs.index_range()) {
    const TemplateOutput &output = template_.outputs[output_index];
    if (!output.enabled) {
      continue;
    }
    const std::string file_type = !forced_type.empty() ? forced_type : output.file_type;
    const int file_bits = forced_bits != 0 ? forced_bits : output.file_bits;

    Vector<PlannedSlot> slots;
    for (const auto &[component, source_id] : output.slots) {
      slots.append({component, resolve_source(source_id)});
    }
    plan.append(plan_output(ma,
                            output.name_pattern,
                            slots,
                            output.overwrites,
                            ctx_base,
                            output.slot_mode,
                            file_type,
                            file_bits,
                            output_index,
                            -1,
                            true));
  }

  /* The collisions: two outputs that would write the same file. Without this the second silently
   * overwrites the first, and the user ends up with one texture fewer than the plan promised. */
  Map<std::string, int> seen;
  for (const int i : plan.index_range()) {
    PlannedOutput &planned = plan[i];
    if (planned.relative_path.empty()) {
      continue;
    }
    std::string key = planned.relative_path;
    std::transform(key.begin(), key.end(), key.begin(), [](const char c) {
      return std::tolower((unsigned char)c);
    });
    const int *first = seen.lookup_ptr(key);
    if (first == nullptr) {
      seen.add_new(key, i);
      continue;
    }
    PlannedOutput &other = plan[*first];
    const std::string planned_pattern = planned.output_index >= 0 ?
                                            template_.outputs[planned.output_index].name_pattern :
                                            "a per-channel output";
    const std::string other_pattern = other.output_index >= 0 ?
                                          template_.outputs[other.output_index].name_pattern :
                                          "a per-channel output";
    planned.add_issue(IssueSeverity::ERROR, "Name collision with '" + other_pattern + "'");
    if (other.severity() != IssueSeverity::ERROR) {
      other.add_issue(IssueSeverity::ERROR, "Name collision with '" + planned_pattern + "'");
    }
  }

  return plan;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Execution
 * \{ */

namespace {

/** A composited source, held as straight (un-premultiplied) scene-linear RGBA. */
struct SourceBuffer {
  Vector<float4> pixels;
  int width = 0;
  int height = 0;
  /** Whether the source resolved at all (a missing mesh-map atlas makes false). */
  bool ok = false;
};

/**
 * Whether the export may run at all: the gate the composite RNA function applies. A stale stack
 * is refused rather than exported half-updated, and a headless run proceeds (nothing there would
 * ever make the result fresh).
 */
bool export_gate(const Material &ma, ReportList *reports)
{
  const bool headless = (G_MAIN == nullptr) || (G_MAIN->wm.first == nullptr);
  if (BKE_paint_layers_bake_gate_decide(BKE_paint_layers_is_stale(ma), false, headless) ==
      PaintLayersBakeGateAction::Refuse)
  {
    BKE_report(reports,
               RPT_ERROR,
               "Paint layers bake is not up to date; run Material.paint_layers_bake_now first "
               "(the export writes the same pixels the Image Editor composites)");
    return false;
  }
  return true;
}

/** The name of the temporary image a source composites into. */
std::string scratch_image_name(const Material &ma, const std::string &what)
{
  return "PaintExport " + std::string(ma.id.name + 2) + " " + what;
}

/**
 * Composite one channel into a straight scene-linear buffer. The temporary image the composite
 * needs is created and freed here; the buffer outlives it. The composite's float result is
 * premultiplied by its own content alpha; the straight values the packing reads are recovered
 * here, so every consumer below works with the same reading.
 */
bool composite_channel_buffer(Main &bmain,
                              const Material &ma,
                              const int channel,
                              const Object *painted_object,
                              SourceBuffer &r_buffer,
                              ReportList *reports)
{
  /* Describe once for the dimensions the destination image must already have. */
  Vector<PaintMaterialCompositeImageLayer> image_layers;
  if (!BKE_paint_layers_composite_image_layers(ma,
                                               channel,
                                               image_layers,
                                               false,
                                               nullptr,
                                               nullptr,
                                               PAINT_TILE_NUMBER_BASE,
                                               painted_object))
  {
    return false;
  }
  int width = 0, height = 0;
  if (!BKE_paint_material_composite_stack_dimensions(image_layers, width, height) || width <= 0 ||
      height <= 0)
  {
    return false;
  }

  const std::string name = scratch_image_name(
      ma, BKE_paint_material_channel_info(eMaterialPaintChannel(channel)).ui_name);
  const float fill_color[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *image = BKE_image_add_generated(&bmain,
                                         width,
                                         height,
                                         name.c_str(),
                                         32,
                                         /*floatbuf=*/true,
                                         IMA_GENTYPE_BLANK,
                                         fill_color,
                                         /*stereo3d=*/false,
                                         /*is_data=*/false,
                                         /*tiled=*/false);
  if (image == nullptr) {
    return false;
  }
  /* The composite writes scene-linear values; the colorspace says so, or the save would encode
   * the bytes a second time. */
  STRNCPY(image->colorspace_settings.name,
          IMB_colormanagement_role_colorspace_name_get(COLOR_ROLE_SCENE_LINEAR));

  bool ok = BKE_paint_layers_composite_image(
      ma, channel, *image, nullptr, reports, PAINT_TILE_NUMBER_BASE, painted_object);

  if (ok) {
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
    if (ibuf == nullptr || ibuf->float_data() == nullptr) {
      ok = false;
    }
    else {
      const int64_t texel_count = int64_t(width) * height;
      const float *pixels = ibuf->float_data();
      r_buffer.pixels.resize(texel_count);
      for (const int64_t i : IndexRange(texel_count)) {
        const float4 premul(
            pixels[i * 4], pixels[i * 4 + 1], pixels[i * 4 + 2], pixels[i * 4 + 3]);
        if (premul.w > 0.0f && premul.w < 1.0f) {
          const float factor = 1.0f / premul.w;
          r_buffer.pixels[i] = float4(
              premul.x * factor, premul.y * factor, premul.z * factor, 1.0f);
        }
        else {
          r_buffer.pixels[i] = premul;
        }
      }
      r_buffer.width = width;
      r_buffer.height = height;
    }
    BKE_image_release_ibuf(image, ibuf, lock);
  }

  BKE_id_delete(&bmain, &image->id);
  r_buffer.ok = ok;
  return ok;
}

/** The buffer of a channel, through the cache: one composite serves every output that reads it. */
const SourceBuffer *buffer_for_channel(Main &bmain,
                                       const Material &ma,
                                       const int channel,
                                       const Object *painted_object,
                                       Map<int, SourceBuffer> &cache,
                                       ReportList *reports)
{
  const SourceBuffer *cached = cache.lookup_ptr(channel);
  if (cached != nullptr) {
    return cached->ok ? cached : nullptr;
  }
  SourceBuffer &buffer = cache.lookup_or_add(channel, SourceBuffer());
  composite_channel_buffer(bmain, ma, channel, painted_object, buffer, reports);
  return buffer.ok ? &buffer : nullptr;
}

/**
 * A derived map, computed from the cached channel composites. The normal encodes to the file's
 * own 0..1 here, after the green flip a DirectX map asks for, so the executor writes packed
 * values that are already what the file holds.
 */
bool buffer_for_conv(Main &bmain,
                     const Material &ma,
                     const ConvInfo &conv,
                     const Object *painted_object,
                     Map<int, SourceBuffer> &cache,
                     SourceBuffer &r_buffer,
                     ReportList *reports)
{
  /* The inputs are resolved in two passes, like the packing: every required channel is in the
   * cache before the first pointer is taken, so an add for the next one cannot move an entry an
   * earlier pointer already points into. The specular formula reads a channel its registry entry
   * does not list as required (Specular is optional, its absence keeps the default F0), so preload
   * that one here as well -- after the pointers, its insertion could reallocate the cache. */
  for (const int required : conv.required_channels) {
    if (buffer_for_channel(bmain, ma, required, painted_object, cache, reports) == nullptr) {
      return false;
    }
  }
  const SourceBuffer *level = nullptr;
  if (conv.map == ConvMap::Specular) {
    level = buffer_for_channel(
        bmain, ma, PAINT_MATERIAL_CHANNEL_SPECULAR, painted_object, cache, reports);
  }
  Vector<const SourceBuffer *> inputs;
  for (const int required : conv.required_channels) {
    inputs.append(&cache.lookup(required));
  }

  const SourceBuffer &first = *inputs[0];
  r_buffer.width = first.width;
  r_buffer.height = first.height;
  r_buffer.pixels.resize(first.pixels.size());
  r_buffer.ok = true;

  const int64_t texel_count = first.pixels.size();
  switch (conv.map) {
    case ConvMap::Glossiness: {
      const SourceBuffer &rough = *inputs[0];
      for (const int64_t i : IndexRange(texel_count)) {
        const float value = 1.0f - rough.pixels[i].x;
        r_buffer.pixels[i] = float4(value, value, value, 1.0f);
      }
      break;
    }
    case ConvMap::Diffuse: {
      const SourceBuffer &base = *inputs[0];
      const SourceBuffer &metallic = *inputs[1];
      for (const int64_t i : IndexRange(texel_count)) {
        const float4 &color = base.pixels[i];
        const float one_minus_metallic = 1.0f - metallic.pixels[i].x;
        r_buffer.pixels[i] = float4(color.x * one_minus_metallic,
                                    color.y * one_minus_metallic,
                                    color.z * one_minus_metallic,
                                    1.0f);
      }
      break;
    }
    case ConvMap::Specular: {
      const SourceBuffer &base = *inputs[0];
      const SourceBuffer &metallic = *inputs[1];
      /* The dielectric F0 follows the Principled BSDF's own rule: F0_from_ior(1.5) = 0.04,
       * scaled by `2.0 * Specular IOR Level`, so the level's default 0.5 stays 0.04. A material
       * without the Specular channel keeps the default. */
      for (const int64_t i : IndexRange(texel_count)) {
        const float level_value = level == nullptr ? 0.5f : level->pixels[i].x;
        const float f0 = std::clamp(0.08f * level_value, 0.0f, 1.0f);
        const float metal = metallic.pixels[i].x;
        const float4 &color = base.pixels[i];
        r_buffer.pixels[i] = float4(f0 * (1.0f - metal) + color.x * metal,
                                    f0 * (1.0f - metal) + color.y * metal,
                                    f0 * (1.0f - metal) + color.z * metal,
                                    1.0f);
      }
      break;
    }
    case ConvMap::NormalOpenGL:
    case ConvMap::NormalDirectX: {
      const SourceBuffer &normal = *inputs[0];
      /* The channel composite already holds the tangent-space normal in the file's encoded 0..1
       * form (the same encoding the Image Editor view shows and the byte bake writes); encoding it
       * again here would collapse the relief. Only the green convention differs between engines.
       */
      for (const int64_t i : IndexRange(texel_count)) {
        float4 direction = normal.pixels[i];
        if (conv.flip_green) {
          direction.y = 1.0f - direction.y;
        }
        r_buffer.pixels[i] = float4(direction.x, direction.y, direction.z, 1.0f);
      }
      break;
    }
  }
  return true;
}

/**
 * A baked mesh-map atlas, read straight into a buffer. The atlas is a data map of the material,
 * byte or float; a float atlas premultiplies like every float ImBuf, and the same un-premultiply
 * the channel composites get recovers its straight values.
 */
bool buffer_for_mesh_map(const Material &ma,
                         const int mesh_map_type,
                         SourceBuffer &r_buffer,
                         ReportList *reports)
{
  for (const MaterialMeshMapSlot &slot : ma.mesh_map_slots) {
    if (slot.type != mesh_map_type || slot.image == nullptr) {
      continue;
    }
    void *lock = nullptr;
    ImBuf *ibuf = BKE_image_acquire_ibuf(slot.image, nullptr, &lock);
    if (ibuf == nullptr) {
      BKE_image_release_ibuf(slot.image, ibuf, lock);
      continue;
    }
    const int64_t texel_count = int64_t(ibuf->x) * ibuf->y;
    r_buffer.width = ibuf->x;
    r_buffer.height = ibuf->y;
    r_buffer.pixels.resize(texel_count);
    if (const float *pixels = ibuf->float_data()) {
      for (const int64_t i : IndexRange(texel_count)) {
        const float4 premul(
            pixels[i * 4], pixels[i * 4 + 1], pixels[i * 4 + 2], pixels[i * 4 + 3]);
        if (premul.w > 0.0f && premul.w < 1.0f) {
          const float factor = 1.0f / premul.w;
          r_buffer.pixels[i] = float4(
              premul.x * factor, premul.y * factor, premul.z * factor, 1.0f);
        }
        else {
          r_buffer.pixels[i] = premul;
        }
      }
    }
    else if (const uint8_t *pixels = ibuf->byte_data()) {
      /* A byte buffer holds straight values in its own colorspace: data, for an atlas. */
      for (const int64_t i : IndexRange(texel_count)) {
        r_buffer.pixels[i] = float4(pixels[i * 4] / 255.0f,
                                    pixels[i * 4 + 1] / 255.0f,
                                    pixels[i * 4 + 2] / 255.0f,
                                    pixels[i * 4 + 3] / 255.0f);
      }
    }
    else {
      BKE_image_release_ibuf(slot.image, ibuf, lock);
      continue;
    }
    BKE_image_release_ibuf(slot.image, ibuf, lock);
    r_buffer.ok = true;
    return true;
  }
  return false;
}

/**
 * The packed pixels of one output map: the slots' straight values combined per the slot mode,
 * premultiplied by the result's own alpha -- the convention every float ImBuf holds, which the
 * save pipeline un-premultiplies where the file wants straight values.
 */
bool pack_output(const PlannedOutput &planned,
                 Main &bmain,
                 const Material &ma,
                 const Object *painted_object,
                 Map<int, SourceBuffer> &cache,
                 SourceBuffer &r_packed,
                 ReportList *reports)
{
  /* The resolved sources came with the plan; the executor never re-parses the ids. The buffers
   * are resolved in two passes: every composite and derived map is built first, and the pointers
   * are taken after, so neither the cache nor the scratch can reallocate under a pointer the
   * packing is holding. */
  Vector<SourceBuffer> scratch;
  /** Per slot: the scratch index, or -1 for a cached channel. */
  Vector<int> slot_scratch;
  /** Per slot: the channel a cached entry came from, or -1. */
  Vector<int> slot_channel;

  for (const auto &[component, source] : planned.resolved_slots) {
    switch (source.kind) {
      case ResolvedSource::Kind::Channel: {
        const SourceBuffer *buffer = buffer_for_channel(
            bmain, ma, source.channel, painted_object, cache, reports);
        if (buffer == nullptr) {
          BKE_reportf(reports,
                      RPT_ERROR,
                      "Export: could not composite '%s' for '%s'",
                      source.label.c_str(),
                      planned.relative_path.c_str());
          return false;
        }
        slot_scratch.append(-1);
        slot_channel.append(source.channel);
        break;
      }
      case ResolvedSource::Kind::Conv: {
        SourceBuffer conv_buffer;
        if (!buffer_for_conv(bmain, ma, *source.conv, painted_object, cache, conv_buffer, reports))
        {
          BKE_reportf(reports,
                      RPT_ERROR,
                      "Export: could not derive '%s' for '%s'",
                      source.label.c_str(),
                      planned.relative_path.c_str());
          return false;
        }
        slot_scratch.append(int(scratch.append_and_get_index(std::move(conv_buffer))));
        slot_channel.append(-1);
        break;
      }
      case ResolvedSource::Kind::MeshMap: {
        SourceBuffer mesh_buffer;
        if (!buffer_for_mesh_map(ma, source.mesh_map_type, mesh_buffer, reports)) {
          BKE_reportf(reports,
                      RPT_ERROR,
                      "Export: the baked atlas of '%s' is missing for '%s' (bake the mesh map "
                      "first)",
                      source.label.c_str(),
                      planned.relative_path.c_str());
          return false;
        }
        slot_scratch.append(int(scratch.append_and_get_index(std::move(mesh_buffer))));
        slot_channel.append(-1);
        break;
      }
      case ResolvedSource::Kind::None: {
        /* A packed map may leave a component deliberately empty ("NONE"): it writes as zero below,
         * and must not be mistaken for a source that failed to resolve. */
        slot_scratch.append(-1);
        slot_channel.append(-1);
        break;
      }
      default: {
        BKE_reportf(reports,
                    RPT_ERROR,
                    "Export: the %s slot of '%s' has no map assigned",
                    component.c_str(),
                    planned.relative_path.c_str());
        return false;
      }
    }
  }

  /* The pointers, now that nothing can move. An unassigned component carries no buffer: the
   * packing writes zero there. */
  Vector<const SourceBuffer *> slot_buffers;
  for (const int i : planned.resolved_slots.index_range()) {
    if (slot_scratch[i] >= 0) {
      slot_buffers.append(&scratch[slot_scratch[i]]);
    }
    else if (slot_channel[i] >= 0) {
      slot_buffers.append(&cache.lookup(slot_channel[i]));
    }
    else {
      slot_buffers.append(nullptr);
    }
  }
  if (slot_buffers.is_empty()) {
    BKE_reportf(reports,
                RPT_ERROR,
                "Export: '%s' has no slot with a map assigned",
                planned.relative_path.c_str());
    return false;
  }

  /* The first source that exists sizes the result. A component left "NONE" has no size of its
   * own, so it cannot be the first assigned slot, but an earlier component may still be empty. */
  const SourceBuffer *first = nullptr;
  for (const SourceBuffer *buffer : slot_buffers) {
    if (buffer != nullptr) {
      first = buffer;
      break;
    }
  }
  if (first == nullptr) {
    BKE_reportf(reports,
                RPT_ERROR,
                "Export: '%s' has no slot with a map assigned",
                planned.relative_path.c_str());
    return false;
  }

  /* One size: a stack composites at one size, and a mesh-map atlas joins the packing only when
   * it is the same size (a resample would silently change the pixels the plan promised). */
  for (const SourceBuffer *buffer : slot_buffers) {
    if (buffer == nullptr) {
      continue;
    }
    if (buffer->width != first->width || buffer->height != first->height) {
      BKE_reportf(reports,
                  RPT_ERROR,
                  "Export: the sources of '%s' have different sizes (%d x %d and %d x %d); "
                  "export the mesh map as its own file instead of packing it",
                  planned.relative_path.c_str(),
                  first->width,
                  first->height,
                  buffer->width,
                  buffer->height);
      return false;
    }
  }

  r_packed.width = first->width;
  r_packed.height = first->height;
  r_packed.pixels.resize(first->pixels.size());
  r_packed.ok = true;

  auto buffer_at = [&](const std::string &component) -> const SourceBuffer * {
    for (const int i : planned.resolved_slots.index_range()) {
      if (planned.resolved_slots[i].first == component) {
        return slot_buffers[i];
      }
    }
    return nullptr;
  };

  const int64_t texel_count = first->pixels.size();
  if (planned.slot_mode == "GRAY") {
    const SourceBuffer &source = *slot_buffers[0];
    for (const int64_t i : IndexRange(texel_count)) {
      const float value = source.pixels[i].x;
      r_packed.pixels[i] = float4(value, value, value, 1.0f);
    }
  }
  else if (planned.slot_mode == "RGB") {
    const SourceBuffer &source = *slot_buffers[0];
    for (const int64_t i : IndexRange(texel_count)) {
      r_packed.pixels[i] = float4(
          source.pixels[i].x, source.pixels[i].y, source.pixels[i].z, 1.0f);
    }
  }
  else if (planned.slot_mode == "RGB_A") {
    const SourceBuffer &color = *slot_buffers[0];
    const SourceBuffer *alpha_src = buffer_at("a");
    for (const int64_t i : IndexRange(texel_count)) {
      const float alpha = alpha_src == nullptr ? 1.0f : alpha_src->pixels[i].x;
      /* A float ImBuf is always premultiplied here (the save pipeline un-premultiplies before it
       * writes, keyed on the buffer's alpha flag). A data map whose alpha is itself a map value
       * (a normal's glossiness) has no transparent pixels, so keep its RGB recoverable at exactly
       * zero by storing the smallest alpha that quantizes to zero in the file. */
      const float stored_alpha = (!planned.is_color && alpha <= 0.0f) ? 1e-6f : alpha;
      r_packed.pixels[i] = float4(color.pixels[i].x * stored_alpha,
                                  color.pixels[i].y * stored_alpha,
                                  color.pixels[i].z * stored_alpha,
                                  stored_alpha);
    }
  }
  else if (ELEM(planned.slot_mode, "R_G_B", "R_G_B_A")) {
    const SourceBuffer *r_src = buffer_at("r");
    const SourceBuffer *g_src = buffer_at("g");
    const SourceBuffer *b_src = buffer_at("b");
    const SourceBuffer *alpha_src = buffer_at("a");
    for (const int64_t i : IndexRange(texel_count)) {
      const float alpha = alpha_src == nullptr ? 1.0f : alpha_src->pixels[i].x;
      /* A component the template left unassigned stays zero -- a MaskMap's detail slot written
       * with NONE means the engine reads flat zero there, not whatever the texel held. */
      const float r_value = r_src == nullptr ? 0.0f : r_src->pixels[i].x;
      const float g_value = g_src == nullptr ? 0.0f : g_src->pixels[i].x;
      const float b_value = b_src == nullptr ? 0.0f : b_src->pixels[i].x;
      const float stored_alpha = (!planned.is_color && alpha <= 0.0f) ? 1e-6f : alpha;
      r_packed.pixels[i] = float4(
          r_value * stored_alpha, g_value * stored_alpha, b_value * stored_alpha, stored_alpha);
    }
  }
  else {
    BKE_reportf(reports,
                RPT_ERROR,
                "Export: unknown slot mode '%s' of '%s'",
                planned.slot_mode.c_str(),
                planned.relative_path.c_str());
    return false;
  }

  /* The overwrites, in template order: the source's scalar written over the component, after
   * the packing (a packed normal keeps the normal in RGB and can name Metallic into its blue). */
  for (const auto &[component, source] : planned.resolved_overwrites) {
    SourceBuffer overwrite_buffer;
    const SourceBuffer *src = nullptr;
    switch (source.kind) {
      case ResolvedSource::Kind::Channel:
        src = buffer_for_channel(bmain, ma, source.channel, painted_object, cache, reports);
        break;
      case ResolvedSource::Kind::MeshMap:
        if (buffer_for_mesh_map(ma, source.mesh_map_type, overwrite_buffer, reports)) {
          scratch.append(std::move(overwrite_buffer));
          src = &scratch.last();
        }
        break;
      case ResolvedSource::Kind::Conv:
        if (buffer_for_conv(
                bmain, ma, *source.conv, painted_object, cache, overwrite_buffer, reports))
        {
          scratch.append(std::move(overwrite_buffer));
          src = &scratch.last();
        }
        break;
      default:
        break;
    }
    if (src == nullptr) {
      BKE_reportf(reports,
                  RPT_ERROR,
                  "Export: could not read the overwrite of the %s component for '%s'",
                  component.c_str(),
                  planned.relative_path.c_str());
      return false;
    }
    if (src->width != r_packed.width || src->height != r_packed.height) {
      BKE_reportf(reports,
                  RPT_ERROR,
                  "Export: the overwrite of the %s component has another size than the packed "
                  "map of '%s'",
                  component.c_str(),
                  planned.relative_path.c_str());
      return false;
    }
    const int channel_index = component == "r" ? 0 :
                              component == "g" ? 1 :
                              component == "b" ? 2 :
                                                 3;
    for (const int64_t i : IndexRange(texel_count)) {
      r_packed.pixels[i][channel_index] = src->pixels[i].x;
    }
  }
  return true;
}

/** The save pipeline's imtype for a template format name. */
char imtype_of(const std::string &file_type)
{
  if (file_type == "JPEG") {
    return R_IMF_IMTYPE_JPEG90;
  }
  if (file_type == "TARGA") {
    return R_IMF_IMTYPE_TARGA;
  }
  if (file_type == "OPEN_EXR") {
    return R_IMF_IMTYPE_OPENEXR;
  }
  return R_IMF_IMTYPE_PNG;
}

/** The save pipeline's bit depth for a template's bits-per-channel. */
eImageFormatDepth depth_of(const int file_bits)
{
  switch (file_bits) {
    case 16:
      return R_IMF_CHAN_DEPTH_16;
    case 32:
      return R_IMF_CHAN_DEPTH_32;
    default:
      return R_IMF_CHAN_DEPTH_8;
  }
}

/**
 * Create the directories a file's folder asks for. The folders are created silently: a template
 * that names `$mesh/...` builds a folder per mesh, and that is the plan working, not a surprise.
 */
bool create_export_folder(const char *filepath)
{
  const char *slash = BLI_path_slash_rfind(filepath);
  if (slash == nullptr || slash == filepath) {
    return true;
  }
  char folder[FILE_MAX];
  BLI_strncpy(folder, filepath, slash - filepath + 1);
  return BLI_dir_create_recursive(folder);
}

/**
 * Save one packed buffer as a file through the image-save pipeline: the format, the bit depth
 * and the colour management (a colour map encoded sRGB, a data map raw, an OpenEXR linear) are
 * the pipeline's decisions from the options below.
 */
bool save_packed_buffer(Main &bmain,
                        Scene *scene,
                        const SourceBuffer &packed,
                        const bool is_color,
                        const bool has_alpha,
                        const std::string &slot_mode,
                        const std::string &file_type,
                        const int file_bits,
                        const std::string &filepath,
                        ReportList *reports)
{
  const float fill_color[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  Image *image = BKE_image_add_generated(&bmain,
                                         packed.width,
                                         packed.height,
                                         "PaintExport Result",
                                         32,
                                         /*floatbuf=*/true,
                                         IMA_GENTYPE_BLANK,
                                         fill_color,
                                         /*stereo3d=*/false,
                                         /*is_data=*/!is_color,
                                         /*tiled=*/false);
  if (image == nullptr) {
    BKE_report(reports, RPT_ERROR, "Export: could not allocate the result image");
    return false;
  }
  STRNCPY(image->colorspace_settings.name,
          IMB_colormanagement_role_colorspace_name_get(is_color ? COLOR_ROLE_SCENE_LINEAR :
                                                                  COLOR_ROLE_DATA));

  void *lock = nullptr;
  ImBuf *ibuf = BKE_image_acquire_ibuf(image, nullptr, &lock);
  if (ibuf == nullptr || ibuf->float_data_for_write() == nullptr) {
    BKE_image_release_ibuf(image, ibuf, lock);
    BKE_id_delete(&bmain, &image->id);
    BKE_report(reports, RPT_ERROR, "Export: the result image has no buffer");
    return false;
  }
  float *pixels = ibuf->float_data_for_write();
  const int64_t texel_count = int64_t(packed.width) * packed.height;
  for (const int64_t i : IndexRange(texel_count)) {
    const float4 &value = packed.pixels[i];
    pixels[i * 4] = value.x;
    pixels[i * 4 + 1] = value.y;
    pixels[i * 4 + 2] = value.z;
    pixels[i * 4 + 3] = value.w;
  }
  ibuf->userflags |= IB_DISPLAY_BUFFER_INVALID;
  BKE_image_mark_dirty(image, ibuf);
  BKE_image_partial_update_mark_full_update(image);
  BKE_image_release_ibuf(image, ibuf, lock);

  ImageSaveOptions opts;
  /* A colour map saves as render (the file encodes sRGB); a data map and every OpenEXR save the
   * values raw. */
  const bool save_as_render = is_color && file_type != "OPEN_EXR";
  BKE_image_save_options_init(&opts, &bmain, scene, image, nullptr, false, save_as_render);
  opts.save_as_render = save_as_render;
  if (save_as_render) {
    /* "Save as render" otherwise borrows the scene's view transform -- AgX by default -- which
     * tone-maps an albedo or emission texture. A texture is colour-managed, not displayed: encode
     * it with the plain sRGB transform and no look. */
    STRNCPY(opts.im_format.display_settings.display_device,
            IMB_colormanagement_display_get_default_name());
    STRNCPY(opts.im_format.view_settings.view_transform, "Standard");
    STRNCPY(opts.im_format.view_settings.look, IMB_colormanagement_look_get_default_name());
    opts.im_format.view_settings.exposure = 0.0f;
    opts.im_format.view_settings.gamma = 1.0f;
    opts.im_format.view_settings.flag = {};
  }
  STRNCPY(opts.filepath, filepath.c_str());
  opts.im_format.imtype = imtype_of(file_type);
  opts.im_format.depth = depth_of(file_bits);
  opts.im_format.color_mode = has_alpha           ? ImColorMode::RGBA :
                              slot_mode == "GRAY" ? ImColorMode::BW :
                                                    ImColorMode::RGB;

  if (!create_export_folder(filepath.c_str())) {
    BKE_reportf(
        reports, RPT_ERROR, "Export: could not create the folder for '%s'", filepath.c_str());
    BKE_image_save_options_free(&opts);
    BKE_id_delete(&bmain, &image->id);
    return false;
  }
  const bool ok = BKE_image_save(reports, &bmain, image, nullptr, &opts);
  BKE_image_save_options_free(&opts);
  BKE_id_delete(&bmain, &image->id);
  return ok;
}

}  // namespace

bool export_run(Main &bmain,
                Scene *scene,
                const Material &ma,
                const Span<const PlannedOutput> plan,
                const std::string &base_dir,
                const Object *painted_object,
                ReportList *reports,
                ExportManifest *r_manifest)
{
  if (!export_gate(ma, reports)) {
    return false;
  }

  /* NOTE: the executor creates scratch `Image` IDs in #bmain (`BKE_image_add_generated` in
   * #composite_channel_buffer and #save_packed_buffer) and deletes them before it returns. No undo
   * push may happen while those IDs live -- an undo push would memfile them and a later undo step
   * would restore IDs the export already deleted. The operator is deliberately registered without
   * #OPTYPE_UNDO (the files are its only lasting effect), and nothing between the calls below
   * reports or opens a popup, so keep it that way: any added operator-level undo push here needs a
   * re-think of the scratch images (compositing into a plain `ImBuf` instead of a Main-owned
   * `Image` would remove the constraint entirely). */

  /* The channel composites, shared across every output that reads them. */
  Map<int, SourceBuffer> channel_cache;

  int written = 0;
  int failed = 0;
  int skipped = 0;
  int skipped_errors = 0;

  for (const PlannedOutput &planned : plan) {
    if (planned.skipped) {
      skipped++;
      if (planned.severity() == IssueSeverity::ERROR) {
        /* A skipped file failed the plan, not the write: the caller must not report success. */
        skipped_errors++;
      }
      if (r_manifest != nullptr) {
        r_manifest->skipped.append({planned.relative_path, planned.skip_reason});
      }
      continue;
    }

    char filepath[FILE_MAX];
    BLI_path_join(filepath, sizeof(filepath), base_dir.c_str(), planned.relative_path.c_str());
    BLI_path_normalize(filepath);

    SourceBuffer packed;
    bool ok = false;
    if (pack_output(planned, bmain, ma, painted_object, channel_cache, packed, reports)) {
      ok = save_packed_buffer(bmain,
                              scene,
                              packed,
                              planned.is_color,
                              planned.has_alpha_slot(),
                              planned.slot_mode,
                              planned.file_type,
                              planned.file_bits,
                              filepath,
                              reports);
    }

    if (ok) {
      written++;
      if (r_manifest != nullptr) {
        ManifestEntry entry;
        entry.output_pattern = planned.name_pattern;
        entry.channel = planned.channel;
        entry.path = filepath;
        entry.slots = planned.slots;
        r_manifest->entries.append(std::move(entry));
      }
    }
    else {
      failed++;
    }
  }

  if (written == 0 && failed == 0) {
    BKE_report(reports, RPT_WARNING, "Export: the plan has no file to write");
    return false;
  }

  const bool had_plan_errors = skipped_errors > 0;
  BKE_reportf(reports,
              (failed > 0 || had_plan_errors) ? RPT_WARNING : RPT_INFO,
              "Export: %d file(s) written, %d failed, %d skipped",
              written,
              failed,
              skipped);
  return failed == 0 && !had_plan_errors;
}

bool export_run_material(Main &bmain,
                         Scene *scene,
                         Material &ma,
                         const Object *painted_object,
                         ReportList *reports,
                         ExportManifest *r_manifest)
{
  const MaterialPaintExport &settings = ma.paint_layers_export;

  /* No template is the "Individual Channels" entry: one file per active channel, named plainly.
   * It is a template like any other so the plan and executor take exactly one path. */
  Template individual;
  std::unique_ptr<Template> loaded;
  const Template *template_ = nullptr;
  if (settings.template_name[0] == '\0') {
    individual.name = "Individual Channels";
    individual.channel_outputs.enabled = true;
    individual.channel_outputs.pattern = "$material_$channel(.$udim)";
    individual.channel_outputs.channel_case = "LOWER";
    individual.channel_outputs.file_type = "PNG";
    individual.channel_outputs.file_bits = 8;
    template_ = &individual;
  }
  else {
    loaded = template_find(settings.template_name);
    if (loaded == nullptr) {
      BKE_reportf(reports,
                  RPT_ERROR,
                  "Export: template '%s' not found (is its preset JSON installed?)",
                  settings.template_name);
      return false;
    }
    template_ = loaded.get();
  }

  const std::string material_name(ma.id.name + 2);
  /* TODO: UDIM export. `$udim`/`<UDIM>` are already resolved by the name resolver, so the tiled
   * export only needs the material's tile list here -- the plan and the executor need no change.
   */
  const Vector<PlannedOutput> plan = plan_build(
      ma,
      *template_,
      material_name,
      painted_object == nullptr ? "" : painted_object->id.name + 2,
      "",
      settings.file_type,
      settings.bit_depth);

  /* The plan's diagnostics go to the reports before anything is written: an error in one file
   * does not stop the others, but the user sees every problem in one pass. */
  for (const PlannedOutput &planned : plan) {
    for (const auto &[severity, message] : planned.issues) {
      BKE_reportf(reports,
                  severity == IssueSeverity::ERROR ? RPT_ERROR : RPT_WARNING,
                  "Export '%s': %s",
                  planned.relative_path.c_str(),
                  message.c_str());
    }
  }

  /* The directory: the material's own, or a textures folder beside the .blend when it is empty. */
  char base_dir[FILE_MAX];
  if (settings.filepath[0] == '\0') {
    const char *blend_path = BKE_main_blendfile_path(&bmain);
    if (blend_path[0] == '\0') {
      BKE_report(reports, RPT_ERROR, "Export: no output folder set and the file was never saved");
      return false;
    }
    /* The blend's own directory, not the blend file itself: joining "textures" onto
     * `//scene.blend` would build `//scene.blend/textures`. */
    char blend_dir[FILE_MAX];
    STRNCPY(blend_dir, blend_path);
    BLI_path_parent_dir(blend_dir);
    BLI_path_join(base_dir, sizeof(base_dir), blend_dir, "textures");
    BLI_path_abs(base_dir, blend_path);
  }
  else {
    STRNCPY(base_dir, settings.filepath);
    /* A blend-relative path (`//textures`) resolves against the .blend, like every path a
     * material carries. */
    BLI_path_abs(base_dir, BKE_main_blendfile_path(&bmain));
  }
  BLI_path_normalize_dir(base_dir, sizeof(base_dir));

  return export_run(bmain,
                    scene,
                    ma,
                    Span<const PlannedOutput>(plan.data(), plan.size()),
                    base_dir,
                    painted_object,
                    reports,
                    r_manifest);
}

/** \} */

}  // namespace blender::paint_layers_export
