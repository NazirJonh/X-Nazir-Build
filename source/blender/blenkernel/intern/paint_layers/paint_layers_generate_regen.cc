/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * The #Main-side half of the paint-layer generator: it owns the generated group, creates and
 * reuses the per-row groups, wires the group instance into the material, schedules the rebuild
 * and keeps the derived data consistent across a copy and a memfile undo.
 */

#include "BKE_paint_layers_generate.hh"

#include <iterator>
#include <utility>

#include "BLI_listbase.h"
#include "BLI_listbase_iterator.hh"
#include "BLI_map.hh"
#include "BLI_math_vector.h"
#include "BLI_set.hh"
#include "BLI_span.hh"
#include "BLI_string.h"
#include "BLI_string_utf8.h"
#include "BLI_ustring.hh"
#include "BLI_threads.h"
#include "BLI_time.h"
#include "BLI_uuid.h"
#include "BLI_vector.hh"

#include "BKE_idprop.hh"
#include "BKE_layer.hh"
#include "BKE_lib_id.hh"
#include "BKE_lib_query.hh"
#include "BKE_library.hh"
#include "BKE_main.hh"
#include "BKE_material.hh"
#include "BKE_mesh_maps.hh"
#include "BKE_node.hh"
#include "BKE_node_legacy_types.hh"
#include "BKE_node_runtime.hh"
#include "BKE_node_tree_interface.hh"
#include "BKE_node_tree_update.hh"
#include "BKE_paint.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_composite.hh"
#include "BKE_paint_layers_frozen.hh"
#include "BKE_paint_layers_generator_registry.hh"
#include "BKE_paint_layers_gradient.hh"
#include "BKE_paint_material_composite.hh"
#include "BKE_paint_material_resolve.hh"

#include "DEG_depsgraph.hh"
#include "DEG_depsgraph_build.hh"

#include "NOD_shader.h"
#include "NOD_socket.hh"

#include "DNA_ID.h"
#include "DNA_image_types.h"
#include "DNA_layer_types.h"
#include "DNA_material_types.h"
#include "DNA_node_types.h"
#include "DNA_object_enums.h"
#include "DNA_object_types.h"
#include "DNA_uuid_types.h"
#include "DNA_windowmanager_types.h"

#include "paint_layers_generate_intern.hh"
#include "paint_layers_generate_layout.hh"
#include "paint_layers_intern.hh"
#include "paint_layers_kind.hh"

namespace blender {
using namespace bke::paint_layers;

/**
 * The root tree of \a ma: the one it already owns, or a fresh one. A tree in the pointer that is
 * not this material's is left alone (and reported) and replaced by a fresh tree.
 *
 * \return null when the tree could not be created.
 */
static bNodeTree *root_tree_ensure(Main &bmain,
                                   Material &ma,
                                   PaintLayersRegenerateReport &report,
                                   bool &r_created)
{
  r_created = false;
  bNodeTree *tree = ma.paint_layers_tree;
  const bool owned = tree != nullptr &&
                     BLI_uuid_equal(tree_owner_uid_get(*tree), ma.paint_layers_owner_uid);
  if (tree != nullptr && !owned) {
    /* Somebody replaced the pointer with a tree that is not ours. Leave their data alone and make a
     * fresh tree; the foreign one keeps whatever users it has. */
    ma.paint_layers_tree = nullptr;
    tree = nullptr;
    report.replaced_foreign_tree = true;
  }

  char root_name[MAX_ID_NAME - 2];
  /* A leading dot keeps the generated tree out of every ID picker and #Node Groups list (#ID name
   * convention: `interface_template_id` hides `id->name[2] == '.'`). */
  SNPRINTF(root_name, ".PBR Layers (%s)", ma.id.name + 2);
  if (tree == nullptr) {
    tree = bke::node_tree_add_tree(&bmain, root_name, "ShaderNodeTree");
    if (tree == nullptr) {
      return nullptr;
    }
    /* The tree is created with one user, which is this material from here on. */
    ma.paint_layers_tree = tree;
    tree_owner_uid_set(*tree, ma.paint_layers_owner_uid);
    r_created = true;
  }
  else if (!STREQ(tree->id.name + 2, root_name)) {
    /* The material was renamed. The pointer in #paint_layers_tree already found the tree, so this
     * is a rename of a known ID, never a name lookup. */
    BKE_id_rename(bmain, tree->id, root_name);
  }
  return tree;
}

/**
 * Hands each layer a node group of its own during one regeneration, reusing an old one by layer
 * marker so a regeneration does not create a data-block per row each time.
 */
class LayerTreeFactory {
 public:
  LayerTreeFactory(Main &bmain, Material &ma, const bNodeTree &root, const Span<int> wired_channels)
      : bmain_(bmain), ma_(ma), wired_channels_(wired_channels), forms_(paint_layers_form_map(ma))
  {
    /* The layer groups this material already owns, found in #Main rather than through the root's
     * instances: an undo detaches those, and groups only reachable through them would be left
     * behind as orphans for every regeneration after one. */
    for (bNodeTree &candidate : bmain.nodetrees) {
      bUUID marker = BLI_uuid_nil();
      if (&candidate != &root && layer_tree_marker_get(candidate, marker) &&
          BLI_uuid_equal(tree_owner_uid_get(candidate), ma.paint_layers_owner_uid))
      {
        old_.append(&candidate);
      }
      bUUID source_marker = BLI_uuid_nil();
      if (source_group_row_get(candidate, source_marker) &&
          BLI_uuid_equal(tree_owner_uid_get(candidate), ma.paint_layers_owner_uid))
      {
        old_sources_.append(&candidate);
      }
    }
  }

  /**
   * The group holding a copy of the source graph of the Material row \a layer, filled and current:
   * its old one refilled when the source's content moved, or a fresh one. Null when the source
   * cannot be wrapped; the group is then left for #prune_unused.
   */
  bNodeTree *source_group_get(const MaterialPaintLayer &layer)
  {
    if (layer.material == nullptr) {
      return nullptr;
    }
    if (bNodeTree **handed = source_handed_.lookup_ptr(&layer)) {
      return *handed;
    }
    char name[MAX_ID_NAME - 2];
    SNPRINTF(name, ".PL Source %s", layer.name[0] != '\0' ? layer.name : "Layer");
    bNodeTree *group = nullptr;
    for (bNodeTree *candidate : old_sources_) {
      bUUID marker = BLI_uuid_nil();
      if (!sources_used_.contains(candidate) && source_group_row_get(*candidate, marker) &&
          BLI_uuid_equal(marker, layer.marker))
      {
        group = candidate;
        break;
      }
    }
    bool current = false;
    const SourceGroupMapping mapping = source_group_mapping_get(ma_, layer);
    if (group == nullptr) {
      group = bke::node_tree_add_tree(&bmain_, name, "ShaderNodeTree");
      if (group == nullptr) {
        return nullptr;
      }
      /* The only user must be the instance node, which adds its own reference when assigned. */
      id_us_min(&group->id);
      tree_owner_uid_set(*group, ma_.paint_layers_owner_uid);
      source_group_row_set(*group, layer.marker);
      created_ = true;
    }
    else {
      uint64_t stored = 0;
      current = tree_topology_hash_get(*group, stored) &&
                stored == source_group_content_hash(
                              *layer.material, mapping.mapped, mapping.axes, mapping.effects);
      if (!STREQ(group->id.name + 2, name)) {
        BKE_id_rename(bmain_, group->id, name);
      }
    }
    sources_used_.append(group);
    if (!current) {
      tree_hash_clear(*group);
      /* A fill replaces the private copies of the groups the source is reached through, which are
       * ID references that appeared or disappeared. */
      created_ = true;
      if (!source_group_fill(bmain_,
                             *group,
                             *layer.material,
                             mapping.mapped,
                             mapping.axes,
                             mapping.effects))
      {
        /* Remembered, so the other channels of the row do not fill it again. */
        source_handed_.add(&layer, nullptr);
        return nullptr;
      }
      pending_hashes_.append({group,
                              source_group_content_hash(
                                  *layer.material, mapping.mapped, mapping.axes, mapping.effects)});
      source_group_structure_hash_set(*group,
                                      source_group_structure_hash(*layer.material,
                                                                  mapping.mapped,
                                                                  mapping.axes,
                                                                  mapping.effects));
    }
    source_handed_.add(&layer, group);
    return group;
  }

  /** The source groups handed out so far. */
  Span<bNodeTree *> sources_used() const
  {
    return sources_used_;
  }

  /** The group holding \a layer's nodes: its old one (kept or emptied), or a fresh one. */
  bNodeTree *layer_tree_get(const MaterialPaintLayer &layer)
  {
    /* Handed out once per pass: the build asks per channel, and a second ask must return the same
     * tree rather than create a fresh one. */
    if (bNodeTree **handed = handed_.lookup_ptr(&layer)) {
      return *handed;
    }
    char name[MAX_ID_NAME - 2];
    SNPRINTF(name, ".PL Layer %s", layer.name[0] != '\0' ? layer.name : "Layer");
    const uint64_t topology = paint_layers_layer_topology_hash(ma_, layer, wired_channels_, forms_);
    for (bNodeTree *candidate : old_) {
      if (used_.contains(candidate)) {
        continue;
      }
      bUUID marker = BLI_uuid_nil();
      if (layer_tree_marker_get(*candidate, marker) && BLI_uuid_equal(marker, layer.marker)) {
        uint64_t stored = 0;
        const bool has_stored = tree_topology_hash_get(*candidate, stored);
        PBR_LAYERS_LOG("[PBR-Layers regen]   layer=\"%s\" group topology stored=%llu (has=%d) now=%llu => %s\n",
               layer.name,
               (unsigned long long)stored,
               int(has_stored),
               (unsigned long long)topology,
               (has_stored && stored == topology) ? "group KEPT" : "group CLEARED + REBUILT");
        if (has_stored && stored == topology) {
          /* Unchanged: keep the nodes and the interface; the build only re-links the instance.
           * The name is not part of the hash, so a rename lands here and only renames the group. */
          if (!STREQ(candidate->id.name + 2, name)) {
            BKE_id_rename(bmain_, candidate->id, name);
          }
          used_.append(candidate);
          unchanged_.add(&layer);
          handed_.add(&layer, candidate);
          return candidate;
        }
        /* The structure changed: the root was cleared before the build, so nothing instantiates
         * the group any more, and a full clear drops the stale nodes and interface. The stored hash
         * is dropped with them and written back only once the regeneration succeeded, so a build
         * that failed half way is never taken for a finished group. */
        tree_clear(bmain_, *candidate);
        tree_hash_clear(*candidate);
        /* The keyed blend nodes are gone with the nodes; the commit after the build recounts. */
        prop_int_set(candidate->id.properties, BLEND_NODE_COUNT_PROP, -1);
        prop_int_set(candidate->id.properties, CURVES_NODE_COUNT_PROP, -1);
        pending_hashes_.append({candidate, topology});
        if (!STREQ(candidate->id.name + 2, name)) {
          BKE_id_rename(bmain_, candidate->id, name);
        }
        used_.append(candidate);
        handed_.add(&layer, candidate);
        return candidate;
      }
    }
    PBR_LAYERS_LOG("[PBR-Layers regen]   layer=\"%s\" no previous group => NEW group\n", layer.name);
    bNodeTree *fresh = bke::node_tree_add_tree(&bmain_, name, "ShaderNodeTree");
    if (fresh == nullptr) {
      return nullptr;
    }
    /* The only user must be the instance node, which adds its own reference when assigned. */
    id_us_min(&fresh->id);
    tree_owner_uid_set(*fresh, ma_.paint_layers_owner_uid);
    uid_prop_set(fresh->id.properties, TREE_LAYER_PROP, layer.marker);
    pending_hashes_.append({fresh, topology});
    used_.append(fresh);
    handed_.add(&layer, fresh);
    created_ = true;
    return fresh;
  }

  /** Whether \a layer's group was kept unchanged in this pass. */
  bool is_unchanged(const MaterialPaintLayer &layer) const
  {
    return unchanged_.contains(&layer);
  }

  /**
   * Drop the stored topology hash of \a layer's group so the next regeneration rebuilds it. A
   * failed rebuild of a kept group leaves an empty tree that must not be taken for current.
   */
  void invalidate_layer(const MaterialPaintLayer &layer)
  {
    unchanged_.remove(&layer);
    if (bNodeTree *const *handed = handed_.lookup_ptr(&layer)) {
      tree_hash_clear(**handed);
      pending_hashes_.remove_if(
          [&](const std::pair<bNodeTree *, uint64_t> &item) { return item.first == *handed; });
    }
  }

  /** The groups handed out so far. */
  Span<bNodeTree *> used() const
  {
    return used_;
  }

  /**
   * The groups this pass built or rebuilt, which are the only ones whose nodes changed. A kept
   * group is not here: its nodes, interface and values were already current.
   *
   * Source groups come first: a layer group instances them, so its own update has to see their
   * current interface.
   */
  Vector<bNodeTree *> built_trees() const
  {
    Vector<bNodeTree *> sources;
    Vector<bNodeTree *> layers;
    for (const auto &item : pending_hashes_) {
      bUUID marker = BLI_uuid_nil();
      if (source_group_row_get(*item.first, marker)) {
        sources.append(item.first);
      }
      else {
        layers.append(item.first);
      }
    }
    sources.extend(layers);
    return sources;
  }

  /** Delete the groups nobody uses any more. */
  void prune_unused()
  {
    for (bNodeTree *layer_tree : old_) {
      if (used_.contains(layer_tree)) {
        continue;
      }
      /* The layer is gone and its group has no users; a tree the user linked keeps its users. */
      if (ID_REAL_USERS(&layer_tree->id) <= 0) {
        this->tree_delete(layer_tree);
      }
    }
    for (bNodeTree *layer_tree : used_) {
      /* The build asked for a group but did not instantiate it, so nothing owns it. */
      if (ID_REAL_USERS(&layer_tree->id) <= 0) {
        this->tree_delete(layer_tree);
      }
    }
    /* Last: deleting a layer group frees the instance that held its source group. */
    for (bNodeTree *source_tree : old_sources_) {
      if (!sources_used_.contains(source_tree) && ID_REAL_USERS(&source_tree->id) <= 0) {
        this->tree_delete(source_tree);
      }
    }
    for (bNodeTree *source_tree : sources_used_) {
      /* A source group that was filled but is not instantiated, or whose fill failed. */
      if (ID_REAL_USERS(&source_tree->id) <= 0) {
        this->tree_delete(source_tree);
      }
    }
    /* The private copies of the groups a deleted source group instanced. */
    source_group_paths_prune(bmain_, ma_.paint_layers_owner_uid);
  }

  /** Record the topology of every group this pass built; call once the whole build succeeded. */
  void topology_hashes_commit()
  {
    for (const auto &[tree, topology] : pending_hashes_) {
      tree_topology_hash_set(*tree, topology);
    }
    pending_hashes_.clear();
  }

