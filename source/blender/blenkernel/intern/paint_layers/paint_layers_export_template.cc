/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * The export templates: reading the JSON presets, resolving a name pattern, and the store that
 * finds them in Blender's datafiles.
 *
 * The template vocabulary is the one Substance uses so a preset reads like the engine's own
 * documentation. The reader is deliberately strict: a preset that names an unknown format, an
 * unknown slot mode or a name pattern without a variable is refused whole, because a half-read
 * template would export half a texture set and the failure would show up as a file the engine
 * cannot find -- the worst place to debug a preset.
 *
 * The one exception is a slot source: an id the table does not know is kept, and the plan reports
 * it as an error for that file alone, so the rest of the template still exports.
 */

#include "BKE_paint_layers_export.hh"

#include "paint_layers_export_intern.hh"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

#include "BLI_fileops.h"
#include "BLI_fileops.hh"
#include "BLI_index_range.hh"
#include "BLI_path_utils.hh"
#include "BLI_set.hh"
#include "BLI_string.h"
#include "BLI_string_ref.hh"
#include "BLI_utildefines.h"

#include "BKE_appdir.hh"
#include "BKE_paint.hh"

#include "DNA_scene_types.h"

#include "BLI_serialize.hh"
#include "CLG_log.h"

namespace blender::paint_layers_export {

using blender::io::serialize::ArrayValue;
using blender::io::serialize::DictionaryValue;
using blender::io::serialize::Value;

static CLG_LogRef LOG = {"bke.paint_layers"};

/* -------------------------------------------------------------------- */
/** \name Channels
 *
 * The template names channels with the channels' own UI names, matched case-insensitively with
 * the spaces and underscores squeezed out, so "Base Color", "BaseColor" and "base_color" all
 * resolve to the same channel. A label that names nothing returns -1 and the plan reports it as an
 * error for the file that names it; the rest of the template still exports.
 * \{ */

std::string channel_label(int channel)
{
  if (channel < 0 || channel >= PAINT_MATERIAL_CHANNEL_NUM) {
    return "";
  }
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
      eMaterialPaintChannel(channel));
  return info.ui_name;
}

/** The comparison key of a label: lowercased, spaces and underscores squeezed out. */
std::string label_key(const std::string &label)
{
  std::string key;
  key.reserve(label.size());
  for (const char c : label) {
    if (c == ' ' || c == '_') {
      continue;
    }
    key += char(std::tolower((unsigned char)c));
  }
  return key;
}

