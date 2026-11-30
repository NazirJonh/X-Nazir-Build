/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/**
 * \file
 * \ingroup bke
 *
 * The final-texture export of a layered material: the stage that turns the stack's composited
 * channels into the named, packed files an engine imports.
 *
 * Everything here is driven by an *export template*: a JSON preset that says which channels are
 * packed into which files, under what name, in what format. The presets ship in Blender's
 * datafiles (`paint_layers/export_templates/*.json`), one per engine (Unreal, Unity, Godot, glTF,
 * ...), and a user may add their own beside them. The template is the only place that knows what a
 * file is called; the rest of the stack never reads file names, so an engine rename is a preset
 * edit and not a code change.
 *
 * Three sources feed a file:
 * - a *channel* of the stack, composited through #BKE_paint_layers_composite_image -- the same
 *   pixels the Image Editor's composite shows;
 * - a *derived map* (`CONV:`), computed from two channel composites by a fixed formula -- a
 *   Glossiness (1 - Roughness), a DirectX normal (the green flipped), a Diffuse
 *   (Color x (1 - Metallic)), the specular F0 a spec-gloss engine reads;
 * - a *mesh map* (`MESH:`), one of the material's baked atlases exported as a texture of its own.
 *
 * The pipeline is the one the reference implementations follow: a *plan* resolves every name and
 * every diagnostic before the first pixel is written (a collision or a missing slot aborts there,
 * in the plan, where it is cheap), and the executor composites, packs and saves exactly what the
 * plan said, recording what was written in a manifest.
 */

#include <cstdint>
#include <memory>
#include <string>

#include "BLI_span.hh"
#include "BLI_vector.hh"

#include "DNA_material_types.h"

/* The resolved source view #PlannedOutput stores; exported here because #PlannedOutput is part of
 * the public API. */
#include "intern/paint_layers/paint_layers_export_intern.hh"  // IWYU pragma: export

