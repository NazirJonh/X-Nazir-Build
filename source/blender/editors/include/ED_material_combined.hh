/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/** \file
 * \ingroup editors
 *
 * Turns a #Material into the inputs the Combined preview shades, and hands them to the cache.
 *
 * The evaluator and its cache live in `BKE_paint_material_combined.hh`; only the *gathering* is
 * here. That split is not cosmetic: resolving a channel may reach the source-material bake, which
 * is an editor-side EEVEE job, and BKE must not depend on it. Everything BKE needs -- pixels,
 * constants, dimensions, a structural hash -- crosses the boundary as plain data.
 */

#include <cstdint>
#include <memory>

#include "BKE_paint_layers_tile.hh"
#include "BKE_paint_material_combined.hh"

#include "BLI_math_matrix_types.hh"

namespace blender {
struct ImBuf;
struct Main;
struct Material;
struct MaterialPaintLayer;
struct Object;
struct PaintMaterialCompositeSurface;
struct bContext;
namespace gpu {
class Texture;
}
}  // namespace blender

namespace blender::ed::material_combined {

/**
 * Whether the interactive preview trace is on, from `BLENDER_PBR_PREVIEW_TRACE`.
 *
 * Read once into a function-local static, so the check is a branch while off. A diagnostic only:
 * it changes no decision the preview makes.
 */
bool preview_trace_enabled();

/**
 * `[PREVIEW-TRACE]` line with a timestamp; prints nothing unless #preview_trace_enabled.
 *
 * Main thread only: the enabled flag and stdout are read without locking, like the drag marks it
 * traces. A diagnostic layer, not a general-purpose logger.
 */
void preview_trace(const char *format, ...);

/**
 * What the viewport knows about the preview it is about to draw, and nobody else may claim.
 *
 * Default-constructed means "the whole preview at full resolution", which is what every caller
 * that reads pixels rather than displaying them -- the eyedropper, the scopes, a save -- must
 * pass. The defaults are the safe answer precisely so that a caller who does not know about this
 * struct cannot narrow anything by accident.
 */
struct CombinedPreviewRequest {
  /**
   * The part of the preview the caller is about to read, in **canvas** coordinates. Empty means
   * all of it. See #CombinedCacheRequest.clip for what a caller gives up by narrowing it.
   */
  rcti clip = {0, 0, 0, 0};
  /**
   * The most the caller can display, in pixels. The preview is shaded at the largest power-of-two
   * fraction of the canvas that still covers this, so a canvas fitted into a small editor is not
   * shaded at canvas resolution only to be thrown away by the downscale. Zero means no cap.
   */
  int2 max_output = int2(0);
  /**
   * The UDIM tile the preview stands for: the Image Editor's active tile, so a preview of a tiled
   * stack is the composite of that tile's pixels rather than of the base one's. The default is the
   * base tile, which a non-tiled stack reads whatever the field says.
   */
  int tile_number = PAINT_TILE_NUMBER_BASE;
  /**
   * The canvas the preview stands for, in texels, when no channel stack describes one of its own.
   * A stack of constant rows with no map -- the case a layered material with unchecked "Fill"
   * layers produces -- has no dimensions to derive a canvas from, and the CPU gather would otherwise
   * return nothing and leave the editor showing the (possibly black) canvas image. The caller that
   * knows the canvas -- the Image Editor, from its own size rule -- names it here so the CPU path
   * shades the same canvas the GPU path lays. Zero keeps the old answer: no dimensions, no preview.
   */
  int2 canvas_size = int2(0);
};

/**
 * Mark a handle of one of \a ma's rows as being dragged: the state that decides, for as long as it
 * lasts, that the preview is shaded at an octave rather than at the canvas.
 *
 * \param coarse: ask for the fixed coarse cap (see #gradient_interactive_is_coarse), not just the
 *                display's own octave. Mapping-preview drags want this as well.
 * \param throttle: whether the drag also limits preview rebuilds to one per
 *                  #GRADIENT_PREVIEW_REFRESH_SECONDS. Only the Gradient handles do; a mapping
 *                  gizmo asks for the coarse octave while still redrawing every step.
 *
 * Called on press and again on every step of the drag. The mark is a heartbeat as much as a flag:
 * each call restarts the timestamp the expiry reads, so a drag held still does not fall out of its
 * octave under the user's hand.
 *
 * Here rather than in BKE because it is editor state and nothing else: the gizmo writes it, the
 * Image Editor's buffer acquisition and this file's gather read it, and all three are editors. BKE
 * receives the resulting size as a plain argument (see #CombinedInputs and
 * #BKE_paint_material_composite_cache_ensure), so a core cache never has to know what a drag is.
 *
 * Main thread only, like the caches it steers. The mark carries a timestamp and expires on its own
 * (see #gradient_interactive_begin), so a drag whose end never arrives -- a gizmo freed mid-drag, a
 * cancelled operator with no finish -- cannot pin every preview of that material to a coarse
 * octave for the rest of the session.
 */
void gradient_interactive_begin(const Material &ma, bool coarse = false, bool throttle = true);

/** Clear the mark of \a ma; a preview built under it refines to the canvas on the next redraw. */
void gradient_interactive_end(uint32_t material_session_uid);

/** Whether \a ma's Gradient handles are being dragged right now. */
bool gradient_interactive_is(const Material &ma);

/**
 * Whether the drag of \a ma asked for the coarse cap (see #BKE_paint_material_interactive_max_output).
 *
 * Set by the drags of a transform effect: their Decal-space resample is the dearest read of a
 * composite, and an octave chosen from the display alone is the canvas whenever the display is not
 * known or is large.
 */
bool gradient_interactive_is_coarse(const Material &ma);

/**
 * How long the interactive Gradient preview may go without a rebuild while the handles are
 * dragged: the composite then keeps the previous octave on screen and catches up on the next tick
 * instead of being rebuilt for every mouse step.
 */
constexpr double GRADIENT_PREVIEW_REFRESH_SECONDS = 3.0;

/**
 * Whether a Gradient preview whose last rebuild was at \a last_refresh (seconds, zero when it was
 * never built) should be rebuilt at \a now. Outside a drag it always should: the final frame has to
 * refine the octave to the canvas.
 *
 * Pure, so the throttle and its trailing edge can be checked without a timer.
 */
bool gradient_preview_refresh_due(double now, double last_refresh, bool dragging);

/**
 * Whether the Image Editor may rebuild \a ma's Gradient preview at \a now. During a drag this is
 * #gradient_preview_refresh_due; when it answers false a one-shot timer is armed so the preview
 * catches up after the handles pause, even though no further event arrives.
 */
bool gradient_preview_refresh_allow(const Material &ma, double now);

/** Record that \a ma's Gradient preview was rebuilt at \a now. */
void gradient_preview_refresh_note(const Material &ma, double now);

/**
 * Gather every channel of \a ma, shade it, and return the cached preview.
 *
 * Synchronous and non-blocking: a region refresh is sub-millisecond and a full rebuild is tens of
 * milliseconds. Never renders. When a channel needs a bake that has not run, the preview is
 * produced without it -- see #combined_preview_bake_ensure, which the caller invokes separately.
 *
 * The returned buffer is owned by the BKE cache; do not free it.
 *
 * \param r_changed_region: the part of the preview this call re-shaded, in the **returned
 *                          buffer's** texel coordinates, or empty when nothing moved. Not canvas
 *                          coordinates: the buffer covers the whole canvas whatever resolution it
 *                          was shaded at, so a consumer turns this into UV by dividing by the
 *                          dimensions of the buffer it is reading, and canvas texels would be
 *                          wrong by exactly that factor.
 * \param surface: the active object's UV surface for exact Object/Generated Gradient rows, or
 *                 null. Its key is part of the stack hash, so an exact and an approximate preview
 *                 never share a cache entry. The GPU path does not read it (see
 *                 #combined_preview_gpu_update).
 * \param painted_object: the object a projected row bakes in the UV space of, or null, in which
 *                        case such a row bakes transparent rather than reading its map at the
 *                        wrong UV.
 * \return null when nothing resolves, which is the caller's cue to fall back to the plain image.
 */
ImBuf *combined_preview_ensure(Main &bmain,
                               const Material &ma,
                               const CombinedPreviewLighting &lighting,
                               const CombinedPreviewRequest &request = {},
                               uint64_t *r_revision = nullptr,
                               rcti *r_changed_region = nullptr,
                               CombinedEvalStats *r_stats = nullptr,
                               std::shared_ptr<const PaintMaterialCompositeSurface> surface =
                                   nullptr,
                               const Object *painted_object = nullptr);

/**
 * Start an async bake of \a ma if any channel of the Combined preview would need one.
 *
 * Cheap and idempotent, and it exists because nothing else would ever start it: today
 * #material_source_bake_ensure is reached only from the paint cursor and RNA updates, so a user
 * who merely opens the Combined preview on a procedural material would wait for a bake that was
 * never requested and see the channel's default forever.
 *
 * Called from the Image Editor's redraw path, next to the acquire. Never blocks.
 */
void combined_preview_bake_ensure(const bContext &C, Material &ma);

/**
 * Whether the Image Editor preview of \a ma is to be shaded on the GPU: the material's
 * #Material::paint_layers_composite_device (the GPU unless set otherwise). The environment variable
 * `BLENDER_PBR_GPU_COMBINED=0` is kept as a developer override that forces the CPU for every
 * material, to compare against the GPU without touching files. Refusals and activation are reported
 * through the perf log (`BLENDER_PBR_PERF`).
 */
bool combined_preview_gpu_enabled(const Material *ma);

/** Free the compute shaders of the GPU path. Needs the GPU context current; called at draw exit. */
void combined_preview_gpu_free();

/**
 * Free the GPU textures the Combined preview caches across frames (the projection surface map).
 * Called when a file is closed or replaced, where the draw engine may still be alive; no-op when
 * nothing is cached.
 */
void combined_preview_gpu_caches_free();

/**
 * Shade the Combined preview of the layered material \a ma straight into \a output on
 * the GPU, one compute dispatch per row of every channel stack plus one for the lighting.
 *
 * \param pass: the Combined preview (#PAINT_LAYER_PASS_COMBINED) or the channel pass to show.
 * \param output: a display texture created with `GPU_TEXTURE_USAGE_SHADER_WRITE`; it is filled at
 *                its own resolution.
 * \param texel_to_uv: maps an \a output texel (plus the half-texel centre) to the canvas UV in
 *                     [0, 1]; a texel that lands outside the canvas is written transparent.
 * \param canvas_size: the canvas in texels, which the finite-distance lights' plane extent is
 *                     derived from. The caller knows it; the GPU path must not guess it from the
 *                     channel stacks.
 * \param context: the object a projected row reads its surface from (null refuses a projected row
 *                        the GPU path), and the UDIM tile the preview is of -- the Image Editor's
 *                        active one, the base square when unset.
 * \return false, with \a output untouched or partly written, when the material or one of its rows
 *         is something the GPU path does not lay (an adjustment inside a folder, folders nested
 *         deeper than the accumulators it keeps), when a layer map has no GPU texture, or when
 *         there is no GPU context. The caller then falls back to the CPU preview.
 */
bool combined_preview_gpu_update(const Material &ma,
                                 const CombinedPreviewLighting &lighting,
                                 int pass,
                                 gpu::Texture *output,
                                 const float3x3 &texel_to_uv,
                                 const int2 canvas_size,
                                 const PaintLayerTileContext &context = {});

/**
 * Whether the GPU path lays \a pass: the Combined preview, or the channel pass of one of
 * the channels it shades. The Mask pass is not one.
 */
bool combined_preview_gpu_pass_supported(int pass);

/**
 * Render the content of the single plain row \a row in \a channel on the GPU into \a r_rgba
 * (`size x size` RGBA floats): the straight colour with the content alpha in `w`, as
 * #BKE_paint_layers_bake_render_node gives for a whole row. Synchronous, on the main thread, and
 * outside a draw: it enables the draw GPU context itself when none is.
 *
 * \return false, with \a r_rgba untouched or partly written, for a folder, a row the GPU path does
 * not lay (#BKE_paint_layers_gpu_unsupported_reason), an Anchor Point reader, a GPU effect, a map
 * without a GPU texture, a canvas over the memory budget, a material set to the CPU or no GPU
 * context. The caller then renders the channel on the CPU.
 */
bool combined_row_render_gpu(const Material &ma,
                             const MaterialPaintLayer &row,
                             int channel,
                             int size,
                             float *r_rgba,
                             const Object *painted_object = nullptr);

/**
 * Compare \a output, just shaded by #combined_preview_gpu_update, with the CPU preview
 * of the same material and print the difference through the perf log. Off unless the environment
 * variable `BLENDER_PBR_GPU_VERIFY` is 1. It runs the CPU shading only every 120th call: it is a
 * check for a developer, not a mode.
 */
void combined_preview_gpu_verify(Main &bmain,
                                 const Material &ma,
                                 const CombinedPreviewLighting &lighting,
                                 gpu::Texture *output,
                                 const float3x3 &texel_to_uv,
                                 const int2 canvas_size,
                                 const PaintLayerTileContext &context = {});

}  // namespace blender::ed::material_combined
