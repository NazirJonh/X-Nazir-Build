/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup edrend
 *
 * Renders a source #Material's Principled BSDF inputs into flat buffers for PBR Paint.
 *
 * The mechanism is the one the shader node previews use (see `node_shader_preview.cc`): route the
 * wanted socket up to the material's root node tree, attach a #ShaderNodeOutputAOV, declare a
 * matching #ViewLayerAOV and render. That path is what already evaluates arbitrary sockets of
 * arbitrary node graphs today, so a material that previews also bakes.
 *
 * Two things differ from the node previews, both deliberate:
 * - The domain is a quad built here rather than the flat object from `preview.blend`, because a
 *   paint source needs UV [0, 1]^2 to land exactly on the rendered frame and the preview scene
 *   promises no such mapping.
 * - The scene therefore lives in a temporary #Main of its own instead of `G.pr_main`, which also
 *   keeps a bake from colliding with an icon or node preview over that shared database.
 *
 * The render itself knows nothing about PBR Paint: #bake_requests_attach and #bake_requests_render
 * take a list of #BakeSocketRequest -- a socket, a name, and how to deliver it -- and hand back one
 * buffer each. Everything that decides which socket carries which paint channel lives in the "PBR
 * Paint Channel Requests" section, and a second consumer of the bake would replace only that.
 */

#include "ED_brush_layer_source.hh"
#include "ED_image.hh"
#include "ED_material_bake.hh"
#include "ED_paint_layers_bake.hh"

#include "render_material_bake_intern.hh" /* own include */

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <optional>

#include "MEM_guardedalloc.h"

#include "BLT_translation.hh"

#include "BKE_attribute.hh"
#include "BKE_collection.hh"
#include "BKE_context.hh"
#include "BKE_global.hh"
#include "BKE_idtype.hh"
#include "BKE_image.hh"
#include "BKE_image_tile_buffer.hh"
#include "BKE_layer.hh"
#include "BKE_lib_id.hh"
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
#include "BKE_paint_layers_generate.hh"
#include "BKE_paint_layers_source_graph.hh"
#include "BKE_paint_layers_target.hh"
#include "BKE_scene.hh"

#include "BLI_assert.h"
#include "BLI_hash.hh"
#include "BLI_index_range.hh"
#include "BLI_listbase.h"
#include "BLI_map.hh"
#include "BLI_math_vector.h"
#include "BLI_math_vector_types.hh"
#include "BLI_set.hh"
#include "BLI_string.h"
#include "BLI_utildefines.h"
#include "BLI_uuid.h"
#include "BLI_vector.hh"

#include "DNA_camera_types.h"
#include "DNA_image_types.h"
#include "DNA_material_types.h"
#include "DNA_node_types.h"
#include "DNA_scene_types.h"
#include "DNA_screen_types.h"
#include "DNA_space_types.h"
#include "DNA_windowmanager_types.h"

#include "GPU_context.hh"

#include "IMB_colormanagement.hh"
#include "IMB_imbuf.hh"
#include "IMB_imbuf_types.hh"

#include "RE_engine.h"
#include "RE_pipeline.h"

#include "WM_api.hh"
#include "WM_types.hh"

