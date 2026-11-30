/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * Internals of the bake (`paint_layers_bake.cc`, `paint_layers_bake_job.cc`,
 * `paint_layers_bake_material_rows.cc`) and of the bake side of a
 * CPU-computed mask effect (`paint_layers_bake_mask_effect.cc`), shared between them. They stay out of
 * `paint_layers_intern.hh` because nothing beside the bake reads them: the planner's branches are
 * their only callers.
 */

#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>

#include "BLI_function_ref.hh"
#include "BLI_map.hh"
#include "BLI_set.hh"
#include "BLI_span.hh"
#include "BLI_vector.hh"
#include "BLI_uuid.h"

#include "BKE_paint_layers.hh"
#include "BKE_paint_layers_tile.hh"

#include "BKE_image_partial_update.hh"

#include "BLI_rect.h"

#include "DNA_material_types.h"

#include "IMB_imbuf_types.hh"

#include "paint_layers_intern.hh"

namespace blender {

struct Image;
struct PaintMaterialCompositeSurface;
struct Scene;
struct ViewLayer;
struct Main;
struct MaterialPaintChannelInfo;

/**
 * The map of \a layer in \a channel at \a size (and \a height tall, when the canvas is not square),
 * made when it is missing or of another size or format.
 *
 * \param floatbuf: keep the values as float. A map of the wrong format cannot be reused: the pixel
 *                  writers index one buffer or the other, and a byte map read as float (or back)
 *                  would be a different picture.
 * \param object_num: the objects the map serves; non-zero makes it a UDIM map.
 * \param tile_numbers: the UDIM tiles a tiled map has to hold. Empty means the single-tile scheme,
 *                      1001 + index for each object (see #PaintLayersBakeTarget::uv_tiles).
 * \param height: the map's height, or zero for the square \a size. A canvas Material row with a
 *                 non-square canvas hands its canvas height here; the value buffers the writers
 *                 take are laid out at the map's own width and height.
 */
Image *bake_service_image(Main &bmain,
                          MaterialPaintLayer &layer,
                          int channel,
                          int size,
                          bool is_color,
                          bool floatbuf,
                          int object_num,
                          Span<int> tile_numbers = {},
                          int height = 0);

/**
 * Whether #bake_service_image would hand back the map \a layer already holds for \a channel: the
 * slot is live and matches the requested size, format, tiled scheme and tile set. False when the
 * service would replace the map or grow a blank tile into it, so the caller must render whole.
 */
bool bake_service_image_would_reuse(const Main &bmain,
                                    MaterialPaintLayer &layer,
                                    int channel,
                                    int size,
                                    bool floatbuf,
                                    int object_num,
                                    Span<int> tile_numbers = {},
                                    int height = 0);

/**
 * The map identities a plan may lay a rectangle into: the channel maps and the coverage that stood
 * and are service-reusable at plan time. A uid is zero when the map is missing, dead, would be
 * replaced, or a requested tile is missing -- a tile another object would grow later is not a
 * standing map for this plan, so no object may band into the blank tile.
 */
std::array<uint32_t, PAINT_MATERIAL_CHANNEL_NUM> bake_plan_standing_map_uids(
    Main &bmain,
    MaterialPaintLayer &layer,
    int size,
    int object_num,
    Span<int> tile_numbers,
    uint32_t &r_coverage_uid);

/** One render of an object's tile block: a UV tile and the image tile it is written to. */
struct PaintLayersBakeTilePair {
  /** The UDIM tile of the object's UVs the surface rasterizes. */
  int uv_tile = PAINT_TILE_NUMBER_BASE;
  /** The tile of the bake's maps the result lands in, and the composite's tile for the render. */
  int image_tile = PAINT_TILE_NUMBER_BASE;
};

/**
 * The renders \a target's block takes, one per UV tile with geometry. The single-tile scheme gives
 * the one pair it always had: \a object_index names the image tile, the UV tile is where the
 * object's UVs sit.
 */
/**
 * Whether \a image is still one of \a bmain's images. A bake slot can keep a pointer to an image an
 * undo or a file reset freed; the address is compared without dereferencing it, so a caller must ask
 * this before reading anything from the slot (see #bake_service_image).
 */
bool bake_service_image_is_live(const Main &bmain, const Image *image);

Vector<PaintLayersBakeTilePair> bake_target_tile_pairs(const PaintLayersBakeTarget &target,
                                                       int object_index);

/**
 * Every image tile the blocks of \a objects cover, the whole rectangle of each block: a tile of the
 * rectangle no triangle reaches is still created, so a sample there reads an empty texel instead of
 * a missing tile.
 */
Vector<int> bake_targets_image_tiles(Span<PaintLayersBakeTarget> objects);

/**
 * Give every target its UDIM block: the bounding box of the UDIM tiles the object's UVs have
 * geometry in, shelf-packed in rows of #BAKE_TILE_BLOCK_COLUMNS tiles and capped at
 * #BAKE_TILE_BLOCK_TILES_MAX tiles in all. Fills `uv_tiles`, `uv_tile_min`, `block_size` and
 * `block_origin` on success. On failure (a UV outside the grid, a block wider than the columns,
 * more than the tile cap) returns false and leaves every target unchanged; callers report
 * #PAINT_LAYERS_BAKE_OBJECTS_TILES.
 *
 * One placement rule for the row bake and for Frozen's per-object snapshot. \a start_column
 * leaves the leading tiles of the first row free; Frozen passes one when more than one object is
 * placed, so tile 1001 stays a defined empty fallback for objects that have no block yet, and zero
 * for a lone object, whose block takes 1001 itself.
 */
bool paint_layers_bake_targets_blocks_assign(MutableSpan<PaintLayersBakeTarget> targets,
                                             int start_column = 0);

/** The map \a channel's bake stores as float rather than bytes; see #bake_service_image. */
bool bake_channel_needs_float(const MaterialPaintLayer &layer,
                              const MaterialPaintChannelInfo &info);

/**
 * Release the maps of \a layer's bake in the channels a render just left out. A channel the row no
 * longer takes part in (switched off, or a record the row no longer lays) is not rendered again, so
 * its map from an earlier bake would otherwise stand in for the row and show what the row stopped
 * laying. The caller tags #MA_PAINT_LAYERS_REGEN, as for #bake_maps_release.
 */
void bake_stale_channel_maps_release(Main &bmain,
                                     MaterialPaintLayer &layer,
                                     const Span<int> written_channels);

/**
 * Whether the row's bake subscription reports pending pixel edits. Unlike
 * #BKE_paint_layers_bake_changed_region, a full-update mark counts too: it sets
 * #BakeLayerSubscription::changed with no rectangle (#BKE_paint_layers_bake_notice_changes).
 */
bool bake_row_subscription_changed(const Material &ma, const MaterialPaintLayer &layer);

/**
 * Whether a mask effect item waits for the running stroke to end before its re-bake: the same
 * policy a row's content effect runs on, with the grey's map standing where the row's maps do.
 */
bool mask_effect_deferred_by_stroke(const Material &ma, const MaterialPaintLayer &layer);

/**
 * Append the maps \a row itself reads to \a r_images: its channel maps, the maps of its bake and,
 * for a row that reads a material, the textures that material shows live. A reader also brings the
 * maps of the slice it reads (see #bake_collect_slice_images).
 */
void bake_collect_row_maps(const Material &ma,
                           const MaterialPaintLayer &row,
                           blender::Vector<Image *> &r_images,
                           blender::Vector<bUUID> &visited);

/**
 * The structural hash of what the mask effect item \a layer's grey reads: the items before it and
 * what they render from. Zero when the item is in no mask stack yet, so there is no input to hash;
 * the caller folds the value in only then, keeping the mix step where the other hashes live.
 */
uint64_t bake_mask_effect_input_hash(const Material &ma, const MaterialPaintLayer &layer);

/**
 * The side \a row's grey lays on: the mask's canvas, which the base mask's map (or the material
 * canvas) decides. Zero when no map of the owner has dimensions yet.
 */
int bake_mask_effect_size_for(const Material &ma, const MaterialPaintLayer &row);

/**
 * As #bake_write_image, for a source sampled as it is written: \a fill_row is called per row with
 * the row's \a y and the buffer's width, and fills \a width straight RGBA floats into \a r_row. A
 * row scratch is all the source holds -- a map's width wide -- so a source that already exists as
 * a buffer of its own proportions (the mask effect's grey) never needs a second copy of the whole
 * picture to land in the map. The store path -- the buffer choice, the encoding, the premultiply
 * and the changed mark -- is the flat writer's own, so a row source and a flat one land in the map
 * alike.
 */
void bake_write_image_rows(
    Image &image,
    const bool is_color,
    const int *rect,
    const int tile_number,
    const FunctionRef<void(const int y, const int width, float *r_row)> fill_row);

/**
 * Render the CPU-computed mask effect's grey of \a layer (a mask item) into its own bake: the grey
 * the mask effect cache holds, resampled from the row's canvas to the \a size-square map. True when
 * the map was written.
 *
 * \param objects: the objects of a grey that reads the surface
 *                 (#paint_layers_bake_node_reads_surface); the grey is then rendered per object and
 *                 UV tile into one tiled map, as a row's per-object bake is. Empty writes the one
 *                 map shared by every object.
 * \param changed_region: the rectangle whose inputs changed since the grey map was last written, or
 *        null for the whole canvas. Only the shared map takes it -- the per-object path writes every
 *        tile whole, since no single band names all of them. A fresh or replaced map writes whole
 *        too, having no previous result outside the band to keep.
 */
bool bake_mask_effect_row_write(Main &bmain,
                                Material &ma,
                                MaterialPaintLayer &layer,
                                int size,
                                Span<PaintLayersBakeTarget> objects = {},
                                const rcti *changed_region = nullptr);

/**
 * The side the result of \a effect (which owns it, #paint_layer_effect_owns_result) lays on: its
 * row's canvas. Zero when no map of the row has dimensions yet.
 */
int bake_effect_size_for(const Material &ma, const MaterialPaintLayer &effect);

/**
 * Compute the result of the effect \a effect that owns it and write it into the effect's own bake:
 * one map per channel the effect filters, then the bake's hash and subscription. The effect
 * cache's entry the compute answered through stays: it is the base the next regional patch builds
 * on, and only the cache's LRU budget retires it. True when any map was written.
 *
 * \param changed_region: the rectangle of the effect's canvas whose inputs changed since the maps
 *        were last written, or null to compute the whole canvas. The worker job resolves the same
 *        region at its creation and lays it from the stored buffer at its commit (see
 *        #bake_effect_region_resolve). Only the part of each map the compute answers for is
 *        written: a channel the compute returns an empty valid region for is skipped, its map
 *        already holding the result, and when no channel ends up writing, the finalize still runs
 *        -- the hash is stamped and the subscription re-created with a drain -- so the row stops
 *        being stale without its maps being touched. A channel whose map #bake_service_image
 *        replaced is written whole from the buffer the compute answered with; only a channel the
 *        compute could not answer leaves the bake unfinalized and stale for the next plan.
 */
bool bake_effect_row_write(Main &bmain,
                           Material &ma,
                           MaterialPaintLayer &effect,
                           const rcti *changed_region = nullptr);

/**
 * The rectangle of \a effect's result whose inputs changed since its maps were last written, or
 * null when the whole canvas has to be computed. The trust rules are the ones the inline writer
 * (#bake_effect_row_write) lays a region under: the maps still stand, the description hash still
 * matches, no drag-reduced bake is owed, and no step of the row remaps an edit out of the
 * rectangle. The job's creation asks the same question when it queues the effect, so the worker
 * and the commit can narrow their dispatches and writes the way the inline path does.
 */
const rcti *bake_effect_region_resolve(const Material &ma,
                                       const MaterialPaintLayer &effect,
                                       rcti &r_region);

/**
 * The rectangle of a mask item's grey whose inputs changed since its map was last written, or null
 * when the whole canvas has to be written. The trust rules are the owned effects'
 * (#bake_effect_region_resolve), except that a mask item has no chain of its own effects and so no
 * content footprint: the band the subscription reports is taken as it is. A grey that reads an
 * Anchor Point's slice, a transform item, a surface path and a step of the owner row that moves
 * texels (a Decal, a folded projection, a remapping, a transform effect) all write whole.
 */
const rcti *bake_mask_effect_region_resolve(const Material &ma,
                                            const MaterialPaintLayer &layer,
                                            rcti &r_region);

/**
 * Whether the effect \a effect that owns its result has none current and nothing keeps it from
 * getting one: its bake is not valid, it is not switched off or hidden and its row has a canvas.
 * A stroke that defers the compute does not clear it, so the stale signal stays up until the plan
 * after the stroke has had it computed.
 */
bool bake_owned_effect_pending(const Material &ma, const MaterialPaintLayer &effect);


/* -------------------------------------------------------------------- */
/** \name Runtime
 *
 * The per-material state `paint_layers_bake.cc` owns (see #bake_runtime).
 * \{ */

struct BakeSubscriptionSource {
  Image *image = nullptr;
  PartialUpdateUser *user = nullptr;
};

struct BakeLayerSubscription {
  bUUID marker = {};
  bool changed = false;
  /** Union of the changed rectangles, valid while #has_region; false means a full re-bake. */
  bool has_region = false;
  int xmin = 0, xmax = 0, ymin = 0, ymax = 0;
  Vector<BakeSubscriptionSource> sources;
};

/**
 * A map a layer's bake wrote, as the pass that stamped the layer's hash saw it: the Image, its
 * session id and the pixel version it had then. A memfile undo re-reads a changed image from the
 * file into a new data-block (and a new #ImageRuntime), while the hash stored beside the row rides
 * the decoded material. Comparing the two tells a map the decode rolled back from the one this
 * session wrote. Both readers are safe against a freed image: #BKE_paint_layers_undo_validate
 * compares only after it checked the pointers against the live set, and
 * #BKE_paint_layers_bake_maps_are_current short-circuits on an address that no longer matches, so
 * a pointer from the read is dereferenced only when the identity already agrees.
 */
struct BakeMapRef {
  const Image *image = nullptr;
  /** #ID::session_uid, so a new data-block that reuses the freed one's address is still another map. */
  uint32_t session_uid = 0;
  uint64_t pixel_version = 0;
};

/** The hashes a Material row's bake was started from and did not land from: not retried as is. */
struct BakeFailure {
  uint32_t hash[2] = {};
  uint32_t source[2] = {};
  /** The render that failed was a preview; the render at the row's own size is another one. */
  bool preview = false;
};

/**
 * The raster state of a Text Decal row lives in `paint_layers_text_decal_intern.hh`: it is parallel
 * to this planner, not one of its caches.
 */

struct BakeMaterialRuntime {
  /**
   * The material that owns this entry. Used so the free path of a same-`session_uid` material (the
   * old ID during a memfile undo) does not delete the entry the re-read ID still uses.
   */
  const Material *owner = nullptr;
  Vector<BakeLayerSubscription> layers;
  /**
   * The bake size of a row whose bake structure the AUTO rules released: the structure is the only
   * copy of the size, but the size is the user's choice rather than part of the cache, so the row's
   * next bake takes it from here instead of the content dimensions.
   */
  Map<UUID, int> dropped_size;
  /**
   * Material rows whose last bake was cancelled or failed, by marker. A render that cannot finish
   * would otherwise be started again by every scene update; the row waits for something to change
   * (the source, the row) or for an explicit retry.
   */
  Map<UUID, BakeFailure> failed;
  /**
   * The maps each layer's last bake wrote, by layer marker (#BakeMapRef). Filled where the hash is
   * stamped, compared after a memfile decode: see #BakeMapRef.
   */
  Map<UUID, std::array<BakeMapRef, PAINT_MATERIAL_CHANNEL_NUM>> baked_maps;
  Map<UUID, BakeMapRef> baked_coverage;
  /**
   * The shape each Material row last gave its group (#paint_layer_material_live_signature), by
   * marker: what the scene update compares against to know a source edit changed what the
   * generator builds.
   */
  Map<UUID, uint64_t> live_signature;
  /**
   * What each Material row last read of its source, by marker: the source material's content hash
   * for a FULL row, the referenced row's subtree hash for a narrowed one. The scene update compares
   * it to know a source change must make the row's rendered maps stale even when the shape of its
   * group did not move -- a row or a map added to a layered source, say. Entries of rows the stack
   * no longer holds are dropped by #BKE_paint_layers_material_sources_notice, so the map does not
   * grow with add/remove churn; only rows that lay maps are hashed (the narrowed hash is O(subtree)
   * per row per regen, the FULL one is the memoized tree hash).
   */
  Map<UUID, uint64_t> source_content;
  /**
   * What the Normal read in the source when the last landed render of each Material row started, by
   * marker: a source edit that leaves it alone is no reason to render when only the Normal is.
   * Runtime only; a row read from a file renders once on its first edit.
   */
  Map<UUID, uint64_t> normal_hash;
  /**
   * Material rows whose last landed render was partial (#bake_row_maps_partial): the maps of the
   * channels the shader shows live were not rendered, so what reads them (an Image Editor) needs a
   * full render before it can trust them.
   */
  Set<UUID> partial_rows;
  /** What a started render recorded about itself, by the full source hash it started from. */
  struct StartedRender {
    uint64_t normal_hash = 0;
    bool partial = false;
  };
  Map<uint64_t, StartedRender> started;
  /**
   * The surface identity each Object/Generated row was rendered from, by row marker
   * (#BKE_paint_layers_gradient_surface_identity). An edit of the geometry, of the UV layer or of
   * the shading (sharp flags, custom normals), or a move/rotation of the object, moves it and the
   * row's bake is stale without any description change, since the surface normals are world-space.
   */
  Map<UUID, uint64_t> object_identity;
  /**
   * Why an Object/Generated row cannot be baked right now, by row marker
   * (#ePaintLayersBakeObjectIssue). What the Bake panel shows beside a row that stays live.
   */
  Map<UUID, int> object_issue;
};

/**
 * Seconds without an edit of the source before the active row is rendered for a channel that no
 * live form stands in for (the Normal of a Bump). Counted from the last edit, so dragging a value
 * that moves it renders nothing until the hand stops.
 */
constexpr float MAP_ONLY_EDIT_DELAY_SECONDS = 3.0f;

/** Whether \a layer is a row \a ma keeps a bake for (a stack row, a correction or a mask item). */
bool bake_row_owned(Material &ma, const MaterialPaintLayer &layer);

/**
 * Whether \a layer's maps carry a tile for every object the planner last resolved. The shader may
 * stand in only then: a missing tile would show another object's pixels.
 */
bool bake_tiles_ready(const Material &ma, const MaterialPaintLayer &layer);

/**
 * Whether the bake of \a layer is one map for every object. Same as
 * #BKE_paint_layers_generator_subtree_is_shared_bakeable, which sees only the node's own subtree
 * and so cannot know a mask effect item reads the surface through the items before it.
 */
bool bake_node_is_shared(const Material &ma, const MaterialPaintLayer &layer);

/**
 * Whether the mapping of \a layer is folded into its bake instead of keeping the row live: a UV
 * remap of a row that carries an enabled CPU-computed effect (Noise, Blur), or
 * the projection of such a row (#paint_layer_row_folds_into_bake). Defined in
 * `paint_layers_bake_hash.cc`; the coverage culling (`paint_layers_bake_coverage.cc`) asks it too,
 * because a folded mapping moves an edit of the map to the mapped rectangle.
 */
bool bake_own_mapping_folds(const Material &ma,
                            const MaterialPaintLayer &layer,
                            const bool cpu_in_subtree);

/** The bake runtime of every material, by #ID::session_uid. Hold #bake_runtime_mutex around it. */
Map<uint32_t, BakeMaterialRuntime> &bake_runtime();
/** Guards #bake_runtime; see its definition for the rules. */
std::mutex &bake_runtime_mutex();

/** \} */

/* -------------------------------------------------------------------- */
/** \name Planner helpers shared with the worker job and the pixel writers
 * \{ */

/** The record of \a object_uid, placed at the block origin (\a tile_x, \a tile_y) of its tiles. */
MaterialPaintLayerBakeTile *bake_tile_ensure(MaterialPaintLayerBake &bake,
                                             uint32_t object_uid,
                                             int tile_x,
                                             int tile_y);
void bake_tile_object_indices_set(const Material &ma, const PaintLayersBakeTargets &targets);
void bake_tile_object_indices_clear(const Material &ma,
                                    const Scene *scene,
                                    const ViewLayer *view_layer,
                                    const PaintLayersBakeView *view);
void bake_pixel_store_float(const float rgba[4], float r_store[4]);
/**
 * Store a packed block of \a count straight-RGBA pixels of one map row: the colour encoded into
 * \a colorspace in one OCIO call (when \a is_color), then every component quantized to bytes and the
 * alpha clamped. \a scratch is \a count RGBA floats owned by the caller and reused across rows; it
 * may be \a rgba itself (the conversion is then in place).
 */
void bake_pixel_store_byte_row(const float *rgba,
                               int count,
                               bool is_color,
                               const ColorSpace *colorspace,
                               float *scratch,
                               uchar *r_store);
void bake_pixel_store_byte(const float rgba[4],
                           bool is_color,
                           const ColorSpace *colorspace,
                           uchar r_store[4]);
/**
 * Write a stored map buffer, or only \a rect of it. Returns false when the image or its pixel
 * buffer cannot be acquired, so the caller must not treat the channel as written.
 */
bool bake_write_stored_image(Image &image,
                             bool stored_float,
                             const void *stored,
                             const int *rect,
                             int tile_number = 0,
                             int stored_width = 0);
void bake_image_pixels_changed(Image &image,
                               ImBuf &ibuf,
                               int tile_number,
                               const int *rect = nullptr);
void bake_object_identity_record(const Material &ma,
                                 const MaterialPaintLayer &layer,
                                 uint64_t identity);
bool bake_row_is_hidden(const Material &ma, const MaterialPaintLayer &layer);
bool bake_row_release_apply(Main &bmain,
                            Material &ma,
                            MaterialPaintLayer &layer,
                            BakeRowRelease release);
/** The side \a row bakes at when it has none stored: the first map it has dimensions for. An ATLAS
 * row stores packed islands but bakes the logical canvas, so its side is the footprint's longest
 * edge (the stored atlas width only when the layout names no area). Defined in
 * `paint_layers_bake.cc`; exposed for the tests. */
int bake_size_from_content(const Material &ma, const MaterialPaintLayer &row);

/** What the C1 probe decided an ATLAS row's bake must do. */
enum class BakeAtlasRowPlan {
  /** Not an ATLAS row: the ordinary size and render path stands. */
  None,
  /** The ATLAS row is ready: expand after the gates, render the full canvas, re-apply after. */
  ExpandAndRepack,
  /** C1 cannot bake this row this pass (a shared map, or an explicit side the logical canvas
   *  cannot be packed at). The payload and maps are left exactly as they were; the row stays
   *  stale and a later plan retries. */
  Skip,
};

/**
 * The C1 probe of an ATLAS row, run before its side reaches the targets or the surface build. An
 * ATLAS row bakes the full logical canvas, so \a r_size is pinned to the layout's logical side;
 * the stored atlas side is never the render's.
 *
 * Two refusals return #BakeAtlasRowPlan::Skip and touch nothing: a map shared with another row
 * (#BKE_paint_layers_content_maps_shared), which the repack would move under its other reader, and
 * an explicit user side that differs from the logical side. Neither may clear the layout here:
 * clearing it without a full render would describe packed maps as a FULL canvas. The user can
 * clear the layout or set the side back; a later full-size bake can migrate.
 *
 * \param r_regions: the entry islands, to be re-applied after a successful full-map render.
 */
BakeAtlasRowPlan bake_atlas_row_probe(Main *bmain,
                                      Material &ma,
                                      MaterialPaintLayer &layer,
                                      int &r_size,
                                      PaintLayerContentRegions &r_regions);

/**
 * Expand the entry islands of an ATLAS row to the full logical canvas before its render. A refusal
 * (a multi-tile or unreadable map) happens before any map moves -- the repack validates every
 * target first -- so this function leaves the payload and the stored maps exactly as they were and
 * returns false. The caller skips the bake for this pass: the row stays stale, which is honest; a
 * later plan retries. It must never clear the layout on refusal, or FULL readers would treat the
 * packed maps as a full canvas.
 */
bool bake_atlas_row_expand(Material &ma, MaterialPaintLayer &layer);

int bake_size_for(const Material &ma, const MaterialPaintLayer &row);
/**
 * Whether every source image of \a layer with a known size is \a width by \a height. The planner
 * takes its changed-region band scaled by one channel's dimensions; a row whose sources differ in
 * size has no single scale, so the band is refused (see #BKE_paint_layers_bake_plan_run).
 */
bool bake_row_band_dimensions_match(const Material &ma,
                                    const MaterialPaintLayer &layer,
                                    int width,
                                    int height);
int bake_row_object_issue(const Material &ma,
                          const MaterialPaintLayer &layer,
                          const PaintLayersBakeView &view);
void bake_object_identities_notice(Material &ma, const PaintLayersBakeView &view);
bool bake_row_is_candidate(const Material &ma, const MaterialPaintLayer &layer, int object_issue);
void bake_gradient_row_report(const MaterialPaintLayer &layer,
                              int size,
                              bool sync,
                              double seconds,
                              Span<int> channels,
                              double delta_mib,
                              int retained_results,
                              double retained_mib);
bool bake_any_row_needs_surface(const Material &ma);

/**
 * Whether \a layer or a row below it folds a projection into its bake
 * (#paint_layer_row_folds_into_bake), or a projection nested under a row whose subtree has a
 * CPU-computed effect (#paint_layer_node_folds_into_bake). Such a row reads the surface of the
 * object it is baked for, which a worker job takes as a snapshot
 * (#PaintMaterialProjectionSnapshot).
 */
bool bake_subtree_folds_projection(const Material &ma, const MaterialPaintLayer &layer);

/**
 * Collect the controller objects of every projected row of \a ma (the layers, their effects and
 * mask items): the Empties whose matrices a snapshot has to carry. Main thread.
 */
void bake_projection_controllers_collect(const Material &ma,
                                          Vector<const Object *> &r_controllers);

/**
 * The surface an Object or Generated bake of \a layer renders through, or null when its subtree
 * reads no object geometry at all.
 */
std::shared_ptr<const PaintMaterialCompositeSurface> bake_surface_build(
    const MaterialPaintLayer &layer,
    const PaintLayersBakeTarget &target,
    int size,
    int uv_tile = 0);

/* The bake-drag state lives in `paint_layers_bake_drag.cc`; the planner and the bake read it. */

/** Whether a handle drag marks \a ma now (an expired mark reads as ended). */
bool bake_drag_active(const Material &ma);

/** The size \a layer owes when it was baked reduced by a drag, or 0. */
int bake_drag_full_size(const Material &ma, const MaterialPaintLayer &layer);

/** Whether \a layer holds a reduced bake and no drag is running any more: the full bake is due. */
bool bake_drag_reduced_owes(const Material &ma, const MaterialPaintLayer &layer);

void bake_drag_reduced_remember(const Material &ma, const MaterialPaintLayer &layer, int size);

/** Drop the record of \a layer; true when it had one. */
bool bake_drag_reduced_forget(const Material &ma, const MaterialPaintLayer &layer);

/** Drop every mark and reduced row that names \a material_uid. */
void bake_drag_forget_material(uint32_t material_uid);

/** \} */

/* -------------------------------------------------------------------- */
/** \name Worker job GPU precompute
 *
 * The worker of a heavy bake has no GPU context, so the GPU-computed results of the owned effects
 * it serves are produced ahead of it, on the main thread, while its job is created
 * (#BKE_paint_layers_bake_job_create) and stored in the job for the worker to take.
 * \{ */

/**
 * The byte budget a job's creation may spend precomputing GPU results on the main thread, and its
 * setter (tests drive the fallback with a spent budget). One 4K channel in float is 256 MiB, so the
 * default keeps the peak, and the main-thread freeze it costs, within a couple of channels; channels
 * past it stay on the worker's CPU path as a refused one does.
 */
size_t paint_layers_bake_gpu_precompute_budget();
void paint_layers_bake_gpu_precompute_budget_set(size_t bytes);

/** \} */

}  // namespace blender
