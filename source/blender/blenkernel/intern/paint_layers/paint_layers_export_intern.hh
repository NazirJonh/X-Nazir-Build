/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/** \file
 * \ingroup bke
 *
 * Shared between the template reader and the plan/executor of the paint-layer export: the label
 * comparison key, and the resolved view of a slot's source id. Templates name channels and mesh
 * maps with their UI labels, and the matching is case-insensitive with the spaces and underscores
 * squeezed out, so a preset written in another engine's spelling ("BaseColor",
 * "WorldSpaceNormal") resolves to the same thing.
 *
 * #ResolvedSource lives here so the plan can store it in #PlannedOutput and the executor can read
 * it without re-parsing the source id strings: resolving once in the plan keeps what the plan
 * promises and what the executor writes from drifting apart when a new source kind is added.
 */

#include <cstdint>
#include <string>

#include "BLI_vector.hh"

namespace blender::paint_layers_export {

/** The comparison key of a label: lowercased, spaces and underscores squeezed out. */
std::string label_key(const std::string &label);

/** The derived maps a `CONV:` source id names. */
enum class ConvMap : int8_t {
  NormalOpenGL,
  NormalDirectX,
  Glossiness,
  Diffuse,
  Specular,
};

/** One derived map: its formula, the channels it reads, and how the executor computes it. The
 * instances live in the static registry of the plan's source table, so a #ResolvedSource may hold
 * the pointer indefinitely. */
struct ConvInfo {
  ConvMap map;
  const char *label;
  /** The channels the formula reads, as #eMaterialPaintChannel values. */
  Vector<int> required_channels;
  bool is_color;
  bool flip_green;
};

/** What one slot source resolves to, as the plan and the executor both read it. */
struct ResolvedSource {
  enum class Kind : int8_t {
    /** No map assigned. */
    None,
    /** A channel of the stack, as an #eMaterialPaintChannel. */
    Channel,
    /** A derived map, as a #ConvMap. */
    Conv,
    /** A baked mesh-map atlas, as an #eMaterialMeshMapType. */
    MeshMap,
    /** An id the table does not know. */
    Unknown,
  };

  Kind kind = Kind::None;
  int channel = -1;
  const ConvInfo *conv = nullptr;
  int mesh_map_type = -1;
  /** The name the plan's `$channel` and diagnostics use. */
  std::string label;
  bool is_color = false;
};

}  // namespace blender::paint_layers_export