  bool groups_created() const
  {
    return created_;
  }
  bool groups_deleted() const
  {
    return deleted_;
  }

 private:
  /** Delete \a tree, and forget the hash a build meant to store on it. */
  void tree_delete(bNodeTree *tree)
  {
    pending_hashes_.remove_if(
        [&](const std::pair<bNodeTree *, uint64_t> &item) { return item.first == tree; });
    /* Its nodes go first so the groups they instance lose that user before they are pruned. */
    tree_clear_nodes(bmain_, *tree);
    BKE_id_delete(&bmain_, tree);
    deleted_ = true;
  }

  Main &bmain_;
  Material &ma_;
  Span<int> wired_channels_;
  /** The place-dependent form of every row, walked once for the whole regeneration. */
  PaintLayerFormMap forms_;
  /** The groups this material owned before the regeneration. */
  Vector<bNodeTree *> old_;
  /** The groups handed out in this regeneration. */
  Vector<bNodeTree *> used_;
  /** The source groups this material owned before the regeneration, and those handed out since. */
  Vector<bNodeTree *> old_sources_;
  Vector<bNodeTree *> sources_used_;
  Map<const MaterialPaintLayer *, bNodeTree *> source_handed_;
  /** The group handed to each row this pass, so a second ask returns the same tree. */
  Map<const MaterialPaintLayer *, bNodeTree *> handed_;
  /** The rows whose group was kept unchanged (its topology hash matched). */
  Set<const MaterialPaintLayer *> unchanged_;
  /** Groups built or rebuilt this pass with the hash to store on them after a successful build. */
  Vector<std::pair<bNodeTree *, uint64_t>> pending_hashes_;
  bool created_ = false;
  bool deleted_ = false;
};

/** Update the layer groups first, then the root that instances them. */
static void generated_trees_update(Main &bmain, const Span<bNodeTree *> layer_trees, bNodeTree &root)
{
  for (bNodeTree *layer_tree : layer_trees) {
    BKE_ntree_update_tag_all(layer_tree);
    BKE_ntree_update_after_single_tree_change(bmain, *layer_tree);
    DEG_id_tag_update(&layer_tree->id, ID_RECALC_SYNC_TO_EVAL);
  }
  BKE_ntree_update_tag_all(&root);
  BKE_ntree_update_after_single_tree_change(bmain, root);
}

/**
 * Keep the branches of the generated Mix nodes alive in EEVEE's inactive-branch prune.
 *
 * A row's blend factor is a uniform (its opacity, a coverage) that legitimately reaches 0 when the
 * row is hidden. Disconnecting the branch at that value rewrites the shader, so hiding and showing
 * a row would recompile it. The flag makes such nodes uniform-only; the tree records that it was
 * swept so a kept tree is not walked again, while a rebuilt one is (its new nodes lack the flag).
 */
static void prune_guard_tree(bNodeTree &tree, const bool force)
{
  if (!force && prop_int_get(tree.id.properties, TREE_PRUNE_GUARD_PROP, 0) != 0) {
    return;
  }
  for (bNode &node : tree.nodes) {
    if (node.type_legacy == SH_NODE_MIX) {
      node.flag |= NODE_KEEP_INACTIVE_BRANCH;
    }
  }
  prop_int_set(tree.id.properties, TREE_PRUNE_GUARD_PROP, 1);
}

/** Sweep the root and every layer group instance of \a ma. */
static void prune_guard_apply(Material &ma, const bool force)
{
  if (ma.paint_layers_tree == nullptr) {
    return;
  }
  bNodeTree &root = *ma.paint_layers_tree;
  prune_guard_tree(root, force);
  for (bNode &node : root.nodes) {
    if (!node.is_group() || node.id == nullptr || GS(node.id->name) != ID_NT) {
      continue;
    }
    bNodeTree *group = id_cast<bNodeTree *>(node.id);
    if (group == nullptr) {
      continue;
    }
    bUUID marker = BLI_uuid_nil();
    if (!layer_tree_marker_get(*group, marker)) {
      continue;
    }
    prune_guard_tree(*group, force);
  }
}

/**
 * Bring every layer group's name in line with its row. A kept regeneration never reaches
 * #LayerTreeFactory::layer_tree_get, and the name is no longer part of the topology hash, so a
 * rename lands here; a rebuild already does this in the factory.
 */
static void layer_groups_rename(Main &bmain, Material &ma)
{
  if (ma.paint_layers_tree == nullptr) {
    return;
  }
  for (bNode &node : ma.paint_layers_tree->nodes) {
    if (!node.is_group() || node.id == nullptr || GS(node.id->name) != ID_NT) {
      continue;
    }
    bNodeTree *group = id_cast<bNodeTree *>(node.id);
    if (group == nullptr) {
      continue;
    }
    bUUID marker = BLI_uuid_nil();
    if (!layer_tree_marker_get(*group, marker)) {
      continue;
    }
    const MaterialPaintLayer *layer = BKE_paint_layers_find(ma, marker);
    if (layer == nullptr) {
      continue;
    }
    char name[MAX_ID_NAME - 2];
    SNPRINTF(name, ".PL Layer %s", layer->name[0] != '\0' ? layer->name : "Layer");
    if (!STREQ(group->id.name + 2, name)) {
      BKE_id_rename(bmain, group->id, name);
    }
  }
}

/**
 * The node in \a ma's embedded tree that instances \a tree: found by its marker and re-pointed when
 * it names a different tree, created when missing.
 *
 * \return null when the instance node cannot be created.
 */
static bNode *instance_ensure(Material &ma, bNodeTree &tree)
{
  bNode *instance = instance_find(ma, ma.paint_layers_owner_uid);
  if (instance == nullptr) {
    if (ma.nodetree->typeinfo == nullptr || ma.nodetree->typeinfo->group_idname == nullptr) {
      return nullptr;
    }
    instance = bke::node_add_node(nullptr, *ma.nodetree, ma.nodetree->typeinfo->group_idname);
    if (instance == nullptr) {
      return nullptr;
    }
    instance->location[0] = -200.0f;
    instance->location[1] = 0.0f;
  }
  if (instance->id != &tree.id) {
    if (instance->id != nullptr) {
      id_us_min(instance->id);
    }
    instance->id = &tree.id;
    id_us_plus(&tree.id);
    instance_uid_set(*instance, ma.paint_layers_owner_uid);
    /* A group assigned after the node was created only grows its sockets once the updater is told
     * the node's group changed; a plain tree update does not notice. */
    BKE_ntree_update_tag_node_property(ma.nodetree, instance);
  }
  return instance;
}

/**
 * Refill, in place, the source group of each Material row whose source's content moved since the
 * group was filled. A kept root and a kept layer group do not rebuild, so this is what brings a
 * source edit that changed no structure (a node's setting, a link) into the group. The group's
 * outputs stay as they were: a change in which channels it feeds is a structural change that the
 * row's live signature (#paint_layer_material_live_signature) turns into a rebuild.
 */
static void source_groups_refresh(Main &bmain, Material &ma)
{
  /* Collect the rows first: a material that reads no source must not walk every node tree on
   * every update. */
  Vector<std::pair<bUUID, const MaterialPaintLayer *>> rows;
  BKE_paint_layers_foreach_source_row(
      static_cast<const Material &>(ma),
      [&](const MaterialPaintLayer &layer) -> bool {
        if (layer.material != nullptr) {
          rows.append({layer.marker, &layer});
        }
        return true;
      });
  if (rows.is_empty()) {
    return;
  }

  /* One pass over the trees instead of one pass per row: a stack with several Material rows used
   * to scan #Main's whole node tree list once per row. */
  Vector<std::pair<bUUID, bNodeTree *>> groups;
  for (bNodeTree &group : bmain.nodetrees) {
    bUUID marker = BLI_uuid_nil();
    if (!source_group_row_get(group, marker) ||
        !BLI_uuid_equal(tree_owner_uid_get(group), ma.paint_layers_owner_uid))
    {
      continue;
    }
    groups.append({marker, &group});
  }
  if (groups.is_empty()) {
    return;
  }

  for (const auto &[row_marker, layer] : rows) {
    bNodeTree *group = nullptr;
    for (const auto &item : groups) {
      if (BLI_uuid_equal(item.first, row_marker)) {
        group = item.second;
        break;
      }
    }
    if (group == nullptr) {
      continue;
    }
    /* A kept source group follows its row's name like a layer group; the name is not hashed. */
    char group_name[MAX_ID_NAME - 2];
    SNPRINTF(group_name, ".PL Source %s", layer->name[0] != '\0' ? layer->name : "Layer");
    if (!STREQ(group->id.name + 2, group_name)) {
      BKE_id_rename(bmain, group->id, group_name);
    }
    const SourceGroupMapping mapping = source_group_mapping_get(ma, *layer);
    const uint64_t content = source_group_content_hash(
        *layer->material, mapping.mapped, mapping.axes, mapping.effects);
    uint64_t stored = 0;
    if (tree_topology_hash_get(*group, stored) && stored == content) {
      continue;
    }
    /* Only socket values moved (a slider dragged): the group takes them in place, with no
     * rebuild of its nodes and no change of relations. */
    const uint64_t structure = source_group_structure_hash(
        *layer->material, mapping.mapped, mapping.axes, mapping.effects);
    uint64_t stored_structure = 0;
    if (source_group_structure_hash_get(*group, stored_structure) &&
        stored_structure == structure &&
        source_group_values_sync(bmain, *group, *layer->material))
    {
      tree_topology_hash_set(*group, content);
      DEG_id_tag_update(&ma.id, ID_RECALC_SHADING | ID_RECALC_SYNC_TO_EVAL);
      continue;
    }
    tree_hash_clear(*group);
    if (source_group_fill(
            bmain, *group, *layer->material, mapping.mapped, mapping.axes, mapping.effects))
    {
      tree_topology_hash_set(*group, content);
      source_group_structure_hash_set(*group, structure);
      /* The private copies of the groups on the source's path are new IDs. */
      DEG_relations_tag_update(&bmain);
    }
    else {
      /* Nothing to show any more: the rebuild decides what the row lays instead. */
      ma.paint_layers_flag |= MA_PAINT_LAYERS_REGEN;
    }
    BKE_ntree_update_tag_all(group);
    BKE_ntree_update_after_single_tree_change(bmain, *group);
    DEG_id_tag_update(&group->id, ID_RECALC_SYNC_TO_EVAL);
    DEG_id_tag_update(&ma.id, ID_RECALC_SHADING | ID_RECALC_SYNC_TO_EVAL);
  }
}

/**
 * The embedded tree and the generated group were rewritten in place. A shading tag alone
 * re-evaluates the existing evaluated copies without re-copying them, so the viewport would keep
 * the group node's old sockets and never show the new rows; a final render, which builds its own
 * copies, would. Only an ID reference that appeared or disappeared is a relation change.
 */
static void regenerate_tags(Main &bmain,
                            Material &ma,
                            bNodeTree &tree,
                            const bool relations_changed)
{
  DEG_id_tag_update(&tree.id, ID_RECALC_SYNC_TO_EVAL);
  DEG_id_tag_update(&ma.id, ID_RECALC_SHADING | ID_RECALC_SYNC_TO_EVAL);
  if (relations_changed) {
    DEG_relations_tag_update(&bmain);
  }
}

/* -------------------------------------------------------------------- */
/** \name Viewport paint pass preview
 *
 * The preview keeps a Mix Shader between the material's Principled and its Material Output, with an
 * Emission fed by one channel's generated result. The mix factor is the only thing that moves when
 * a pass is selected: 0 shows the material, 1 shows the pass. The nodes are marked so a user's own
 * Mix or Emission is never mistaken for them.
 * \{ */

/** A marked viewer node of \a ma's embedded tree, or null. */
static bNode *viewer_node_find(Material &ma, const char *prop_key, const int type_legacy)
{
  if (ma.nodetree == nullptr) {
    return nullptr;
  }
  for (bNode &node : ma.nodetree->nodes) {
    if (node.type_legacy != type_legacy) {
      continue;
    }
    if (prop_int_get(node.prop, prop_key, 0) != 0) {
      return &node;
    }
  }
  return nullptr;
}

/**
 * The node feeding \a socket, and how many links feed it. More than one is ambiguous and treated as
 * a hand-built graph by the caller.
 */
static bNode *viewer_socket_source(const bNodeTree &tree,
                                   const bNodeSocket &socket,
                                   int &r_links_num)
{
  bNode *from = nullptr;
  r_links_num = 0;
  for (const bNodeLink &link : tree.links) {
    if (link.tosock != &socket) {
      continue;
    }
    r_links_num++;
    from = link.fromnode;
  }
  return from;
}

static bool viewer_socket_linked_to(const bNodeTree &tree,
                                    const bNodeSocket &to,
                                    const bNodeSocket &from)
{
  for (const bNodeLink &link : tree.links) {
    if (link.tosock == &to && link.fromsock == &from) {
      return true;
    }
  }
  return false;
}

static bool viewer_mix_factor_set(bNodeTree &tree, bNode &mix, const float factor)
{
  bNodeSocket *fac = socket_in(mix, "Fac");
  if (fac == nullptr) {
    return false;
  }
  bool changed = false;
  for (const bNodeLink &link : tree.links) {
    if (link.tosock == fac) {
      changed = true;
      break;
    }
  }
  bke::node_remove_socket_links(tree, *fac);
  if (bNodeSocketValueFloat *value = static_cast<bNodeSocketValueFloat *>(fac->default_value)) {
    if (value->value != factor) {
      value->value = factor;
      changed = true;
    }
  }
  return changed;
}

static void viewer_depsgraph_tag(Main *bmain, Material &ma)
{
  if (ma.nodetree == nullptr) {
    return;
  }
  BKE_ntree_update_tag_all(ma.nodetree);
  if (bmain != nullptr) {
    BKE_ntree_update_after_single_tree_change(*bmain, *ma.nodetree);
  }
  DEG_id_tag_update(&ma.id, ID_RECALC_SHADING | ID_RECALC_SYNC_TO_EVAL);
}

bool BKE_paint_layers_is_view_pass_mix(const bNode &node)
{
  return node.type_legacy == SH_NODE_MIX_SHADER &&
         prop_int_get(node.prop, VIEW_PASS_MIX_PROP, 0) != 0;
}

bool BKE_paint_layers_is_alpha_checker_mix(const bNode &node)
{
  return node.type_legacy == SH_NODE_MIX_SHADER &&
         prop_int_get(node.prop, VIEW_PASS_CHECKER_MIX_PROP, 0) != 0;
}

/** The active row of \a ma, or null. */
static MaterialPaintLayer *view_pass_active_layer(const Material &ma)
{
  Material &mutable_ma = const_cast<Material &>(ma);
  MaterialPaintLayer *active = BKE_paint_layers_active_layer_get(mutable_ma);
  /* A content correction answers as itself, but the mask it is laid under is its row's. A mask
   * item is already answered as that row. */
  if (active != nullptr && active->role == MA_PAINT_LAYER_ROLE_EFFECT) {
    if (MaterialPaintLayer *owner = BKE_paint_layers_correction_owner(mutable_ma, *active)) {
      return owner;
    }
  }
  return active;
}

/** The flat color the viewer shows for a channel of the set that has no layer stack to show. */
static void view_pass_empty_color(const int pass, float r_color[4])
{
  /* The neutral value of the channel: no occlusion, a flat tangent normal, full coverage. */
  float value[3] = {0.0f, 0.0f, 0.0f};
  switch (pass) {
    case PAINT_MATERIAL_CHANNEL_AO:
    case PAINT_MATERIAL_CHANNEL_ALPHA:
      value[0] = value[1] = value[2] = 1.0f;
      break;
    case PAINT_MATERIAL_CHANNEL_NORMAL:
      value[0] = value[1] = 0.5f;
      value[2] = 1.0f;
      break;
    case PAINT_MATERIAL_CHANNEL_HEIGHT:
      /* A flat relief, not the black a map at its deepest would show. */
      value[0] = value[1] = value[2] = PAINT_HEIGHT_NEUTRAL;
      break;
    default:
      break;
  }
  copy_v3_v3(r_color, value);
  r_color[3] = 1.0f;
}

/** The interface output of \a tree named \a name, or null. */
static bNodeTreeInterfaceSocket *tree_output_interface_find(bNodeTree &tree, const char *name)
{
  tree.ensure_interface_cache();
  for (bNodeTreeInterfaceSocket *iface : tree.interface_outputs()) {
    if (iface->name != nullptr && STREQ(iface->name, name) && iface->identifier != nullptr) {
      return iface;
    }
  }
  return nullptr;
}

/** The Group Output input socket of \a tree fed by the interface output \a name. */
static bNodeSocket *tree_group_output_socket_find(bNodeTree &tree, const char *name)
{
  /* `group_output_node()` reads the topology cache; a root the node system has not touched since
   * it was built has none yet, and asking it would assert. */
  tree.ensure_topology_cache();
  bNode *output = tree.group_output_node();
  bNodeTreeInterfaceSocket *iface = tree_output_interface_find(tree, name);
  if (output == nullptr || iface == nullptr) {
    return nullptr;
  }
  return bke::node_find_socket(*output, SOCK_IN, UString::from_ptr_noinline(iface->identifier));
}

/** The instance in \a ma's generated root of the layer group \a marker, or null. */
static bNode *view_pass_layer_instance_find(const Material &ma, const bUUID &marker)
{
  if (ma.paint_layers_tree == nullptr || BLI_uuid_is_nil(marker)) {
    return nullptr;
  }
  for (bNode &node : ma.paint_layers_tree->nodes) {
    if (!node.is_group() || node.id == nullptr || GS(node.id->name) != ID_NT) {
      continue;
    }
    bNodeTree *group = id_cast<bNodeTree *>(node.id);
    if (group == nullptr) {
      continue;
    }
    bUUID group_marker = BLI_uuid_nil();
    if (!layer_tree_marker_get(*group, group_marker) ||
        !BLI_uuid_equal(group_marker, marker) ||
        !BLI_uuid_equal(tree_owner_uid_get(*group), ma.paint_layers_owner_uid))
    {
      continue;
    }
    return &node;
  }
  return nullptr;
}

/* Combined first, then every channel the generated tree can expose, then the active layer's mask.
 * Height is here although the Image Editor's display list leaves it out: the viewport shows the
 * channel's generated result directly, and the mask is a display of its own.
 *
 * Append-only: #Material::paint_layers_view_pass stores an index into this array. */
static constexpr int view_passes[] = {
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
/* Guards the stored indices: Combined has to stay zero, which is what files saved before the
 * preview read as, and reordering an entry needs a versioning step (see the list's declaration).
 * The eight channels above sit between Emission and the mask because the mask's index moved with
 * them (#version_paint_layers_view_pass_shift); nothing after this point may be inserted before
 * them without the same care. */
static_assert(view_passes[0] == PAINT_LAYER_PASS_COMBINED);
static_assert(std::size(view_passes) == 19);
static_assert(view_passes[1] == PAINT_MATERIAL_CHANNEL_BASE_COLOR &&
              view_passes[6] == PAINT_MATERIAL_CHANNEL_HEIGHT &&
              view_passes[std::size(view_passes) - 1] == PAINT_LAYER_MAP_MASK);

Span<int> BKE_paint_layers_view_passes()
{
  return Span<int>(view_passes, int(std::size(view_passes)));
}

int BKE_paint_layers_view_pass_get(const Material &ma)
{
  if (!BKE_paint_layers_is_layered(ma)) {
    return PAINT_LAYER_PASS_COMBINED;
  }
  const Span<int> passes = BKE_paint_layers_view_passes();
  if (passes.is_empty()) {
    return PAINT_LAYER_PASS_COMBINED;
  }
  int index = ma.paint_layers_view_pass;
  if (index < 0) {
    index = 0;
  }
  else if (index >= int(passes.size())) {
    index = int(passes.size()) - 1;
  }
  return passes[index];
}

bool BKE_paint_layers_view_pass_available(const Material &ma, const int pass)
{
  if (!BKE_paint_layers_is_layered(ma)) {
    return false;
  }
  if (pass == PAINT_LAYER_PASS_COMBINED) {
    return true;
  }
  if (pass == PAINT_LAYER_MAP_MASK) {
    MaterialPaintLayer *active = view_pass_active_layer(ma);
    if (active == nullptr || BKE_paint_layers_mask_base(*active) == nullptr) {
      return false;
    }
    /* Before the generated tree carries the mask output, offer the pass so choosing it can upgrade
     * the tree once. Afterwards, require the active row's group to expose it. */
    if (ma.paint_layers_tree == nullptr ||
        tree_output_interface_find(*ma.paint_layers_tree, "Result Mask") == nullptr)
    {
      return true;
    }
    bNode *instance = view_pass_layer_instance_find(ma, active->marker);
    if (instance == nullptr || instance->id == nullptr || GS(instance->id->name) != ID_NT) {
      return false;
    }
    bNodeTree *group = id_cast<bNodeTree *>(instance->id);
    return group != nullptr && instance_output_find(*group, *instance, "Mask") != nullptr;
  }
  /* Every role past the channel range has no generated result of its own. */
  if (pass < 0 || pass >= PAINT_MATERIAL_CHANNEL_NUM) {
    return false;
  }
  if (!BKE_paint_layers_channel_in_set(ma, eMaterialPaintChannel(pass))) {
    return false;
  }
  /* Every channel of the set is offered, as the Image Editor does: one without a layer stack has no
   * generated result, and the viewer shows its neutral flat value instead (see the sync). This
   * also keeps the check cheap, as it runs for each item of the header menu on every redraw. */
  return true;
}

bool BKE_paint_layers_view_pass_set(Material &ma, const int pass)
{
  /* Pass switching is a live-stack feature: the frozen snapshot is always shown combined, and its
   * remembered pass is restored by unfreeze. */
  if (BKE_paint_layers_is_frozen(ma)) {
    return false;
  }
  if (pass != PAINT_LAYER_PASS_COMBINED && !BKE_paint_layers_view_pass_available(ma, pass)) {
    return false;
  }
  const Span<int> passes = BKE_paint_layers_view_passes();
  int index = 0;
  if (pass != PAINT_LAYER_PASS_COMBINED) {
    for (int i = 1; i < int(passes.size()); i++) {
      if (passes[i] == pass) {
        index = i;
        break;
      }
    }
    if (index == 0) {
      /* A channel the display list does not offer (Height, Custom) is no preview. */
      return false;
    }
  }
  ma.paint_layers_view_pass = int16_t(index);
  return true;
}

/**
 * Point the root's `Result Mask` output at the active row's group instance. Returns false when the
 * active row has no mask output; a root saved before the output existed is scheduled for the one
 * rebuild that adds it.
 */
static bool view_pass_mask_root_link(Main *bmain, Material &ma, bool *r_changed)
{
  if (ma.paint_layers_tree == nullptr) {
    return false;
  }
  bNodeTree &root = *ma.paint_layers_tree;
  if (tree_output_interface_find(root, "Result Mask") == nullptr) {
    /* Only a tree with channel outputs can gain the mask output; one with nothing wired is left
     * alone, so the pass cannot schedule itself for rebuild forever. */
    /* #tree_output_interface_find above brought the interface cache current. */
    if (!root.interface_outputs().is_empty() &&
        (ma.paint_layers_flag & MA_PAINT_LAYERS_REGEN) == 0)
    {
      ma.paint_layers_flag |= MA_PAINT_LAYERS_REGEN;
      DEG_id_tag_update(&ma.id, ID_RECALC_SHADING | ID_RECALC_SYNC_TO_EVAL);
    }
    return false;
  }

  MaterialPaintLayer *active = view_pass_active_layer(ma);
  if (active == nullptr || BKE_paint_layers_mask_base(*active) == nullptr) {
    return false;
  }
  bNode *instance = view_pass_layer_instance_find(ma, active->marker);
  if (instance == nullptr || instance->id == nullptr || GS(instance->id->name) != ID_NT) {
    return false;
  }
  bNodeTree *group = id_cast<bNodeTree *>(instance->id);
  bNodeSocket *mask_out = (group != nullptr) ? instance_output_find(*group, *instance, "Mask") :
                                               nullptr;
  bNodeSocket *root_out = tree_group_output_socket_find(root, "Result Mask");
  bNode *root_output = (root_out != nullptr) ? &root_out->owner_node() : nullptr;
  if (mask_out == nullptr || root_output == nullptr || root_out == nullptr) {
    return false;
  }
  bool changed = false;
  if (!viewer_socket_linked_to(root, *root_out, *mask_out)) {
    bke::node_remove_socket_links(root, *root_out);
    bke::node_add_link(root, *instance, *mask_out, *root_output, *root_out);
    changed = true;
  }
  /* The mask's coverage follows the same active row: the checker reads its alpha holes. */
  bNodeSocket *coverage_out = tree_group_output_socket_find(root, "Result Mask Coverage");
  bNodeSocket *coverage_mask = (group != nullptr) ? instance_output_find(
                                                        *group, *instance, "Mask Coverage") :
                                                    nullptr;
  if (coverage_out != nullptr && coverage_mask != nullptr &&
      !viewer_socket_linked_to(root, *coverage_out, *coverage_mask))
  {
    root.ensure_topology_cache();
    bNode &coverage_node = coverage_out->owner_node();
    bke::node_remove_socket_links(root, *coverage_out);
    bke::node_add_link(root, *instance, *coverage_mask, coverage_node, *coverage_out);
    changed = true;
  }
  if (!changed) {
    return true;
  }
  BKE_ntree_update_tag_all(&root);
  if (bmain != nullptr) {
    BKE_ntree_update_after_single_tree_change(*bmain, root);
  }
  DEG_id_tag_update(&root.id, ID_RECALC_SYNC_TO_EVAL);
  if (r_changed != nullptr) {
    *r_changed = true;
  }
  return true;
}

/** Find the marked node \a prop_key of \a type_legacy, or create and mark it. */
static bNode *marked_node_ensure(Material &ma,
                                 const char *prop_key,
                                 const int type_legacy,
                                 bool &r_changed)
{
  bNode *node = viewer_node_find(ma, prop_key, type_legacy);
  if (node != nullptr) {
    return node;
  }
  node = bke::node_add_static_node(nullptr, *ma.nodetree, type_legacy);
  if (node == nullptr) {
    return nullptr;
  }
  prop_int_set(node->prop, prop_key, 1);
  r_changed = true;
  return node;
}

/** Write \a value into a float socket's default, reporting whether it moved. */
static bool socket_float_set(bNodeSocket *socket, const float value)
{
  if (socket == nullptr || socket->default_value == nullptr) {
    return false;
  }
  bNodeSocketValueFloat *storage = static_cast<bNodeSocketValueFloat *>(socket->default_value);
  if (storage->value == value) {
    return false;
  }
  storage->value = value;
  return true;
}

/** Write a grey into a colour socket's default, reporting whether it moved. */
static bool socket_color_grey_set(bNodeSocket *socket, const float value)
{
  if (socket == nullptr || socket->default_value == nullptr) {
    return false;
  }
  bNodeSocketValueRGBA *storage = static_cast<bNodeSocketValueRGBA *>(socket->default_value);
  if (storage->value[0] == value && storage->value[1] == value && storage->value[2] == value) {
    return false;
  }
  storage->value[0] = storage->value[1] = storage->value[2] = value;
  storage->value[3] = 1.0f;
  return true;
}

/** Link \a from_socket into \a to_socket when it is not already the source, and nothing else is. */
static bool socket_link_ensure(bNodeTree &tree,
                               bNode &from_node,
                               bNodeSocket &from_socket,
                               bNode &to_node,
                               bNodeSocket &to_socket)
{
  for (const bNodeLink &link : tree.links) {
    if (link.tosock == &to_socket && link.fromsock == &from_socket &&
        link.fromnode == &from_node)
    {
      return false;
    }
  }
  bke::node_remove_socket_links(tree, to_socket);
  bke::node_add_link(tree, from_node, from_socket, to_node, to_socket);
  return true;
}

/** The generated group's coverage output for \a channel, or null when the channel exposes none. */
static bNodeSocket *view_pass_coverage_find(const Material &ma, bNode &instance, const int channel)
{
  if (ma.paint_layers_tree == nullptr || channel < 0 || channel >= PAINT_MATERIAL_CHANNEL_NUM) {
    return nullptr;
  }
  const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
      eMaterialPaintChannel(channel));
  char name[64];
  /* A blend-independent coverage wins where the channel publishes one: every channel does, so the
   * checker reads what the rows laid rather than the colour's own fourth component. */
  if (channel_tracks_coverage(channel)) {
    SNPRINTF(name, "Result Coverage %s", info.ui_name);
    if (bNodeSocket *coverage = instance_output_find(*ma.paint_layers_tree, instance, name)) {
      return coverage;
    }
  }
  if (!BKE_paint_material_channel_tracks_content_alpha(eMaterialPaintChannel(channel))) {
    return nullptr;
  }
  SNPRINTF(name, "Result Content Alpha %s", info.ui_name);
  return instance_output_find(*ma.paint_layers_tree, instance, name);
}

/**
 * Route the Material Output's Surface away from \a checker_mix, back to whatever feeds the Mix's
 * first shader input. Called before the checker chain is removed or bypassed: without it the
 * Surface would stay linked to a node that is about to go (or to a half-built chain whose gate was
 * closed), and the material would render black outside the paint mode.
 *
 * Returns true when the Surface moved.
 */
static bool alpha_checker_surface_bypass(Material &ma, bNode &checker_mix)
{
  if (ma.nodetree == nullptr) {
    return false;
  }
  bNodeTree &tree = *ma.nodetree;
  bNode *output = ntreeShaderOutputNode(&tree, SHD_OUTPUT_ALL);
  bNodeSocket *surface = (output != nullptr) ? socket_in(*output, "Surface") : nullptr;
  bNodeSocket *checker_out = socket_out(checker_mix, "Shader");
  if (surface == nullptr || checker_out == nullptr) {
    return false;
  }
  /* Move only our own chain: the checker must be the Surface's single source. A Surface the user
   * routed, or one with several links, is their graph and is left alone. */
  int surface_links = 0;
  bool checker_feeds_surface = false;
  for (const bNodeLink &link : tree.links) {
    if (link.tosock != surface) {
      continue;
    }
    surface_links++;
    if (link.fromsock == checker_out && link.fromnode == &checker_mix) {
      checker_feeds_surface = true;
    }
  }
  if (!checker_feeds_surface || surface_links != 1) {
    return false;
  }

  /* The checker Mix's first shader input is the display branch it was laid over: the viewer Mix
   * for a channel pass, the Principled for Combined. That is what the Surface must show again. */
  bNode *source_node = nullptr;
  bNodeSocket *source_socket = nullptr;
  for (bNodeSocket &input : checker_mix.inputs) {
    if (input.type != SOCK_SHADER) {
      continue;
    }
    for (const bNodeLink &link : tree.links) {
      if (link.tosock == &input) {
        source_node = link.fromnode;
        source_socket = link.fromsock;
        break;
      }
    }
    break;
  }

  if (source_node == nullptr) {
    /* A half-built chain may have left the Mix's first input unlinked: the material's own surface
     * is still the Principled, and that is what must not render black. */
    for (bNode &node : tree.nodes) {
      if (node.type_legacy == SH_NODE_BSDF_PRINCIPLED) {
        source_node = &node;
        source_socket = socket_out(node, "BSDF");
        break;
      }
    }
  }

  bke::node_remove_socket_links(tree, *surface);
  if (source_node != nullptr && source_socket != nullptr) {
    bke::node_add_link(tree, *source_node, *source_socket, *output, *surface);
  }
  return true;
}

/**
 * The paint-mode alpha checker: a checker under whatever the viewer shows wherever the stack
 * leaves the canvas uncovered, so an empty or partly transparent channel reads as "no data"
 * instead of as black.
 *
 * The chain sits after the viewer Mix, so it covers the material's own shading and every channel
 * pass alike. \a coverage is the selected channel's blend-independent coverage (its "Result
 * Coverage"); \a coverage_when_missing is what the factor reads when the channel exposes none
 * (1 = fully covered, no checker; 0 = nothing there, checker everywhere). One Value socket gates
 * the whole chain and is the only thing that moves when the paint mode is entered or left. Returns
 * the shader socket to feed the Material Output, or null when the chain could not be built.
 */
static bNodeSocket *view_pass_alpha_checker_sync(Material &ma,
                                                 bNode *instance,
                                                 bNode &viewer_mix,
                                                 bNodeSocket &viewer_out,
                                                 bNodeSocket *coverage,
                                                 const float coverage_when_missing,
                                                 bool &r_changed)
{
  if (ma.nodetree == nullptr) {
    return nullptr;
  }
  bNodeTree &tree = *ma.nodetree;

  /* The first implementation read the Base Color result's alpha through a Separate Color node,
   * which has no Alpha output in a shader tree. Its marked nodes are still in saved materials;
   * drop them so the chain has one shape. */
  Vector<bNode *> stale;
  for (bNode &node : tree.nodes) {
    if (prop_int_get(node.prop, VIEW_PASS_CHECKER_SEP_BASE_PROP, 0) != 0 ||
        prop_int_get(node.prop, VIEW_PASS_CHECKER_SEP_ALPHA_PROP, 0) != 0 ||
        prop_int_get(node.prop, VIEW_PASS_CHECKER_MUL_PROP, 0) != 0)
    {
      stale.append(&node);
    }
  }
  for (bNode *node : stale) {
    bke::node_remove_node(nullptr, tree, *node, true, false);
    r_changed = true;
  }

  bNode *mix = marked_node_ensure(ma, VIEW_PASS_CHECKER_MIX_PROP, SH_NODE_MIX_SHADER, r_changed);
  bNode *tex = marked_node_ensure(ma, VIEW_PASS_CHECKER_TEX_PROP, SH_NODE_TEX_CHECKER, r_changed);
  bNode *coord = marked_node_ensure(
      ma, VIEW_PASS_CHECKER_COORD_PROP, SH_NODE_TEX_COORD, r_changed);
  bNode *emit = marked_node_ensure(ma, VIEW_PASS_CHECKER_EMIT_PROP, SH_NODE_EMISSION, r_changed);
  bNode *enable = marked_node_ensure(ma, VIEW_PASS_CHECKER_ENABLE_PROP, SH_NODE_VALUE, r_changed);
  bNode *inv = marked_node_ensure(ma, VIEW_PASS_CHECKER_INV_PROP, SH_NODE_MATH, r_changed);
  bNode *gate = marked_node_ensure(ma, VIEW_PASS_CHECKER_GATE_PROP, SH_NODE_MATH, r_changed);
  bNode *force = marked_node_ensure(ma, VIEW_PASS_CHECKER_FORCE_PROP, SH_NODE_VALUE, r_changed);
  bNode *forced = marked_node_ensure(ma, VIEW_PASS_CHECKER_MAX_PROP, SH_NODE_MATH, r_changed);
  if (mix == nullptr || tex == nullptr || coord == nullptr || emit == nullptr ||
      enable == nullptr || inv == nullptr || gate == nullptr || force == nullptr ||
      forced == nullptr)
  {
    return nullptr;
  }

  STRNCPY_UTF8(mix->label, "Paint Alpha Checker");
  STRNCPY_UTF8(tex->label, "Paint Alpha Checker Texture");
  STRNCPY_UTF8(emit->label, "Paint Alpha Checker Emission");
  STRNCPY_UTF8(enable->label, "Paint Alpha Checker Enable");
  STRNCPY_UTF8(force->label, "Paint Alpha Checker Force");
  inv->custom1 = NODE_MATH_SUBTRACT;
  gate->custom1 = NODE_MATH_MULTIPLY;
  forced->custom1 = NODE_MATH_MAXIMUM;

  /* The checker's look: the same two greys the transparency checker uses elsewhere, on the object
   * so the cells stay put while the view rotates. */
  bNodeSocket *tex_vector = socket_in(*tex, "Vector");
  bNodeSocket *tex_color1 = socket_in(*tex, "Color1");
  bNodeSocket *tex_color2 = socket_in(*tex, "Color2");
  bNodeSocket *tex_scale = socket_in(*tex, "Scale");
  bNodeSocket *tex_color = socket_out(*tex, "Color");
  bNodeSocket *coord_generated = socket_out(*coord, "Generated");
  bNodeSocket *emit_color = socket_in(*emit, "Color");
  bNodeSocket *emit_strength = socket_in(*emit, "Strength");
  bNodeSocket *emit_out = socket_out(*emit, "Emission");
  if (tex_vector == nullptr || tex_color1 == nullptr || tex_color2 == nullptr ||
      tex_scale == nullptr || tex_color == nullptr || coord_generated == nullptr ||
      emit_color == nullptr || emit_strength == nullptr || emit_out == nullptr)
  {
    return nullptr;
  }
  r_changed = socket_float_set(tex_scale, 32.0f) || r_changed;
  r_changed = socket_color_grey_set(tex_color1, 0.13f) || r_changed;
  r_changed = socket_color_grey_set(tex_color2, 0.35f) || r_changed;
  r_changed = socket_float_set(emit_strength, 1.0f) || r_changed;
  r_changed = socket_link_ensure(tree, *coord, *coord_generated, *tex, *tex_vector) || r_changed;
  r_changed = socket_link_ensure(tree, *tex, *tex_color, *emit, *emit_color) || r_changed;

  /* Coverage: 1 - content alpha, raised to one when the stack has no enabled row, times the mode
   * gate. A channel that exposes no coverage reads as fully covered, so it cannot introduce a
   * checker by itself -- except where the empty canvas should show through. */
  bNodeSocket *inv_a = socket_in(*inv, "Value");
  bNodeSocket *inv_b = socket_in(*inv, "Value_001");
  bNodeSocket *inv_out = socket_out(*inv, "Value");
  bNodeSocket *gate_a = socket_in(*gate, "Value");
  bNodeSocket *gate_b = socket_in(*gate, "Value_001");
  bNodeSocket *gate_out = socket_out(*gate, "Value");
  bNodeSocket *enable_out = socket_out(*enable, "Value");
  bNodeSocket *force_out = socket_out(*force, "Value");
  bNodeSocket *forced_a = socket_in(*forced, "Value");
  bNodeSocket *forced_b = socket_in(*forced, "Value_001");
  bNodeSocket *forced_out = socket_out(*forced, "Value");
  bNodeSocket *mix_fac = socket_in(*mix, "Fac");
  bNodeSocket *mix_viewer = socket_in(*mix, "Shader");
  bNodeSocket *mix_checker = socket_in(*mix, "Shader_001");
  bNodeSocket *mix_out = socket_out(*mix, "Shader");
  if (inv_a == nullptr || inv_b == nullptr || inv_out == nullptr || gate_a == nullptr ||
      gate_b == nullptr || gate_out == nullptr || enable_out == nullptr || force_out == nullptr ||
      forced_a == nullptr || forced_b == nullptr || forced_out == nullptr ||
      mix_fac == nullptr || mix_viewer == nullptr || mix_checker == nullptr || mix_out == nullptr)
  {
    return nullptr;
  }

  const bool any_enabled = BKE_paint_layers_any_row_enabled(ma);
  r_changed = socket_float_set(inv_a, 1.0f) || r_changed;
  if (coverage != nullptr && instance != nullptr) {
    r_changed = socket_link_ensure(tree, *instance, *coverage, *inv, *inv_b) || r_changed;
  }
  else {
    bke::node_remove_socket_links(tree, *inv_b);
    r_changed = socket_float_set(inv_b, coverage_when_missing) || r_changed;
  }
  r_changed = socket_link_ensure(tree, *inv, *inv_out, *forced, *forced_a) || r_changed;
  /* A stack with no enabled row shows the checker over everything, which reads as "nothing here
   * yet" even before the generated coverage has been rebuilt. */
  r_changed = socket_float_set(force_out, any_enabled ? 0.0f : 1.0f) || r_changed;
  r_changed = socket_link_ensure(tree, *force, *force_out, *forced, *forced_b) || r_changed;
  r_changed = socket_link_ensure(tree, *forced, *forced_out, *gate, *gate_a) || r_changed;
  r_changed = socket_link_ensure(tree, *enable, *enable_out, *gate, *gate_b) || r_changed;
  r_changed = socket_link_ensure(tree, *gate, *gate_out, *mix, *mix_fac) || r_changed;
  r_changed = socket_link_ensure(tree, viewer_mix, viewer_out, *mix, *mix_viewer) || r_changed;
  r_changed = socket_link_ensure(tree, *emit, *emit_out, *mix, *mix_checker) || r_changed;

  /* The one value the mode transition moves. */
  r_changed = socket_float_set(
                  enable_out,
                  (ma.paint_layers_flag & MA_PAINT_LAYERS_ALPHA_CHECKER) != 0 ? 1.0f : 0.0f) ||
              r_changed;

  return mix_out;
}

bool BKE_paint_layers_view_pass_sync(Main *bmain, Material &ma)
{
  if (ma.nodetree == nullptr || !BKE_paint_layers_is_layered(ma)) {
    return false;
  }
  /* A linked or override material's trees are owned by another file: never rewrite them for a
   * view-only setting. */
  if (!ID_IS_EDITABLE(&ma.id) || ID_IS_OVERRIDE_LIBRARY(&ma.id)) {
    return false;
  }

  int pass = BKE_paint_layers_view_pass_get(ma);
  if (pass != PAINT_LAYER_PASS_COMBINED && !BKE_paint_layers_view_pass_available(ma, pass)) {
    /* The channel left the material's set or lost its stack: the selector must not rest on a
     * pass that can no longer be shown. */
    ma.paint_layers_view_pass = 0;
    pass = PAINT_LAYER_PASS_COMBINED;
  }

  bNode *mix = viewer_node_find(ma, VIEW_PASS_MIX_PROP, SH_NODE_MIX_SHADER);
  const bool checker_wanted = (ma.paint_layers_flag & MA_PAINT_LAYERS_ALPHA_CHECKER) != 0;
  if (pass == PAINT_LAYER_PASS_COMBINED && !checker_wanted) {
    bNodeTree &tree = *ma.nodetree;
    bool changed = mix != nullptr && viewer_mix_factor_set(tree, *mix, 0.0f);
    /* The checker stays in the tree after the mode leaves; this value is what hides it, so the
     * material renders its own surface again. */
    if (bNode *enable = viewer_node_find(ma, VIEW_PASS_CHECKER_ENABLE_PROP, SH_NODE_VALUE)) {
      changed = socket_float_set(socket_out(*enable, "Value"), 0.0f) || changed;
    }
    /* Closing the gate is enough while the chain is intact, but a half-built one would forward an
     * unlinked shader and render black. Bypass the checker and make sure the viewer's own branch
     * is the Principled's shading. */
    if (bNode *checker = viewer_node_find(ma, VIEW_PASS_CHECKER_MIX_PROP, SH_NODE_MIX_SHADER)) {
      changed = alpha_checker_surface_bypass(ma, *checker) || changed;
      if (mix != nullptr) {
        ChannelUnavailableReason reason = ChannelUnavailableReason::None;
        const bNode *principled_const = BKE_paint_material_principled_find(ma, reason);
        bool principled_in_tree = false;
        for (bNode &node : tree.nodes) {
          if (&node == principled_const) {
            principled_in_tree = true;
            break;
          }
        }
        bNode *principled = principled_in_tree ? const_cast<bNode *>(principled_const) : nullptr;
        if (principled == nullptr) {
          /* A half-built checker can hide the Principled from the resolver, or point it into a
           * group whose node cannot be linked from this tree. */
          for (bNode &node : tree.nodes) {
            if (node.type_legacy == SH_NODE_BSDF_PRINCIPLED) {
              principled = &node;
              break;
            }
          }
        }
        bNodeSocket *bsdf = (principled != nullptr) ? socket_out(*principled, "BSDF") : nullptr;
        bNodeSocket *mix_principled = socket_in(*mix, "Shader");
        if (bsdf != nullptr && mix_principled != nullptr &&
            !viewer_socket_linked_to(tree, *mix_principled, *bsdf))
        {
          bke::node_remove_socket_links(tree, *mix_principled);
          bke::node_add_link(tree, *principled, *bsdf, *mix, *mix_principled);
          changed = true;
        }

        /* A Surface left free by a half-built chain is ours to restore, exactly as a bypassed
         * checker would have left it. A Surface the user routed elsewhere stays theirs. */
        bNode *output = ntreeShaderOutputNode(&tree, SHD_OUTPUT_ALL);
        bNodeSocket *surface = (output != nullptr) ? socket_in(*output, "Surface") : nullptr;
        bNodeSocket *mix_out = socket_out(*mix, "Shader");
        int surface_links_num = 0;
        bNode *surface_from = (surface != nullptr) ?
                                  viewer_socket_source(tree, *surface, surface_links_num) :
                                  nullptr;
        const bool surface_is_ours =
            surface_links_num == 0 ||
            (surface_links_num == 1 &&
             (surface_from == mix ||
              (surface_from != nullptr && BKE_paint_layers_is_alpha_checker_mix(*surface_from))));
        if (output != nullptr && surface != nullptr && mix_out != nullptr && surface_is_ours &&
            !viewer_socket_linked_to(tree, *surface, *mix_out))
        {
          bke::node_remove_socket_links(tree, *surface);
          bke::node_add_link(tree, *mix, *mix_out, *output, *surface);
          changed = true;
        }
      }
    }
    if (changed) {
      viewer_depsgraph_tag(bmain, ma);
    }
    return true;
  }

  bNodeTree &tree = *ma.nodetree;
  /* Whether this sync rewrote the graph. Nothing is tagged otherwise: this runs after every
   * regeneration, and a tag on an unchanged graph costs a full GPU material rebuild. */
  bool changed = false;
  /* Any failure leaves the material on its combined shading: a half-installed viewer must never
   * keep showing a pass whose channel moved. */
  const auto fail = [&]() -> bool {
    changed = (mix != nullptr && viewer_mix_factor_set(tree, *mix, 0.0f)) || changed;
    if (bNode *enable = viewer_node_find(ma, VIEW_PASS_CHECKER_ENABLE_PROP, SH_NODE_VALUE)) {
      changed = socket_float_set(socket_out(*enable, "Value"), 0.0f) || changed;
    }
    /* The same guard as the Combined early return: never leave the Surface on our chain when the
     * sync gives up on it. */
    if (bNode *checker = viewer_node_find(ma, VIEW_PASS_CHECKER_MIX_PROP, SH_NODE_MIX_SHADER)) {
      changed = alpha_checker_surface_bypass(ma, *checker) || changed;
    }
    if (changed) {
      viewer_depsgraph_tag(bmain, ma);
    }
    return false;
  };

  bNode *output = ntreeShaderOutputNode(&tree, SHD_OUTPUT_ALL);
  if (output == nullptr) {
    return fail();
  }
  bNodeSocket *surface = socket_in(*output, "Surface");
  if (surface == nullptr) {
    return fail();
  }

  ChannelUnavailableReason reason = ChannelUnavailableReason::None;
  const bNode *principled_const = BKE_paint_material_principled_find(ma, reason);
  if (principled_const == nullptr) {
    return fail();
  }
  /* The Mix has to reach the Principled with a link in this tree. A Principled the resolver found
   * inside a group is wired through that group and cannot be linked here directly. */
  bool principled_in_tree = false;
  for (bNode &node : tree.nodes) {
    if (&node == principled_const) {
      principled_in_tree = true;
      break;
    }
  }
  if (!principled_in_tree) {
    return fail();
  }
  bNode &principled = const_cast<bNode &>(*principled_const);
  bNodeSocket *bsdf = socket_out(principled, "BSDF");
  if (bsdf == nullptr) {
    return fail();
  }

  int surface_links_num = 0;
  bNode *surface_from = viewer_socket_source(tree, *surface, surface_links_num);
  /* The checker sits between the viewer Mix and the Surface once it is installed; that is still
   * our own display chain and must not be mistaken for a user's shader. */
  const bool surface_from_checker = surface_from != nullptr &&
                                    BKE_paint_layers_is_alpha_checker_mix(*surface_from);
  if (mix == nullptr) {
    /* Only a material whose Surface the generator routes from a Principled gets a viewer: on a
     * hand-built shader the Mix would change what the user sees without their asking. */
    if (surface_links_num != 1 || surface_from != &principled) {
      return fail();
    }
    mix = bke::node_add_static_node(nullptr, tree, SH_NODE_MIX_SHADER);
    if (mix == nullptr) {
      return fail();
    }
    changed = true;
    prop_int_set(mix->prop, VIEW_PASS_MIX_PROP, 1);
    STRNCPY_UTF8(mix->label, "Paint Pass");
    mix->location[0] = output->location[0] - 200.0f;
    mix->location[1] = output->location[1];
  }
  else if (!(surface_links_num == 1 && (surface_from == mix || surface_from_checker))) {
    /* The Mix is ours, but the user may have detached it. Reattach only where the Surface is free
     * or still fed by the Principled (or by our checker); anything else is their graph. */
    if (surface_links_num != 0 && !(surface_links_num == 1 && surface_from == &principled) &&
        !surface_from_checker)
    {
      return fail();
    }
    changed = changed || surface_links_num != 0;
    bke::node_remove_socket_links(tree, *surface);
  }

  bNodeSocket *mix_principled = static_cast<bNodeSocket *>(BLI_findlink(&mix->inputs, 1));
  bNodeSocket *mix_viewer = static_cast<bNodeSocket *>(BLI_findlink(&mix->inputs, 2));
  bNodeSocket *mix_out = socket_out(*mix, "Shader");
  if (mix_principled == nullptr || mix_viewer == nullptr || mix_out == nullptr) {
    return fail();
  }

  bNode *instance = instance_find(ma, ma.paint_layers_owner_uid);
  /* Combined needs no generated result: an empty stack has no instance at all, and the checker
   * still has to read as "nothing here" over the material's own shading. */
  if (pass != PAINT_LAYER_PASS_COMBINED &&
      (instance == nullptr || ma.paint_layers_tree == nullptr))
  {
    return fail();
  }
  /* The viewer's material input takes the Principled's own shading. The alpha checker, when it is
   * live, is installed after this Mix (see the end of the function), so one chain covers this
   * branch and every pass branch. */
  if (!viewer_socket_linked_to(tree, *mix_principled, *bsdf)) {
    bke::node_remove_socket_links(tree, *mix_principled);
    bke::node_add_link(tree, principled, *bsdf, *mix, *mix_principled);
    changed = true;
  }

  if (pass == PAINT_LAYER_PASS_COMBINED) {
    /* Combined shows the material's own shading, never a generated result: the checker is the only
     * thing ready here (the cheap no-checker case returned above). */
    bNode *display_node = mix;
    bNodeSocket *display_socket = mix_out;
    bNodeSocket *coverage = (instance != nullptr) ?
                                view_pass_coverage_find(
                                    ma, *instance, int(PAINT_MATERIAL_CHANNEL_BASE_COLOR)) :
                                nullptr;
    const float coverage_when_missing = BKE_paint_layers_any_row_enabled(ma) ? 1.0f : 0.0f;
    if (bNodeSocket *checked = view_pass_alpha_checker_sync(
            ma, instance, *mix, *mix_out, coverage, coverage_when_missing, changed))
    {
      tree.ensure_topology_cache();
      display_node = &checked->owner_node();
      display_socket = checked;
    }
    if (!viewer_socket_linked_to(tree, *surface, *display_socket)) {
      bke::node_remove_socket_links(tree, *surface);
      bke::node_add_link(tree, *display_node, *display_socket, *output, *surface);
      changed = true;
    }
    changed = viewer_mix_factor_set(tree, *mix, 0.0f) || changed;
    if (changed) {
      viewer_depsgraph_tag(bmain, ma);
    }
    return true;
  }

  bNode *emission = viewer_node_find(ma, VIEW_PASS_EMISSION_PROP, SH_NODE_EMISSION);
  if (emission == nullptr) {
    emission = bke::node_add_static_node(nullptr, tree, SH_NODE_EMISSION);
    if (emission == nullptr) {
      return fail();
    }
    changed = true;
    prop_int_set(emission->prop, VIEW_PASS_EMISSION_PROP, 1);
    STRNCPY_UTF8(emission->label, "Paint Pass Viewer");
    emission->location[0] = mix->location[0] - 200.0f;
    emission->location[1] = mix->location[1] - 160.0f;
  }
  bNodeSocket *emission_out = socket_out(*emission, "Emission");
  bNodeSocket *emission_color = socket_in(*emission, "Color");
  bNodeSocket *emission_strength = socket_in(*emission, "Strength");
  if (emission_out == nullptr || emission_color == nullptr) {
    return fail();
  }
  if (emission_strength != nullptr) {
    if (bNodeSocketValueFloat *value = static_cast<bNodeSocketValueFloat *>(
            emission_strength->default_value))
    {
      if (value->value != 1.0f) {
        value->value = 1.0f;
        changed = true;
      }
    }
  }
  if (!viewer_socket_linked_to(tree, *mix_viewer, *emission_out)) {
    bke::node_remove_socket_links(tree, *mix_viewer);
    bke::node_add_link(tree, *emission, *emission_out, *mix, *mix_viewer);
    changed = true;
  }

  bNodeSocket *result = nullptr;
  if (pass == PAINT_LAYER_MAP_MASK) {
    /* The root's mask output has to follow the active row before the material can show it. */
    if (!view_pass_mask_root_link(bmain, ma, &changed)) {
      return fail();
    }
    result = instance_output_find(*ma.paint_layers_tree, *instance, "Result Mask");
  }
  else {
    const MaterialPaintChannelInfo &info = BKE_paint_material_channel_info(
        eMaterialPaintChannel(pass));
    char result_name[64];
    SNPRINTF(result_name, "Result %s", info.ui_name);
    result = instance_output_find(*ma.paint_layers_tree, *instance, result_name);
  }
  if (result == nullptr && pass != PAINT_LAYER_MAP_MASK) {
    /* A channel of the set that no row takes part in has no generated result. It is still offered,
     * as the Image Editor offers it, and shows the channel's neutral value. */
    int links_num = 0;
    viewer_socket_source(tree, *emission_color, links_num);
    if (links_num != 0) {
      changed = true;
    }
    bke::node_remove_socket_links(tree, *emission_color);
    if (bNodeSocketValueRGBA *value = static_cast<bNodeSocketValueRGBA *>(
            emission_color->default_value))
    {
      float previous[4];
      copy_v4_v4(previous, value->value);
      view_pass_empty_color(pass, value->value);
      if (!equals_v4v4(previous, value->value)) {
        changed = true;
      }
    }
  }
  else if (result == nullptr) {
    return fail();
  }
  else if (!viewer_socket_linked_to(tree, *emission_color, *result)) {
    bke::node_remove_socket_links(tree, *emission_color);
    bke::node_add_link(tree, *instance, *result, *emission, *emission_color);
    changed = true;
  }

  /* The paint-mode alpha checker sits after the viewer Mix, so one chain covers every pass. Its
   * factor is the selected channel's coverage. */
  bNode *display_node = mix;
  bNodeSocket *display_socket = mix_out;
  if (checker_wanted) {
    /* A channel no row takes part in has no result at all: that is "nothing there" everywhere, not
     * "fully covered". Mask is never checkered, and a channel that exposes only its colour (Normal)
     * reads as covered. */
    float coverage_when_missing = 1.0f;
    bNodeSocket *coverage = nullptr;
    if (pass == PAINT_LAYER_MAP_MASK) {
      /* The active mask's own alpha, exposed beside its colour. Its absence means the mask is a
       * flat value (or a tree not rebuilt yet), which covers fully. */
      coverage = instance_output_find(*ma.paint_layers_tree, *instance, "Result Mask Coverage");
    }
    else {
      coverage = view_pass_coverage_find(ma, *instance, pass);
      coverage_when_missing = (result == nullptr) ?
                                  0.0f :
                                  (BKE_paint_layers_any_row_enabled(ma) ? 1.0f : 0.0f);
    }
    if (bNodeSocket *checked = view_pass_alpha_checker_sync(
            ma, instance, *mix, *mix_out, coverage, coverage_when_missing, changed))
    {
      tree.ensure_topology_cache();
      display_node = &checked->owner_node();
      display_socket = checked;
    }
  }
  else if (bNode *enable = viewer_node_find(ma, VIEW_PASS_CHECKER_ENABLE_PROP, SH_NODE_VALUE)) {
    changed = socket_float_set(socket_out(*enable, "Value"), 0.0f) || changed;
  }
  if (!viewer_socket_linked_to(tree, *surface, *display_socket)) {
    bke::node_remove_socket_links(tree, *surface);
    bke::node_add_link(tree, *display_node, *display_socket, *output, *surface);
    changed = true;
  }

  /* A channel pass shows the emission branch through the viewer Mix. */
  changed = viewer_mix_factor_set(tree, *mix, 1.0f) || changed;
  if (changed) {
    viewer_depsgraph_tag(bmain, ma);
  }
  return true;
}

bool BKE_paint_layers_alpha_checker_get(const Material &ma)
{
  return (ma.paint_layers_flag & MA_PAINT_LAYERS_ALPHA_CHECKER) != 0;
}

void BKE_paint_layers_alpha_checker_set(Main *bmain, Material &ma, const bool enabled)
{
  /* The checker lives on a layered material's generated graph and its viewer chain: a plain
   * material has nothing to cover, so arming it would only leave a flag behind. Disarming still
   * runs, to clear a bit an earlier state left. */
  if (enabled && !BKE_paint_layers_is_layered(ma)) {
    return;
  }
  /* Frozen shows the snapshot, not the live viewer chain: the checker is a painting aid for the
   * live stack, and arming it would cover the snapshot with a transparency pattern. */
  if (enabled && BKE_paint_layers_is_frozen(ma)) {
    return;
  }
  const bool was = (ma.paint_layers_flag & MA_PAINT_LAYERS_ALPHA_CHECKER) != 0;
  if (was == enabled) {
    /* The value node may still be stale after a copy or an undo: the sync is idempotent and keeps
     * the tree honest. */
    BKE_paint_layers_view_pass_sync(bmain, ma);
    return;
  }
  if (enabled) {
    ma.paint_layers_flag |= MA_PAINT_LAYERS_ALPHA_CHECKER;
  }
  else {
    ma.paint_layers_flag &= ~MA_PAINT_LAYERS_ALPHA_CHECKER;
  }
  BKE_paint_layers_view_pass_sync(bmain, ma);
}

void BKE_paint_layers_alpha_checker_disarm(Material &ma)
{
  if (ma.nodetree == nullptr) {
    return;
  }
  bNode *enable = viewer_node_find(ma, VIEW_PASS_CHECKER_ENABLE_PROP, SH_NODE_VALUE);
  if (enable != nullptr) {
    socket_float_set(socket_out(*enable, "Value"), 0.0f);
  }
}

void BKE_paint_layers_alpha_checker_remove(Material &ma)
{
  ma.paint_layers_flag &= ~MA_PAINT_LAYERS_ALPHA_CHECKER;
  if (ma.nodetree == nullptr) {
    return;
  }
  bNodeTree &tree = *ma.nodetree;
  /* Free the Surface first: the chain is about to go, and a Surface left pointing at it would
   * render black until something else rewired it. The caller may remove the rest of the display
   * chain afterwards, which then finds a clean, already routed Surface. */
  if (bNode *checker_mix = viewer_node_find(ma, VIEW_PASS_CHECKER_MIX_PROP, SH_NODE_MIX_SHADER)) {
    alpha_checker_surface_bypass(ma, *checker_mix);
  }
  const char *const props[] = {VIEW_PASS_CHECKER_MIX_PROP,
                               VIEW_PASS_CHECKER_TEX_PROP,
                               VIEW_PASS_CHECKER_COORD_PROP,
                               VIEW_PASS_CHECKER_EMIT_PROP,
                               VIEW_PASS_CHECKER_ENABLE_PROP,
                               VIEW_PASS_CHECKER_SEP_BASE_PROP,
                               VIEW_PASS_CHECKER_SEP_ALPHA_PROP,
                               VIEW_PASS_CHECKER_MUL_PROP,
                               VIEW_PASS_CHECKER_INV_PROP,
                               VIEW_PASS_CHECKER_GATE_PROP,
                               VIEW_PASS_CHECKER_FORCE_PROP,
                               VIEW_PASS_CHECKER_MAX_PROP};
  Vector<bNode *> checker;
  for (bNode &node : tree.nodes) {
    for (const char *prop : props) {
      if (prop_int_get(node.prop, prop, 0) != 0) {
        checker.append(&node);
        break;
      }
    }
  }
  for (bNode *node : checker) {
    bke::node_remove_node(nullptr, tree, *node, true, false);
  }
  BKE_ntree_update_tag_all(&tree);
}

/** \} */

bool BKE_paint_layers_tree_shape_moved(const Material &ma)
{
  using namespace bke::paint_layers;
  bNodeTree *tree = ma.paint_layers_tree;
  uint64_t stored_root = 0;
  if (tree == nullptr || !tree_root_hash_get(*tree, stored_root)) {
    /* No tree, or one without a stored shape: the regeneration builds or rebuilds it anyway. */
    return false;
  }
  return stored_root != paint_layers_root_topology_hash(ma, paint_layers_wired_channels(ma));
}

static void (*regenerate_pre_hook)(Main &bmain) = nullptr;

void BKE_paint_layers_regenerate_pre_hook_set(void (*hook)(Main &bmain))
{
  regenerate_pre_hook = hook;
}

bool BKE_paint_layers_regenerate(Main &bmain,
                                 Material &ma,
                                 PaintLayersRegenerateReport *r_report)
{
  PaintLayersRegenerateReport report;
  const auto report_out = [&]() {
    if (r_report != nullptr) {
      *r_report = report;
    }
  };
#if PBR_LAYERS_DIAGNOSTICS
  const double regen_start = BLI_time_now_seconds();
#endif

  /* A freeze job in flight is capturing the live tree as it stands. Rebuilding it now would make
   * the pixels describe a different stack than the one the snapshot claims, and #instance_ensure
   * would also move the instance. The job's own pre-freeze regeneration ran before the runtime lock
   * was set; every later pass waits for the commit or abort. */
  if (BKE_paint_layers_is_freezing(ma)) {
    ma.paint_layers_flag &= ~(MA_PAINT_LAYERS_REGEN | MA_PAINT_LAYERS_BLEND_SYNC);
    report_out();
    return true;
  }

  /* Frozen is a snapshot: the live tree is not evaluated, so a pass must neither rebuild it nor let
   * #instance_ensure repoint the material's instance away from the frozen tree. A valid snapshot is
   * left exactly as it is. An invalid one -- a missing frozen tree, a channel image gone, a damaged
   * file -- must not trap the user: it is dropped first and the normal rebuild below takes over. */
  if (BKE_paint_layers_is_frozen(ma)) {
    if (BKE_paint_layers_frozen_validate(ma)) {
      /* The snapshot is what renders; a pending rebuild tag is spurious while Frozen (edits are
       * refused before they tag) and would otherwise keep asking on every update, especially while
       * the live tree is missing or stale. */
      ma.paint_layers_flag &= ~(MA_PAINT_LAYERS_REGEN | MA_PAINT_LAYERS_BLEND_SYNC);
      report_out();
      return true;
    }
    BKE_paint_layers_unfreeze(bmain, ma, nullptr);
  }

  /* A regeneration can move nodes in place (a map, a ramp, a blend mode) without moving the root's
   * topology hash, so a build kept for "values only" could not tell. Whatever ran this, the update
   * that follows rebuilds. */
  const bool ramp_only = (ma.paint_layers_flag & MA_PAINT_LAYERS_RAMP_ONLY) != 0;
  ma.paint_layers_flag &= ~(MA_PAINT_LAYERS_VALUES_ONLY | MA_PAINT_LAYERS_RAMP_ONLY);

  if (!BKE_paint_layers_is_layered(ma) || ma.nodetree == nullptr) {
    report_out();
    return false;
  }
  /* A linked or override material is not editable here: its trees are owned by another file. */
  if (!ID_IS_EDITABLE(&ma.id) || ID_IS_OVERRIDE_LIBRARY(&ma.id)) {
    report_out();
    return false;
  }
  /* A Text Decal's raster is a parallel CPU bake: the scene update refreshes it after the
   * depsgraph has evaluated the Text object, and the add path fills the first map directly. The
   * tree build below only needs the maps that exist; a map made later tags a rebuild itself. */
  if (BLI_uuid_is_nil(ma.paint_layers_owner_uid)) {
    ma.paint_layers_owner_uid = BLI_uuid_generate_random();
  }
  /* The rebuild rewrites the tree a running shader preview shares; only the main thread may stop
   * those jobs, and a worker never regenerates. */
  if (regenerate_pre_hook != nullptr && BLI_thread_is_main()) {
    regenerate_pre_hook(bmain);
  }

  bool created_tree = false;
  bNodeTree *tree = root_tree_ensure(bmain, ma, report, created_tree);
  if (tree == nullptr) {
    report_out();
    return false;
  }

  /* Structural edits outside the blend setters (a folder gaining a mask, a row removed) can make a
   * tier channel stop building a blend node. Prune before the hash and the build so such a record
   * cannot pull the channel back into the dynamic tier later. */
  paint_layers_blend_tier_prune(ma);

  PaintLayersBuildContext ctx;
  /* A kept reader group that no longer matches the row is rebuilt inside this pass. */
  ctx.bmain = &bmain;
  Vector<int> wired_channels = paint_layers_wired_channels(ma);
  /* The Normal chain needs the shared combine group; create it only when a Normal row exists,
   * whatever folder it sits in. */
  bool normal_row_exists = false;
  BKE_paint_layers_foreach(
      ma, [&](const MaterialPaintLayer &layer, const MaterialPaintLayer * /*parent*/) -> bool {
        normal_row_exists = leaf_participates(ma, layer, PAINT_MATERIAL_CHANNEL_NORMAL);
        return !normal_row_exists;
      });
  if (normal_row_exists) {
    ctx.normal_combine_group = BKE_paint_material_normal_combine_group_ensure(bmain);
  }
  /* Same pattern for the runtime blend group: only a tier channel instantiates it, so the group is
   * only created when at least one row or correction is being scrubbed. */
  if (paint_layers_blend_any_dynamic(ma)) {
    ctx.blend_group = BKE_paint_material_blend_group_ensure(bmain);
  }
  /* The Gradient rows share one factor group, so the Hermite midpoint and the repeat folding exist
   * once in the Shader Editor rather than once per channel. */
  if (BKE_paint_layers_gradient_any(ma)) {
    ctx.gradient_group = BKE_paint_material_gradient_group_ensure(bmain);
  }
  /* The compound patterns are one graph per kind and dimension, made the first time a row of that
   * kind asks for it: a stack with no scratches never pays for the scratches group. The registry
   * entry names the kind's own factory, so a compound added there needs no branch here. */
  /* A #FunctionRef does not own its callable: the lambda is named so it outlives the context. */
  const auto generator_group_get = [&bmain](const int kind, const bool is_2d) -> bNodeTree * {
    const PaintLayerGeneratorInfo *info = BKE_paint_layers_generator_find(int16_t(kind));
    if (info != nullptr && info->node_group_ensure != nullptr) {
      return info->node_group_ensure(bmain, is_2d);
    }
    return nullptr;
  };
  ctx.generator_group_get = generator_group_get;

  /* A value edit changes no structure, so the root's stored hash still matches its description:
   * every group is kept and only the values are written. Nothing is rebuilt, and the groups' nodes
   * (and anything a user put in them) survive. A missing or mismatched stored hash -- a file written
   * before this feature, or a structural edit -- falls through to a full rebuild. The flag only
   * says that a pass is due, not that the shape moved: a stroke into a baked row re-renders its
   * maps and marks it too, and rebuilding the whole tree for that is what the hash exists to avoid.
   * A dangling id left by an undo decode is not invisible to it either, since
   * #BKE_paint_layers_undo_validate drops the stored hash of such a tree. */
  /* The curvature ladder a generator reads is built before the topology hash, so its presence is
   * part of the material's shape from the first pass instead of arriving one update late. A
   * material without a curvature atlas pays nothing: the ensure walks the slots and skips them. */
  BKE_mesh_maps_curvature_levels_ensure_material(bmain, ma);
  const uint64_t root_hash = paint_layers_root_topology_hash(ma, wired_channels);
  uint64_t stored_root = 0;
  /* The kept root also has to still be instantiated in the material: a user can delete the group
   * node, and a full regeneration is what puts it back (#instance_ensure). */
  const bNode *kept_instance = instance_find(ma, ma.paint_layers_owner_uid);
  /* Likewise the stack's Bump and Normal Map: the wiring that adopts a hand-tuned node, or puts back
   * a deleted one, only runs in a full pass, and the hash cannot see an edit made to the material's
   * own tree. A source-graph material may deliberately leave them out (the author's chain stands). */
  const bool response_nodes_stand = [&]() {
    if ((ma.paint_layers_flag & MA_PAINT_LAYERS_SOURCE_GRAPH) != 0) {
      return true;
    }
    ChannelUnavailableReason reason = ChannelUnavailableReason::None;
    if (BKE_paint_material_principled_find(ma, reason) == nullptr) {
      return true;
    }
    return (!wired_channels.contains(PAINT_MATERIAL_CHANNEL_HEIGHT) ||
            response_node_find(ma, RESPONSE_NODE_BUMP) != nullptr) &&
           (!wired_channels.contains(PAINT_MATERIAL_CHANNEL_NORMAL) ||
            response_node_find(ma, RESPONSE_NODE_NORMAL_MAP) != nullptr);
  }();
  const bool keep_root = !created_tree && tree_root_hash_get(*tree, stored_root) &&
                         stored_root == root_hash && kept_instance != nullptr &&
                         kept_instance->id == &tree->id && response_nodes_stand;

  bool relations_changed = report.replaced_foreign_tree;
  /* A failed sync means a value input has no socket on its instance (a hand-edited tree), a keyed
   * map, ramp or blend node no longer matches the description, or a curves node is out of step with
   * its row: the kept root cannot be trusted, so the full rebuild below takes over. Nodes are synced
   * before values, so a tree update cannot reset a value written in the same pass. */
  const bool maps_sync_ok = keep_root && paint_layers_maps_sync(ma, bmain);
  const bool ramps_sync_ok = maps_sync_ok && paint_layers_gradient_ramp_sync(ma, bmain);
  const bool blend_sync_ok = ramps_sync_ok && paint_layers_blend_sync(ma, bmain);
  const bool curves_sync_ok = blend_sync_ok && paint_layers_curves_sync(ma, bmain);
  const bool values_sync_ok = curves_sync_ok && BKE_paint_layers_values_sync(ma);
  const bool kept = values_sync_ok;
  PBR_LAYERS_LOG(
      "[PBR-Layers regen] material=\"%s\" created_tree=%d root_hash=%llu stored_root=%llu "
      "instance_ok=%d keep_root=%d maps_sync=%d ramps_sync=%d blend_sync=%d curves_sync=%d "
      "values_sync=%d => %s\n",
      ma.id.name + 2,
      int(created_tree),
      (unsigned long long)root_hash,
      (unsigned long long)stored_root,
      int(kept_instance != nullptr && kept_instance->id == &tree->id),
      int(keep_root),
      int(maps_sync_ok),
      int(ramps_sync_ok),
      int(blend_sync_ok),
      int(curves_sync_ok),
      int(values_sync_ok),
      kept ? "KEPT (in-place)" : "FULL REBUILD");
  if (kept) {
    source_groups_refresh(bmain, ma);
    layer_groups_rename(bmain, ma);
    prune_guard_apply(ma, false);
    regenerate_tags(bmain, ma, *tree, false);
    /* The ramp sync only wrote stops into nodes of the same shader shape, and nothing else asked
     * for this pass, so the build can keep its code and refresh the ramp's uniforms or band row. */
    if (ramp_only && (ma.paint_layers_flag & MA_PAINT_LAYERS_BLEND_SYNC) == 0) {
      ma.paint_layers_flag |= MA_PAINT_LAYERS_VALUES_ONLY;
    }
  }
  else {
    /* The factory outlives the build, which only holds a non-owning reference to it. */
    LayerTreeFactory factory(bmain, ma, *tree, wired_channels);
    const auto layer_tree_get = [&](const MaterialPaintLayer &layer) -> bNodeTree * {
      return factory.layer_tree_get(layer);
    };
    /* Named like #layer_tree_get: a #FunctionRef keeps a pointer to its callable, so a lambda
     * assigned straight to it would be gone by the time the build calls it. */
    const auto layer_unchanged = [&](const MaterialPaintLayer &layer) -> bool {
      return factory.is_unchanged(layer);
    };
    const auto layer_invalidate = [&](const MaterialPaintLayer &layer) {
      factory.invalidate_layer(layer);
    };
    const auto source_group_get = [&](const MaterialPaintLayer &layer) -> bNodeTree * {
      return factory.source_group_get(layer);
    };
    ctx.layer_tree_get = layer_tree_get;
    ctx.layer_unchanged = layer_unchanged;
    ctx.layer_invalidate = layer_invalidate;
    ctx.source_group_get = source_group_get;

    /* The interface the instance reads is about to be re-created with fresh socket identifiers,
     * which takes the links the author's graph feeds into it along with the old sockets: keep them
     * and re-aim at the rebuilt interface below, or a structural edit would silently drop the
     * graph's contribution to every channel. */
    const Vector<PaintLayersSourceLink> source_links = source_links_capture(ma);
    response_nodes_adopt(ma);
    tree_clear(bmain, *tree);
    /* The root's own hash goes the same way: a pass that fails before the instance is wired must
     * not leave a hash that makes the next one keep a half-built root. */
    tree_hash_clear(*tree);
    paint_layers_kept_group_rebuild_count_reset();
    BKE_paint_layers_tree_build(ma, *tree, ctx);

    /* Innermost first: a source group sits in a layer group, which sits in the root. Only the
     * groups this pass built changed; a kept group whose nodes had to be repaired is the one
     * exception the builder counts, and it falls back to updating every group. */
    Vector<bNodeTree *> generated;
    if (paint_layers_kept_group_rebuild_count() == 0) {
      generated = factory.built_trees();
    }
    else {
      generated = factory.sources_used();
      generated.extend(factory.used());
    }
    generated_trees_update(bmain, generated, *tree);
    factory.prune_unused();
    /* The groups are built and instantiated: record how many keyed blend nodes each holds, so a
     * later blend edit can tell a whole tree from a hand-edited one. The curves nodes get their
     * count the same way, so a curves edit can trust the group it syncs. */
    paint_layers_blend_nodes_commit(ma);
    paint_layers_curves_nodes_commit(ma);

    bNode *instance = instance_ensure(ma, *tree);
    if (instance == nullptr) {
      /* The pass failed before it could rebuild the tree: free any level whose last user already
       * went, and leave the rest to the next pass. */
      BKE_mesh_maps_curvature_levels_purge(bmain);
      report_out();
      return false;
    }
    BKE_ntree_update_after_single_tree_change(bmain, *ma.nodetree);
    /* The root was rebuilt with a new interface: the instance has to follow it before its outputs
     * are looked up for the routing below. */
    nodes::update_node_declaration_and_sockets(*ma.nodetree, *instance);
    /* The graph's links come back before the wiring reads the Principled: a restored link is the
     * stack's bottom, and the wiring adopts only a feed that still sits on the Principled. */
    source_links_restore(ma, *instance, source_links);

    principled_ensure(ma, report);
    wire_instance_to_material(ma, *tree, *instance, report);

    BKE_ntree_update_after_single_tree_change(bmain, *ma.nodetree);

    /* A group that was kept unchanged had its value inputs written by an earlier pass; this makes
     * the instances the root just re-created carry the description's current values. */
    BKE_paint_layers_values_sync(ma);
    /* Likewise for a kept group's ramp: a stop edit is data, not part of the group's topology hash,
     * so a pass that rebuilt only the shape would leave the old stops in the kept valtorgb node. A
     * rebuilt node already matches, so this writes only what a kept one missed. */
    paint_layers_gradient_ramp_sync(ma, bmain);

    /* Everything was built and wired: only now do the stored hashes say "this is what exists". */
    factory.topology_hashes_commit();
    tree_root_hash_set(*tree, root_hash);
    /* A layer group kept unchanged still holds the source group of the old content. */
    source_groups_refresh(bmain, ma);

    /* Rebuilt groups have new Mix nodes; the sweep also covers kept ones, for a file written
     * before the flag existed. */
    prune_guard_apply(ma, true);

    relations_changed = factory.groups_created() || factory.groups_deleted() || created_tree ||
                        report.replaced_foreign_tree;
    PBR_LAYERS_LOG("[PBR-Layers regen] rebuild done material=\"%s\" groups_created=%d groups_deleted=%d\n",
           ma.id.name + 2,
           int(factory.groups_created()),
           int(factory.groups_deleted()));
    regenerate_tags(bmain, ma, *tree, relations_changed);
  }

  /* The tier itself lives only in memory, so a file written while scrubbing can hold dynamic group
   * instances no loader could interpret. This bit is the persisted dirty marker: a loader that sees
   * it asks for a static rebuild. Written on both paths, since a kept tree can already carry dynamic
   * instances from an earlier pass in this session. */
  prop_int_set(tree->id.properties,
               TREE_ROOT_BLEND_DYNAMIC_PROP,
               paint_layers_blend_any_dynamic(ma) ? 1 : 0);

  ma.paint_layers_flag &= ~(MA_PAINT_LAYERS_REGEN | MA_PAINT_LAYERS_BLEND_SYNC);

  /* A rebuild re-creates the instance's sockets, so the viewport pass viewer has to find the
   * channel result again. Idempotent and cheap when the combined shading is shown. */
  BKE_paint_layers_view_pass_sync(&bmain, ma);

  /* The tree above now drops every Image Texture node the previous pass built, so a curvature
   * ladder released before this rebuild has lost its last user and can leave the database. */
  BKE_mesh_maps_curvature_levels_purge(bmain);

#if PBR_LAYERS_DIAGNOSTICS
  PBR_LAYERS_LOG("[PBR-Layers regen] time material=\"%s\" kept=%d total=%.2f ms\n",
                 ma.id.name + 2,
                 int(kept),
                 (BLI_time_now_seconds() - regen_start) * 1000.0);
#endif

  report.relations_changed = relations_changed;
  report_out();
  return true;
}

void BKE_paint_layers_regenerate_tagged(Main &bmain)
{
  /* Regeneration creates IDs and writes node trees, so it may only run on the main thread.
   * #BKE_scene_graph_update_tagged and #BKE_scene_graph_update_for_newframe_ex are also reached from
   * render and preview worker threads, so the guard belongs here rather than at each call site. */
  if (!BLI_thread_is_main()) {
    return;
  }
  /* Only a material that owns its description and its tree may be regenerated. A localized or
   * evaluated copy shares the pointer with the original (see #BKE_paint_layers_generate_copy_data),
   * and rebuilding it from a copy would rewrite the original's tree. */
  const int no_regen_tags = ID_TAG_LOCALIZED | ID_TAG_COPIED_ON_EVAL | ID_TAG_NO_MAIN;
  for (Material &ma : bmain.materials) {
    if ((ma.id.tag & no_regen_tags) != 0 || !BKE_paint_layers_is_layered(ma) ||
        !ID_IS_EDITABLE(&ma.id) || ID_IS_OVERRIDE_LIBRARY(&ma.id))
    {
      continue;
    }
    /* A load, an undo or a structural edit can leave a row's stored content rectangle or its
     * multi-region layout describing maps that no longer have its size. Re-validate both here, on
     * the main thread and before the trees below are brought current, so the rebuild that a dropped
     * layout tags sees the cleared payload. The region sync runs first: it reads the whole layout
     * (an ATLAS included) and also clears a legacy stage-A crop, so the stage-A sync that follows
     * has nothing left to erase. Only a validation event may pay for the size queries, which acquire
     * every channel map: those are a rebuild already scheduled (an edit, a load's missing tree) or a
     * blend sync. A plain redraw -- pan/zoom of the Image Editor included -- leaves the flags clear
     * and must not touch the image buffers of every cropped row. */
    const bool validate_content_rect =
        (ma.paint_layers_flag & (MA_PAINT_LAYERS_REGEN | MA_PAINT_LAYERS_BLEND_SYNC)) != 0 ||
        ma.paint_layers_tree == nullptr;
    if (validate_content_rect) {
      BKE_paint_layers_content_regions_sync(ma);
      /* The regions sync above already judged every SINGLE/ATLAS layout: this one only has the
       * FULL (stage-A) payloads left, so it does not acquire the cropped rows' maps twice. */
      BKE_paint_layers_content_rect_sync(ma, /*content_regions_prevalidated=*/true);
    }
    /* Drain the bake subscriptions: a pixel edit to a source map shows up here and marks the
     * material for the planner, the same point the tree is brought current. Then the planner
     * re-bakes the light rows whose stored hash no longer matches, on the main thread; a heavy row
     * is left to the editor's worker job. A bake that was written, or a row that stopped being
     * substituted, tags the rebuild below. */
    BKE_paint_layers_bake_notice_changes(ma);
    /* A source edit that changed what a Material row's group is made of (a value that became a
     * texture) marks the rebuild too; one that only moved a value is the evaluation's sync. */
    BKE_paint_layers_material_sources_notice(ma);
    /* The planner has nothing to do while no row is due: its own "stale" signal is only raised by
     * a pixel change, a bake request or an edit that can block or release a bake. Skipping it here
     * keeps the per-update cost off materials nobody painted on. */
    if ((ma.paint_layers_flag &
         (MA_PAINT_LAYERS_BAKE_STALE | MA_PAINT_LAYERS_REGEN | MA_PAINT_LAYERS_BLEND_SYNC)) != 0)
    {
      BKE_paint_layers_bake_plan_run(bmain, ma);
    }
    const bool needs_regen =
        (ma.paint_layers_flag & (MA_PAINT_LAYERS_REGEN | MA_PAINT_LAYERS_BLEND_SYNC)) != 0 ||
        ma.paint_layers_tree == nullptr;
    if (needs_regen) {
      PBR_LAYERS_LOG(
          "[PBR-Layers regen] tagged material=\"%s\" flag_regen=%d flag_blend_sync=%d "
          "bake_stale=%d no_tree=%d\n",
          ma.id.name + 2,
          int((ma.paint_layers_flag & MA_PAINT_LAYERS_REGEN) != 0),
          int((ma.paint_layers_flag & MA_PAINT_LAYERS_BLEND_SYNC) != 0),
          int((ma.paint_layers_flag & MA_PAINT_LAYERS_BAKE_STALE) != 0),
          int(ma.paint_layers_tree == nullptr));
      BKE_paint_layers_regenerate(bmain, ma);
    }
    else {
      /* A source edit that moved no structure: the groups copying its graph follow it in place. */
      source_groups_refresh(bmain, ma);
    }
  }
}

/**
 * Whether a copy of a material becomes a second *owner* of the generated tree. A copy that lives
 * outside Main, takes no user references, or is the depsgraph's evaluated copy is only a view of
 * its source: it keeps the owner uid and shares the tree pointer, and the generic copy pass does
 * the user counting. Everything else is a real copy and gets a tree and a uid of its own.
 */
static bool copy_owns_generated_tree(const Main *bmain, const int copy_flag)
{
  constexpr int view_flags = LIB_ID_CREATE_NO_MAIN | LIB_ID_CREATE_NO_USER_REFCOUNT |
                             LIB_ID_COPY_SET_COPIED_ON_WRITE;
  return bmain != nullptr && (copy_flag & view_flags) == 0;
}

/**
 * Give \a rows (and everything they hold) their own copy of every editable map, so painting on a
 * duplicated material never reaches the original. \a clones keeps one copy per source image: two
 * rows that shared a map still share it, inside the duplicate.
 */
static void maps_copy(Main &bmain, ListBaseT<MaterialPaintLayer> &rows, Map<Image *, Image *> &clones)
{
  for (MaterialPaintLayer &row : rows) {
    /* A baked row of the copy starts with no cache of its own: sharing the original's maps would
     * let a re-bake of the copy change what the original shows. The planner bakes it again. */
    if (row.bake != nullptr) {
      for (Image *&baked : row.bake->images) {
        baked = nullptr;
      }
      row.bake->coverage = nullptr;
      paint_layers_bake_tiles_clear(*row.bake);
      row.bake->hash[0] = 0;
      row.bake->hash[1] = 0;
    }
    paint_layer_dependencies(row, [&](PaintLayerDependency &dep) {
      if (dep.kind != PaintLayerDependencyKind::ImageMap || *dep.slot == nullptr ||
          !ID_IS_EDITABLE(*dep.slot))
      {
        return;
      }
      Image *&image = reinterpret_cast<Image *&>(*dep.slot);
      Image *clone = clones.lookup_default(image, nullptr);
      if (clone == nullptr) {
        clone = id_cast<Image *>(BKE_id_copy(&bmain, &image->id));
        if (clone == nullptr) {
          return;
        }
        /* Like the tree copy below: #BKE_id_copy hands back a reference of its own, and the generic
         * copy pass adds the single reference the channel owns. */
        id_us_min(&clone->id);
        clones.add(image, clone);
      }
      image = clone;
    });
    maps_copy(bmain, row.mask_stack, clones);
    maps_copy(bmain, row.effects, clones);
    maps_copy(bmain, row.children, clones);
  }
}

void BKE_paint_layers_generate_copy_data(Main *bmain,
                                         Material &ma_dst,
                                         const Material &ma_src,
                                         const int copy_flag)
{
  if (!copy_owns_generated_tree(bmain, copy_flag)) {
    /* The owner uid was copied with the struct. */
    ma_dst.paint_layers_tree = ma_src.paint_layers_tree;
    return;
  }

  /* A copy has no debounce timer and no job of its own: a mark copied with the struct would stay.
   */
  ma_dst.paint_layers_flag &= ~MA_PAINT_LAYERS_BAKE_SCHEDULED;

  /* The uid keys the generated tree, so sharing it would make two materials' generated groups
   * indistinguishable. */
  if (!BLI_uuid_is_nil(ma_src.paint_layers_owner_uid)) {
    ma_dst.paint_layers_owner_uid = BLI_uuid_generate_random();
  }

  /* The maps are pixels the material paints into, so a duplicate that kept the source's images
   * would change the original on its first stroke. The copied generated groups still name the
   * source's images; the regeneration this tags rewires them to the copies. */
  if (bmain != nullptr && ma_dst.paint_layers.first != nullptr) {
    Map<Image *, Image *> clones;
    maps_copy(*bmain, ma_dst.paint_layers, clones);
    ma_dst.paint_layers_flag |= MA_PAINT_LAYERS_REGEN;
  }

  if (ma_src.paint_layers_tree == nullptr) {
    ma_dst.paint_layers_tree = nullptr;
    return;
  }

  bNodeTree *tree_copy = id_cast<bNodeTree *>(BKE_id_copy(bmain, &ma_src.paint_layers_tree->id));
  if (tree_copy == nullptr) {
    ma_dst.paint_layers_tree = nullptr;
    return;
  }
  /* #BKE_id_copy hands back a reference of its own; the generic copy pass below adds the single
   * reference the material owns, so drop the returned one to end at exactly that. */
  id_us_min(&tree_copy->id);
  ma_dst.paint_layers_tree = tree_copy;
  tree_owner_uid_set(*tree_copy, ma_dst.paint_layers_owner_uid);
  /* Descend into the layer groups while the source owner still names them; a copy shares no tree
   * with the original, and the layer markers stay the same. */
  layer_trees_copy(
      bmain, *tree_copy, ma_src.paint_layers_owner_uid, ma_dst.paint_layers_owner_uid);

  /* The copy's embedded tree carries an instance node still pointing at the source tree; re-point
   * it before the generic copy pass walks the destination, so the copy owns only its own tree. */
  if (ma_dst.nodetree != nullptr) {
    for (bNode &node : ma_dst.nodetree->nodes) {
      bUUID node_uid = BLI_uuid_nil();
      if (!uid_prop_get(node.prop, INSTANCE_OWNER_PROP, node_uid) ||
          !BLI_uuid_equal(node_uid, ma_src.paint_layers_owner_uid))
      {
        continue;
      }
      if (node.id != nullptr) {
        id_us_min(node.id);
      }
      node.id = &tree_copy->id;
      id_us_plus(&tree_copy->id);
      instance_uid_set(node, ma_dst.paint_layers_owner_uid);
    }
  }
}

static void layer_trees_reassign_owner(bNodeTree &tree,
                                       const bUUID &old_owner,
                                       const bUUID &new_owner)
{
  for (bNode &node : tree.nodes) {
    if (!node.is_group() || node.id == nullptr || GS(node.id->name) != ID_NT) {
      continue;
    }
    bNodeTree *group = id_cast<bNodeTree *>(node.id);
    if (group == nullptr || !BLI_uuid_equal(tree_owner_uid_get(*group), old_owner)) {
      continue;
    }
    tree_owner_uid_set(*group, new_owner);
    layer_trees_reassign_owner(*group, old_owner, new_owner);
  }
}

void BKE_paint_layers_owner_uid_changed(Main & /*bmain*/, Material &ma, const bUUID &old_uid)
{
  if (ma.paint_layers_tree != nullptr &&
      BLI_uuid_equal(tree_owner_uid_get(*ma.paint_layers_tree), old_uid))
  {
    tree_owner_uid_set(*ma.paint_layers_tree, ma.paint_layers_owner_uid);
    layer_trees_reassign_owner(*ma.paint_layers_tree, old_uid, ma.paint_layers_owner_uid);
  }
  if (ma.nodetree != nullptr) {
    for (bNode &node : ma.nodetree->nodes) {
      bUUID node_uid = BLI_uuid_nil();
      if (uid_prop_get(node.prop, INSTANCE_OWNER_PROP, node_uid) &&
          BLI_uuid_equal(node_uid, old_uid))
      {
        instance_uid_set(node, ma.paint_layers_owner_uid);
      }
    }
  }
  BKE_paint_layers_tag_edited(ma);
  DEG_id_tag_update(&ma.id, ID_RECALC_SHADING);
}

/* -------------------------------------------------------------------- */
/** \name Undo
 * \{ */

/**
 * The editable layered materials of \a bmain that own a generated tree (have an owner uid). A
 * linked or override material is skipped: undo must never rewrite the trees of another file.
 */
static Vector<Material *> layered_materials_with_owner(Main &bmain)
{
  Vector<Material *> materials;
  for (Material &ma : bmain.materials) {
    if (BKE_paint_layers_is_layered(ma) && !BLI_uuid_is_nil(ma.paint_layers_owner_uid) &&
        ID_IS_EDITABLE(&ma.id) && !ID_IS_OVERRIDE_LIBRARY(&ma.id))
    {
      materials.append(&ma);
    }
  }
  return materials;
}

/**
 * The generated trees each of \a materials owns, found in one pass over \a bmain's trees rather
 * than one pass per material: every undo step goes through here for each layered material.
 */
static Vector<Vector<bNodeTree *>> owned_trees_by_material(Main &bmain,
                                                           const Span<Material *> materials)
{
  Vector<Vector<bNodeTree *>> owned(materials.size());
  for (bNodeTree &tree : bmain.nodetrees) {
    const bUUID owner = tree_owner_uid_get(tree);
    if (BLI_uuid_is_nil(owner)) {
      continue;
    }
    for (const int i : materials.index_range()) {
      if (BLI_uuid_equal(owner, materials[i]->paint_layers_owner_uid)) {
        owned[i].append(&tree);
        break;
      }
    }
  }
  return owned;
}

void BKE_paint_layers_undo_prepare(Main &bmain)
{
  const Vector<Material *> materials = layered_materials_with_owner(bmain);
  if (materials.is_empty()) {
    return;
  }
  const Vector<Vector<bNodeTree *>> owned_by_material = owned_trees_by_material(bmain, materials);

  for (const int i : materials.index_range()) {
    Material &ma = *materials[i];
    /* Not gated on the undo tags: the decode itself walks every ID pointer of the data-blocks it
     * keeps (the user-count recompute) before any hook can run after it, and the tags do not say
     * which maps and groups the target state lacks. The generated data is derived, so it is always
     * dropped and rebuilt by the next regeneration. */
    const Vector<bNodeTree *> &owned = owned_by_material[i];
    /* Compared by address: `node.id` is any ID type, so it is never cast to a tree here. */
    Set<const ID *> owned_ids;
    for (const bNodeTree *tree : owned) {
      owned_ids.add(&tree->id);
    }

    /* The material's own tree holds the instances of the generated groups. */
    if (ma.nodetree != nullptr) {
      for (bNode &node : ma.nodetree->nodes) {
        if (node.id != nullptr && owned_ids.contains(node.id)) {
          node.id = nullptr;
        }
      }
    }

    for (bNodeTree *tree : owned) {
      /* Pointers are valid here: the previous decode's #BKE_paint_layers_undo_validate cleared the
       * dangling ones, so reading the type is safe. Only maps and groups are generated data. */
      for (bNode &node : tree->nodes) {
        if (node.id != nullptr && ELEM(GS(node.id->name), ID_IM, ID_NT)) {
          node.id = nullptr;
        }
        for (bNodeSocket &sock : node.inputs) {
          if (sock.type == SOCK_IMAGE) {
            sock.default_value_typed<bNodeSocketValueImage>()->value = nullptr;
          }
        }
        for (bNodeSocket &sock : node.outputs) {
          if (sock.type == SOCK_IMAGE) {
            sock.default_value_typed<bNodeSocketValueImage>()->value = nullptr;
          }
        }
      }
      /* The maps and groups are gone, so a stored hash no longer describes what the tree holds. A
       * tree the decode keeps as it is would otherwise be taken for unchanged (a kept root, a reused
       * group) and never get them back; a re-read tree carries its own hash from the snapshot. */
      tree_hash_clear(*tree);
      /* The evaluated copy still names the old data-blocks until it is copied again. */
      DEG_id_tag_update(&tree->id, ID_RECALC_SYNC_TO_EVAL);
    }
    ma.paint_layers_flag |= MA_PAINT_LAYERS_REGEN;
    DEG_id_tag_update(&ma.id, ID_RECALC_SHADING | ID_RECALC_SYNC_TO_EVAL);
  }
}

/** Null an ID pointer that is not in \a live. \return True when it was dangling. */
template<typename T> static bool undo_dangling_id_clear(T *&id, const Set<const ID *> &live)
{
  if (id == nullptr || live.contains(reinterpret_cast<const ID *>(id))) {
    return false;
  }
  id = nullptr;
  return true;
}

/** Null the ID pointers of \a tree that the decode freed. \return True when any was dangling. */
static bool undo_tree_dangling_clear(bNodeTree &tree, const Set<const ID *> &live)
{
  bool cleared = false;
  const auto clear_socket = [&](bNodeSocket &sock) {
    switch (sock.type) {
      case SOCK_OBJECT:
        cleared |= undo_dangling_id_clear(
            sock.default_value_typed<bNodeSocketValueObject>()->value, live);
        break;
      case SOCK_IMAGE:
        cleared |= undo_dangling_id_clear(
            sock.default_value_typed<bNodeSocketValueImage>()->value, live);
        break;
      case SOCK_COLLECTION:
        cleared |= undo_dangling_id_clear(
            sock.default_value_typed<bNodeSocketValueCollection>()->value, live);
        break;
      case SOCK_TEXTURE:
        cleared |= undo_dangling_id_clear(
            sock.default_value_typed<bNodeSocketValueTexture>()->value, live);
        break;
      case SOCK_MATERIAL:
        cleared |= undo_dangling_id_clear(
            sock.default_value_typed<bNodeSocketValueMaterial>()->value, live);
        break;
      default:
        break;
    }
  };
  for (bNode &node : tree.nodes) {
    cleared |= undo_dangling_id_clear(node.id, live);
    for (bNodeSocket &sock : node.inputs) {
      clear_socket(sock);
    }
    for (bNodeSocket &sock : node.outputs) {
      clear_socket(sock);
    }
  }
  return cleared;
}

/**
 * Whether the generated trees of \a ma came back from the decode intact and still describe the
 * restored description. Only then may an undo skip the regeneration: the per-tree hashes are
 * dropped by #BKE_paint_layers_undo_prepare on a tree the decode keeps as it was, so a tree that
 * still carries matching hashes is one the decode re-read whole.
 */
static bool undo_tree_is_current(Material &ma, const bool dangling)
{
  if (dangling || ma.paint_layers_tree == nullptr || ma.nodetree == nullptr) {
    return false;
  }
  const bNode *instance = instance_find(ma, ma.paint_layers_owner_uid);
  if (instance == nullptr || instance->id != &ma.paint_layers_tree->id) {
    return false;
  }
  /* A tree saved in the middle of a blend scrub holds runtime group instances: it has to be
   * rebuilt into static Mix nodes, as the loader does. */
  if (prop_int_get(ma.paint_layers_tree->id.properties, TREE_ROOT_BLEND_DYNAMIC_PROP, 0) != 0) {
    return false;
  }
  const Vector<int> wired = paint_layers_wired_channels(ma);
  uint64_t stored_root = 0;
  if (!tree_root_hash_get(*ma.paint_layers_tree, stored_root) ||
      stored_root != paint_layers_root_topology_hash(ma, wired))
  {
    return false;
  }
  const PaintLayerFormMap forms = paint_layers_form_map(ma);
  for (bNode &node : ma.paint_layers_tree->nodes) {
    if (!node.is_group() || node.id == nullptr || GS(node.id->name) != ID_NT) {
      continue;
    }
    bNodeTree *group = id_cast<bNodeTree *>(node.id);
    if (group == nullptr) {
      continue;
    }
    bUUID marker = BLI_uuid_nil();
    if (!layer_tree_marker_get(*group, marker)) {
      continue;
    }
    const MaterialPaintLayer *layer = BKE_paint_layers_find(ma, marker);
    if (layer == nullptr) {
      return false;
    }
    uint64_t stored = 0;
    if (!tree_topology_hash_get(*group, stored) ||
        stored != paint_layers_layer_topology_hash(ma, *layer, wired, forms))
    {
      return false;
    }
  }
  /* Read-only on purpose: this runs inside the undo decode. The description and the snapshot the
   * trees came from are the same state, so there is nothing to sync; the evaluation's
   * #BKE_paint_layers_values_sync brings any animated value current. */
  return true;
}

void BKE_paint_layers_undo_validate(Main &bmain)
{
  /* Most files have no layered material: skip building the set of every ID of Main for them. */
  const Vector<Material *> materials = layered_materials_with_owner(bmain);
  if (materials.is_empty()) {
    return;
  }
  const Vector<Vector<bNodeTree *>> owned_by_material = owned_trees_by_material(bmain, materials);

  /* Compared by address only, a freed data-block is never dereferenced. A pointer that is in the
   * set is left alone, so this cannot damage a tree the decode re-read or kept intact. */
  Set<const ID *> live;
  ID *id_iter;
  FOREACH_MAIN_ID_BEGIN (&bmain, id_iter) {
    live.add(id_iter);
  }
  FOREACH_MAIN_ID_END;

  for (const int i : materials.index_range()) {
    Material &ma = *materials[i];
    bool dangling = undo_dangling_id_clear(ma.paint_layers_tree, live);
    bool bake_invalidated = false;

    /* A bake cache whose maps the decode freed is not a cache any more: clearing the hash makes the
     * planner render the row again. A Material row whose source the decode freed reads nothing. */
    const auto clear_bake = [&](MaterialPaintLayer &layer) {
      dangling |= undo_dangling_id_clear(layer.material, live);
      if (layer.bake == nullptr) {
        return;
      }
      bool row_dangling = undo_dangling_id_clear(layer.bake->coverage, live);
      for (Image *&image : layer.bake->images) {
        row_dangling |= undo_dangling_id_clear(image, live);
      }
      dangling |= row_dangling;
      if (row_dangling) {
        paint_layers_bake_tiles_clear(*layer.bake);
        layer.bake->hash[0] = 0;
        layer.bake->hash[1] = 0;
        bake_invalidated = true;
      }
    };
    BKE_paint_layers_foreach(
        ma, [&](MaterialPaintLayer &row, MaterialPaintLayer * /*parent*/) -> bool {
          clear_bake(row);
          /* #BKE_paint_layers_foreach stays on rows and folder children: effects and mask items
           * keep bakes of their own beside them, and the decode frees their maps the same way. */
          for (MaterialPaintLayer &effect : row.effects) {
            clear_bake(effect);
          }
          for (MaterialPaintLayer &item : row.mask_stack) {
            clear_bake(item);
          }
          return true;
        });

    /* A bake whose maps the decode re-read now holds the file's pixels under the hash this
     * session stamped: the hash is no longer an answer, and keeping the tree would keep the
     * restored colours on screen. */
    if (BKE_paint_layers_bake_restored_maps_invalidate(ma)) {
      bake_invalidated = true;
    }

    /* The generated trees a material owns, which a decode may have kept as they were while the
     * maps and groups they name were freed. The material's own tree holds the group instances. */
    Vector<bNodeTree *> trees = owned_by_material[i];
    if (ma.nodetree != nullptr) {
      trees.append(ma.nodetree);
    }
    for (bNodeTree *tree : trees) {
      if (undo_tree_dangling_clear(*tree, live)) {
        /* The tree's stored hashes no longer describe the ids it names: a keep decision would hand
         * the nulled pointers back, so the next pass rebuilds the tree instead. A decode that nulled
         * the pointers deliberately (#BKE_paint_layers_undo_prepare) cleared the hashes itself. */
        tree_hash_clear(*tree);
        /* The root's own hash too: it is what the regeneration compares to keep or rebuild, and a
         * group whose hash is gone would otherwise be kept without one, leaving every later undo
         * check to read the tree as stale. */
        if (ma.paint_layers_tree != nullptr) {
          tree_hash_clear(*ma.paint_layers_tree);
        }
        dangling = true;
      }
    }

    /* A tree the decode re-read whole comes back with its hashes and pointers: when they still
     * describe the restored description, regeneration would rebuild and recompile for nothing. A
     * tree it kept as it was had its pointers nulled by #BKE_paint_layers_undo_prepare and its
     * hashes dropped, which the check below reads as "not current". */
    if (!bake_invalidated && undo_tree_is_current(ma, dangling)) {
      ma.paint_layers_flag &= ~(MA_PAINT_LAYERS_REGEN | MA_PAINT_LAYERS_BLEND_SYNC);
      /* The trees came back with their data; only their evaluated copies and the material's
       * uniforms need a refresh. No regeneration runs, so nothing is rebuilt or recompiled. */
      BKE_paint_layers_values_tag_trees(ma);
      if (ma.nodetree != nullptr) {
        DEG_id_tag_update(&ma.nodetree->id, ID_RECALC_SYNC_TO_EVAL);
      }
      DEG_id_tag_update(&ma.id, ID_RECALC_SHADING | ID_RECALC_SYNC_TO_EVAL);
    }
    else {
      ma.paint_layers_flag |= MA_PAINT_LAYERS_REGEN;
      DEG_id_tag_update(&ma.id, ID_RECALC_SHADING | ID_RECALC_SYNC_TO_EVAL);
    }
  }
  /* The pixel-edit subscriptions name images by address: drop the ones the decode freed. */
  BKE_paint_layers_bake_subscriptions_validate(bmain);
}

/** \} */

}  // namespace blender
