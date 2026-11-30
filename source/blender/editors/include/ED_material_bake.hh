/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/** \file
 * \ingroup editors
 *
 * Bakes a #Material's Principled BSDF inputs into buffers a PBR Paint stroke can sample.
 *
 * Split from #BKE_paint_material_source_resolve on purpose: the resolve answers what a material
 * *could* supply and is cheap enough for every panel redraw, while a bake compiles and runs the
 * material through the render pipeline. Drawing the PBR Paint panel must never trigger that, so
 * the UI only ever calls the resolver and this header is reached from the paint path.
 *
 * The bake runs in a #wmJob, never on the caller's thread: it is a full EEVEE render, and doing it
 * inline would freeze the first dab of a stroke and take the draw lock a second time on a thread
 * that may already hold it. Callers therefore get whatever is cached right now and paint the
 * channel's own value until a bake lands, rather than blocking for one.
 */

#include <array>
#include <cstdint>
#include <memory>
#include <optional>

#include "BLI_function_ref.hh"
#include "BLI_math_vector_types.hh"
#include "BLI_span.hh"
#include "BLI_vector.hh"

#include "BKE_paint_layers_tile.hh"
#include "BKE_paint_material_composite_surface.hh"
#include "BKE_paint_material_resolve.hh"

#include "DNA_brush_types.h"
#include "DNA_scene_types.h"
#include "DNA_texture_types.h"
#include "DNA_uuid_types.h"

struct bContext;

namespace blender {
struct ImBuf;
struct Image;
struct Main;
struct Material;
struct Mesh;
struct wmWindow;
struct wmWindowManager;
}  // namespace blender

namespace blender::ed::material_bake {

/**
 * One material baked onto the unit UV square.
 *
 * Immutable once constructed, and handed out as a `shared_ptr` so a stroke can hold it alive while
 * the cache behind #material_source_bake_get drops or replaces its own entry.
 */
class MaterialSourceBake {
  MaterialSourceResolve resolve_;
  /** Owned. Non-null exactly for the channels whose resolution is #ChannelResolution::Baked. */
  std::array<ImBuf *, PAINT_MATERIAL_CHANNEL_NUM> images_;

 public:
  MaterialSourceBake(const MaterialSourceResolve &resolve,
                     std::array<ImBuf *, PAINT_MATERIAL_CHANNEL_NUM> images);
  ~MaterialSourceBake();

  /* Owns #ImBuf pointers with no reference counting of its own. */
  MaterialSourceBake(const MaterialSourceBake &) = delete;
  MaterialSourceBake &operator=(const MaterialSourceBake &) = delete;

  ChannelResolution resolution(eMaterialPaintChannel channel) const;
  /** #ChannelUnavailableReason::None when the channel is usable. */
  ChannelUnavailableReason unavailable_reason(eMaterialPaintChannel channel) const;
  /**
   * The baked buffer for \a channel, or null unless #resolution is #ChannelResolution::Baked.
   * Ownership stays here; the buffer is valid for as long as this object is.
   */
  const ImBuf *channel_image(eMaterialPaintChannel channel) const;
  /** Meaningful only when #resolution is #ChannelResolution::Constant. */
  float4 channel_constant(eMaterialPaintChannel channel) const;
  /**
   * Monotonic identity of this bake result, distinct for every bake that lands. Derived caches
   * that sample #channel_image without owning it key on this, so a fresh bake of the same material
   * and size cannot be mistaken for the one it replaced.
   */
  uint64_t revision() const;