namespace blender::ed::material_bake {

/** The material of \a bmain with \a session_uid, or null when it went away (deleted, or belonged
 * to a file that has since been closed). The bake callbacks carry session uids for exactly that
 * reason, and resolve them this way on the main thread. */
static Material *material_by_session_uid(Main &bmain, const uint32_t session_uid)
{
  for (Material &material : bmain.materials) {
    if (material.id.session_uid == session_uid) {
      return &material;
    }
  }
  return nullptr;
}

/** The image of \a bmain with \a session_uid, or null when it went away. */
static Image *image_by_session_uid(Main &bmain, const uint32_t session_uid)
{
  for (Image &image : bmain.images) {
    if (image.id.session_uid == session_uid) {
      return &image;
    }
  }
  return nullptr;
}

/* -------------------------------------------------------------------- */
/** \name Baked Result
 * \{ */

/** Every landed bake gets a new value, so a derived cache can tell two generations apart even when
 * the old buffers were freed and their addresses reused. */
static std::atomic<uint64_t> g_bake_revision{0};

MaterialSourceBake::MaterialSourceBake(const MaterialSourceResolve &resolve,
                                       std::array<ImBuf *, PAINT_MATERIAL_CHANNEL_NUM> images)
    : resolve_(resolve), images_(images), revision_(++g_bake_revision)
{
}

MaterialSourceBake::~MaterialSourceBake()
{
  for (ImBuf *ibuf : images_) {
    if (ibuf != nullptr) {
      IMB_freeImBuf(ibuf);
    }
  }
}

ChannelResolution MaterialSourceBake::resolution(const eMaterialPaintChannel channel) const
{
  return resolve_.channels[channel];
}

ChannelUnavailableReason MaterialSourceBake::unavailable_reason(
    const eMaterialPaintChannel channel) const
{
  return resolve_.reasons[channel];
}

const ImBuf *MaterialSourceBake::channel_image(const eMaterialPaintChannel channel) const
{
  return images_[channel];
}

float4 MaterialSourceBake::channel_constant(const eMaterialPaintChannel channel) const
{
  return resolve_.constants[channel];
}

uint64_t MaterialSourceBake::revision() const
{
  return revision_;
}

uint64_t source_digest(const BrushMaterialPaint &brush_paint)
{
  /* Same combinator the Curve Patch live digests use; the seed only needs to differ from theirs,
   * and folding a digest into another digest's combinator keeps the shapes composable. */
  uint64_t digest = 1469598103934665603ull;
  const auto fold = [&digest](const uint64_t value) {
    digest = (digest ^ value) * 1099511628211ull;
  };
  fold(uint64_t(uint8_t(brush_paint.source_mode)));
  if (brush_paint.source_mode != BRUSH_MATERIAL_PAINT_SOURCE_MATERIAL) {
    return digest;
  }
  fold(uint64_t(uint8_t(brush_paint.material_source_kind)));
  fold(uint64_t(uint8_t(brush_paint.layer_source_scope)));
  fold(uint64_t(uint32_t(brush_paint.source_bake_size)));
  /* The source's identity, never its address: a freed ID block re-used at the same address is a
   * different source. Session UIDs are never recycled within a session -- the same property the
   * bake cache above keys on. */
  fold(brush_paint.source_material != nullptr ? brush_paint.source_material->id.session_uid : 0);
  fold(brush_paint.source_layer_owner != nullptr ?
           brush_paint.source_layer_owner->id.session_uid :
           0);
  /* The marker is a `bUUID`: 16 content bytes and no padding, so the existing per-UUID hash covers
   * exactly its fields, deterministically. */
  fold(UUID(brush_paint.source_layer_marker).hash());
  /* Which bake would serve the sampler right now. #MaterialSourceBake::revision is the bake's
   * monotonic identity, so a fresh bake of the same material and size still changes this digest
   * where a stable address might not; a null bake (still rendering) folds as 0, which makes the
   * landing a change. */
  std::shared_ptr<const MaterialSourceBake> bake;
  if (BKE_paint_material_source_is_layer(brush_paint)) {
    bake = brush_layer_source::brush_layer_source_bake_get(brush_paint);
  }
  else if (brush_paint.source_material != nullptr) {
    bake = material_source_bake_get(*brush_paint.source_material, brush_paint.source_bake_size);
  }
  fold(bake ? bake->revision() : 0);
  return digest;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Bake Cache
 *
 * Keyed by the material's #ID.session_uid plus a hash of the refresh state of every node tree the
 * material reaches. A freed material's address can be handed straight back to a new one, so a
 * cache keyed on pointers would serve the old bake for the new material; session UIDs are never
 * recycled within a session.
 *
 * The hash has to cover nested group trees, not just #Material.nodetree: a value edited inside a
 * group definition only bumps that group's own refresh state, and keying on the root tree alone
 * would then keep serving a bake of the material as it was before the edit.
 * \{ */

struct BakeCacheKey {
  uint32_t material_session_uid = 0;
  uint64_t node_tree_state_hash = 0;
  int resolution = 0;

  uint64_t hash() const
  {
    return get_default_hash(
        this->material_session_uid, this->node_tree_state_hash, this->resolution);
  }

  friend bool operator==(const BakeCacheKey &a, const BakeCacheKey &b)
  {
    return a.material_session_uid == b.material_session_uid &&
           a.node_tree_state_hash == b.node_tree_state_hash && a.resolution == b.resolution;
  }
};

/** Combine \a tree's refresh state and that of every group tree it reaches, once each. */
static void node_tree_state_hash_recursive(const bNodeTree &tree,
                                           Set<const bNodeTree *> &visited_trees,
                                           uint64_t &r_hash)
{
  if (!visited_trees.add(&tree)) {
    return;
  }
  r_hash = get_default_hash(r_hash,
                            tree.runtime->previews_refresh_state,
                            tree.runtime->output_topology_hash);
  for (const bNode *node : tree.all_nodes()) {
    if (!node->is_group() || node->id == nullptr) {
      continue;
    }
    if (const bNodeTree *group_tree = id_cast<const bNodeTree *>(node->id)) {
      node_tree_state_hash_recursive(*group_tree, visited_trees, r_hash);
    }
  }
}

uint64_t material_bake_source_node_tree_hash(const Material &ma)
{
  uint64_t hash = 0;
  if (ma.nodetree != nullptr) {
    ma.nodetree->ensure_topology_cache();
    Set<const bNodeTree *> visited_trees;
    node_tree_state_hash_recursive(*ma.nodetree, visited_trees, hash);
  }
  return hash;
}

static BakeCacheKey bake_cache_key(const Material &ma, const int resolution)
{
  BakeCacheKey key;
  key.material_session_uid = ma.id.session_uid;
  key.resolution = resolution;
  key.node_tree_state_hash = material_bake_source_node_tree_hash(ma);
  return key;
}

/** One cached bake, plus what it takes to know when it has gone out of date. */
struct BakeCacheEntry {
  std::shared_ptr<const MaterialSourceBake> bake;
  /**
   * The #Image data-blocks the bake read, by session UID.
   *
   * Their pixels are not part of #BakeCacheKey and cannot be: an image carries no content version
   * to hash, and painting one would have to be noticed anyway. So the dependency is recorded here
   * and #material_source_bake_tag_image_changed marks the entry stale instead.
   */
  Vector<uint32_t> image_session_uids;
  /** The bake no longer matches its inputs, but is still served until a fresh one lands. */
  bool stale = false;
  /** Total bytes of the buffers, for the budget below. */
  int64_t byte_size = 0;
  /** Bumped on every hit, so the budget can evict what has gone unused the longest. */
  uint64_t last_used_serial = 0;
};

/**
 * Guards every container below. The worker thread writes results while the paint path and the UI
 * read them, so none of them may be touched without it.
 */
static std::mutex g_bake_cache_mutex;

/**
 * The bake containers live in functions rather than at file scope: a file-scope static is built
 * before `main` and torn down after the memory leak detector has run, so whatever it holds is
 * reported as a leak on every exit ("Not freed memory blocks") and freed while the CRT is already
 * coming apart -- which crashed the exit. A function-local static is built on first use, after the
 * detector was registered, and destroyed before it, so its frees are ordinary ones. (The other way
 * out of the same trap is `RawMap`/`RawSet`, which the codebase reaches for when a container must
 * keep static storage duration.)
 */
static Map<BakeCacheKey, BakeCacheEntry> &bake_cache()
{
  static Map<BakeCacheKey, BakeCacheEntry> cache;
  return cache;
}
/** Keys whose job has been started and has not stored a result yet. */
static Set<BakeCacheKey> &bake_pending()
{
  static Set<BakeCacheKey> pending;
  return pending;
}
/**
 * #Image session UIDs whose #material_bake_to_images job is in flight, and those marked stale by a
 * change with no hash to compare against. Both are session-local and guarded by the mutex above.
 */
/**
 * Counted rather than a set: restarting a job frees the replaced job's data, which releases the
 * very UIDs its replacement has just claimed.
 */
static Map<uint32_t, int> &image_bake_pending()
{
  static Map<uint32_t, int> pending;
  return pending;
}
static Set<uint32_t> &image_bake_stale()
{
  static Set<uint32_t> stale;
  return stale;
}
static uint64_t g_bake_use_serial = 0;

/**
 * How much the cache may hold before the least recently used entries are dropped.
 *
 * A bound is needed rather than nice to have: nothing tells this module that a material was
 * deleted, and session UIDs are never reused, so an entry for a material the user removed is
 * unreachable and would otherwise sit there for the rest of the session. At the larger bake sizes
 * a single material's buffers run to tens of megabytes, so a count-based limit would not describe
 * the cost. A stroke holding an evicted bake keeps it alive through its own `shared_ptr`.
 */
static constexpr int64_t BAKE_CACHE_BYTE_BUDGET = 512 * 1024 * 1024;

/**
 * Drop least recently used entries until the cache is inside #BAKE_CACHE_BYTE_BUDGET.
 *
 * \a keep is never dropped, even when it alone is over the budget. At Bake Size 4096 one channel
 * is 256 MB, so a handful of baked channels exceed the budget by themselves; without this the bake
 * that just landed was evicted at once, the cache stayed empty and the source material vanished
 * from the brush entirely instead of merely costing memory.
 */
static void bake_cache_trim_to_budget(const BakeCacheKey &keep)
{
  int64_t total = 0;
  for (const auto item : bake_cache().items()) {
    total += item.value.byte_size;
  }
  while (total > BAKE_CACHE_BYTE_BUDGET && !bake_cache().is_empty()) {
    const BakeCacheKey *oldest_key = nullptr;
    uint64_t oldest_serial = UINT64_MAX;
    int64_t oldest_size = 0;
    for (const auto item : bake_cache().items()) {
      if (item.key == keep) {
        continue;
      }
      if (item.value.last_used_serial < oldest_serial) {
        oldest_serial = item.value.last_used_serial;
        oldest_key = &item.key;
        oldest_size = item.value.byte_size;
      }
    }
    if (oldest_key == nullptr) {
      break;
    }
    const BakeCacheKey key_copy = *oldest_key;
    bake_cache().remove(key_copy);
    total -= oldest_size;
  }
}

std::shared_ptr<const MaterialSourceBake> material_source_bake_get(const Material &ma,
                                                                   const int resolution)
{
  const BakeCacheKey key = bake_cache_key(ma, resolution);
  std::lock_guard lock(g_bake_cache_mutex);
  if (BakeCacheEntry *cached = bake_cache().lookup_ptr(key)) {
    cached->last_used_serial = ++g_bake_use_serial;
    return cached->bake;
  }
  /* The exact lookup misses for a whole class of ordinary actions -- changing Bake Size, editing
   * the material, selecting a different one -- for as long as the new bake is rendering, which is
   * seconds. Returning nothing there is not a soft failure: #ChannelSourceSet decides at stroke
   * start, once, that every baked channel is unusable, so the whole stroke silently paints nothing
   * for those channels. That is what "switching the source material does nothing" looks like.
   *
   * So serve any bake this material has, whatever its resolution or node-tree state. It is by
   * construction a bake of this same material, just an older revision of it; the exact one takes
   * over as soon as it lands, and the entries it supersedes are dropped then. Slightly stale
   * pixels for a moment beat a stroke that does nothing. */
  for (auto item : bake_cache().items()) {
    if (item.key.material_session_uid == key.material_session_uid) {
      item.value.last_used_serial = ++g_bake_use_serial;
      return item.value.bake;
    }
  }
  return nullptr;
}

/** The #Image data-blocks \a tree and every group it reaches sample, by session UID, once each. */
static void image_dependencies_collect(const bNodeTree &tree,
                                       Set<const bNodeTree *> &visited_trees,
                                       Vector<uint32_t> &r_image_session_uids);

/** Whether \a ma's node trees reach an #Image with \a image_session_uid. */
static bool material_samples_image(const Material &ma, const uint32_t image_session_uid)
{
  if (ma.nodetree == nullptr) {
    return false;
  }
  Set<const bNodeTree *> visited_trees;
  Vector<uint32_t> image_session_uids;
  image_dependencies_collect(*ma.nodetree, visited_trees, image_session_uids);
  return image_session_uids.contains(image_session_uid);
}

void material_source_bake_tag_image_changed(const Image &image)
{
  const uint32_t session_uid = image.id.session_uid;
  std::lock_guard lock(g_bake_cache_mutex);
  for (auto item : bake_cache().items()) {
    if (item.value.image_session_uids.contains(session_uid)) {
      /* Marked rather than dropped. Removing it would leave #material_source_bake_get with nothing
       * to serve, and a stroke started before the replacement lands would paint nothing at all for
       * every baked channel. Stale pixels for a second or two are the lesser wrong. */
      item.value.stale = true;
    }
  }

  /* Maps produced by #material_bake_to_images carry their own link and are not in the cache above.
   * A changed sampled image invalidates every map linked to a material that samples it; image
   * pixels have no content hash, so mark rather than compare. */
  Main *bmain = G_MAIN;
  if (bmain == nullptr) {
    return;
  }
  /* This runs on every dab of a stroke, so keep it cheap: a map that is already stale needs no node
   * walk, and a material shared by several maps is walked once. */
  Map<const Material *, bool> samples_cache;
  for (Image &other : bmain->images) {
    if (image_bake_stale().contains(other.id.session_uid)) {
      continue;
    }
    ImageMaterialSource source;
    if (!BKE_image_material_source_get(other, source)) {
      continue;
    }
    const bool samples = samples_cache.lookup_or_add_cb(
        source.material, [&]() { return material_samples_image(*source.material, session_uid); });
    if (samples) {
      image_bake_stale().add(other.id.session_uid);
    }
  }
}

void material_source_bake_invalidate(const Material *ma)
{
  std::lock_guard lock(g_bake_cache_mutex);
  if (ma == nullptr) {
    bake_cache().clear();
    bake_pending().clear();
    return;
  }
  const uint32_t session_uid = ma->id.session_uid;
  bake_cache().remove_if([&](auto item) { return item.key.material_session_uid == session_uid; });
  bake_pending().remove_if([&](const BakeCacheKey &key) {
    return key.material_session_uid == session_uid;
  });
}

bool material_source_bake_cache_contains(const Material &ma, const int resolution)
{
  const BakeCacheKey key = bake_cache_key(ma, resolution);
  std::lock_guard lock(g_bake_cache_mutex);
  return bake_cache().contains(key);
}

bool material_source_bake_is_stale(const Material &ma, const int resolution)
{
  const BakeCacheKey key = bake_cache_key(ma, resolution);
  std::lock_guard lock(g_bake_cache_mutex);
  const BakeCacheEntry *cached = bake_cache().lookup_ptr(key);
  return cached != nullptr && cached->stale;
}

bool material_source_bake_is_pending(const Material &ma, const int resolution)
{
  const BakeCacheKey key = bake_cache_key(ma, resolution);
  std::lock_guard lock(g_bake_cache_mutex);
  return bake_pending().contains(key);
}

/* Membership helpers for the two runtime sets. Separate from #material_bake_to_images so the
 * completion callback can clear them without reaching into the cache section's internals. */

static void material_bake_images_pending_add(const uint32_t image_session_uid)
{
  std::lock_guard lock(g_bake_cache_mutex);
  image_bake_pending().lookup_or_add(image_session_uid, 0)++;
}

static void material_bake_images_pending_remove(const uint32_t image_session_uid)
{
  std::lock_guard lock(g_bake_cache_mutex);
  int *count = image_bake_pending().lookup_ptr(image_session_uid);
  if (count != nullptr && --*count <= 0) {
    image_bake_pending().remove(image_session_uid);
  }
}

static void material_bake_images_stale_remove(const uint32_t image_session_uid)
{
  std::lock_guard lock(g_bake_cache_mutex);
  image_bake_stale().remove(image_session_uid);
}

bool material_bake_source_is_baking(const Image &image)
{
  std::lock_guard lock(g_bake_cache_mutex);
  return image_bake_pending().contains(image.id.session_uid);
}

bool material_bake_source_is_stale(const Image &image)
{
  ImageMaterialSource source;
  if (!BKE_image_material_source_get(image, source)) {
    return false;
  }
  {
    std::lock_guard lock(g_bake_cache_mutex);
    if (image_bake_stale().contains(image.id.session_uid)) {
      return true;
    }
  }
  return material_bake_source_node_tree_hash(*source.material) != source.node_tree_hash;
}

bool material_source_preview_get(
    const BrushMaterialPaint &brush_paint,
    const PaintModeSettings &mode_settings,
    const int visible_material_channels,
    MaterialSourcePreview &r_preview,
    std::shared_ptr<const MaterialSourceBake> &r_bake,
    const std::optional<eMaterialPaintChannel> only_channel)
{
  /* Reset field by field: #MTex deletes its copy assignment (#DNA_DEFINE_CXX_METHODS), so the
   * struct as a whole cannot be assigned from a temporary. */
  r_preview.ibuf = nullptr;
  r_preview.constant = float4(0.0f);
  r_preview.usable = false;
  r_preview.mtex = dna::shallow_copy(MTex());

  if (brush_paint.source_material == nullptr) {
    return false;
  }
  r_bake = material_source_bake_get(*brush_paint.source_material, brush_paint.source_bake_size);
  if (r_bake == nullptr) {
    /* The bake job is still running; the caller picks the result up on a later redraw. */
    return false;
  }

  for (const eMaterialPaintChannel channel : BKE_paint_material_channel_preview_order()) {
    if (only_channel) {
      /* A Mask stroke reads its channel whether or not the PBR channel is enabled or visible. */
      if (channel != *only_channel) {
        continue;
      }
    }
    else if (!BKE_paint_material_channel_is_enabled(
                 brush_paint, mode_settings, visible_material_channels, channel))
    {
      continue;
    }
    switch (r_bake->resolution(channel)) {
      case ChannelResolution::Baked: {
        const ImBuf *ibuf = r_bake->channel_image(channel);
        /* Samplers stride a float buffer by four, the shape every baked buffer is normalized to;
         * anything else would be read out of bounds. */
        if (ibuf == nullptr || ibuf->float_data() == nullptr || ibuf->channels != 4) {
          continue;
        }
        r_preview.ibuf = ibuf;
        break;
      }
      case ChannelResolution::Constant: {
        r_preview.constant = r_bake->channel_constant(channel);
        break;
      }
      default:
        continue;
    }
    r_preview.usable = true;
    BKE_paint_material_channel_effective_mtex(
        brush_paint, brush_paint.channels[channel], r_preview.mtex);
    /* The pixels come from the bake, so the channel's own #Tex must not be sampled on top. */
    r_preview.mtex.tex = nullptr;
    return true;
  }

  r_bake.reset();
  return false;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Socket Routing
 *
 * Ported from #connect_nested_node_to_node in `node_shader_preview.cc`, which does the same job
 * for node previews. The node editor knows the path to the edited tree from its #bNodeTreePath
 * stack; a bake is told the path by the resolver that found the socket in the first place.
 * \{ */

/**
 * Link \a source_socket, which may live in a group nested inside \a root_tree, to \a dest_socket
 * on \a dest_node in \a root_tree, adding a group output named \a route_name at each level.
 *
 * An AOV only counts when it sits in the material's own tree, so the signal has to be routed out
 * rather than tapped where it is.
 *
 * \param group_path: the group instance nodes from \a root_tree down to the socket's own tree,
 *                    outermost first, as #BKE_paint_material_source_socket reported them. It has
 *                    to come from there and cannot be searched for here: a group definition can be
 *                    instanced more than once, every instance shares the tree the socket lives in,
 *                    and only the resolver knows which one it actually descended through. Routing
 *                    out through any other instance bakes that instance's inputs instead, which
 *                    silently produces a buffer for a material the user is not looking at.
 *
 * \return false when the path does not lead where it claims.
 */
static bool route_socket_to_root(Main &bmain,
                                 bNodeTree &root_tree,
                                 const bNodeSocket &source_socket,
                                 const Span<const bNode *> group_path,
                                 bNode &dest_node,
                                 bNodeSocket &dest_socket,
                                 const StringRefNull route_name)
{
  /* The caller adds the AOV node, and the encoding chain in front of it, to this tree before
   * routing into it, which leaves its topology cache dirty; #bNodeSocket::owner_node asserts
   * without a fresh one. Only this tree is edited: a socket in a group on the path is unaffected. */
  root_tree.ensure_topology_cache();
  bNode *current_node = const_cast<bNode *>(&source_socket.owner_node());
  bNodeSocket *current_socket = const_cast<bNodeSocket *>(&source_socket);

  /* Walk outwards: the innermost group is the last entry of the path. */
  for (int group_index = group_path.size() - 1; group_index >= 0; group_index--) {
    bNode &group_node = *const_cast<bNode *>(group_path[group_index]);
    bNodeTree *group_tree = id_cast<bNodeTree *>(group_node.id);
    if (group_tree == nullptr) {
      return false;
    }
    group_tree->ensure_topology_cache();
    /* Checked rather than assumed. A path that does not describe the actual nesting would be
     * linked up regardless, producing links that cross trees; #node_add_link only asserts on
     * that, so a release build would go on to bake from a silently malformed graph. */
    if (!group_tree->all_nodes().contains(current_node)) {
      return false;
    }
    bNode *group_output = group_tree->group_output_node();
    if (group_output == nullptr) {
      group_output = bke::node_add_static_node(nullptr, *group_tree, NODE_GROUP_OUTPUT);
      group_output->flag |= NODE_DO_OUTPUT;
    }

    group_tree->tree_interface.add_socket(
        route_name, "", current_socket->idname, NODE_INTERFACE_SOCKET_OUTPUT, nullptr);
    BKE_ntree_update_after_single_tree_change(bmain, *group_tree);

    bNodeSocket *group_output_socket = bke::node_find_enabled_input_socket(*group_output,
                                                                          route_name);
    if (group_output_socket == nullptr) {
      return false;
    }
    bke::node_add_link(
        *group_tree, *current_node, *current_socket, *group_output, *group_output_socket);
    BKE_ntree_update_after_single_tree_change(bmain, *group_tree);

    /* The instance node in the parent tree only grows the matching output once it is told its
     * group's interface moved. Nothing else tags it: the localized trees are not in \a bmain, so
     * the update system cannot discover the relation on its own. */
    bNodeTree &parent_tree = group_index == 0 ?
                                 root_tree :
                                 *id_cast<bNodeTree *>(group_path[group_index - 1]->id);
    BKE_ntree_update_tag_node_property(&parent_tree, &group_node);
    BKE_ntree_update_after_single_tree_change(bmain, parent_tree);

    current_node = &group_node;
    current_socket = bke::node_find_enabled_output_socket(group_node, route_name);
    if (current_socket == nullptr) {
      return false;
    }
  }

  root_tree.ensure_topology_cache();
  if (!root_tree.all_nodes().contains(current_node)) {
    return false;
  }
  bke::node_add_link(root_tree, *current_node, *current_socket, dest_node, dest_socket);
  BKE_ntree_update_after_single_tree_change(bmain, root_tree);
  return true;
}

/**
 * Add a node to \a tree encoding a signed vector into the [0, 1] range a normal map stores. The
 * caller routes the source into its `Vector` input and reads its `Vector` output.
 *
 * The encoding lives in the graph rather than in the buffer read-back so that every baked buffer
 * leaves the render in the space its consumer samples it in, and no later layer has to know which
 * request it is looking at.
 */
static bNode *vector_encode_node_add(bNodeTree &tree)
{
  bNode *node = bke::node_add_static_node(nullptr, tree, SH_NODE_VECTOR_MATH);
  if (node == nullptr) {
    return nullptr;
  }
  node->custom1 = NODE_VECTOR_MATH_MULTIPLY_ADD;
  bNodeSocket *multiplier = bke::node_find_socket(*node, SOCK_IN, "Vector_001"_ustr);
  bNodeSocket *addend = bke::node_find_socket(*node, SOCK_IN, "Vector_002"_ustr);
  if (multiplier == nullptr || addend == nullptr) {
    return nullptr;
  }
  for (bNodeSocket *socket : {multiplier, addend}) {
    copy_v3_fl(static_cast<bNodeSocketValueVector *>(socket->default_value)->value, 0.5f);
  }
  return node;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Bake Domain
 * \{ */

/**
 * A unit quad framed exactly by the ortho camera below. For the base tile (#PAINT_TILE_NUMBER_BASE,
 * whose origin #BKE_image_get_tile_uv_origin puts at 0, 0) its UV covers [0, 1]^2; for any other
 * UDIM tile number it covers that tile's own square -- corners on the tile's origin and one past
 * it -- so a per-tile render samples the material's textures across the tile exactly as the base
 * render samples the base one.
 */
static Mesh *bake_quad_mesh(Main *bmain, const int tile_number)
{
  /* The geometry arrays and the face offset storage are allocated from the element counts given at
   * creation time; assigning the counts to an already created empty mesh leaves them unallocated. */
  Mesh *mesh_src = BKE_mesh_new_nomain(4, 0, 1, 4);
  MutableSpan<float3> positions = mesh_src->vert_positions_for_write();
  positions[0] = float3(-1.0f, -1.0f, 0.0f);
  positions[1] = float3(1.0f, -1.0f, 0.0f);
  positions[2] = float3(1.0f, 1.0f, 0.0f);
  positions[3] = float3(-1.0f, 1.0f, 0.0f);
  MutableSpan<int> face_offsets = mesh_src->face_offsets_for_write();
  face_offsets[0] = 0;
  face_offsets[1] = 4;
  MutableSpan<int> corner_verts = mesh_src->corner_verts_for_write();
  corner_verts[0] = 0;
  corner_verts[1] = 1;
  corner_verts[2] = 2;
  corner_verts[3] = 3;

  bke::MutableAttributeAccessor attributes = mesh_src->attributes_for_write();
  bke::SpanAttributeWriter<float2> uv = attributes.lookup_or_add_for_write_only_span<float2>(
      "UVMap", bke::AttrDomain::Corner);
  const float2 tile_origin = BKE_image_get_tile_uv_origin(tile_number);
  uv.span[0] = tile_origin + float2(0.0f, 0.0f);
  uv.span[1] = tile_origin + float2(1.0f, 0.0f);
  uv.span[2] = tile_origin + float2(1.0f, 1.0f);
  uv.span[3] = tile_origin + float2(0.0f, 1.0f);
  uv.finish();
  mesh_src->uv_maps_active_set("UVMap");
  mesh_src->uv_maps_default_set("UVMap");

  bke::mesh_calc_edges(*mesh_src, false, false);

  /* Move the geometry into a Main data-block so the temporary object can own it, freeing
   * `mesh_src`. */
  Mesh *mesh = BKE_mesh_add(bmain, "PBR Paint Bake Plane");
  BKE_mesh_nomain_to_mesh(mesh_src, mesh, nullptr);
  return mesh;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Bake Render
 *
 * Everything in this section is free of PBR Paint: it renders whatever sockets it is handed, of
 * whatever node graph, and never asks what they mean. The section below it is the adapter that
 * turns a #MaterialSourceResolve into these requests, and is the only part a second consumer --
 * the material compositing path, say -- would have to write for itself.
 * \{ */

/**
 * Attach an AOV output for every request, routing each source socket up to \a tree.
 */
bool bake_requests_attach(Main &bmain,
                          bNodeTree &tree,
                          const Span<BakeSocketRequest> requests)
{
  for (const BakeSocketRequest &request : requests) {
    bNode *aov = bke::node_add_static_node(nullptr, tree, SH_NODE_OUTPUT_AOV);
    if (aov == nullptr || aov->storage == nullptr) {
      return false;
    }
    STRNCPY(static_cast<NodeShaderOutputAOV *>(aov->storage)->name, request.name);
    bNodeSocket *aov_input = bke::node_find_socket(
        *aov, SOCK_IN, request.is_color ? "Color"_ustr : "Value"_ustr);
    if (aov_input == nullptr) {
      return false;
    }
    /* A signed vector is encoded before it reaches the AOV, so the buffer leaves the render in
     * the same space every other one does and the read-back stays request-agnostic. */
    bNode *route_dest_node = aov;
    bNodeSocket *route_dest_socket = aov_input;
    if (request.encode_vector) {
      bNode *encode = vector_encode_node_add(tree);
      bNodeSocket *encode_input = encode != nullptr ?
                                      bke::node_find_socket(*encode, SOCK_IN, "Vector"_ustr) :
                                      nullptr;
      bNodeSocket *encode_output = encode != nullptr ?
                                       bke::node_find_socket(*encode, SOCK_OUT, "Vector"_ustr) :
                                       nullptr;
      if (encode_input == nullptr || encode_output == nullptr) {
        return false;
      }
      bke::node_add_link(tree, *encode, *encode_output, *aov, *aov_input);
      BKE_ntree_update_after_single_tree_change(bmain, tree);
      route_dest_node = encode;
      route_dest_socket = encode_input;
    }
    if (!route_socket_to_root(bmain,
                              tree,
                              *request.source,
                              request.group_path,
                              *route_dest_node,
                              *route_dest_socket,
                              request.name))
    {
      return false;
    }
  }
  return true;
}

/**
 * Where an images bake job stands on its progress bar: preparing the copy and routing the AOVs is
 * quick, the EEVEE render is nearly all of it, and the write-back happens after the worker ends.
 */
constexpr float BAKE_PROGRESS_ATTACHED = 0.1f;
constexpr float BAKE_PROGRESS_RENDERED = 0.95f;

/** One render of a per-tile bake: which UDIM tile its quad spans and which slice of the render
 * phase the progress bar gives it. The default is the single base-square render. */
struct BakeRenderTile {
  int number = PAINT_TILE_NUMBER_BASE;
  int index = 0;
  int count = 1;
};

/** Maps the render's own progress into the part of a job's progress bar the render takes up. The
 * handle carries the slice of the render phase this render covers: one tile of a per-tile bake, or
 * the whole phase for a single one. */
struct BakeRenderProgressHandle {
  wmJobWorkerStatus *worker_status = nullptr;
  BakeRenderTile tile;
};

static void bake_render_progress_cb(void *handle_v, const float progress)
{
  BakeRenderProgressHandle *handle = static_cast<BakeRenderProgressHandle *>(handle_v);
  wmJobWorkerStatus *worker_status = handle->worker_status;
  const float tile_span = 1.0f / float(handle->tile.count);
  const float tile_start = tile_span * float(handle->tile.index);
  worker_status->progress = BAKE_PROGRESS_ATTACHED +
                            (BAKE_PROGRESS_RENDERED - BAKE_PROGRESS_ATTACHED) *
                                (tile_start + tile_span * progress);
  worker_status->do_update = true;
}

static bool bake_render_test_break_cb(void *handle_v)
{
  return static_cast<BakeRenderProgressHandle *>(handle_v)->worker_status->stop;
}

/**
 * Render \a bake_material's AOVs into \a r_images, one entry per request in the same order.
 *
 * \a bake_material must already be owned by \a bmain and carry the AOV nodes #bake_requests_attach
 * added. Must run on a thread that may take the draw lock, i.e. not the one already inside a draw
 * or paint callback.
 *
 * \param tile: the UDIM tile the render covers, whose UV square the quad spans. The base tile
 *                    renders [0, 1]^2; a caller baking a material row tile by tile hands back one
 *                    render per tile with everything else unchanged.
 *
 * Every buffer leaves with four float channels whatever its AOV delivered, so a consumer can read
 * them all the same way. On failure nothing is written and \a r_images is left all null.
 *
 * \param worker_status: when given, the render reports into its progress and stops early on its
 * stop flag; a render stopped that way is reported as failed.
 *
 * \param domain_mesh: the geometry the material is rendered on, owned by \a bmain. Null builds the
 * unit quad spanning \a tile's UV square; a per-object bake passes its proxy
 * (#bake_surface_proxy_mesh), whose screen positions already cover the same [-1, 1] square and
 * whose UVs carry the surface's tile.
 */
static bool bake_requests_render(Main &bmain,
                                 Material &bake_material,
                                 const int resolution,
                                 const Span<BakeSocketRequest> requests,
                                 MutableSpan<ImBuf *> r_images,
                                 wmJobWorkerStatus *worker_status = nullptr,
                                 const BakeRenderTile tile = {},
                                 Mesh *domain_mesh = nullptr)
{
  BLI_assert(r_images.size() == requests.size());
  /* The engine binds its own GPU context below, which needs a GPU backend to exist: a session
   * without one (a headless machine's background run) would only fail inside the render, after the
   * whole bake scene was built for it. The failure is reported here instead, where it reads the
   * same to the caller -- a row that could not be rendered, left stale for what it has. */
  if (GPU_backend_get_type() == GPU_BACKEND_NONE) {
    return false;
  }
  Scene *scene = BKE_scene_add(&bmain, "PBR Paint Bake Scene");
  ViewLayer *view_layer = static_cast<ViewLayer *>(scene->view_layers.first);
  STRNCPY(scene->r.engine, RE_engine_id_BLENDER_EEVEE);
  scene->r.xsch = resolution;
  scene->r.ysch = resolution;
  scene->r.size = 100;
  /* The AOVs dump material values rather than lighting, so extra samples add nothing. Every
   * sample is a full EEVEE pass while the render holds the GPU context, which freezes the window
   * redraw. */
  scene->eevee.taa_render_samples = 1;
  scene->r.cfra = 1;
  /* Only the AOVs are read back; the combined pass is what the render always produces. */
  view_layer->passflag = SCE_PASS_COMBINED;
  /* Render as a preview: the full pipeline updates the frame for the whole Main, which needs a
   * window manager (#BKE_image_editors_update_frame) and runs Python callbacks, neither of which
   * exists for this temporary Main. The preview path evaluates only this scene's depsgraph, which
   * is what the shader preview render relies on for its own separate Main as well. */
  scene->r.scemode |= R_BUTS_PREVIEW;

  Mesh *mesh = domain_mesh != nullptr ? domain_mesh : bake_quad_mesh(&bmain, tile.number);
  Object *object = BKE_object_add_for_data(
      &bmain, scene, view_layer, OB_MESH, "PBR Paint Bake Plane", &mesh->id, true);
  BKE_object_material_slot_add(&bmain, object);
  BKE_object_material_assign(&bmain, object, &bake_material, 1, BKE_MAT_ASSIGN_OBJECT);
  BKE_collection_object_add(&bmain, scene->master_collection, object);

  Object *camera = BKE_object_add(&bmain, scene, view_layer, OB_CAMERA, "PBR Paint Bake Camera");
  Camera *camera_data = id_cast<Camera *>(camera->data);
  camera_data->type = CAM_ORTHO;
  /* The quad spans [-1, 1], so an ortho width of 2 frames it exactly: UV 0..1 maps onto the whole
   * render, which is the mapping the sampling path assumes. */
  camera_data->ortho_scale = 2.0f;
  camera_data->clip_start = 0.01f;
  camera_data->clip_end = 10.0f;
  camera->loc[2] = 1.0f;
  scene->camera = camera;

  for (const BakeSocketRequest &request : requests) {
    ViewLayerAOV *aov = BKE_view_layer_add_aov(view_layer);
    STRNCPY(aov->name, request.name);
    aov->type = request.is_color ? AOV_TYPE_COLOR : AOV_TYPE_VALUE;
  }
  BKE_view_layer_synced_ensure(bmain, scene, view_layer);

  Render *render = RE_NewSceneRender(scene);
  BakeRenderProgressHandle progress_handle;
  if (worker_status != nullptr) {
    progress_handle.worker_status = worker_status;
    progress_handle.tile = tile;
    RE_progress_cb(render, &progress_handle, bake_render_progress_cb);
    RE_test_break_cb(render, &progress_handle, bake_render_test_break_cb);
  }
  /* The engine binds its own GPU context (#DRW_render_context_enable); enabling one here would
   * take the draw lock a second time on this thread. Like the regular render and preview jobs,
   * leave context handling to the engine. */
  RE_PreviewRender(render, &bmain, scene);

  bool success = worker_status == nullptr || !worker_status->stop;
  RenderResult *render_result = RE_AcquireResultRead(render);
  RenderLayer *render_layer = render_result != nullptr ?
                                  static_cast<RenderLayer *>(render_result->layers.first) :
                                  nullptr;
  if (render_layer == nullptr) {
    success = false;
  }
  else if (success) {
    for (const int request_index : requests.index_range()) {
      const BakeSocketRequest &request = requests[request_index];
      const RenderPass *pass = RE_pass_find_by_name(render_layer, request.name, "");
      if (pass == nullptr || pass->ibuf == nullptr || pass->ibuf->float_data() == nullptr ||
          !ELEM(pass->channels, 1, 4) || pass->ibuf->x != resolution ||
          pass->ibuf->y != resolution)
      {
        success = false;
        break;
      }
      ImBuf *ibuf = IMB_allocImBuf(resolution, resolution, ImBufFlags::Zero);
      if (ibuf == nullptr) {
        success = false;
        break;
      }
      /* Always four channels, whatever the AOV delivered. The direct samplers that read these
       * buffers stride a float buffer by four (#interpolate_bilinear_wrap_fl loads a whole
       * `float4` per texel), which is the same shape #channel_source_image_direct_ok demands of
       * every other source kind. Handing them a one-channel Value AOV reads three floats past
       * each texel, and past the allocation entirely on the last one. */
      ibuf->channels = 4;
      if (!IMB_alloc_float_pixels(ibuf, 4, false)) {
        IMB_freeImBuf(ibuf);
        success = false;
        break;
      }
      float *dst = ibuf->float_data_for_write();
      const float *src = pass->ibuf->float_data();
      const int64_t texel_num = int64_t(resolution) * resolution;
      if (pass->channels == 4) {
        std::memcpy(dst, src, size_t(texel_num) * 4 * sizeof(float));
      }
      else {
        /* A scalar channel is broadcast to RGB so the same sample reads correctly whether the
         * caller wants an intensity or a color, and alpha is opaque. */
        for (const int64_t texel : IndexRange(texel_num)) {
          const float value = src[texel];
          dst[texel * 4 + 0] = value;
          dst[texel * 4 + 1] = value;
          dst[texel * 4 + 2] = value;
          dst[texel * 4 + 3] = 1.0f;
        }
      }
      r_images[request_index] = ibuf;
    }
  }
  if (render_result != nullptr) {
    RE_ReleaseResult(render);
  }
  RE_FreeRender(render);

  if (!success) {
    for (ImBuf *&ibuf : r_images) {
      if (ibuf != nullptr) {
        IMB_freeImBuf(ibuf);
        ibuf = nullptr;
      }
    }
  }
  return success;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name PBR Paint Channel Requests
 *
 * The adapter between PBR Paint and the neutral bake above: it decides which sockets of the
 * material carry which paint channel, and everything paint-specific about the bake lives here.
 * A second consumer would write its own function of this shape and reuse the rest unchanged.
 * \{ */

/**
 * The socket carrying \a channel's map data on \a principled, after transparent nodes are skipped.
 *
 * Normal is the exception the generic rule cannot cover. A Normal Map node is read at its own
 * Color input, which is the encoded map itself: its output is already transformed out of tangent
 * space and cannot be turned back into a map. Any other source is taken as the vector it produces
 * and has to be encoded, which \a r_encode_vector reports; that is correct only because the bake
 * quad's tangent basis is the identity, so its world-space normal already is the tangent-space
 * one.
 *
 * \param r_group_path: the group instances the source was reached through, outermost first, which
 *                      #route_socket_to_root needs to route out through the right one.
 */
static const bNodeSocket *channel_bake_source_socket(const bNode &principled,
                                                     const MaterialPaintChannelInfo &info,
                                                     bool &r_encode_vector,
                                                     Vector<const bNode *> &r_group_path)
{
  r_encode_vector = false;
  r_group_path.clear();
  const bNodeSocket *input_socket = bke::node_find_socket(
      principled, SOCK_IN, UString::from_ptr_noinline(info.socket_name));
  if (input_socket == nullptr) {
    return nullptr;
  }
  const bNodeSocket *source = BKE_paint_material_source_socket(*input_socket, &r_group_path);
  if (info.channel != PAINT_MATERIAL_CHANNEL_NORMAL) {
    return source;
  }
  if (source == nullptr) {
    return nullptr;
  }
  if (source->owner_node().type_legacy != SH_NODE_NORMAL_MAP) {
    r_encode_vector = true;
    return source;
  }
  const bNodeSocket *color = bke::node_find_socket(source->owner_node(), SOCK_IN, "Color"_ustr);
  if (color == nullptr) {
    return nullptr;
  }
  /* The second walk starts at the Normal Map node, which already sits at the end of the path found
   * so far, so the path it reports is relative to that tree and the two have to be concatenated.
   * Appending to a separate vector first: the resolver clears the one it is given. */
  Vector<const bNode *> color_group_path;
  const bNodeSocket *color_source = BKE_paint_material_source_socket(*color, &color_group_path);
  if (color_source == nullptr) {
    return nullptr;
  }
  r_group_path.extend(color_group_path);
  return color_source;
}

/**
 * The Height channel's bake source: the Height input of the Bump node the paint layer stack owns,
 * walked to the map that drives it the way any other channel is. The stack carries no Principled
 * input for Height, so this is where the map lives -- and marking the node as the stack's own is
 * what keeps a user's hand-built Bump out of the export.
 *
 * \param r_group_path: the group instance nodes the walk descended through, outermost first, like
 *                      #BKE_paint_material_source_socket reports. Null when the material has no
 *                      owned Bump, or its Height input has no source to print.
 */
static const bNodeSocket *height_bake_source_socket(const Material &bake_material,
                                                    Vector<const bNode *> &r_group_path)
{
  r_group_path.clear();
  const bNode *bump = BKE_paint_layers_bump_owned_find(bake_material);
  if (bump == nullptr) {
    return nullptr;
  }
  const bNodeSocket *height = bke::node_find_socket(*bump, SOCK_IN, "Height"_ustr);
  if (height == nullptr) {
    return nullptr;
  }
  return BKE_paint_material_source_socket(*height, &r_group_path);
}

/**
 * Disconnect the Height input of the stack's own Bump in \a bake_material -- a localized copy the
 * job owns, so the user's tree is never touched. A Bump without a Height input passes its Normal
 * input through, which is exactly the "Normal without relief" map: the normal layers alone, the
 * height's derivatives gone. The resolve has to have run before this call, so the Normal channel
 * still reads as #ChannelResolution::Baked and gets rendered from the disconnected graph.
 */
static void bake_material_height_disconnect(Main &bake_main, Material &bake_material)
{
  if (bake_material.nodetree == nullptr) {
    return;
  }
  const bNode *bump = BKE_paint_layers_bump_owned_find(bake_material);
  if (bump == nullptr) {
    return;
  }
  /* The node belongs to the localized copy this job owns, so un-consting it to unlink one input
   * never reaches the user's tree. */
  bNodeSocket *height = bke::node_find_socket(*const_cast<bNode *>(bump), SOCK_IN, "Height"_ustr);
  if (height == nullptr) {
    return;
  }
  bake_material.nodetree->ensure_topology_cache();
  if (height->directly_linked_links().is_empty()) {
    return;
  }
  bke::node_remove_socket_links(*bake_material.nodetree, *height);
  BKE_ntree_update_after_single_tree_change(bake_main, *bake_material.nodetree);
}

/**
 * Describe every channel \a resolve marks as #ChannelResolution::Baked as a socket to bake.
 */
bool bake_channel_requests_build(const Material &bake_material,
                                 const MaterialSourceResolve &resolve,
                                 const bool include_image_resolution,
                                 Vector<BakeSocketRequest> &r_requests,
                                 Vector<int> &r_request_channels,
                                 const bool include_height)
{
  ChannelUnavailableReason reason = ChannelUnavailableReason::None;
  /* The Surface input is resolved like any other socket, so the Principled itself may sit inside a
   * node group. Every path found from one of its inputs is then relative to that group's tree, and
   * routing such a socket out to the root tree needs this leading stretch in front of it. */
  Vector<const bNode *> principled_group_path;
  const bNode *principled = BKE_paint_material_principled_find(
      bake_material, reason, &principled_group_path);
  if (principled == nullptr) {
    return false;
  }

  for (const int channel : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
    /* An Image-resolution channel is a plain texture the caller could read directly, so the paint
     * cache skips it. Baking into an #Image data-block still has to render it: the map has to hold
     * the channel as the material actually evaluates it, sampling nodes and all. */
    const ChannelResolution channel_resolution = resolve.channels[channel];
    const bool wanted = channel_resolution == ChannelResolution::Baked ||
                        (include_image_resolution &&
                         channel_resolution == ChannelResolution::Image);
    if (!wanted) {
      continue;
    }
    const MaterialPaintChannelInfo &info = BKE_paint_material_channels()[channel];
    if (info.socket_name == nullptr) {
      return false;
    }
    BakeSocketRequest request;
    Vector<const bNode *> channel_group_path;
    request.source = channel_bake_source_socket(
        *principled, info, request.encode_vector, channel_group_path);
    if (request.source == nullptr) {
      return false;
    }
    /* Root tree -> Principled's tree -> the source's tree. Both stretches are needed: routing only
     * the second one leaves the walk inside the Principled's group with nothing left to unwind. */
    request.group_path = principled_group_path;
    request.group_path.extend(channel_group_path);
    /* Normal is packed RGB, so it travels as a color AOV even though it is not a color. */
    request.is_color = info.is_color || info.channel == PAINT_MATERIAL_CHANNEL_NORMAL;
    SNPRINTF(request.name, "__PBR_PAINT_BAKE_%d", channel);

    r_requests.append(request);
    r_request_channels.append(channel);
  }

  /* The Height map is not a Principled input: it is what drives the stack's own Bump, so its
   * source is looked up on the Bump and fails softly -- a material with no owned Bump, or with an
   * unlinked Height, simply prints no Height map instead of refusing the whole bake. */
  if (include_height) {
    Vector<const bNode *> height_group_path;
    const bNodeSocket *height_source = height_bake_source_socket(bake_material, height_group_path);
    if (height_source != nullptr) {
      BakeSocketRequest request;
      request.source = height_source;
      /* The Bump sits in the material's own tree, so the walk from its Height input already ends at
       * the root: unlike a Principled input, its path has no #principled_group_path stretch in front
       * of it -- the two are siblings below the same output, not nested. */
      request.group_path = height_group_path;
      /* The height is a scalar, but an AOV delivers it in the four channels every buffer leaves
       * with; a color pass carries the value on all of them, so the read-back stays uniform. */
      request.is_color = true;
      request.encode_vector = false;
      SNPRINTF(request.name, "__PBR_PAINT_BAKE_%d", PAINT_MATERIAL_CHANNEL_HEIGHT);
      r_requests.append(request);
      r_request_channels.append(PAINT_MATERIAL_CHANNEL_HEIGHT);
    }
  }
  return !r_requests.is_empty();
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Source Graph Channel Requests
 *
 * The CPU-composite cache of a source-graph material is baked from what the material's own graph
 * feeds its generated instance, not from its Principled inputs: one request per linked
 * `Source <channel>` input of the instance. The sockets sit in the root tree of the localized
 * copy, so there is no group path to route through.
 * \{ */

static bool bake_source_graph_requests_build(const Material &bake_material,
                                             const Span<eMaterialPaintChannel> channels,
                                             Vector<BakeSocketRequest> &r_requests,
                                             Vector<int> &r_request_channels)
{
  /* KNOWN LIMITATION, agreed: the cache is rendered on a UV quad, so a channel whose chain reads
   * the object or the camera (#BKE_paint_layers_source_graph_object_dependent -- Geometry, Object
   * Info, Texture Coordinate, Camera Info, Light Path) bakes the quad's answer, not the real
   * surface's. The render itself keeps reading the graph, so only the CPU composite can disagree;
   * callers warn rather than promise the pixels. */
  PaintLayersSourceChannelFeed feeds[PAINT_MATERIAL_CHANNEL_NUM];
  const int feeds_num = BKE_paint_layers_source_graph_feeds_find(
      bake_material, MutableSpan<PaintLayersSourceChannelFeed>(feeds, PAINT_MATERIAL_CHANNEL_NUM));
  for (const eMaterialPaintChannel channel : channels) {
    const PaintLayersSourceChannelFeed *feed = nullptr;
    for (const int i : IndexRange(feeds_num)) {
      if (feeds[i].channel == channel) {
        feed = &feeds[i];
        break;
      }
    }
    if (feed == nullptr) {
      /* The channel was fed when the bake was planned and is not any more: it keeps whatever it
       * had, and the landing's re-validation leaves the material stale for the newer graph. */
      continue;
    }
    BakeSocketRequest request;
    request.source = feed->socket;
    request.is_color = BKE_paint_material_channel_info(channel).is_color;
    SNPRINTF(request.name, "__PBR_PAINT_BAKE_%d", int(channel));
    r_requests.append(request);
    r_request_channels.append(int(channel));
  }
  return !r_requests.is_empty();
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Bake Job
 * \{ */

struct MaterialBakeJob {
  /**
   * Localized copy of the source material, made on the main thread before the job starts: the
   * worker must not read a material the user may be editing meanwhile. Owned by the job until it
   * is handed to the temporary #Main.
   */
  Material *material_copy = nullptr;
  BakeCacheKey key;
  int resolution = 0;
};

static void image_dependencies_collect(const bNodeTree &tree,
                                       Set<const bNodeTree *> &visited_trees,
                                       Vector<uint32_t> &r_image_session_uids)
{
  if (!visited_trees.add(&tree)) {
    return;
  }
  for (const bNode *node : tree.all_nodes()) {
    if (node->id == nullptr) {
      continue;
    }
    if (node->is_group()) {
      if (const bNodeTree *group_tree = id_cast<const bNodeTree *>(node->id)) {
        image_dependencies_collect(*group_tree, visited_trees, r_image_session_uids);
      }
      continue;
    }
    if (GS(node->id->name) == ID_IM) {
      r_image_session_uids.append_non_duplicates(node->id->session_uid);
    }
  }
}

static void material_bake_startjob(void *customdata, wmJobWorkerStatus *worker_status)
{
  MaterialBakeJob &job = *static_cast<MaterialBakeJob *>(customdata);
  if (job.material_copy == nullptr) {
    return;
  }

  Main *bake_main = BKE_main_new();
  /* Hand the localized copy to the temporary database properly rather than just linking it in:
   * this clears #ID_TAG_NO_MAIN, restores the user counts the localize dropped and registers the
   * ID, all of which the depsgraph build behind the render relies on. */
  BKE_libblock_management_main_add(bake_main, job.material_copy);
  Material &bake_material = *job.material_copy;
  job.material_copy = nullptr;

  if (bake_material.nodetree != nullptr) {
    /* A localized copy has no topology cache yet, and the resolver reads runtime link data. */
    BKE_ntree_update_after_single_tree_change(*bake_main, *bake_material.nodetree);
  }

  /* Collected before the AOV nodes go in, so the routing this bake adds cannot show up as a
   * dependency of its own. The localized copy shares the original's #Image pointers, so these are
   * the same data-blocks #material_source_bake_tag_image_changed will report. */
  Vector<uint32_t> image_session_uids;
  if (bake_material.nodetree != nullptr) {
    Set<const bNodeTree *> visited_trees;
    image_dependencies_collect(*bake_material.nodetree, visited_trees, image_session_uids);
  }

  MaterialSourceResolve resolve = BKE_paint_material_source_resolve(&bake_material);
  bool any_baked = false;
  for (const ChannelResolution channel_resolution : resolve.channels) {
    any_baked |= channel_resolution == ChannelResolution::Baked;
  }

  std::array<ImBuf *, PAINT_MATERIAL_CHANNEL_NUM> images{};
  if (any_baked) {
    Vector<BakeSocketRequest> requests;
    Vector<int> request_channels;
    Vector<ImBuf *> request_images;
    bool baked = bake_material.nodetree != nullptr &&
                 bake_channel_requests_build(bake_material,
                                             resolve,
                                             /*include_image_resolution=*/false,
                                             requests,
                                             request_channels,
                                             /*include_height=*/false);
    /* The render itself cannot be interrupted once it is under way, so the stop flag is honored at
     * the boundary before it. That covers the case it is actually raised in: the job system sets
     * stop when a newer bake supersedes this one, which happens while the user is still dragging
     * Bake Size or picking a material, and the superseded render is then pure waste. */
    if (baked && worker_status != nullptr && worker_status->stop) {
      BKE_main_free(bake_main);
      return;
    }
    if (baked) {
      request_images.resize(requests.size(), nullptr);
      baked = bake_requests_attach(*bake_main, *bake_material.nodetree, requests) &&
              bake_requests_render(
                  *bake_main, bake_material, job.resolution, requests, request_images);
    }
    if (baked) {
      for (const int request_index : requests.index_range()) {
        images[request_channels[request_index]] = request_images[request_index];
      }
    }
    if (!baked) {
      /* Constant channels stay usable: a failure to render the graph says nothing about inputs
       * that were never linked in the first place. */
      for (const int i : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
        if (resolve.channels[i] == ChannelResolution::Baked) {
          resolve.channels[i] = ChannelResolution::Unavailable;
          resolve.reasons[i] = ChannelUnavailableReason::GpuCompileFailed;
        }
      }
    }
  }

  BakeCacheEntry entry;
  entry.bake = std::make_shared<const MaterialSourceBake>(resolve, images);
  entry.image_session_uids = std::move(image_session_uids);
  for (const ImBuf *ibuf : images) {
    if (ibuf != nullptr) {
      entry.byte_size += int64_t(sizeof(float)) * 4 * ibuf->x * ibuf->y;
    }
  }

  {
    std::lock_guard lock(g_bake_cache_mutex);
    /* Replaces an entry that has gone stale, and otherwise keeps the one already there: a stroke
     * that started earlier keeps sampling the buffers it was handed either way, so replacing a
     * still-current entry would only churn memory. */
    BakeCacheEntry &stored = bake_cache().lookup_or_add_default(job.key);
    if (stored.bake == nullptr || stored.stale) {
      stored = std::move(entry);
      stored.last_used_serial = ++g_bake_use_serial;
    }
    bake_pending().remove(job.key);
    /* Every edit to the node trees and every change of Bake Size produces a distinct key, so
     * without this the cache would grow by one full set of buffers -- megabytes per channel at
     * the larger sizes -- for every such change over the life of the session. Only the entry just
     * stored can still be looked up for this material, so the older ones are unreachable. Any
     * stroke still sampling one holds it alive through its own `shared_ptr`. */
    bake_cache().remove_if([&](auto item) {
      return item.key.material_session_uid == job.key.material_session_uid &&
             !(item.key == job.key);
    });
    bake_cache_trim_to_budget(job.key);
  }

  /* Frees the bake material, its embedded tree, the scene and the quad. */
  BKE_main_free(bake_main);
}

/**
 * Runs on the main thread once the job has finished. A Shape material source re-resolves on the
 * brush notifier -- the same channel the layer bake uses -- so both editors'
 * #ED_paint_shape_brush_update hook picks up the finished bake.
 */
static void material_bake_end(void * /*customdata*/)
{
  WM_main_add_notifier(NC_BRUSH | NA_EDITED, nullptr);
}

static void material_bake_free(void *customdata)
{
  MaterialBakeJob *job = static_cast<MaterialBakeJob *>(customdata);
  if (job->material_copy != nullptr) {
    /* The job never ran, so the copy never reached a Main of its own. */
    BKE_id_free(nullptr, &job->material_copy->id);
  }
  {
    std::lock_guard lock(g_bake_cache_mutex);
    bake_pending().remove(job->key);
  }
  MEM_delete(job);
}

/**
 * Shared body of both #material_source_bake_ensure overloads. \a win may be null; the job system
 * only uses it to route progress reporting.
 */
static void material_source_bake_ensure_impl(wmWindowManager &wm,
                                             wmWindow *win,
                                             Material &ma,
                                             const int resolution)
{
  if (resolution <= 0 || ma.nodetree == nullptr) {
    return;
  }
  const BakeCacheKey key = bake_cache_key(ma, resolution);
  {
    std::lock_guard lock(g_bake_cache_mutex);
    const BakeCacheEntry *cached = bake_cache().lookup_ptr(key);
    /* A stale entry still answers lookups, but its inputs have moved on, so it has to be rebaked
     * rather than treated as a hit. */
    if ((cached != nullptr && !cached->stale) || !bake_pending().add(key)) {
      return;
    }
  }

  if (win == nullptr) {
    /* A job is ended by the event loop, which background mode has none of: it would never hand its
     * result over. Skip, like the heavy bake paths do, and let a foreground call ask again. */
    std::lock_guard lock(g_bake_cache_mutex);
    bake_pending().remove(key);
    return;
  }

  wmJob *wm_job = WM_jobs_get(&wm,
                              win,
                              &ma,
                              "Baking material source...",
                              WM_JOB_EXCL_RENDER,
                              WM_JOB_TYPE_MATERIAL_SOURCE_BAKE);
  MaterialBakeJob *job = MEM_new<MaterialBakeJob>(__func__);
  job->key = key;
  job->resolution = resolution;
  /* Copied here, on the main thread, so the worker never reads a material being edited. Localizing
   * also copies every nested group tree, which is what makes the AOV routing safe: it rewires the
   * copies and never the node groups the user owns. */
  job->material_copy = id_cast<Material *>(BKE_id_copy_ex(
      nullptr,
      &ma.id,
      nullptr,
      LIB_ID_CREATE_LOCAL | LIB_ID_COPY_LOCALIZE | LIB_ID_COPY_NO_ANIMDATA));

  WM_jobs_customdata_set(wm_job, job, material_bake_free);
  WM_jobs_timer(wm_job, 0.2, NC_MATERIAL, NC_MATERIAL);
  WM_jobs_callbacks(wm_job, material_bake_startjob, nullptr, nullptr, material_bake_end);
  WM_jobs_start(&wm, wm_job);
}

void material_source_bake_ensure(const bContext &C, Material &ma, const int resolution)
{
  wmWindowManager *wm = CTX_wm_manager(&C);
  if (wm == nullptr) {
    return;
  }
  material_source_bake_ensure_impl(*wm, CTX_wm_window(&C), ma, resolution);
}

void material_source_bake_ensure(Main &bmain, Material &ma, const int resolution)
{
  /* Reached from an RNA update, which has no #bContext. Any window will do: the job is keyed on
   * the material, not on where the change came from. */
  wmWindowManager *wm = static_cast<wmWindowManager *>(bmain.wm.first);
  if (wm == nullptr) {
    return;
  }
  material_source_bake_ensure_impl(
      *wm, static_cast<wmWindow *>(wm->windows.first), ma, resolution);
}

/** \} */


/* -------------------------------------------------------------------- */
/** \name Material to Images
 *
 * The same render as above, delivered into #Image data-blocks the user owns instead of into the
 * session cache. Everything that touches an #Image runs on the main thread: the worker only
 * renders, and the buffers it produces are written back from the completion callback.
 * \{ */

struct MaterialBakeImagesJob {
  /** Localized copy of the source material, made on the main thread. Owned until the job runs. */
  Material *material_copy = nullptr;
  /** Parallel arrays: the target for #channels[i] is the image with #target_session_uids[i]. */
  Vector<uint32_t> target_session_uids;
  Vector<eMaterialPaintChannel> channels;
  /**
   * Parallel to #channels: the target carries no #ImageMaterialSource link and belongs to the
   * caller, so the landing only writes its pixels and never touches the link or the cleanup that
   * releases a bake's own images.
   */
  Vector<bool> detached;
  /**
   * The UDIM tiles the bake covers, one render each. A row bake takes the owner stack's tile list
   * (#BKE_paint_layers_stack_tiles_collect); every other bake covers the base square alone, which
   * the single base tile number stands for.
   */
  Vector<int> tiles;
  /** Rendered buffers, one per tile of #tiles, holding one per entry of #channels. Owned. */
  Vector<Vector<ImBuf *>> rendered_tiles;
  int size = 0;
  /** Node-tree hash the targets carry once this bake lands. */
  uint64_t baked_hash = 0;
  uint32_t material_session_uid = 0;
  /**
   * A source-graph cache bake: the landing wires the targets into the material and stamps
   * #source_hash_at_start, and no per-image link takes part.
   */
  bool source_graph = false;
  /** The channel-graph hash at the start, what #Material::paint_layers_source_hash reads once
   * this bake lands; an edit since then keeps the material stale (the landing re-derives). */
  uint64_t source_hash_at_start = 0;
  /** The Material row of a layered material the maps are for, told how the render ended. */
  MaterialBakeRowLink row;
  /** The owner the `wmJob` of this render is keyed on, excluded when its free callback settles. */
  const void *wm_owner = nullptr;
  /** The `wmJob` type this render runs as; the free callback settles against the same type. */
  int wm_job_type = 0;
  /** Print the Height map beside the channels (#bake_channel_requests_build's include_height). */
  bool include_height = false;
  /** Disconnect the owned Bump's Height input in the copy, so Normal bakes without the relief. */
  bool normal_excludes_height = false;
  /** A freeze bake; #material_bake_job_is_freeze answers it to a kill predicate. */
  bool freeze_targets = false;
  /**
   * The `wmJob` this render runs in, so its end callback can read the user's stop flag. Null for a
   * blocking bake, which has no job and reports a stop through its own worker status.
   */
  wmJob *wm_job = nullptr;
  /**
   * The user stopped this bake (a progress-bar stop, or #G.is_break) rather than it failing. Told
   * to the caller so a freeze can abort quietly instead of retrying the same work on the CPU.
   */
  bool cancelled = false;
  /** Told to the caller once, on the main thread, how the render ended. */
  MaterialBakeToImagesDoneFn on_finished = nullptr;
  void *on_finished_user_data = nullptr;
  /** The verdict of #material_bake_images_land, kept so a free before the end job can report it. */
  bool landed = false;
  /** Guards #on_finished against a second report, from the end job or the free callback. */
  bool done_notified = false;
  /**
   * The surface a per-object bake renders through, copied on the main thread so the worker never
   * reads a snapshot the caller may drop. Empty when #has_surface is false.
   */
  PaintMaterialCompositeSurface surface;
  bool has_surface = false;
  /** The tile the surface's proxy UVs span; #job.tiles holds the image tile the pixels land in. */
  int uv_tile = PAINT_TILE_NUMBER_BASE;
};

/**
 * The Material rows with a render in flight, by marker, and the state each started from. A scene
 * update asks again for a row that is not current yet; while a render of this very state runs the
 * answer is to wait, or the render would be restarted by every redraw and never end. Main thread
 * only: the starter and the free callback both run there.
 */
struct RowRenderState {
  uint32_t hash[2] = {};
  uint32_t source_hash[2] = {};
  /** A preview and the render at the row's own size are different renders of one state. */
  int preview_side = 0;

  bool operator==(const RowRenderState &other) const
  {
    return hash[0] == other.hash[0] && hash[1] == other.hash[1] &&
           source_hash[0] == other.source_hash[0] && source_hash[1] == other.source_hash[1] &&
           preview_side == other.preview_side;
  }
};

static Map<UUID, RowRenderState> &row_renders_in_flight()
{
  static Map<UUID, RowRenderState> map;
  return map;
}

static RowRenderState row_render_state(const MaterialBakeRowLink &row)
{
  RowRenderState state;
  state.hash[0] = row.hash[0];
  state.hash[1] = row.hash[1];
  state.source_hash[0] = row.source_hash[0];
  state.source_hash[1] = row.source_hash[1];
  state.preview_side = row.preview_side;
  return state;
}

static int bake_size_clamp(const int size)
{
  /* A float RGBA map of 8192^2 is already 1 GiB per channel. */
  return std::clamp(size, 16, 8192);
}

/** Whether \a channel holds color rather than data, which decides its colorspace. */
static bool bake_channel_is_color(const eMaterialPaintChannel channel)
{
  /* Descriptor-driven, so a newly added color channel (Specular Tint) bakes in the right
   * colorspace without every colorspace site naming it. */
  return BKE_paint_material_channel_info(channel).is_color;
}

/**
 * Bring a reused map to the colorspace its channel needs: scene linear for color, data for the
 * rest. Maps baked before the scene-linear fix carry sRGB in their float buffer, so their pixels
 * are converted to scene linear before the tag changes; otherwise only the tag is corrected.
 * A byte map is left alone: it stores its pixels in its own display colorspace, not in the
 * scene-linear space float maps use. Main thread only.
 */
void bake_target_image_normalize_colorspace(Image &image, const eMaterialPaintChannel channel)
{
  const char *wanted = IMB_colormanagement_role_colorspace_name_get(
      bake_channel_is_color(channel) ? COLOR_ROLE_SCENE_LINEAR : COLOR_ROLE_DATA);
  if (STREQ(image.colorspace_settings.name, wanted)) {
    return;
  }
  void *lock = nullptr;
  ImBuf *ibuf = BKE_image_acquire_ibuf(&image, nullptr, &lock);
  if (ibuf != nullptr && ibuf->float_data() == nullptr) {
    /* A byte map stores its pixels in its own display colorspace (the frozen channel maps do),
     * not in the scene-linear space above: leave both the pixels and the tag as they are. */
    BKE_image_release_ibuf(&image, ibuf, lock);
    return;
  }
  if (ibuf != nullptr && ibuf->float_data() != nullptr) {
    const ColorSpace *from = ibuf->float_buffer.colorspace;
    if (from != nullptr && !IMB_colormanagement_space_is_data(from) &&
        !IMB_colormanagement_space_is_scene_linear(from))
    {
      IMB_colormanagement_colorspace_to_scene_linear(
          ibuf->float_data_for_write(), ibuf->x, ibuf->y, 4, from, false);
      ibuf->userflags |= IB_DISPLAY_BUFFER_INVALID;
      BKE_image_mark_dirty(&image, ibuf);
    }
    /* Keep the cached buffer's own colorspace in step with the tag; the pair disagreeing is the
     * exact state the fix has to clear, and a stale pointer would keep the buffer on the old
     * space even though `colorspace_settings` now says otherwise. */
    IMB_colormanagement_assign_float_colorspace(ibuf, wanted);
  }
  BKE_image_release_ibuf(&image, ibuf, lock);
  STRNCPY(image.colorspace_settings.name, wanted);
  BKE_image_partial_update_mark_full_update(&image);
  BKE_image_free_gputextures(&image);
}

/** The target #Image linked to (\a material, \a channel), or null when there is none. */
static Image *bake_target_image_find(Main &bmain,
                                     const Material &material,
                                     const eMaterialPaintChannel channel)
{
  for (Image &image : bmain.images) {
    ImageMaterialSource source;
    if (!BKE_image_material_source_get(image, source)) {
      continue;
    }
    if (source.material == &material && source.channel == int(channel)) {
      return &image;
    }
  }
  return nullptr;
}

static BakeTargetKind bake_target_kind(const bool source_cache, const bool placeholder)
{
  if (source_cache) {
    return placeholder ? BakeTargetKind::SourceCachePlaceholder : BakeTargetKind::SourceCache;
  }
  return placeholder ? BakeTargetKind::Placeholder : BakeTargetKind::Row;
}

/** Create one target image and link it back to \a material. Main thread only. A \a tiled image is
 * the UDIM one a per-tile bake writes into: it carries the base tile only, and each further tile is
 * generated at its write's side (see #bake_target_image_write_back). */
Image *bake_target_image_create(Main &bmain,
                                Material &material,
                                const eMaterialPaintChannel channel,
                                const int size,
                                const char *layer_id,
                                const uint64_t current_hash,
                                const BakeTargetKind kind,
                                const bool tiled)
{
  const bool placeholder = ELEM(
      kind, BakeTargetKind::Placeholder, BakeTargetKind::SourceCachePlaceholder);
  const bool source_cache = ELEM(
      kind, BakeTargetKind::SourceCache, BakeTargetKind::SourceCachePlaceholder);
  const MaterialPaintChannelInfo &info = BKE_paint_material_channels()[channel];
  char name[MAX_ID_NAME - 2];
  if (source_cache) {
    SNPRINTF(name, "%s %s Source", material.id.name + 2, info.ui_name);
  }
  else {
    SNPRINTF(name, "%s %s Bake", material.id.name + 2, info.ui_name);
  }

  const bool is_color = bake_channel_is_color(channel);
  const float color[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  /* A placeholder skips the big pixel allocation on the main thread: the render's own buffer is
   * handed to the image when the job ends. `link.bake_size` below still records the real size. */
  const int buffer_size = placeholder ? 1 : size;
  Image *image = BKE_image_add_generated(&bmain,
                                         buffer_size,
                                         buffer_size,
                                         name,
                                         32,
                                         /*floatbuf=*/true,
                                         IMA_GENTYPE_BLANK,
                                         color,
                                         /*stereo3d=*/false,
                                         /*is_data=*/!is_color,
                                         tiled);
  if (image == nullptr) {
    return nullptr;
  }
  /* The bake of a source material is the stack's own map, so the browsers hide it like every other
   * map the stack owns. */
  BKE_paint_layers_image_mark_internal(*image);
  /* The map is a float buffer holding scene-linear pixels, so its colorspace has to say so: the
   * shader path uploads a float buffer raw and never decodes a display space from it (see the
   * FloatBufferCache assertion that a float buffer be scene linear or data). Declaring a color map
   * sRGB instead made the write below encode every pixel, which the shader then read as if it were
   * already linear, and the baked color came out lighter than the live material. Data stays data. */
  STRNCPY(image->colorspace_settings.name,
          IMB_colormanagement_role_colorspace_name_get(is_color ? COLOR_ROLE_SCENE_LINEAR :
                                                                  COLOR_ROLE_DATA));

  if (source_cache) {
    /* No bake link and no row stamp: the material's #paint_layers_source_images array is the only
     * owner, the stored hash the only claim, and the internal flag the only advertisement. */
    return image;
  }

  BLI_uuid_parse_string(&image->paint_layer_id, layer_id);
  image->paint_layer_channel = int(channel);

  ImageMaterialSource link;
  link.material = &material;
  link.channel = int(channel);
  /* Not "successfully baked" yet: the completion callback writes the real hash once pixels land.
   * A placeholder gets a hash that cannot match, so a cancelled or failed bake leaves the 1x1 map
   * stale (and picked up by a re-bake) rather than claiming to match the material. */
  link.node_tree_hash = placeholder ? ~current_hash : current_hash;
  link.bake_size = size;
  BKE_image_material_source_set(*image, link);
  return image;
}

/** True for the 1x1 stand-in created by #bake_target_image_create before the bake has landed. */
static bool bake_target_image_is_placeholder(const Image &image)
{
  int image_w = 0;
  int image_h = 0;
  BKE_image_get_size(const_cast<Image *>(&image), nullptr, &image_w, &image_h);
  return image_w == 1 && image_h == 1;
}

/**
 * Make sure \a image's tile \a tile_number exists and holds a buffer at \a width x \a height: a
 * tile the image does not have yet is added and generated like the base one, and the 1x1 base of
 * a placeholder target (\a placeholder_base) is regenerated at the real side the first write asks
 * for. The gen type, flag and colour always come from the base tile, so the tile a bake lands in
 * reads back exactly like the map it belongs to. False when the tile could not be made.
 */
static bool bake_target_image_tile_ensure(Image &image,
                                          const int tile_number,
                                          const int width,
                                          const int height,
                                          const bool placeholder_base)
{
  if (image.source != IMA_SRC_TILED) {
    return false;
  }
  ImageTile *tile = BKE_image_get_tile(&image, tile_number);
  if (tile == nullptr) {
    /* Generated at the render's side, so the first write has a buffer of the right size. */
    return BKE_paint_layers_map_coverage_tile_ensure(image, tile_number, width, height);
  }
  /* The 1x1 base a placeholder target starts with is regenerated at the render's side; a real
   * tile keeps its own side, and a smaller render is scaled into it by the write below. */
  if (placeholder_base && tile_number == PAINT_TILE_NUMBER_BASE && (width > 1 || height > 1)) {
    tile->gen_x = width;
    tile->gen_y = height;
    if (!BKE_image_fill_tile(&image, tile)) {
      BKE_image_remove_tile(&image, tile);
      return false;
    }
  }
  return true;
}

/** Whether \a colorspace stores scene-linear pixels encoded: a display space such as sRGB does,
 * data and the working space do not. A null space leaves the values as they are. */
static bool bake_target_colorspace_needs_encode(const ColorSpace *colorspace)
{
  return colorspace != nullptr && !IMB_colormanagement_space_is_data(colorspace) &&
         !IMB_colormanagement_space_is_scene_linear(colorspace);
}

/**
 * Quantize a scene-linear float buffer into \a dst's bytes, encoding into \a colorspace first when
 * that space stores encoded values (sRGB for a color target; data for a scalar one).
 *
 * Converted a chunk at a time rather than through a single copy: an 8K map would otherwise need a
 * second float buffer of a gigabyte on top of the render's own.
 */
static void bake_target_byte_from_scene_linear(uchar *dst,
                                               const float *src,
                                               const int64_t texel_num,
                                               const ColorSpace *colorspace)
{
  static constexpr int64_t chunk_texels = 2048;
  const bool encode = bake_target_colorspace_needs_encode(colorspace);
  float chunk[chunk_texels * 4];
  for (int64_t start = 0; start < texel_num; start += chunk_texels) {
    const int64_t count = std::min(chunk_texels, texel_num - start);
    memcpy(chunk, src + start * 4, size_t(count) * 4 * sizeof(float));
    if (encode) {
      IMB_colormanagement_scene_linear_to_colorspace(chunk, int(count), 1, 4, colorspace);
    }
    /* The destination is straight, so the source alpha is not treated as premultiplied. */
    IMB_buffer_byte_from_float(dst + start * 4, chunk, 4, 0.0f, false, int(count), 1, int(count));
  }
}

/** Fill \a image with a single color. Main thread only. A tiled target gets one tile per entry of
 * \a tiles, each generated at \a size: the constant is what the channel shows everywhere, so a
 * tile the bake never renders still reads the value rather than nothing. */
static void bake_target_image_fill_constant(Image &image,
                                            const float4 &value,
                                            const Span<int> tiles,
                                            const int size)
{
  /* A placeholder's 1x1 base is regenerated at \a size by the tile ensure below; a real target
   * keeps its tiles as they are. */
  const bool placeholder_base = bake_target_image_is_placeholder(image);
  const ColorSpace *colorspace = (image.colorspace_settings.name[0] != '\0') ?
                                     IMB_colormanagement_space_get_named(
                                         image.colorspace_settings.name) :
                                     nullptr;
  /* The constant is scene linear; a byte target stores it in the image's own colorspace. Encoded
   * once, since every texel gets the same value. */
  float encoded[4];
  copy_v4_v4(encoded, value);
  if (bake_target_colorspace_needs_encode(colorspace)) {
    IMB_colormanagement_scene_linear_to_colorspace(encoded, 1, 1, 4, colorspace);
  }
  const uchar byte_value[4] = {
      uchar(std::clamp(encoded[0], 0.0f, 1.0f) * 255.0f + 0.5f),
      uchar(std::clamp(encoded[1], 0.0f, 1.0f) * 255.0f + 0.5f),
      uchar(std::clamp(encoded[2], 0.0f, 1.0f) * 255.0f + 0.5f),
      uchar(std::clamp(encoded[3], 0.0f, 1.0f) * 255.0f + 0.5f)};
  for (const int tile_number : tiles) {
    const bool tiled = image.source == IMA_SRC_TILED;
    if (tiled && !bake_target_image_tile_ensure(image, tile_number, size, size, placeholder_base))
    {
      continue;
    }
    ImageUser tile_user;
    ImageUser *tile_user_ptr = nullptr;
    if (tiled) {
      BKE_imageuser_default(&tile_user);
      tile_user.tile = tile_number;
      tile_user_ptr = &tile_user;
    }
    ImageTileBufferScope buffer(image, tile_user_ptr);
    if (buffer != nullptr && buffer->float_data() != nullptr) {
      float *dst = buffer->float_data_for_write();
      const int64_t texel_num = int64_t(buffer->x) * buffer->y;
      for (const int64_t texel : IndexRange(texel_num)) {
        dst[texel * 4 + 0] = value.x;
        dst[texel * 4 + 1] = value.y;
        dst[texel * 4 + 2] = value.z;
        dst[texel * 4 + 3] = value.w;
      }
      /* The target is scene linear (color) or data, and the constant is already in that space, so
       * there is nothing to convert. */
      buffer->userflags |= IB_DISPLAY_BUFFER_INVALID;
      BKE_image_mark_dirty(&image, buffer.get());
    }
    else if (buffer != nullptr && buffer->byte_data() != nullptr) {
      /* A byte target holds the constant in its own colorspace, as #paint_layers_image_fill does
       * for the maps the stack creates. */
      uchar *dst = buffer->byte_data_for_write();
      const int64_t texel_num = int64_t(buffer->x) * buffer->y;
      for (const int64_t texel : IndexRange(texel_num)) {
        dst[texel * 4 + 0] = byte_value[0];
        dst[texel * 4 + 1] = byte_value[1];
        dst[texel * 4 + 2] = byte_value[2];
        dst[texel * 4 + 3] = byte_value[3];
      }
      buffer->userflags |= IB_DISPLAY_BUFFER_INVALID;
      BKE_image_mark_dirty(&image, buffer.get());
    }
  }
  BKE_image_partial_update_mark_full_update(&image);
  BKE_image_free_gputextures(&image);
  WM_main_add_notifier(NC_IMAGE | NA_EDITED, &image);
}

/** Write one rendered buffer into its target image: into the tile \a tile_number names for a tiled
 * image, into the one buffer of a plain one. Main thread only. */
void bake_target_image_write_back(Image &image, const ImBuf &rendered, const int tile_number)
{
  /* The tile the write lands in has to exist at the render's side first: a tile that does not
   * exist yet is generated here, and so is the placeholder base a fresh target starts with. */
  const bool tiled = image.source == IMA_SRC_TILED;
  if (tiled) {
    if (!bake_target_image_tile_ensure(
            image, tile_number, rendered.x, rendered.y, bake_target_image_is_placeholder(image)))
    {
      return;
    }
  }
  ImageUser tile_user;
  ImageUser *tile_user_ptr = nullptr;
  if (tiled) {
    /* The tile user is a tiled image's business: a plain image has the one buffer, and no tile to
     * name for it. */
    BKE_imageuser_default(&tile_user);
    tile_user.tile = tile_number;
    tile_user_ptr = &tile_user;
  }
  ImageTileBufferScope buffer(image, tile_user_ptr);
  if (buffer != nullptr && buffer->float_data() != nullptr) {
    /* The render is square and matches the requested size, but the target may have been resized
     * by the user since it was created. */
    const ImBuf *source = &rendered;
    ImBuf *scaled = nullptr;
    if (rendered.x != buffer->x || rendered.y != buffer->y) {
      /* Box is bilinear when scaling up, which is what a preview smaller than its map needs. */
      scaled = IMB_scale_into_new(&rendered, buffer->x, buffer->y, IMBScaleFilter::Box, false);
      source = scaled;
    }
    if (source != nullptr && source->float_data() != nullptr) {
      float *dst = buffer->float_data_for_write();
      const int64_t texel_num = int64_t(buffer->x) * buffer->y;
      memcpy(dst, source->float_data(), size_t(texel_num) * 4 * sizeof(float));
      /* The render delivers scene-linear pixels and the target is scene linear (color) or data,
       * so the pixels go in unchanged. */
      buffer->userflags |= IB_DISPLAY_BUFFER_INVALID;
      BKE_image_mark_dirty(&image, buffer.get());
    }
    if (scaled != nullptr) {
      IMB_freeImBuf(scaled);
    }
  }
  else if (buffer != nullptr && buffer->byte_data() != nullptr) {
    /* A byte target holds its pixels in the image's own colorspace, while the render delivers
     * scene linear: the write quantizes through that space instead of copying floats. */
    const ImBuf *source = &rendered;
    ImBuf *scaled = nullptr;
    if (rendered.x != buffer->x || rendered.y != buffer->y) {
      scaled = IMB_scale_into_new(&rendered, buffer->x, buffer->y, IMBScaleFilter::Box, false);
      source = scaled;
    }
    if (source != nullptr && source->float_data() != nullptr) {
      const ColorSpace *colorspace = (image.colorspace_settings.name[0] != '\0') ?
                                         IMB_colormanagement_space_get_named(
                                             image.colorspace_settings.name) :
                                         nullptr;
      const int64_t texel_num = int64_t(buffer->x) * buffer->y;
      bake_target_byte_from_scene_linear(
          buffer->byte_data_for_write(), source->float_data(), texel_num, colorspace);
      buffer->userflags |= IB_DISPLAY_BUFFER_INVALID;
      BKE_image_mark_dirty(&image, buffer.get());
    }
    if (scaled != nullptr) {
      IMB_freeImBuf(scaled);
    }
  }
  BKE_image_partial_update_mark_full_update(&image);
  BKE_image_free_gputextures(&image);
  WM_main_add_notifier(NC_IMAGE | NA_EDITED, &image);
  WM_main_add_notifier(NC_IMAGE | ND_DISPLAY, &image);
}

/**
 * Give \a image the render buffer itself instead of copying it into the image's own buffer.
 * Takes over \a rendered (it is null afterwards) and returns true on success; on false nothing was
 * touched and the caller keeps ownership and falls back to #bake_target_image_write_back.
 * Only valid when the image is a 1x1 placeholder or already has the render's size, or when
 * \a replace_size says the render's size is the one the image is to have. Main thread only.
 */
static bool bake_target_image_adopt(Image &image,
                                    ImBuf *&rendered,
                                    const eMaterialPaintChannel channel,
                                    const bool replace_size)
{
  if (rendered == nullptr || rendered->float_data() == nullptr) {
    return false;
  }
  int image_w = 0;
  int image_h = 0;
  BKE_image_get_size(&image, nullptr, &image_w, &image_h);
  if (!replace_size && !bake_target_image_is_placeholder(image) &&
      (image_w != rendered->x || image_h != rendered->y))
  {
    return false;
  }
  /* A byte target stores its pixels in its own display colorspace, which the render's scene-linear
   * float buffer is not: such a target takes #bake_target_image_write_back's conversion instead of
   * the buffer itself. */
  {
    void *lock = nullptr;
    ImBuf *target_buffer = BKE_image_acquire_ibuf(&image, nullptr, &lock);
    const bool byte_target = target_buffer != nullptr && target_buffer->float_data() == nullptr;
    BKE_image_release_ibuf(&image, target_buffer, lock);
    if (byte_target) {
      return false;
    }
  }
  const char *wanted = IMB_colormanagement_role_colorspace_name_get(
      bake_channel_is_color(channel) ? COLOR_ROLE_SCENE_LINEAR : COLOR_ROLE_DATA);
  /* The render delivers scene-linear pixels; tag the buffer with the channel's space first because
   * #BKE_image_replace_imbuf derives the image's colorspace from the buffer. */
  IMB_colormanagement_assign_float_colorspace(rendered, wanted);
  rendered->userflags |= IB_DISPLAY_BUFFER_INVALID;

  /* Bake maps are generated images of the legacy UV_TEST type (which the GPU premultiplication rule
   * relies on), but #BKE_image_replace_imbuf asserts on that type; swap it only for the call. */
  const auto original_type = image.type;
  image.type = IMA_TYPE_IMAGE;
  BKE_image_replace_imbuf(&image, rendered);
  image.type = original_type;
  /* #BKE_image_replace_imbuf may overwrite the tag with whatever the buffer carried. */
  STRNCPY(image.colorspace_settings.name, wanted);
  /* The image cache took its own reference, so the job's one is released; the cache now owns the
   * pixels and #material_bake_images_free must not free them again. */
  IMB_freeImBuf(rendered);
  rendered = nullptr;

  BKE_image_partial_update_mark_full_update(&image);
  BKE_image_free_gputextures(&image);
  WM_main_add_notifier(NC_IMAGE | NA_EDITED, &image);
  WM_main_add_notifier(NC_IMAGE | ND_DISPLAY, &image);
  return true;
}

static void material_bake_images_startjob(void *customdata, wmJobWorkerStatus *worker_status)
{
  MaterialBakeImagesJob &job = *static_cast<MaterialBakeImagesJob *>(customdata);
  if (job.material_copy == nullptr) {
    return;
  }
  if ((worker_status != nullptr && worker_status->stop) || G.is_break) {
    /* Stopped before the render started: report it as the user's cancel, not a failed bake. */
    job.cancelled = true;
    return;
  }

  Main *bake_main = BKE_main_new();
  BKE_libblock_management_main_add(bake_main, job.material_copy);
  Material &bake_material = *job.material_copy;
  job.material_copy = nullptr;

  if (bake_material.nodetree == nullptr) {
    BKE_main_free(bake_main);
    return;
  }
  BKE_ntree_update_after_single_tree_change(*bake_main, *bake_material.nodetree);

  /* A per-object bake renders through a proxy of the surface: the material copy's coordinate
   * sources are retargeted to the proxy's attributes, then the proxy mesh is built in this job's
   * own Main. The surface itself was copied on the main thread, so nothing here reads a snapshot
   * its owner may have dropped. */
  Mesh *domain_mesh = nullptr;
  if (job.has_surface) {
    /* The proxy's UV square is built from the surface's tile; #uv_tile only splits progress. */
    BLI_assert(job.uv_tile == job.surface.tile_number);
    if (!bake_surface_coordinates_retarget(*bake_main, bake_material)) {
      /* A coordinate the proxy cannot carry (Camera, Reflection, Window): the bake cannot be
       * faithful, so it lands nothing and the caller stays on the CPU path. */
      BKE_main_free(bake_main);
      return;
    }
    domain_mesh = bake_surface_proxy_mesh(*bake_main, job.surface);
    if (domain_mesh == nullptr) {
      /* An empty surface, or one above #BAKE_SURFACE_PROXY_MAX_SIDE. */
      BKE_main_free(bake_main);
      return;
    }
  }

  Vector<BakeSocketRequest> requests;
  Vector<int> request_channels;
  bool baked;
  if (job.source_graph) {
    baked = bake_source_graph_requests_build(bake_material, job.channels, requests, request_channels);
  }
  else {
    const MaterialSourceResolve resolve = BKE_paint_material_source_resolve(&bake_material);
    baked = bake_channel_requests_build(bake_material,
                                        resolve,
                                        /*include_image_resolution=*/true,
                                        requests,
                                        request_channels,
                                        job.include_height);
    /* The builder answers for every renderable channel of the material; this job asked for a
     * subset, and rendering the rest would only cost time. The source-graph builder already
     * answers exactly what was asked. */
    for (int64_t request_index = requests.size() - 1; request_index >= 0; request_index--) {
      if (!job.channels.contains(eMaterialPaintChannel(request_channels[request_index]))) {
        requests.remove(request_index);
        request_channels.remove(request_index);
      }
    }
  }
  /* The "Normal without relief" option is applied after the resolve (which must still see the
   * linked Bump to answer Baked) and after the requests are built (the Height map is printed from
   * the Bump's Height input, so unlinking it earlier would silently drop that target). Only the
   * render sees the disconnected graph, and the copy is the job's own: the user's tree is never
   * touched. */
  if (job.normal_excludes_height) {
    bake_material_height_disconnect(*bake_main, bake_material);
  }
  if (requests.is_empty()) {
    baked = false;
  }
  if (baked && worker_status != nullptr && worker_status->stop) {
    job.cancelled = true;
    BKE_main_free(bake_main);
    return;
  }

  if (job.tiles.is_empty()) {
    /* Every job covers at least the base square: a starter that found no stack tiles (a source
     * cache bake, a plain Bake to Images) renders it plain. */
    job.tiles.append(PAINT_TILE_NUMBER_BASE);
  }
  job.rendered_tiles.reinitialize(job.tiles.size());
  for (Vector<ImBuf *> &tile_images : job.rendered_tiles) {
    tile_images.resize(job.channels.size(), nullptr);
  }

  Vector<Vector<ImBuf *>> request_images_per_tile;
  if (baked) {
    const int tiles_num = job.tiles.size();
    request_images_per_tile.resize(tiles_num);
    const bool attached = bake_requests_attach(*bake_main, *bake_material.nodetree, requests);
    if (worker_status != nullptr) {
      worker_status->progress = BAKE_PROGRESS_ATTACHED;
      worker_status->do_update = true;
    }
    /* A failed attach leaves nothing to render, as it did before the bake went per tile. */
    baked = attached;
    /* One render per tile, each over its own UV square: the same scene and the same AOV routing,
     * so the tiles of a UDIM bake cost one EEVEE pass each. */
    for (const int tile_index : IndexRange(tiles_num)) {
      if (!baked || (worker_status != nullptr && worker_status->stop)) {
        baked = false;
        break;
      }
      request_images_per_tile[tile_index].resize(requests.size(), nullptr);
      /* A surface bake has one render, whose UV square is the surface's own tile; every other
       * bake takes the tile of its list. */
      const int render_tile = job.has_surface ? job.uv_tile : job.tiles[tile_index];
      baked = bake_requests_render(*bake_main,
                                   bake_material,
                                   job.size,
                                   requests,
                                   request_images_per_tile[tile_index],
                                   worker_status,
                                   BakeRenderTile{render_tile, tile_index, tiles_num},
                                   domain_mesh);
      if (!baked) {
        break;
      }
    }
    if (worker_status != nullptr) {
      worker_status->progress = BAKE_PROGRESS_RENDERED;
      worker_status->do_update = true;
    }
  }
  if (baked) {
    for (const int tile_index : request_images_per_tile.index_range()) {
      for (const int request_index : requests.index_range()) {
        const int64_t channel_index = job.channels.first_index_of_try(
            eMaterialPaintChannel(request_channels[request_index]));
        if (channel_index < 0) {
          IMB_freeImBuf(request_images_per_tile[tile_index][request_index]);
          continue;
        }
        job.rendered_tiles[tile_index][channel_index] = request_images_per_tile[tile_index]
                                                           [request_index];
      }
    }
  }
  else {
    for (const Vector<ImBuf *> &tile_images : request_images_per_tile) {
      for (ImBuf *ibuf : tile_images) {
        if (ibuf != nullptr) {
          IMB_freeImBuf(ibuf);
        }
      }
    }
  }

  if ((worker_status != nullptr && worker_status->stop) || G.is_break) {
    /* The render loop broke on a user stop (or a break arrived just after it): remember it so the
     * end callback does not read the missing pixels as a failed stack. */
    job.cancelled = true;
  }

  BKE_main_free(bake_main);
}

/**
 * Land a source-graph cache bake: the rendered buffers go into the material's cache images, and --
 * only when every channel the bake was asked for rendered -- the stored hash becomes the one the
 * bake started from. A channel that failed to render leaves the claim unstamped, so the
 * re-validation keeps the material stale instead of reading freshness over pixels that never
 * arrived; the bake's failure memory keeps the auto path from retrying the same graph. An edit
 * since the start shows up as a mismatch in the re-validation either way. Runs on the main thread,
 * once the worker is done.
 *
 * \return whether every channel the bake was asked for landed.
 */
static bool material_source_cache_land(MaterialBakeImagesJob &job, Main &bmain)
{
  Material *ma = material_by_session_uid(bmain, job.material_session_uid);
  if (ma == nullptr) {
    /* The material went away; the created targets are orphans with no user and no fake user, and
     * the next purge takes them. */
    return false;
  }
  Vector<PaintLayersSourceCacheLandedChannel> landed;
  for (const int i : job.channels.index_range()) {
    /* A source-graph cache bake covers the base square alone, so its buffers sit in the one tile. */
    ImBuf *rendered = (job.rendered_tiles.is_empty() || job.rendered_tiles[0].is_empty()) ?
                          nullptr :
                          job.rendered_tiles[0][i];
    if (rendered == nullptr || rendered->float_data() == nullptr) {
      /* A channel that failed to render (a cancelled job included) lands nothing: its claim part
       * is left to the next bake, its old pixels or the constant are what the CPU serves meanwhile
       * (the stale mark stays on with the claim unstamped). */
      continue;
    }
    Image *target = image_by_session_uid(bmain, job.target_session_uids[i]);
    if (target == nullptr) {
      continue;
    }
    /* The cache is a map of the channel's value: it covers by the opacity it is laid by, never by
     * the render's alpha, so the fourth component is forced to the full coverage the chain's
     * constant bottom carries. Done on the buffer, before the adopt copies it in. */
    float *texel = rendered->float_data_for_write();
    for (const int64_t t : IndexRange(int64_t(rendered->x) * rendered->y)) {
      texel[t * 4 + 3] = 1.0f;
    }
    if (!bake_target_image_adopt(*target, rendered, job.channels[i], /*replace_size=*/true)) {
      bake_target_image_write_back(*target, *rendered);
    }
    landed.append(PaintLayersSourceCacheLandedChannel{job.channels[i], target});
  }
  if (BKE_paint_layers_source_cache_land_apply(
          *ma, job.source_hash_at_start, job.channels, landed) ==
      PaintLayersSourceCacheLandState::Partial)
  {
    BKE_paint_layers_source_cache_failure_remember(*ma, job.source_hash_at_start);
    /* The one user status a failed channel gets: the claim did not stamp, the panel reads stale,
     * and the auto path leaves this graph alone until it changes or the user asks again. */
    for (const eMaterialPaintChannel channel : job.channels) {
      const bool landed_channel = std::any_of(
          landed.begin(), landed.end(), [&](const PaintLayersSourceCacheLandedChannel &entry) {
            return entry.channel == channel;
          });
      if (!landed_channel) {
        printf("[paint-layers source cache] channel %s did not render; the cache stays stale\n",
               IFACE_(BKE_paint_material_channel_info(channel).ui_name));
      }
    }
  }
  WM_main_add_notifier(NC_MATERIAL | ND_SHADING, &ma->id);
  /* An edit that landed while the bake was in flight (or a channel that failed to) leaves the
   * mark on with nothing scheduled to serve it; the next bake is armed here. */
  paint_layers_source_cache_landing_rearm(*ma);
  return landed.size() == job.channels.size();
}

/**
 * Publish the rendered buffers into their targets. Runs on the main thread once the worker is
 * done, which is what makes it safe to touch real #Image data-blocks at all.
 */
/**
 * Land one rendered tile of a bake into \a target: the whole-buffer adopt of a plain single-tile
 * target, or the write into \a tile_number's own tile (the base square of a tiled single-tile
 * bake, the rendered tile of a UDIM one -- the tile generated at the render's side when the target
 * does not have it yet). The pixels are copied rather than adopted on the write paths, since a
 * tiled image's buffer is the tile's, not the image's own. \a rendered is taken over only by the
 * adopt path; the job frees it otherwise.
 */
static void bake_target_land_tile(Image &target,
                                  ImBuf *&rendered,
                                  const eMaterialPaintChannel channel,
                                  const int tile_number,
                                  const bool single_tile,
                                  const bool replace_size)
{
  if (single_tile && target.source != IMA_SRC_TILED) {
    /* A render at the row's own size replaces the buffer of a map a preview left at another
     * size; a preview is scaled into whatever the map is. */
    if (!bake_target_image_adopt(target, rendered, channel, replace_size)) {
      bake_target_image_write_back(target, *rendered);
    }
    return;
  }
  bake_target_image_write_back(target, *rendered, tile_number);
}

/**
 * Publish the rendered buffers into their targets. Runs on the main thread once the worker is done,
 * which is what makes it safe to touch real #Image data-blocks at all.
 *
 * \return whether every requested channel got its pixels in every tile; a refusal of the whole
 *         landing (material gone, state moved on, no target) answers false.
 */
static bool material_bake_images_land(MaterialBakeImagesJob &job)
{
  Main *bmain = G_MAIN;
  if (bmain == nullptr) {
    return false;
  }
  Material *source_material = material_by_session_uid(*bmain, job.material_session_uid);
  /* The render is of the material as it was copied. An edit since then has already started the
   * bake of the newer state; an undo since then restores both the material and the maps' link to
   * the older one, and nothing would ever start a bake to put the undone pixels right. Either way,
   * these pixels describe a state the material is no longer in.
   *
   * A source-graph cache bake lands regardless: its hash-at-start rule (the landing stamps the hash
   * the bake began from and re-derives the stale mark) is exactly the exception the rows take. */
  if (job.source_graph) {
    if (source_material != nullptr) {
      return material_source_cache_land(job, *bmain);
    }
    return false;
  }
  if (!job.row.active &&
      (source_material == nullptr ||
       material_bake_source_node_tree_hash(*source_material) != job.baked_hash))
  {
    return false;
  }
  bool all_landed = true;
  /* The base square, whatever the tile list says: a single-tile bake keeps the adopt path, which
   * hands the render's own buffer to the image instead of copying it. A target that already is a
   * UDIM image never adopts -- its buffer is the base tile's, not the image's own -- so it takes
   * the write below, at its base tile, whatever the bake covered. */
  const bool single_tile = !BKE_paint_layers_stack_is_tiled(job.tiles);
  for (const int i : job.channels.index_range()) {
    const uint32_t session_uid = job.target_session_uids[i];
    const bool detached = job.detached[i];
    Image *target = image_by_session_uid(*bmain, session_uid);
    ImageMaterialSource source;
    bool target_valid;
    if (detached) {
      /* A detached target carries no link by design, so only its presence and its size are the
       * landing's business; its pixels belong to the caller. */
      int target_w = 0;
      int target_h = 0;
      target_valid = target != nullptr;
      if (target_valid) {
        BKE_image_get_size(target, nullptr, &target_w, &target_h);
        target_valid = target_w == job.size && target_h == job.size;
      }
    }
    else {
      target_valid = target != nullptr && BKE_image_material_source_get(*target, source) &&
                     source.channel == int(job.channels[i]) && source.material != nullptr &&
                     source.material->id.session_uid == job.material_session_uid;
    }
    if (!target_valid) {
      /* A target that went away keeps its channel's pixels in the job: they are freed with it, and
       * the channel's old pixels and old hash stay what the composite serves. */
      all_landed = false;
      continue;
    }
    /* All of the channel's tiles are checked before the first one lands: a bake that rendered
     * three of its four tiles must not leave the target half-new -- its old hash would then claim
     * the mixed state is current -- so a channel with a missing tile lands nothing at all. */
    /* A job stopped before its worker ran has no rendered slots at all: nothing landed. */
    bool channel_landed = job.rendered_tiles.size() == job.tiles.size();
    for (const int tile_index : job.tiles.index_range()) {
      if (!channel_landed || job.rendered_tiles[tile_index][i] == nullptr) {
        channel_landed = false;
        break;
      }
    }
    if (!channel_landed) {
      /* A tile that failed to render (including a cancelled job, whose buffers stay empty) keeps
       * the target's old pixels and its old hash, so it stays stale and the next re-bake picks it
       * up again. The buffers stay with the job and are freed with it. */
      all_landed = false;
      continue;
    }
    const bool replace_size = job.row.active && job.row.preview_side == 0;
    for (const int tile_index : job.tiles.index_range()) {
      bake_target_land_tile(*target,
                            job.rendered_tiles[tile_index][i],
                            job.channels[i],
                            single_tile ? PAINT_TILE_NUMBER_BASE : job.tiles[tile_index],
                            single_tile,
                            replace_size);
    }
    if (!detached) {
      /* #bake_target_image_write_back only notifies NC_IMAGE, which the Image Editor listens for --
       * the 3D viewport's shading redraw does not, so a material that reads the map keeps showing
       * the placeholder until something unrelated sends NC_MATERIAL. */
      WM_main_add_notifier(NC_MATERIAL | ND_SHADING, &source.material->id);

      ImageMaterialSource link = source;
      link.node_tree_hash = job.baked_hash;
      link.bake_size = job.size;
      BKE_image_material_source_set(*target, link);
      material_bake_images_stale_remove(session_uid);
    }
    /* The pending claim is released by #material_bake_images_free, which always follows. */
  }
  if (job.row.active) {
    if (Material *owner = material_by_session_uid(*bmain, job.row.owner_session_uid)) {
      const bool took = BKE_paint_layers_material_bake_land(
          *owner, job.row.marker, job.row.hash, job.row.source_hash, all_landed, job.row.preview_side);
      if (MaterialPaintLayer *row = BKE_paint_layers_find(*owner, job.row.marker)) {
        printf("[paint-layers material row] render end: all_landed=%d took=%d\n",
               int(all_landed),
               int(took));
        BKE_paint_layers_material_row_log(*owner, *row, "after land");
      }
      WM_main_add_notifier(NC_MATERIAL | ND_SHADING, &owner->id);
    }
  }
  return all_landed;
}

/** Tell the caller the bake ended, once per job: an end job and a later free report once. */
static void material_bake_images_done_notify(MaterialBakeImagesJob &job, const bool landed)
{
  if (job.done_notified) {
    return;
  }
  job.done_notified = true;
  if (job.on_finished != nullptr) {
    job.on_finished(job.on_finished_user_data, landed, job.cancelled);
  }
}

static void material_bake_images_endjob(void *customdata)
{
  MaterialBakeImagesJob &job = *static_cast<MaterialBakeImagesJob *>(customdata);
  /* The worker records its stop from inside the thread; the job's own stop flag and a break that
   * arrived after it last looked cover the rest. Read before notifying, which is what the caller
   * uses to tell a cancel from a failure. */
  job.cancelled |= (job.wm_job != nullptr && WM_jobs_stop_flag(job.wm_job) != nullptr &&
                    *WM_jobs_stop_flag(job.wm_job)) ||
                   G.is_break;
  /* Always answers, refused landings and a cancelled render included: the caller asked for one
   * word when the bake it accepted ends, not only when it succeeded. Keeping the verdict lets a
   * free that never sees an end job (a job disposed while suspended) report it too. */
  job.landed = material_bake_images_land(job);
  material_bake_images_done_notify(job, job.landed);
}

static void material_bake_images_free(void *customdata)
{
  MaterialBakeImagesJob *job = static_cast<MaterialBakeImagesJob *>(customdata);
  /* A job can be disposed without ever running: a `WM_JOB_EXCL_RENDER` bake stays suspended while
   * another exclusive job runs, and a kill or a same-owner re-bake frees its pending customdata
   * instead of ending it. The accepted bake still gets its one word, as not landed; after a normal
   * end job the guard makes this a no-op. A disposal that replaced or stopped the job has its stop
   * flag set by then, so a bake the user cancelled is not reported as a failure either. */
  if (job->wm_job != nullptr) {
    const bool *stop = WM_jobs_stop_flag(job->wm_job);
    job->cancelled |= stop != nullptr && *stop;
  }
  material_bake_images_done_notify(*job, job->landed);
  if (job->material_copy != nullptr) {
    /* The job never ran, so the copy never reached a Main of its own. */
    BKE_id_free(nullptr, &job->material_copy->id);
  }
  if (job->source_graph) {
    /* A cache bake that never landed -- cancelled, or the endjob found the material gone -- leaves
     * the placeholder targets it created unwired. Released here, or they would sit in the file as
     * phantom users; the ones the landing wired carry the material's user and stay. */
    if (Main *bmain = G_MAIN) {
      Material *ma = material_by_session_uid(*bmain, job->material_session_uid);
      for (const int i : job->channels.index_range()) {
        if (job->detached[i]) {
          /* The caller owns this image: the bake neither wired it nor may release it. */
          continue;
        }
        Image *image = image_by_session_uid(*bmain, job->target_session_uids[i]);
        if (image == nullptr ||
            (ma != nullptr && ma->paint_layers_source_images[int(job->channels[i])] == image))
        {
          continue;
        }
        id_us_min(&image->id);
      }
    }
  }
  for (const Vector<ImBuf *> &tile_images : job->rendered_tiles) {
    for (ImBuf *ibuf : tile_images) {
      if (ibuf != nullptr) {
        IMB_freeImBuf(ibuf);
      }
    }
  }
  for (const uint32_t session_uid : job->target_session_uids) {
    material_bake_images_pending_remove(session_uid);
  }
  if (job->row.active) {
    /* Only the entry of this very render: a newer one for the same row replaced it already. */
    const RowRenderState *state = row_renders_in_flight().lookup_ptr(UUID(job->row.marker));
    if (state != nullptr && *state == row_render_state(job->row)) {
      row_renders_in_flight().remove(UUID(job->row.marker));
    }
  }
  const bool settle_owner = job->row.active;
  const void *wm_owner = job->wm_owner;
  const int wm_job_type = job->wm_job_type;
  MEM_delete(job);
  /* Always runs, success or cancel alike: the layered material this render was started for is only
   * stale as long as the render is, and its `wmJob` still counts as running from in here, so it is
   * excluded. #G_MAIN rather than a parameter, since a free callback takes only its customdata. */
  if (settle_owner && wm_owner != nullptr && G_MAIN != nullptr) {
    if (wmWindowManager *wm = static_cast<wmWindowManager *>(G_MAIN->wm.first)) {
      paint_layers_bake_scheduled_settle(*G_MAIN, *wm, wm_owner, wm_job_type);
    }
  }
}

/** The job-less ending: the same one word the job path gives, for a bake that never made a job.
 * Such a bake runs to completion inline, so it cannot have been cancelled by the user. */
static void material_bake_done_notify(const MaterialBakeToImagesParams &params, const bool landed)
{
  if (params.on_finished != nullptr) {
    params.on_finished(params.on_finished_user_data, landed, /*cancelled=*/false);
  }
}

/**
 * The tiles a bake of \a params covers. An explicit list (\a params.tiles) wins outright; otherwise
 * a row bake takes its owner stack's tile list and every other bake the base square alone. Kept in
 * one place so the job's render list, its write path and the constant fill cannot disagree.
 */
static Vector<int> material_bake_tiles_resolve(Main &bmain,
                                               const MaterialBakeToImagesParams &params)
{
  Vector<int> tiles;
  if (!params.tiles.is_empty()) {
    tiles.extend(params.tiles.data(), params.tiles.size());
    return tiles;
  }
  if (params.row.active) {
    if (const Material *owner = material_by_session_uid(bmain, params.row.owner_session_uid)) {
      BKE_paint_layers_stack_tiles_collect(*owner, tiles);
    }
  }
  if (tiles.is_empty()) {
    tiles.append(PAINT_TILE_NUMBER_BASE);
  }
  return tiles;
}

MaterialBakeToImagesResult material_bake_to_images(Main &bmain,
                                                   wmWindowManager *wm,
                                                   wmWindow *win,
                                                   const MaterialBakeToImagesParams &params)
{
  /* A freeze reads the caller's target set after the call to decide whether every channel was
   * covered, so its `on_finished` must not be able to run before that check. The job-less inline
   * path calls it; a `before_render` refusal also calls it and then reports `ok == false`, which a
   * freeze cannot distinguish from a preflight refusal that never called it. */
  BLI_assert(!(params.freeze_targets && params.before_render));
  MaterialBakeToImagesResult result;
  if (params.material == nullptr || params.targets.is_empty()) {
    return result;
  }
  /* A job needs a window and the event loop that ends it: in background mode there is neither, so
   * the job's `endjob` -- the one place the rendered pixels reach the maps -- would never run and
   * the maps would stay the 1x1 placeholder. Render synchronously there, whichever mode the
   * caller asked for. */
  const bool blocking = params.blocking || win == nullptr || G.background;
  BLI_assert(blocking || wm != nullptr);

  const int size = bake_size_clamp(params.size);
  const MaterialSourceResolve resolve = params.source_graph ?
                                            MaterialSourceResolve{} :
                                            BKE_paint_material_source_resolve(params.material);
  ChannelUnavailableReason reason = ChannelUnavailableReason::None;
  if (!params.source_graph &&
      BKE_paint_material_principled_find(*params.material, reason) == nullptr)
  {
    return result;
  }

  /* Deduplicated per channel for new maps; an explicit target is its own entry. */
  Vector<const BakeTargetSpec *> to_create;
  for (const BakeTargetSpec &target : params.targets) {
    /* A source-graph cache bake is told exactly the channels its caller resolved off the instance;
     * the per-target checks below belong to the Principled resolve it does not use. */
    if (params.source_graph) {
      if (!std::any_of(to_create.begin(),
                       to_create.end(),
                       [&](const BakeTargetSpec *other) {
                         return other->channel == target.channel && other->existing == target.existing;
                       }))
      {
        to_create.append(&target);
      }
      continue;
    }
    /* A channel outside the owning layered material's set is not rendered into a map. A coverage
     * target is the row's composition factor rather than a channel, so the set never drops it. A
     * plain Bake to Images has no owner and renders every requested channel. */
    if (!target.is_coverage && params.set_material != nullptr &&
        !BKE_paint_layers_channel_in_set(*params.set_material, target.channel))
    {
      continue;
    }
    if (resolve.channels[target.channel] == ChannelResolution::Unavailable) {
      /* The Height map is not a Principled input, so the resolver always leaves it Unavailable:
       * the Height input of the stack's own Bump is what says whether a map can be printed. */
      bool printable = false;
      if (target.channel == PAINT_MATERIAL_CHANNEL_HEIGHT) {
        Vector<const bNode *> height_group_path;
        printable = height_bake_source_socket(*params.material, height_group_path) != nullptr;
      }
      if (!printable) {
      result.skipped_unavailable.append_non_duplicates(target.channel);
      continue;
    }
    }
    const bool duplicate = std::any_of(
        to_create.begin(), to_create.end(), [&](const BakeTargetSpec *other) {
          return other->channel == target.channel && other->existing == target.existing;
        });
    if (!duplicate) {
      to_create.append(&target);
    }
  }
  if (to_create.is_empty()) {
    return result;
  }

  /* #BLI_uuid_generate_random is not thread safe, and this is the main thread. */
  if (params.layer_id[0] != 0) {
    STRNCPY(result.layer_id, params.layer_id);
  }
  else {
    BLI_uuid_format(result.layer_id, BLI_uuid_generate_random());
  }
  /* The source-graph bake's validity key is the channel-graph hash the landing stamps; a
   * Principled bake keys its maps on the whole-tree state as before. */
  const uint64_t current_hash =
      params.source_graph ? BKE_paint_layers_source_channel_graph_hash_cached(*params.material) :
                            material_bake_source_node_tree_hash(*params.material);

  /* The tiles the bake covers: a caller that names them covers exactly those; a row bake takes its
   * owner stack's tile list, so a UDIM canvas gets one render and one target tile per tile the
   * stack holds, and every other bake covers the base square alone. Captured here, on the main
   * thread, so the job renders the set it was started for even if the stack changes while it
   * runs. A surface bake is one render into #image_tile, whatever list the row would derive. */
  Vector<int> bake_tiles = material_bake_tiles_resolve(bmain, params);
  bool bake_tiled;
  if (params.surface != nullptr) {
    /* The forced single tile says where the pixels land, not whether the canvas is UDIM. Derive
     * the tiling from the owner stack, as the row path does, and treat a tile other than the base
     * as tiled even when no owner is named. */
    const Material *owner = params.set_material;
    if (owner == nullptr && params.row.active) {
      owner = material_by_session_uid(bmain, params.row.owner_session_uid);
    }
    Vector<int> owner_tiles;
    if (owner != nullptr) {
      BKE_paint_layers_stack_tiles_collect(*owner, owner_tiles);
    }
    bake_tiled = BKE_paint_layers_stack_is_tiled(owner_tiles) ||
                 params.image_tile != PAINT_TILE_NUMBER_BASE;
    bake_tiles.clear();
    bake_tiles.append(params.image_tile);
  }
  else {
    bake_tiled = BKE_paint_layers_stack_is_tiled(bake_tiles);
  }

  Vector<eMaterialPaintChannel> render_channels;
  Vector<uint32_t> render_target_uids;
  /** Parallel to #render_channels and #render_target_uids. */
  Vector<bool> render_detached;
  /* A target the bake reuses has to match its tiling: a map baked before the stack went UDIM
   * cannot take a per-tile write, so a fresh tiled one is minted instead of it, and the row hands
   * the new map in when the render lands. */
  const auto tiled_ok = [&](const Image *candidate) {
    return candidate == nullptr || !bake_tiled || candidate->source == IMA_SRC_TILED;
  };
  for (const BakeTargetSpec *target : to_create) {
    const eMaterialPaintChannel channel = target->channel;
    const bool constant = !params.source_graph &&
                          resolve.channels[channel] == ChannelResolution::Constant;
    Image *image = tiled_ok(target->existing) ? target->existing : nullptr;
    if (target->detached && image == nullptr) {
      /* A detached target is only ever re-filled: it belongs to the caller, and an image the bake
       * created itself would be a placeholder the caller never receives. Skip it like an
       * unavailable channel rather than minting one with no owner. */
      continue;
    }
    if (image == nullptr) {
      if (params.reuse_existing) {
        image = bake_target_image_find(bmain, *params.material, channel);
        if (!tiled_ok(image)) {
          image = nullptr;
        }
      }
      if (image == nullptr) {
        image = bake_target_image_create(bmain,
                                         *params.material,
                                         channel,
                                         size,
                                         result.layer_id,
                                         current_hash,
                                         bake_target_kind(params.source_graph,
                                                          !constant && !blocking && !bake_tiled),
                                         bake_tiled);
      }
    }
    if (image == nullptr) {
      /* Only reachable when re-baking a layer whose target for this channel is gone. */
      continue;
    }
    if (target->detached) {
      /* Detached means no bake link at all: clear one the image carried from an earlier bake or
       * from its caller before the pixels land, so nothing (the carry-over lookup included) can
       * find it back through a stale link. */
      BKE_image_material_source_clear(*image);
    }
    /* A reused map may still carry an older colorspace (a pre-fix sRGB color map); a freshly
     * created one is already right, so this is a no-op for it. */
    bake_target_image_normalize_colorspace(*image, channel);
    result.created.append(image);
    result.created_channels.append(channel);

    if (resolve.channels[channel] == ChannelResolution::Constant) {
      /* Nothing to render: the channel is a plain value on the Principled input. */
      bake_target_image_fill_constant(*image, resolve.constants[channel], bake_tiles, size);
      if (!target->detached) {
        ImageMaterialSource link;
        link.material = params.material;
        link.channel = int(channel);
        link.node_tree_hash = current_hash;
        link.bake_size = size;
        BKE_image_material_source_set(*image, link);
        material_bake_images_stale_remove(image->id.session_uid);
      }
      continue;
    }
    render_channels.append(channel);
    render_detached.append(target->detached);
    render_target_uids.append(image->id.session_uid);
  }

  result.ok = !result.created.is_empty();
  if (render_channels.is_empty()) {
    /* Every map is a plain value filled above: no job will end, so this is where the caller and
     * the row hear that the bake ended. A #before_render refusal ends it as not landed. */
    const bool accepted = result.ok;
    if (accepted && params.before_render && !params.before_render(result)) {
      result.ok = false;
    }
    if (result.ok && params.row.active) {
      for (Material &owner : bmain.materials) {
        if (owner.id.session_uid == params.row.owner_session_uid) {
          BKE_paint_layers_material_bake_land(
              owner, params.row.marker, params.row.hash, params.row.source_hash, true, params.row.preview_side);
          break;
        }
      }
    }
    if (accepted) {
      material_bake_done_notify(params, result.ok);
    }
    return result;
  }

  /* The job slot is keyed on the material, so starting this job replaces one still in flight for the
   * same material. Carry that job's targets over; otherwise a batch of single-channel re-bakes
   * (one call per map) would leave only the last map baked. A source-graph bake resolves its
   * channels off the current graph each time -- a replaced job's set may describe a graph that no
   * longer exists, so nothing is carried. */
  if (!blocking && !params.source_graph) {
    for (Image &image : bmain.images) {
      ImageMaterialSource source;
      if (!material_bake_source_is_baking(image) || !BKE_image_material_source_get(image, source) ||
          source.material != params.material)
      {
        continue;
      }
      /* A carried target has to match the bake's tiling as well: a single-tile map of a replaced
       * bake cannot take the per-tile writes of a UDIM one, so its channel is rendered into the
       * fresh target the loop above made instead. */
      if (!tiled_ok(&image)) {
        continue;
      }
      const eMaterialPaintChannel channel = eMaterialPaintChannel(source.channel);
      if (render_channels.contains(channel) ||
          ELEM(resolve.channels[channel],
               ChannelResolution::Unavailable,
               ChannelResolution::Constant))
      {
        continue;
      }
      render_channels.append(channel);
      render_target_uids.append(image.id.session_uid);
      render_detached.append(false);
    }
  }

  MaterialBakeImagesJob *job = MEM_new<MaterialBakeImagesJob>(__func__);
  /* Copied here, on the main thread, so the worker never reads a material being edited. */
  job->material_copy = id_cast<Material *>(
      BKE_id_copy_ex(nullptr,
                     &params.material->id,
                     nullptr,
                     LIB_ID_CREATE_LOCAL | LIB_ID_COPY_LOCALIZE | LIB_ID_COPY_NO_ANIMDATA));
  job->target_session_uids = std::move(render_target_uids);
  job->channels = std::move(render_channels);
  job->detached = std::move(render_detached);
  job->tiles = bake_tiles;
  job->size = size;
  job->baked_hash = current_hash;
  job->material_session_uid = params.material->id.session_uid;
  job->source_graph = params.source_graph;
  job->source_hash_at_start = current_hash;
  job->row = params.row;
  /* The Height request is built only when a map of it was asked for; the "Normal without relief"
   * disconnect runs in the worker, on the localized copy. */
  job->include_height = job->channels.contains(PAINT_MATERIAL_CHANNEL_HEIGHT);
  job->normal_excludes_height = params.normal_excludes_height;
  job->freeze_targets = params.freeze_targets;
  job->on_finished = params.on_finished;
  job->on_finished_user_data = params.on_finished_user_data;
  if (params.surface != nullptr) {
    /* Copied here, on the main thread: the caller owns the snapshot and may free it as soon as
     * this call returns. */
    job->surface = *params.surface;
    job->has_surface = true;
    job->uv_tile = params.uv_tile > 0 ? params.uv_tile : params.surface->tile_number;
  }

  for (const uint32_t session_uid : job->target_session_uids) {
    material_bake_images_pending_add(session_uid);
  }

  /* After the copy, so a hand-over that edits the source material itself cannot leak into the
   * render; before the job, so no worker thread is touching node trees while it runs. */
  if (params.before_render && !params.before_render(result)) {
    /* The targets exist but the bake is cancelled before it renders: report it as not landed,
     * since no end job will. */
    material_bake_images_done_notify(*job, false);
    material_bake_images_free(job);
    result.ok = false;
    return result;
  }

  if (blocking) {
    material_bake_images_startjob(job, nullptr);
    material_bake_images_endjob(job);
    material_bake_images_free(job);
    return result;
  }

  /* Keyed on the material, so a second bake of the same material restarts this slot rather than
   * racing it: v1's overlap unit is the material, and every target belongs to exactly one. Its own
   * job type keeps it out of the brush source bake's slot for the same material, which would
   * replace this job's callbacks -- its write-back included; #WM_JOB_EXCL_RENDER queues the two
   * renders instead. */
  job->wm_owner = params.job_owner != nullptr ? params.job_owner :
                                                static_cast<const void *>(params.material);
  const int wm_job_type = params.object_freeze_job ? WM_JOB_TYPE_PAINT_LAYERS_OBJECT_BAKE :
                                                    WM_JOB_TYPE_MATERIAL_IMAGES_BAKE;
  job->wm_job_type = wm_job_type;
  wmJob *wm_job = WM_jobs_get(wm,
                              win,
                              job->wm_owner,
                              params.job_name != nullptr ? params.job_name :
                                                           "Baking material to images...",
                              WM_JOB_EXCL_RENDER | WM_JOB_PROGRESS,
                              eWM_JobType(wm_job_type));
  /* Kept so the end and free callbacks can read the user's stop flag; a blocking bake has no job
   * and reports a stop through its worker status instead. */
  job->wm_job = wm_job;
  WM_jobs_customdata_set(wm_job, job, material_bake_images_free);
  WM_jobs_timer(wm_job, 0.2, NC_IMAGE, NC_IMAGE);
  WM_jobs_callbacks(
      wm_job, material_bake_images_startjob, nullptr, nullptr, material_bake_images_endjob);
  WM_jobs_start(wm, wm_job);
  return result;
}

bool material_bake_job_is_freeze(const void *customdata)
{
  if (customdata == nullptr) {
    return false;
  }
  const MaterialBakeImagesJob &job = *static_cast<const MaterialBakeImagesJob *>(customdata);
  return job.freeze_targets;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Material Rows
 * \{ */

/** Whether an Image Editor in composite mode shows the composite of \a ma. */
static bool material_composite_is_shown(Main &bmain, wmWindowManager &wm, const Material &ma)
{
  for (const wmWindow &window : wm.windows) {
    const bScreen *screen = WM_window_get_active_screen(&window);
    if (screen == nullptr) {
      continue;
    }
    for (const ScrArea &area : screen->areabase) {
      if (area.spacetype != SPACE_IMAGE) {
        continue;
      }
      const SpaceImage *sima = static_cast<const SpaceImage *>(area.spacedata.first);
      if (sima != nullptr && ED_space_image_has_composite(sima) &&
          ED_space_image_composite_material_get(&bmain, sima->image) == &ma)
      {
        return true;
      }
    }
  }
  return false;
}

/**
 * One forced-render pass. \a visiting names the source materials the pass is already inside (a stack
 * built by hand, or one that came from outside, may point its narrowed rows at each other, and the
 * assign poll's acyclicity is not a guarantee this file can rely on); \a depth counts how far a
 * chain of forced source renders has gone. Both stop the walk instead of recursing until the stack
 * overflows.
 */
struct LayeredRowsPass {
  Set<const Material *> visiting;
  int depth = 0;
};
/* A chain deeper than this is treated like a cycle: a real decal chain is a handful of rows, and a
 * render plan that needs more is a graph the planner should have refused. */
static constexpr int LAYERED_ROWS_MAX_DEPTH = 8;

/**
 * Render the maps of the row \a marker names in the source material, before a narrowed row of
 * another material reads them. The source's planner keeps a live row's colour maps empty while
 * nothing reads them -- a partial render holds the Normal alone (#bake_row_maps_partial) -- and
 * the CPU composite that renders the narrowed row's content cannot evaluate a shader: a channel
 * the source supplies as a graph (a procedural node, a mix of textures) resolves to no map, the
 * rows that lay it are dropped, and the narrowed row's channels come out empty. Forcing the
 * source's render with the preview policy defeats the partial render, so the EEVEE bake of the
 * maps evaluates the procedural content the way a FULL row's render does.
 *
 * Synchronous: the narrowed render runs on the main thread right after this and reads the maps as
 * they are now. The recursion goes through #layered_rows_render_only -- not the public entry -- so
 * the pass keeps its cycle guard and does not purge the orphan maps or drop the hash memo that the
 * outer walk is using.
 */
static void forced_referenced_row_render(Main &bmain,
                                         Material &source,
                                         const bUUID &marker,
                                         LayeredRowsPass &pass);

/**
 * The body of #material_bake_layered_rows_ensure, and what #forced_referenced_row_render runs for a
 * nested source: it renders the rows that are due or forced, and nothing else. It does not purge the
 * orphan maps or drop the source-hash memo -- the public entry does that once per pass, and a nested
 * render must not reset the memo the outer walk is reading. Callers go through
 * #layered_rows_pass_enter, which holds the cycle and depth guard around this body.
 */
static void layered_rows_render_only(Main &bmain,
                                     Material &ma,
                                     const bool force_preview,
                                     const Span<bUUID> forced_rows,
                                     const bool blocking,
                                     LayeredRowsPass &pass);

/* The pass entry with the guard: a material already being rendered in this pass, or a chain that
 * has gone too deep, is refused and logged rather than followed, so a cyclic stack cannot recurse
 * off the stack. */
static void layered_rows_pass_enter(Main &bmain,
                                    Material &ma,
                                    const bool force_preview,
                                    const Span<bUUID> forced_rows,
                                    const bool blocking,
                                    LayeredRowsPass &pass)
{
  if (pass.visiting.contains(&ma) || pass.depth >= LAYERED_ROWS_MAX_DEPTH) {
    printf("[paint-layers material row] forcing '%s' would cycle or run too deep; skipped\n",
           ma.id.name);
    return;
  }
  pass.visiting.add(&ma);
  pass.depth++;
  layered_rows_render_only(bmain, ma, force_preview, forced_rows, blocking, pass);
  pass.depth--;
  pass.visiting.remove(&ma);
}

static void forced_referenced_row_render(Main &bmain,
                                         Material &source,
                                         const bUUID &marker,
                                         LayeredRowsPass &pass)
{
  const MaterialPaintLayer *referenced = BKE_paint_layers_source_row_find(source, marker);
  if (referenced == nullptr) {
    return;
  }
  Vector<bUUID> forced;
  BKE_paint_layers_material_row_forced_collect(source, *referenced, forced);
  if (forced.is_empty()) {
    return;
  }
  layered_rows_pass_enter(
      bmain, source, /*force_preview=*/true, forced, /*blocking=*/true, pass);
}

void material_bake_layered_rows_ensure(Main &bmain,
                                       Material &ma,
                                       const bool force_preview,
                                       const Span<bUUID> forced_rows,
                                       const bool blocking)
{
  /* The shader tree of a one-way merge has been rebuilt by now: the maps it held can go. */
  BKE_paint_layers_orphan_maps_purge(bmain);
  /* The plan asks the narrowed-row content hashes against the stack as it is now: the memo the
   * redraws share starts empty here, whatever edits or loads put the stack where it is. */
  BKE_paint_layers_source_row_hash_memo_drop();
  LayeredRowsPass pass;
  layered_rows_pass_enter(bmain, ma, force_preview, forced_rows, blocking, pass);
}

static void layered_rows_render_only(Main &bmain,
                                     Material &ma,
                                     const bool force_preview,
                                     const Span<bUUID> forced_rows,
                                     const bool blocking,
                                     LayeredRowsPass &pass)
{
  wmWindowManager *wm = static_cast<wmWindowManager *>(bmain.wm.first);
  if (wm == nullptr || !BKE_paint_layers_is_layered(ma)) {
    return;
  }
  wmWindow *win = static_cast<wmWindow *>(wm->windows.first);
  /* In background mode there is no window and no event loop to end a job, so every row render
   * below is synchronous: that is the only way the maps get their pixels before the script reads
   * them. */
  const bool effective_blocking = blocking || win == nullptr || G.background;
  /* Asked at every update rather than kept: an Image Editor opened or closed sends nothing this
   * could listen to, and the answer is a walk over a handful of areas. */
  BKE_paint_layers_preview_wanted_set(ma,
                                      force_preview || material_composite_is_shown(bmain, *wm, ma));

  /* The Material rows of the stack and the Material corrections laid over any row. */
  Vector<MaterialPaintLayer *> rows;
  BKE_paint_layers_foreach_source_row(ma, [&](MaterialPaintLayer &row) {
    rows.append(&row);
    return true;
  });

  for (MaterialPaintLayer *row : rows) {
    /* A forced row is rendered at its own size even while it is edited: a consumer reads the
     * maps, and a preview-grade map would be scaled up into its result. */
    bool forced = false;
    for (const bUUID &marker : forced_rows) {
      forced = forced || BLI_uuid_equal(marker, row->marker);
    }
    forced = forced && BKE_paint_layers_material_row_render_forced_wanted(ma, *row);
    if (!forced && !BKE_paint_layers_material_row_due(ma, *row)) {
      continue;
    }
    /* A canvas row's canvas is the one place its ceiling applies: a canvas longer than it is
     * refused with the too-large status, not silently resized -- the user asked for a canvas this
     * render cannot hold, and a quiet clamp would show a smaller picture and call it current. The
     * refusal is remembered the way a failed render is, so an update does not restart it. */
    if (BKE_paint_layers_material_canvas_refused(ma, *row)) {
      uint32_t hash[2];
      uint32_t source_hash[2];
      BKE_paint_layers_material_bake_stamp_get(ma, *row, hash, source_hash);
      BKE_paint_layers_material_bake_land(ma, row->marker, hash, source_hash, false, 0);
      continue;
    }
    /* The side is the row's own choice; a fresh row takes the default. The structural hash covers
     * it, so it is set before the state the render starts from is read. A canvas row whose canvas
     * passed the ceiling fits it here, so the clamp is about the rows that are no canvas rows.
     *
     * A narrowed row is the exception: its map size is the canvas
     * #BKE_paint_layers_material_row_size reports as a long side, while the render lands at the
     * canvas's width. Writing the long side
     * into the bake here would make the next pass see a different size every time the canvas is not
     * square (a portrait SOURCE aspect, a CUSTOM canvas with width != height), clear the hash and
     * re-render forever. Its size belongs to the canvas paths alone, and a narrowed Live row's
     * square render takes the row's own size without this pass writing it back. The one exception
     * is the row's first render: the bake structure that holds its maps is made through the size
     * setter, so a narrowed row with none still gets one -- once, before it has anything to
     * compare. */
    const bool narrowed = BKE_paint_layers_material_row_narrowed(*row);
    const int size = bake_size_clamp(BKE_paint_layers_material_row_size(ma, *row));
    if ((!narrowed || row->bake == nullptr) && BKE_paint_layers_bake_size_get(*row) != size) {
      BKE_paint_layers_bake_size_set(ma, *row, size);
    }
    if (row->bake == nullptr) {
      /* The size could not be stored, so there is nothing to hand the maps to. */
      continue;
    }
    /* A narrowed row renders here and now on the main thread: its content is the referenced row's
     * render, which no source-graph render pipeline serves, so a \a blocking wish cannot be
     * honored by handing the row to a job -- the pixels come back before this call returns, and
     * the canvas they are made at is checked against its ceiling
     * (#BKE_paint_layers_material_canvas_max_side) to keep the hold bounded. A due check has run
     * above, so a row that follows its source manually waits for the forced renders (the Update
     * Now button). */
    if (narrowed) {
      /* The narrowed row's content is the referenced row's render, which reads the source's own
       * maps -- the maps a live row of the source may not hold yet. Whatever still misses a map is
       * rendered first, or the channels the source supplies as a graph would come out empty. */
      if (row->material != nullptr && row->material->nodetree != nullptr) {
        forced_referenced_row_render(bmain, *row->material, row->material_row_marker, pass);
      }
      if (BKE_paint_layers_material_bake_render_row(bmain, ma, *row)) {
        WM_main_add_notifier(NC_MATERIAL | ND_SHADING, &ma.id);
      }
      continue;
    }
    MaterialBakeRowLink link;
    link.active = true;
    link.owner_session_uid = ma.id.session_uid;
    link.marker = row->marker;
    /* The row being edited is rendered small for the Image Editor and scaled into its maps; the
     * render at the row's own size is for when it is left. */
    /* A browser preview exists only where there is a window to show it; a synchronous background
     * render is the data consumers read, so it is made at the row's own size. */
    const bool preview = !effective_blocking && !forced &&
                         BKE_paint_layers_material_row_preview_active(ma, *row);
    const int render_size = preview ? bake_size_clamp(BKE_paint_layers_preview_size_get(ma, size)) :
                                      size;
    link.preview_side = preview ? render_size : 0;
    BKE_paint_layers_material_bake_stamp_get(ma, *row, link.hash, link.source_hash);
    if (const RowRenderState *running = row_renders_in_flight().lookup_ptr(UUID(row->marker));
        running != nullptr && *running == row_render_state(link))
    {
      continue;
    }

    /* Only what the source supplies as a graph is rendered: its plain values and plain textures
     * are shown as they are. Reuse the row's own maps so a re-render does not mint a new `.00N`
     * set every time, as long as they are still renders of this source. */
    Vector<BakeTargetSpec> targets;
    for (const int channel_index : IndexRange(PAINT_MATERIAL_CHANNEL_NUM)) {
      const eMaterialPaintChannel channel = eMaterialPaintChannel(channel_index);
      if (!BKE_paint_layers_material_channel_render_wanted(ma, *row, channel_index)) {
        continue;
      }
      Image *existing = (channel == PAINT_MATERIAL_CHANNEL_ALPHA) ?
                            row->bake->coverage :
                            row->bake->images[channel_index];
      if (existing != nullptr) {
        /* Whatever its side: a preview is scaled into it and a render at the row's own size
         * replaces its buffer. */
        ImageMaterialSource source;
        if (!BKE_image_material_source_get(*existing, source) ||
            source.material != row->material || source.channel != channel_index)
        {
          existing = nullptr;
        }
      }
      if (existing != nullptr && BKE_paint_layers_material_row_is_canvas(*row)) {
        /* A FULL canvas row's canvas is the row's own side: the job writes a smaller render into
         * an existing buffer by scaling it, so an image made at another Canvas Size would keep its
         * old resolution and the row would call it current at a size it was not made at. A new map
         * is minted at the canvas the row asks for instead. */
        int image_width = 0;
        int image_height = 0;
        BKE_image_get_size(existing, nullptr, &image_width, &image_height);
        if (image_width != size || image_height != size) {
          existing = nullptr;
        }
      }
      targets.append({channel, existing, channel == PAINT_MATERIAL_CHANNEL_ALPHA});
    }

    BKE_paint_layers_material_row_log(ma, *row, "render start");
    MaterialBakeToImagesParams params;
    params.material = row->material;
    /* The row belongs to \a ma: its channel set decides which channels are rendered. */
    params.set_material = &ma;
    params.targets = targets;
    params.size = render_size;
    params.blocking = effective_blocking;
    params.job_owner = row;
    params.row = link;
    /* Named: #FunctionRef does not own the callable, so a temporary lambda would dangle. */
    const auto hand_over = [&](const MaterialBakeToImagesResult &result) -> bool {
      Vector<int> channels;
      Vector<Image *> images;
      for (const int i : result.created.index_range()) {
        channels.append(int(result.created_channels[i]));
        images.append(result.created[i]);
      }
      BKE_paint_layers_material_bake_apply(
          bmain, ma, *row, size, channels.as_span(), images.as_span());
      return true;
    };
    params.before_render = hand_over;
    const MaterialBakeToImagesResult result = material_bake_to_images(bmain, wm, win, params);
    if (!result.ok) {
      /* Nothing could be rendered (no Principled BSDF, no channel the source feeds): the same
       * state would only fail the same way, so the row waits for something to change. */
      BKE_paint_layers_material_bake_land(ma, link.marker, link.hash, link.source_hash, false, link.preview_side);
    }
    else if (!effective_blocking && (forced || BKE_paint_layers_material_row_due(ma, *row))) {
      /* A blocking render is over by now: nothing is in flight to remember or to mark. */
      row_renders_in_flight().add_overwrite(UUID(link.marker), row_render_state(link));
      /* A render is running for \a ma: stamp it before the worker can run, so
       * Material.paint_layers_is_stale never reads fresh while the maps are being written. The
       * job's free callback clears the mark again. */
      BKE_paint_layers_bake_scheduled_set(ma, true);
    }
  }
}

/** \} */


}  // namespace blender::ed::material_bake