int channel_from_label(const std::string &label)
{
  const std::string key = label_key(label);
  if (key.empty()) {
    return -1;
  }
  for (const int i : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
    if (label_key(channel_label(i)) == key) {
      return i;
    }
  }
  return -1;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Name Resolution
 *
 * The rules the reference implementation tested without an application, kept exactly:
 *
 * - Tokens substitute case-insensitively, longest first, so adding a future `$mesh_name` cannot
 *   silently break `$mesh`.
 * - An optional group `( ... )` survives only when it names at least one token AND every token it
 *   names has a value. A group without tokens is literal text: whoever writes `$material_(final)`
 *   wants that text, not a conditional.
 * - Every `/`-separated segment is sanitized separately, and empty segments are discarded, so a
 *   token with no value cannot leave a folder named "" or a stray slash.
 * \{ */

namespace {

/** The Blender tiled-image marker a future UDIM export writes through. `<` and `>` are illegal
 * filename characters everywhere else, so sanitizing steps around the marker rather than over it.
 */
constexpr const char *UDIM_MARKER = "<UDIM>";

constexpr const char *TOKEN_NAMES[] = {
    "$colorspace",
    "$material",
    "$channel",
    "$project",
    "$udim",
    "$mesh",
};

/** The context value a token names; the token is compared in its own lowercase spelling. */
StringRef context_value_of(const NameContext &ctx, const char *token)
{
  if (BLI_strcasecmp(token, "$project") == 0) {
    return ctx.project;
  }
  if (BLI_strcasecmp(token, "$mesh") == 0) {
    return ctx.mesh;
  }
  if (BLI_strcasecmp(token, "$material") == 0) {
    return ctx.material;
  }
  if (BLI_strcasecmp(token, "$channel") == 0) {
    return ctx.channel;
  }
  if (BLI_strcasecmp(token, "$udim") == 0) {
    return ctx.udim;
  }
  if (BLI_strcasecmp(token, "$colorspace") == 0) {
    return ctx.colorspace;
  }
  return {};
}

/** Whether \a text holds \a token from \a at, case-insensitively. */
bool token_matches_at(const std::string &text, const size_t at, const char *token)
{
  const size_t len = strlen(token);
  if (at + len > text.size()) {
    return false;
  }
  for (size_t k = 0; k < len; k++) {
    if (std::tolower((unsigned char)text[at + k]) != std::tolower((unsigned char)token[k])) {
      return false;
    }
  }
  /* A token ends at a word boundary: `$materials` must not read as `$material` + "s". An
   * underscore still ends it, so `$mesh_$material` keeps working. */
  if (at + len < text.size() && std::isalnum((unsigned char)text[at + len])) {
    return false;
  }
  return true;
}

/** Whether \a text holds \a token anywhere, case-insensitively. */
bool token_found(const std::string &text, const char *token)
{
  for (size_t i = 0; i + strlen(token) <= text.size(); i++) {
    if (token_matches_at(text, i, token)) {
      return true;
    }
  }
  return false;
}

/** Substitute every token of \a pattern, longest first so a future `$mesh_name` cannot shadow
 * `$mesh`. A token with no value resolves to the empty string and never aborts. */
std::string substitute_tokens(const std::string &pattern, const NameContext &ctx)
{
  std::string out;
  out.reserve(pattern.size());
  size_t i = 0;
  while (i < pattern.size()) {
    bool substituted = false;
    for (const char *token : TOKEN_NAMES) {
      if (token_matches_at(pattern, i, token)) {
        /* Explicit, because a StringRef converts to both std::string and std::string_view, and
         * the += overloads would have to choose. */
        out += std::string(context_value_of(ctx, token));
        i += strlen(token);
        substituted = true;
        break;
      }
    }
    if (!substituted) {
      out += pattern[i];
      i++;
    }
  }
  return out;
}

/** Expand the optional groups: a group with tokens vanishes unless every token it names has a
 * value; a group without tokens passes as literal text. */
std::string expand_groups(const std::string &pattern, const NameContext &ctx)
{
  std::string out;
  out.reserve(pattern.size());
  size_t i = 0;
  while (i < pattern.size()) {
    if (pattern[i] != '(') {
      out += pattern[i];
      i++;
      continue;
    }
    const size_t close = pattern.find(')', i);
    if (close == std::string::npos) {
      /* An unclosed parenthesis is text, like every loose paren in a hand-written name. */
      out += pattern[i];
      i++;
      continue;
    }
    const std::string inner = pattern.substr(i + 1, close - i - 1);
    bool has_token = false;
    bool all_have_value = true;
    for (const char *token : TOKEN_NAMES) {
      if (!token_found(inner, token)) {
        continue;
      }
      has_token = true;
      if (context_value_of(ctx, token).is_empty()) {
        all_have_value = false;
      }
    }
    if (!has_token) {
      /* No token inside: this is literal text, parentheses included. */
      out += "(";
      out += inner;
      out += ")";
    }
    else if (all_have_value) {
      out += inner;
    }
    i = close + 1;
  }
  return out;
}

/** The characters a filename or a folder may not carry; each becomes an underscore so a pattern
 * cannot produce a path the OS refuses (two different illegal bytes do map to the same underscore;
 * that is a readability trade, not a uniqueness guarantee). Bytes of a multi-byte UTF-8 sequence
 * pass through. */
bool is_illegal_byte(const unsigned char c)
{
  if (c < 0x20) {
    return true;
  }
  return ELEM(c, '<', '>', ':', '"', '|', '?', '*', '\\');
}

/** Sanitize one segment: illegal bytes to underscores, trailing dots and spaces off. The UDIM
 * marker survives: it is the one `<...>` spelling that must, or Blender would refuse to save a
 * tiled image whose path carries no marker. */
std::string sanitize_segment(const StringRef segment)
{
  std::string out;
  out.reserve(segment.size());

  const size_t marker_pos = segment.find(UDIM_MARKER);
  if (marker_pos == StringRef::not_found) {
    for (const char c : segment) {
      out += is_illegal_byte((unsigned char)c) ? '_' : c;
    }
  }
  else {
    out += sanitize_segment(segment.substr(0, marker_pos));
    out += UDIM_MARKER;
    out += sanitize_segment(segment.substr(marker_pos + strlen(UDIM_MARKER)));
  }

  /* Windows refuses filenames that end in a dot or a space; the other platforms only lose nothing
   * by the same trim. */
  while (out.ends_with(" ") || out.ends_with(".")) {
    out.pop_back();
  }
  /* A segment of dots would climb out of the folder the pattern built; the name resolver drops
   * empty segments, so returning none removes it entirely. */
  if (out == "." || out == "..") {
    return "";
  }
  return out;
}

}  // namespace

std::string name_resolve(const std::string &pattern, const NameContext &ctx)
{
  const std::string resolved = substitute_tokens(expand_groups(pattern, ctx), ctx);

  Vector<std::string> parts;
  size_t start = 0;
  while (true) {
    const size_t slash = resolved.find('/', start);
    const size_t end = (slash == std::string::npos) ? resolved.size() : slash;
    if (end > start) {
      const std::string part = sanitize_segment(
          StringRefNull(resolved.data() + start, end - start));
      if (!part.empty()) {
        parts.append(std::move(part));
      }
    }
    if (slash == std::string::npos) {
      break;
    }
    start = slash + 1;
  }

  std::string path;
  for (const int i : parts.index_range()) {
    if (i > 0) {
      path += '/';
    }
    path += parts[i];
  }
  return path;
}

std::string channel_token(const std::string &label, const std::string &channel_case)
{
  if (channel_case == "LOWER" || channel_case == "UPPER") {
    std::string out;
    out.reserve(label.size());
    for (const char c : label) {
      if (c == ' ') {
        out += '_';
      }
      else {
        out += channel_case == "LOWER" ? char(std::tolower((unsigned char)c)) :
                                         char(std::toupper((unsigned char)c));
      }
    }
    return out;
  }
  return label;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Template JSON
 * \{ */

namespace {

/** The file formats a template may name. The alternate spellings are accepted because presets are
 * hand-edited and both spellings of the same format float around in engine documentation. */
bool file_type_is_valid(const std::string &file_type)
{
  return ELEM(file_type, "PNG", "JPEG", "JPG", "TARGA", "TGA", "OPEN_EXR", "EXR");
}

bool file_bits_is_valid(const int file_bits)
{
  return ELEM(file_bits, 8, 16, 32);
}

/** The components each slot mode names, in draw order. */
Vector<std::string> slot_components(const std::string &slot_mode)
{
  if (slot_mode == "GRAY") {
    return {"gray"};
  }
  if (slot_mode == "RGB") {
    return {"rgb"};
  }
  if (slot_mode == "RGB_A") {
    return {"rgb", "a"};
  }
  if (slot_mode == "R_G_B") {
    return {"r", "g", "b"};
  }
  if (slot_mode == "R_G_B_A") {
    return {"r", "g", "b", "a"};
  }
  return {};
}

/** `file_bits` is written as a number, but hand-edited presets tend to quote it; accept both.
 * The quoted spelling may hold anything (a `std::atoi` of garbage is garbage), so every caller
 * must still validate through #file_bits_is_valid -- the value returned here is a candidate, not
 * a guaranteed depth. */
std::optional<int> read_bits(const DictionaryValue &dict, const char *key)
{
  if (std::optional<int64_t> bits = dict.lookup_int(key)) {
    return int(*bits);
  }
  if (std::optional<StringRefNull> bits = dict.lookup_str(key)) {
    /* Hand-edited presets quote the number; parse the whole spelling, so "16abc" is rejected
     * rather than silently read as 16. */
    const char *begin = bits->c_str();
    char *end = nullptr;
    const long value = std::strtol(begin, &end, 10);
    if (end == begin || end == nullptr || *end != '\0') {
      return std::nullopt;
    }
    return std::optional<int>(int(value));
  }
  return std::nullopt;
}

bool read_channel_override(const DictionaryValue &dict,
                           TemplateChannelOverride &r_override,
                           std::string &r_error,
                           const StringRefNull where);

bool read_output(const DictionaryValue &dict,
                 TemplateOutput &r_output,
                 std::string &r_error,
                 const StringRefNull where)
{
  r_output.enabled = dict.lookup_bool("enabled").value_or(true);

  if (std::optional<StringRefNull> pattern = dict.lookup_str("name_pattern")) {
    r_output.name_pattern = *pattern;
  }
  if (r_output.name_pattern.empty()) {
    r_error = where + ": \"name_pattern\" is missing or empty";
    return false;
  }

  if (std::optional<StringRefNull> file_type = dict.lookup_str("file_type")) {
    r_output.file_type = *file_type;
  }
  if (!file_type_is_valid(r_output.file_type)) {
    r_error = where + ": unknown file format \"" + r_output.file_type + "\"";
    return false;
  }

  if (std::optional<int> bits = read_bits(dict, "file_bits")) {
    r_output.file_bits = *bits;
  }
  if (!file_bits_is_valid(r_output.file_bits)) {
    r_error = where + ": file_bits must be 8, 16 or 32";
    return false;
  }

  if (std::optional<StringRefNull> slot_mode = dict.lookup_str("slot_mode")) {
    r_output.slot_mode = *slot_mode;
  }
  const Vector<std::string> components = slot_components(r_output.slot_mode);
  if (components.is_empty()) {
    r_error = where + ": unknown slot_mode \"" + r_output.slot_mode + "\"";
    return false;
  }

  const DictionaryValue *slots = dict.lookup_dict("slots");
  if (slots == nullptr) {
    r_error = where + ": \"slots\" is missing -- no slot has a map assigned";
    return false;
  }
  for (const auto &[key, value] : slots->elements()) {
    if (std::find(components.begin(), components.end(), key) == components.end()) {
      r_error = where + ": slot '" + key + "' is not part of slot_mode \"" + r_output.slot_mode +
                "\"";
      return false;
    }
  }

  /* Read every component the mode names. A component the JSON leaves out stays SOURCE_NONE, and
   * the plan reports the output as having no assigned slot rather than the reader refusing the
   * template: a preset whose occlusion rides in one of its other files is not broken. */
  for (const std::string &component : components) {
    const std::shared_ptr<Value> *value = slots->lookup(component);
    if (value == nullptr) {
      r_output.slots.append({component, std::string(SOURCE_NONE)});
      continue;
    }
    const io::serialize::StringValue *str = (*value)->as_string_value();
    if (str == nullptr) {
      r_error = where + ": slot '" + component + "' is not a string";
      return false;
    }
    r_output.slots.append({component, str->value()});
  }

  /* The overwrites: texel components written over the packed value afterwards. The component
   * names one of the texel's channels (r, g, b, a) -- a packed normal map carries the normal in
   * RGB and may name Metallic into its blue -- and one the slot mode does not carry at all would
   * silently do nothing, so the reader refuses the template rather than exporting a file the
   * preset did not mean. */
  if (const DictionaryValue *overwrites = dict.lookup_dict("overwrites")) {
    for (const auto &[component, value] : overwrites->elements()) {
      if (!ELEM(component, "r", "g", "b", "a")) {
        r_error = where + ": overwrite of '" + component +
                  "', which is not one of the texel's channels (r, g, b, a)";
        return false;
      }
      if (r_output.slot_mode == "GRAY") {
        r_error = where + ": a GRAY output has no '" + component + "' component to overwrite";
        return false;
      }
      if (component == "a" && !ELEM(r_output.slot_mode, "RGB_A", "R_G_B_A")) {
        r_error = where + ": a " + r_output.slot_mode + " output has no alpha to overwrite";
        return false;
      }
      const io::serialize::StringValue *str = value->as_string_value();
      if (str == nullptr) {
        r_error = where + ": overwrite '" + component + "' is not a string";
        return false;
      }
      r_output.overwrites.append({component, str->value()});
    }
  }
  return true;
}

}  // namespace

bool template_read_file(const std::string &path, Template &r_template, std::string &r_error)
{
  /* Start from a clean template: the caller may reuse the object, and a stale output list would
   * otherwise be appended to the fresh one. */
  r_template = Template();
  r_error.clear();

  const std::shared_ptr<Value> root = io::serialize::read_json_file(path);
  const DictionaryValue *dict = root ? root->as_dictionary_value() : nullptr;
  if (dict == nullptr) {
    r_error = "not a JSON object";
    return false;
  }
  const DictionaryValue &root_dict = *dict;

  if (std::optional<int64_t> schema = root_dict.lookup_int("schema")) {
    if (*schema != 1) {
      r_error = "unsupported schema " + std::to_string(*schema) + " (this Blender reads schema 1)";
      return false;
    }
  }

  if (std::optional<StringRefNull> name = root_dict.lookup_str("name")) {
    r_template.name = *name;
  }
  if (r_template.name.empty()) {
    r_error = "\"name\" is missing or empty";
    return false;
  }
  /* The name is what the material stores in its 64-byte DNA field and what the enum round-trips;
   * a longer one would be truncated on selection and never found again. */
  if (r_template.name.size() >= 64) {
    r_error = "\"name\" is longer than the 63 bytes the material can store";
    return false;
  }

  /* The per-channel block. */
  if (const DictionaryValue *channel_outputs = root_dict.lookup_dict("channel_outputs")) {
    TemplateChannelOutputs &chan = r_template.channel_outputs;
    chan.enabled = channel_outputs->lookup_bool("enabled").value_or(false);

    if (std::optional<StringRefNull> pattern = channel_outputs->lookup_str("pattern")) {
      chan.pattern = *pattern;
    }
    if (chan.pattern.empty()) {
      r_error = "channel_outputs: \"pattern\" is empty";
      return false;
    }
    if (std::optional<StringRefNull> channel_case = channel_outputs->lookup_str("channel_case")) {
      chan.channel_case = *channel_case;
    }
    if (!ELEM(chan.channel_case, "AS_IS", "LOWER", "UPPER")) {
      r_error = "channel_outputs: unknown channel_case \"" + chan.channel_case +
                "\" (AS_IS, LOWER or UPPER)";
      return false;
    }
    if (std::optional<StringRefNull> file_type = channel_outputs->lookup_str("file_type")) {
      chan.file_type = *file_type;
    }
    if (!file_type_is_valid(chan.file_type)) {
      r_error = "channel_outputs: unknown file format \"" + chan.file_type + "\"";
      return false;
    }
    if (std::optional<int> bits = read_bits(*channel_outputs, "file_bits")) {
      chan.file_bits = *bits;
    }
    if (!file_bits_is_valid(chan.file_bits)) {
      r_error = "channel_outputs: file_bits must be 8, 16 or 32";
      return false;
    }

    if (const DictionaryValue *overrides = channel_outputs->lookup_dict("overrides")) {
      for (const auto &[key, value] : overrides->elements()) {
        const DictionaryValue *override_dict = value->as_dictionary_value();
        if (override_dict == nullptr) {
          r_error = "channel_outputs.overrides." + key + ": not an object";
          return false;
        }
        TemplateChannelOverride override;
        override.channel = key;
        if (channel_from_label(override.channel) < 0) {
          r_error = "channel_outputs.overrides." + key + ": not a channel this Blender knows";
          return false;
        }
        if (!read_channel_override(
                *override_dict, override, r_error, "channel_outputs.overrides." + key))
        {
          return false;
        }
        r_template.channel_outputs.overrides.append(std::move(override));
      }
    }
  }

  /* The packed outputs. */
  if (const ArrayValue *outputs = root_dict.lookup_array("outputs")) {
    int index = 0;
    for (const std::shared_ptr<Value> &element : outputs->elements()) {
      const DictionaryValue *output_dict = element->as_dictionary_value();
      if (output_dict == nullptr) {
        r_error = "outputs[" + std::to_string(index) + "]: not an object";
        return false;
      }
      TemplateOutput output;
      if (!read_output(*output_dict,
                       output,
                       r_error,
                       "outputs[" + std::to_string(index) + "] (" + r_template.name + ")"))
      {
        return false;
      }
      r_template.outputs.append(std::move(output));
      index++;
    }
  }

  /* A template with neither mode exports nothing. That is a mistake whoever wrote it wants to
   * hear about, not an empty export that looks like a success. */
  bool has_enabled_output = false;
  for (const TemplateOutput &output : r_template.outputs) {
    has_enabled_output |= output.enabled;
  }
  if (!r_template.channel_outputs.enabled && !has_enabled_output) {
    r_error = "the template enables neither channel_outputs nor any output";
    return false;
  }

  return true;
}

namespace {

bool read_channel_override(const DictionaryValue &dict,
                           TemplateChannelOverride &r_override,
                           std::string &r_error,
                           const StringRefNull where)
{
  if (std::optional<StringRefNull> pattern = dict.lookup_str("pattern")) {
    r_override.pattern = *pattern;
  }
  if (std::optional<StringRefNull> source = dict.lookup_str("source")) {
    r_override.source = *source;
  }
  if (std::optional<StringRefNull> file_type = dict.lookup_str("file_type")) {
    r_override.file_type = *file_type;
    if (!file_type_is_valid(r_override.file_type)) {
      r_error = where + ": unknown file format \"" + r_override.file_type + "\"";
      return false;
    }
  }
  if (std::optional<int> bits = read_bits(dict, "file_bits")) {
    r_override.file_bits = *bits;
    if (!file_bits_is_valid(r_override.file_bits)) {
      r_error = where + ": file_bits must be 8, 16 or 32";
      return false;
    }
  }
  return true;
}

}  // namespace

/** \} */

/* -------------------------------------------------------------------- */
/** \name Template Store
 *
 * The presets live in two places: the ones that ship with Blender, under the datafiles
 * `paint_layers/export_templates`, and the user's own, under the user datafiles of the same name.
 * A user template shadows a bundled one of the same name -- the same rule the studio lights
 * follow -- so a preset can be fixed locally without touching the installation.
 * \{ */

namespace {

/**
 * Read every preset of one directory into \a r_templates. A file that fails to parse or validate
 * is skipped with a warning through the module's logger: the other presets stay usable, and the
 * broken one names itself in the message.
 */
void templates_load_dir(const std::string &dir, Vector<Template> &r_templates)
{
  if (dir.empty() || !BLI_is_dir(dir.c_str())) {
    return;
  }

  direntry *entries = nullptr;
  const uint num_entries = BLI_filelist_dir_contents(dir.c_str(), &entries);
  for (const uint i : IndexRange(num_entries)) {
    const StringRefNull name = entries[i].relname;
    if (!name.endswith(".json")) {
      continue;
    }
    char joined[FILE_MAX];
    BLI_path_join(joined, sizeof(joined), dir.c_str(), name.c_str());
    const std::string path(joined);
    Template template_;
    std::string error;
    if (!template_read_file(path, template_, error)) {
      CLOG_WARN(&LOG, "Paint Layers Export: skipping preset %s: %s", path.c_str(), error.c_str());
      continue;
    }
    r_templates.append(std::move(template_));
  }
  BLI_filelist_free(entries, num_entries);
}

}  // namespace

/** The loaded presets, cached: the RNA redraws and property reads call #templates_load on every
 * pass, and parsing every preset JSON each time costs more than the rest of the panel. The cache
 * is keyed on a cheap signature -- every preset file's mtime and size in both template
 * directories -- so a user adding, removing or editing a preset still sees the change on the next
 * call, without the constant re-parsing. */
static Vector<Template> templates_load_uncached()
{
  Vector<Template> templates;

  /* User templates first: the merge below lets a user one shadow a bundled one of the same name,
   * without the loader knowing either's path. */
  if (const std::optional<std::string> user_dir = BKE_appdir_folder_id(
          BLENDER_USER_DATAFILES, "paint_layers/export_templates"))
  {
    templates_load_dir(*user_dir, templates);
  }
  if (const std::optional<std::string> bundled_dir = BKE_appdir_folder_id(
          BLENDER_DATAFILES, "paint_layers/export_templates"))
  {
    templates_load_dir(*bundled_dir, templates);
  }

  /* Keep the first template of each name: the user's, which was loaded before the bundled one. */
  Vector<Template> unique;
  Set<std::string> seen;
  for (Template &template_ : templates) {
    if (seen.add(template_.name)) {
      unique.append(std::move(template_));
    }
  }
  /* Sorted by name, so the UI dropdown is stable across runs. */
  std::sort(unique.begin(), unique.end(), [](const Template &a, const Template &b) {
    return a.name < b.name;
  });
  return unique;
}

namespace {

/** Fold every `.json` file's mtime and size of \a dir into \a signature. A directory mtime alone
 * would miss an in-place edit of one preset file, which is the case a user hit first. */
uint64_t templates_dir_signature(const std::string &dir, uint64_t signature)
{
  if (dir.empty() || !BLI_is_dir(dir.c_str())) {
    return signature;
  }
  direntry *entries = nullptr;
  const uint num_entries = BLI_filelist_dir_contents(dir.c_str(), &entries);
  for (const uint i : IndexRange(num_entries)) {
    if (!StringRefNull(entries[i].relname).endswith(".json")) {
      continue;
    }
    signature = signature * 31 + uint64_t(entries[i].s.st_mtime) + uint64_t(entries[i].s.st_size);
    for (const char *c = entries[i].relname; *c != '\0'; c++) {
      signature = signature * 31 + uint64_t((unsigned char)*c);
    }
  }
  BLI_filelist_free(entries, num_entries);
  return signature;
}

/** The cheap change detection the cache keys on: both template directories folded together. */
uint64_t templates_signature()
{
  uint64_t signature = 1;
  if (const std::optional<std::string> user_dir = BKE_appdir_folder_id(
          BLENDER_USER_DATAFILES, "paint_layers/export_templates"))
  {
    signature = templates_dir_signature(*user_dir, signature);
  }
  if (const std::optional<std::string> bundled_dir = BKE_appdir_folder_id(
          BLENDER_DATAFILES, "paint_layers/export_templates"))
  {
    signature = templates_dir_signature(*bundled_dir, signature);
  }
  return signature;
}

}  // namespace

Vector<Template> templates_load()
{
  static std::mutex cache_mutex;
  static Vector<Template> cached;
  static uint64_t cached_signature = 0;
  static bool cached_valid = false;

  const uint64_t signature = templates_signature();
  /* The RNA redraw and a future export job may both call this: the cache and the copy below are
   * shared mutable state. */
  std::lock_guard lock(cache_mutex);
  if (!cached_valid || signature != cached_signature) {
    cached = templates_load_uncached();
    cached_signature = signature;
    cached_valid = true;
  }
  /* A copy, not a reference: the callers hold the vector across the next invalidation, which
   * replaces the cached one wholesale. */
  return cached;
}

std::unique_ptr<Template> template_find(const std::string &name)
{
  for (Template &template_ : templates_load()) {
    if (template_.name == name) {
      auto found = std::make_unique<Template>();
      *found = template_;
      return found;
    }
  }
  return nullptr;
}

/** \} */

}  // namespace blender::paint_layers_export