namespace blender {

struct Image;
struct Main;
struct Material;
struct Object;
struct ReportList;
struct Scene;

namespace paint_layers_export {

/** The source id of an unset slot. */
constexpr const char *SOURCE_NONE = "";
/** The prefix of a derived map's source id (`CONV:NormalDirectX`). */
constexpr const char *CONV_PREFIX = "CONV:";
/** The prefix of a baked mesh map's source id (`MESH:AO`). */
constexpr const char *MESH_PREFIX = "MESH:";

/**
 * The name a template calls each channel, as the plan resolves `$channel` and as the
 * `channel_outputs` overrides are keyed. These are the untranslated UI names of
 * #BKE_paint_material_channels, matched case-insensitively so a preset written in another
 * engine's vocabulary ("BaseColor", "Specular IOR") still resolves or -- when nothing matches --
 * reports an error that skips only the file naming it, not the whole export.
 */
std::string channel_label(int channel);
/** The reverse of #channel_label: the channel a template's label names, or -1. */
int channel_from_label(const std::string &label);

/* -------------------------------------------------------------------- */
/** \name Export Template
 * \{ */

/**
 * One packed output map of a template: a file made of one or more component sources.
 *
 * `slot_mode` is the Substance vocabulary: "GRAY" (one scalar), "RGB" / "RGB_A",
 * "R_G_B" / "R_G_B_A" (packed). The slots map carries the source id of each component the mode
 * names ("gray", "rgb", "r", "g", "b", "a"), in draw order; an unset component holds
 * #SOURCE_NONE. A source id is a channel label ("Roughness"), a derived map ("CONV:NormalDirectX")
 * or a mesh map ("MESH:AO").
 */
struct TemplateOutput {
  bool enabled = true;
  /** The file's name pattern, e.g. `"$mesh_$material_ORM(.$udim)"`. A `/` creates a subfolder. */
  std::string name_pattern;
  /** The file format ("PNG", "JPEG", "TARGA", "OPEN_EXR"), the bits per channel, and the packing.
   */
  std::string file_type = "PNG";
  int file_bits = 8;
  std::string slot_mode = "RGB";
  /** (component, source id) in draw order, exactly the components `slot_mode` names. */
  Vector<std::pair<std::string, std::string>> slots;
  /**
   * (component, source id) written OVER the packed value afterwards, in template order. Not a
   * slot: it replaces the component's texels once the packing is done (a packed normal can carry
   * the normal in RGB and name Metallic into its blue on top, both at once).
   */
  Vector<std::pair<std::string, std::string>> overwrites;
};

/**
 * One per-channel override of a template's `channel_outputs` block: how one channel's own file
 * differs from the block's defaults. An empty field keeps the block's value; a `source` replaces
 * the channel itself (a Normal exported through #CONV:NormalOpenGL, an Emission renamed).
 */
struct TemplateChannelOverride {
  /** The channel the override is for, matched against #channel_label case-insensitively. */
  std::string channel;
  std::string pattern;
  std::string source;
  std::string file_type;
  int file_bits = 0;
};

/**
 * The template's per-channel block: one file per channel, one pattern for all of them, and the
 * overrides that bend single channels out of it. The other mode, #Template::outputs, packs many
 * channels into few files; a template usually carries one of the two.
 */
struct TemplateChannelOutputs {
  bool enabled = false;
  std::string pattern = "$mesh_$material_$channel(.$udim)";
  /** How `$channel` is written: "AS_IS", "LOWER" or "UPPER". */
  std::string channel_case = "AS_IS";
  std::string file_type = "PNG";
  int file_bits = 8;
  Vector<TemplateChannelOverride> overrides;
};

/** A whole export template, the parsed form of one preset JSON. */
struct Template {
  std::string name;
  TemplateChannelOutputs channel_outputs;
  Vector<TemplateOutput> outputs;
};

/**
 * Read one preset JSON into \a r_template. \return false, with \a r_error, when the file cannot be
 * read or parsed, or when it fails validation (an unknown file format, a slot mode that names no
 * source, a name pattern resolving to nothing) -- a broken preset is skipped by the loader, never
 * half-read.
 */
bool template_read_file(const std::string &path, Template &r_template, std::string &r_error);

/**
 * Every preset found in Blender's bundled datafiles and the user's configuration directory, the
 * user's overriding a bundled one of the same name. Cached between calls and invalidated by the
 * preset files' timestamps, so a user adding, removing or editing one is seen by the next call
 * without re-parsing on every redraw.
 */
Vector<Template> templates_load();

/** The template named \a name from #templates_load, or null. */
std::unique_ptr<Template> template_find(const std::string &name);

/** \} */

/* -------------------------------------------------------------------- */
/** \name Name Resolution
 *
 * The template variables, the Substance vocabulary so a preset reads like the engine's own docs:
 * `$project` (the material's name -- one material is one texture set), `$mesh` (the name of an
 * object using the material), `$material`, `$channel`, `$udim` and `$colorspace`. A group
 * `( ... )` vanishes entirely unless every variable inside has a value, so `(_$colorspace)` and
 * `(.$udim)` drop off non-UDIM, non-sRGB exports without leaving the dot or the underscore. A `/`
 * in the pattern is a subfolder; each segment is sanitized separately, so a material name cannot
 * escape the folder the pattern built.
 * \{ */

struct NameContext {
  std::string project;
  std::string mesh;
  std::string material;
  std::string channel;
  /** The UDIM tile number, or empty for a non-tiled export (the `(.$udim)` groups then vanish). */
  std::string udim;
  /** "sRGB" or "Non-Color", from the output's sources. */
  std::string colorspace;
};

/**
 * Resolve \a pattern against \a ctx into a *relative* path: tokens substituted, optional groups
 * expanded or dropped, empty segments discarded, every segment sanitized. No extension: the
 * caller knows the format.
 */
std::string name_resolve(const std::string &pattern, const NameContext &ctx);

/**
 * How `$channel` is spelled for \a label: "LOWER" lowercases with underscores, "UPPER" uppercases
 * with underscores, anything else passes as is ("Specular IOR" -> "specular_ior", "SPECULAR_IOR",
 * "Specular IOR").
 */
std::string channel_token(const std::string &label, const std::string &channel_case);

/** \} */

/* -------------------------------------------------------------------- */
/** \name Plan
 *
 * Every file the export will write, with every problem found before the first pixel: this is the
 * single source of truth the executor follows, so what is reported can never disagree with what is
 * written. The diagnostics are the ones editing name patterns actually produces -- a collision
 * (two outputs resolving to one file, the second silently overwriting the first), a packed alpha
 * a JPEG would drop, a slot pointing at a channel the material does not use.
 * \{ */

enum class IssueSeverity : int8_t {
  OK = 0,
  WARNING = 1,
  ERROR = 2,
};

struct PlannedOutput {
  /** The entry of #Template::outputs this came from, or -1 for a per-channel file. */
  int output_index = -1;
  /** The channel `$channel` resolved from, or -1 for a manual output map. */
  int channel = -1;
  /** The relative path with extension, e.g. `"Characters/Chapa_ORM.png"`. */
  std::string relative_path;
  /** The template's name pattern this file came from, before substitution. */
  std::string name_pattern;
  std::string file_type;
  int file_bits = 8;
  /** True when the file holds a colour map (an sRGB one); the save encodes by it. */
  bool is_color = false;
  std::string slot_mode;
  /** (component, source id) in draw order, the sources the executor composites. */
  Vector<std::pair<std::string, std::string>> slots;
  /**
   * (component, resolved source) of #slots, resolved once here in the plan. The executor reads
   * these instead of re-parsing the id strings, so a new source kind is added in exactly one
   * place: the source table the plan resolves through.
   */
  Vector<std::pair<std::string, ResolvedSource>> resolved_slots;
  /** (component, source id) written over the packed texels after the packing. */
  Vector<std::pair<std::string, std::string>> overwrites;
  /** (component, resolved source) of #overwrites, resolved once here like #resolved_slots. */
  Vector<std::pair<std::string, ResolvedSource>> resolved_overwrites;
  /** The diagnostics found, in the order they were found. */
  Vector<std::pair<IssueSeverity, std::string>> issues;
  /** True when the executor must not write this file (an #IssueSeverity::ERROR was found). */
  bool skipped = false;
  /** The first #IssueSeverity::ERROR found, as the manifest's skip reason. Later diagnostics may
   * be warnings, so #issues' last entry is not a reliable reason to name. */
  std::string skip_reason;