 private:
  uint64_t revision_ = 0;
};

/**
 * The cached bake of \a ma, or null when this material has never been baked in this session.
 *
 * Never renders and never blocks, so the paint path can call it at stroke start.
 *
 * Falls back to another revision of the same material when \a resolution or the node-tree state
 * has moved on and the matching bake is still rendering. That window is seconds long and covers
 * ordinary actions -- selecting a different source material, editing one, changing Bake Size --
 * during which a null result would make #ChannelSourceSet mark every baked channel unusable for
 * a whole stroke. Momentarily stale pixels are the better answer than a stroke that paints
 * nothing.
 *
 * A null result still means the baked channels fall back to their own values for this stroke;
 * call #material_source_bake_ensure from a context that has one to get a bake started.
 */
std::shared_ptr<const MaterialSourceBake> material_source_bake_get(const Material &ma,
                                                                   int resolution);

/**
 * Start a background bake of \a ma when the cache holds no entry matching its current node trees.
 *
 * Cheap and idempotent: it hashes the material's node-tree state and returns immediately when that
 * bake is already cached or already running. Meant to be called from redraw-frequency code (the
 * paint cursor), which is what makes an edit to the source material pick itself up without the
 * user asking.
 */
void material_source_bake_ensure(const bContext &C, Material &ma, int resolution);

/**
 * As above, for callers that have no #bContext -- an RNA update, in particular. Starts nothing
 * when \a bmain has no window manager yet (file read, background mode).
 */
void material_source_bake_ensure(Main &bmain, Material &ma, int resolution);

/**
 * Drop every cached bake of \a ma, or of every material when \a ma is null.
 *
 * A superseded bake of the same material is dropped when its replacement lands, so this is for
 * teardown: on quit and before a file load, when every material the cache still describes is
 * about to be freed. Safe while a stroke holds its own bake, which keeps the buffers alive
 * through the `shared_ptr` it was handed.
 *
 * The caller must have stopped the bake jobs first, or a job landing afterwards would repopulate
 * the cache. Both current call sites run after #WM_jobs_kill_all.
 */
void material_source_bake_invalidate(const Material *ma);

/**
 * Change-detection digest of everything a Material source
 * (#BRUSH_MATERIAL_PAINT_SOURCE_MATERIAL) stamps from: the source mode, kind and scope, the bake
 * size, the addressed source -- a Default Material, or a Layer row's owner and marker -- and the
 * identity of the bake that would serve the sampler right now.
 *
 * Identity, never address: a source folds its #ID::session_uid and a bake folds
 * #MaterialSourceBake::revision, both monotonic for the session, so a freed block re-used at the
 * same address cannot read as "unchanged". A missing bake folds as 0 (revisions start at 1), which
 * makes the landing a change.
 *
 * Purely observational: never starts and never waits for a bake, exactly like
 * #material_source_bake_get. Consumers that sample a bake through the same accessors fold this
 * where they compare the rest of their inputs, instead of re-listing the source fields themselves.
 */
uint64_t source_digest(const BrushMaterialPaint &brush_paint);

/**
 * Mark every cached bake that sampled \a image as out of date.
 *
 * An image's pixels cannot be part of the bake's cache key -- there is no content version to hash,
 * and painting one would have to be noticed anyway -- so an edit to an image a material samples
 * would otherwise keep serving the bake made from the old pixels for the rest of the session.
 *
 * Marks rather than drops: the entry keeps answering #material_source_bake_get until a fresh bake
 * lands, so a stroke starting in between paints slightly stale pixels instead of nothing at all.
 * The next #material_source_bake_ensure starts that bake.
 */
void material_source_bake_tag_image_changed(const Image &image);

/** Whether a bake of \a ma at \a resolution is currently cached. Exists for tests. */
bool material_source_bake_cache_contains(const Material &ma, int resolution);

/**
 * Whether the exact bake the current node trees call for is cached but marked stale because an
 * image it sampled was edited. The pixels stay readable until a replacement lands.
 */
bool material_source_bake_is_stale(const Material &ma, int resolution);

/** Whether a bake job for the current node-tree state and \a resolution is in flight. */
bool material_source_bake_is_pending(const Material &ma, int resolution);

/**
 * What to show for a brush in Source Mode: Material, where no channel has a #Tex to sample.
 *
 * A channel is either baked into a buffer covering UV [0, 1]^2, or a plain constant. #mtex carries
 * only the placement (map mode, size, offset, rotation); its own #Tex is cleared, since the pixels
 * come from here instead.
 *
 * Not copyable: #MTex deletes its copy operations (#DNA_DEFINE_CXX_METHODS), so this must be
 * filled in place and its #mtex copied out with #dna::shallow_copy.
 */
struct MaterialSourcePreview {
  const ImBuf *ibuf = nullptr;
  float4 constant = float4(0.0f);
  MTex mtex = {};
  bool usable = false;
};

/**
 * Fill \a r_preview with the channel a user would expect to see previewed for \a brush_paint.
 *
 * Follows #BKE_paint_material_channel_preview_order, the same order the Maps-mode preview uses, so
 * both modes show the same channel; only usability is decided differently, from the bake rather
 * than from a #Tex.
 *
 * \param only_channel: when set, preview exactly this channel and ignore the enable/visibility
 *                      gates. A Mask stroke reads one channel regardless of them, so its preview
 *                      must be able to ask for that channel too.
 * \param r_bake: keeps the bake alive for as long as #MaterialSourcePreview.ibuf points into it.
 *                The bake job may replace the cache entry from another thread at any point.
 * \return false when there is nothing to preview, leaving the caller on the brush's own texture.
 */
bool material_source_preview_get(const BrushMaterialPaint &brush_paint,
                                 const PaintModeSettings &mode_settings,
                                 int visible_material_channels,
                                 MaterialSourcePreview &r_preview,
                                 std::shared_ptr<const MaterialSourceBake> &r_bake,
                                 std::optional<eMaterialPaintChannel> only_channel = std::nullopt);


/* -------------------------------------------------------------------- */
/** \name Material to Images
 *
 * Bakes a material's Principled channels into #Image data-blocks the user owns, rather than into
 * the session-local #ImBuf cache above. The link back to the source material lives in the image's
 * system IDProperties (#ImageMaterialSource), so a baked map knows what to re-bake itself from.
 * \{ */

/**
 * The node-tree state hash used to tell a baked map from a stale one. Covers #Material.nodetree
 * and every group tree it reaches; independent of the material's session UID.
 */
uint64_t material_bake_source_node_tree_hash(const Material &ma);

/** Whether the baked map \a image needs re-baking. False when it carries no bake link. */
bool material_bake_source_is_stale(const Image &image);

/** Whether a bake job for \a image is currently in flight. */
bool material_bake_source_is_baking(const Image &image);

/**
 * One channel to bake into its own #Image. v1 carries only the channel; an object, a UV map or a
 * socket override are the documented seam for mesh-space and arbitrary-socket bakes and go here
 * without touching #material_bake_to_images's signature.
 *
 * NOTE: a merge with an Object or a Generated Gradient runs on the CPU surface
 * #BKE_paint_layers_gradient_surface_build. Its tolerances are the 0..1 UV square (no UDIM beyond
 * 1001), the nearest texel, the last triangle winning an overlap, islands padded to hide their
 * seam and a surface clamped to 4096 on a larger canvas.
 */
struct BakeTargetSpec {
  eMaterialPaintChannel channel;
  /**
   * A map that already exists and is re-filled instead of a new one being created. Unless
   * #detached, the caller checks that it is a bake of the same material
   * (#BKE_image_material_source_get) and of the wanted size.
   */
  Image *existing = nullptr;
  /**
   * The target is the coverage of a layered material's row rather than a channel of its own, so the
   * owner's channel set (#MaterialBakeToImagesParams::set_material) does not drop it.
   */
  bool is_coverage = false;
  /**
   * The target belongs to the caller and takes no #ImageMaterialSource link: the pixels land in it,
   * but nothing in the file records what material or channel they were baked from. Every bake
   * bookkeeping that needs that link -- finding the image back from the material, re-baking it,
   * the "is baking" query -- skips a detached target, as does the cleanup that would release the
   * images a bake created.
   *
   * Kept after #is_coverage so the positional initializers of existing callers keep their meaning.
   *
   * A detached target must name its image in #existing: the bake never creates one for it, and a
   * spec without an image is skipped like an unavailable channel.
   */
  bool detached = false;
};

struct MaterialBakeToImagesResult;

/**
 * The Material row of a layered material a render is for. The job keeps it and tells
 * #BKE_paint_layers_material_bake_land how the render ended: landed with every map, or not.
 */
struct MaterialBakeRowLink {
  bool active = false;
  /** #ID::session_uid of the layered material that owns the row. */
  uint32_t owner_session_uid = 0;
  bUUID marker = {};
  /** The structural and source hashes at the start (#BKE_paint_layers_material_bake_stamp_get). */
  uint32_t hash[2] = {};
  uint32_t source_hash[2] = {};
  /** The render is a preview: at the material's preview side, scaled into the row's maps. */
  int preview_side = 0;
};

/**
 * Called on the main thread when an accepted bake ends.
 *
 * \param landed: whether every renderable channel arrived in every tile.
 * \param cancelled: the user stopped the bake (a progress-bar stop or #G.is_break), so a `landed`
 *                   false says nothing about whether the stack could have been baked: a caller
 *                   must not retry the work or report it as a failure.
 */
using MaterialBakeToImagesDoneFn = void (*)(void *user_data, bool landed, bool cancelled);

struct MaterialBakeToImagesParams {
  /** Source material. Not localized by the caller -- #material_bake_to_images copies it. */
  Material *material = nullptr;
  Span<BakeTargetSpec> targets;
  /** Square side; clamped to [16, 8192]. */
  int size = 2048;
  /** Run to completion on the calling thread instead of in a #wmJob. */
  bool blocking = false;
  /**
   * Re-fill the existing linked target of each (material, channel) instead of creating a new
   * #Image. Channels with no existing target are skipped.
   */
  bool reuse_existing = false;
  /** #Image::paint_layer_id to stamp on every created map. Empty -> a fresh UUID is generated. */
  char layer_id[37] = "";
  /**
   * The layered material the maps are for: only the channels of its set are rendered (a coverage
   * target is always). Null renders every requested channel.
   */
  Material *set_material = nullptr;
  /**
   * Bake the material's own source-graph channels (the linked `Source <channel>` inputs of its
   * generated instance) rather than its Principled inputs: the CPU-composite cache of a
   * source-graph material. The targets are the material's cache images; no per-image bake link is
   * written, and the validity hash is stamped by the landing in
   * #Material::paint_layers_source_hash, not on the images.
   */
  bool source_graph = false;
  /**
   * The Material row this render is for. Its maps are handed over by #before_render, and when the
   * render ends the row is told whether they landed.
   */
  MaterialBakeRowLink row;
  /**
   * Print the Normal map without the relief: the Height input of the stack's own Bump node is
   * disconnected in the job's localized copy (never in the user's tree), so the baked Normal is
   * the normal layers alone -- the overlay a target material applies on top of its own height.
   * The Height map, when one is asked for, still prints with the full relief.
   */
  bool normal_excludes_height = false;
  /**
   * Called on the main thread once the targets exist and the source has been copied, before the
   * render starts: where a caller wires the created maps into what shows them. Returning false
   * cancels the bake.
   */
  FunctionRef<bool(const MaterialBakeToImagesResult &)> before_render;
  /**
   * What the window manager keys the job on, so a second render with the same key restarts the
   * first. Null keys it on #material, which suits a bake of one material into maps of its own; the
   * rows of several layered materials that read one source must not restart each other, so a row
   * passes itself.
   */
  const void *job_owner = nullptr;
  /**
   * The tiles the bake covers, when the caller names them itself. Non-empty replaces the derived
   * list: a row bake otherwise takes its owner stack's tiles and every other bake the base square.
   * Used by a freeze, which covers exactly the tiles of the snapshot it fills.
   */
  Span<const int> tiles;
  /**
   * Run this bake in #WM_JOB_TYPE_PAINT_LAYERS_OBJECT_BAKE instead of the general material-images
   * bake type. The per-object freeze chain sets it so the status bar can list and stop the chain.
   */
  bool object_freeze_job = false;
  /** Title of the #wmJob; null keeps "Baking material to images...". */
  const char *job_name = nullptr;
  /**
   * The job is a freeze (#material_bake_job_is_freeze): a kill predicate reads it to tell a freeze
   * still worth finishing from a bake that is merely stale.
   */
  bool freeze_targets = false;
  /**
   * Called on the main thread exactly once per accepted bake, after the targets exist: immediately
   * when every channel is a constant and no job is made, otherwise from the job's end callback --
   * cancelled and material-gone endings included, with \a landed false. A preflight refusal that
   * creates no target never calls it. With every renderable channel in every tile in place
   * \a landed is true; \a cancelled distinguishes a user stop from a bake that failed.
   */
  MaterialBakeToImagesDoneFn on_finished = nullptr;
  void *on_finished_user_data = nullptr;
  /**
   * The surface a per-object bake renders through, or null for the unit-quad bake.
   *
   * With a surface the material is not rendered on a flat quad but on #bake_surface_proxy_mesh: a
   * grid whose screen positions are the surface's UV square and whose attributes carry the
   * original object position, generated coordinate, world normal, world tangent frame and UV. The
   * job's copy of the material is passed through #bake_surface_coordinates_retarget first, so
   * Object/Generated/Normal/UV/Tangent coordinate sources read those attributes instead of the
   * proxy's own geometry, and tangent-space Normal Map and Bump chains are remapped through the
   * surface's TBN frame.
   *
   * The surface is copied on the main thread; the caller may free it as soon as this call returns.
   * It covers exactly one render, into #image_tile, and no tile derivation of its own.
   */
  const PaintMaterialCompositeSurface *surface = nullptr;
  /**
   * The UDIM tile the surface's proxy UVs span. Only bookkeeping and progress read it -- the UV
   * square itself comes from #PaintMaterialCompositeSurface::tile_number -- so it must be that
   * same tile; 0 means the surface's own.
   */
  int uv_tile = 0;
  /** The UDIM tile a surface bake's pixels land in. The unit-quad bake derives its own. */
  int image_tile = PAINT_TILE_NUMBER_BASE;
};

struct MaterialBakeToImagesResult {
  char layer_id[37] = "";
  Vector<Image *> created;
  Vector<eMaterialPaintChannel> created_channels;
  Vector<eMaterialPaintChannel> skipped_unavailable;
  bool ok = false;
};

/** The largest proxy side #bake_surface_proxy_mesh builds, in vertices minus one. A hard ceiling:
 * above it the function returns null and the caller bakes on the CPU. */
constexpr int BAKE_SURFACE_PROXY_MAX_SIDE = 2048;

/**
 * The proxy mesh a per-object bake renders \a surface through, added to \a bmain.
 *
 * A (width + 1) x (height + 1) vertex grid over the [-1, 1] screen square, so that the ortho camera
 * of #bake_requests_render frames it exactly and every cell's center is a texel center. Cell
 * (x, y) spans the surface texel (x, y); the mesh UV is the surface's tile origin
 * (#BKE_image_get_tile_uv_origin) plus (x / width, y / height). Seven POINT attributes carry the
 * original surface per vertex, sampled at the nearest texel with the edges clamped:
 * - `paint_bake_position`: the texel's object-space position.
 * - `paint_bake_world_position`: the same position through
 *   #PaintMaterialCompositeSurface::object_to_world, which is what New Geometry's Position reads.
 * - `paint_bake_generated`: its generated coordinate, `generated_positions * 0.5 + 0.5`, or the
 *   0..1 normalization of the position when the surface has no orco grid.
 * - `paint_bake_normal`: its world-space normal (zero when the surface carries none).
 * - `paint_bake_tangent`: its world-space tangent (zero when the surface carries none), which
 *   with the normal is the TBN frame a tangent-space Normal Map is remapped through.
 * - `paint_bake_tangent_sign`: the float bitangent sign, +1 where the surface has none.
 * - `paint_bake_uv`: the mesh UV, which is what a shader's UV coordinate reads.
 *
 * A cell is kept only when all four of its corner texels are valid, so neither the empty space
 * around the UV islands nor an island border blended with zeros shades.
 *
 * Vertex samples are nearest-texel while the rasterizer interpolates them across a cell, so a
 * texel's value at the pixel center is a blend of its neighbours rather than exactly the texel's
 * own: an approximation, adequate for a coordinate source that varies as smoothly as an object or
 * generated coordinate does.
 *
 * Returns null when \a surface is empty, or when either side exceeds #BAKE_SURFACE_PROXY_MAX_SIDE.
 * The grid is O(width * height) in both vertices and memory: about 166 bytes per vertex (the six
 * float3 attributes, the sign scalar, per-corner UVs and the computed edges), so a 2048-side
 * surface is roughly 0.68 GiB of proxy. A caller that gets null bakes on the CPU instead.
 */
Mesh *bake_surface_proxy_mesh(Main &bmain, const PaintMaterialCompositeSurface &surface);

/**
 * Rewire every coordinate source of \a material's node graph -- its own tree and every group tree
 * it reaches -- to the `paint_bake_*` attributes of #bake_surface_proxy_mesh.
 *
 * A linked `Object`, `Generated`, `Normal` or `UV` output of a Texture Coordinate node becomes an
 * Attribute node (geometry domain) reading the matching attribute, and its consumers are relinked
 * to that node's `Vector` output. A UV Map node with an empty `uv_map` becomes `paint_bake_uv` the
 * same way; New Geometry's `Position` becomes `paint_bake_world_position` and its `Normal`
 * `paint_bake_normal`. Its `Tangent` is the orco-radial tangent EEVEE computes there
 * (`gpu_shader_material_geometry.glsl`), not the surface's UV tangent the proxy carries, so it is
 * refused. A Tangent node's output becomes `paint_bake_tangent` only in its UV-map mode with an
 * empty (active) map -- the frame the surface was rasterized with. Its radial/orco mode builds a
 * tangent from the orco
 * axes and is not the surface's UV tangent; a named map cannot be checked against the surface's
 * single map here, so it is a refusal too.
 *
 * A linked tangent-space Normal Map, or a Bump node whose `Normal` input is *unconnected*, is not
 * relinked to an attribute: its output is a set of coefficients in the surface's tangent frame, and
 * the proxy only has its own identity plane. Every consumer of that output is instead relinked
 * through an inline TBN remap built in the same tree,
 * `N_world = normalize(T * Np.x + B * Np.y + N * Np.z)` with `B = sign * cross(N, T)`, where `T`,
 * `N` and `sign` are `paint_bake_tangent`, `paint_bake_normal` and `paint_bake_tangent_sign`. The
 * result is the world-space normal a tangent-space map produces on the original object for every
 * unmirrored object; a mirrored (negative-determinant) object transform flips the stored bitangent
 * sign the way EEVEE's `OBJECT_NEGATIVE_SCALE` does.
 *
 * A Bump node with a linked `Normal` input is a refusal (CPU fallback): its output then perturbs
 * that input, which on the proxy is already world space, so reading it as tangent-space
 * coefficients would apply the frame twice. A Bump whose Normal input is unconnected goes through
 * the remap, with a documented approximation: its height derivatives are taken in the proxy's UV
 * space rather than divided by the original surface's |dPdu|/|dPdv|, so the perturbed direction is
 * remapped correctly but the relief strength can differ from a render on the object. A spike whose
 * tolerance the difference exceeds is expected to look slightly flatter or stronger, not inverted;
 * if that ever proves unacceptable the Bump node should be added back to the refusals while Normal
 * Map stays supported.
 *
 * Returns false when a linked output cannot be expressed on the proxy. The whole reachable graph is
 * pre-scanned before anything is rewritten, so a refusal leaves it untouched; should node creation
 * fail during the rewrite, the caller discards the material copy rather than rendering it. The
 * refusals cover the Camera, Reflection and Window outputs of Texture Coordinate, a Normal Map in
 * object space (`SHD_SPACE_OBJECT` / the legacy Blender-object space: an absolute direction the
 * proxy's plane cannot carry), a Bump with a linked Normal input, a Tangent node's radial mode or
 * named map, and any linked New Geometry output other than Position/Normal. A world-space
 * Normal Map is left as it is, since its output does not depend on the surface at all. Such
 * material stacks fall back to the CPU path: refusing is safer than baking wrong normals.
 *
 * Callers retarget a localized copy of the material, never the user's tree.
 *
 * Known limitations, deliberate rather than failures: a UV Map node naming a specific map is left
 * as it is (the proxy has one UV map); an Attribute node already present in a source material
 * reads the proxy mesh's attributes, not the original mesh's; and a surface without tangents (no
 * UV map, or corner normals unavailable) gives the remap a zero tangent, so a tangent-space normal
 * map bakes relative to the surface normal alone. The rasterizer fills the frame for the ordinary
 * tri/quad and n-gon cases alike.
 */
bool bake_surface_coordinates_retarget(Main &bake_main, Material &material);

/**
 * Whether \a material's graph -- its own tree and every group tree it reaches -- can be retargeted
 * onto the surface proxy's attributes.
 *
 * A read-only pre-scan with the same rules as #bake_surface_coordinates_retarget, run against the
 * original material without a copy or any mutation. A false answer means a per-object shader bake
 * would have to be abandoned after preparing its images, so the caller sends the freeze straight to
 * the CPU composite instead. A material without a node tree answers false.
 */
bool bake_surface_coordinates_supported(const Material &material);

/**
 * Bake \a params.targets of \a params.material into one #Image each, on the unit UV square -- or,
 * when \a params.row is a stack row whose material's canvas is UDIM, once per tile of the stack's
 * tile list, each render covering that tile's UV square and landing in the target's own tile.
 *
 * Preflight, target creation and the link write happen on the calling thread before this returns.
 * The render and the pixel write-back run in a #wmJob unless \a params.blocking. \a wm / \a win may
 * be null only when \a params.blocking is true.
 */
MaterialBakeToImagesResult material_bake_to_images(Main &bmain,
                                                   wmWindowManager *wm,
                                                   wmWindow *win,
                                                   const MaterialBakeToImagesParams &params);

/**
 * Whether \a customdata is the job of a bake started with #MaterialBakeToImagesParams::freeze_targets.
 * False for null. A #wmJob kill predicate reads this to spare a freeze it still wants.
 */
bool material_bake_job_is_freeze(const void *customdata);

/** What a target image created by #bake_target_image_create is for. */
enum class BakeTargetKind {
  /** A stack row's bake map, full size, linked back to the material. */
  Row,
  /** Like Row, but 1x1 until the render's own buffer lands. */
  Placeholder,
  /** A source-graph cache map, owned by the material's cache array only. */
  SourceCache,
  /** Like SourceCache, but 1x1 until the render's own buffer lands. */
  SourceCachePlaceholder,
};

/**
 * Create a target #Image for (\a material, \a channel) exactly as the bake does, linked back to the
 * material. Exposed for tests so the colorspace contract of a baked map can be checked without a
 * render; production reaches it through #material_bake_to_images.
 *
 * With the Placeholder kinds the image only holds a 1x1 buffer (the link still records \a size);
 * the caller is expected to hand it a full-size render buffer afterwards.
 *
 * With the SourceCache kinds the image is a source-graph cache map instead: named "<Material>
 * <Channel> Source", marked internal like every map the stack owns, and carrying no bake link and no row
 * stamp -- the material's #Material::paint_layers_source_images array is its only owner and the
 * stored hash its only validity claim.
 *
 * With \a tiled the image is a UDIM one (#IMA_SRC_TILED): a bake that covers the stack's tiles
 * writes one tile per render, and each tile the write is first to touch is generated at the
 * render's size. A tiled target is never a placeholder, since a tile has to exist at its real side
 * before a per-tile write can land in it.
 */
Image *bake_target_image_create(Main &bmain,
                                Material &material,
                                eMaterialPaintChannel channel,
                                int size,
                                const char *layer_id,
                                uint64_t current_hash,
                                BakeTargetKind kind = BakeTargetKind::Row,
                                bool tiled = false);

/**
 * Write a rendered scene-linear buffer into \a image exactly as the completion callback does, into
 * the one buffer of a plain image or into \a tile_number's own tile for a UDIM image -- whose tile
 * is generated at the render's size when the image does not have it yet. A byte image is written
 * through its own colorspace (a color map encodes to sRGB bytes, a data map stays unchanged).
 * Exposed for tests alongside #bake_target_image_create.
 */
void bake_target_image_write_back(Image &image,
                                  const ImBuf &rendered,
                                  int tile_number = PAINT_TILE_NUMBER_BASE);

/**
 * Bring a reused map to the colorspace its channel needs, converting the pixels out of a legacy
 * display space first. Exposed for tests alongside #bake_target_image_create.
 */
void bake_target_image_normalize_colorspace(Image &image, eMaterialPaintChannel channel);

/**
 * Render the maps every Material row of the layered material \a ma is due for
 * (#BKE_paint_layers_material_row_due): one job per row, from a copy of its source, into the row's
 * own maps. The maps are handed to the row before the render starts and the row is told when they
 * land. A row whose render for the current state is already running is left to it. Called on the
 * main thread after the depsgraph update, for every layered material of the file.  force_preview
 * asks for the maps of the row being edited as if an Image Editor showed the composite (Update Now).
 *  forced_rows names Material rows rendered at their own size now, whatever their bake mode and
 * whether they are being edited (#BKE_paint_layers_material_row_render_forced_wanted): the maps a
 * consumer needs before it can read them. \a blocking renders on the calling thread and returns with
 * the maps landed, for a one-way consumer (a bake of the row into a texture) that reads them at
 * once.
 */
void material_bake_layered_rows_ensure(Main &bmain,
                                       Material &ma,
                                       bool force_preview = false,
                                       Span<bUUID> forced_rows = {},
                                       bool blocking = false);

/** \} */

}  // namespace blender::ed::material_bake
