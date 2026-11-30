/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/** \file
 * \ingroup bke
 *
 * The material-owned snapshot of a frozen layered stack.
 *
 * Frozen is a material mode: #MA_PAINT_LAYERS_FROZEN means the snapshot in
 * #Material::paint_layers_frozen is authoritative and the live stack is not evaluated. The snapshot
 * holds one image per wired channel and the generated tree that samples them; both are ID
 * references owned by the material (one user each), so they follow it through copy, remap and free.
 *
 * The freeze/unfreeze pipelines that fill and drop the snapshot live in the same paint_layers
 * module; this header is their public surface: the snapshot's ownership, the freeze state machine
 * and the edit guards. */

#include <cstdint>
#include <string>

#include "BLI_span.hh"
#include "BLI_vector.hh"

namespace blender {

struct Image;
struct Main;
struct Material;
struct MaterialPaintLayer;
struct MaterialPaintLayerFrozen;
struct Object;
struct PaintLayersFreezeState;
struct ReportList;
struct bNodeTree;

/** #MaterialPaintLayerFrozen::scope when the snapshot holds one shared tile block set. */
inline constexpr int8_t PAINT_LAYERS_FROZEN_SCOPE_SHARED = 0;

/** #MaterialPaintLayerFrozen::scope when the snapshot holds one tile block per object. */
inline constexpr int8_t PAINT_LAYERS_FROZEN_SCOPE_PER_OBJECT = 1;

/**
 * The object property the frozen per-object shader reads with an Attribute node to move the UV
 * into the object's frozen tile block. Frozen's own key: it must never share the row bake's
 * #paint_layers_bake_tile_attribute_path, because freezing and unfreezing must not overwrite or
 * remove the ordinary row-bake shifts.
 */
std::string BKE_paint_layers_frozen_tile_attribute_path(const Material &ma);

/** The row companion of #BKE_paint_layers_frozen_tile_attribute_path (`_v`). */
std::string BKE_paint_layers_frozen_tile_row_attribute_path(const Material &ma);

/**
 * Append every object of \a bmain that names \a ma in one of its slots to \a r_objects: linked to
 * the object or to its data, every slot, with no hide/render filtering. This is the set a
 * per-object freeze covers (see the design's section 9): an object omitted would render the base
 * tile.
 */
void BKE_paint_layers_frozen_objects_collect(Main &bmain,
                                             const Material &ma,
                                             Vector<Object *> &r_objects);

/**
 * Whether \a ob is shaded by a frozen per-object snapshot but has no tile block in it yet: the
 * transient the auto path fills with #BKE_paint_layers_frozen_freeze_object.
 *
 * The answer is state-only: it is true for an object that uses the material in any slot, while the
 * material is layered and Frozen in per-object scope and its snapshot holds no record for the
 * object. A linked object can answer true as well; the editor's job skips it because its shift could
 * not be written, and the read-only property then honestly reports that the tile is missing. False
 * for every non-layered material, for a shared snapshot and for a damaged snapshot without records
 * storage.
 */
bool BKE_paint_layers_frozen_object_pending(const Object &ob);

/**
 * #BKE_paint_layers_frozen_object_pending restricted to \a ma: whether \a ob uses this material and
 * is missing its record. The editor uses it while walking the objects of a pending freeze.
 */
bool BKE_paint_layers_frozen_object_pending_for(const Material &ma, const Object &ob);

/**
 * How many objects of \a bmain use \a ma and are missing their per-object frozen record. Zero for a
 * material that is not Frozen in per-object scope. Used by the Layer Material panel's status line.
 */
int BKE_paint_layers_frozen_pending_objects_count(const Main &bmain, const Material &ma);

/**
 * Whether \a ob can actually receive a frozen tile: it is editable, not a library override, and
 * carries a mesh. A linked or non-mesh object that uses a frozen per-object material stays on the
 * empty fallback tile and is reported by #BKE_paint_layers_frozen_blocked_objects_count instead of
 * being endlessly pending.
 */
bool BKE_paint_layers_frozen_object_can_receive(const Object &ob);

/**
 * How many objects of \a bmain use \a ma in a frozen per-object snapshot, have no record yet, and
 * cannot receive one (#BKE_paint_layers_frozen_object_can_receive). Zero for a material that is not
 * Frozen in per-object scope. The panel uses this to name the unfixable pending objects.
 */
int BKE_paint_layers_frozen_blocked_objects_count(const Main &bmain, const Material &ma);

/**
 * Append one object to an existing per-object snapshot: place it in a free UDIM block of every
 * channel image, composite its surface there, write its #MaterialPaintLayerFrozenObject record with
 * the block size, and write Frozen's tile shift into the object.
 *
 * This is the incremental half of a per-object freeze, used when an object is assigned to a material
 * that is already Frozen. The block is placed by the same grid rules as the full freeze, respecting
 * the rectangles of the existing records (their #MaterialPaintLayerFrozenObject::block_size, or the
 * object's UV bounds for a record written before that field existed); tile 1001 stays the reserved
 * empty fallback. Nothing is changed when the object cannot be placed: a full grid, a non-mesh or
 * linked object, a material that is not Frozen in per-object scope, an object that does not name the
 * material, or an object that already has a record all answer false with the reason in \a reports.
 *
 * All or nothing for the owned state: on a failed composite the tiles this call created are removed
 * again, no record and no shift are left, and the object stays pending. A block tile that already
 * existed before the call (an unused leftover) is not removed even when its pixels were touched;
 * nothing samples such a tile because no record points at it. Main thread only: it writes DNA and
 * composites, like #BKE_paint_layers_freeze.
 */
bool BKE_paint_layers_frozen_freeze_object(Main &bmain,
                                           Material &ma,
                                           Object &ob,
                                           ReportList *reports);

/** Whether \a ma is in Frozen mode. Reads the persisted flag alone. */
bool BKE_paint_layers_is_frozen(const Material &ma);

/**
 * Whether a freeze job is capturing \a ma right now: the material is still live, but its stack must
 * not be edited or regenerated until the job commits or aborts. Runtime only; cleared at load.
 */
bool BKE_paint_layers_is_freezing(const Material &ma);

/**
 * Whether \a ma's stack has everything a freeze would capture: true for a stack that does not read
 * the material's own source graph, and for one that does only when its cache is fresh
 * (#MA_PAINT_LAYERS_SOURCE_STALE clear) and an image exists for every channel the graph feeds.
 *
 * A source-graph stack reads its cache as the chain's bottom even when the cache is stale
 * (#BKE_paint_layers_source_cache_image_get serves stale pixels), so the composite cannot detect
 * the problem by itself. Freeze refuses until the cache lands rather than bake a permanently wrong
 * bottom. The check is read-only: it never validates, marks or bakes.
 */
bool BKE_paint_layers_frozen_source_ready(const Material &ma);

/**
 * Fold the live response deltas into the frozen snapshot: store `1 + delta` for the Bump Strength,
 * Bump Distance and Normal Map Strength, write those values into the generator-owned response
 * nodes, then zero the three deltas. Idempotent while the snapshot holds them. Called by the freeze
 * pipeline before the channel composite so the Height/Normal bake reads the folded node values.
 */
void BKE_paint_layers_frozen_response_fold(Material &ma);

/**
 * Write the folded response values back as deltas (clamped to the response limits), sync the
 * response nodes and mark the snapshot unfolded. A no-op when nothing was folded, so a damaged or
 * legacy snapshot never clobbers the material's response fields. Called by unfreeze after the
 * Frozen flag is cleared.
 */
void BKE_paint_layers_frozen_response_restore(Material &ma);

/**
 * Whether every enabled Material row of \a ma whose source supplies a channel as a graph (or as an
 * image the CPU composite cannot show directly) already has its rendered maps. The CPU composite
 * reads those maps and silently omits a row whose render has not landed, so a freeze must not start
 * on such a stack. Read-only: never renders, never validates.
 */
bool BKE_paint_layers_frozen_material_rows_ready(const Material &ma);

/**
 * Whether a Material row needs its rendered maps before a freeze that evaluates the material shader
 * (Canvas or narrowed rows; Live and node-group rows do not). False when no row does.
 *
 * A Canvas or narrowed row is filled by the shader bake from its maps, so a missing render would
 * bake a hole; a Live or node-group row's source graph is evaluated directly and reads no map for
 * the channels the group exposes, so it is not waited for. Read-only: never renders, never
 * validates.
 */
bool BKE_paint_layers_frozen_material_rows_need_maps(const Material &ma);

/**
 * One row's answer to #BKE_paint_layers_frozen_material_rows_ready. A Canvas or narrowed row reads
 * only its maps, so it is ready once its render is current. A Live row is ready when every channel
 * its live source group shows has a map for the CPU composite; a channel the group does not expose
 * is read from its map in both the live graph and the composite, so a missing one shows nothing in
 * either and is not waited for.
 */
bool BKE_paint_layers_frozen_material_row_ready(const Material &ma,
                                                const MaterialPaintLayer &row);

/**
 * How the freeze produces the channel pixels.
 *
 * #CpuComposite writes them itself, one banded composite per step. #ShaderBake creates the same
 * images and tiles but leaves them untouched: the caller bakes into them with
 * #material_bake_to_images and reports the outcome through
 * #BKE_paint_layers_freeze_state_bake_finish.
 */
enum class PaintLayersFreezeBackend : int8_t {
  CpuComposite,
  ShaderBake,
};

/** One channel a #PaintLayersFreezeBackend::ShaderBake has to fill: its image and its square size. */
struct PaintLayersFreezeTarget {
  int channel;
  Image *image;
  int size;
};

/**
 * One render a per-object #PaintLayersFreezeBackend::ShaderBake has to make: the object's surface on
 * one UV tile, written into the object's block tile of every channel image.
 *
 * A per-object snapshot lays a block per object and a block may cover several UV tiles, so an object
 * appears once per (object, UV tile) pair. The editor builds the surface on the main thread with
 * #BKE_paint_layers_gradient_surface_build and fills \a image_tile through #material_bake_to_images.
 */
struct PaintLayersFreezeObjectTarget {
  Object *object;
  /** Borrowed from the object's mesh; valid while the mesh is. */
  const char *uv_map_name;
  /** The tile of the object's UVs the surface is rasterized over. */
  int uv_tile;
  /** The block tile of every channel image this surface's pixels land in. */
  int image_tile;
};

/**
 * Create the stepped freeze for \a ma. The non-compositing preparation runs here, on the caller's
 * (main) thread: validation, the view-pass switch, the response fold, the per-object block layout,
 * the channel images and every tile they will hold. Nothing is composited yet.
 *
 * With #PaintLayersFreezeBackend::CpuComposite the state queues the channel composites for
 * #BKE_paint_layers_freeze_state_step. With #ShaderBake it queues nothing: every channel that has
 * layers is listed by #BKE_paint_layers_freeze_state_targets and the state waits for
 * #BKE_paint_layers_freeze_state_bake_finish. A shader bake refuses a stack whose baked channels do
 * not all have one size, because its images are square and one snapshot records one size, and refuses
 * a stack with no channel that has layers, because there is nothing to bake.
 *
 * The returned state is never null; a preparation that could not start it is already finished and
 * #BKE_paint_layers_freeze_state_succeeded answers false, with the reason in the state's own reports.
 * Every other function of this family is safe on such a state.
 *
 * The caller drives the expensive part by calling #BKE_paint_layers_freeze_state_step from the main
 * thread, or from a worker while holding `WM_job_main_thread_lock_acquire` (the steps touch DNA,
 * images and node trees). A cancel releases everything through
 * #BKE_paint_layers_freeze_state_abort; the material is left live, exactly as before the create.
 */
PaintLayersFreezeState *BKE_paint_layers_freeze_state_create(
    Main &bmain,
    Material &ma,
    PaintLayersFreezeBackend backend = PaintLayersFreezeBackend::CpuComposite);

/**
 * Whether the state waits for an external shader bake. True for a #ShaderBake after a successful
 * preparation and before #BKE_paint_layers_freeze_state_bake_finish; false for the CPU composite.
 */
bool BKE_paint_layers_freeze_state_bake_pending(const PaintLayersFreezeState &state);

/** Whether the state lays one tile block per object instead of one shared block set. */
bool BKE_paint_layers_freeze_state_per_object(const PaintLayersFreezeState &state);

/**
 * The square size every baked target shares: the first baked channel's size, or zero when no channel
 * has layers. This is the bake's size, not #MaterialPaintLayerFrozen::size, which also covers a
 * neutral channel's canvas fallback.
 */
int BKE_paint_layers_freeze_state_size(const PaintLayersFreezeState &state);

/**
 * The channels a #ShaderBake still has to fill, one per wired channel that has layers. Empty for a
 * #CpuComposite. A channel without layers is already the channel's neutral fill and is not a target.
 */
Span<const PaintLayersFreezeTarget> BKE_paint_layers_freeze_state_targets(
    const PaintLayersFreezeState &state);

/**
 * The renders a per-object #ShaderBake owes, one per (object, UV tile) pair. Empty for a shared
 * state and for a #CpuComposite: those fill their channel images without a per-object bake. The
 * preparation placed every block already, so each entry names the object's block tile in the
 * channel images.
 */
Span<const PaintLayersFreezeObjectTarget> BKE_paint_layers_freeze_state_object_targets(
    const PaintLayersFreezeState &state);

/** The tiles the stack itself uses; the channel images also hold every per-object block tile. */
Span<const int> BKE_paint_layers_freeze_state_tiles(const PaintLayersFreezeState &state);

/**
 * Report the outcome of a shader bake. \a landed true means every target image was written: the
 * state moves to the point where #BKE_paint_layers_freeze_state_composites_done is true and the
 * commit may run. False fails the freeze with "The shader bake did not produce every frozen
 * channel", releasing the images and leaving the material live. A no-op unless
 * #BKE_paint_layers_freeze_state_bake_pending is true.
 */
void BKE_paint_layers_freeze_state_bake_finish(PaintLayersFreezeState &state, bool landed);

/**
 * Advance the state by at most one channel composite. A no-op once the state is finished or every
 * composite is written; the commit is a separate main-thread call
 * (#BKE_paint_layers_freeze_state_commit). Main thread, or under the job's main-thread lock.
 */
void BKE_paint_layers_freeze_state_step(PaintLayersFreezeState &state);

/** Whether the state has succeeded, failed or been aborted; no further step changes it. */
bool BKE_paint_layers_freeze_state_finished(const PaintLayersFreezeState &state);

/** Whether the state committed the snapshot. False while running and after a failure or abort. */
bool BKE_paint_layers_freeze_state_succeeded(const PaintLayersFreezeState &state);

/**
 * Progress in [0, 1]: the share of the queued composites already written. Zero while a shader bake
 * is pending; that job reports its own progress.
 */
float BKE_paint_layers_freeze_state_progress(const PaintLayersFreezeState &state);

/**
 * Whether every channel composite is written and the state waits for
 * #BKE_paint_layers_freeze_state_commit. The worker stops here; the commit builds node trees and
 * creates IDs, which belong on the true main thread rather than on a locked worker.
 */
bool BKE_paint_layers_freeze_state_composites_done(const PaintLayersFreezeState &state);

/**
 * The terminal commit after all composites: build the frozen tree, swap the instance, write the
 * object shifts and set #MA_PAINT_LAYERS_FROZEN. A no-op unless
 * #BKE_paint_layers_freeze_state_composites_done is true. Run on the main thread (the synchronous
 * wrapper and the job's end callback do); the state is finished afterwards, succeeded or failed.
 */
void BKE_paint_layers_freeze_state_commit(PaintLayersFreezeState &state);

/**
 * Move the state's own reports (the refusal reason, or a warning) into \a reports. A no-op when
 * \a reports is null. The state's list is empty afterwards, so calling this twice adds nothing twice.
 */
void BKE_paint_layers_freeze_state_reports_move(PaintLayersFreezeState &state, ReportList *reports);

/**
 * Release everything a cancelled or abandoned state created: the instance is detached from the
 * frozen tree, the response values and view pass are restored, the shifts written so far are
 * removed and the snapshot, its tree and its images are freed. A no-op when the state already
 * finished; aborting a committed freeze must not undo it.
 */
void BKE_paint_layers_freeze_state_abort(PaintLayersFreezeState &state);

/** Delete a state. #BKE_paint_layers_freeze_state_abort must have run (or the state finished). */
void BKE_paint_layers_freeze_state_free(PaintLayersFreezeState &state);

/**
 * Release a state whose material was deleted while the freeze job ran. The material and its
 * snapshot struct are gone, so the normal abort path may not dereference them; this frees the
 * channel images and the generated tree the state still owns, then marks the state aborted and
 * clears its material/snapshot pointers. The caller still has to call
 * #BKE_paint_layers_freeze_state_free.
 */
void BKE_paint_layers_freeze_state_material_gone(PaintLayersFreezeState &state);

/**
 * Take a snapshot of \a ma's stack: composite every channel the live generator wires into a
 * material-owned image, build the frozen root tree, point the material's instance at it, and set
 * #MA_PAINT_LAYERS_FROZEN. The view pass is forced to Combined and remembered.
 *
 * The scope is chosen automatically. A stack that reads the object
 * (#BKE_paint_layers_stack_object_dependent) or an object that carries an `ObjectPaintLayerMask`
 * record for this material's owner uid makes it per object: one UDIM block per referencing object,
 * its shift written into Frozen's own object property. Every other stack is shared: one tile block
 * set, the union of the tiles the stack itself uses, valid for every object. A per-object freeze
 * that does not fit the row bake's block grid is refused, never downgraded to shared.
 *
 * Before the snapshot is taken, a live tree whose description shape moved is regenerated so the
 * pixels come from the stack as it is, not from a stale tree; if that regeneration fails the freeze
 * is refused.
 *
 * All or nothing: when any step fails, the images, the tree and any frozen shift already written
 * are released, the instance and the view pass are left as they were, the flag is not set, and
 * false is returned with the reason in \a reports. This synchronous form is the wrapper over
 * #BKE_paint_layers_freeze_state_create and its steps, so background scripts and tests run the same
 * pipeline a window's progress job drives.
 *
 * A Material row whose source supplies a channel as a graph is composited from its rendered maps.
 * The editor's freeze operator starts the due row renders, defers the freeze until they land, and
 * then starts it automatically; a call that reaches this without those maps is refused rather than
 * frozen with the row silently omitted.
 */
bool BKE_paint_layers_freeze(Main &bmain, Material &ma, ReportList *reports);

/**
 * Drop Frozen mode from \a ma: clear #MA_PAINT_LAYERS_FROZEN, point the instance back at
 * #Material::paint_layers_tree (detaching the frozen tree), restore the source links and the
 * remembered view pass, free the snapshot's tree and images, and tag regeneration and shading.
 *
 * Always succeeds, including on a damaged or partial snapshot: a half-built or missing snapshot must
 * not trap the user in Frozen mode. Returns false when the material is not editable (a linked or
 * override datablock whose trees belong to another file), and while a freeze job is capturing the
 * stack: the job owns the snapshot until it commits or aborts, and unfreezing under it would tear
 * down the images it is writing.
 */
bool BKE_paint_layers_unfreeze(Main &bmain, Material &ma, ReportList *reports);

/**
 * Whether \a ma's stack can lay a different answer on different objects: a projected row or mask
 * item, a Mesh Map row, a Material row reading a render or a canvas, a node-group kind whose graph
 * reads the object, a generator in Object or Generated space, a source material whose live stack is
 * itself object-dependent, or a source graph that reads the object.
 *
 * Frozen uses this to choose between one shared snapshot and a per-object one. The walk is
 * conservative: a row whose kind this build cannot interpret answers true, because a false positive
 * only costs a larger snapshot while a false negative would freeze the wrong pixels.
 */
bool BKE_paint_layers_stack_object_dependent(const Material &ma);

/**
 * Whether the stack of \a ma may be edited: false while Frozen, and false while a freeze job is
 * capturing it (#MA_PAINT_LAYERS_FREEZING). True otherwise.
 *
 * This is the predicate for code that decides whether to offer an edit at all (polls, painting
 * target resolution); a mutation calls #BKE_paint_layers_edit_guard so a refused edit reports why.
 */
bool BKE_paint_layers_edit_allowed(const Material &ma);

/**
 * Guard every public stack mutation with this before it touches DNA.
 *
 * Returns true when the edit may proceed. Returns false while Frozen or while a freeze job owns the
 * stack, and, when \a reports is not null, adds an #RPT_ERROR naming which of the two it is.
 */
bool BKE_paint_layers_edit_guard(const Material &ma, ReportList *reports);

/**
 * Return the material's frozen snapshot, allocating an empty one when missing. Idempotent; does not
 * set #MA_PAINT_LAYERS_FROZEN (the freeze pipeline does that once the snapshot is complete).
 */
MaterialPaintLayerFrozen *BKE_paint_layers_frozen_ensure(Material &ma);

/**
 * Free the snapshot's struct and its object records, then null the material's pointer.
 *
 * The frozen tree and channel images are ID references and are **not** freed here: this is the
 * free path for an owner that does not own them (an evaluated copy shares them with the original),
 * and for a material free where the generic ID-user pass or `Main` teardown already owns them. The
 * pointers are nulled first so no caller can free them twice through this snapshot.
 *
 * Does not clear #MA_PAINT_LAYERS_FROZEN: the unfreeze pipeline owns that flag.
 */
void BKE_paint_layers_frozen_free_data(Material &ma);

/**
 * Free the snapshot's tree and every channel image with \a bmain, then release the struct and its
 * object records through #BKE_paint_layers_frozen_free_data. Use this when the snapshot's IDs are
 * the material's to free (unfreeze); use the `free_data` variant when they are not.
 *
 * Does not clear #MA_PAINT_LAYERS_FROZEN: the unfreeze pipeline owns that flag.
 */
void BKE_paint_layers_frozen_clear(Main &bmain, Material &ma);

/**
 * Point the material's stack instance at \a tree instead of whatever it reads now, moving the
 * instance's ID user from the old tree to the new one. Used by a real material copy: after
 * #BKE_paint_layers_generate_copy_data the copied instance still reads the copied live tree, but a
 * shared frozen snapshot is what that copy must render from. A no-op when \a ma has no embedded
 * node tree or no stack instance, or when the instance already reads \a tree.
 */
void BKE_paint_layers_frozen_instance_bind(Material &ma, bNodeTree &tree);

/**
 * Whether the snapshot of \a ma is complete enough to render from: the material is layered and
 * Frozen, the frozen tree is present and the material's stack instance reads it, every channel the
 * live stack wires has a `Result <name>` output on the frozen tree and an image whose dimensions
 * match the recorded size, written at a non-zero tile size. A per-object snapshot must also hold
 * only records with an object, at least one of them, and every record's tile block must exist in
 * every channel image, or the shader would sample an empty block.
 *
 * This is the load-time and repair check: a false answer means Frozen has to be cleared rather than
 * rendering a snapshot that samples missing images.
 *
 * The check is backend-agnostic: a #PaintLayersFreezeBackend::CpuComposite and a
 * #PaintLayersFreezeBackend::ShaderBake fill the same DNA (one image per wired channel, one frozen
 * tree, the same optional object records), so nothing here depends on how the pixels were written.
 */
bool BKE_paint_layers_frozen_validate(const Material &ma);

/**
 * Validate and repair a material's frozen snapshot after a file read or a library relink, once all
 * of the material's ID pointers have been remapped (from `IDTypeInfo::blend_read_after_liblink`).
 * Backend-agnostic, like #BKE_paint_layers_frozen_validate: a CPU composite and a shader bake leave
 * the same snapshot, so a file never records which path produced it.
 *
 * - A clear #MA_PAINT_LAYERS_FROZEN or a missing snapshot leaves the material live; a stray snapshot
 *   without the flag is released because only the flag makes it authoritative.
 * - Object records whose #MaterialPaintLayerFrozenObject::object is null or no longer names \a ma are
 *   dropped: the object is the persistent identity the record was made for, and a record without it
 *   would sample a block nobody owns.
 * - If the remaining snapshot cannot render (#BKE_paint_layers_frozen_validate), the flag is cleared
 *   and the snapshot released, and #MA_PAINT_LAYERS_REGEN is set so the live stack is rebuilt. A
 *   missing frozen tree, a missing channel image, or a per-object snapshot that lost every record
 *   all end this way: a damaged snapshot never renders and never traps the user. Before the snapshot
 *   is released, #BKE_paint_layers_frozen_response_restore puts the response values it folded back
 *   into the material, so the live look does not lose them (the saved deltas are the zeroes freeze
 *   wrote). A valid snapshot is left untouched, including a linked library's.
 *
 * The snapshot's tree and images are not freed here even when it is dropped: this runs before those
 * datablocks have their own ID pointers remapped, so freeing the tree would walk its nodes' image
 * pointers while they still hold the saving session's addresses. They are detached instead, and
 * since user counts are recomputed after loading, the tree is left with no user: it is not written
 * on the next save and is released with Main. Only call this on a freshly read material, not on a
 * live one whose IDs are owned elsewhere.
 */
void BKE_paint_layers_frozen_after_load(Material &ma);

/**
 * Append every channel image the snapshot of \a ma holds to \a r_images, once each. Empty when the
 * material has no snapshot. The images are shared by all object records of a per-object snapshot, so
 * a record never adds one of its own.
 */
void BKE_paint_layers_frozen_images_collect(const Material &ma, Vector<Image *> &r_images);

/**
 * Approximate packed size of the snapshot, in bytes: the RGBA texel cost of every channel image
 * times the number of UDIM tiles that image actually owns (one un-tiled channel counts as one tile),
 * so a per-object snapshot's block rectangles and the stack's own tiles are both covered. Zero when
 * the material has no snapshot.
 */
uint64_t BKE_paint_layers_frozen_size_bytes(const Material &ma);

}  // namespace blender