  IssueSeverity severity() const;
  void add_issue(IssueSeverity severity, std::string message);
  /** Whether a slot carries an alpha source: the file then writes RGBA. */
  bool has_alpha_slot() const
  {
    for (const auto &[component, source] : slots) {
      if (component == "a" && !source.empty()) {
        return true;
      }
    }
    return false;
  }
};

/**
 * Resolve every output of \a template for the material into concrete files.
 *
 * \param force_type, force_bits: the global format the user forced over the template, as
 *        #eMaterialPaintExportFileType / #eMaterialPaintExportBitDepth;
 * #MA_PAINT_EXPORT_FILE_TEMPLATE and #MA_PAINT_EXPORT_BITS_TEMPLATE leave every output its own.
 * \param udim: the UDIM token value for the material, or empty for a non-tiled export.
 */
Vector<PlannedOutput> plan_build(const Material &ma,
                                 const Template &template_,
                                 const std::string &project_name,
                                 const std::string &mesh_name,
                                 const std::string &udim,
                                 int8_t force_type = MA_PAINT_EXPORT_FILE_TEMPLATE,
                                 int8_t force_bits = MA_PAINT_EXPORT_BITS_TEMPLATE);

/** \} */

/* -------------------------------------------------------------------- */
/** \name Execution
 * \{ */

/** What the executor wrote for one file: what it carries and where it went. */
struct ManifestEntry {
  /** The template's name pattern of the output that wrote the file. */
  std::string output_pattern;
  /** The channel the file names, or -1 for a manual output map. */
  int channel = -1;
  /** The absolute path written. */
  std::string path;
  /** (component, source id) of the packed map, when the file is one; empty for a plain channel. */
  Vector<std::pair<std::string, std::string>> slots;
};

/** What was written, for a caller that goes on from the files (the hand-off material builder). */
struct ExportManifest {
  Vector<ManifestEntry> entries;
  /** Files skipped, with the reason the plan gave. */
  Vector<std::pair<std::string, std::string>> skipped;
};

/**
 * Composite, pack and save every planned output of \a plan.
 *
 * The export composites each source at the stack's own size through the CPU composite -- the same
 * pixels the Image Editor shows -- packs them per the plan, and saves through the image-save
 * pipeline, which owns the colour management: a colour map is written with its sRGB encoding, a
 * data map as raw values, and a float format (an OpenEXR) as linear whatever the plan said.
 *
 * A stale stack refuses the export (the same gate the composite RNA function applies): the export
 * reports and writes nothing rather than baking a half-updated set. Nothing here opens undo: the
 * files are the export's only effect, and the temporary images it composites into are freed before
 * it returns.
 *
 * \param base_dir: the absolute directory of the export; the plan's relative paths land under it,
 *        subfolders created as needed.
 * \param painted_object: the object a projected row reads its surface from, or null.
 * \return false when the stack is stale or nothing was exportable; the reports say which.
 */
bool export_run(Main &bmain,
                Scene *scene,
                const Material &ma,
                Span<const PlannedOutput> plan,
                const std::string &base_dir,
                const Object *painted_object,
                ReportList *reports,
                ExportManifest *r_manifest);

/**
 * Run the whole export for the material's own settings: load the template named in
 * #Material::paint_layers_export (or the plain per-channel export when no name is set), plan with
 * the material's overrides, and execute. The one entry point an operator needs; the split above
 * stays public for the tests.
 */
bool export_run_material(Main &bmain,
                         Scene *scene,
                         Material &ma,
                         const Object *painted_object,
                         ReportList *reports,
                         ExportManifest *r_manifest);

/** \} */

}  // namespace paint_layers_export
}  // namespace blender
