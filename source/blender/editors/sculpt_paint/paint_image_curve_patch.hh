/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup edsculpt
 *
 * Live 2D Curve Patch session for the Image Editor (SPACE_IMAGE, SI_MODE_PAINT,
 * PaintMode::Texture2D).
 *
 * The session owns the canonical UV-space edit curve (#bke::CurvesGeometry) for one in-progress
 * patch, plus everything that must survive across restore-and-re-stamp cycles without rewriting
 * pixels more than once. It is intentionally NOT a DNA / RNA data-block -- it is editor runtime
 * state, the same way the 3D Sculpt Curve Patch session lives on `SculptSession`. Modal hit
 * testing and overlay drawing (Stage 7) call back into
 * #image_curve_patch_session_active_get() to discover the live session.
 *
 * Lifetime: bound to the editor's brush modal handler. Born at the end of the anchor stroke
 * (Stage 6), adopted by the modal operator (Stage 7) for editing, and destroyed either on Enter
 * (commit) or on Esc / wrong context (cancel).
 */

#pragma once

#include "BLI_math_vector_types.hh"
#include "BLI_rect.h"
#include "BLI_span.hh"
#include "BLI_uuid.h"
#include "BLI_vector.hh"

#include "BKE_curve_patch.hh"
#include "BKE_curves.hh"

#include "ED_paint.hh"

#include "paint_curve_patch_document.hh"
#include "paint_curve_patch_live.hh"
#include "paint_curve_patch_session.hh"
#include "paint_image_written_bounds.hh"

#include <memory>
#include <optional>

struct ImagePool;

namespace blender {

struct Brush;
struct Material;
struct Paint;
struct PaintVector;
struct bContext;
struct Image;
struct MaterialPaintLayer;
struct MTex;
struct ReportList;
struct Scene;
struct SpaceImage;
struct View2D;
struct wmOperatorType;

namespace ed::sculpt_paint {

/* -------------------------------------------------------------------- */
/** \name Frozen Parameters
 * \{ */

/**
 * The brush/paint fields the writer reads directly (spec §5.2, "Live, not in params" per the 3D
 * contract documented on `curve_patch_params_live_overlay()`). Everything with a home in
 * `bke::CurvePatchParams` lives in `ImageCurvePatchSession::frozen_patch_params` instead --
 * duplicating those fields here would create a second source of truth.
 */
struct ImageCurvePatchFrozenParams {
  /* Color the anchor stroke used, in scene-linear. The writer premultiplies/converts this per
   * buffer type at blend time (spec §7.5); it is never written to the image directly here. */
  float color[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  float alpha = 0.0f;   /* `BKE_brush_alpha_get` at anchor time. */
  short blend = 0;      /* `brush->blend` (`IMB_BlendMode`). */
  short brush_type = 0; /* IMAGE_PAINT_BRUSH_TYPE_DRAW (only valid type). */
};

/* \} */

/* -------------------------------------------------------------------- */
/** \name Session
 * \{ */

/**
 * One in-progress 2D Curve Patch. Holds:
 * - The canonical UV-space control curves the user edits (z = 0 everywhere; only x/y carry
 *   meaning), one per patch (#uv_curves).
 * - The patches built from those curves (#doc) plus their resolved texture bindings (#texture),
 *   rasterized directly by `paint_image_curve_patch_raster.hh` -- no dab-replay involved.
 * - Snapshot of every brush / paint parameter the writer reads directly
 *   (#ImageCurvePatchFrozenParams), so restamp is deterministic across UI mutations.
 * - Ownership of the single image undo transaction opened at the anchor stroke end. The handle
 *   pointer itself identifies the slot; closing through the owned-slot helpers from Stage 1
 *   verifies it before commit / abort.
 * - Selection / modal UI state consumed by the Stage 7 modal operator.
 */
struct ImageCurvePatchSession {
  /**
   * The reference tile of one patch: the UDIM tile whose pixel resolution turns that patch's UV
   * curve into the pixel-space geometry the rasterizer addresses. Per patch, because the curves
   * of a layer session may start on different tiles.
   */
  struct RefTile {
    int number = 0;
    float2 uv_origin = float2(0.0f, 0.0f);
    int2 resolution = int2(0, 0);
  };

  /**
   * Canonical UV curves, index-parallel to #doc.patches. Z component is always 0; positions and
   * handles carry UV only. The anchor path fills exactly one (see
   * #image_curve_patch_session_begin); a layer path fills one per container curve.
   */
  Vector<bke::CurvesGeometry> uv_curves;

  /** The canonical UV curve of the patch the modal editor acts on. Asserts a well-formed
   * document, like #CurvePatchDocument::active_item. */
  bke::CurvesGeometry &curve()
  {
    BLI_assert(this->doc.has_active_item());
    BLI_assert(this->uv_curves.index_range().contains(this->doc.active_patch));
    return this->uv_curves[this->doc.active_patch];
  }
  const bke::CurvesGeometry &curve() const
  {
    BLI_assert(this->doc.has_active_item());
    BLI_assert(this->uv_curves.index_range().contains(this->doc.active_patch));
    return this->uv_curves[this->doc.active_patch];
  }

  /* Frozen brush/paint fields the writer reads directly -- see the struct's own doc comment. */
  ImageCurvePatchFrozenParams params;

  /**
   * Randomize Color seed, frozen at session begin like the rest of #params. A patch re-stamps on
   * every live edit, so its randomized colors must come from a seed that does not change between
   * re-stamps -- a fresh seed per restamp would shift the patch's colors under the user's hands.
   * Empty when the brush had Randomize Color off at session begin.
   */
  std::optional<float3> initial_hsv_jitter;

  /* Per-patch fields with a home in `bke::CurvePatchParams` (radius, spacing, falloff, stamp
   * layout, ...), frozen at anchor time and overlaid with live brush state on every rebuild via
   * `curve_patch_params_live_overlay()` -- same split 3D Sculpt Mode uses. The anchor path has
   * exactly one; a layer path overlays each item's own frozen parameters (the container carries
   * per-curve values). */
  bke::CurvePatchParams frozen_patch_params;

  /* What the user edits, target-independent: every built patch, the resolved texture variants,
   * and the live-brush watchdog. Each item's `control_curve` lives in PIXELS of ITS reference
   * tile, not UV -- the canonical UV curve of the same patch is #uv_curves (see the
   * coordinate-space note on `paint_image_curve_patch_raster.hh`). Rebuilt by
   * `image_curve_patch_geometry_rebuild()` on every curve edit and every live-parameter change.
   *
   * The anchor path appends exactly one item; a layer path mirrors the row's container. The set
   * is FIXED for the session's life: the 2D modal adds and removes POINTS, never patches, so the
   * vectors parallel to #doc.patches cannot drift. */
  CurvePatchDocument doc;

  /* Texture pool for thread-safe sampling. Lazily created -- see #tex_pool_ensure().
   *
   * Stays on the session rather than on #doc: the 3D counterpart is `SculptSession`'s own pool,
   * shared with every other sculpt brush, so a pool on the document would be a second one there.
   * Which pool a build samples through is a property of the owner, not of the patch. */
  ImagePool *tex_pool = nullptr;

  /**
   * Create `tex_pool` on first use, return the existing one otherwise. Mirrors
   * `SculptSession::tex_pool_ensure()`. The only legal way to obtain the pool -- nothing reads
   * `tex_pool` directly except this method and the session's own teardown. Must be called before
   * any `threading::parallel_for` that will use the pool, never from inside one (races the lazy
   * creation across threads).
   */
  ImagePool &tex_pool_ensure();

  /**
   * Drop the pool so the next #tex_pool_ensure() builds a fresh one. Called only when the SET of
   * sampled images or their mapping changed -- see
   * #CurvePatchLiveInputs::needs_texture_pool_rebuild().
   */
  void tex_pool_invalidate();

  /* Per-patch reference tile: UDIM tile number and that tile's UV origin / pixel resolution at
   * the time of the last rebuild (spec §4.2, §9). Index-parallel to #doc.patches -- the anchor
   * path has exactly one entry, a layer path one per patch (curves may sit on different tiles).
   */
  Vector<RefTile> ref_tiles;

  /* Image-editor zoom at session open, frozen (spec §4.3) -- never recomputed, so zooming while
   * editing does not rescale an already-started patch. */
  float zoom_2d = 1.0f;
  /* Image pixels per brush-Size unit, frozen alongside the radius so the Size slider keeps
   * scaling a started patch (spec §4.3). A layer session leaves it 0: each container curve
   * carries its own `radius_per_size` in its frozen parameters, which the rebuild refreshes
   * instead. */
  float radius_per_size = 0.0f;

  /* The session's own capture of every image tile it has painted over, owned outright and freed
   * with the session. This is what a restore writes back, and at commit it becomes the one undo
   * history entry -- see #ED_image_paint_tile_map_new. Nothing is in flight on the global undo
   * stack while the session lives, so no other operator can take a transaction away from it. */
  PaintTileMap *tiles = nullptr;

  /* The image the session paints on -- recorded at begin time so the modal can notice the editor
   * being pointed at a different one. Pointer-only: the image is owned by `Main`.
   *
   * For a layer session this is the row's reference map (the Base Color map, or the first map
   * the row carries): it is what `resolve_reference_tile()` reads tile resolutions from, NOT a
   * statement that only this image is written -- in Material-canvas mode every enabled channel
   * map of the row is. */
  Image *image = nullptr;

  /* ----- Modal UI / selection state (read by the modal operator) ----- */
  /* True once `PAINT_OT_image_curve_patch_edit` has adopted this session in its `invoke()`. The
   * anchor stroke uses it to detect a session nobody took over and roll it back instead of
   * leaking it together with its open image-undo transaction. */
  bool modal_active = false;

  /* ----- Stack-layer session context (see `paint_curve_patch_layer.hh`) ----- */
  /**
   * True for a session entered from a #MA_PAINT_LAYER_SOURCE_CURVE_PATCH row
   * (#image_curve_patch_session_begin_layer) rather than from a Texture Paint anchor stroke.
   * The commit then writes the curves back into the row's container and requests the bake; a
   * cancel only restores the pixels. The brush the row's snapshot replaced is restored through
   * #layer_brush_restore on BOTH exits.
   */
  bool is_layer = false;
  /**
   * True when the layer session edits a Text Decal's bend curve rather than a Curve Patch effect
   * that lays stamps. The document still follows the container, but no pixel is ever written: the
   * restamp is skipped and the commit stores the curve alone, so the decal's coverage map -- which
   * the bent raster owns -- is never restored or painted over. See #curve_patch_layer_activate_2d.
   */
  bool is_bend_curve_only = false;
  /** True for a mask Curve Patch: no stamp texture, the Mask slot is coverage. */
  bool stamp_textures_disabled = false;
  /**
   * UV origin of the tile the Image Editor currently displays. The session's curves are in global
   * UV (so a canvas text or a 2D Curve Patch knows its UDIM tiles); the editor's region is one
   * tile, so the overlay and the cursor convert through this origin. Updated on every modal event
   * as the user changes the active tile.
   */
  float2 editor_uv_origin = {0.0f, 0.0f};
  /** The canonical curves as the bend session opened them: a cancel writes these back, because a
   * bend session writes the live curve into the container on every edit. Index-parallel to
   * #uv_curves. Empty for a session that is not a bend curve. */
  Vector<bke::CurvesGeometry> initial_uv_curves;
  /** The row this session edits, addressed by marker (never by raw pointer: the Outliner can
   * delete the row mid-session, and a dangling pointer on the commit path would crash). Null /
   * zero for an anchor session. */
  Material *layer_material = nullptr;
  bUUID layer_row_marker = {};
  /**
   * The entry crop state of the row (#image_curve_patch_content_entry): whether its maps were
   * cropped when the session opened, and the stored stage-A rectangle in the expanded map's pixels.
   * The commit crops the written pixels back down; the cancel re-applies #layer_entry_regions
   * exactly when they were readable and falls back to \a layer_entry_content_px ONLY for a stage-A
   * payload without a readable layout. The rectangle is empty for an ATLAS entry, which one
   * rectangle cannot describe. Both are no-ops for a row that entered full.
   */
  bool layer_content_was_cropped = false;
  rcti layer_entry_content_px = {0, 0, 0, 0};
  /**
   * The row's content layout when the session entered (#image_curve_patch_content_entry), captured
   * before the entry expand clears it. A cancel re-applies exactly this set
   * (#curve_patch_layer_content_crop_patches with `exact_entry`), so a session on an ATLAS row comes
   * back as the same atlas instead of one freshly measured union rectangle.
   * #layer_entry_regions_known says the layout is usable; the fallback #layer_entry_content_px then
   * describes the stage-A rectangle instead.
   */
  PaintLayerContentRegions layer_entry_regions = {};
  /** Whether #layer_entry_regions holds a layout the cancel may re-apply. Unlike the 3D session's
   * raw checked-read result, this 2D flag is DERIVED as `layer_content_was_cropped && layout !=
   * FULL`: a FULL row needs no cancel restore, so an unreadable payload on it is irrelevant. */
  bool layer_entry_regions_known = false;
  /**
   * The previous-brush restore of a layer session: the single path that puts the user's own
   * brush back on every exit (commit, cancel, refused invoke). Null for an anchor session.
   * The type is only completed in the .cc, which owns the destructor call.
   */
  std::unique_ptr<class PrevBrushRestore> layer_brush_restore;

  ~ImageCurvePatchSession();
};

/* \} */

/* -------------------------------------------------------------------- */
/** \name Lifecycle
 * \{ */

/**
 * Open a session around one or more canonical UV-space curves: one patch per curve, stamped in
 * \a uv_curves order so a later one composites over an earlier one. This is the owner of the
 * whole setup: it validates every curve (a patch needs at least two control points), runs the
 * same gates as the single-curve entry below (brush type, editor image, 4 channels, paint-layer
 * stroke gate), snapshots the frozen parameters, and fills the three index-parallel vectors
 * (#uv_curves, #CurvePatchDocument::patches, #ref_tiles) in one place, before anything can fail.
 * No caller ever observes their count invariant broken, and nothing of the new session is left
 * behind on a refusal -- nullptr is returned with the reason reported.
 *
 * Every curve of \a uv_curves must be a canonical UV curve (z = 0 everywhere; positions and
 * handles carry UV only).
 */
ImageCurvePatchSession *image_curve_patch_session_begin_multi(
    bContext *C,
    ReportList *reports,
    Span<bke::CurvesGeometry> uv_curves,
    Brush *brush,
    const Paint *paint);

/**
 * Open a session around the canonical initial UV-space curve. The caller passes the locally
 * evaluated initial path on the way out of the anchor stroke. Thin wrapper over
 * #image_curve_patch_session_begin_multi with that one curve. The session:
 * - Snapshots all frozen paint parameters from `brush` and `paint`.
 * - Opens a fresh image undo transaction owned by the session (only when the slot check above
 *   succeeds).
 * - Rejects an image whose active `ImBuf` does not have 4 channels, with the same report text
 *   `paint_2d_new_stroke()` uses (spec §11).
 *
 * Returns nullptr (and reports) when the slot is unavailable or the brush is not a baseline
 * `IMAGE_PAINT_BRUSH_TYPE_DRAW` -- both are explicit "do not start a session" signals. The
 * caller is expected to surface the report and abort the modal takeover.
 */
ImageCurvePatchSession *image_curve_patch_session_begin(bContext *C,
                                                        ReportList *reports,
                                                        const bke::CurvesGeometry &initial_curve,
                                                        Brush *brush,
                                                        const Paint *paint);

/**
 * Open a LAYER session around a Stack Layers row's container (#MA_PAINT_LAYER_SOURCE_CURVE_PATCH
 * row, Space = 2D): adopt every curve item of \a vectors as a patch (no anchor stroke), freeze
 * each patch's parameters as they are stored in DNA, and target the row's channel maps the way
 * the 3D layer session does.
 *
 * \a ref_image is the row's reference map (the Base Color map, or the first map the row
 * carries): patch pixel space is built against its tile resolutions, and in Material-canvas mode
 * every enabled channel map of the row is written, not just this one. The Image Editor may
 * display a different image while the session runs -- Material-canvas mode tolerates that.
 *
 * The caller must have set the Material canvas (`PAINT_CANVAS_SOURCE_MATERIAL`), activated the
 * row's brush snapshot and ensured the row's channel maps before this, exactly like the 3D layer
 * entry does. \a ma / \a row_marker record the row for the commit write-back; the row is looked
 * up again BY MARKER at commit time, so a row deleted mid-session simply writes nothing back.
 *
 * Returns nullptr (and reports) when the container holds no usable curve, or when a session is
 * already active. The caller surfaces the report and rolls back its brush switch.
 */
ImageCurvePatchSession *image_curve_patch_session_begin_layer(bContext *C,
                                                              ReportList *reports,
                                                              PaintVector &vectors,
                                                              Brush *brush,
                                                              const Paint *paint,
                                                              Image *ref_image,
                                                              Material &ma,
                                                              const bUUID &row_marker,
                                                              bool stamp_textures_disabled = false);

/**
 * Expand \a row's cropped maps to their full logical side before the session resets and stamps
 * them, and capture the entry crop state the session remembers: \a r_was_cropped, and -- when it
 * was cropped -- \a r_entry_px, the stored rectangle in the expanded map's pixels.
 *
 * \a r_entry_regions, when not null, also receives the layout the row opened with, read BEFORE the
 * expand clears it. A cancel re-applies those regions exactly
 * (#curve_patch_layer_content_crop_patches with `exact_entry`), which is the only way to restore an
 * ATLAS entry: \a r_entry_px describes a single stage-A rectangle and is EMPTY for an atlas even
 * though \a r_was_cropped is true.
 *
 * Returns false when the payload CLAIMS an atlas the checked reader cannot validate (a
 * differently sized or unreadable map, a remap): the layout is then not readable and falling back
 * to stage-A would stamp full-UV into atlas storage. A stage-A payload that cannot be read is left
 * at FULL in \a r_entry_regions and the rectangle remains the fallback.
 *
 * The row must already have its channel maps (#ED_paint_layers_curve_patch_row_maps_ensure).
 * Returns false when the row was cropped and could not be expanded: the caller must refuse the
 * entry then, exactly like the 3D entry, because a full-UV stamp into cropped storage would land
 * in the wrong place. An uncropped row is left exactly as it was.
 */
bool image_curve_patch_content_entry(Material &ma,
                                     MaterialPaintLayer &row,
                                     bool &r_was_cropped,
                                     rcti &r_entry_px,
                                     PaintLayerContentRegions *r_entry_regions = nullptr);

/**
 * Whether a live 2D session edits the Curve Patch effect row identified by \a row_marker on
 * \a ma (see #ED_curve_patch_session_edits_row, which also consults the 3D sessions). False
 * without a live session, or for an anchor session.
 */
bool image_curve_patch_session_edits_row(const Material &ma, const bUUID &row_marker);

/**
 * Whether \a session shows and edits only its active curve. An anchor session is always solo
 * (it has exactly one patch); a layer session follows its row container's show-all flag
 * (#PAINT_VECTOR_SHOW_ALL_CURVES), and a row that went away mid-session degrades to solo rather
 * than to show-all -- the conservative side, since the curves it would reveal are unknown.
 * Read by the overlay, the pick and the modal's pickable-curve set.
 */
bool image_curve_patch_session_solo(const ImageCurvePatchSession &session);

/**
 * Commit: re-stamp at final quality, turn the session's captured tiles into a single image undo
 * history entry named \a undo_name, free the active paint stroke handle, crop the row to the
 * per-patch islands the final re-stamp wrote (their union when no islands were tracked), drop the
 * session. A layer session additionally writes its curves back into the row's container
 * (#curve_patch_layer_commit_session_2d) -- that branch is picked here, never by the caller.
 *
 * Returns false when nothing was committed: \a session is null or stale (a caller holding a
 * pointer past the session's lifetime -- the live session, if any, keeps its registration), or
 * the final re-stamp produced nothing to write (the curve missed the canvas and every UDIM), in
 * which case no empty history entry is pushed either. The session is dropped on every path; an
 * interactive caller that does not care about the outcome can ignore the return value.
 */
bool image_curve_patch_session_commit(bContext *C,
                                      ImageCurvePatchSession *session,
                                      const char *undo_name = "Curve Patch");

/**
 * The trailing half of #image_curve_patch_session_commit: capture the row's address and crop state
 * off \a session, release it (which closes the layer brush restore and clears the active-session
 * slot), and then crop the row back to \a written -- the pixels the final re-stamp stored. Split
 * out because it is the part of the commit order that carries the undo contract ("crop after the
 * session and its undo step are gone") and it touches no context, so a headless test can drive it.
 *
 * \a session is owned and freed by this call, whether or not it was the active session. \a written
 * is read after the free and must outlive the call. \a patch_px, when not empty, are the per-patch
 * rectangles of the same final re-stamp: the row is then cropped into their islands instead of one
 * union rectangle. Callers without them (a test driving only the union, a headless path) keep the
 * single-rectangle behavior.
 */
void image_curve_patch_session_commit_epilogue(ImageCurvePatchSession *session,
                                               const WrittenBounds &written,
                                               bContext *C = nullptr,
                                               Span<rcti> patch_px = {});

/**
 * Cancel: restore the canvas to its pre-anchor state from the session's own tiles, write no
 * history entry at all, crop a row that entered cropped back to its entry layout (the exact
 * regions when they were readable, the stage-A rectangle otherwise), free the active paint stroke
 * handle, drop the session.
 */
void image_curve_patch_session_cancel(bContext *C, ImageCurvePatchSession *session);

/* \} */

/* -------------------------------------------------------------------- */
/** \name Active Session Lookup (Stage 7 modal operator's poll)
 * \{ */

/** True when a session is currently bound (anchor finished, modal not yet disposed). */
bool image_curve_patch_session_active();

/** Return the active session or nullptr. The pointer is non-owning -- call commit / cancel to
 * dispose. */
ImageCurvePatchSession *image_curve_patch_session_active_get();

/* \} */

/* -------------------------------------------------------------------- */
/** \name Restore & Re-stamp
 * \{ */

/**
 * Single modify entry point used by Stage 7 modal handlers: restore tiles to the anchor state,
 * rebuild the patch geometry from the (possibly just-edited) canonical curve, and rasterize it
 * directly onto the canvas (spec §7, §9).
 */
void image_curve_patch_session_restore_and_restamp(bContext *C, ImageCurvePatchSession *session);

/**
 * Notice a brush edit made from the UI while the modal edit is running (the Stroke panel's Curve
 * Patch settings, the texture slots, color / strength, ...) and re-stamp the canvas.
 *
 * Nothing pushes those edits at the session -- RNA only sends `NC_BRUSH | NA_EDITED` -- so the
 * modal polls instead, exactly like 3D Sculpt Mode's `curve_patch_edit_modal()`. Returns true when
 * a change was found and a re-stamp was issued.
 */
bool image_curve_patch_session_sync_live_brush(bContext *C, ImageCurvePatchSession *session);

/* \} */

/* -------------------------------------------------------------------- */
/** \name Screen Adapter (read by Stage 7 overlay / hit-test code)
 * \{ */

/**
 * Take a region-local pixel position (`int[2]` matching #wmEvent::mval -- NOT the
 * window-relative #wmEvent::xy) and convert it to canonical UV coordinates through the active
 * #View2D of the image's current `wmRegion`.
 *
 * The inverse direction is #ED_image_curve_patch_overlay_geometry_get(), which projects the
 * whole canonical curve into region pixels for the overlay.
 */
void image_curve_patch_region_to_uv(bContext *C, const int region_mval[2], float r_uv[2]);

/**
 * The global-UV origin of the UDIM tile the Image Editor displays: `(0,0)` for a single image, the
 * tile's corner otherwise. The session's curves are global UV; the editor's region is one tile.
 */
float2 image_curve_patch_editor_uv_origin(const SpaceImage *sima);

/* \} */

}  // namespace ed::sculpt_paint

/* Defined in `paint_image_curve_patch_apply.cc`. */
namespace ed::sculpt_paint::image::curve_patch::apply {

/**
 * Stamp a Curve Patch along a paint curve into the 2D image canvas in one shot, without entering
 * the live editor -- the Paint-mode counterpart of #SCULPT_OT_curve_patch_apply. Takes the curve
 * from the operator's `paint_curve` property or the active image-paint brush, in the Image
 * Editor's region-pixel space (`use_3d_space == false`); the session host and its coordinate
 * contract are the ones of this header.
 */
void PAINT_OT_curve_patch_apply(wmOperatorType *ot);

}  // namespace ed::sculpt_paint::image::curve_patch::apply
}  // namespace blender
