/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/** \file
 * \ingroup bke
 *
 * The description of a layered material's stack: adding, removing, looking rows up and editing
 * them in place.
 *
 * A layered material keeps its stack as DNA (`Material::paint_layers`), not as a node graph.
 * Everything here is therefore description-only and never touches a node tree. Rows are addressed
 * by their #MaterialPaintLayer::marker, never by position: an index is ambiguous, while a marker
 * survives reordering and copying.
 *
 * Every mutation marks #MA_PAINT_LAYERS_REGEN and tags the material's shading. Setting the active
 * marker does not: it moves a cursor, not the stack.
 */

#include <cmath>
#include <cstdint>
#include <memory>

#include "BLI_function_ref.hh"
#include "BLI_math_base.h"
#include "BLI_math_vector_types.hh"
#include "BLI_rect.h"
#include "BLI_set.hh"
#include "BLI_span.hh"
#include "BLI_string.h"
#include "BLI_vector.hh"

#include "BKE_paint_layers_target.hh"
#include "BKE_paint_layers_tile.hh"
#include "BKE_paint_material_composite_surface.hh"

#include "DNA_listBase.h"
#include "DNA_uuid_types.h"

namespace blender {

/**
 * Bit set of material paint channels, bit N for #eMaterialPaintChannel N. 32 bits because the
 * channel count is past 16; a narrower type would silently drop the top channels.
 */
using PaintChannelMask = uint32_t;

struct Image;
struct Depsgraph;
struct Main;
struct bNodeTree;
struct Material;
struct MaterialPaintLayer;
struct MaterialPaintLayerText;
struct MaterialPaintLayerChannel;
struct MaterialPaintLayerCurvePatch;
struct MaterialPaintLayerIdColor;
struct MaterialPaintLayerProjection;
struct MaterialSourceResolve;
struct Object;
struct PaintVector;
struct Scene;
struct ViewLayer;
struct Brush;
struct ReportList;
struct bNodeSocket;
enum eMaterialPaintChannel : int8_t;
enum eMaterialPaintLayerBlend : int8_t;
enum eMaterialPaintLayerFilter : int16_t;
enum eMaterialPaintLayerMapEncoding : int8_t;
enum eMaterialPaintLayerSource : int8_t;

/* -------------------------------------------------------------------- */
/** \name Layered material
 * \{ */

/**
 * Whether \a ma is a layered material: its stack is the DNA description (#MA_PAINT_LAYERED).
 *
 * This is the one flag test every guard shares, so a layered material is never read as a stack it
 * is not.
 */
bool BKE_paint_layers_is_layered(const Material &ma);

/**
 * Whether any leaf row of \a ma's stack is enabled. A stack with none covers nothing, which is what
 * the display checker reads as "no data here".
 */
bool BKE_paint_layers_any_row_enabled(const Material &ma);

/** A description edit: whatever is derived from the description is stale until it is rebuilt. */
void BKE_paint_layers_tag_edited(Material &ma);

/** Whether \a row's kind reads a Color Band (the Color Ramp filter). */
bool BKE_paint_layers_ramp_supported(const MaterialPaintLayer &row);

/**
 * Whether \a row's kind may work in the Normal channel (a filter that reads the encoding as numbers
 * or lays a normal from the Height), so the channel row offers its Normal switch.
 */
bool BKE_paint_layers_normal_channel_supported(const MaterialPaintLayer &row);

/** Whether \a row's kind reads the Height and works in the Normal channel alone. */
bool BKE_paint_layers_reads_height(const MaterialPaintLayer &row);

/**
 * The row's ramp payload, allocated with the default black-to-white band when it has none. Only a
 * kind with a Ramp parameter gets one; returns null for every other kind.
 */
struct MaterialPaintLayerRamp *BKE_paint_layers_ramp_ensure(MaterialPaintLayer &row);

/**
 * Tag \a ma for regeneration when \a data is a row's Color Band or one of its stops. Called from
 * the ColorRamp RNA update callback, which receives either the band or a stop of it.
 */
bool BKE_paint_layers_ramp_edited(Material &ma, const void *data);

/** Whether \a row's kind reads a CurveMapping (the RGB Curves filter). */
bool BKE_paint_layers_curves_supported(const MaterialPaintLayer &row);

/**
 * The row's curves payload, allocated with a flat 0..1 four-curve mapping when it has none. Only a
 * kind with a Curves parameter gets one; returns null for every other kind.
 */
struct MaterialPaintLayerCurves *BKE_paint_layers_curves_ensure(MaterialPaintLayer &row);

/**
 * Sync \a ma's generated curves nodes with the row's curve mapping, in place: the node's storage
 * re-copies the mapping and no group is rebuilt, so a curve widget drag is cheap. \a bmain is the
 * main the tree updates run against. Called from the RNA update of the mapping pointer, which the
 * curve widget fires after every edit of it.
 *
 * During a point drag — the calls made inside #BKE_paint_layers_curves_live_begin and
 * #BKE_paint_layers_curves_live_end — the bake flags are left alone and only the node and the
 * shading are updated; the edit that ends the drag re-checks the shape with "remove doubles" and
 * marks the bake stale there.
 *
 * \return true when \a data is a row's curve mapping. When the tree no longer carries the curves
 * node the description expects, the material is tagged #MA_PAINT_LAYERS_REGEN instead (a rebuild),
 * never left stale.
 */
bool BKE_paint_layers_curves_edited(Main &bmain, Material &ma, const void *data);

/**
 * Open a live-drag scope on this thread: curve edits made until the matching
 * #BKE_paint_layers_curves_live_end take the in-place node sync only, without the bake flags, so
 * a point drag re-renders no baked maps. The curve template's "live update" callback wraps its
 * RNA update in these; the final update on release runs outside of the scope. The scopes nest,
 * and the calls must pair (asserted).
 */
void BKE_paint_layers_curves_live_begin();

/** Close the innermost live-drag scope #BKE_paint_layers_curves_live_begin opened. */
void BKE_paint_layers_curves_live_end();

/**
 * Whether \a row's kind is CPU-computed (a Blur, a Noise): the live graph cannot express it, so the
 * row is baked for it once the user leaves the row or asks for the update.
 */
bool BKE_paint_layers_kind_needs_bake(const MaterialPaintLayer &row);

/**
 * Bring a generator row's stored parameters up to the current SP-style Global block: old files
 * stored Curvature's `global_balance` in -1..1 and the map generators' local levels as
 * `contrast`/`brightness`. The migration runs once, marked by the presence of the newer
 * `global_invert` parameter, and is a no-op for rows already carrying it.
 */
void BKE_paint_layers_generator_global_params_migrate(MaterialPaintLayer &row);

/** Whether \a row's kind reads a color balance (the Color Balance filter). */
bool BKE_paint_layers_color_balance_supported(const MaterialPaintLayer &row);

/**
 * The row's color balance payload, allocated with the neutral values when it has none. Only a kind
 * with a Color Balance parameter gets one; returns null for every other kind.
 */
struct MaterialPaintLayerColorBalance *BKE_paint_layers_color_balance_ensure(MaterialPaintLayer &row);

/**
 * Mark \a ma value-edited when \a data is a row's color balance: the balance reaches the generated
 * tree as group-input values, so no group is rebuilt and the bake flags follow the stack's hash.
 * Called from the balance RNA update callbacks.
 */
bool BKE_paint_layers_color_balance_edited(Material &ma, const void *data);

/** Whether \a row's kind reads a channel-mixer matrix (the Channel Mixer filter). */
bool BKE_paint_layers_channel_mixer_supported(const MaterialPaintLayer &row);

/** Whether \a row's kind is a Color Match grade, which draws its parameters through its own hook. */
bool BKE_paint_layers_color_match_supported(const MaterialPaintLayer &row);

/**
 * Whether \a row's kind reads the row's own image slot (#MaterialPaintLayer::effect_image): the
 * registry's slot flag, as the kernel, the dependency walk and the UI read it.
 */
bool BKE_paint_layers_reads_image_slot(const MaterialPaintLayer &row);

/**
 * The row's channel-mixer payload, allocated with the neutral matrix (identity, zero constants) when
 * it has none. Only a kind with a Channel Mixer parameter gets one; returns null for every other
 * kind.
 */
struct MaterialPaintLayerChannelMixer *BKE_paint_layers_channel_mixer_ensure(MaterialPaintLayer &row);

/**
 * Mark \a ma value-edited when \a data is a row's channel mixer: the matrix reaches the generated
 * tree as group-input values, so no group is rebuilt and the bake flags follow the stack's hash.
 * Called from the mixer RNA update callbacks.
 */
bool BKE_paint_layers_channel_mixer_edited(Material &ma, const void *data);

/**
 * A strictly value-only edit (a row's opacity, a Fill row's constant): the generated tree keeps its
 * nodes and only its values are re-synced, so no shader rebuild happens. Falls back to
 * #BKE_paint_layers_tag_edited when the tree no longer matches the description's values.
 */
void BKE_paint_layers_tag_value_edited(Material &ma);

/** \} */

/* -------------------------------------------------------------------- */
/** \name Folders
 * \{ */

/**
 * Whether \a layer is a folder: a row that holds its stack in #MaterialPaintLayer::children and lays
 * their isolated result over what is below.
 *
 * The one test for folder-ness everywhere -- the generator, the CPU composite, the channel rules and
 * the UI -- so a row can never be a folder on one side and a leaf on another. It reads
 * #MaterialPaintLayer::source (#MA_PAINT_LAYER_SOURCE_STACK), never a non-empty children list: an
 * emptied folder stays a folder.
 */
bool BKE_paint_layers_is_folder(const MaterialPaintLayer &layer);

/** Whether the folder \a layer holds any row (an emptied folder reports false). */
bool BKE_paint_layers_has_children(const MaterialPaintLayer &layer);

/**
 * Whether \a folder is a Pass Through folder: a folder that adds nothing but grouping, so its rows
 * are laid in the stack exactly as if it were not there.
 *
 * True for a folder with no mask and no content correction, the Mix blend and full opacity (a
 * mask or a correction folds a factor or a colour into the folder's own row, which an inlined
 * folder has none of). Visibility is deliberately not
 * part of it: a hidden Pass Through folder has no row to carry its visibility, so it multiplies its
 * rows' opacity by zero instead, which is a value edit, not a different graph. The one reader of
 * the mode, for the generator and the CPU composite alike.
 */
bool BKE_paint_layers_folder_is_pass_through(const MaterialPaintLayer &folder);

/**
 * Visit every row of \a ma's stack, depth first: a row, then -- for a folder -- the rows it holds,
 * each with its parent folder (null at the top level). This is the one order the Outliner numbers
 * rows by and every nested walk of the description uses.
 *
 * Mask items are not rows of the stack and are not visited. Return false from \a fn to stop.
 */
void BKE_paint_layers_foreach(
    const Material &ma,
    FunctionRef<bool(const MaterialPaintLayer &layer, const MaterialPaintLayer *parent)> fn);
void BKE_paint_layers_foreach(
    Material &ma, FunctionRef<bool(MaterialPaintLayer &layer, MaterialPaintLayer *parent)> fn);

/**
 * Visit every row of \a ma that reads another material: the Material rows of the stack and the
 * Material corrections laid over any row, a folder's included. Each is visited with its place in
 * the description only; use #BKE_paint_layers_correction_owner for a correction's row. Return
 * false from \a fn to stop.
 */
void BKE_paint_layers_foreach_source_row(const Material &ma,
                                         FunctionRef<bool(const MaterialPaintLayer &row)> fn);
void BKE_paint_layers_foreach_source_row(Material &ma,
                                         FunctionRef<bool(MaterialPaintLayer &row)> fn);

/**
 * The list of \a ma's stack that directly holds \a layer -- the top-level list or a folder's
 * children, at any depth -- or null when \a layer is not part of the stack.
 */
ListBaseT<MaterialPaintLayer> *BKE_paint_layers_owner_list(Material &ma,
                                                           const MaterialPaintLayer &layer);
const ListBaseT<MaterialPaintLayer> *BKE_paint_layers_owner_list(
    const Material &ma, const MaterialPaintLayer &layer);

/** The folder that holds \a layer, or null when it hangs on the top level (or is not in \a ma). */
MaterialPaintLayer *BKE_paint_layers_parent(Material &ma, const MaterialPaintLayer &layer);

/** Whether \a marker names \a root itself or any row nested under it. */
bool BKE_paint_layers_subtree_contains(const MaterialPaintLayer &root, const bUUID &marker);

/**
 * Fold \a layers into a new folder row, which takes the position of the lowest member. The rows
 * keep their markers, their order and their own subtrees.
 *
 * \return the folder, or null when \a layers is empty or its rows do not all hang on one and the
 * same list of \a ma's stack (grouping across nesting levels is refused).
 */
MaterialPaintLayer *BKE_paint_layers_group(Material &ma, Span<MaterialPaintLayer *> layers);

/**
 * Lift the rows held by \a folder into the list that owns it, at its position and in their order,
 * and free the folder itself. The rows keep their markers and subtrees.
 *
 * \return false when \a folder is null, not part of \a ma, or not a folder.
 */
bool BKE_paint_layers_ungroup(Material &ma, MaterialPaintLayer *folder);

/** \} */

/* -------------------------------------------------------------------- */
/** \name Description edits
 * \{ */

/**
 * Where #BKE_paint_layers_add puts the new row relative to its anchor.
 *
 * Mirrors the `place` names the RNA uses (`'ABOVE'`, `'BELOW'` and `'INTO'`).
 */
enum class PaintLayerPlace : int8_t {
  /** Directly above the anchor. */
  Above = 0,
  /** Directly below the anchor. */
  Below,
  /**
   * Inside the anchor, which has to be a folder: on top of what it holds. A place of its own rather
   * than "above the folder's top row", because an empty folder has no row to name -- and an empty
   * folder is exactly what a folder is when it is made to be filled.
   */
  Into,
};

/**
 * Add a Paint row to \a ma.
 *
 * With a null \a anchor the row is appended on top of the stack; otherwise it is placed relative
 * to \a anchor by \a place, in the list that holds the anchor. #PaintLayerPlace::Into requires the
 * anchor to be a folder (#BKE_paint_layers_is_folder): the row goes on top of what it holds. Nothing
 * here turns a plain row into a folder, so a caller that wants "into a plain row" groups instead
 * (#BKE_paint_layers_group). The row is given a fresh #bUUID marker unique within \a ma, and the
 * usual defaults: enabled, full opacity, no channels (see #BKE_paint_layers_default_channels_apply).
 *
 * Sets #MA_PAINT_LAYERED on \a ma -- a material that owns a description is a layered material --
 * and marks the material's derived state stale; see the file comment.
 *
 * \return the new row, or null when \a anchor is non-null but is not part of \a ma's stack, or
 * when \a place is Into and \a anchor is not a folder.
 */
MaterialPaintLayer *BKE_paint_layers_add(Material &ma,
                                         const char *name,
                                         MaterialPaintLayer *anchor,
                                         PaintLayerPlace place);

/**
 * Deep-copy the branch of \a layer into a new row placed directly above it, in the list that holds
 * it.
 *
 * Every row of the branch -- a folder's children included -- gets a fresh #bUUID marker unique
 * within \a ma, a copy of the row's own state (flag, opacity, name) and its channel records, and --
 * never the shared map -- a copy of each image a channel references.
 *
 * \return the copy, or null when \a layer is null or not part of \a ma.
 */
MaterialPaintLayer *BKE_paint_layers_duplicate(Main &bmain,
                                               Material &ma,
                                               MaterialPaintLayer *layer);

/**
 * Deep-copy \a src (a stack row of another material) into \a ma by \a place relative to \a anchor
 * (null anchor = on top of the stack), keeping its name, role and branch: channel records,
 * projection payload with its controller, masks, effects and folder children, each with fresh
 * markers unique within \a ma.
 *
 * \param share_images: the channel maps are shared with the source (one more user) instead of
 *   copied. The decal path needs the share -- a decal's image is one content every copy shows --
 *   while the ordinary duplicate takes a map of its own, because a map is painted in place and a
 *   shared one would turn every stroke on one copy into a stroke on the other. Masks and effects
 *   get maps of their own either way.
 *
 * \return the copy, or null when \a src is not a stack row (an effect or a mask item belongs to
 *   its row's list), or the anchor cannot take it.
 */
MaterialPaintLayer *BKE_paint_layers_copy_to_material(Main &bmain,
                                                      Material &ma,
                                                      const MaterialPaintLayer &src,
                                                      MaterialPaintLayer *anchor,
                                                      PaintLayerPlace place,
                                                      bool share_images);

/**
 * Give a freshly authored Paint or Fill \a layer the channels it takes part in by default: an
 * enabled record with no map for every channel of the material's global set
 * (#BKE_paint_layers_channel_set_mask_get).
 *
 * A row only reaches a channel through a channel record, so a layer with no records is inert.
 * Every authoring path -- `Material.paint_layers.new`, `MATERIAL_OT_new_layered` and the shared Add
 * policy -- calls this one function, so the default set is decided in exactly one place. Existing
 * records are left as they are, so the call is idempotent. A set that was never authored derives
 * from the layer records and the build default, so this is also how the build default reaches a
 * fresh stack.
 *
 * \a limit_mask narrows the channels that get a record to the ones it names too (all by default),
 * so a caller can start a row with fewer channels than the set offers; a channel without a record
 * reads as off and is switched on later through #BKE_paint_layers_channel_add.
 */
void BKE_paint_layers_default_channels_apply(Material &ma,
                                             MaterialPaintLayer &layer,
                                             PaintChannelMask limit_mask = ~PaintChannelMask(0));

/**
 * The material's global paint channel set, as a bitmask over #eMaterialPaintChannel (`1 << channel`).
 *
 * When #Material::paint_layers_channels is zero the set is derived: the union of every layer's
 * channel records plus the build default (Base Color, Metallic, Roughness, Normal, AO), so a file
 * written before the field existed reads the same set it always offered. The derived set is never
 * empty. Base Color is an ordinary channel of the set and may be absent from a stored one; the
 * getter does not force it back in. An empty stored set is impossible: the setters refuse it.
 *
 * Derived and stored sets differ on purpose in one respect: a derived set (field zero) is a union
 * over the records, so it follows them when a record is added; a stored set is the user's filter and
 * never changes because a record was authored (#BKE_paint_layers_channel_add), only through the
 * setters. A caller that must put a channel into the set does so explicitly.
 * This is a read-only view of the description; it never creates a channel record.
 */
PaintChannelMask BKE_paint_layers_channel_set_mask_get(const Material &ma);

/** Whether \a channel is in \a ma's global paint channel set. */
bool BKE_paint_layers_channel_in_set(const Material &ma, eMaterialPaintChannel channel);

/**
 * \a channel when \a ma's set holds it, otherwise the first channel of the set (in
 * #eMaterialPaintChannel order). For cursors that live outside the material, such as the Stack
 * Layers channel selection, which must not rest on a channel the material leaves out.
 */
int BKE_paint_layers_channel_clamp_to_set(const Material &ma, int channel);

/**
 * Add or remove \a channel from \a ma's global paint channel set, materializing the derived set on
 * the first explicit write (a zero field becomes the computed mask, then the edit is applied).
 *
 * The layers are never touched: no channel record or map is created or removed, so switching a
 * channel off keeps every layer's data and switching one on does not author records. Base Color is
 * an ordinary channel and may be switched off, but the set can never become empty: removing the
 * last channel is refused.
 *
 * \return false when \a channel is out of range, or when disabling it would leave the set empty.
 */
bool BKE_paint_layers_channel_set_enable(Material &ma,
                                         eMaterialPaintChannel channel,
                                         bool enabled);

/**
 * Write \a ma's global paint channel set as a whole bitmask. The mask cannot be empty (must have at
 * least one channel) and Base Color has no special status: it may be left out. The layers are never
 * touched; see #BKE_paint_layers_channel_set_enable.
 *
 * \return true when the mask was accepted (written, or already the stored one), false when \a mask
 * was empty and the set was left unchanged.
 */
bool BKE_paint_layers_channel_set_mask_set(Material &ma, uint32_t mask);

/**
 * The channel set a fresh stack offers before any set is authored: the build default (Base Color,
 * Metallic, Roughness, Normal, AO). What a zero #Material::paint_layers_channels field derives. The
 * New Layered Material dialog proposes #BKE_paint_layers_new_material_channel_set instead, which
 * adds Height.
 */
uint32_t BKE_paint_layers_default_channel_set();

/**
 * The channels a Paint or Fill row added from the Stack starts with (Base Color, Metallic,
 * Roughness, Normal); see #PaintLayerAddParams::starter_channels_only. The rest stay off until the
 * user adds them to the row.
 */
uint32_t BKE_paint_layers_starter_channel_set();

/**
 * The channel set a brand-new layered material starts from: the build default plus Height. Only the
 * authoring path (#MATERIAL_OT_new_layered) uses it, so a stack that opens from a file without an
 * authored set keeps #BKE_paint_layers_channel_set_mask_get's build default and never gains Height
 * on its own. The extra channel is stored on creation, so a set read back is an authored one.
 */
uint32_t BKE_paint_layers_new_material_channel_set();

/**
 * Give a brand-new layered material the response values a freshly created stack starts from: Bump
 * Strength five and Bump Distance one (the fields store the distance from one, so Strength is four
 * and the other two are zero). Only the authoring path (#MATERIAL_OT_new_layered) calls it; a file
 * written before the fields existed keeps its zeroes, which read as one, and Normal Strength stays
 * one.
 */
void BKE_paint_layers_new_material_response_apply(Material &ma);

/**
 * Freeze the derived channel set into #Material::paint_layers_channels when the field is still zero.
 *
 * While the field is zero #BKE_paint_layers_channel_set_mask_get recomputes the union of every
 * layer record plus the build default on each call, which the per-channel filter does in hot loops.
 * This stores that derived view once, so the filter reads a plain bitmask afterwards. Quiet on
 * purpose -- the field is derived state, not a user edit -- so no tag, regeneration or undo step is
 * forced; callers on an authoring path already tag the material themselves.
 *
 * A no-op when the field is already nonzero, so it is idempotent and never touches a layer record.
 */
void BKE_paint_layers_channels_materialize(Material &ma);

/**
 * Whether \a ma's stack composites over the material's own node graph
 * (#MA_PAINT_LAYERS_SOURCE_GRAPH).
 *
 * A stack created from scratch builds its chains over constants; a converted one lays its rows over
 * the channels of the graph the user built by hand. The generated tree then carries interface
 * inputs named `Source <channel>` -- one per wired channel -- and the links that fed the Principled
 * feed those instead, so the graph's nodes keep their meaning and the generator never edits them.
 * A conversion that flattens the graph into maps instead (a Fill layer of baked maps) leaves this
 * off: after the bake the graph is gone and the stack owns everything.
 */
bool BKE_paint_layers_source_graph_get(const Material &ma);

/**
 * Turn the source-graph mode of \a ma on or off, and tag the material for regeneration: the mode
 * changes which chains the generated tree builds (a `Source <channel>` bottom instead of a
 * constant) and what the wiring step adopts. Layers and their records are never touched.
 */
void BKE_paint_layers_source_graph_set(Material &ma, bool enabled);

/**
 * How many channels \a layer takes part in, the measure of the nodes it adds to the generated tree.
 *
 * Follows the same participation rule the generator uses (#paint_layer_row_participates), so a
 * record that carries neither a map nor any alpha counts for nothing: it wires no channel and costs
 * no node. The UI reads this to warn about a row heavy enough to bake in AUTO mode; a fresh row
 * whose records are all empty weighs zero, however wide the material's channel set is.
 */
int BKE_paint_layers_layer_channel_weight(const Material &ma, const MaterialPaintLayer &layer);

/**
 * Remove \a layer from \a ma, freeing it and, for a folder, everything it holds.
 *
 * When the active marker names the removed row or a row nested under it, the active marker is
 * cleared: a marker that resolves to nothing is worse than no selection, and silently moving the
 * selection to a neighbour would hide that the row the user was working on is gone.
 *
 * \return false when \a layer is null or not part of \a ma.
 */
bool BKE_paint_layers_remove(Material &ma, MaterialPaintLayer *layer);

/**
 * The base mask item of \a layer (#MA_PAINT_LAYER_MASK_BASE), or null when the row has no mask.
 *
 * A mask is a coverage factor laid over its row: the row is wholly visible where the mask reads
 * one and hidden where it reads zero. The item is a #MA_PAINT_LAYER_ROLE_MASK_ITEM row that lives in
 * #MaterialPaintLayer::mask_stack, never in the stack itself; its Base Color record holds the
 * mask's constant until a stroke gives it a map. The channel, enabled and opacity edits below
 * accept the item like any row.
 */
MaterialPaintLayer *BKE_paint_layers_mask_base(MaterialPaintLayer &layer);
const MaterialPaintLayer *BKE_paint_layers_mask_base(const MaterialPaintLayer &layer);

/**
 * The constant coverage of the mask item \a item, in 0..1: the mean of its Base Color record, the
 * number the generator's value input and the CPU composite both read. One for an item with no
 * record. The UI and RNA go through this rather than reading the record's first component.
 */
float BKE_paint_layers_mask_constant(const MaterialPaintLayer &item);

/**
 * Give \a layer a base mask of constant \a value (clamped to 0..1): the row's coverage starts at
 * `F = value`, and a Mask-mode stroke turns the constant into a map.
 *
 * \return the new item, or null when \a layer is not part of \a ma or already has a mask.
 */
MaterialPaintLayer *BKE_paint_layers_mask_add(Material &ma, MaterialPaintLayer *layer, float value);

/**
 * Give \a layer a mask that reads \a image: the white base mask an Add White Mask makes, and a
 * Fill correction over it whose Base Color record carries the image -- its grey and its alpha -- as
 * the coverage it lays, the same pair the Outliner's drop of an image makes. The correction takes
 * no stroke: a Mask-mode stroke paints the base mask, and the texture is the correction's to carry.
 *
 * The caller keeps its own user for \a image; the correction's record takes one of its own.
 *
 * \return the new correction, or null when \a layer is not part of \a ma or already has a mask.
 */
MaterialPaintLayer *BKE_paint_layers_mask_add_image(Material &ma,
                                                   MaterialPaintLayer &layer,
                                                   Image &image);

/**
 * Remove the whole mask of \a layer (the base item and any item over it), letting go of their maps.
 *
 * \return false when \a layer is not part of \a ma or has no mask.
 */
bool BKE_paint_layers_mask_remove(Material &ma, MaterialPaintLayer *layer);

/**
 * Give \a target a copy of \a source's mask, replacing the one it had. Every item of the copy has a
 * marker and maps of its own, so painting one mask never changes the other.
 *
 * \return false when \a source has no mask, the two are the same row, or \a target is not a row of
 * \a ma's stack.
 */
bool BKE_paint_layers_mask_copy(Main &bmain,
                                Material &ma,
                                const MaterialPaintLayer &source,
                                MaterialPaintLayer &target);

/**
 * Add a mask correction over \a layer's base mask: a #MA_PAINT_LAYER_ROLE_MASK_ITEM row with the
 * Mix blend and one Base Color record, linked on top of \a layer's mask. It lays `C` over the mask's
 * coverage `F` by `A * opacity`, `F = blend(F, C, A * opacity)`, with `C` the grey of its map (its
 * alpha `A`) or, as a Fill, its constant (`A` one).
 *
 * A Paint correction (the Image source) lays nothing until it has a map, which the first stroke in
 * Mask mode creates; a Fill correction (the Constant source) starts as the grey \a value and takes
 * no stroke at all -- its coverage is the texture (or the constant) it carries, never a map a brush
 * writes; a Gradient correction (the Generator source) lays its ramp's grey, its alpha and its
 * line. Like a row's, its opacity, blend and visibility are its own settings.
 *
 * \param name: the correction's name, or null for "Mask Paint" / "Mask Fill" / "Mask Gradient".
 * \return the new item, or null when \a layer is not a row of \a ma's stack, has no base mask, or
 * \a source is not Image, Constant or Generator.
 */
MaterialPaintLayer *BKE_paint_layers_mask_item_add(Material &ma,
                                                   MaterialPaintLayer *layer,
                                                   eMaterialPaintLayerSource source,
                                                   const char *name,
                                                   float value = 1.0f);

/**
 * Remove the mask correction \a item from its row, letting go of its map. The base mask stays (it
 * goes with the whole mask, #BKE_paint_layers_mask_remove). The active marker moves to the row when
 * it named the item.
 *
 * \return false when \a item is the base or not a mask item of a row of \a ma.
 */
bool BKE_paint_layers_mask_item_remove(Material &ma, MaterialPaintLayer *item);

/** The row whose mask holds \a item (base or correction), or null when it is no mask item of
 * \a ma. */
MaterialPaintLayer *BKE_paint_layers_mask_item_owner(Material &ma, const MaterialPaintLayer &item);

/** The const twin, for a reader that only looks the item's row up. */
const MaterialPaintLayer *BKE_paint_layers_mask_item_owner(const Material &ma,
                                                          const MaterialPaintLayer &item);

/* -------------------------------------------------------------------- */
/** \name Color ID colours of a map-coverage mask item
 *
 * The colours a #MA_PAINT_LAYER_FILTER_COLOR_ID item matches. The list is owned by the item; these
 * calls are the only mutators RNA and the operators go through, so no caller writes the DNA list
 * directly. Adding or removing a colour changes the generated graph's shape (a comparison per
 * colour), so those tag a topology edit; the colour and its enabled flag are values the graph reads
 * as inputs, so those tag a value-only edit.
 * \{ */

/**
 * Add a colour to the Color ID item \a item, on top of the list (newest first), enabled.
 * \return the new record, or null when \a item is not a Color ID item of \a ma.
 */
MaterialPaintLayerIdColor *BKE_paint_layers_id_color_add(Material &ma,
                                                         MaterialPaintLayer *item,
                                                         const float color[3]);

/** Remove \a color from its item. False when it is not one of the item's colours. */
bool BKE_paint_layers_id_color_remove(Material &ma,
                                      MaterialPaintLayer *item,
                                      MaterialPaintLayerIdColor *color);

/** Enable or disable \a color; a disabled colour is skipped by the match. Value-only. */
bool BKE_paint_layers_id_color_set_enabled(Material &ma,
                                           MaterialPaintLayer *item,
                                           MaterialPaintLayerIdColor *color,
                                           bool enabled);

/** Set \a color's RGB, in the ID Map's raw data space. Value-only. */
bool BKE_paint_layers_id_color_set_color(Material &ma,
                                         MaterialPaintLayer *item,
                                         MaterialPaintLayerIdColor *color,
                                         const float value[3]);

/** Set the per-colour tolerance of \a color, used in Advanced mode. Value-only. */
bool BKE_paint_layers_id_color_set_tolerance(Material &ma,
                                             MaterialPaintLayer *item,
                                             MaterialPaintLayerIdColor *color,
                                             float tolerance);

/**
 * Make \a image read as data (the Non-Color role), as the ID Map of a Color ID item must: the
 * shader, the CPU mask and the picker then all see the file's raw texel values, whatever colorspace
 * the file was opened with. Does nothing when it already is data.
 */
void BKE_paint_layers_map_coverage_image_use_data(Main &bmain, Image &image);

/**
 * Make \a image read as data when a map of it lands on a scalar \a channel of a row: the channel's
 * value is data, and an sRGB decode would bend it before the stack -- and before a map encoding's
 * inversion -- sees it. A colour channel leaves the image as it is, and so does one already read
 * as data. Specular is left alone too: its map may be the specular colour (the F0 map encoding),
 * which is a colour and must keep its colour space.
 */
void BKE_paint_layers_channel_map_use_data(Main &bmain,
                                           Image &image,
                                           eMaterialPaintChannel channel);

/** Whether \a item is a map-driven mask coverage operator (Color ID or UV Island). */
bool BKE_paint_layers_is_map_coverage(const MaterialPaintLayer &item);

/**
 * Whether \a row is a transform effect (a Transform Mapping or a Mirror): it transforms the UV the
 * row it hangs on reads its content at, instead of correcting a colour. It carries no channel
 * records, and its opacity and blend lay nothing.
 */
bool BKE_paint_layers_is_transform_effect(const MaterialPaintLayer &row);

/**
 * Whether \a owner is the kind of row a transform effect may hang on: a row that lays a map of its
 * own (a Paint row, a Fill) or reads a source at its UV (a Material row) has content to move. A
 * folder, a Mesh Map row and a generator refuse, and so does any correction.
 */
bool BKE_paint_layers_transform_input_supported(const MaterialPaintLayer &owner);

/**
 * The Image a map-coverage item samples, or null when it has none or its Base Color record is
 * disabled: the same rule the shader and the CPU mask follow.
 */
Image *BKE_paint_layers_map_coverage_image_get(const MaterialPaintLayer &item);

/** Tolerance and softness of the map-coverage item \a item (its kind's parameters). */
float BKE_paint_layers_coverage_tolerance_get(const MaterialPaintLayer &item);
float BKE_paint_layers_coverage_softness_get(const MaterialPaintLayer &item);

/** Whether the output of the mask item \a item is inverted (black where it matches). */
bool BKE_paint_layers_mask_item_is_inverted(const MaterialPaintLayer &item);

/** Whether the map-coverage item \a item outputs its match scaled by its gradient value. */
bool BKE_paint_layers_mask_item_is_gradient(const MaterialPaintLayer &item);

/**
 * Enable or disable the Gradient output of the map-coverage item \a item: its match is then scaled
 * by the item's Base Color constant (see #BKE_paint_layers_mask_item_output_value). Value-only.
 * \return false when \a item is not a map-coverage mask item of \a ma.
 */
bool BKE_paint_layers_mask_item_set_gradient(Material &ma,
                                             MaterialPaintLayer *item,
                                             bool gradient);

/** Whether the Color ID item compares each colour with its own tolerance (Advanced mode). */
bool BKE_paint_layers_mask_item_is_color_id_advanced(const MaterialPaintLayer &item);

/**
 * Enable or disable the per-colour tolerance mode of the Color ID item \a item. It changes the
 * generated graph's shape (one tolerance input per colour), so it is a topology edit.
 * \return false when \a item is not a Color ID mask item of \a ma.
 */
bool BKE_paint_layers_mask_item_set_color_id_advanced(Material &ma,
                                                      MaterialPaintLayer *item,
                                                      bool advanced);

/** Whether the output map of \a item carries its coverage in the alpha channel. */
bool BKE_paint_layers_mask_item_is_alpha_background(const MaterialPaintLayer &item);

/** Store the alpha-background choice of the map-coverage item \a item. Value-only. */
bool BKE_paint_layers_mask_item_set_alpha_background(Material &ma,
                                                     MaterialPaintLayer *item,
                                                     bool alpha_background);

/**
 * The scale the match of \a item is multiplied by: the item's Base Color constant in Gradient mode,
 * one otherwise. The generator, the CPU composite and the pickers read this one number.
 */
float BKE_paint_layers_mask_item_output_value(const MaterialPaintLayer &item);

/**
 * The contrast of the mask item \a item: the multiplier its coverage is reshaped around its half
 * with, 1 for every file written before the option. 0 flattens the coverage to its half, 5 sharpens
 * its edge.
 */
float BKE_paint_layers_mask_contrast_get(const MaterialPaintLayer &item);

/**
 * Store the actual contrast multiplier of the mask item \a item, clamped to 0..5 (kept in DNA as an
 * offset from 1, see #MaterialPaintLayer::mask_contrast). Value-only: the reshaping is nodes
 * and a formula the graph always builds.
 * \return false when \a item is not a mask item of \a ma.
 */
bool BKE_paint_layers_mask_contrast_set(Material &ma, MaterialPaintLayer *item, float contrast);

/**
 * Reshape \a coverage around its half by the actual contrast multiplier \a contrast (what
 * #BKE_paint_layers_mask_contrast_get returns, not the DNA offset): `clamp((cov - 0.5) * contrast +
 * 0.5)`. The one formula the generated graph's nodes and the CPU mask both implement.
 */
float BKE_paint_layers_mask_contrast_apply(float coverage, float contrast);

/* -------------------------------------------------------------------- */
/** \name Python layer types
 * \{ */

/**
 * The reserved prefix of a Python layer type's keys in a row's system properties
 * (`bpy_extras.paint_layers`).
 *
 * The type's metadata and parameters live beside the kind's own parameters in the same group, so
 * they are told apart by name. One constant, read by the RNA parameter filter, the kind-parameter
 * prune and the type code itself, so the prefix is never written twice.
 */
inline constexpr const char *BKE_PAINT_LAYER_TYPE_KEY_PREFIX = "_pl_";

/**
 * The nested group of the row's system properties that holds the Python layer type's keys.
 *
 * Every key with the reserved prefix lives inside it, so the root of the system properties stays
 * the kind's own namespace and a parameter collection never has to tell the two apart by name.
 * Files written before the container existed keep their keys flat; readers fall back to them.
 */
inline constexpr const char *BKE_PAINT_LAYER_TYPE_GROUP = "_pl";

/** The key under which a Python layer type stores the icon name the C++ Outliner reads. */
inline constexpr const char *BKE_PAINT_LAYER_TYPE_ICON_KEY = "_pl_icon";

/**
 * The string value of the IDProperty \a key in \a row's system properties, or null when the group
 * is missing, \a key is absent, or it does not hold a string.
 *
 * The one reader of the Python layer type's own keys, so the format knowledge (group layout, key
 * name, string type) stays in BKE rather than in each UI or RNA caller.
 */
const char *BKE_paint_layers_system_prop_string_get(const MaterialPaintLayer &row, const char *key);

/** \} */

/**
 * The value of the kind parameter of \a item named \a name (a Float or an Enum, read as a float),
 * or its schema default while unset. Null-named or unknown \a name reads as zero.
 */
float BKE_paint_layers_kind_param_get(const MaterialPaintLayer &item, const char *name);

/**
 * Store \a value into the kind parameter of \a item named \a name, clamped by its schema bounds.
 * Value-only: the parameter rides the effect hash, so the caches re-key from it, and a
 * CPU-computed kind's graph reads its bake rather than the value.
 * \return false when \a item has no kind parameter of that name or the write was refused.
 */
bool BKE_paint_layers_kind_param_set(Material &ma,
                                     MaterialPaintLayer &item,
                                     const char *name,
                                     float value);

/**
 * Whether the map of the map-coverage operator \a item may be written: the UV Island capture does,
 * a Color ID item's map is an external ID Map and is reference only. False for any other item.
 */
bool BKE_paint_layers_map_coverage_paintable(const MaterialPaintLayer &item);

/**
 * The Color ID item of \a ma whose list holds \a color, or null when it is in none (a stale
 * pointer). The colours carry no back pointer, so RNA finds the owner by address.
 */
MaterialPaintLayer *BKE_paint_layers_id_color_owner(Material &ma,
                                                    const MaterialPaintLayerIdColor &color);

/** \} */

/**
 * The mask correction the active marker names, or null when it names a row, a content correction or
 * nothing. A stroke in Mask mode paints it instead of the row's base mask.
 */
MaterialPaintLayer *BKE_paint_layers_active_mask_item_get(Material &ma);

/**
 * The content correction the active marker names, or null when it names a row, a mask item or
 * nothing. #BKE_paint_layers_active_layer_get answers a correction as itself; this asks for one
 * alone, the way #BKE_paint_layers_active_mask_item_get asks for the mask item.
 */
MaterialPaintLayer *BKE_paint_layers_active_effect_get(Material &ma);

/**
 * Add a content correction to \a owner: a #MA_PAINT_LAYER_ROLE_EFFECT row linked on top of \a owner's
 * #MaterialPaintLayer::effects.
 *
 * A Paint correction (the Image source) takes the material's channel records, transparent and with
 * no map yet -- the first stroke creates one -- so it lays down nothing until painted. A Fill
 * correction (the Constant source) is one flat colour: a Base Color record, opaque black until
 * #BKE_paint_layers_set_fill_color gives it a colour, which it lays at its own opacity over the
 * row's colour. Another channel is switched on with #BKE_paint_layers_channel_add and starts at that
 * colour; a channel that holds a map reads the map instead, like a Paint correction's, and a Fill
 * lays nothing in Normal while it has none, where a flat value is not a normal.
 *
 * \param name: the correction's name, or null for "Correction Paint" / "Correction Fill".
 * A Gradient correction (the Generator source) has no map and one channel record: its ramp
 * supplies the colour in a colour channel and its line the mix in a scalar one. A Node Group
 * correction (the Node Group source) owns no records either: it lays its definition's shader-bake
 * map over the row's colour, and its tree is assigned with #BKE_paint_layers_kind_tree_set.
 *
 * \param source: #MA_PAINT_LAYER_SOURCE_IMAGE, #MA_PAINT_LAYER_SOURCE_CONSTANT,
 *                #MA_PAINT_LAYER_SOURCE_GENERATOR or #MA_PAINT_LAYER_SOURCE_NODE_GROUP.
 * \return the new correction, or null when \a owner is not a row of \a ma's stack or \a source is
 * none of the four. A folder takes one: it corrects the isolated result of what the folder holds,
 * before the folder's own blend, and a folder that has one is no longer a Pass Through folder.
 */
MaterialPaintLayer *BKE_paint_layers_correction_add(Material &ma,
                                                    MaterialPaintLayer *owner,
                                                    const char *name,
                                                    eMaterialPaintLayerSource source);

/** As above for a Paint correction (the Image source). */
MaterialPaintLayer *BKE_paint_layers_correction_add(Material &ma,
                                                    MaterialPaintLayer *owner,
                                                    const char *name);

/**
 * Add a content correction to \a owner that lays what the material \a source shows: in each
 * channel the source supplies, its plain value, its plain texture, or its graph, over the row's
 * colour, at the correction's opacity and blend. It owns no channel records, so a stroke has
 * nothing to write into; the Material row's rules decide, channel by channel, what is laid
 * (see #BKE_paint_layers_material_row_due and the Material source of a row).
 *
 * A source whose transparency is a map lays nothing yet: the correction has no coverage of its own
 * to carry one.
 *
 * \return the new correction, or null when \a owner is not a row of \a ma's stack, \a source is
 * null, or it is \a ma or already reads it (a cycle).
 */
MaterialPaintLayer *BKE_paint_layers_correction_add_material(Material &ma,
                                                             MaterialPaintLayer *owner,
                                                             const char *name,
                                                             Material *source);

/**
 * Name of the string ID property on a Curve Patch brush snapshot that holds the name of the brush
 * it was duplicated from: the snapshot's own name is private (`.CP <source>`), so this is what
 * identifies the brush to the user.
 */
#define BKE_PAINT_LAYERS_CP_BRUSH_SOURCE_NAME_PROP "cp_source_brush_name"

/** The hidden name prefix that marks a brush as a Curve Patch effect's private snapshot. */
inline constexpr const char *BKE_PAINT_LAYERS_CP_BRUSH_PREFIX = ".CP ";

/**
 * Whether the local brush name (without the ID-code prefix) marks a Curve Patch snapshot. The one
 * implementation by name, so the brush check and the preset exclusion key on the same prefix.
 */
inline bool BKE_paint_layers_is_curve_patch_snapshot_name(const char *local_name)
{
  return local_name != nullptr && STRPREFIX(local_name, BKE_PAINT_LAYERS_CP_BRUSH_PREFIX);
}

/** Whether \a brush is a Curve Patch effect's private snapshot (never a source for another). */
bool BKE_paint_layers_is_curve_patch_snapshot(const Brush &brush);

/**
 * Whether \a brush can technically stamp a Curve Patch: its type can and it is not itself a
 * snapshot. The technical half of the assign rule
 * #BKE_paint_layers_curve_patch_brush_is_assignable enforces; what the user may pick or have taken
 * for them is only the assignable brush.
 */
bool BKE_paint_layers_curve_patch_brush_can_stamp(const Brush &brush);

/**
 * The one user-facing message for why a brush cannot be assigned to a Curve Patch effect: every
 * refusing path (the RNA setters, the drop target, the assign operator) reports this same text, so
 * the rule reads the same wherever it bites. Already wrapped for translation.
 */
const char *BKE_paint_layers_curve_patch_brush_refusal_message();

/**
 * Whether \a brush may be given to a Curve Patch effect by the UI, an Add or the stroke gate: a
 * source that can stamp a patch and is a Paint Brush (#SCULPT_BRUSH_TYPE_PAINT). The effect is a
 * Paint Brush effect; a geometry brush (Draw, Clay, ...) can stamp a patch but is neither offered
 * nor taken silently. The single rule behind the RNA poll, the drop target, the assign operator,
 * the Add and the stroke gate -- and the one #BKE_paint_layers_curve_patch_brush_set enforces.
 */
bool BKE_paint_layers_curve_patch_brush_is_assignable(const Brush &brush);

/**
 * The name of the brush \a brush (a snapshot) was duplicated from; empty when unknown (a fresh
 * snapshot, or one made before the name was recorded). Never null.
 */
const char *BKE_paint_layers_curve_patch_snapshot_source_name(const Brush &brush);

/**
 * The name of the brush \a payload's snapshot was duplicated from; empty when unknown (a fresh
 * snapshot, or one made before the name was recorded). Never null.
 */
const char *BKE_paint_layers_curve_patch_brush_source_name(
    const MaterialPaintLayerCurvePatch &payload);

/** The Curve Patch row (a content effect or a mask item of some layer of \a ma) that owns
 * \a payload, or null. */
MaterialPaintLayer *BKE_paint_layers_curve_patch_row_find(
    Material &ma, const MaterialPaintLayerCurvePatch &payload);

/**
 * Create the owned payload of a Curve Patch row or effect: an empty PaintVector. No brush snapshot
 * is made here: a Curve Patch is a Paint Brush effect, and no brush is handed out at the Add --
 * a Paint Brush is assigned afterwards, through #BKE_paint_layers_curve_patch_brush_set.
 *
 * \return the payload, or null when the database cannot create the container (freed again). The
 * caller links it into its row and seeds the first curve.
 */
MaterialPaintLayerCurvePatch *BKE_paint_layers_curve_patch_payload_create(Main &bmain);

/**
 * Replace \a row's private brush snapshot with a fresh duplicate of \a source. The old snapshot
 * loses the row's user and is freed when that was its last one; the row and its curves stay as
 * they are (the frozen per-curve parameters belong to the curves, not to the brush). The bake is
 * invalidated because the brush is part of its input.
 *
 * \return false when \a row is not a Curve Patch row, \a source is not an assignable brush (see
 * #BKE_paint_layers_curve_patch_brush_is_assignable), or the duplicate could not be made.
 */
bool BKE_paint_layers_curve_patch_brush_set(Material &ma,
                                            Main &bmain,
                                            MaterialPaintLayer &row,
                                            const Brush &source);

/**
 * Add a Curve Patch content effect to \a owner: its channels are laid by the 3D control curves of
 * the effect's own PaintVector, stamped through the effect's private brush snapshot, over the
 * row's colour, below the row's own blend. The payload is created with the effect, brush-less: a
 * brush whose type cannot stamp a patch (a Mask Smooth brush, another row's snapshot) is not a
 * source, so one is assigned explicitly through #BKE_paint_layers_curve_patch_brush_set. The
 * editor-facing Add policy (#BKE_paint_layers_add_with_policy) does that itself for a usable brush
 * it is handed (see #PaintLayerAddParams::curve_patch_brush). The seeded control curve is the
 * caller's business, through the editors wrapper (#ED_paint_layers_curve_patch_row_seed_curve).
 *
 * \param bmain: the database the payload's container is created in.
 * \return the new effect, or null when \a owner is not a row of \a ma's stack or \a bmain is
 * null. A folder takes one, like any correction.
 */
MaterialPaintLayer *BKE_paint_layers_curve_patch_effect_add(Material &ma,
                                                            MaterialPaintLayer *owner,
                                                            const char *name,
                                                            Main &bmain);

/* -------------------------------------------------------------------- */
/** \name Cropped row canvas (Curve Patch effects)
 *
 * A Curve Patch effect may store its channel maps cropped to the UV rectangle it actually covers,
 * keeping the resolution 1:1. The rectangle and the flag saying it is valid live in the payload
 * (#MaterialPaintLayerCurvePatch::content_rect); every reader asks the helper below, which validates
 * the rectangle against the maps actually stored, so a stale flag (an expanded map, an undo that
 * restored a full buffer) is read as "full-size map", never silently stretched.
 *
 * Crop applies only to a row of #MA_PAINT_LAYER_SOURCE_CURVE_PATCH with a payload, and only while
 * #BKE_paint_layers_mapping_remaps reports false.
 * \{ */

/**
 * Record \a rect (min_u, min_v, max_u, max_v in the raw content UV of the base tile) as the stored
 * content rectangle of \a row, and mark the row cropped. This is the stage-A view of a SINGLE
 * layout: the same call also records region 0, `[0,1]²` as its storage rect, the atlas size and the
 * logical side, so #BKE_paint_layers_content_regions_get reads the same layout and never a stale
 * side. The logical map side is taken from \a ma's current map size (4096 when it names none).
 * Refused (the payload is left as it was) when \a row is not a Curve Patch row with a payload,
 * \a rect has no positive area or is not inside the unit square (the rule the region reader
 * applies, so an A write can never store a SINGLE no reader accepts), or the row's mapping remaps
 * the content.
 */
void BKE_paint_layers_content_rect_set(Material &ma,
                                       MaterialPaintLayer &row,
                                       const float rect[4]);

/**
 * Read the stored content rectangle of \a row into \a r_rect and return true only when the flag is
 * set and the rectangle matches the maps actually stored: every channel record that carries a map
 * (enabled or disabled -- a disabled record keeps its map) has the size
 * `round(rect_size * logical_side)` (within one texel of the others and of the rectangle), where the
 * logical side is the side recorded with the crop (#MaterialPaintLayerCurvePatch::content_map_size,
 * or the material's current size only for a payload that has none), the row's mapping does not
 * remap, and at least one such map exists. A material size change therefore does not invalidate a
 * crop whose maps were not resized. False means every caller must read the maps as full-size; a map
 * whose buffer cannot be read also yields false (nothing about the crop can be validated then),
 * while #BKE_paint_layers_content_rect_sync keeps such a crop.
 */
bool BKE_paint_layers_content_rect_get(const Material &ma,
                                       const MaterialPaintLayer &row,
                                       float r_rect[4]);

/**
 * The stored content rectangle of \a row without validating it against the stored maps: the same
 * payload, flag, positive-area test and mapping-remap guard as #BKE_paint_layers_content_rect_get,
 * but no image buffer is acquired. The caller must know it is a description-only path (for example
 * the Image Editor's per-draw composite description) where the validation cost would be paid every
 * redraw; every real sampling/composite path must use the checked
 * #BKE_paint_layers_content_rect_get, or a stale payload would crop the CPU side while the generated
 * graph still reads the full map. The rectangle is kept honest by
 * #BKE_paint_layers_content_rect_sync, which runs on the load/undo/edit validation events and clears
 * a payload that no longer describes its maps.
 */
bool BKE_paint_layers_content_rect_get_unchecked(const Material &ma,
                                                 const MaterialPaintLayer &row,
                                                 float r_rect[4]);

/**
 * Drop the stored rectangle and the cropped flag of \a row: its maps are full-size again. Every
 * field of the one layout is returned to FULL -- the layout number, the region count and arrays,
 * the atlas size and the logical side too -- so an A clear cannot leave a payload still claiming a
 * SINGLE or ATLAS layout.
 */
void BKE_paint_layers_content_rect_clear(Material &ma, MaterialPaintLayer &row);

/**
 * Re-validate every stored content rectangle of \a ma against the row's stored maps and clear the
 * stored rectangle of a row whose maps no longer match it. This is the self-heal after a load or an
 * undo: the file then no longer claims a crop whose maps were replaced. No map is ever written,
 * resized or replaced. Reading a map's size goes through the image buffer (a file-backed map may be
 * loaded), so it is done only for a row whose payload claims a crop; a row without
 * #MA_CURVE_PATCH_CONTENT_CROPPED is never touched.
 * A map whose buffer cannot be read is *not* treated as a size mismatch: the stored rectangle is
 * kept and a later sync decides, so a temporary I/O failure cannot make the loss permanent.
 * Only a material that actually lost a crop is tagged for a rebuild.
 *
 * A row is kept when it is a Curve Patch row whose rectangle, measured against
 * #MaterialPaintLayerCurvePatch::content_map_size, still matches every stored map. The material's
 * current #Material::paint_layers_image_size is deliberately not consulted: a size change does not
 * resize existing maps, so the stored crop remains valid for them until they are actually replaced.
 * A remapping row keeps its stored crop (its maps still match; the crop simply does not apply while
 * the mapping exists). Call on the main thread; it walks the stack and may tag \a ma.
 *
 * \a content_regions_prevalidated says #BKE_paint_layers_content_regions_sync has just run on \a ma
 * (the order #BKE_paint_layers_regenerate_tagged uses). That sync judges every SINGLE/ATLAS layout
 * against the stored maps and clears a stale one to FULL, so those layouts need no second
 * validation -- and paying it would acquire every channel map again for each cropped row. Only the
 * FULL layout (a stage-A file whose CROPPED bit predates the layout field) is still checked here.
 */
void BKE_paint_layers_content_rect_sync(Material &ma,
                                        bool content_regions_prevalidated = false);

/**
 * The pixel size of the map stored in \a row's first channel record that carries one (whatever its
 * enabled state -- this is the same set #BKE_paint_layers_content_rect_get validates), or `{0, 0}`
 * when the row has no maps at all or none of them has a readable buffer. This is the actual
 * (possibly cropped) map size, so consumers that resample the row's maps use it, not the logical
 * side of the material.
 */
int2 BKE_paint_layers_content_pixel_size(const Material &ma, const MaterialPaintLayer &row);

/**
 * The bytes the stored maps of \a row occupy in memory, summed over the unique images of its
 * channel records (enabled or not), and their number and (first readable) pixel size. This is the
 * value the cropped-row optimization moves, so diagnostics and tests read it instead of guessing
 * from the logical side. A map whose buffer cannot be read contributes nothing.
 */
int64_t BKE_paint_layers_content_maps_memory(const Material &ma,
                                             const MaterialPaintLayer &row,
                                             int *r_maps_num,
                                             int2 *r_side);

/**
 * One rectangle copy of a content repack: take \a size pixels at \a src_pos of the old buffer and
 * put them at \a dst_pos of the new one. Positions may be negative and are clipped against both
 * buffers, so a copy that hangs over an edge contributes only the part inside.
 */
struct PaintLayerContentCopy {
  int2 src_pos;
  int2 dst_pos;
  int2 size;
};

/**
 * Whether \a image stores its content in one buffer that a crop can resize: a non-tiled image, or a
 * tiled image with exactly one tile whose number is the base tile 1001. Production Curve Patch maps
 * are tiled even when they hold only tile 1001, so the crop and the buffer swap accept that shape;
 * a multi-tile map, or a tiled map whose only tile is not 1001, is refused.
 */
bool BKE_paint_layers_content_image_is_single_tile(const Image &image);

/**
 * Give \a image a buffer of \a new_size, copy the \a copy_size rectangle at \a src_pos of the old
 * buffer to \a dst_pos of the new one, and fill everything outside that rectangle with \a fill.
 * The byte / float nature of the buffer is kept (a map that carries both keeps both), and every
 * paint-layer map stays four-channel.
 *
 * The copy rectangle is clipped to both the source and the destination buffer, so a position that
 * hangs over an edge copies only the part inside. The rest of the new buffer is \a fill; a caller
 * expanding a cropped row passes transparent black.
 *
 * A single-buffer image is swapped through #BKE_image_replace_imbuf, so a generated image's stored
 * size and float flag follow it and a full partial update is marked. A tiled image with only tile
 * 1001 has that tile's buffer resized in place, with the tile's generation size and the image's
 * dirty flag updated to match. The Image datablock itself is never replaced.
 *
 * \return false when \a new_size or \a copy_size is invalid (a side of zero or less, or a negative
 * copy size), when \a image has no buffer, or when the image is not single-buffer or a tiled
 * single-tile map. \a image is then left as it was.
 */
bool BKE_paint_layers_content_image_resize(Image &image,
                                           int2 new_size,
                                           int2 src_pos,
                                           int2 dst_pos,
                                           int2 copy_size,
                                           const float4 &fill);

/**
 * The multi-copy form of #BKE_paint_layers_content_image_resize: give \a image a buffer of
 * \a new_size, fill it with \a fill, then apply every entry of \a copies to the new buffer. Each
 * copy is clipped against both the old and the new buffer, so negative or overhanging positions
 * copy only what lies inside. This is how a full logical map is packed into an atlas (one copy per
 * island) or an atlas is expanded back (one copy per island into its logical place).
 *
 * Buffer kind, byte / float nature, tiled single-tile handling and the partial update are exactly
 * those of #BKE_paint_layers_content_image_resize. \return false when \a new_size is not positive,
 * any copy has a negative size, the image has no buffer, or the image is not single-buffer or a
 * tiled single-tile map. A single-buffer image is left as it was on failure.
 */
bool BKE_paint_layers_content_image_repack(Image &image,
                                           int2 new_size,
                                           Span<PaintLayerContentCopy> copies,
                                           const float4 &fill);

/**
 * Apply #BKE_paint_layers_content_image_resize to every map of \a row: every channel record that
 * carries an image, whether its channel is enabled or disabled (a disabled record keeps its map
 * and may be switched back on). A map shared by two records is resized once.
 *
 * Every target is validated before any of them is touched, so a row with a missing buffer or a
 * map of an unsupported kind is left as it was instead of being half resized. A row with no maps
 * at all has nothing to do and reports true.
 *
 * The material is not tagged here: resizing storage preserves the row's look, and the caller that
 * records or clears the content rectangle tags the description itself.
 *
 * \return false when the arguments are invalid, or when any target map cannot be resized.
 */
bool BKE_paint_layers_content_maps_resize(Material &ma,
                                          MaterialPaintLayer &row,
                                          int2 new_size,
                                          int2 src_pos,
                                          int2 dst_pos,
                                          int2 copy_size,
                                          const float4 &fill);

/**
 * The multi-copy form of #BKE_paint_layers_content_maps_resize: apply
 * #BKE_paint_layers_content_image_repack to every unique map of \a row (enabled or disabled
 * channels alike), so all channels keep one storage rule. Every target is validated before any of
 * them is touched; a row with no maps reports true. The material is not tagged.
 *
 * \return false when the arguments are invalid or any target map cannot be repacked.
 */
bool BKE_paint_layers_content_maps_repack(Material &ma,
                                          MaterialPaintLayer &row,
                                          int2 new_size,
                                          Span<PaintLayerContentCopy> copies,
                                          const float4 &fill);

/**
 * One independent content region of a Curve Patch row: where it lies in the content UV and where
 * its pixels are stored. For #MA_CURVE_PATCH_CONTENT_LAYOUT_SINGLE the two are the same rectangle
 * (the map is the region); for #MA_CURVE_PATCH_CONTENT_LAYOUT_ATLAS \a storage_rect points into
 * the shared atlas.
 */
struct PaintLayerContentRegion {
  float logical_rect[4];
  float storage_rect[4];
};

/**
 * The content layout of a Curve Patch row, as read from its payload:
 * - \a layout is #eMaterialPaintLayerContentLayout;
 * - \a region_num entries of \a regions are valid;
 * - \a atlas_size is the stored map size (the atlas for ATLAS, the region for SINGLE, the full
 *   logical map for FULL);
 * - \a logical_side is the logical canvas side the logical rects are measured against;
 * - \a logical_footprint is the union of the logical rects in pixels at #logical_side, i.e. the
 *   density of the content, which is *not* the size of the stored atlas.
 */
struct PaintLayerContentRegions {
  int layout;
  int region_num;
  int2 atlas_size;
  int logical_side;
  int2 logical_footprint;
  /** #MA_CURVE_PATCH_CONTENT_REGION_MAX entries (the DNA array size is 8). */
  PaintLayerContentRegion regions[8];
};

/**
 * What #BKE_paint_layers_content_regions_build did with the written pixels: how many islands they
 * formed after rounding and merging, and whether the 8-region cap had to merge any. Diagnostics
 * only; the layout itself is in #PaintLayerContentRegions.
 */
struct PaintLayerContentBuildInfo {
  int island_num = 0;
  bool capped = false;
};

/**
 * Read the content layout of \a row into \a r_regions and return true only when the payload
 * describes the maps actually stored. A row that is not a Curve Patch row is false: it has no
 * content layout at all. A payload with no layout of its own reads as FULL, or as SINGLE when the
 * stage-A #MA_CURVE_PATCH_CONTENT_CROPPED flag is set (the rectangle then comes from
 * #MaterialPaintLayerCurvePatch::content_rect).
 *
 * FULL needs no validation beyond the row shape. SINGLE validates exactly like
 * #BKE_paint_layers_content_rect_get: one region, the stage-A rectangle still matches every stored
 * map, and the mapping does not remap. ATLAS requires 2..8 regions with positive area inside
 * [0,1], pairwise non-intersecting logical rects after rounding to pixels at \a logical_side,
 * pairwise non-intersecting storage rects after rounding to atlas pixels, logical and storage
 * pixel sizes within one texel of each other, and every stored map equal to \a atlas_size within
 * one texel. \a logical_side comes from #MaterialPaintLayerCurvePatch::content_logical_side; only
 * a stage-A payload has none and falls back to its recorded `content_map_size`. A remapping row is
 * never cropped. A map whose buffer cannot be read yields false, as in the stage-A reader: nothing
 * can be validated then.
 */
bool BKE_paint_layers_content_regions_get(const Material &ma,
                                          const MaterialPaintLayer &row,
                                          PaintLayerContentRegions &r_regions);

/**
 * The layout of \a row without reading any image buffer: the same payload, shape and geometry
 * validation as #BKE_paint_layers_content_regions_get, but no map is acquired. Use it only where
 * the cost of a buffer read per redraw is not acceptable (a description-only path); every real
 * sampling/composite path must use the checked reader, or a stale payload could crop the CPU side
 * while the generated graph still reads the full map.
 */
bool BKE_paint_layers_content_regions_get_unchecked(const Material &ma,
                                                    const MaterialPaintLayer &row,
                                                    PaintLayerContentRegions &r_regions);

/**
 * Decide which content layout a row that just wrote \a patch_px should store, without touching the
 * payload or any map: the pure geometry of the atlas packer, exposed so the lifecycle does not
 * have to duplicate the packing rules.
 *
 * \a patch_px are the raw written bounds in the pixels of a map of side \a map_side; \a margin is
 * the seam reach the lifecycle wants added (stage A grows its crop by `seam_margin + 2`), so the
 * caller must not pre-expand them. The result is SINGLE when one island (or the stage-A union
 * rectangle) is the better store, ATLAS when the packed atlas is strictly smaller than both the
 * union rectangle and the full map, and FULL when nothing usable was written. A non-positive
 * \a map_side is the only false answer; otherwise \a r_regions always holds a usable layout.
 * \a r_info, when given, receives how many islands the patches formed before the cap merged any.
 */
bool BKE_paint_layers_content_regions_build(int map_side,
                                            Span<rcti> patch_px,
                                            int margin,
                                            PaintLayerContentRegions &r_regions,
                                            PaintLayerContentBuildInfo *r_info = nullptr);

/**
 * Record \a regions as the content layout of \a row. Only the shape is validated (region counts,
 * rectangles with positive area inside [0,1], non-intersecting pixel rects); the stored maps are
 * not read, so the caller records a layout it has just made. FULL clears the layout. SINGLE also
 * writes the stage-A #MaterialPaintLayerCurvePatch::content_rect fields and stores `[0,1]²` as the
 * region's storage rect, so every stage-A reader keeps working. ATLAS writes its arrays, atlas
 * size and #MaterialPaintLayerCurvePatch::content_logical_side, but deliberately leaves the
 * stage-A `CROPPED` flag, rectangle and map size zero: an ATLAS is not a stage-A crop, so an old
 * reader reads the stored atlas as a full map instead of sampling it through a crop mapping, and
 * the stage-A sync has nothing to erase. The logical side is \a regions.logical_side, or the
 * material's current map side when it names none. Refused (the payload is left as it was) when the
 * row is not a Curve Patch row with a payload, the layout is unknown, or the shape is invalid.
 */
void BKE_paint_layers_content_regions_set(Material &ma,
                                          MaterialPaintLayer &row,
                                          const PaintLayerContentRegions &regions);

/** Drop the layout of \a row: the row is FULL again. The stored maps are not touched. */
void BKE_paint_layers_content_regions_clear(Material &ma, MaterialPaintLayer &row);

/**
 * Crop the stored maps of \a row to \a regions and record it: the storage side of
 * #BKE_paint_layers_content_regions_set, which only writes the description.
 *
 * The layout is used as given and never re-decided. FULL does nothing and reports true. SINGLE
 * copies the one region's pixels from its logical place to `(0, 0)` and resizes the maps to
 * \a regions.atlas_size. ATLAS copies every region from its logical pixel rectangle to its storage
 * pixel rectangle (each copy clipped against both buffers) and resizes the maps to
 * \a regions.atlas_size. Everything outside the copies becomes transparent black.
 *
 * The layout and every target map are validated before any map is touched, so an invalid layout or
 * an unreadable map leaves both the maps and the payload as they were. A remapping row is refused.
 * The caller is responsible for the shared-map rule (#BKE_paint_layers_content_maps_shared): this
 * helper does not check it and would overwrite a map another row reads.
 *
 * The copies are expressed in logical pixels, so \a row must currently be FULL: its maps must hold
 * the whole logical canvas at \a regions.logical_side (within one texel, every map matching). A row
 * that already stores a SINGLE or ATLAS layout is refused rather than sampled through the atlas;
 * call #BKE_paint_layers_content_regions_expand first.
 *
 * \return false when \a row has no Curve Patch payload, is not currently FULL, its maps do not
 * match the full logical side, the layout is unknown or invalid, or the maps cannot be repacked.
 */
bool BKE_paint_layers_content_regions_apply(Material &ma,
                                            MaterialPaintLayer &row,
                                            const PaintLayerContentRegions &regions);

/**
 * Undo #BKE_paint_layers_content_regions_apply: expand the stored maps of \a row back to the full
 * logical canvas and clear the layout.
 *
 * FULL does nothing and reports true. Otherwise every region is copied from its storage pixel
 * rectangle to its logical pixel rectangle (each copy clipped against both buffers), the maps are
 * resized to `logical_side x logical_side`, everything else becomes transparent black, and the
 * layout is cleared so the row reads as FULL.
 *
 * Every target map is validated before any is written, but the repack itself installs the maps one
 * by one: a later allocation failure can leave earlier maps expanded while the payload still reads
 * ATLAS. \return false then, and the caller must treat the row as mixed storage (re-read the layout
 * and re-expand, or self-heal) rather than assuming the maps were untouched.
 *
 * \return false when \a row has no Curve Patch payload, its layout cannot be read, or the maps
 * cannot be repacked.
 */
bool BKE_paint_layers_content_regions_expand(Material &ma, MaterialPaintLayer &row);

/**
 * Re-validate every stored content layout of \a ma against the row's stored maps and clear the
 * layout of a row whose maps no longer match it: the self-heal after a load or an undo, run next
 * to #BKE_paint_layers_content_rect_sync so the file stops claiming a layout its maps were
 * replaced under. Only a row that claims something is inspected: a FULL row (no stage-A crop and
 * no layout) is never touched, and the size queries happen only for a row that claims a SINGLE
 * region, a stage-A crop or an ATLAS. A `Valid` layout is kept as it is; an `Unreadable` map (the
 * buffer could not be read) also keeps it, so a temporary I/O failure cannot make the loss
 * permanent, and a layout number this code does not know is left alone for a future reader to
 * judge. No map is written, resized or replaced. The mapping-remap rule is *not* applied: a
 * remapping row keeps its stored layout, which simply does not apply while the mapping exists.
 * Only a material that actually lost a layout is tagged.
 */
void BKE_paint_layers_content_regions_sync(Material &ma);

/**
 * Whether any channel map of \a row (enabled or not) is also a channel map of another row: of
 * \a ma itself, or -- when \a bmain is not null -- of any other layered material in it. Every row
 * is visited, its effects and mask items included, because packing an atlas would overwrite pixels
 * those rows read too; the packer must refuse while this is true (see the design's shared-map rule
 * for the Link Controller). A row with no maps shares nothing. \a bmain null checks \a ma only,
 * for a caller that has no database. Read-only; never tags the material.
 */
bool BKE_paint_layers_content_maps_shared(Main *bmain,
                                          const Material &ma,
                                          const MaterialPaintLayer &row);

/** \} */

/**
 * Add a Curve Patch mask correction to \a layer's mask stack: one Base Color map, stamped by the
 * item's own curves through its private brush snapshot, read by the mask graph as the item's grey.
 * The base mask is the caller's business (the Add policy makes it white first when missing).
 *
 * \param bmain: the database the payload's container is created in.
 * \return the new mask item, or null when \a layer is not a row of \a ma's stack, has no base mask,
 * or \a bmain is null.
 */
MaterialPaintLayer *BKE_paint_layers_curve_patch_mask_add(Material &ma,
                                                          MaterialPaintLayer &layer,
                                                          const char *name,
                                                          Main &bmain);

/**
 * Add a Text Decal content effect to \a owner: its channels are painted with the rasterized styled
 * text of the Text object \a text_object (type #OB_FONT), baked into the effect's maps and re-baked
 * whenever the object's text or formatting changes. The object is referenced, not copied -- its
 * content is the single source of truth -- so rows and materials can share it. The projection frame
 * is created with the effect, in PLANAR space: the text is placed like any decal, through the frame,
 * and the Base Color map exists (at the payload's resolved size) before the first raster.
 *
 * \param bmain: the database the effect's Base Color map is created in.
 * \param text_decal_size: the first raster's side in pixels, clamped to the payload range; zero
 * keeps #MA_PAINT_LAYER_TEXT_SIZE_DEFAULT.
 * \return the new effect, or null when \a owner is not a row of \a ma's stack or \a text_object is
 * not a Text object. A folder takes one, like any correction.
 */
MaterialPaintLayer *BKE_paint_layers_text_decal_effect_add(Material &ma,
                                                           MaterialPaintLayer *owner,
                                                           const char *name,
                                                           Main &bmain,
                                                           Object &text_object,
                                                           int text_decal_size = 0);

/**
 * Add a Text Decal to \a layer's mask stack: an item whose single Base Color map holds the text's
 * coverage as an opaque grey, the mask value, in the Mix blend over the base mask. It is projected
 * through its own PLANAR frame like the effect form. Needs a base mask (the Add policy makes one).
 *
 * \return the new item, or null when \a layer is not a row of \a ma's stack, has no base mask, or
 * \a text_object is not a Text object.
 * \param text_decal_size: the first raster's side in pixels, clamped to the payload range; zero
 * keeps #MA_PAINT_LAYER_TEXT_SIZE_DEFAULT.
 */
MaterialPaintLayer *BKE_paint_layers_text_decal_mask_add(Material &ma,
                                                         MaterialPaintLayer *layer,
                                                         const char *name,
                                                         Main &bmain,
                                                         Object &text_object,
                                                         int text_decal_size = 0);

/**
 * Point \a row's Text Decal at \a new_object instead. The old object loses the row's user, the new
 * one gains it, and the row is tagged edited: the next scene update re-bakes the raster from the
 * new content.
 *
 * \return false when \a row is not a Text Decal row or \a new_object is not a Text object. Null
 * clears the source and is accepted.
 */
bool BKE_paint_layers_text_decal_object_set(Material &ma,
                                            MaterialPaintLayer &row,
                                            Object *new_object);

/**
 * The Curve Patch effect row (of \a text_row's owner) whose control curve the Text Decal
 * \a text_row follows, or null when it follows none: the marker #MaterialPaintLayerText::
 * bend_curve_row is nil, names no row of \a ma, names a row of another owner, or names a row that
 * holds no Curve Patch container. The row is resolved through its marker on every call, so a
 * re-order, a delete or an undo never leaves a dangling pointer behind.
 */
MaterialPaintLayer *BKE_paint_layers_text_decal_bend_row_get(Material &ma,
                                                             const MaterialPaintLayer &text_row);
/** The const twin, for a reader that only looks the curve row up. */
const MaterialPaintLayer *BKE_paint_layers_text_decal_bend_row_get(
    const Material &ma, const MaterialPaintLayer &text_row);

/**
 * The Text Decal row whose bend names the Curve Patch row \a curve_row (by its marker), or null
 * when no Text Decal of \a ma bends along it. The editors ask this to edit the curve with the
 * curve-only tool: such a row is a container, not a paint canvas.
 */
const MaterialPaintLayer *BKE_paint_layers_text_decal_bend_owner_get(
    const Material &ma, const MaterialPaintLayer &curve_row);

/**
 * Put \a text_row's own Space and mapping in step with its bend curve: \a canvas selects the Canvas
 * text read at raw material UV (2D curve), otherwise the Projected text read through its frame (3D
 * curve). The projection payload is kept across Canvas, so a trip back restores the authored frame.
 * Invalidates the raster and tags the material.
 */
void BKE_paint_layers_text_decal_bend_space_sync(Material &ma,
                                                 MaterialPaintLayer &text_row,
                                                 bool canvas);

/**
 * Project a point of the painted object's space into the raster UV of \a text_row's Text Decal,
 * through the frame, aspect fit and 2D mapping the coverage map read uses. Used for the legacy
 * layout where a 2D bend curve of a Projected decal was stored in this raster space; the current
 * 2D Space is the layered material's UV and converts through the mesh instead.
 */
bool BKE_paint_layers_text_decal_bend_uv_from_point(const Material &ma,
                                                    const MaterialPaintLayer &text_row,
                                                    const Object *painted_object,
                                                    const float p[3],
                                                    float r_uv[2]);
/** The inverse of #BKE_paint_layers_text_decal_bend_uv_from_point. */
bool BKE_paint_layers_text_decal_bend_point_from_uv(const Material &ma,
                                                    const MaterialPaintLayer &text_row,
                                                    const Object *painted_object,
                                                    const float uv[2],
                                                    float r_p[3]);

/**
 * Point \a text_row's bend at the Curve Patch row \a new_row (by its marker) instead. The bind is
 * by marker, so the curve row itself is not referenced: a deleted row simply stops resolving. A
 * separate pinned painted object (#BKE_paint_layers_text_decal_bend_painted_object_set) remembers
 * the mesh whose space a 3D curve is written in. The row is tagged edited, and the next scene
 * update re-bakes the raster, bent or straight.
 *
 * \return false when \a text_row is not a Text Decal row of \a ma. A nil \a new_row clears the
 * bind and is accepted.
 */
bool BKE_paint_layers_text_decal_bend_row_set(Material &ma,
                                              MaterialPaintLayer &text_row,
                                              const bUUID &new_row);

/**
 * Pin the mesh object whose space the bend curve of \a text_row is written in. Binding a curve (or
 * editing it) pins the object the operator works on, so a later refresh with no editor context
 * uses that object instead of scanning \a Main for "the first mesh that uses the material".
 *
 * \return false when \a text_row is not a Text Decal row of \a ma, the material is not editable, or
 * \a object is not a mesh. A null \a object clears the pin and releases its user.
 */
bool BKE_paint_layers_text_decal_bend_painted_object_set(Material &ma,
                                                         MaterialPaintLayer &text_row,
                                                         Object *object);

/**
 * Switch the bend of \a text_row on or off without touching its curve or the row that carries it,
 * so the user can compare the bent and the straight raster on the spot. The row is tagged edited,
 * and the next scene update re-bakes the raster.
 *
 * \return false when \a text_row is not a Text Decal row of \a ma or the flag is unchanged.
 */
bool BKE_paint_layers_text_decal_bend_enabled_set(Material &ma,
                                                  MaterialPaintLayer &text_row,
                                                  bool enabled);

/**
 * True when \a row is a Text Decal whose place on the surface is decided by its bend curve: the
 * bend is enabled and its row resolves to a curve stored in object space (an older file). A curve
 * in the raster's own UV only bends the text inside the raster, so the frame still places the
 * decal and this answers false. The editors lock the frame controls while this holds.
 */
bool BKE_paint_layers_text_decal_position_locked(const Material &ma,
                                                 const MaterialPaintLayer &row);

/**
 * Remove the content correction \a effect from its owner, letting go of its maps. The active
 * marker is cleared when it names the correction.
 *
 * \return false when \a effect is null or not a correction of a row of \a ma.
 */
bool BKE_paint_layers_correction_remove(Material &ma, MaterialPaintLayer *effect);

/** The row that holds \a effect in its #MaterialPaintLayer::effects, or null when it is not a
 * correction of a row of \a ma. */
MaterialPaintLayer *BKE_paint_layers_correction_owner(Material &ma, const MaterialPaintLayer &effect);
/** The const twin, for a reader that only looks the owner up. */
const MaterialPaintLayer *BKE_paint_layers_correction_owner(const Material &ma,
                                                            const MaterialPaintLayer &effect);

/**
 * Whether #BKE_paint_layers_correction_paste can attach a copy of the content correction or mask
 * item \a source to \a target: \a target must be a stack row (a folder included), and a mask item
 * that is not a base needs a base on \a target to sit over.
 */
bool BKE_paint_layers_correction_can_paste(const MaterialPaintLayer &source,
                                           const MaterialPaintLayer &target);

/**
 * Attach a deep copy of the content correction or mask item \a source -- which may belong to
 * another material -- to \a target: a content correction goes to the top of its corrections, a
 * mask item to the top of its mask. The copy gets a marker unique within \a ma and copies of the
 * images its records hold (never the shared image), and keeps its settings, its flat colour and its
 * inversion. A base mask lands as the target's base when it has none, and as a plain item over its
 * own otherwise.
 *
 * \return the copy, or null when \a target is not a row of \a ma or
 * #BKE_paint_layers_correction_can_paste refuses.
 */
MaterialPaintLayer *BKE_paint_layers_correction_paste(Main &bmain,
                                                      Material &ma,
                                                      const MaterialPaintLayer &source,
                                                      MaterialPaintLayer *target);

/**
 * Find the row of \a ma whose marker is \a marker, at any depth and never by position, so a row
 * keeps resolving after a reorder.
 *
 * \return the row, or null when no row carries \a marker.
 */
MaterialPaintLayer *BKE_paint_layers_find(Material &ma, const bUUID &marker);
/** The const twin, for a reader that only looks the row up. */
const MaterialPaintLayer *BKE_paint_layers_find(const Material &ma, const bUUID &marker);

/** The list an Anchor Point or reader is added to: a row of the stack, a row's effects or its mask. */
enum class PaintLayerAnchorPointList : int8_t {
  Row = 0,
  Effects = 1,
  MaskStack = 2,
};

/**
 * Add an Anchor Point (\a reader false) or an Anchor Point Reader (\a reader true) to \a owner's
 * effects or mask stack, or as a row of the stack. \a insert_after names the item the new one
 * follows in its list, or null for the end; an item that is not in that list is ignored, so the
 * point is appended. A reader keeps \a source as the point it reads.
 *
 * \return the new row, or null when \a owner is not part of \a ma or the target list cannot hold it.
 */
MaterialPaintLayer *BKE_paint_layers_anchor_point_add(Material &ma,
                                                      MaterialPaintLayer *owner,
                                                      PaintLayerAnchorPointList list,
                                                      MaterialPaintLayer *insert_after,
                                                      bool reader,
                                                      const char *name,
                                                      const bUUID &source);

/**
 * Wire a Normal to Mask over another row's normal: the Anchor Point marker that publishes \a
 * source_row's content (its Normal channel is the map the kernel converts), and the mask item on
 * \a target_row that reads it, named "Normal to Mask", with the kind's schema defaults laid in. The
 * one call the Add operator runs, so a hand-built stack and a wired one cannot disagree about the
 * shape of the wiring.
 *
 * \return the new mask item, or null when either row is not part of \a ma, the target has no mask
 * to hold the item, or the source takes no part in the Normal channel.
 */
MaterialPaintLayer *BKE_paint_layers_normal_to_mask_add(Material &ma,
                                                        MaterialPaintLayer *target_row,
                                                        MaterialPaintLayer *source_row);

/**
 * Whether \a reader can take a whole layer as its source (a Normal to Mask mask item), besides an
 * Anchor Point. Such a reader has two source modes, #BKE_paint_layers_anchor_point_row_mode_get.
 */
bool BKE_paint_layers_anchor_point_takes_row(const MaterialPaintLayer &reader);

/** Whether \a reader is in its Row source mode; false for a reader that takes no row. */
bool BKE_paint_layers_anchor_point_row_mode_get(const MaterialPaintLayer &reader);

/**
 * Switch \a reader between the Anchor and the Row source mode. A change of mode clears the source
 * the reader had, as the two modes do not list the same sources.
 */
void BKE_paint_layers_anchor_point_row_mode_set(Material &ma,
                                                MaterialPaintLayer &reader,
                                                bool row_mode);

/**
 * The layers \a reader may read as a whole ("Row" source), in stack order: the layers built before
 * the row its mask item hangs on that take part in the channel the reader reads. Empty for a
 * reader whose kind takes no row (everything but a Normal to Mask mask item).
 */
void BKE_paint_layers_anchor_point_row_sources(const Material &ma,
                                               const MaterialPaintLayer &reader,
                                               blender::Vector<const MaterialPaintLayer *> &r_rows);

/**
 * Point \a reader at the whole result of \a source_row (the "Row" source of a Normal to Mask): the
 * Anchor Point that ends the row's effects publishes it, so the one already there is reused and a
 * "Row Result" point is added when the row ends with anything else. The mask and opacity of the
 * row are not part of the result: a normal map is read before them.
 *
 * \return false when either row is not part of \a ma, \a source_row is no layer, or the reference
 * is not valid for \a reader (a loop, or a row built after it); a point this call added is then
 * removed again.
 */
bool BKE_paint_layers_anchor_point_source_set_row(Material &ma,
                                                  MaterialPaintLayer *reader,
                                                  MaterialPaintLayer *source_row);

/* -------------------------------------------------------------------- */
/** \name Anchor Point
 *
 * A marker row inside a row's effects or mask stack publishes a slice of that row: its content
 * after the corrections above the marker, or its mask after the mask items above it. An Anchor
 * Point Reader lays that slice. The rules live in `paint_layers_anchor_point.cc`; the generator,
 * the CPU composite, the bake and the GPU all resolve a reference through the same functions here,
 * so they cannot disagree about whether a reader takes part or what it reads.
 * \{ */

/** How many Anchor Points and how many readers a material may use in the live path. */
constexpr int PAINT_LAYER_ANCHOR_POINT_LIMIT = 12;
/** How deep a chain of readers over readers may nest in the live path. */
constexpr int PAINT_LAYER_ANCHOR_POINT_DEPTH_MAX = 3;
/** A chain deeper than this is refused outright, not merely moved to the baked path. */
constexpr int PAINT_LAYER_ANCHOR_POINT_DEPTH_HARD = 6;

/** What a marker publishes, decided by the list it sits in. */
enum class PaintLayerAnchorPointTarget : int8_t {
  None = 0,
  /** The row's content: colour, coverage and content alpha after the corrections above it. */
  Content = 1,
  /** The row's mask: one scalar after the mask items above it, the base mask included. */
  Mask = 2,
};

/** Why a reader does not lay the slice it names. */
enum class PaintLayerAnchorPointIssue : int8_t {
  None = 0,
  /** No row of the material carries the marker, or no source is set. */
  NotFound = 1,
  /** The point is built after the reader. */
  Forward = 2,
  /** A correction of a row reads a mask point of that same row; the row's effects are built first. */
  OrderInRow = 3,
  /** The readers form a loop. */
  Cycle = 4,
  /** The slice contains a row with an active object mask; it cannot be baked. */
  ObjectMaskInSlice = 5,
  /** A mask slice in a UDIM material. */
  UdimUnsupported = 6,
  /** The chain of readers is deeper than #PAINT_LAYER_ANCHOR_POINT_DEPTH_MAX. */
  ChainTooDeep = 7,
  /** The material has more points or readers than the live path is limited to. */
  LimitExceeded = 8,
};

/** A short human-readable reason for \a issue; static storage. */
const char *paint_layer_anchor_point_issue_text(PaintLayerAnchorPointIssue issue);

/** The result of resolving a reader's reference. */
struct PaintLayerAnchorPointRef {
  /** The marker that publishes the slice, or null when the reader names none or it is gone. */
  const MaterialPaintLayer *point = nullptr;
  /** The row the marker sits in, or null. */
  const MaterialPaintLayer *source_row = nullptr;
  /** Content or mask, from the list the marker sits in. */
  PaintLayerAnchorPointTarget target = PaintLayerAnchorPointTarget::None;
  /** Why there is no slice, or #PaintLayerAnchorPointIssue::None. */
  PaintLayerAnchorPointIssue issue = PaintLayerAnchorPointIssue::NotFound;
  /** The point's position in the generator's build order, or -1. */
  int rank = -1;
};

/**
 * Resolve the reference of \a reader: the marker it names, the row and list the marker sits in,
 * and whether the reference is allowed. The one place the order rules are written.
 */
PaintLayerAnchorPointRef paint_layer_anchor_point_resolve(const Material &ma,
                                                          const MaterialPaintLayer &reader);

/**
 * The position of \a marker in the order the generator builds the stack: bottom-up, a folder's
 * children before the folder, a Pass Through folder expanded in place, and within a row its
 * effects before its mask stack. -1 when no row carries the marker.
 */
int paint_layer_anchor_point_rank(const Material &ma, const bUUID &marker);

/**
 * Whether \a reader takes part in \a channel through the slice it names: the reference resolves
 * and the slice supplies the channel. A mask slice read as content is a grey in any colour channel
 * but Normal, which has no grey.
 */
bool paint_layer_row_reads_anchor_point(const Material &ma,
                                        const MaterialPaintLayer &reader,
                                        int channel);

/** The readers of the material that name the point \a point, in any role and at any depth. */
blender::Vector<const MaterialPaintLayer *> paint_layer_anchor_point_readers(
    const Material &ma, const bUUID &point);

/** Whether the row of \a marker is an Anchor Point with at least one reader. */
bool paint_layer_anchor_point_is_read(const Material &ma, const bUUID &marker);

/**
 * Whether the row \a layer is a point that keeps its row live: the bake must not substitute the
 * row (or any folder above it) while a point inside it is read, or the point would disappear.
 */
bool paint_layer_anchor_point_blocks_bake(const Material &ma, const MaterialPaintLayer &layer);

/** The number of points and the number of readers \a ma currently has. */
void paint_layer_anchor_point_counts(const Material &ma, int &r_points, int &r_readers);

/**
 * The channel a mask reader takes its coverage from: a content slice's first participating
 * channel, or Base Color for a mask slice.
 */
int paint_layer_anchor_point_mask_read_channel(const Material &ma,
                                               const MaterialPaintLayer &reader);

/** Whether the slice of \a reader would contain a row with an active object mask. */
bool paint_layer_anchor_point_slice_has_object_mask(const Material &ma,
                                                    const MaterialPaintLayer &reader);

/** Whether \a reader reads a mask slice whose source maps are tiled (UDIM). */
bool paint_layer_anchor_point_slice_is_udim(const Material &ma,
                                            const MaterialPaintLayer &reader);

/** How many readers deep the chain of \a reader is: 1 for a reader without nested readers. */
int paint_layer_anchor_point_chain_depth(const Material &ma, const MaterialPaintLayer &reader);

/**
 * Whether \a reader may be pointed at \a marker: the marker is a point of this material that is
 * built before the reader, readable from the reader's list, and creates no loop or chain deeper
 * than #PAINT_LAYER_ANCHOR_POINT_DEPTH_MAX. The choices the UI offers.
 */
bool paint_layer_anchor_point_source_valid(const Material &ma,
                                           const MaterialPaintLayer &reader,
                                           const bUUID &marker);

/** Whether \a row is the inert Anchor Point marker (its kind, not a marker field). */
bool BKE_paint_layers_is_anchor_point(const MaterialPaintLayer &row);

/** Whether \a row reads the slice an Anchor Point publishes. */
bool BKE_paint_layers_reads_anchor_point(const MaterialPaintLayer &row);

/** Set the marker \a reader reads; nil clears it. Refused for a row that is not a reader. */
bool BKE_paint_layers_anchor_point_source_set(Material &ma,
                                              MaterialPaintLayer *reader,
                                              const bUUID &marker);

/** The marker \a reader reads, nil for every row that is not a reader. */
bUUID BKE_paint_layers_anchor_point_source_get(const MaterialPaintLayer &reader);

/**
 * Whether \a layer may carry an object mask: only a row of the stack (never a content correction
 * or a mask item), since the slice's object-mask bounds are read from rows alone.
 */
bool BKE_paint_layers_object_mask_role_allowed(const MaterialPaintLayer &layer);

/**
 * Set \a layer's object-mask type. Rejected (and any sticky flag cleared) for EFFECT and
 * MASK_ITEM roles; only a stack row may carry an object mask.
 * \return false when the role forbids it or the value is unchanged.
 */
bool BKE_paint_layers_object_mask_type_set(Material &ma,
                                           MaterialPaintLayer &layer,
                                           int8_t type);

/** \} */

/** Set the active marker of \a ma; nil clears it. */
void BKE_paint_layers_active_set(Material &ma, const bUUID &marker);

/** The active marker of \a ma, nil when nothing is active. */
bUUID BKE_paint_layers_active_get(const Material &ma);

/**
 * The active row of \a ma (`Material::active_layer_marker`), or null when the marker is nil or
 * names no row. A content correction is answered as itself; a mask correction as the row it hangs
 * on, whose mask is what the mode paints (the correction is #BKE_paint_layers_active_mask_item_get).
 */
MaterialPaintLayer *BKE_paint_layers_active_layer_get(Material &ma);

/**
 * The active Curve Patch row of \a ma: the active mask item when it is one
 * (#MA_PAINT_LAYER_SOURCE_CURVE_PATCH), else the active row when that is a Curve Patch effect, else
 * null. The mask item must be asked for explicitly: #BKE_paint_layers_active_layer_get answers the
 * row the item hangs on, which is never a Curve Patch.
 */
MaterialPaintLayer *BKE_paint_layers_active_curve_patch_row_get(Material &ma);

/**
 * Move \a layer relative to \a anchor in \a ma's stack.
 *
 * Same placement rules as #BKE_paint_layers_add: a null anchor appends the row on top of the stack,
 * Above and Below are siblings of the anchor, Into appends inside the anchor, which has to be a
 * folder. Markers are untouched, so the active marker keeps resolving.
 *
 * \return false when \a layer or \a anchor is not part of \a ma, when \a anchor is \a layer itself
 * or nested under it (a row never moves into its own subtree), or when Into names a plain row.
 */
bool BKE_paint_layers_move(Material &ma,
                           MaterialPaintLayer *layer,
                           MaterialPaintLayer *anchor,
                           PaintLayerPlace place);

/**
 * Move \a layer to \a index among its siblings, bottom to top: its position in the list that holds
 * it, never its parent. The index is clamped to that list.
 *
 * \return false when \a layer is null or not part of \a ma.
 */
bool BKE_paint_layers_reorder(Material &ma, MaterialPaintLayer *layer, int index);

/**
 * Set the constant \a value of \a layer's \a channel, used while the channel carries no map.
 *
 * \return false when \a layer carries no \a channel record or is not part of \a ma.
 */
bool BKE_paint_layers_channel_set_value(Material &ma,
                                        MaterialPaintLayer *layer,
                                        eMaterialPaintChannel channel,
                                        const float value[4]);

/**
 * Point \a layer's \a channel at \a image, or detach it with a null one. User counts are
 * maintained here: the channel is one of the users that keeps the image alive.
 *
 * \return false when \a layer carries no \a channel record or is not part of \a ma.
 */
bool BKE_paint_layers_channel_set_image(Material &ma,
                                        MaterialPaintLayer *layer,
                                        eMaterialPaintChannel channel,
                                        Image *image);

/**
 * Point \a layer's own image slot (#MaterialPaintLayer::effect_image) at \a image, or detach it
 * with a null one. Only a kind whose registry entry reads a slot (a Channel Split) holds one, so
 * the assignment is refused for every other row. User counts are maintained here: the row is one
 * of the users that keeps the image alive, and a map dropped on the slot is read as data by the
 * kernel without changing the image's own colorspace.
 *
 * \return false when \a layer is not part of \a ma or its kind reads no slot.
 */
bool BKE_paint_layers_effect_image_set(Material &ma, MaterialPaintLayer *layer, Image *image);

/**
 * Point \a layer's definition slot (#MaterialPaintLayer::kind_tree) at \a tree, or detach it with
 * a null one. Only the node-group kinds (a NODE_GROUP source, a NODE_GROUP filter or a NODE_GROUP
 * generator) hold one -- a chain reads its definition material, not a tree -- so the assignment is
 * refused for every other row, and only a shader tree is
 * taken: a geometry or a compositor tree answers nothing the stack could lay. The tree is shared
 * by every instance of the definition -- the row is one of the users that keeps it alive -- and
 * the dynamic kind descriptors built from the old tree are forgotten with it.
 *
 * \return false when \a layer is not part of \a ma or its kind reads no definition.
 */
bool BKE_paint_layers_kind_tree_set(Material &ma, MaterialPaintLayer *layer, bNodeTree *tree);

/** What a specular map carries: what the specular converter reads out of it. */
enum class PaintSpecularMapKind : int8_t {
  /** A grayscale level (0..1): the scalar the Specular IOR Level input is, flattened to grey. */
  Level = 0,
  /**
   * Specular-glossiness packing: the RGB is the specular colour (the F0), the alpha is glossiness.
   * The alpha of the map is where Substance and friends put it, so the converter can make the
   * roughness map out of it as well.
   */
  ColorGlossiness = 1,
  /** A specular colour without glossiness: the RGB is the specular colour (the F0). */
  Color = 2,
  /**
   * No bake: the map keeps its spec-gloss packing, and the stack reads it where it lies -- the
   * Specular record as the F0 colour (#MA_PAINT_LAYER_MAP_ENCODING_F0_GLOSSINESS_ALPHA), the
   * Roughness record as `1 - alpha` of the same image
   * (#MA_PAINT_LAYER_MAP_ENCODING_GLOSSINESS_ALPHA), which then has two users and no new image is
   * made. Nothing is baked: turning the records' encodings back to the channel's own undoes it.
   */
  SpecGlossSet = 3,
};

/**
 * Convert \a spec_map into the grey maps the stack's scalar channels read, and slot them on
 * \a layer: a specular level map under its Specular record, and -- when \a kind carries
 * glossiness and \a make_roughness is set -- a roughness map (`1 - glossiness`) under its
 * Roughness record.
 *
 * The Specular channel feeds the Principled BSDF's "Specular IOR Level", a multiplier with 0.5 at
 * the dielectric default (F0 = 0.04), so a specular *colour* is not a level: the converter reads
 * `level = luminance(F0) / 0.08`, clamped to 0..1, which keeps dielectric plastic at 0.5 and lets
 * a metal saturate to 1.0. A level map goes over flattened to grey, read as stored data. Both
 * maps are byte, Non-Color, named after \a spec_map, and referenced by the records afterwards.
 *
 * Non-destructive: a Roughness record that already carries a map is not replaced -- the caller
 * removes it first. The #PaintLayerImageMapIssue cases of
 * #BKE_paint_layers_row_image_map_issue refuse here too: only a Fill row (or a Fill correction)
 * takes maps of its own.
 *
 * A channel \a ma's global set leaves out takes part nowhere, the map with it; the set is not
 * touched here, so a caller that wants the roughness map read puts Roughness in the set
 * (#BKE_paint_layers_channel_set_enable).
 *
 * The #PaintSpecularMapKind::SpecGlossSet kind bakes nothing: the map keeps its pixels, the
 * Specular record reads it as the F0 colour and -- when \a make_roughness is set -- the Roughness
 * record reads `1 - alpha` of the same image, which then carries a second user. The map's alpha
 * has to vary (it is the glossiness the roughness reads); a constant one refuses, as it would read
 * the roughness flat.
 *
 * \param r_reason: when not null, receives the refusal reason on a false return, for the caller's
 *                  report; untouched on success.
 * \return false when \a layer is not a Fill of \a ma, the map cannot be read, or a record refuses
 * the assignment; nothing is assigned then and no image is left behind.
 */
bool BKE_paint_layers_specular_map_convert(Main &bmain,
                                           Material &ma,
                                           MaterialPaintLayer &layer,
                                           Image &spec_map,
                                           PaintSpecularMapKind kind,
                                           bool make_roughness,
                                           Image **r_level_map,
                                           Image **r_rough_map,
                                           const char **r_reason = nullptr);

/**
 * The record of \a row's channels array that stands for \a channel, or null when the row carries
 * none. The one lookup every reader of a row outside BKE goes through, so an Outliner verb and a
 * BKE one cannot disagree about which record a channel has.
 */
const MaterialPaintLayerChannel *BKE_paint_layers_row_channel_find(const MaterialPaintLayer &row,
                                                                  eMaterialPaintChannel channel);

/**
 * Add the \a channel record to \a layer: enabled, without a map, with a zero value. The map is
 * created by the first stroke into the channel, not here. An existing record for \a channel is
 * left untouched: channels are keyed by #eMaterialPaintChannel, so there is never a second record
 * for one channel to find.
 *
 * \return the record, or null when \a layer is null or not part of \a ma, or is a folder or a
 * Material row: those take part through what they hold or read, not through records of their own.
 */
MaterialPaintLayerChannel *BKE_paint_layers_channel_add(Material &ma,
                                                        MaterialPaintLayer *layer,
                                                        eMaterialPaintChannel channel);

/**
 * Remove the \a channel record of \a layer. Disabling keeps the map; removing forgets the channel
 * entirely.
 *
 * \return false when \a layer carries no \a channel record or is not part of \a ma.
 */
bool BKE_paint_layers_channel_remove(Material &ma,
                                     MaterialPaintLayer *layer,
                                     eMaterialPaintChannel channel);

/**
 * Set whether \a layer's \a channel takes part in the stack: enabled keeps the map live, disabled
 * keeps the map but switches it off. A missing record is refused -- adding one is an explicit
 * step.
 *
 * \return false when \a layer carries no \a channel record or is not part of \a ma.
 */
bool BKE_paint_layers_channel_set_enabled(Material &ma,
                                          MaterialPaintLayer *layer,
                                          eMaterialPaintChannel channel,
                                          bool enabled);

/**
 * Set whether \a layer's \a channel record is read as `1 - C`. Only a mask item's Base Color
 * record honours it (see #MA_PAINT_LAYER_CHANNEL_INVERT); the flag is kept on any other record
 * without effect. A mask item's graph changes, so that edit regenerates; on a stack row's channel
 * nothing evaluated moves and the edit stays value-only.
 *
 * \return false when \a layer carries no \a channel record or is not part of \a ma.
 */
bool BKE_paint_layers_channel_set_invert(Material &ma,
                                         MaterialPaintLayer *layer,
                                         eMaterialPaintChannel channel,
                                         bool invert);

/**
 * Set whether \a layer's Normal record reads its map as a DirectX tangent-space normal map
 * (#MA_PAINT_LAYER_CHANNEL_NORMAL_DIRECTX) rather than OpenGL. The generator flips the map's green
 * channel with nodes, so the choice is visible in the Shader Editor. Part of the graph's
 * structure, so it regenerates.
 *
 * \return false when \a layer carries no Normal record or is not part of \a ma.
 */
bool BKE_paint_layers_normal_set_directx(Material &ma, MaterialPaintLayer *layer, bool directx);

/**
 * Whether the \a channel record may read its map as \a encoding: the encodings a Roughness or a
 * Specular record takes are the channel's own (0) and the pair the channel supports, everything
 * else -- including a record of any other channel -- is refused. The one place the matrix of
 * #eMaterialPaintLayerMapEncoding is written.
 */
bool BKE_paint_layers_channel_map_encoding_allowed(eMaterialPaintChannel channel,
                                                   eMaterialPaintLayerMapEncoding encoding);

/**
 * Set what the \a channel record's map of \a layer stores, and so how the stack reads it into the
 * channel's value (#eMaterialPaintLayerMapEncoding). Like #BKE_paint_layers_normal_set_directx it
 * creates and removes no record and does not touch the map: the record has to be in \a ma's stack
 * already, and while the record has no map the encoding is inert but kept -- a map dropped later
 * is read with it. Refused for a pair the channel does not support, so a map never lies about its
 * scale. The encoding is read where a stack row's own map enters the stack, so a correction or a
 * painted row -- whose maps the stack reads in the channel's own scale -- refuses it.
 * Part of the graph's structure, so it regenerates, and it moves the composite cache's hash.
 *
 * \return false when \a layer carries no \a channel record, is not a Fill row of \a ma (a
 *         correction or a painted row), or the channel does not take the encoding.
 */
bool BKE_paint_layers_channel_set_map_encoding(Material &ma,
                                               MaterialPaintLayer *layer,
                                               eMaterialPaintChannel channel,
                                               eMaterialPaintLayerMapEncoding encoding);

/** What the record's map stores; an out-of-range value reads as the channel's own encoding. */
eMaterialPaintLayerMapEncoding BKE_paint_layers_channel_map_encoding_get(
    const MaterialPaintLayerChannel &record);

/**
 * Set the per-channel opacity multiplier of \a layer's \a channel, applied over the row's own
 * opacity. Any row may carry one, a folder or a correction included, whether or not it has a
 * record for the channel.
 *
 * Value-only: the generated tree's per (row, channel) opacity input is brought current through
 * #BKE_paint_layers_values_sync, so the edit never rebuilds the topology.
 *
 * \return false when \a layer is not part of \a ma or \a channel is out of range.
 */
bool BKE_paint_layers_channel_opacity_set(Material &ma,
                                          MaterialPaintLayer &layer,
                                          int channel,
                                          float opacity);

/**
 * Set the blend \a layer's \a channel is laid with, or `-1` to inherit the row's own. Any row may
 * carry one, a folder or a correction included, whether or not it has a record for the channel.
 *
 * The Normal channel has its own two choices: `-1` for the combine and
 * #MA_PAINT_LAYER_BLEND_NORMAL_REPLACE for Replace; every other mode is refused there. On the
 * other channels #MA_PAINT_LAYER_BLEND_NORMAL_COMBINE is refused, as it is for the row.
 *
 * A structural edit: the blend is the type of the generated Mix node, so the tree is marked stale.
 *
 * \return false when \a layer is not part of \a ma or \a channel is out of range.
 */
bool BKE_paint_layers_channel_blend_set(Material &ma,
                                        MaterialPaintLayer &layer,
                                        int channel,
                                        int blend);

/** The range #BKE_paint_layers_channel_height_scale_set accepts and the RNA slider offers. */
constexpr float PAINT_HEIGHT_SCALE_MIN = 0.0f;
constexpr float PAINT_HEIGHT_SCALE_MAX = 4.0f;

/**
 * The highest response value a material stores, for Bump Strength and Normal Strength; the setters
 * clamp to it and the RNA range offers the same bound.
 */
constexpr float PAINT_LAYERS_RESPONSE_STRENGTH_MAX = 100.0f;
/** The highest Bump Distance, in Blender metres, a material stores. */
constexpr float PAINT_LAYERS_RESPONSE_DISTANCE_MAX = 1000.0f;

/**
 * The Height record's own scale of \a layer's \a channel: `1 + height_scale_delta`, so the default
 * (and the value files written before the field read) is one. Only the Height channel honours it.
 */
float BKE_paint_layers_channel_height_scale(const MaterialPaintLayer &layer, int channel);

/**
 * Set the Height record's own scale of \a layer's \a channel; only the Height channel accepts one,
 * every other channel refuses it. The scale scales the record's distance from the neutral level,
 * so one is neutral. The scale is clamped to #PAINT_HEIGHT_SCALE_MIN..#PAINT_HEIGHT_SCALE_MAX:
 * a negative scale is not offered, because the inversion is the Subtract mode and the Invert
 * action rather than a negative distance.
 *
 * Value-only: the scale is an input of the generated chain, so the edit never rebuilds the
 * topology.
 *
 * \return false when \a layer is not part of \a ma, \a channel is out of range or is not Height.
 */
bool BKE_paint_layers_channel_height_scale_set(Material &ma,
                                               MaterialPaintLayer &layer,
                                               int channel,
                                               float scale);

/**
 * The Height record's own blend of \a layer's \a channel, a #eMaterialPaintLayerHeightBlend; zero
 * inherits the channel's ordinary blend. Only the Height channel honours it.
 */
int BKE_paint_layers_channel_height_blend(const MaterialPaintLayer &layer, int channel);

/**
 * The Height mode \a layer's \a channel really lays: its own mode when one is set, otherwise what
 * the row's ordinary blend maps to. Inherit reads Mix as Inherit (the ordinary Mix is the same step
 * at scale one, and it keeps the GPU preview), Add and Subtract keep their meaning, and every other
 * blend reads as Mix. The one place the rule lives; every reader of the effective mode calls this.
 */
int BKE_paint_layers_channel_height_blend_effective(const MaterialPaintLayer &layer, int channel);

/**
 * Set the Height record's own blend of \a layer's \a channel, a
 * #eMaterialPaintLayerHeightBlend value (0 to inherit the channel's ordinary blend); only the
 * Height channel accepts one, every other channel refuses it.
 *
 * A structural edit: the height modes are different nodes of the generated chain, so the tree is
 * marked stale.
 *
 * \return false when \a layer is not part of \a ma, \a channel is out of range or is not Height.
 */
bool BKE_paint_layers_channel_height_blend_set(Material &ma,
                                               MaterialPaintLayer &layer,
                                               int channel,
                                               int height_blend);

/**
 * Set whether \a layer lays anything in the Height channel. Skipping keeps the row's Height record
 * (its map or flat value stay, the panel keeps showing them) while the height it carries stops
 * contributing to the stack -- the Ucupaint `write_height = False` -- and leaves the row's other
 * channels alone.
 *
 * A structural edit: the row leaves the Height chain of the generated graph, the way a row that
 * stops participating does.
 *
 * \return false when \a layer is not part of \a ma.
 */
bool BKE_paint_layers_channel_height_write_set(Material &ma,
                                               MaterialPaintLayer &layer,
                                               bool write);

/** Whether \a layer lays anything in the Height channel (its records can outlive the choice). */
bool BKE_paint_layers_channel_height_write(const MaterialPaintLayer &layer);

/**
 * The next time, in `BLI_time_now_seconds()` units, at which a scrubbing blend channel is due to
 * be simplified back to a static Mix node, or -1 when nothing is waiting.
 *
 * The tier state itself lives in BKE; the editor's timer only asks when to wake up.
 */
double BKE_paint_layers_blend_tier_next_deadline();

/**
 * Drop every scrubbing blend record whose deadline has passed, and mark the materials that owned
 * one for a full regeneration, so their groups go back to static Mix nodes. Returns whether
 * anything changed. The editor's timer calls this from the main thread.
 */
bool BKE_paint_layers_blend_tier_demote_due(Main &bmain, double now);

/** Forget all runtime blend-tier records. Used when a file is loaded, undone or closed. */
void BKE_paint_layers_blend_tier_clear();

/**
 * Reconcile a freshly loaded or restored file with the runtime-only tier: forget every record, and
 * mark each layered material whose generated tree says it was saved with the dynamic group for a
 * full regeneration. The marker is the only persisted trace; after this the tree is static again.
 */
void BKE_paint_layers_blend_load_post(Main &bmain);
void BKE_paint_layers_blend_undo_post(Main &bmain);

/** Set the opacity of \a layer. */
bool BKE_paint_layers_set_opacity(Material &ma, MaterialPaintLayer *layer, float opacity);

/** Set whether \a layer takes part in the stack. */
bool BKE_paint_layers_set_enabled(Material &ma, MaterialPaintLayer *layer, bool enabled);

/**
 * Set the display color tag of the folder \a layer; #MA_PAINT_LAYER_COLOR_NONE clears it.
 * Interpreted by the UI only, so nothing evaluated is tagged. A tag on a row that is not a folder
 * is refused: only a group can be colored. Out-of-range values are refused too.
 */
bool BKE_paint_layers_set_color_tag(Material &ma, MaterialPaintLayer *layer, int color_tag);

/* -------------------------------------------------------------------- */
/** \name Row UV mapping (a Fill layer, Fill correction or Fill mask)
 * \{ */

/** Lower bound of the mapping scale magnitude; a zero axis reads back as one. */
constexpr float PAINT_LAYER_MAPPING_SCALE_MIN = 1e-3f;

/**
 * Normalized mapping scale of one axis: zero reads back as one, the magnitude never drops below
 * #PAINT_LAYER_MAPPING_SCALE_MIN. The one helper RNA, value sync and the CPU compositor share, so
 * an old file's zeroes cannot disagree between them.
 */
float BKE_paint_layers_mapping_scale_normalize(float scale);

/**
 * Whether a Fill row reads a user-assigned map in \a channel instead of its constant: a Layer or a
 * correction of a kind that lays a flat value, whose live channel record carries an image. The CPU
 * composite and the mapping predicates all ask this, so they cannot disagree about it.
 */
bool BKE_paint_layers_fill_reads_map(const Material &ma,
                                     const MaterialPaintLayer &row,
                                     int channel);

/**
 * Whether \a layer may carry UV mapping: a Fill that reads a map in at least one channel (Layer,
 * correction) or through a mask correction's own image, or a Material row whose source reads the
 * object's active UVs in its root tree or in a group on the path to its Principled BSDF
 * (#BKE_paint_layers_source_reads_uv). A Material row moves the UV at which its source is read --
 * its live textures, its rendered channel maps and its source-group wrapper. A map written by
 * strokes (Paint) is addressed at the raw UV and never supports it; neither does a filter, which
 * owns no map, nor the base mask, whose map the Mask brush paints.
 *
 * The mapping predicates, and who asks each (each name is a suffix of
 * #BKE_paint_layers_mapping_*):
 *
 * | Predicate | Question | Callers |
 * | --- | --- | --- |
 * | `supported` | Carries a mapping with its content? | The other three |
 * | `available` | May the UI edit one, even before a map? | Panel, gizmo, enable |
 * | `applies` | Is it switched on and supported? | Values, UI |
 * | `remaps` | Does generation need a transform? | Graph, CPU, hashes |
 */
bool BKE_paint_layers_mapping_supported(const Material &ma, const MaterialPaintLayer &layer);

/**
 * Whether \a layer's mapping is applied right now: enabled and supported. The values never move
 * this answer; a slider drag must not rebuild anything.
 */
bool BKE_paint_layers_mapping_applies(const Material &ma, const MaterialPaintLayer &layer);

/**
 * Whether \a layer keeps a UV mapping at all: everything #BKE_paint_layers_mapping_supported
 * accepts, plus a Fill row that has no map yet. A Fill's mapping belongs to the row, not to the
 * map it happens to read: the row is made with its mapping enabled, so the Mapping panel and the
 * Image Editor's mapping gizmo are there before the first texture is slotted, and the values take
 * effect the moment one is. The base mask is no Fill of its own: the Mask brush paints its map at
 * the raw UV, so it never takes a mapping to edit. The graph and the CPU ask
 * #BKE_paint_layers_mapping_remaps, so a row with no map builds nothing.
 */
bool BKE_paint_layers_mapping_available(const Material &ma, const MaterialPaintLayer &layer);

/** Whether \a layer's offset, scale and rotation are the identity transform. */
bool BKE_paint_layers_mapping_is_identity(const MaterialPaintLayer &layer);

/**
 * Whether generation needs to remap \a layer: #BKE_paint_layers_mapping_applies, and the transform
 * either moves the UVs, clips them (#BKE_paint_layers_mapping_wrap_get is not Repeat) or folds an
 * axis (#BKE_paint_layers_mapping_mirror_get). An identity mapping with Repeat and no fold is
 * skipped, so a row whose mapping was switched on before it had a value builds the same graph as an
 * unmapped one. A projected row never remaps: it is addressed by its frame, and only its UV wrap
 * applies. Nor does a transform effect in a mask: its mapping moves the grey the mask has built up,
 * which its own bake already holds, so no read of a map of its own goes through it.
 */
bool BKE_paint_layers_mapping_remaps(const Material &ma, const MaterialPaintLayer &layer);

/**
 * The transform effects of \a row that move its input right now, in the list's order: enabled,
 * of a transform kind and remapping. The one place that rule lives, so the CPU composite, the
 * generated graph and the GPU steps never disagree about which effects are active.
 */
blender::Vector<const MaterialPaintLayer *, 4> BKE_paint_layers_active_transform_effects(
    const Material &ma, const MaterialPaintLayer &row);

/**
 * Whether \a row is a Fill: a Layer or a content correction whose kind lays a flat value, so its
 * content is the constant (or the texture its slots carry), never a map a stroke writes. Its mask
 * is still paintable. This is the narrower answer the stroke gate and the fill paths ask; the
 * fuller "takes no stroke" answer is #BKE_paint_layers_row_is_paintable, which also refuses
 * generated and source-reading rows (those have their own refusals further along a stroke). A mask
 * fill correction (#MA_PAINT_LAYER_ROLE_MASK_ITEM) is not asked here: its refusal lives in the
 * Mask-mode target resolve alone.
 */
bool BKE_paint_layers_row_is_fill(const MaterialPaintLayer &row);

/**
 * Whether strokes may write into \a row's own channels. A Fill row lays a flat value (with an
 * optional map read through its mapping); painting it would turn that map into a stroke target.
 * Its content is edited by corrections instead. A row's mask is still paintable.
 */
bool BKE_paint_layers_row_is_paintable(const MaterialPaintLayer &row);

/** Whether \a layer's mapping is enabled. Every new row starts enabled. */
bool BKE_paint_layers_mapping_enabled_get(const MaterialPaintLayer &layer);

/**
 * Set whether \a layer's mapping is enabled. Refused when #BKE_paint_layers_mapping_available
 * reports false. Structural: the row gains or loses its remap.
 */
bool BKE_paint_layers_mapping_set_enabled(Material &ma, MaterialPaintLayer *layer, bool enabled);

/** Set the mapping offset of \a layer. Value-only. */
bool BKE_paint_layers_mapping_set_offset(Material &ma,
                                         MaterialPaintLayer *layer,
                                         const float offset[2]);

/**
 * Set the mapping scale of \a layer. Value-only, normalized through
 * #BKE_paint_layers_mapping_scale_normalize.
 */
bool BKE_paint_layers_mapping_set_scale(Material &ma,
                                        MaterialPaintLayer *layer,
                                        const float scale[2]);

/**
 * Set offset, scale and rotation of \a layer in one step (one tag per call, for per-event gizmo
 * drags). Value-only. While the scale lock is on both axes take the X value of \a scale.
 */
bool BKE_paint_layers_mapping_set_values(Material &ma,
                                         MaterialPaintLayer *layer,
                                         const float offset[2],
                                         const float scale[2],
                                         float rotation);

/** Whether the scale axes of \a layer move together (the Lock toggle). */
bool BKE_paint_layers_mapping_scale_lock_get(const MaterialPaintLayer &layer);

/**
 * Lock or unlock the scale axes of \a layer. While locked, #BKE_paint_layers_mapping_set_scale
 * gives both axes the value of the one that changed; locking joins them at the X value at once.
 * Value-only.
 */
bool BKE_paint_layers_mapping_set_scale_lock(Material &ma, MaterialPaintLayer *layer, bool locked);

/**
 * Set the mapping rotation of \a layer, in radians around Z. Value-only.
 *
 * The rotation changes where the row's maps are read. A Normal map's tangent-space vectors are
 * rotated by it too (and flipped by the sign of the scale), so the lighting follows the pattern.
 */
bool BKE_paint_layers_mapping_set_rotation(Material &ma, MaterialPaintLayer *layer, float rotation);

/**
 * Reset \a layer's mapping to the raw material UV: UV space, zero offset, unit scale, no rotation
 * and Clip wrap. The projection payload is deliberately left in place, so a caller that reads a
 * Canvas text can keep the frame it authored for the trip back to Projected. Value-only; tags the
 * material and, when the read changes shape, the row as edited.
 */
bool BKE_paint_layers_mapping_reset_raw_uv(Material &ma, MaterialPaintLayer *layer);

/**
 * Where the middle of \a layer's tile lands on the canvas: the inverse of the sample transform
 * read at the middle of the map. It is the tile's position as the user sees it -- the gizmo's
 * anchor ring -- and the one point the tile-holding edits keep still. Read-only: the offset is
 * the one stored value that places the tile. RNA exposes this as ``mapping_tile_center``, which
 * the Mapping panel's fields read to follow the offset themselves.
 */
void BKE_paint_layers_mapping_tile_center(const MaterialPaintLayer &layer, float r_center[2]);

/**
 * The offset a backend evaluates for \a layer's mapping: the stored one, except for a Transform
 * Mapping effect, whose scale and rotation turn about a pivot kept in its #mirror_center
 * (`S * R * (uv - p) + p + offset`). Folding the pivot into this offset leaves the CPU, graph and
 * GPU math untouched, so every backend and the graph's value sync read it from here.
 */
void BKE_paint_layers_transform_effective_offset(const MaterialPaintLayer &layer,
                                                 float r_offset[2]);

/**
 * Move the pivot of the Transform Mapping effect \a layer to \a pivot (UV space) without moving
 * what it shows: the stored offset absorbs the difference. False for any other row.
 */
bool BKE_paint_layers_set_transform_pivot(Material &ma,
                                          MaterialPaintLayer *layer,
                                          const float pivot[2]);

/**
 * Set the mapping scale of \a layer the way the canvas shows it: the tile of the map stays
 * where it is, its offset following the new scale.
 *
 * The stored offset is added after the scale and the rotation, so changing the scale alone moves
 * the tile across the canvas -- the gizmo's rectangle jumps while the offset reads the same.
 * These calls hold the tile on the canvas point its centre already occupies (the gizmo's anchor
 * ring): the reset operator's Scale and Rotation and the gizmo's lock button answer to them.
 * #BKE_paint_layers_mapping_set_scale is the raw value, for callers that place the tile
 * themselves: the gizmo computes its own offset for a drag, and the Mapping panel's fields keep
 * the centre through #BKE_paint_layers_mapping_tile_center. Value-only.
 */
bool BKE_paint_layers_mapping_set_scale_holding_tile(Material &ma,
                                                     MaterialPaintLayer *layer,
                                                     const float scale[2]);

/** As #BKE_paint_layers_mapping_set_scale_holding_tile, for the rotation: the tile turns around
 * its centre without leaving it. Value-only. */
bool BKE_paint_layers_mapping_set_rotation_holding_tile(Material &ma,
                                                        MaterialPaintLayer *layer,
                                                        float rotation);

/** As #BKE_paint_layers_mapping_set_scale_holding_tile, for the scale lock: locking joins the axes
 * at the X value, which is a scale change. Value-only. */
bool BKE_paint_layers_mapping_set_scale_lock_holding_tile(Material &ma,
                                                          MaterialPaintLayer *layer,
                                                          bool locked);

/**
 * Which axes of a UV \a wrap repeat: \a r_repeat_u / \a r_repeat_v are true for an axis that tiles
 * and false for one that clips (transparent outside [0, 1]). The one reading of the enum, shared by
 * the CPU resample and the generator.
 */
void BKE_paint_layers_mapping_wrap_axes(int16_t wrap, bool &r_repeat_u, bool &r_repeat_v);

/**
 * The UV wrap of \a layer. A stored value outside the enum reads as Repeat, so a damaged field
 * never clips a map. Applied by the graph and the CPU only while the row's mapping applies.
 */
int16_t BKE_paint_layers_mapping_wrap_get(const MaterialPaintLayer &layer);

/**
 * Set the UV wrap of \a layer. Structural: Repeat builds nothing extra, any other mode adds the
 * clip factor's nodes. False for a value outside #eMaterialPaintLayerMappingWrap or a row not in
 * \a ma.
 */
bool BKE_paint_layers_mapping_set_wrap(Material &ma, MaterialPaintLayer *layer, int16_t wrap);

/**
 * The #MA_PAINT_LAYER_MAPPING_MIRROR_* bits of \a layer that fold now: the configured axes while
 * Mirror is enabled, 0 otherwise.
 */
int16_t BKE_paint_layers_mapping_mirror_get(const MaterialPaintLayer &layer);

/** The configured Mirror axes of \a layer, whether or not Mirror is enabled. */
int16_t BKE_paint_layers_mapping_mirror_axes_get(const MaterialPaintLayer &layer);

/** Whether Mirror is switched on for \a layer (#MA_PAINT_LAYER_MAPPING_MIRROR_ENABLED). */
bool BKE_paint_layers_mapping_mirror_enabled_get(const MaterialPaintLayer &layer);

/**
 * Store the Mirror axes of \a layer without changing whether Mirror is enabled; the graph is only
 * rebuilt when Mirror is on. False for a row not in \a ma.
 */
bool BKE_paint_layers_mapping_set_mirror_axes(Material &ma, MaterialPaintLayer *layer, int16_t axes);

/**
 * Switch Mirror on or off for \a layer, keeping its axes and center. Structural. Refused (false) for
 * a row not in \a ma and for switching on while the mapping is unsupported.
 */
bool BKE_paint_layers_mapping_set_mirror_enabled(Material &ma,
                                                 MaterialPaintLayer *layer,
                                                 bool enabled);

/**
 * Fold the axes of \a layer's maps around its #MaterialPaintLayerMapping::mirror_center. \a axes is
 * a mask of #MA_PAINT_LAYER_MAPPING_MIRROR_U / _V, each optionally with its _NEGATIVE direction bit
 * (a direction bit without its axis is dropped); 0 folds nothing. The fold reads the map through
 * `|uv - center| + center` per folded axis before the transform, so what either side of the center
 * shows, both sides show -- the same nodes the generated graph builds and the CPU and GPU composites
 * apply. Structural: the row's chain gains or loses the fold and its per-texel Normal flip.
 *
 * Refused (false, unchanged) for a row not in \a ma and for turning an axis on while the mapping is
 * unsupported. The center keeps whatever it was last placed at; a new row starts at (0.5, 0.5).
 */
bool BKE_paint_layers_mapping_set_mirror(Material &ma, MaterialPaintLayer *layer, int16_t axes);

/**
 * Whether \a layer's mapping folds at least one axis right now: an applied mapping with a mirror
 * bit set. The one predicate the topology hash, the graph builder and the composites share.
 */
bool BKE_paint_layers_mapping_mirror_applies(const Material &ma, const MaterialPaintLayer &layer);

/**
 * Whether \a layer offers the Mirror fold at all: a Fill (constant) layer whose mapping is
 * supported. The one predicate the Outliner row button, its operator and the RNA/UI share; unlike
 * #BKE_paint_layers_mapping_mirror_applies it does not ask for the fold to be on.
 */
bool BKE_paint_layers_mapping_mirror_available(const Material &ma, const MaterialPaintLayer &layer);

/** The UV center the mirror of \a layer folds around. */
void BKE_paint_layers_mapping_mirror_center_get(const MaterialPaintLayer &layer,
                                                float r_center[2]);

/**
 * Set the UV center the mirror of \a layer folds around. Value-only: a drag on it must not rebuild
 * anything. Non-finite values are refused.
 */
bool BKE_paint_layers_mapping_set_mirror_center(Material &ma,
                                                MaterialPaintLayer *layer,
                                                const float center[2]);

/**
 * The offset the generated graph adds to `coordinate - center` before taking its sign, so a texel
 * exactly on the fold line reads as +1 there like in #BKE_paint_layers_mapping_mirror_side (which
 * the CPU resample and the compute shader use: ">= center" is +1) instead of SIGN's zero.
 */
constexpr float BKE_PAINT_LAYERS_MIRROR_SIDE_BIAS = 1e-6f;

/**
 * The Mirror fold of one coordinate around \a center on one axis, the formula the generated graph,
 * the CPU resample and the shader all apply: `|coordinate - center| + center`.
 */
inline float BKE_paint_layers_mapping_mirror_fold(const float coordinate,
                                                  const float center,
                                                  const bool negative)
{
  /* The negative direction keeps the smaller side: `center - |coordinate - center|`. */
  const float distance = fabsf(coordinate - center);
  return negative ? center - distance : center + distance;
}

/**
 * Which side of \a center \a coordinate lies on: the sign a tangent-space Normal's component along
 * the folded axis is multiplied by at that coordinate, the covariant counterpart of the fold (the
 * per-texel generalization of the negative-scale flip). Exactly at the center the side reads +1.
 */
inline float BKE_paint_layers_mapping_mirror_side(const float coordinate,
                                                  const float center,
                                                  const bool negative)
{
  /* The negative fold's derivative is the positive one's, negated. */
  const float side = coordinate >= center ? 1.0f : -1.0f;
  return negative ? -side : side;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Row projection (Planar, Box, Triplanar, Cube, Cylinder, Sphere)
 * \{ */

/** Lower bound of a projection frame extent; a zero axis reads back as one. */
constexpr float PAINT_LAYER_PROJECTION_SIZE_MIN = 1e-3f;

/**
 * The raster side of \a payload's text: the stored size, clamped, or the default while the payload
 * carries 0 (a row created before the option, or one that follows the material's size). The bounds
 * live with the payload in `DNA_material_types.h`.
 */
int BKE_paint_layers_text_decal_size_get(const MaterialPaintLayerText &payload);

/**
 * The next raster side after \a payload's current one: the next power of two above it for a
 * positive \a direction, below it otherwise, held at the bounds. The editor offers these steps
 * instead of a typed size, so a stray value cannot allocate a huge map.
 */
int BKE_paint_layers_text_decal_size_step(const MaterialPaintLayerText &payload, int direction);

/** Frame-space extent of the frame: a frame-space axis is inside while `|q| < this`. Size stores
 * the frame's full extent, so in world units this is half of it. */
constexpr float PAINT_LAYER_PROJECTION_FRAME_EXTENT = 1.0f;

/** Width of the smooth edge of the frame test, in frame-space units: about one texel of a ~400 px
 * image mapped over the frame, so the clip factor has no hard seam at the frame border. */
constexpr float PAINT_LAYER_PROJECTION_EDGE_SOFT = 0.005f;

/** The facing limit a new frame gets, in degrees from the axis direction. */
constexpr float PAINT_LAYER_PROJECTION_ANGLE_DEFAULT = 80.0f;

/** The depth slab a Decal preset (and a new Text Decal) gets, in metres: content moved a little
 * off the surface is not clipped at the frame. */
constexpr float PAINT_LAYER_PROJECTION_DEPTH_DECAL_DEFAULT = 2.5f;

/** Degrees below the facing limit where the weight is still full: the smooth band that keeps the
 * interior of the decal crisp while the rim fades out. */
constexpr float PAINT_LAYER_PROJECTION_ANGLE_BAND = 10.0f;

/**
 * Preset values for the projection flags. Not stored in DNA; determined by the current flag set.
 * When neither Decal nor Flat matches, the RNA getter returns #PAINT_LAYER_PROJ_PRESET_CUSTOM.
 */
enum ePaintLayerProjectionPreset : int8_t {
  PAINT_LAYER_PROJ_PRESET_DECAL = 0,
  PAINT_LAYER_PROJ_PRESET_FLAT = 1,
  PAINT_LAYER_PROJ_PRESET_CUSTOM = 2,
};

/** `1 / (2 pi)` and `1 / pi`: the graph's angle nodes scale by them, and the CPU bake uses the same
 * values, so a cylinder or sphere UV winds identically on both sides. */
constexpr float PAINT_LAYER_PROJECTION_INV_TWO_PI = 0.15915494309189535f;
constexpr float PAINT_LAYER_PROJECTION_INV_PI = 0.3183098861837907f;

/** Floor of a divisor in the projection math (face weight sum, sphere length). */
constexpr float PAINT_LAYER_PROJECTION_EPSILON = 1e-6f;

/** Power of the Box face weights: a hard split between the faces. */
constexpr float PAINT_LAYER_PROJECTION_BOX_EXPONENT = 64.0f;

/** Power of the Triplanar face weights at blend 0 (hard) and at blend 1 (the softest). */
constexpr float PAINT_LAYER_PROJECTION_TRIPLANAR_EXPONENT_HARD = 32.0f;
constexpr float PAINT_LAYER_PROJECTION_TRIPLANAR_EXPONENT_SOFT = 1.0f;

/**
 * Bumped when the projection's group inputs change shape or its nodes change: the topology hash
 * mixes it, so a tree built before it rebuilds once and gets them. History: 0x702 was S1 (Planar
 * only: the depth, facing and aspect inputs, the axis factor clamp, the half-extent frame position);
 * 0x706 is S2 (Box, Triplanar, Cube, Cylinder and Sphere, normal+roll orientation); 0x707 is S3
 * (the volume kinds stopped building the facing and the depth slab); 0x708 is S4 (the transform
 * effects' step chains in the projected UVs). 0x703..0x705 were never used by a stored tree.
 */
constexpr uint64_t PAINT_LAYER_PROJECTION_HASH_VERSION = 0x708;

/**
 * Smooth per-axis frame factor of \a value: one inside the frame edge, fading to zero over
 * #PAINT_LAYER_PROJECTION_EDGE_SOFT. The generated graph builds the same two Multiply Add nodes,
 * so the CPU has to repeat the predicate exactly here.
 */
inline float BKE_paint_layers_projection_axis_factor(const float value)
{
  const float depth = PAINT_LAYER_PROJECTION_FRAME_EXTENT - fabsf(value);
  return clamp_f(depth / PAINT_LAYER_PROJECTION_EDGE_SOFT, 0.0f, 1.0f);
}

/**
 * The frame factor of the frame-space position \a q: the product of the three axis factors. The
 * generated graph builds the same chain (`projection_axis_factor` per axis), so the CPU has to
 * repeat it.
 */
inline float BKE_paint_layers_projection_frame_factor(const float q[3])
{
  return BKE_paint_layers_projection_axis_factor(q[0]) *
         BKE_paint_layers_projection_axis_factor(q[1]) *
         BKE_paint_layers_projection_axis_factor(q[2]);
}

/**
 * The facing weight of one frame-space normal component along the projection axis, from the scale
 * and offset #BKE_paint_layers_projection_facing_weights bakes out of the facing limit and the
 * flip: the component runs through the same clamped Multiply Add and hermite as the graph's Math
 * nodes. A negative scale means Flip (keep faces looking away from +Z); positive is the default.
 */
inline float BKE_paint_layers_projection_facing_weight(const float scale,
                                                       const float offset,
                                                       const float component)
{
  const float t = clamp_f(component * scale + offset, 0.0f, 1.0f);
  return t * t * (3.0f - 2.0f * t);
}

/**
 * The power of the Triplanar face weights for \a blend: hard at 0, the softest at 1. The graph
 * builds the same Multiply and Add from the two exponent constants.
 */
inline float BKE_paint_layers_projection_triplanar_exponent(const float blend)
{
  return PAINT_LAYER_PROJECTION_TRIPLANAR_EXPONENT_HARD -
         (PAINT_LAYER_PROJECTION_TRIPLANAR_EXPONENT_HARD -
          PAINT_LAYER_PROJECTION_TRIPLANAR_EXPONENT_SOFT) *
             clamp_f(blend, 0.0f, 1.0f);
}

/** The U of a cylinder or sphere point from its angle around the axis (`atan2`, in -pi..pi). */
inline float BKE_paint_layers_projection_angle_u(const float angle)
{
  return angle * PAINT_LAYER_PROJECTION_INV_TWO_PI + 0.5f;
}

/** The V of a sphere point from its polar angle (`acos` of the axis ratio, in 0..pi). */
inline float BKE_paint_layers_projection_polar_v(const float polar)
{
  return polar * PAINT_LAYER_PROJECTION_INV_PI;
}

/**
 * The Planar frame-space position of \a p: `q = R^-1 (p - center) / (size * 0.5)`, with the size
 * normalized as #BKE_paint_layers_projection_size_normalize does. The composite bake and the Text
 * Decal bend both read a frame through this one place, so a 3D point maps to the same UV the
 * shader would give it.
 *
 * \param inv_rot: the inverse of the frame's rotation matrix, `transpose(eul_to_mat3(rotation))`.
 */
void BKE_paint_layers_projection_frame_position(const float center[3],
                                                const float size[3],
                                                const float inv_rot[3][3],
                                                const float p[3],
                                                float r_q[3]);

/**
 * The Planar UV of a frame-space position \a q, on the two axes the frame's \a axis reads: X reads
 * Y/Z, Y reads X/Z and Z reads X/Y, `uv = 0.5 + 0.5 * q` on each. The caller scales the result by
 * the map's tiling, as the generated graph's Tiling input does.
 */
void BKE_paint_layers_projection_planar_uv(int8_t axis, const float q[3], float r_uv[2]);

/**
 * Where the six faces of a Cube row sit in its atlas: the size of one cell and the origin of each
 * face, in the order +X, -X, +Y, -Y, +Z, -Z. The generated graph and the CPU bake both read it, so
 * a new layout is one row of the table.
 */
struct ProjectionCubeLayoutInfo {
  float cell_size[2];
  float origin[6][2];
};

/** The table row of \a layout; an unknown value reads as the first layout. */
const ProjectionCubeLayoutInfo &BKE_paint_layers_projection_cube_layout_info(int8_t layout);

/**
 * Normalized extent of one projection axis: zero reads back as one, the magnitude never drops below
 * #PAINT_LAYER_PROJECTION_SIZE_MIN. Shared by RNA, the value sync, the generator and the CPU.
 */
float BKE_paint_layers_projection_size_normalize(float size);

/**
 * The frame extents every reader uses: the row's stored size, normalized, or one per axis while the
 * row takes its scale from the controller. Shared by the value sync, the CPU composite and the
 * gizmo, so the frame they show and bake is the same.
 */
void BKE_paint_layers_projection_size_effective(const MaterialPaintLayer &layer, float r_size[3]);

/**
 * Normalized facing limit of one projection: zero (a file written before the field) or a value
 * outside 0..180 reads back as #PAINT_LAYER_PROJECTION_ANGLE_DEFAULT. Shared by RNA, the value
 * sync, the generator and the CPU.
 */
float BKE_paint_layers_projection_angle_normalize(float angle);

/**
 * The row's projection payload, allocated with defaults when the row has none. A UV row keeps no
 * payload; callers only ensure one after #BKE_paint_layers_projection_set_space accepted a
 * non-UV space.
 */
MaterialPaintLayerProjection *BKE_paint_layers_projection_ensure(MaterialPaintLayer &layer);

/**
 * Whether \a layer may project: a Fill that reads a map in at least one channel (Layer, correction)
 * or through its mask image (mask item). A Material row's source graph is not wrapped for
 * projection yet, a generator's own UV line is its parameter, and a map written by strokes is
 * addressed at the raw UV. The one predicate UI, RNA, the generator and the CPU share.
 *
 * The space is read from the row; the payload need not exist yet.
 */
bool BKE_paint_layers_projection_supported(const Material &ma, const MaterialPaintLayer &layer);

/** Whether \a layer projects right now: a non-UV space, supported, with a payload. */
bool BKE_paint_layers_projection_applies(const Material &ma, const MaterialPaintLayer &layer);

/* -------------------------------------------------------------------- */
/** \name Transform effect space
 * \{ */

/**
 * Whether the transform effect \a effect (a Transform Mapping, a Mirror) may act in \a space: UV,
 * or a Decal frame of its own. Separate from #BKE_paint_layers_projection_supported, which keeps
 * refusing filters: the effect does not project a map, it moves where its owner's map is read.
 */
bool BKE_paint_layers_effect_space_supported(const MaterialPaintLayer &effect, int16_t space);

/**
 * Whether \a effect acts in its own Decal frame on \a owner_row: it is a transform effect set to
 * #MA_PAINT_LAYER_MAPPING_SPACE_DECAL (its frame is derived from its Mirror center / pivot on every
 * read, #BKE_paint_material_decal_frame_from_uv), and the owner reads its map at the surface UV
 * (a projected owner keeps reading the effect in its projection's map coordinate, as before).
 */
bool BKE_paint_layers_effect_decal_applies(const Material &ma,
                                           const MaterialPaintLayer &owner_row,
                                           const MaterialPaintLayer &effect);

/**
 * Whether the transform \a effect would act in its Decal frame (enabled, remapping, with a frame),
 * independent of its owner. The row that carries one is baked for the live graph, which cannot walk
 * the surface; the UI offers the same Update Now as for a Blur.
 */
bool BKE_paint_layers_effect_decal_frame_active(const MaterialPaintLayer &effect);

/**
 * #BKE_paint_layers_active_transform_effects of \a row that act as UV steps: every one except
 * those #BKE_paint_layers_effect_decal_applies answers true for, which act in their Decal frame.
 * On a projected row this is every active transform effect.
 */
blender::Vector<const MaterialPaintLayer *, 4> BKE_paint_layers_active_uv_transform_effects(
    const Material &ma, const MaterialPaintLayer &row);

/** \} */

/** \name Row projection (continued)
 * \{ */

/**
 * Give \a effect a Decal frame with the effect defaults: the frame clips at the patch's edge (a
 * texel the patch does not reach is transparent, the boundary the unfolded surface gives instead
 * of the UV islands), and the depth, facing and aspect options a projected row uses are off, since
 * an effect's frame lies on the surface. \a center and \a normal (object space, either may be null)
 * place it; \a size above zero sets its extents. The space itself is not changed. \return false
 * when \a effect is not a transform effect.
 */
bool BKE_paint_layers_effect_decal_frame_init(Material &ma,
                                              MaterialPaintLayer &effect,
                                              const float center[3],
                                              const float normal[3],
                                              float size);

/**
 * Change the projection space of \a layer. Switching away from UV allocates the payload through
 * #BKE_paint_layers_projection_ensure and mixes the mode into the generated topology; switching
 * back to UV frees it and lets the row's Empty go. Refused for a space the row cannot project and
 * for an unknown value.
 */
bool BKE_paint_layers_projection_set_space(Material &ma, MaterialPaintLayer *layer, int16_t space);

/**
 * The row's projection direction as a unit vector: a zero or missing stored normal reads as
 * (0, 0, 1). The one reader of #MaterialPaintLayerProjection::normal, so a payload that was never
 * written through a setter cannot feed a zero vector to the frame math.
 */
void BKE_paint_layers_projection_normal_get(const MaterialPaintLayer &layer, float r_normal[3]);

/**
 * Builds the frame basis: local +Z = \a normal, +X from the reference up and rolled by \a roll.
 * The reference up is +Z of the parent space; when the normal is nearly parallel to +Z (+/-0.999)
 * the reference switches to +Y so the cross product stays well-defined.
 */
void BKE_paint_layers_projection_frame_matrix(const float normal[3], float roll, float r_mat[3][3]);

/** XYZ Euler of the same basis, for graph and CPU consumers that still take Euler. */
void BKE_paint_layers_projection_frame_euler(const float normal[3], float roll, float r_euler[3]);

/** Inverse: splits an orthonormal basis into \a r_normal and \a r_roll. */
void BKE_paint_layers_projection_frame_from_matrix(const float mat[3][3],
                                                   float r_normal[3],
                                                   float *r_roll);

/**
 * Re-express a tangent-space normal between a projection frame's own basis and the target
 * surface's tangent basis — the one conversion a projected row's Normal map needs, shared by the
 * CPU composite and mirrored by the generated graph's nodes, so a bake and the viewport shade the
 * same relief.
 *
 * \a n_frame is decoded (in -1..1) in the frame's axes: +x along \a frame_axes' first column, +y
 * along its second, +z along its third (the basis #BKE_paint_layers_projection_frame_matrix
 * builds, in the space the frame's values live in). It is carried through that basis into the
 * surface's space and encoded in the target tangent basis: x along \a tangent, y along
 * \a bitangent, z along \a surface_normal (the triangle's interpolated normal). The result is
 * renormalized in place; a degenerate input is passed through unchanged, so a caller never
 * encodes a NaN.
 */
void BKE_paint_layers_projection_normal_frame_to_tangent(const float frame_axes[3][3],
                                                         const float tangent[3],
                                                         const float bitangent[3],
                                                         const float surface_normal[3],
                                                         const float n_frame[3],
                                                         float r_n_tangent[3]);

/**
 * Set the frame centre, extents, direction and roll in one step (one tag per call, for
 * per-event gizmo drags). Value-only: a slider or gizmo drag never rebuilds the graph.
 */
bool BKE_paint_layers_projection_set_values(Material &ma,
                                            MaterialPaintLayer *layer,
                                            const float center[3],
                                            const float size[3],
                                            const float normal[3],
                                            float roll);

/**
 * Euler variant of #BKE_paint_layers_projection_set_values: decomposes \a rotation into
 * normal+roll.
 */
bool BKE_paint_layers_projection_set_values_euler(Material &ma,
                                                  MaterialPaintLayer *layer,
                                                  const float center[3],
                                                  const float size[3],
                                                  const float rotation[3]);

/** Set the frame centre. Value-only. */
bool BKE_paint_layers_projection_set_center(Material &ma,
                                            MaterialPaintLayer *layer,
                                            const float center[3]);

/** Set the frame extents, normalized per axis. Value-only.
 *
 * The array is applied as given, even while Lock Size is on: a caller that knows which axis the
 * user changed uses #BKE_paint_layers_projection_set_size_axis, so a programmatic write of all
 * three axes never silently rewrites the other footprint axis. */
bool BKE_paint_layers_projection_set_size(Material &ma,
                                          MaterialPaintLayer *layer,
                                          const float size[3]);

/**
 * Set one footprint axis of the frame, normalized. \a axis is 0 for X and 1 for Y. While Lock
 * Size is on both footprint axes take \a value; otherwise only \a axis moves. This is the explicit
 * "the user changed this axis" entry: the caller names the lead axis instead of the setter guessing
 * it from an epsilon comparison. Value-only.
 */
bool BKE_paint_layers_projection_set_size_axis(Material &ma,
                                               MaterialPaintLayer *layer,
                                               int axis,
                                               float value);

/** Set the frame's depth extent (the Z axis of #projection_size), normalized. Value-only. */
bool BKE_paint_layers_projection_set_depth_size(Material &ma,
                                                MaterialPaintLayer *layer,
                                                float depth);

/** Whether the two footprint extents are edited together (Lock Size). */
bool BKE_paint_layers_projection_size_lock_get(const MaterialPaintLayer &layer);
/** Turn Lock Size on or off; on takes the current X for both footprint axes. */
bool BKE_paint_layers_projection_set_size_lock(Material &ma,
                                               MaterialPaintLayer *layer,
                                               bool lock);

/**
 * Wrapper for scripts: accepts XYZ Euler radians in \a rotation, converts to normal+roll and stores
 * them. The decomposition keeps the rotation, not the angles, so reading it back through
 * #BKE_paint_layers_projection_frame_euler may return an equivalent Euler triple. Value-only.
 */
bool BKE_paint_layers_projection_set_rotation(Material &ma,
                                              MaterialPaintLayer *layer,
                                              const float rotation[3]);

/** Set the projection direction (normalized before storing) and the roll. Value-only. */
bool BKE_paint_layers_projection_set_orientation(Material &ma,
                                                 MaterialPaintLayer *layer,
                                                 const float normal[3],
                                                 float roll);

/** Set the roll in radians, wrapped to (-pi, pi]. Value-only. */
bool BKE_paint_layers_projection_set_roll(Material &ma,
                                          MaterialPaintLayer *layer,
                                          float roll);

/**
 * Frame orientation for a surface hit: the projection direction and roll. The frame's +Z axis
 * looks outward toward the observer, so the image is not mirrored when viewed from outside the
 * surface. The caller passes the surface normal already in the
 * frame's space (object or controller).
 */
void BKE_paint_layers_projection_orientation_from_surface(const float surface_normal[3],
                                                         float r_normal[3],
                                                         float *r_roll);

/** Set the face blend, clamped to [0, 1]. Value-only. */
bool BKE_paint_layers_projection_set_blend(Material &ma, MaterialPaintLayer *layer, float blend);

/** #eMaterialPaintLayerProjectionCubeLayout of a Cube row. */
int8_t BKE_paint_layers_projection_cube_layout_get(const MaterialPaintLayer &layer);

/** Set the cube atlas layout. Structural: it changes the UV math. */
bool BKE_paint_layers_projection_set_cube_layout(Material &ma,
                                                 MaterialPaintLayer *layer,
                                                 int8_t layout);

/** Whether the projection is clipped to its frame. */
bool BKE_paint_layers_projection_clip_get(const MaterialPaintLayer &layer);

/**
 * Clip the projection to its frame or let it repeat over the whole surface. Structural: the clip
 * adds the factor's nodes.
 */
bool BKE_paint_layers_projection_set_clip(Material &ma, MaterialPaintLayer *layer, bool clip);

/** The volume a projection mode previews with its frame cage; the editors map it to their own style. */
enum ProjectionCageStyle : int8_t {
  PROJECTION_CAGE_BOX = 0,
  PROJECTION_CAGE_CYLINDER,
  PROJECTION_CAGE_SPHERE,
};

/** The properties of one projection space, so a new mode is one row of the table. */
struct ProjectionModeInfo {
  /** #eMaterialPaintLayerMappingSpace. */
  int16_t space;
  /** The mode projects along a local axis (#MaterialPaintLayerProjection::axis). */
  bool uses_axis;
  /** #eObject_EmptyDrawType the controller Empty shows for this mode. */
  int8_t controller_display;
  /** The face blend (#MaterialPaintLayerProjection::blend) sets the face weights: Triplanar. */
  bool uses_blend;
  /** The map is a cube atlas laid out by #MaterialPaintLayerProjection::cube_layout: Cube. */
  bool uses_cube_layout;
  /** Map reads per point: three for Box and Triplanar, one face each, weighted by the normal. */
  int8_t samples_num;
  /** The projection fills the frame's whole extents, so it is edited with the Projection Frame tool. */
  bool is_volume;
  /** The cage shape that previews the volume; only read for #is_volume modes. */
  ProjectionCageStyle cage_style;
};

/**
 * The table row of \a space; an out-of-range space reads as UV, which has no frame (and so no
 * axis), matching how the stored value is normalized elsewhere.
 */
const ProjectionModeInfo &BKE_paint_layers_projection_mode_info(int16_t space);

/** #eMaterialPaintLayerProjectionAxis of a Planar or Cylinder row. */
int8_t BKE_paint_layers_projection_axis_get(const MaterialPaintLayer &layer);

/** Set the axis of a Planar or Cylinder row. Structural: it changes the UV math. */
bool BKE_paint_layers_projection_set_axis(Material &ma, MaterialPaintLayer *layer, int8_t axis);

/** Whether the projection is limited to a depth slab along the axis (the frame's size on it). */
bool BKE_paint_layers_projection_depth_get(const MaterialPaintLayer &layer);

/** Toggle the depth slab. Value-only: the factor's nodes are always built. */
bool BKE_paint_layers_projection_set_depth(Material &ma, MaterialPaintLayer *layer, bool depth);

/** Whether faces that look away from the frame's +Z axis fade the projection out. */
bool BKE_paint_layers_projection_facing_get(const MaterialPaintLayer &layer);

/** Toggle the facing fade. Value-only: the factor's nodes are always built. */
bool BKE_paint_layers_projection_set_facing(Material &ma, MaterialPaintLayer *layer, bool facing);

/** Whether the facing weight keeps the faces looking away from the frame's +Z axis. */
bool BKE_paint_layers_projection_facing_invert_get(const MaterialPaintLayer &layer);

/**
 * Flip which side of the surface the facing weight keeps. Value-only: the weight's scale carries
 * the sign, so the nodes are always built and stay as they are.
 */
bool BKE_paint_layers_projection_set_facing_invert(Material &ma,
                                                   MaterialPaintLayer *layer,
                                                   bool invert);

/** Whether the controller keeps itself on the painted surface with a Shrinkwrap constraint. */
bool BKE_paint_layers_projection_snap_get(const MaterialPaintLayer &layer);

/**
 * Toggle Snap to Surface. Only the flag: the editor adds or removes the controller's constraint,
 * because that touches another object's data.
 */
bool BKE_paint_layers_projection_set_snap(Material &ma,
                                          MaterialPaintLayer *layer,
                                          bool snap);

/** Whether the frame takes its scale from the controller instead of its inline extents. */
bool BKE_paint_layers_projection_size_from_controller_get(const MaterialPaintLayer &layer);

/** Toggle taking the frame scale from the controller. Value-only. */
bool BKE_paint_layers_projection_set_size_from_controller(Material &ma,
                                                          MaterialPaintLayer *layer,
                                                          bool from_controller);

/**
 * The scale and offset the facing weight bakes out of \a angle and the flip: `component * scale +
 * offset`, clamped to 0..1, is the entry the graph's Multiply Add and hermite read, so the face
 * whose normal looks toward the frame's +Z axis reads one and the faces past the limit read zero.
 * Flip negates the scale, which keeps the faces looking away instead. Both normal paths -- the
 * controller's baked direction and the shaded object's Vector Transform -- read this one pair.
 * \a angle is normalized by #BKE_paint_layers_projection_angle_normalize, so a file's zero reads
 * as the default.
 */
void BKE_paint_layers_projection_facing_weights(float angle,
                                                bool invert,
                                                float &r_scale,
                                                float &r_offset);

/** Whether the frame's two footprint axes follow the row's source image aspect. */
bool BKE_paint_layers_projection_fit_aspect_get(const MaterialPaintLayer &layer);

/** Toggle the image aspect fit. Value-only: the factor's nodes are always built. */
bool BKE_paint_layers_projection_set_fit_aspect(Material &ma,
                                                MaterialPaintLayer *layer,
                                                bool fit_aspect);

/** The facing limit in degrees, normalized (zero or an out-of-range value reads as the default). */
float BKE_paint_layers_projection_angle_get(const MaterialPaintLayer &layer);

/** Set the facing limit in degrees, clamped to 0..180. Value-only. */
bool BKE_paint_layers_projection_set_angle(Material &ma, MaterialPaintLayer *layer, float angle);

/** The Triplanar face blend, clamped to 0..1. */
float BKE_paint_layers_projection_blend_get(const MaterialPaintLayer &layer);

/**
 * The image whose pixel aspect the frame's footprint follows while the row fits the image aspect:
 * the mask image of a mask item, else the first channel map the fill reads. Null when the row
 * reads no map. Shared by the value sync and the CPU composite.
 */
const Image *BKE_paint_layers_projection_aspect_image(const Material &ma,
                                                      const MaterialPaintLayer &layer);

/**
 * The U and V frame factors that fit the aspect of \a image onto the row's footprint axes: each
 * below one when the image is wider or taller than square, both one for a square or unknown image.
 * The generated graph and the CPU composite apply them the same way, before the 0.5 offset.
 */
void BKE_paint_layers_projection_aspect_factors(const Image *image, float r_factors[2]);

/**
 * Set the object whose space the frame is placed in (usually an Empty), or null to use the painted
 * object's own object space. The row takes a user of the object through the ID walk. Structural:
 * the generated Texture Coordinate node names it.
 */
bool BKE_paint_layers_projection_set_object(Material &ma,
                                            MaterialPaintLayer *layer,
                                            Object *object);

/**
 * Apply a preset: overwrite only the relevant flags, and the facing limit for Decal (Flat leaves it
 * alone, as it is not part of what #BKE_paint_layers_projection_preset_get reads). Value-only: does
 * not rebuild the graph.
 */
bool BKE_paint_layers_projection_apply_preset(Material &ma,
                                              MaterialPaintLayer *layer,
                                              ePaintLayerProjectionPreset preset);

/** Infer the current preset from the flag set; returns CUSTOM when neither matches. */
ePaintLayerProjectionPreset BKE_paint_layers_projection_preset_get(
    const MaterialPaintLayer &layer);

/** \} */

/* -------------------------------------------------------------------- */
/** \name Text Decal raster
 * \{ */

/**
 * Re-render the text raster of every Text Decal row of \a ma whose source object, formatting or
 * bake options changed since the last fill, into the row's Base Color map, and drop the state of
 * rows that stopped being Text Decals. A row's map follows the payload's size: a changed size
 * resizes it in place. The add path calls this directly; the scene update calls it after the
 * depsgraph has evaluated the scene, so an edit of the text (in the object's Edit Mode, or through
 * the payload) reaches the map without a subscription of its own. Main thread only: the BLF font
 * map is global.
 *
 * \param depsgraph: when given, the object is read from its evaluated copy, so animation, drivers,
 *                   shape keys and modifiers reach the raster. A live text edit (the object's
 *                   EditFont) is read from the original, because that is where the edit buffer
 *                   lives; every other field is still the evaluated one.
 * \param painted_object: the mesh the decal is painted on, when the caller has it (an editor
 *                   operator passes the active object). A 3D bend curve with a projection
 *                   controller is projected through this object's space; null lets the refresh
 *                   pick the first mesh of \a bmain that uses \a ma, so a scene update with no
 *                   context still resolves it.
 */
void BKE_paint_layers_text_decal_refresh(Main &bmain,
                                         Material &ma,
                                         const Depsgraph *depsgraph = nullptr,
                                         const Object *painted_object = nullptr);

/**
 * Re-render the rasters of the materials in \a bmain whose Text Decals changed since the last
 * evaluation. Called on the main thread after the depsgraph has evaluated the scene, so animated
 * and driven Text objects rasterize from their evaluated state; materials with no Text Decal
 * return from their runtime cache without walking the layer tree.
 */
void BKE_paint_layers_text_decal_refresh_tagged(Main &bmain, const Depsgraph &depsgraph);

/**
 * Forget what every Text Decal row of \a ma was last baked from, so the next refresh re-renders
 * the rasters however they changed. The "Re-bake" button's force: the refresh itself only follows
 * the hash.
 */
void BKE_paint_layers_text_decal_invalidate(Material &ma);

/** \} */

/** Rename \a layer. */
bool BKE_paint_layers_rename(Material &ma, MaterialPaintLayer *layer, const char *name);

/**
 * Set how \a layer combines with what is below it; see #eMaterialPaintLayerBlend.
 *
 * #MA_PAINT_LAYER_BLEND_NORMAL_COMBINE and #MA_PAINT_LAYER_BLEND_NORMAL_REPLACE are refused: the
 * Normal channel forces its operation on its own, so a stored row value would only ever be a
 * switch the user cannot make effective.
 */
bool BKE_paint_layers_set_blend(Material &ma,
                                MaterialPaintLayer *layer,
                                eMaterialPaintLayerBlend blend);

/**
 * Change what \a layer paints with between a painted map (#MA_PAINT_LAYER_SOURCE_IMAGE) and a flat
 * colour (#MA_PAINT_LAYER_SOURCE_CONSTANT, a Fill). What the two disagree on is converted: the maps
 * are let go when the row becomes a Fill (a transparent Base Color becomes opaque black), and the
 * Base Color goes back to transparent when it becomes Paint again, so the row lays nothing until
 * it is painted.
 */
bool BKE_paint_layers_set_source(Material &ma,
                                 MaterialPaintLayer *layer,
                                 eMaterialPaintLayerSource source);

/**
 * Switch a stack row between the two ways a Fill takes its channel content from: its own maps and
 * values (#MA_PAINT_LAYER_SOURCE_CONSTANT, \a use_material false) and another material
 * (#MA_PAINT_LAYER_SOURCE_MATERIAL, \a use_material true). Both sides are kept through the switch,
 * so going to a material and back restores the Fill as it was: the records and their maps, and the
 * picked material with its scope, row marker, canvas settings and update policy. The flip is a view
 * over one row, not a change of what the row depends on -- a Fill that holds a material keeps
 * depending on it, which the ID walk reports (it reports the pointer of any row) and the cycle test
 * follows (it follows any row that holds one), so no dependency goes unseen while it is held. A row
 * that was added as a Material row has no records and gets a Base Color one when it becomes a Fill.
 * Refused for a folder and for any other source.
 */
bool BKE_paint_layers_fill_source_set(Material &ma, MaterialPaintLayer *layer, bool use_material);

/**
 * The one entry point for changing what \a layer reads: routes the Fill <-> Material flip to
 * #BKE_paint_layers_fill_source_set and every other accepted transition to
 * #BKE_paint_layers_set_source. Returns false, leaving the row untouched, for a transition either
 * of them refuses.
 *
 * Both RNA properties (#MaterialPaintLayer::source and the Fill view
 * #MaterialPaintLayer::fill_source) call this, so a script and the UI cannot end up in different
 * states for the same request.
 */
bool BKE_paint_layers_source_set(Material &ma,
                                 MaterialPaintLayer *layer,
                                 eMaterialPaintLayerSource source);

/**
 * Which geometry map a #MA_PAINT_LAYER_SOURCE_MESH_MAP row reads, or -1 for any other source.
 */
int BKE_paint_layers_mesh_map_type_get(const MaterialPaintLayer &layer);

/**
 * Point the MESH_MAP \a layer at another #eMaterialMeshMapType. Refused for any other source, a
 * row outside the description and a value outside the enum; a different type makes the row's read
 * of the material atlas structural, so the material is tagged edited.
 */
bool BKE_paint_layers_mesh_map_type_set(Material &ma, MaterialPaintLayer *layer, int8_t type);

/**
 * Whether \a from reads \a target, directly or through the sources of its own Material rows (the
 * rows of the stack, their corrections and masks, and what folders hold). A material reads itself.
 * The walk follows the descriptions only: it asks nothing of the generated trees.
 */
bool BKE_paint_layers_material_depends_on(const Material &from, const Material &target);

/** Why a Material row of \a target cannot read \a source, if it cannot. */
enum class PaintLayerMaterialSourceIssue : int8_t {
  /** The source may be read. */
  None,
  /** The row would read the material that owns it. */
  Self,
  /** The source already reads the owner, so the two would read each other. */
  Cycle,
};

/**
 * The refusal #BKE_paint_layers_add_with_policy and #BKE_paint_layers_set_material share, named so
 * a UI can explain the refusal without restating the rule. The walk is the one
 * #BKE_paint_layers_material_depends_on makes.
 */
PaintLayerMaterialSourceIssue BKE_paint_layers_material_source_issue(const Material &target,
                                                                     const Material &source);

/** Why a row cannot take a dropped image as one of its maps, if it cannot. */
enum class PaintLayerImageMapIssue : int8_t {
  /** The row takes the image as a map of a channel. */
  None,
  /** A painted row's maps belong to its brush and are not replaced from outside. */
  PaintRowOwnsMaps,
  /** Only a Fill row, or a Fill correction, shows the user's own maps. */
  TakesNoImage,
};

/**
 * Whether \a row takes an image dropped onto it: a Fill row does, a painted row does not, and a
 * row that composites or shows another material has no map of its own to take. Named so the drop
 * and the popup it opens judge a row the same way.
 */
PaintLayerImageMapIssue BKE_paint_layers_row_image_map_issue(const MaterialPaintLayer &row);

/**
 * Point the Material row \a layer at \a source, taking the user of the new material and letting go
 * of the old one. Refused (false) for a row that is not a Material row, for a null \a source, for
 * the owner itself and for a source that already reads \a ma: the pair would read each other, and
 * every walk over the sources would never end.
 */
bool BKE_paint_layers_set_material(Material &ma, MaterialPaintLayer *layer, Material *source);

/**
 * Empty the slot of the Material row \a layer: the reference is let go, and the narrowed marker
 * with it -- a marker names a row of the material it was picked from, so one that outlives the
 * material would name whatever another stack happens to keep at it. The scope and the canvas
 * settings stay: they say how the row reads a source, not which one, so a material picked into the
 * emptied slot resumes the reading the row was set up for. The row's maps are cleared with the
 * reference: they are the old source's render and nothing reads them any more. True for a Material
 * row of \a ma, even when its slot was empty already.
 */
bool BKE_paint_layers_material_clear(Material &ma, MaterialPaintLayer *layer);

/**
 * Whether a mask correction that reads a material can take its grey from \a channel: a colour or a
 * scalar of the source. Normal is a vector, Alpha is the item's weight, and Custom is a vertex
 * attribute, so none of the three is a grey.
 */
bool BKE_paint_layers_mask_source_channel_allowed(int channel);

/**
 * The channel of the source the mask correction \a item takes its grey from (Base Color by
 * default), or -1 when \a item is not a mask correction that reads a material.
 */
int BKE_paint_layers_mask_source_channel_get(const MaterialPaintLayer &item);

/**
 * Take the grey of the mask correction \a item from \a channel of its source. The maps rendered
 * from the source are let go of: they were made for the old channel, and the row renders again.
 * Refused for an item that is not a mask correction reading a material of \a ma, and for a channel
 * #BKE_paint_layers_mask_source_channel_allowed refuses.
 */
bool BKE_paint_layers_mask_source_channel_set(Material &ma, MaterialPaintLayer *item, int channel);

/**
 * Whether the material \a layer reads is a directly linked source that
 * #BKE_paint_layers_material_source_make_local can take: \a layer is a Material row, or a content
 * correction that reads a material, of an editable, non-override \a ma. A source that is merely an indirect dependency is not the user's to take.
 */
bool BKE_paint_layers_material_source_can_make_local(const Material &ma,
                                                     const MaterialPaintLayer *layer);

/**
 * Make the material \a layer reads local to this file, so its nodes can be edited in place.
 *
 * A Material row can read a material that lives in another library, which the properties editor
 * shows but cannot edit. Localizing it either strips the library from the ID in place or copies it
 * and remaps its users -- this row included -- so \a layer is the authority on which material it
 * now reads. Only a source #BKE_paint_layers_material_source_can_make_local accepts is taken, the
 * same rule the Outliner's Localize uses.
 *
 * \return the local material the row now reads, or null when \a layer reads no such material or the
 *         source could not be made local.
 */
Material *BKE_paint_layers_material_source_make_local(Main &bmain,
                                                      Material &ma,
                                                      MaterialPaintLayer *layer);

/**
 * Localize the linked source material \a layer reads when there is one to localize, reporting the
 * warning that its preview stays unavailable if that fails.
 *
 * The one entry point every caller that assigns or re-points a source uses: it folds the
 * can-make-local test, the localization and the user-facing warning into one place.
 *
 * \return true when there was nothing to localize or the source is now local, false when the
 *         linked source was refused by #BKE_paint_layers_material_source_make_local.
 */
bool BKE_paint_layers_material_source_ensure_local(Main &bmain,
                                                   Material &ma,
                                                   MaterialPaintLayer *layer,
                                                   ReportList *reports);

/* -------------------------------------------------------------------- */
/** \name Material rows: maps rendered from the source
 *
 * A Material row shows maps the editor renders from its source material (one per channel of the
 * owner's set, and the source's transparency as the row's coverage). They live in the row's bake
 * (#MaterialPaintLayer::bake), but are not a cache of the row's subtree: the row's opacity, blend,
 * mask and corrections stay live over them. The row's bake hash is only structural (the source, the
 * size, the channel set); whether the maps still describe the source is the source's content hash
 * and the pixel subscription, read on the main thread. While they do not, the old maps keep showing
 * until the new ones land.
 * \{ */

/**
 * The content hash of \a ma's node trees (topology plus every value that changes what they
 * evaluate to), or zero when it has none. Walks every node, so the main thread asks for the cached
 * answer below.
 */
uint64_t BKE_paint_layers_source_material_tree_hash(const Material &ma);

/**
 * As above, remembered against the cheap node tree update signal so a scene update that changed
 * nothing of the source does not walk it. Main thread only.
 */
uint64_t BKE_paint_layers_source_material_tree_hash_cached(const Material &ma);

/**
 * As #BKE_paint_layers_source_material_tree_hash but without the default values of the sockets
 * (nodes' inputs and outputs, group interfaces): what stays the same while a value is dragged.
 * Equal structure hashes with different content hashes mean that only socket values moved.
 */
uint64_t BKE_paint_layers_source_material_structure_hash(const Material &ma);

/** The structure hash, remembered against the node tree update signal. Main thread only. */
uint64_t BKE_paint_layers_source_structure_hash_cached(const Material &ma);

/**
 * The content hash of what a rendered Normal depends on in \a ma: the graph upstream of the
 * Principled BSDF's Normal and of the Material Output's Displacement. Remembered as the hash above.
 * Main thread only.
 */
uint64_t BKE_paint_layers_source_normal_hash_cached(const Material &ma);

/**
 * The stack row of \a source that \a marker names, or null: the row a
 * #MA_PAINT_LAYER_MATERIAL_SCOPE_ROW Material row reads. Only rows of the stack resolve, a folder
 * and a leaf alike; corrections and mask items are addressed by marker too, but they are not rows
 * of the stack and cannot be a source of their own.
 */
const MaterialPaintLayer *BKE_paint_layers_source_row_find(const Material &source,
                                                           const bUUID &marker);

/**
 * Whether the Material row \a row reads one stack row of its source rather than the source whole
 * (#MA_PAINT_LAYER_MATERIAL_SCOPE_ROW). A narrowed row has no live form for the source's part: its
 * maps are always the render of the referenced row's content -- in both canvas modes -- so nothing
 * resolves the source's graph and no group of it is ever copied. The one test of the narrowed
 * scope: every reader that branches on it asks this, so a scope that only some of them recognize
 * cannot come apart.
 */
bool BKE_paint_layers_material_row_narrowed(const MaterialPaintLayer &row);

/**
 * Whether the Material row \a row reads a Source Canvas: its #MA_PAINT_LAYER_CANVAS_MODE is Canvas.
 * What a canvas row lays comes from #MaterialPaintLayerBake alone -- the source's graph is never
 * resolved -- so the Mapping and the projections apply to it whatever its role (row, correction,
 * mask item), and the row's canvas is asked with #BKE_paint_layers_material_canvas_size. A Live row
 * is not a canvas: a FULL one evaluates its source graph; a narrowed one reads the same rendered
 * row result at the row's UV. The scope question -- which source hash the render follows, where the
 * render runs -- stays #BKE_paint_layers_material_row_narrowed's.
 */
bool BKE_paint_layers_material_row_is_canvas(const MaterialPaintLayer &row);

/**
 * Whether the Material row \a row lays the maps of its own render rather than the source's live
 * graph: a canvas row (#BKE_paint_layers_material_row_is_canvas) reads its baked maps with an aspect
 * and the Mapping and the projections, and a narrowed row (#BKE_paint_layers_material_row_narrowed)
 * reads the referenced row's rendered result at its UV in both of its modes. The one test of "what
 * this row shows": every reader that asks whether the row reads a render asks this, so a mode or a
 * role that only some readers recognize cannot come apart. The two predicates above answer narrower
 * questions and must not be paired by hand to reconstruct this one.
 */
bool BKE_paint_layers_material_row_reads_render(const MaterialPaintLayer &row);

/**
 * The content fold of one stack row of \a owner: its whole-row bake hash
 * (#BKE_paint_layers_bake_hash_row_whole) with the mapping values of the row and of everything under
 * it, and a nested Material row's source tree hash, folded in. One formula for every reader that
 * bakes a row's content with its mapping applied -- the narrowed Material row
 * (#BKE_paint_layers_source_row_content_hash) and the brush's layer source
 * (#BKE_brush_layer_source_content_hash) -- so their keys cannot drift apart. It names no marker: a
 * caller that addresses the row by marker folds that in beside this.
 */
uint64_t BKE_paint_layers_source_row_content_fold(const Material &owner,
                                                  const MaterialPaintLayer &row);

/**
 * The content hash of what a #MA_PAINT_LAYER_SOURCE_MATERIAL row narrowed to one stack row
 * (#MA_PAINT_LAYER_MATERIAL_SCOPE_ROW) reads: the whole-row bake hash of the row's subtree (the
 * row, its corrections, its mask items, its children -- mask, opacity, blend and visibility
 * included, the way the row is rendered) with the mapping values of everything under it, folded
 * with the marker itself. Pixels are deliberately absent: image edits are tracked by
 * the bake's pixel subscription, not by hashing. Zero when the marker resolves to nothing (the
 * "no bake possible" state, like the brush source's). A walk over the subtree, so not for per-texel
 * callers; asked per row at the render's stamp and the staleness test, on the main thread.
 *
 * The walk is remembered per (owner, marker) -- the answer of a redraw comes from the memo. The
 * stack it reads has no update signal, so the memo is dropped wholesale from
 * #BKE_paint_layers_tag_edited / #BKE_paint_layers_tag_value_edited, which every content edit goes
 * through, and before each render pass (#BKE_paint_layers_source_row_hash_memo_drop). An entry also
 * holds the row it was made from and the owning stack's ends, so an undo, a load or a re-order that
 * puts other memory under the same marker is made again.
 */
uint64_t BKE_paint_layers_source_row_content_hash(const Material &source, const bUUID &marker);

/**
 * Forget every remembered narrowed-row content hash
 * (#BKE_paint_layers_source_row_content_hash). Called by the stack's own tags
 * (#BKE_paint_layers_tag_edited / ..._tag_value_edited) and before each render pass, where the plan
 * reads the stack as it is now. Not a duty of editors or scripts. Main thread; cheap whether the
 * memo is full or empty.
 */
void BKE_paint_layers_source_row_hash_memo_drop();

/**
 * Whether \a layer reads \a source as its Material source: a row of the source kind naming
 * \a source, whatever its scope. The one test of "this Material row reads that material", for the
 * consumer walks and the update fan-out alike.
 */
bool BKE_paint_layers_material_row_reads(const MaterialPaintLayer &layer, const Material &source);

/**
 * What \a source supplies to every paint channel (#BKE_paint_material_source_resolve), remembered
 * against the node tree update signal so the generator and the CPU composite, which ask once per
 * row and channel, do not walk the source each time. The answer points into \a source's own node
 * trees and is only good for as long as they are not edited; it is made from the tree it is asked
 * of, so an evaluated copy never gets the original's pointers.
 */
std::shared_ptr<const MaterialSourceResolve> BKE_paint_layers_source_resolve(
    const Material &source);

/**
 * Whether the Principled BSDF that drives \a source's Material Output is reached through no more
 * than #SOURCE_GROUP_MAX_DEPTH nested groups: the condition for copying the source's graph into a
 * group of its own. Remembered with the resolve above.
 */
bool BKE_paint_layers_source_group_wrappable(const Material &source);

/**
 * Whether \a source's shader graph reads the object's active UVs (a Texture Coordinate, an unnamed
 * UV Map, or an Image Texture with an open Vector) in the root tree or in a group on the path to
 * its Principled BSDF, the levels the source group copies and maps. A reader inside a group beside
 * that path is shared as is and not counted. A Material row with no such reader has nothing for
 * its UV mapping to move. Memoized with the source's resolve, so it is cheap to ask on a redraw.
 */
bool BKE_paint_layers_source_reads_uv(const Material &source);

/** The most nested groups a source's graph is followed through to its Principled BSDF. */
inline constexpr int SOURCE_GROUP_MAX_DEPTH = 8;

/** Drop the remembered hash and resolve of \a ma, which is being freed. */
void BKE_paint_layers_source_material_hash_forget(const Material &ma);

/**
 * Release the heap buffers of every source-hash and source-resolve memo. The maps are function-static
 * and keep their capacity after the last entry is forgotten, which leaves "Not freed memory blocks"
 * at exit. Safe at any time: the memos refill on demand.
 */
void BKE_paint_layers_source_memo_free_all();

/**
 * Whether the colour \a channel (or, for the alpha channel, the coverage) of the Material row
 * \a row has to be rendered into a map: its source supplies it as a graph rather than as a plain
 * value or a plain Image Texture, which are shown as they are. A channel outside the material's
 * set needs nothing.
 */
bool BKE_paint_layers_material_channel_needs_render(const Material &ma,
                                                    const MaterialPaintLayer &row,
                                                    int channel);

/**
 * Whether the render that is about to start for \a row should make the map of \a channel: it needs
 * one, and the shader does not already show the channel live while nothing reads the map. A row
 * whose only channel without a live form is the Normal renders just that, the cost of an edit of a
 * Bump being one channel and not all of them. Called wherever the render's channels are chosen,
 * with the state the stamp (#BKE_paint_layers_material_bake_stamp_get) was made in.
 */
bool BKE_paint_layers_material_channel_render_wanted(const Material &ma,
                                                     const MaterialPaintLayer &row,
                                                     int channel);

/** Whether any channel of \a row needs a map (#BKE_paint_layers_material_channel_needs_render). */
bool BKE_paint_layers_material_row_needs_render(const Material &ma, const MaterialPaintLayer &row);

/**
 * Whether the Material row \a row has to be rendered now although the planner would not ask for
 * it: its source supplies a channel as a graph, the row's bake mode is not Never, and its maps are
 * missing or stale. The planner leaves an edited row and a row shown live in Auto to wait; a
 * consumer that reads the rendered maps ("Use Row Result") cannot.
 */
bool BKE_paint_layers_material_row_render_forced_wanted(const Material &ma,
                                                        const MaterialPaintLayer &row);

/**
 * Collect the markers of \a row, its corrections and mask items, and the rows inside it (a folder's
 * children) whose maps have to be rendered before they are read
 * (#BKE_paint_layers_material_row_render_forced_wanted). The row's own content is what its readers
 * render, so the rows beside it in the same list are not part of the walk. This is the one walk
 * every consumer of a row's result shares -- the "Use Row Result" job, the brush's layer source and
 * the narrowed row's forced render -- so the set they force cannot drift apart. \a r_markers is a
 * set for every caller: order is not significant, but duplicates are not removed here.
 */
void BKE_paint_layers_material_row_forced_collect(const Material &ma,
                                                  const MaterialPaintLayer &row,
                                                  Vector<bUUID> &r_markers);

/**
 * Whether the maps of the Material row \a layer no longer describe its source: it has none yet, the
 * source's content moved since the render started, or a texture the source reads was painted on.
 * Main thread only.
 */
bool BKE_paint_layers_material_row_stale(const Material &ma, const MaterialPaintLayer &layer);

/**
 * How a Material row's maps stand against their source, the one answer the RNA status property,
 * the #source_is_stale alias and the Outliner's warning slot read. RNA's enum values are these.
 */
enum PaintLayerSourceStatus {
  MA_PAINT_LAYER_SOURCE_STATUS_OK = 0,
  MA_PAINT_LAYER_SOURCE_STATUS_UPDATING = 1,
  MA_PAINT_LAYER_SOURCE_STATUS_STALE = 2,
  MA_PAINT_LAYER_SOURCE_STATUS_TOO_LARGE = 3,
  MA_PAINT_LAYER_SOURCE_STATUS_SOURCE_GONE = 4,
};

/**
 * The state of \a layer's maps against its source: the referenced row is gone, the canvas was
 * refused, a render is armed or running, the source moved on, or the maps are current. OK for a row
 * that does not read a material at all. Main thread only.
 */
PaintLayerSourceStatus BKE_paint_layers_material_source_status(const Material &ma,
                                                              const MaterialPaintLayer &layer);

/**
 * A short user-facing label for \a status, untranslated: the callers wrap it in IFACE_ (C++) or
 * read it already translated through RNA's `source_status_text`. Empty for OK, which has no
 * warning to show. This is the one table both the Outliner and the panel draw from.
 */
const char *BKE_paint_layers_material_source_status_text(PaintLayerSourceStatus status);

/**
 * Whether the editor should render the maps of the Material row \a layer now: it reads a material
 * that has a node tree, is not set to Never, is not hidden, its maps are missing or stale, and the
 * last render started from this very state did not just fail. Main thread only.
 *
 * The row being edited (the active one) is only due while its maps are wanted as a preview
 * (#BKE_paint_layers_material_row_preview_active); a row left behind with maps of preview quality
 * is due for the render at its own size.
 */
bool BKE_paint_layers_material_row_due(const Material &ma, const MaterialPaintLayer &layer);

/**
 * Whether the render of the Material row \a layer now is a preview: the row is being edited, its
 * graph is shown live in the shader (not Always, whose maps are what the row shows), and an Image
 * Editor shows the material's composite so its maps are wanted.
 */
bool BKE_paint_layers_material_row_preview_active(const Material &ma,
                                                  const MaterialPaintLayer &layer);

/** Whether the maps of the Material row \a layer are of preview quality (see #MaterialPaintLayerBake). */
bool BKE_paint_layers_material_row_is_preview(const MaterialPaintLayer &layer);

/**
 * The side the maps of the Material row \a layer are rendered at when it is not being edited: its
 * own bake size for a live row, or for a canvas row its Canvas Size (and, when that is Inherit, the
 * side the material's layers are created with -- 4096 by default). The bake's stored side is not
 * read back for a canvas row: it is what a render landed at, which would make Inherit keep the last
 * explicit size.
 */
int BKE_paint_layers_material_row_size(const Material &ma, const MaterialPaintLayer &layer);

/**
 * The side a preview of a row of \a final_size renders at: the material's preview setting, never
 * above \a final_size or the size layers of the material are created with, 16 pixels at the least.
 */
int BKE_paint_layers_preview_size_get(const Material &ma, int final_size);

/**
 * How long after the last edit of \a source the maps of the row that reads it are rendered when
 * \a consumer is edited through its active row, in seconds: the material's delay, or zero when it
 * syncs immediately or the edit is not made through the active row (the editor's short pause
 * applies).
 */
float BKE_paint_layers_source_edit_delay(const Material &consumer, const Material &source);

/** Whether an Image Editor shows the composite of \a ma, as the editor last found at an update.
 * Also true when the user's Preview Cache Only (#MA_PAINT_PREVIEW_CACHE_ONLY) is set, since a
 * cache-only material wants the same things the on-screen mark asks for. */
bool BKE_paint_layers_preview_wanted(const Material &ma);
void BKE_paint_layers_preview_wanted_set(Material &ma, bool wanted);

/**
 * The user's "Preview Cache Only" (#MA_PAINT_PREVIEW_CACHE_ONLY, saved with the file): Material
 * rows show the maps rendered from their sources and never the sources' graphs live, the way an
 * Always row always does. Not to be confused with a row's own bake mode, which this rides over:
 * an Always row already shows its maps, and a Never row keeps its live graph -- the bit decides
 * only for the rows left to the modes in between.
 */
bool BKE_paint_layers_preview_cache_only_get(const Material &ma);
/** The setter of #BKE_paint_layers_preview_cache_only_get; the caller tags the depsgraph. */
void BKE_paint_layers_preview_cache_only_set(Material &ma, bool cache_only);

/** Print the state that decides whether the render of the Material row \a layer is due. */
void BKE_paint_layers_material_row_log(const Material &ma,
                                       const MaterialPaintLayer &layer,
                                       const char *event);

/**
 * The hashes a render of \a layer starts from: the structural one and the source's content hash,
 * low word first. Handed back to #BKE_paint_layers_material_bake_land when the render ends.
 */
void BKE_paint_layers_material_bake_stamp_get(const Material &ma,
                                              const MaterialPaintLayer &layer,
                                              uint32_t r_hash[2],
                                              uint32_t r_source_hash[2]);

/**
 * Hand the maps of a render about to start to the Material row \a layer: one image per entry of
 * \a channels (an alpha entry becomes the row's coverage), every other channel's map is let go, a
 * coverage the render does not hand a map for is let go too. The structural hash is stamped and
 * the pixel subscription started now, so the generator wires the new maps in while they render and
 * an edit made during the render is seen after it. The source hash waits for
 * #BKE_paint_layers_material_bake_land.
 *
 * \a size_y is the height the maps were made at, or zero for the square \a size (every row but a
 * canvas Material row keeps square maps). It is recorded beside the size so the readers of the
 * maps and the status line know the canvas the row holds.
 */
void BKE_paint_layers_material_bake_apply(Main &bmain,
                                          Material &ma,
                                          MaterialPaintLayer &layer,
                                          int size,
                                          Span<int> channels,
                                          Span<Image *> images,
                                          int size_y = 0);

/**
 * Render the maps a Material row narrowed to one source row (#MA_PAINT_LAYER_MATERIAL_SCOPE_ROW)
 * shows, here and now on the main thread: each channel of the owner's set that needs a render is
 * the referenced row's content rendered by #BKE_paint_layers_bake_render_node into the row's own
 * maps, which are reused the way a planner bake reuses them. A folder reads as the composite of
 * its children; a leaf as its own result. Nothing renders live from the source, so the row always
 * has this one function between its description and its pixels.
 *
 * The render is synchronous, like a planner bake of a light row, and there is no job form of it:
 * the maps are minted and written in \a bmain as the render goes (#bake_service_image and the
 * writers it feeds), which only the main thread may do, so a caller's \a blocking wish has no way
 * to be honored here. The canvas is the row's own (#BKE_paint_layers_material_canvas_size), and a
 * canvas longer than the ceiling (#BKE_paint_layers_material_canvas_max_side) is refused rather
 * than clamped -- the status line says the canvas is too large, and no render is started; the
 * refusal is remembered as a failure, not retried by every update. A source row holding a
 * generator that needs a surface is refused too (the same refusal
 * #BKE_paint_layers_bake_render_node gives), and a marker that resolves to nothing is remembered
 * as a failure as well. The row must be due (#BKE_paint_layers_material_row_due); the caller
 * decides that.
 *
 * The alpha a correction of the row lays over the maps is the content alpha of what it corrects,
 * not a mask of its own: the render is the referenced row as it looks there, its mask and its
 * opacity folded in.
 *
 * \return whether any channel was rendered.
 */
bool BKE_paint_layers_material_bake_render_row(Main &bmain, Material &ma, MaterialPaintLayer &row);

/** The width and the height of one canvas Material row's canvas, in pixels. */
struct PaintLayerCanvasSize {
  int width = 0;
  int height = 0;
};

/**
 * The canvas \a row's maps are made at, as the row asked for it: the long side is the row's size
 * (#BKE_paint_layers_material_row_size), the aspect decides the other side -- the source's own
 * ratio for a narrowed row (the referenced row's content dimensions, scaled to that long side), a
 * square, or the explicit width and height. A FULL row's canvas is always the source material's
 * square one: its render still goes through the square job path, so no other shape is named here.
 * The answer comes back as it was asked, without the ceiling applied: the render paths check it
 * against #BKE_paint_layers_material_canvas_max_side and refuse a canvas that exceeds it, and the
 * status line says so.
 */
PaintLayerCanvasSize BKE_paint_layers_material_canvas_size(const Material &ma,
                                                           const MaterialPaintLayer &row);

/**
 * The one ceiling of a canvas Material row's canvas, in pixels on the longest side. A render
 * beyond it is refused with the canvas-too-large status, not clamped; every consumer reads the
 * limit through here, so raising it is a change in one place. It stays bounded because the canvas
 * render of a narrowed row runs on the main thread: raise it only together with moving that render
 * to the job path.
 */
int BKE_paint_layers_material_canvas_max_side();

/**
 * The Canvas Size ladder a row is offered, ascending: 0 is Inherit, then the sides the ceiling
 * covers. This is the one list the RNA enum, the Outliner's size-cycle operator and any future
 * control read; the identifiers stay in RNA, the numbers do not.
 */
Span<int> BKE_paint_layers_material_canvas_size_presets();

/**
 * Whether \a row's canvas is longer than #BKE_paint_layers_material_canvas_max_side, and so is
 * refused by the render rather than clamped. False for a row that is no canvas row.
 */
bool BKE_paint_layers_material_canvas_refused(const Material &ma, const MaterialPaintLayer &row);

/**
 * A render for the Material row \a marker ended, started from \a hash / \a source_hash. Landed,
 * the row takes \a source_hash as what its pixels reflect (unless the row itself changed
 * meanwhile, and then they are not its own). Not landed (cancelled, failed), the state is
 * remembered so the same render is not started again by every scene update.
 *
 * \a preview_side is the side the render was a preview at, or zero for a render at the row's own
 * size: the maps of the row are of preview quality until one at its own size lands.
 *
 * \return whether the row took the maps.
 */
bool BKE_paint_layers_material_bake_land(Material &ma,
                                         const bUUID &marker,
                                         const uint32_t hash[2],
                                         const uint32_t source_hash[2],
                                         bool landed,
                                         int preview_side = 0);

/** Forget that the last render of \a layer failed and mark its maps stale: it is rendered again. */
void BKE_paint_layers_material_bake_retry(Material &ma, MaterialPaintLayer &layer);

/** \} */

/**
 * The Base Color \a layer shows: the value of its Base-Color channel record, which is where a Fill's
 * colour lives (a Layer row keeps every channel, Base Color included, in records). Zero when the row
 * has no Base-Color record.
 *
 * The one reader of the Base-Color constant for code that has only the row, not a channel index --
 * the Outliner swatch and the RNA `fill_color` property.
 */
void BKE_paint_layers_base_color_get(const MaterialPaintLayer &layer, float r_color[4]);

/**
 * Whether the Base Color #BKE_paint_layers_base_color_get reads is live: the row's Base-Color record
 * exists and is ENABLED. The UI asks this before drawing a colour control that would stand for a
 * channel the row no longer paints with.
 */
bool BKE_paint_layers_base_color_active(const MaterialPaintLayer &layer);

/**
 * Add a filter correction to \a owner (a layer or a folder): it changes the colour the row has
 * built so far in every channel the row takes part in, apart from Normal, and owns no map.
 * \return The new correction, or null when \a owner is not in the stack or \a filter is unknown.
 */
MaterialPaintLayer *BKE_paint_layers_filter_add(Material &ma,
                                                MaterialPaintLayer *owner,
                                                eMaterialPaintLayerFilter filter,
                                                const char *name = nullptr);

/**
 * Add a mask correction to \a layer that lays the grey of what the material \a source shows: the
 * mean of its Base Color (its plain value or texture, or the map its graph is rendered into), with
 * the colour's own alpha and the source's plain transparency as the weight. It owns no channel
 * records. A source whose transparency is a map lays nothing yet. The row needs a base mask first,
 * as for any mask correction.
 * \return The new item, or null when \a layer has no base mask, is not in the stack, \a source is
 * null, or it is the material itself or already reads it (a cycle).
 */
MaterialPaintLayer *BKE_paint_layers_mask_material_add(Material &ma,
                                                       MaterialPaintLayer *layer,
                                                       const char *name,
                                                       Material *source);

/**
 * Add a filter to the mask of \a layer, over the items already there: it changes the coverage built
 * so far (`M = lerp(M, f(M), opacity)`), owns no map or grey, and works in no channel. The row needs
 * a base mask first, as for any mask correction. A transform effect (#MA_PAINT_LAYER_FILTER_TRANSFORM
 * or #MA_PAINT_LAYER_FILTER_MIRROR) is accepted too: it moves the coverage built so far, in UV.
 * \return The new item, or null when \a layer has no base mask, is not in the stack, or \a filter is
 * unknown.
 */
MaterialPaintLayer *BKE_paint_layers_mask_filter_add(Material &ma,
                                                     MaterialPaintLayer *layer,
                                                     eMaterialPaintLayerFilter filter,
                                                     const char *name = nullptr);

/** Why a row of a layered material behaves differently than its settings suggest. */
enum class PaintLayersIssueCode : int8_t {
  /**
   * A Fill correction that carries the Normal channel while it holds no map in it. A flat value is
   * not a tangent normal, so the generator and the CPU composite both skip the correction in that
   * channel.
   */
  FillCorrectionOnNormal = 0,
  /**
   * A folder carrying a map of its own. A folder takes part in a channel through its children (and
   * its corrections), so a map on the folder itself is ignored; a record without a map is fine, it
   * carries the pair's settings.
   */
  FolderHasMaps = 1,
  /**
   * A row that is not a folder yet holds children. Only a folder takes part through its children,
   * so the stray nesting is ignored; this catches a malformed file or an edit made around the API.
   */
  NonFolderHasChildren = 2,
  /**
   * A row whose kind this build does not know, or that sits in a role its kind does not allow (a
   * folder as a correction). Such a row is skipped; this catches a file written by a build with
   * more kinds, or an edit made around the API.
   */
  KindNotAllowed = 3,
  /**
   * An enabled map-coverage mask item (Color ID, UV Island) without a map. The operator still takes
   * part and matches nothing (`match = 0`), so a whole mask can disappear with no visible reason;
   * this says why.
   */
  MapCoverageMissingMap = 4,
  /**
   * An enabled Fill row or Fill correction while Base Color is outside the material's channel set.
   * A Fill's colour lives in its Base Color record, and a channel outside the set takes part
   * nowhere, so the row's flat colour has nowhere to go. This says why instead of leaving a silent
   * no-op; the row may still take part through other channels that carry maps or values.
   */
  FillWithoutBaseColor = 5,
  /**
   * A row names an Anchor Point that cannot give it a slice: the point is gone, is built after the
   * reader, sits in a list the reader cannot read from its row, forms a loop, or the slice cannot
   * be baked. The row takes part nowhere; the text says which rule failed.
   */
  AnchorPointInvalid = 6,
};

/** One entry #BKE_paint_layers_issues_get reports. */
struct PaintLayersIssue {
  /** The layer the issue is about. */
  bUUID layer = {};
  /** The correction the issue is about, or nil when it is about the layer itself. */
  bUUID correction = {};
  /** The channel the issue is about, an #eMaterialPaintChannel. */
  int channel = 0;
  PaintLayersIssueCode code = PaintLayersIssueCode::FillCorrectionOnNormal;
  /** A human-readable description. Static storage; never freed by the caller. */
  const char *text = nullptr;
};

/**
 * Collect the description problems that would otherwise be silent: a row whose settings cannot do
 * anything where the user put it.
 *
 * The generator and the CPU composite skip such a row (they always agree on which), and this list
 * is how a UI is meant to say why. It is computed from the description alone, never from a graph,
 * so it is cheap enough to call wherever a row is drawn.
 */
void BKE_paint_layers_issues_get(const Material &ma, Vector<PaintLayersIssue> &r_issues);

/** Set the fill color of \a layer, the constant a Fill shows; creates its Base-Color record on demand. */
bool BKE_paint_layers_set_fill_color(Material &ma, MaterialPaintLayer *layer, const float color[4]);

/** \} */

/* -------------------------------------------------------------------- */
/** \name Painting lock
 * \{ */

/** Whether \a layer is protected from painting (#MA_PAINT_LAYER_LOCKED). */
bool BKE_paint_layers_is_locked(const MaterialPaintLayer &layer);

/**
 * Set or clear the painting lock of \a layer.
 *
 * The lock changes no pixel, no value the stack is evaluated with and no topology, so it only tags
 * the material for a redraw: the paint target answers it on the next resolve. A row of another
 * material is refused.
 */
bool BKE_paint_layers_set_locked(Material &ma, MaterialPaintLayer *layer, bool locked);

/**
 * The row that keeps \a row from being painted because it is locked: \a row itself, the stack row a
 * mask item or correction hangs on, or one of that row's parent folders. Null when nothing locks it.
 * \a r_reason, when given, names where the lock sits, so a report never re-walks the chain.
 */
const MaterialPaintLayer *BKE_paint_layers_lock_blocker(
    const Material &ma,
    const MaterialPaintLayer &row,
    PaintLayersBlockerPlace *r_reason = nullptr);

/**
 * The row that silences \a row because its visibility is switched off (#MA_PAINT_LAYER_ENABLED):
 * \a row itself, the stack row a mask item or correction hangs on, or one of that row's parent
 * folders. Null when the whole chain shows. \a r_reason, when given, names where the switch sits,
 * so a report never re-walks the chain.
 *
 * A stroke into a hidden row paints a map the render never sees, so the paint tools refuse it the
 * way they refuse a locked one (see #BKE_paint_layers_lock_blocker).
 *
 * A mask item's own switch is the exception: for the item itself this still answers Self, but
 * #BKE_paint_layers_target_resolve does not refuse it; the item stays the stroke target and only
 * refuses softly through #BKE_paint_layers_target_is_live. A caller deciding whether a stroke may
 * start reads the target status, not this answer alone.
 *
 * A correction (role #MA_PAINT_LAYER_ROLE_EFFECT) carries its own switch like a row. A row that
 * takes no stroke anyway (a filter), and a Fill correction in Mask mode, keep their
 * RowTakesNoStrokes answer from the target resolve.
 */
const MaterialPaintLayer *BKE_paint_layers_hidden_blocker(
    const Material &ma,
    const MaterialPaintLayer &row,
    PaintLayersBlockerPlace *r_reason = nullptr);

/** \} */

/* -------------------------------------------------------------------- */
/** \name Values the stack is evaluated with
 * \{ */

/**
 * The opacity \a layer blends by: its own opacity, or zero while the row is switched off.
 *
 * The one reader of "how much does this row show", for every evaluator of the description.
 */
float BKE_paint_layers_effective_opacity(const MaterialPaintLayer &layer);

/**
 * #BKE_paint_layers_effective_opacity scaled by \a channel's own opacity; the row's alone when it
 * has no record for \a channel. What every evaluator uses for a channel's stack.
 */
float BKE_paint_layers_channel_opacity_effective(const MaterialPaintLayer &layer, int channel);

/**
 * The blend \a layer is laid with in \a channel: the channel's own override, or the row's blend
 * while it inherits. What every evaluator uses for a channel's stack.
 */
int BKE_paint_layers_channel_blend_effective(const MaterialPaintLayer &layer, int channel);

/**
 * Whether the row's Normal channel is set to Replace: the upper normal covers the lower one with a
 * plain Mix instead of the Normal Combine.
 */
bool BKE_paint_layers_normal_replace(const MaterialPaintLayer &layer);

/**
 * The value \a channel's stack starts from, before any row is laid over it: the shader-space RGBA
 * a CPU composite must initialise its buffer to.
 *
 * The values are the channel's neutral default -- what the Principled BSDF shows where nothing
 * covers it -- and the alpha is used only where a channel has one. Every evaluator reads this one
 * table, or a partially covered row would fade towards different values in each of them.
 */
void BKE_paint_layers_channel_bottom_color(eMaterialPaintChannel channel, float r_color[4]);

/**
 * As #BKE_paint_layers_channel_bottom_color, but with the RGBA a *display* composite starts from:
 * the fourth component is the channel's coverage, zero until a row covers a texel, for the channels
 * that track a content alpha or a blend-independent coverage (Normal). The RGB is unchanged, and the
 * map/bake paths keep the plain bottom (see #BKE_paint_layers_channel_bottom_color).
 *
 * Only a viewer that shows the transparency checker reads this; a bake or an export must not start
 * from a transparent bottom, or its uncovered texels would differ from what the material renders.
 */
void BKE_paint_layers_channel_display_bottom_color(eMaterialPaintChannel channel,
                                                   float r_color[4]);

/**
 * Append every image a layered material of \a bmain holds a map in -- a row's, a correction's or a
 * mask item's -- to \a r_images, once each.
 */
void BKE_paint_layers_maps_collect(const Main &bmain, Vector<Image *> &r_images);

/**
 * Append every bake-cache image of a layered material to \a r_images, once each. The file keeps no
 * bake pixels and the first plan after a load bakes the rows again (see the read-time hash clear),
 * so these maps are a regeneratable cache: never offered to the user for saving.
 */
void BKE_paint_layers_bake_cache_maps_collect(const Main &bmain, Vector<Image *> &r_images);

/**
 * Append the UDIM tiles \a ma's stack covers to \a r_tiles, sorted, once each: the union of the
 * tiles its maps hold, with 1001 standing in for a map that is not tiled at all. A consumer that
 * works the stack tile by tile -- a material row's bake, an export -- walks exactly this list, so
 * its result matches what the composite reads back per tile.
 */
void BKE_paint_layers_stack_tiles_collect(const Material &ma, Vector<int> &r_tiles);

/**
 * Whether \a tiles (from #BKE_paint_layers_stack_tiles_collect) name more than the base square, so
 * a map written for them has to be tiled. One place for the test, so the bake job and the material
 * bake cannot disagree on it.
 */
inline bool BKE_paint_layers_stack_is_tiled(const Span<int> tiles)
{
  return tiles.size() > 1 || (!tiles.is_empty() && tiles.first() != PAINT_TILE_NUMBER_BASE);
}

/**
 * Collect the images of \a bmain a file write owns the pixels of into \a r_images, once each: the
 * bake caches #BKE_paint_layers_bake_cache_maps_collect names, every map an owned layer slot holds
 * that #BKE_paint_layers_pack_maps can embed -- an editable one, generated or an assigned file -- and
 * every channel image of a frozen snapshot. These are the images the save prompt and its disk write
 * skip, because their edits belong to the project. A map a linked library holds is not editable, so
 * it stays out and keeps the usual save prompt.
 */
void BKE_paint_layers_internal_images_collect(const Main &bmain, Set<const Image *> &r_images);

/**
 * Pack the maps of every layered material of \a bmain, so a written file reopens with its pixels.
 *
 * A generated map's pixels exist only in the buffer, and painting moves an assigned file map's
 * pixels away from the file on disk: both are embedded here, or the edits would be lost with the
 * project, and a layered material's maps always reopen complete. A frozen snapshot's channel images
 * have no rebuild path at all, so they are embedded even when they are not dirty; one already packed
 * unchanged is left alone. A map already current with the file (or with its disk file) is left alone,
 * so the cost follows what changed, not what exists. Packing turns it into a packed file-source
 * image.
 *
 * \param for_autosave: write into the images' auto-save packed files instead, which leaves the
 * session's images as they are (auto-save and session recovery); for ordinary maps, only generated
 * maps the image editor's own auto-save flush did not cover are handled.
 * \return The number of maps packed. A map that could not be packed is reported to \a reports.
 */
int BKE_paint_layers_pack_maps(const Main &bmain, bool for_autosave, ReportList *reports);

/** \} */

/* -------------------------------------------------------------------- */
/** \name Bake
 *
 * A baked row is a cache of its live subtree: the description plus its live maps stay what the row
 * is, and the bake is read instead of them only while it is valid. The planner re-bakes a row whose
 * stored hash no longer matches, synchronously for a light one and on a worker for a heavy one.
 * \{ */

/** The bake mode of \a layer, an #eMaterialPaintLayerBakeMode (AUTO when nothing is baked). */
int BKE_paint_layers_bake_mode_get(const MaterialPaintLayer &layer);

/** Set the bake mode of \a layer, allocating its bake cache if needed. */
bool BKE_paint_layers_bake_mode_set(Material &ma, MaterialPaintLayer &layer, int mode);

/** The square side \a layer's maps are baked at, or 0 when nothing is baked. */
int BKE_paint_layers_bake_size_get(const MaterialPaintLayer &layer);

/** Set the square side \a layer's maps are baked at, invalidating any stored bake. */
bool BKE_paint_layers_bake_size_set(Material &ma, MaterialPaintLayer &layer, int size);

/** Mark \a layer's bake stale so the planner re-bakes it; allocates the cache if needed. */
void BKE_paint_layers_bake_request(MaterialPaintLayer &layer);

/** Drop \a layer's bake cache and mark the generated tree stale. */
bool BKE_paint_layers_bake_clear(Material &ma, MaterialPaintLayer &layer);

/** Whether a value edit or a pixel change left some row of \a ma waiting to be re-baked. */
bool BKE_paint_layers_bake_stale_get(const Material &ma);
/** Clear \a ma's pending-bake mark; the planner calls this once the queue is drained. */
void BKE_paint_layers_bake_stale_clear(Material &ma);

/**
 * Whether the editor has a bake outstanding for \a ma right now: a debounce timer armed after an
 * edit, or a bake job started and not finished. BKE cannot see `wmJob` state, so this is the
 * editor's hand-off, set and cleared by the editor's scheduling code alone, never derived here.
 */
bool BKE_paint_layers_bake_scheduled_get(const Material &ma);
/** Set or clear \a ma's outstanding-bake mark; see #BKE_paint_layers_bake_scheduled_get. */
void BKE_paint_layers_bake_scheduled_set(Material &ma, bool scheduled);

/**
 * Set by the editor's stroke code for the lifetime of a paint or sculpt stroke -- the same lifetime
 * #Paint::runtime->stroke_active has. The bake planner works from a material alone and cannot reach
 * the active Paint, so the stroke state is handed over here. While set, a row that carries a
 * CPU-computed effect and is stale by pixels only stays deferred: the stroke keeps it live instead
 * of recomputing the whole effect on the main thread at every dab, and the plan bakes it once when
 * the stroke is over, even while the active marker stays inside the row. Runtime only, never saved.
 *
 * The flag is one for the whole process: shared by every stroke kind, every window and every
 * material, which presumes one stroke at a time -- a deliberate simplification. #PaintStroke::done
 * and the #PaintStroke destructor clear it, and replacing the file resets it.
 */
void BKE_paint_layers_bake_stroke_active_set(bool active);
bool BKE_paint_layers_bake_stroke_active_get();

/**
 * Hand the planner the state of a handle drag on \a material_uid (a Transform or Mirror center in
 * Decal space). While it lasts, the bake of a row with a Decal effect is rendered at a reduced size
 * instead of the canvas, since it is redone at every step; ending it tags the material so the full
 * bake follows once. Runtime only; an end that never arrives expires on its own. \a bmain names the
 * material to tag, so the release does not walk `G_MAIN` from this module.
 */
void BKE_paint_layers_bake_drag_set(Main &bmain, uint32_t material_uid, bool active);

/** Whether a handle drag (see #BKE_paint_layers_bake_drag_set) is running on \a material_uid. */
bool BKE_paint_layers_bake_drag_is_active(uint32_t material_uid);

/** Forget every drag mark and the reduced rows they owe, when the file is replaced or closed. */
void BKE_paint_layers_bake_drag_clear_all();

/**
 * Append every layered material of \a bmain that has a Material row reading \a source, once each.
 *
 * The render of a row is keyed on the row, not on its source, so an edit of the source reaches the
 * editor as an edit of \a source alone; this is the list of materials whose renders it concerns.
 * Localized and evaluated copies are skipped: they share the original's description.
 */
void BKE_paint_layers_source_material_consumers(Main &bmain,
                                                const Material &source,
                                                Vector<Material *> &r_consumers);

/**
 * Whether \a consumer has a Material row that follows its source by itself
 * (#MA_PAINT_LAYER_SOURCE_REFRESH_AUTO) and reads \a source: the only consumers the update
 * fan-out should arm a re-render for. A row that follows its source manually is left to the
 * Update Now button, whatever the source does.
 */
bool BKE_paint_layers_source_material_has_auto_consumer(const Material &consumer,
                                                        const Material &source);

/**
 * Whether \a ma has a render nobody has started yet: a heavy row without a valid bake
 * (#BKE_paint_layers_bake_heavy_pending) or a Material row whose maps are due
 * (#BKE_paint_layers_material_row_due).
 */
bool BKE_paint_layers_bake_outstanding(const Material &ma);

/**
 * Whether \a ma's baked result (the maps the stack reads, the Image Editor's composite, exported
 * passes) is not the one its current description would produce: a pending value or pixel edit, a
 * render nobody has started (#BKE_paint_layers_bake_outstanding), or the editor's own mark of a
 * timer armed or a job running (#BKE_paint_layers_bake_scheduled_get).
 *
 * This is the BKE half of "is the result fresh": it cannot see a job the editor has not yet
 * marked, so a caller that has a window manager should ask `ED_paint_layers_stale_or_pending`.
 */
bool BKE_paint_layers_is_stale(const Material &ma);

/** What a caller that wants a baked result should do about a stale one. */
enum class PaintLayersBakeGateAction {
  /** Nothing is stale, or nothing can be done about it here (headless): go ahead now. */
  Proceed,
  /** `invoke` reached a stale result: wait for the bake (go modal) and ask again. */
  Wait,
  /** `exec` or an RNA function reached a stale result and cannot wait: report and stop. */
  Refuse,
};

/**
 * The one rule every consumer of a baked result shares, from three things it knows about itself:
 * whether the result it read is \a stale, whether it was reached through `invoke` (a person, who
 * can wait a moment) rather than `exec` or an RNA function (a script, which cannot), and whether
 * it runs \a headless (no window manager). Headless always proceeds: there is no timer, no job and
 * no modal loop that would ever make the result fresh, so refusing it would only be a false
 * refusal.
 */
PaintLayersBakeGateAction BKE_paint_layers_bake_gate_decide(bool stale,
                                                            bool is_invoke,
                                                            bool headless);

/**
 * Hash of the subtree and parameters \a layer's bake depends on, the validity key: two 32-bit
 * words, low first. Pixel edits are not visible here; they arrive through the partial-update
 * subscription and settle as a re-bake of the changed rectangle.
 *
 * A row carrying a CPU-computed effect bakes its content alone, so its own mask, its opacity and
 * its channel opacities are absent from this hash: an edit of them leaves the cache current.
 */
void BKE_paint_layers_bake_hash(const Material &ma,
                                const MaterialPaintLayer &layer,
                                uint32_t r_hash[2]);

/**
 * The hash of \a layer as a whole row, the key a reader of the row's finished picture follows: its
 * mask, its opacity, its blend, its visibility and its per-channel settings are inside the result,
 * the way a child of another row's bake holds them. #BKE_paint_layers_bake_hash is the row's own
 * cache key, which leaves those live when the row bakes its content alone, so it cannot answer for
 * a reader that shows the row whole -- the narrowed Material row's source, the brush's row source.
 * A Material row combines both halves: its source, size and channel set (the structural hash) with
 * its own corrections, mask and live factors. Pixels are absent here; they are the subscription's
 * business.
 */
uint64_t BKE_paint_layers_bake_hash_row_whole(const Material &ma,
                                              const MaterialPaintLayer &layer);

/**
 * What a bake of a row holds, the one question the hash, the subscription, the render, the
 * substitution and the graph all ask, so they cannot disagree about it. The semantics of the
 * content answer are #paint_layer_row_bakes_content's.
 */
enum class PaintLayerBakeScope {
  /** The row's own bake of the whole row as it looks, its mask and its opacity included. */
  WholeRow,
  /** The row's own bake of its content alone: its mask and its opacity stay live over the map. */
  ContentOnly,
  /** A child inside the parent's bake: its mask is part of the picture the cache holds. */
  Child,
};

/**
 * Every map \a layer's bake reads: its own channel maps and those of its corrections, mask items
 * and children. A Material row reads the images of its source's node trees when its own bake is
 * the question (\a scope not #PaintLayerBakeScope::Child), the maps it shows when it is a child of
 * the row being baked, and -- narrowed to one stack row -- every map a whole-row render of the
 * referenced row reads (its channels, its corrections, its mask and its children, its own bake maps
 * among them), so a stroke into any of them reaches the row's maps.
 *
 * Shared with consumers that cache a render of the row outside the planner, so a pixel edit marks
 * their cache stale exactly as it would the row's own bake.
 *
 * \a scope says what the bake the maps are collected for holds: a content bake renders none of its
 * own mask, so the mask's maps are no source of that bake and are not collected. A child keeps its
 * mask as a source either way -- the parent's cache is a picture of the stack as it looks.
 */
void BKE_paint_layers_bake_collect_source_images(const Material &ma,
                                                 const MaterialPaintLayer &layer,
                                                 Vector<Image *> &r_images,
                                                 PaintLayerBakeScope scope =
                                                     PaintLayerBakeScope::WholeRow);

/**
 * Every map a whole-row render of \a row reads: its channels, its corrections, its mask items and
 * its children, and the maps its own bake holds -- the picture a reader of the row shows. The set
 * the brush's row source watches, and the one a narrowed Material row's source subscription
 * collects: #BKE_paint_layers_bake_collect_source_images leaves a Material row's own mask and
 * corrections out, as they are live over its cache, and a whole-row reader has no live layer to lay
 * them over the maps it reads.
 */
void BKE_paint_layers_bake_collect_row_tree_images(const Material &ma,
                                                   const MaterialPaintLayer &row,
                                                   Vector<Image *> &r_images);

/**
 * Why a row standing in for Object or Generated Gradient geometry cannot be baked for the objects
 * of the current scene and view layer. Such a row reads the geometry of the object it is shaded on,
 * so its cache describes one object: it stays live until every object the material is shaded on can
 * supply a surface, and the reason below is what the Bake panel shows beside it.
 */
enum ePaintLayersBakeObjectIssue {
  /** The row can be baked, or its subtree reads no object geometry at all. */
  PAINT_LAYERS_BAKE_OBJECTS_OK = 0,
  /** No scene and view layer were handed to the plan, so no object can be found. */
  PAINT_LAYERS_BAKE_OBJECTS_NO_CONTEXT,
  /** No mesh object of the view layer is shaded with the material. */
  PAINT_LAYERS_BAKE_OBJECTS_NO_OBJECT,
  /** An object of the material has no mesh to shade. */
  PAINT_LAYERS_BAKE_OBJECTS_NO_MESH,
  /** An object of the material has no UV map a surface could be rasterized over. */
  PAINT_LAYERS_BAKE_OBJECTS_NO_UV,
  /** The row has no canvas size to bake at yet (no map and no content dimensions). */
  PAINT_LAYERS_BAKE_OBJECTS_NO_SIZE,
  /** More objects of the material than one bake serves. */
  PAINT_LAYERS_BAKE_OBJECTS_TOO_MANY,
  /**
   * The cache would pass the 4096 side cap of a non-UV row (the largest surface the bake
   * rasterizes). The Bake panel says so and points at #BKE_paint_layers_bake_size_set.
   */
  PAINT_LAYERS_BAKE_OBJECTS_TOO_LARGE,
  /** The material's Object/Generated caches would pass the 2 GiB budget. */
  PAINT_LAYERS_BAKE_OBJECTS_OVER_BUDGET,
  /** An object's geometry changes over time: a time-dependent modifier, shape keys, or drivers. */
  PAINT_LAYERS_BAKE_OBJECTS_ANIMATED,
  /**
   * A row that folds a projection could not be given a block of UDIM tiles per object: the UVs of
   * an object span more than 10 tile columns, the objects together need more than 100 tiles, or a
   * UV lies outside the UDIM grid.
   */
  PAINT_LAYERS_BAKE_OBJECTS_TILES,
};

/**
 * Why \a layer's Object/Generated bake is not running, last read by the planner: one of
 * #ePaintLayersBakeObjectIssue. #PAINT_LAYERS_BAKE_OBJECTS_OK for a row that needs no surface.
 */
int BKE_paint_layers_bake_object_issue_get(const Material &ma, const MaterialPaintLayer &layer);

/**
 * Composite \a layer's subtree for \a channel the way a bake of it would: the isolated-group model
 * -- the straight colour, the content alpha in its fourth component and the coverage it lays by --
 * into \a size x \a size buffers (or \a size x \a out_height, for a canvas of another shape). The
 * planner and the generator's substitution read this one function's result, so a baked map means
 * one thing. Source maps are composited at their own resolution and nearest-sampled to \a size.
 *
 * A row carrying a CPU-computed effect (#paint_layer_row_bakes_content) is rendered as its content
 * alone: neither its mask nor its opacity is folded in, and the coverage that comes back is the
 * content's own. The substitution then lays the mask and the opacity live over the map, so an edit
 * of either re-bakes nothing.
 *
 * \param dst_rect: (x0, y0, x1, y1) in result pixels; when given only that rectangle is computed
 * and written, which is how a partial re-bake touches one changed tile.
 * \param whole_row: render the row as it looks, its mask and its opacity folded in, even when it
 * carries a CPU-computed effect. For a caller that wants the picture and has no live layer to lay
 * the mask over it (the row result); never for a map a substitution reads.
 * \param surface: the UV-to-object-space surface of the object the bake is for. A subtree holding
 * an Object or Generated Gradient needs it -- the render reads the coordinate of each texel's
 * surface point -- and is refused without one: the texel's own UV is the approximate preview, not
 * a bake.
 * \param context: the object a projected row of the subtree reads its surface from, and the UDIM
 * tile the render is of. The row's maps are read at that tile, so a caller that renders the stack
 * tile by tile gets each tile's own pixels; an unset tile resolves through the surface, then the
 * object (see #BKE_paint_layers_tile_resolve).
 * \param out_height: the height of the result, or zero for the square \a size. A canvas Material
 * row with a non-square canvas hands its canvas height here: the buffers it passes are
 * \a size x \a out_height, and the stack is nearest-sampled onto that canvas instead of a square.
 * \return false when the row has nothing to render in \a channel.
 */
bool BKE_paint_layers_bake_render_node(
    const Material &ma,
    const MaterialPaintLayer &layer,
    int channel,
    int size,
    float *r_color_rgba,
    float *r_coverage_gray,
    const int *dst_rect = nullptr,
    const std::shared_ptr<const PaintMaterialCompositeSurface> &surface = nullptr,
    const PaintLayerTileContext &context = {},
    bool whole_row = false,
    int out_height = 0);

/**
 * The stored pixel dimensions of \a layer's content in \a channel, the size a bake defaults to and
 * the scale a bake band's rectangle is carried through. For a tiled stack this is the canvas of the
 * context's tile: every tile of one image shares the resolution, and the row's maps are read on
 * that tile.
 *
 * A cropped or ATLAS row answers with its stored map's, or atlas', own size rather than with the
 * logical canvas the crop is part of: it is the map's buffers this is about. The bake render's
 * canvas is the logical one and is chosen from the content regions instead
 * (#BKE_paint_layers_content_regions_get).
 */
bool BKE_paint_layers_row_dimensions(const Material &ma,
                                     const MaterialPaintLayer &layer,
                                     int channel,
                                     int &r_width,
                                     int &r_height,
                                     const PaintLayerTileContext &context = {});

/**
 * Whether \a layer's stored bake can stand in for its live subtree right now: a bake exists, its
 * stored hash matches #BKE_paint_layers_bake_hash and the runtime subscription has reported no
 * change to the source maps since the bake. The subscription is runtime-only: a freshly loaded file
 * has none, which is why a load clears every stored hash and the first plan re-bakes.
 */
bool BKE_paint_layers_bake_is_valid(const Material &ma, const MaterialPaintLayer &layer);

/**
 * Stamp \a layer's bake hash from its description and start the pixel-edit subscription, after its
 * maps were filled. This is what makes #paint_layer_row_substituted take the row.
 */
void BKE_paint_layers_bake_finalize(Material &ma, MaterialPaintLayer &layer);

/**
 * Whether \a layer must stay live for bake reasons: a UV mapping applies to it or anything inside
 * it (a bake would freeze the slider values), or a row inside it has an object mask (the choice is
 * made in the shader, after every shared cache). The row's own object mask does not block.
 */
bool BKE_paint_layers_bake_blocked(const Material &ma, const MaterialPaintLayer &layer);

/**
 * Whether \a layer must stay live right now rather than be baked: it is the active row, or an
 * ancestor of it, so the user is editing inside it and a bake would fight the edit. A row that
 * carries a CPU-computed effect also stays deferred while a stroke is editing its pixels: the
 * effect is computed over the whole canvas, so it is not re-rendered per dab. The bake catches up
 * once when the stroke is over, even while the marker stays inside the row.
 */
bool BKE_paint_layers_bake_row_is_deferred(const Material &ma, const MaterialPaintLayer &layer);

/** The map side at or above which a bake counts as heavy regardless of the subtree's weight. */
constexpr int PAINT_LAYERS_HEAVY_BAKE_SIZE = 2048;

/**
 * Whether \a layer's bake is heavy enough to leave the main thread: its subtree would add more
 * than a fixed number of generated nodes, or its declared map size is at least
 * #PAINT_LAYERS_HEAVY_BAKE_SIZE. A light row is baked synchronously by the planner; a heavy one by
 * the worker job.
 */
bool BKE_paint_layers_bake_is_heavy(const Material &ma, const MaterialPaintLayer &layer);

/**
 * The level of \a layer among the folders around it, a folder in the stack root being 1. The AUTO
 * mode bakes only folders nested at level 2 or deeper; a folder in the root is what the user keeps
 * working in.
 */
int BKE_paint_layers_folder_level(const Material &ma, const MaterialPaintLayer &layer);
bool BKE_paint_layers_folder_auto_bake_allowed(const Material &ma, const MaterialPaintLayer &layer);

/**
 * Bring every light baked row of \a ma current, the synchronous half of the planner: a row that is
 * due and not heavy is rendered through #BKE_paint_layers_bake_render_node into its service maps,
 * stamped and subscribed. Callers run this on the main thread after draining the subscription
 * (#BKE_paint_layers_bake_notice_changes). A heavy row is left to the worker job
 * (#BKE_paint_layers_bake_job_create).
 *
 * \param scene, view_layer: the view the bake is for, normally the evaluated ones the depsgraph
 * update just produced. An Object or Generated row is baked for the objects of those alone and is
 * invalidated or released when their surface changes, disappears, loses its UV map, exceeds the
 * object, size or memory limits, or deforms over time. Without them such a row is left live, and a
 * cache it carries is kept rather than dropped on the strength of a context the plan does not have.
 *
 * \param notice_surface_edits: see #BKE_paint_layers_bake_job_create.
 * \return true when some row was baked or released, so the caller knows the tree needs a rebuild.
 */
bool BKE_paint_layers_bake_plan_run(Main &bmain,
                                    Material &ma,
                                    bool *r_changed = nullptr,
                                    const Scene *scene = nullptr,
                                    const ViewLayer *view_layer = nullptr,
                                    bool notice_surface_edits = true);

/**
 * Whether any heavy, not-yet-valid baked row of \a ma waits for a worker.
 *
 * \param scene, view_layer: the scene and view layer the bake is for. An Object or Generated row
 * only counts while they can name the objects the material is shaded on; without them such a row
 * is never pending (#ePaintLayersBakeObjectIssue).
 */
bool BKE_paint_layers_bake_heavy_pending(const Material &ma,
                                        const Scene *scene = nullptr,
                                        const ViewLayer *view_layer = nullptr);

/** Release the runtime \a ma's bake keeps outside the file (subscriptions, remembered sizes). */
void BKE_paint_layers_bake_runtime_free(Material &ma);

/**
 * Hand the bake runtime of \a src to \a dst when the undo system replaces a material with a
 * re-read copy that keeps the same `session_uid`; without it the old ID's free path would drop the
 * entries the new ID still uses.
 */
void BKE_paint_layers_bake_runtime_owner_transfer(Material &dst, Material &src);

/**
 * A heavy-bake job: the description is localized on the main thread at creation, the pixels are
 * computed from the copy on the worker (#BKE_paint_layers_bake_job_compute), and the maps are
 * written back to the live material on the main thread (#BKE_paint_layers_bake_job_commit).
 */
struct PaintLayersBakeJob;

/**
 * A job for every due heavy row of \a ma, or null when nothing can be queued. Main thread.
 *
 * \param scene, view_layer: the scene and view layer whose objects an Object or Generated row is
 * baked for. The surfaces are rasterized from their evaluated geometry here, on the main thread,
 * and the worker only reads them; without a context such a row is not queued.
 * \param notice_surface_edits: false skips comparing the rows' stored surface identities with the
 * current objects, so an edited mesh does not mark them stale on this call. The comparison is
 * against what was baked, not an edge event: a later call with true still finds the difference.
 */
PaintLayersBakeJob *BKE_paint_layers_bake_job_create(Main &bmain,
                                                     Material &ma,
                                                     const Scene *scene = nullptr,
                                                     const ViewLayer *view_layer = nullptr,
                                                     bool notice_surface_edits = true);

/**
 * The worker half: reads only the localized copy and shared images. \a report_progress gets 0..1;
 * \a is_cancelled is polled between channels, and a cancelled job writes nothing (see
 * #BKE_paint_layers_bake_job_commit).
 */
void BKE_paint_layers_bake_job_compute(PaintLayersBakeJob &job,
                                       FunctionRef<void(float progress)> report_progress,
                                       FunctionRef<bool()> is_cancelled);

/**
 * The main-thread half: write the rendered maps into the live material and stamp their hashes.
 * \return true when some row was written, so the caller notifies the shading.
 */
bool BKE_paint_layers_bake_job_commit(PaintLayersBakeJob &job);

/**
 * The bytes the job's worker holds for the commit -- the stored channel results plus the common
 * factors -- at the moment of the call. The commit frees each result as it writes it, so a fully
 * committed job reads zero; this is the number the bake log's `held=` reports.
 */
int64_t BKE_paint_layers_bake_job_retained_bytes(const PaintLayersBakeJob &job);

/** Release the job and its localized copy. */
void BKE_paint_layers_bake_job_free(PaintLayersBakeJob &job);

/**
 * Defer the move back to the baked shape of a row whose heavy bake landed while the row was still
 * live.
 *
 * While a stroke is being painted the row that changed is laid live, so the stroke shows at once.
 * The bake landing makes it substitutable again; flipping it back right there rebuilds (and
 * recompiles) the material on top of a stroke. The flip is noted here and run after a short idle
 * instead (#BKE_paint_layers_bake_hold_due), which coalesces a whole painting session into one
 * rebuild.
 */
void BKE_paint_layers_bake_hold_note(Material &ma, const bUUID &marker);

/** The nearest time a held row wants its baked shape; negative when nothing is held. */
double BKE_paint_layers_bake_hold_next_deadline();

/**
 * Flip the rows whose hold expired back to their baked shape, if their bake is still valid.
 * \return true when some material was marked for regeneration.
 */
bool BKE_paint_layers_bake_hold_due(Main &bmain, double now);

/** Forget every hold, on a file change or undo: the rows they named may not exist any more. */
void BKE_paint_layers_bake_hold_clear();

/**
 * A "Use Row Result" job: render one row (\a source_marker) of the layered \a ma for every channel
 * it takes part in, and add the results as channel maps of another row (\a target_marker).
 *
 * Same split as #PaintLayersBakeJob -- the description is localized at creation, the pixels are
 * computed on the worker, and the maps are created and written on the main thread -- because a
 * heavy row at 2048+ pixels is too slow to render inside the operator.
 */
struct PaintLayersRowResultJob;

/** Localize \a ma and remember the two rows; null when either is missing or \a ma is not layered.
 */
PaintLayersRowResultJob *BKE_paint_layers_row_result_job_create(
    Main &bmain, Material &ma, const bUUID &source_marker, const bUUID &target_marker, int size);

/**
 * Hand the job a channel rendered elsewhere (the GPU, on the main thread): \a rgba is the
 * `size x size` straight colour with the content alpha, exactly what the CPU render of the same
 * channel gives. The compute step then leaves that channel alone.
 *
 * \return false, taking nothing, for a stack tiled beyond its base tile: the GPU render is the base
 * tile alone, so the CPU renders every tile of such a stack.
 */
bool BKE_paint_layers_row_result_job_channel_set(PaintLayersRowResultJob &job,
                                                 int channel,
                                                 const float *rgba);

/**
 * Render \a source_marker's channels from the localized copy, those not handed in with
 * #BKE_paint_layers_row_result_job_channel_set. Runs on the worker thread.
 */
void BKE_paint_layers_row_result_job_compute(PaintLayersRowResultJob &job);

/**
 * Create the target row's maps from the computed buffers and link them. Runs on the main thread.
 *
 * \return whether any channel was committed; false too when the material or the target row is gone
 * or the target takes no channel records (a folder or a Material row).
 */
bool BKE_paint_layers_row_result_job_commit(PaintLayersRowResultJob &job);

/** Release the job and its localized copy. */
void BKE_paint_layers_row_result_job_free(PaintLayersRowResultJob &job);

/** \} */

/* -------------------------------------------------------------------- */
/** \name Internal maps
 *
 * The maps the stack mints for a row (its painted channels, a bake, a merge, a mask whose kind
 * paints its own map) are the stack's own: the user reaches them through the layer UI alone, so
 * the image browsers hide them unless the Show Internal Paint Maps developer tool is on. A map the
 * user assigned -- a dropped texture, an ID Map a filter samples -- is never internal.
 * \{ */

/**
 * How many smoothed copies of the Curvature atlas are kept beside it: L1..L7 beside the atlas,
 * L0 is the atlas. The bands and the blur read them as one ladder, so the count is shared by the
 * CPU composite, the generated graph and the generators' schema.
 */
inline constexpr int PAINT_LAYERS_CURVATURE_LEVELS_NUM = 7;

/**
 * How much a Global Blur of one widens the Micro Details sampling radius: with `b` the blur in
 * 0..1 and `N` the level count, the radius the taps read is `micro_radius * (1 + k * b * N)`, so
 * a full blur grows it by this factor over the level span. Design decision; calibrated so the
 * micro detail softens with the bands it is blended into.
 */
inline constexpr float PAINT_LAYERS_CURVATURE_MICRO_BLUR_GROWTH = 1.0f;

/**
 * Whether \a image carries #IMA_PAINT_LAYER_INTERNAL_MAP: the stack generated and owns it. The flag
 * is written where the map is created, and #BKE_paint_layers_internal_maps_mark adds it to files
 * saved before it existed.
 */
bool BKE_paint_layers_image_is_internal(const Image &image);

/**
 * Mark \a image as a map the stack generated and owns. This is the only place the flag is set:
 * every creation path calls it, so a map the stack mints cannot be forgotten in the browsers.
 */
void BKE_paint_layers_image_mark_internal(Image &image);

/**
 * Mark every map the stack owns in \a bmain as internal. Maps of older files were made before the
 * flag existed, so loading one needs the walk. A user-assigned map is left alone: the predicate is
 * the row's kind, not merely the presence of an image in a channel record.
 *
 * Idempotent; safe to call on any file, including one that already has every map marked.
 */
void BKE_paint_layers_internal_maps_mark(Main &bmain);

/** \} */

}  // namespace blender
