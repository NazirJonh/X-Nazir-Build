/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup spoutliner
 *
 * The seam between the Stack Layers display mode and whatever data it is showing.
 *
 * A "stack" here is the shape a lot of Blender data already has and no editor presents as such: an
 * ordered list of layers, bottom to top, each with a name, an on/off state, a value that modulates
 * it, and sometimes a mode that says how it combines with what is below. A material's paint layers
 * are one; shape keys are another; modifiers, mask layers and grease pencil layers are the same
 * shape again.
 *
 * The display mode owns the tree, the persistence, the columns and the operators. A #StackSource
 * owns nothing but the answer to "what are the rows, and what happens when one is clicked". That
 * split is what lets a second kind of stack arrive as one new file rather than as a second copy of
 * the Outliner plumbing -- and it is why the rows below name no domain data-block and no node
 * identity: a row is a name, a value and the content it expands into, whatever produced it.
 *
 * How the optional vocabulary describes another source, so the model stays honest to more than the
 * one implementation that exists: shape keys are rows with no preview slots and no sections at all
 * (#keeps_row_icon never comes up); a grease pencil layer group is a row whose own mask slot
 * declares #StackRowPreview::keeps_row_icon, exactly the paint source's folder does; a modifier
 * stack needs none of the slots -- a row is its name, its value and its mute. None of those call
 * for a change in the generic code that reads these structures; if adding the next source does,
 * the model is not general enough yet.
 */

#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "BLI_function_ref.hh"
#include "BLI_span.hh"
#include "BLI_string_ref.hh"
#include "BLI_uuid.h"
#include "BLI_vector.hh"

#include "BKE_idprop.hh"

#include "DNA_object_enums.h"
#include "DNA_space_enums.h"

#include "RNA_types.hh"

#include "WM_types.hh"

struct bContext;
struct ID;
struct Image;
struct Main;
struct Object;
struct Scene;
struct SpaceOutliner;
struct ViewLayer;
struct wmDrag;
struct wmEvent;
struct wmNotifier;
struct wmRegionMessageSubscribeParams;

namespace ui {
struct Layout;
}

namespace blender::ed::outliner {

/** Number of group colors a #StackRow::color_tag can name; the theme's collection palette size. */
constexpr int STACK_ROW_COLOR_NUM = 8;

/**
 * An #IDProperty group a row's preview slot owns: freed with the slot, duplicated on a copy. Rows
 * are moved around by value as they are built and stored, so the ownership has to ride along --
 * this is the standard RAII spelling of that, on the deleter #BKE_idprop already provides.
 */
using OwnedIDProperty = std::unique_ptr<IDProperty, bke::idprop::IDPropertyDeleter>;

/**
 * A data-block a row is made of: a channel's map for a paint layer, and whatever plays the same
 * part for another source. Sources with nothing to show below a row simply leave this empty.
 */
struct StackSubRow {
  /** Source-defined role, and the sub-row's share of the tree-store key. Must stay below
   * #STACK_ROW_SUB_ROW_STRIDE. */
  int role = 0;
  std::string name;
  /** The data-block the sub-row stands for, or null. Only used for display and activation. */
  ID *id = nullptr;
  int icon = 0;
  /** Material Symbols codepoint drawn instead of #icon, or 0 to use #icon. */
  uint32_t glyph = 0;
  /**
   * The data-block is kept but switched off: it is still listed, but never made a target when the
   * row is activated.
   */
  bool inactive = false;
};

/**
 * A rendered preview a slot can ask the draw for, beyond the plain icon, the flat color and the
 * placeholder.
 *
 * Rendering is the draw's business, the way fetching #id_uid's data-block already is: a visible
 * slot asks for the pixels, the draw keeps them, and nothing renders again until what the slot
 * shows (#render_hash) changes. The render itself rides the stock ID preview machinery, so it
 * happens in its own debounced job and never on the draw's thread.
 */
enum class StackRowPreviewRender : int8_t {
  /** No rendered preview: the icon, the swatch or the placeholder answers for the slot. */
  None = 0,
  /** The preview image of the data-block #StackRowPreview::id_uid names, drawn like an ID
   * picker's thumbnail: a channel's map, or a Material layer's source. */
  IdPreview,
  /** A lit sphere shaded with the slot's own constants -- #StackRowPreview::color, metallic and
   * roughness -- so a flat Fill reads as the material it lays down. */
  Sphere,
  /** The data-block #StackRowPreview::id_uid names (a material) rendered afresh into a preview the
   * draw owns, re-rendered when #StackRowPreview::render_hash changes. Unlike #IdPreview it never
   * shows the pixels the data-block carries, which for an asset are the ones stored with it. */
  SourceRender,
};

/**
 * One clickable preview slot of a row.
 *
 * A row may show multiple previews -- the paint source shows a layer's channel map and its mask
 * side-by-side. Each preview is independently clickable, has its own tooltip, and switches the
 * row's expanded content.
 */
struct StackRowPreview {
  /**
   * The data-block this preview shows, by session UID and type.
   *
   * Zero UID means no preview; the draw shows the row's plain icon instead. The source provides
   * only the UID and type -- resolving it to the actual ID and fetching the preview icon is the
   * draw's business, not the source's, because the source has no context and the draw owns the
   * preview cache.
   */
  uint32_t id_uid = 0;
  short id_type = 0;
  /** Non-zero icon drawn instead of the data-block's image preview. */
  int icon = 0;
  /** Material Symbols codepoint drawn instead of #icon, or 0 to use #icon. */
  uint32_t glyph = 0;
  /** Label shown in tooltip, or empty to use the data-block's name. */
  std::string label;
  /** Tooltip for a slot that draws no rendered preview, or empty to draw none. */
  std::string tooltip;

  /**
   * Operator invoked when the slot is clicked, or empty when the click only switches the row's
   * content section. The operator properties carry the row's "ordinal" and, when the row has an
   * identity, its "marker", the same convention #StackRowButton follows.
   */
  std::string operator_idname;
  /** Whether an operator slot accepts clicks. */
  bool enabled = true;
  /** Operator properties; owned, duplicated on a copy, freed with the slot. */
  OwnedIDProperty properties;

  /* The properties are owned, so the copy constructor has to duplicate them; everything else can
   * be the compiler's, and the move has to be spelled out because a user-declared copy
   * constructor suppresses the implicit one (Vector growth moves). */
  StackRowPreview() = default;
  StackRowPreview(const StackRowPreview &other);
  StackRowPreview(StackRowPreview &&other) noexcept = default;
  StackRowPreview &operator=(StackRowPreview &&other) noexcept = default;
  ~StackRowPreview() = default;

  /**
   * The #StackContentSection this slot makes active on click, by its identifier, or empty when
   * clicking the slot switches nothing.
   *
   * This is the only name a slot carries, and it names what the slot *reveals* rather than what
   * the slot is: a slot the row cannot expand into has nothing to be named by, and generic code
   * has no other question to ask of a slot's identity.
   */
  std::string section_id;

  /**
   * The row's own icon (#StackRow::icon) is drawn ahead of this slot, not replaced by it.
   *
   * This is how a folder with a mask stays a folder: the folder icon first, the mask thumbnail
   * behind it. The source declares it -- generic code does not know what a mask is and has no
   * name of the slot's to infer it from.
   */
  bool keeps_row_icon = false;

  /**
   * The data slot has nothing to show yet: the thumbnail is still empty although the data-block
   * exists.
   *
   * Generic code draws the empty-texture placeholder in this slot's place instead of a preview.
   * Only the source can know this -- for a paint layer it is a generated transparent image that
   * no brush has touched yet; for another source it will be something else entirely.
   */
  bool is_blank = false;

  /**
   * The slot shows a flat color rather than a data-block preview or an icon.
   *
   * A row that *is* a color -- a fill layer, say -- has no thumbnail to fetch and no icon that
   * says more than the color itself does. The color travels here because it is the row's own
   * fact, and generic code draws exactly what the slot declares.
   */
  bool is_color_swatch = false;
  /** The scene linear color #is_color_swatch draws; meaningless otherwise. */
  float color[4] = {1.0f, 1.0f, 1.0f, 1.0f};

  /** Which rendered preview the slot asks the draw for, if any. */
  StackRowPreviewRender render_kind = StackRowPreviewRender::None;
  /**
   * Everything the rendered preview shows, folded into one value. The draw holds the pixels it
   * last rendered beside this value and re-renders only when the two disagree, so the source must
   * mix in every input the render reads. Meaningless for #StackRowPreviewRender::None, where the
   * preview's own data-block carries its change flag instead.
   */
  uint64_t render_hash = 0;
  /** Metallic and roughness the #StackRowPreviewRender::Sphere shading reads; meaningless
   * otherwise. The base color it shades with is #color. */
  float sphere_metallic = 0.0f;
  float sphere_roughness = 0.5f;
  /**
   * Maps the #StackRowPreviewRender::Sphere shades with, by session UID -- Base Color, Metallic,
   * Roughness -- or zero for the matching constant (#color, #sphere_metallic, #sphere_roughness).
   *
   * A map is not the row's own fact the way the constants are: it is baked elsewhere (a Material
   * row's channel maps) and only its stable name survives a rebuild, for the draw to resolve. The
   * bake's own hashes ride along in #render_hash, so the sphere re-renders when the bake does.
   */
  uint32_t sphere_map_uid[3] = {0, 0, 0};
};

/**
 * One section of a row's expandable content.
 *
 * A row's sub-rows may be grouped into multiple named sections that the user switches between --
 * a paint layer shows either its channel textures or its mask content, not both at once. Each
 * section has a stable identifier, a human-readable name, and the list of sub-rows it displays.
 * A row without sections shows nothing below it when expanded.
 */
struct StackContentSection {
  /**
   * Source-defined stable identifier for this section, used to remember which section is
   * currently active when the tree rebuilds.
   *
   * Must be unique among sections of the same row. The identifiers a source's rows use are the
   * source's own business: it declares the default one (#StackEditor::default_section_id) and the
   * one its grouping's mask content lives in (#StackGroupingEditor::aux_section_id).
   */
  std::string identifier;
  /** Human-readable section name shown in UI, or empty if the source has no name for it. */
  std::string name;
  /** The sub-rows that belong to this section, shown when it is active. */
  Vector<StackSubRow> sub_rows;
};

/**
 * One extra button a row shows among the icon columns, to the right of the built-in toggles.
 *
 * A source (or a row decorator) fills these; generic code draws and hits nothing else about them.
 * The button either invokes an operator or opens a menu, whichever idname is set. The operator
 * properties always carry the row's "ordinal" and, when the row has an identity, its "marker" --
 * the same convention the built-in row operators follow -- so an operator can resolve back which
 * row it was pressed on.
 */
struct StackRowButton {
  int icon = 0;
  /** Material Symbols codepoint drawn instead of #icon, or 0 to use #icon. */
  uint32_t glyph = 0;
  /** Label for a menu-style button, or empty to draw icon-only. */
  std::string text;
  std::string tooltip;
  /** Operator to invoke, or empty when #menu_idname names a menu to open. */
  std::string operator_idname;
  /** Menu to open on click, or empty when #operator_idname names an operator. */
  std::string menu_idname;
  /** Draw the button pressed: the state it toggles is on for this row. */
  bool pressed = false;
  bool enabled = true;
  /** Draw the button in a column of its own before the value column rather than among the
   * buttons right of the columns. */
  bool before_value = false;
  /** Draw the button in the slot between the expand arrow and the row icon: a row-level switch
   * that is no column and does not compete with the shared visibility and lock columns. */
  bool before_icon = false;
  /** Draw the button only while the pointer is over its row, as the Properties tree shows its
   * drag handle; its column stays reserved either way. */
  bool hover_only = false;
  /**
   * One extra integer the draw sets on the operator's properties under this name, when it
   * declares one: an operator addressed by a value of its own (a layer's uid) rather than by the
   * row's ordinal and marker. Empty names none. The row's identity itself is not stored here --
   * the draw reads it off the row the button hangs on, where it is current.
   */
  std::string int_prop;
  int int_value = 0;
};

/** One row of a stack, bottom to top. */
struct StackRow {
  /**
   * Position in the rebuilt model, and the row's identity for the tree store.
   *
   * Deterministic rather than persistent: it survives a rebuild of an unchanged stack, which is
   * what collapsed and selected state needs, and is recomputed when the stack itself changes --
   * which is exactly when it stops being enough for that: an edit that shifts rows past this one
   * gives it a new ordinal, and a *different* row already sitting at that number the last time the
   * tree was built leaves its own collapsed or selected state behind for this one to inherit. See
   * #stable_id for what survives that.
   */
  int16_t ordinal = 0;
  int depth = 0;
  /** Ordinal of the enclosing group row, or -1 at the top level. */
  int16_t parent_ordinal = -1;
  /**
   * Identifier of the parent's #StackContentSection this row is attached to, or empty for a row
   * that is a plain child of a folder (or top-level). An attached row is listed under its parent
   * only while that section is active, after the section's sub-rows.
   */
  std::string parent_section_id;
  /** The row can hold other rows: dropping onto it and nesting under it mean something. */
  bool can_hold_children = false;
  /** #can_hold_children and currently holds at least one. */
  bool has_children = false;
  /**
   * The row's identity across an edit that renumbers it, nil when the source has none to give.
   *
   * #ordinal is only a position, recomputed by every rebuild; this is what lets a caller ask "is
   * this the same row I had open a moment ago" when an edit moved it instead, and carry its
   * collapsed or selected state across rather than have it settle on whichever row now happens to
   * share its old ordinal.
   */
  bUUID stable_id = {};
  /**
   * The key string the row's identity was built from, interned by the source that gave it, or
   * null. Unlike the hash in #stable_id it is readable: an operator property carries it, so a
   * button can name its row to the source in the same terms the build did ("layer_17"),
   * with no ordinal map to go stale between two spaces.
   */
  const char *stable_key = nullptr;
  /**
   * The row is the stack's own base rather than a layer laid over something.
   *
   * Such a row has no blend mode, opacity or mute of its own, so the controls that would edit
   * those
   * are left off it. A stack of the current shape has none: its lowest row blends over
   * transparency
   * like every other, which is what lets a layer be put below it.
   */
  bool is_bare_base = false;
  bool enabled = true;
  /** The row is protected from painting; only drawn where the source supports a lock column. */
  bool locked = false;
  /**
   * Whether the row's auxiliary content (a mask, for the sources that have one) is switched on.
   * Only meaningful when the row shows such content (its auxiliary slot or section): a
   * switched-off one is kept -- listed and editable -- but nothing reads it. Drives the row's
   * auxiliary icon.
   */
  bool aux_enabled = true;
  /** Icon of the row's action button, or #ICON_NONE when the row has no action. */
  int action_icon = 0;
  /** Draws the action button pressed: the source is in the action's mode for this row. */
  bool action_active = false;
  const char *action_tooltip = nullptr;

  /**
   * False when the source recognized something it cannot represent. Such a row is still listed --
   * a layer the user cannot see is worse than one it cannot edit -- but carries no controls.
   */
  bool supported = true;
  const char *unsupported_reason = nullptr;
  std::string name;
  /**
   * Where a rename types, or null when the row cannot be renamed.
   *
   * #name is what the row reads as and is rebuilt with the rows; this is the source's own storage
   * for it, at least #MAX_NAME bytes, which outlives a rebuild. The Outliner's in-row rename field
   * writes here directly, the way it writes into a data-block's name everywhere else -- a field
   * pointed at a copy would lose every keystroke to the next rebuild. Ask #can_rename rather than
   * testing this for null: that null *is* the contract, but it reads as an accident unless it is
   * named.
   */
  char *name_buffer = nullptr;

  /** Whether the row can be renamed at all: only a row with storage for its own name can. */
  bool can_rename() const
  {
    return name_buffer != nullptr;
  }
  int icon = 0;
  /** Material Symbols codepoint drawn instead of #icon, or 0 to use #icon. */
  uint32_t glyph = 0;

  /**
   * Color tag for folders, drawn with the collection palette. Zero means no tag; 1 to
   * #STACK_ROW_COLOR_NUM are the colors. Only meaningful when #can_hold_children is true. The
   * contract lives here, not in a source: a source maps its own storage onto it. Zero rather than
   * -1 makes "no tag" the value-initialized default, which is also what padding carved out for a
   * stored tag reads back as in files written before it existed.
   */
  int8_t color_tag = 0;

  /**
   * Index into the theme's collection palette for #color_tag, or -1 when the row draws no color.
   * Only a row that can hold children is a group, so only it ever has one.
   */
  int color_theme_index() const
  {
    if (!can_hold_children || color_tag < 1 || color_tag > STACK_ROW_COLOR_NUM) {
      return -1;
    }
    return color_tag - 1;
  }

  /**
   * Keep the row at the usual single-unit height, with a plain icon and no preview slots, even
   * when Large rows are on. The source marks the rows it wants read as dense settings rather than
   * as stack members.
   */
  bool compact = false;

  /**
   * Preview slots this row shows, left to right.
   *
   * When empty, the row shows no preview at all: the draw answers with the row's plain icon.
   * Each slot is independently clickable and may open a different content section -- a paint
   * layer's channels slot opens its channel textures, its mask slot opens the mask content.
   */
  Vector<StackRowPreview> preview_slots;

  /**
   * Extra icon buttons the row shows past the built-in toggles, left to right.
   *
   * Filled by the source from #rows_build and by every row decorator that matches the source;
   * see #StackRowButton for what each entry carries and how its click resolves the row.
   */
  Vector<StackRowButton> buttons;

  /** Property drawn in the value column, typically an opacity or an influence. */
  std::optional<PointerRNA> value_ptr;
  const char *value_prop = nullptr;
  /** Property drawn in the mode column, typically a blend mode. */
  std::optional<PointerRNA> mode_ptr;
  const char *mode_prop = nullptr;

  /**
   * Whether the value/mode column shows the row's inherited default rather than an override. The
   * value is the same effective one either way; the flag only dims the control, so the user can
   * tell an override from a default at a glance.
   */
  bool value_inherited = false;
  bool mode_inherited = false;

  /**
   * Content sections this row can expand into.
   *
   * Each section groups a subset of the row's content, and only the active section's sub-rows
   * are shown at once. The user switches sections by clicking the preview slots whose
   * #StackRowPreview::section_id names them. When empty, the row has nothing to show below it.
   */
  Vector<StackContentSection> content_sections;
};

/**
 * One row the plan of #outliner_stack_attached_rows_plan lists under a parent, as indexes into the
 * vector the plan was made from.
 */
struct StackAttachedPlacement {
  int64_t row_index = -1;
  int64_t parent_row_index = -1;
};

/**
 * Which attached rows to list and under which parent, in listing order (top first), given \a rows
 * bottom to top as #StackSource::rows_build produces them.
 */
Vector<StackAttachedPlacement> outliner_stack_attached_rows_plan(
    Span<StackRow> rows, FunctionRef<StringRef(const StackRow &)> active_section_get);

/** Whether \a a and \a b reorder among themselves: same parent, same attachment section. */
bool stack_rows_are_siblings(const StackRow &a, const StackRow &b);

/**
 * Sub-rows share the layer's #TreeStoreElem.nr, which is a short.
 *
 * The key of a sub-row is `ordinal * STACK_ROW_SUB_ROW_STRIDE + role`, so a fixed stride bounds
 * both how many roles a source may use and how deep a stack the Outliner can keep state for. A
 * collision here does not misdraw anything, it swaps which row remembers being open, which is the
 * kind of bug that is never reported and never reproduced.
 */
constexpr int STACK_ROW_SUB_ROW_STRIDE = 16;

constexpr int STACK_ROW_ORDINAL_MAX = (32767 / STACK_ROW_SUB_ROW_STRIDE) - 1;

/**
 * One kind of row a stack can grow, as the source declares it.
 *
 * What a stack can add is the domain's vocabulary -- the seam names no kinds of its own, because
 * "an empty layer" and "one that starts out covering what is below" is what a paint stack means
 * by them, and another source means something else entirely. The identifier is the stable name
 * scripts see; the position in the list the source hands out is what #StackEditor::row_add reads
 * back.
 */
struct StackAddKindInfo {
  /** Stable name for scripts, e.g. "EMPTY". */
  std::string identifier;
  /** The name the user reads. */
  std::string name;
  /** What the kind means, for the UI's tooltips. */
  std::string description;
  /** Icon drawn next to the name. */
  int icon = 0;
  /** Material Symbols codepoint drawn instead of #icon, or 0 to use #icon. */
  uint32_t glyph = 0;
  /** A kind whose creation takes a color: the Add UI asks for one before calling #row_add. */
  bool takes_color = false;
  /**
   * A kind that may also be added empty: the Add asks whether to lay a color or start with none.
   * Only meaningful together with #takes_color.
   */
  bool color_optional = false;
  /**
   * The ID type of the existing data-block a row of this kind is made from, or 0 for a kind made
   * from nothing.
   *
   * The Add names that data-block by name and resolves it before calling #row_add, so the call
   * stays repeatable and scriptable. Choosing *which* data-block is a UI's job -- a browser, not
   * the plain Add button, which has nothing to hand over.
   */
  short source_id_type = 0;
  /**
   * Whether the Add dialog may make the #source_id_type data-block instead of naming an existing
   * one (`create_source`), into a collection it names or a default one.
   */
  bool source_creatable = false;
  /**
   * The name of a pointer property of the owner ID that adds the row when a data-block is assigned
   * to it, or null. A kind that sets it is picked from the ID Browser popover (asset libraries
   * included) instead of the search dialog: the popover can only assign to a property of an ID, and
   * an operator has none. The property must take the #source_id_type, read as none, and do the
   * whole Add in its setter, including the undo push (it is the browser that assigns it, and the
   * browser pushes none).
   */
  const char *source_browse_prop = nullptr;
  /**
   * A correction laid over another row rather than a row of the stack. The Effects menu lists
   * only these, so every correction is added from one place.
   */
  bool is_effect = false;
};

/**
 * One entry of an Effects menu: the kind to create together with the place it holds in the
 * editor's full #StackEditor::add_kinds list, which #StackEditor::row_add reads back.
 *
 * An editor that folds several kinds into one entry emits the concrete role the current context
 * asks for -- the content kind or its mask twin -- while #info describes that role. #row_add is
 * therefore a plain "create the kind you were given" verb, and a script naming a kind is never
 * reinterpreted by the current target mode.
 *
 * Only `stack_layer_add` offers the full, stable list of kinds. `stack_layer_effect_add` is the
 * UI's menu and its enum identifiers are this folded view, so an identifier for the other role is
 * absent while a target is active; scripts that name a kind use the full operator.
 */
struct StackEffectMenuKind {
  int kind = 0;
  /** Listed under the "New Effects" submenu instead of the main Add Effect list. */
  bool is_new = false;
  /** Listed under the "Filter 2" submenu; never together with #is_new. */
  bool is_filter2 = false;
  /** Listed under the "Generate Patterns" submenu; never together with #is_new. */
  bool is_pattern = false;
  /** Listed under the "Generator Mask" submenu of the Add Mask menu: the mesh-map generators. */
  bool is_generator_mask = false;
  /** Listed under the "Correction" submenu: the filters of the original list. */
  bool is_correction = false;
  /** Listed under the "Transform" submenu: the effects that move what the row reads. */
  bool is_transform = false;
  /** Listed after the submenus, as a plain entry: the Anchor Point and its reader. */
  bool is_anchor = false;
  StackAddKindInfo info;
};

/**
 * Where a row, or a data-block dropped on the stack, lands relative to the row it was aimed at.
 * A move reads #Into as "inside the group"; a drop reads it as "onto the row", which each source
 * interprets for itself.
 */
enum class StackMovePlace : int8_t {
  /** Directly above the anchor, among its siblings. */
  Above = 0,
  /** Directly below the anchor, among its siblings. */
  Below,
  /**
   * Inside the anchor, which has to be a row that holds others: on top of what it holds.
   *
   * Named separately from "above its topmost row" because a row that holds nothing yet has no row
   * to name, and an empty group is exactly what a folder is when it is made to be filled.
   */
  Into,
};

/**
 * What an Add is given besides its kind and its anchor row. Each field is meaningful only to a
 * kind that declared the matching need in #StackAddKindInfo; every other kind ignores it.
 */
struct StackAddArgs {
  /** RGBA, for a kind with #StackAddKindInfo::takes_color; null otherwise. */
  const float *color = nullptr;
  /**
   * For a kind with #StackAddKindInfo::color_optional: make a row with no color, rather than one
   * that lays \a color. Ignored by every other kind.
   */
  bool empty = false;
  /**
   * A source-defined bitmask for the choices its Add UI offered beside \a empty. The paint source
   * reads it as the #eMaterialPaintChannel records an empty Fill should start with; zero means
   * none.
   */
  uint32_t channel_mask = 0;
  /** The data-block a kind with #StackAddKindInfo::source_id_type is made from; null otherwise. */
  ID *source = nullptr;
  /** Make the source data-block instead of resolving one; only for #StackAddKindInfo::source_creatable. */
  bool create_source = false;
  /** The collection the made data-block goes to; empty for the source's own default. */
  std::string source_collection;
  /**
   * The #StackContentSection active on the anchor row when the Add was invoked, or empty. A
   * source whose kinds depend on what the user is looking at reads it; others ignore it.
   */
  std::string section_id;
  /**
   * Beside the anchor row, above it or below it; #StackMovePlace::Into reads as above. A drop of a
   * data-block names the side its line was drawn at, where the Add buttons take the default.
   */
  StackMovePlace place = StackMovePlace::Above;
  /**
   * Whether an anchor that is a folder takes the row inside for an `Above` place. The Add buttons
   * leave it set, since an Add onto a folder means filling it; a drop clears it, since its line
   * says the row lands beside the folder, not inside.
   */
  bool fill_folder = true;
  /**
   * The Anchor Point a reader kind reads, or nil to leave the choice to the row's own panel. Ignored
   * by every other kind.
   */
  bUUID anchor_point_source = {};
};

/**
 * What a source may read while the tree is being built.
 *
 * Deliberately not a #bContext: building a tree is a pure function of the file and the space,
 * and a source that could reach the context would be able to read the active area, the running
 * operator or the mouse position -- none of which a row may depend on if the tree is to come out
 * the same however the rebuild was triggered.
 */
struct StackReadContext {
  Main *bmain = nullptr;
  Scene *scene = nullptr;
  ViewLayer *view_layer = nullptr;
};

/** What the space is currently pointed at. Sources resolve their own owner from it. */
struct StackFocus {
  /**
   * The object whose stack is shown, by session UID: a UID survives undo, a file load and a
   * remap, where a pointer names whatever happens to be allocated there now. 0 = "the active
   * object", resolved at use.
   */
  uint32_t object_uid = 0;
  /** Source-defined sub-selection within the object, such as a material slot. -1 means active. */
  int sub_index = -1;
};

/**
 * One variant of choosing within an object: the material slot for paint layers, and whatever
 * plays the same part for another source.
 */
struct StackSubSelection {
  std::string name;
  /** The data-block whose preview shows next to the name, or null for a plain item. */
  ID *preview_id = nullptr;
};

/**
 * The object a focus names, or null: the one it pins, found by session UID, or the active object
 * of the read context when it pins none.
 *
 * A miss -- the pinned object is gone -- is not an error here; the space-level resolver answers
 * it by dropping the focus (#outliner_stack_focus_object_resolve).
 */
Object *outliner_stack_focus_object_get(const StackReadContext &ctx, const StackFocus &focus);

/**
 * What a row remains, once its ordinal has moved on.
 *
 * An ordinal is a position, and any edit above it in the stack changes it. Everything that has to
 * survive an edit -- a drag, restoring a selection, a preview cache key -- is addressed by this
 * instead. It is a lightweight POD struct on purpose, suitable for drag data and other
 * cross-module contexts.
 */
/** What #StackEditor::row_paste_correction answers for a source that is an ordinary row. */
static constexpr int STACK_PASTE_NOT_APPLICABLE = -2;

struct StackItemIdentity {
  /** #ID.session_uid of the stack's owner. 0 means unset. */
  uint32_t owner_uid = 0;
  /**
   * Which source issued it: a row of one stack does not address a row of another. Default is
   * #SO_STACK_SRC_NONE, so a half-filled identity can never be mistaken for a row of whichever
   * source happens to sort first.
   */
  eSpaceOutliner_StackSource source_type = SO_STACK_SRC_NONE;
  /** #StackRow::stable_id. Nil when the source gives no identity for this row. */
  bUUID row_id = {};
  /**
   * Position at the time this was issued -- a hint for the resolver, and the fallback used in
   * place of a nil #row_id.
   */
  int16_t ordinal_hint = -1;

  bool is_valid() const
  {
    return owner_uid != 0;
  }
};

/**
 * What is being dropped, in terms the seam can name.
 *
 * Owns its data: a drag outlives more than one rebuild, and the row or data-block it started from
 * may be long gone by the time it lands.
 */
struct StackDropPayload {
  /** A local data-block: its session UID and expected type. No pointer is kept here. */
  uint32_t id_uid = 0;
  short id_type = 0;
  /** The stack row being dragged, when that is what this is. */
  StackItemIdentity source_item;
  /** Path to an external file dropped from outside Blender. Empty when this is an ID or row. */
  std::string filepath;
};

/** Where a drop is aimed. */
struct StackDropTarget {
  StackItemIdentity anchor;
  /** Role of the sub-row aimed at, when it is one; -1 means the row itself. */
  int sub_role = -1;
  /**
   * Beside the anchor, or -- for #StackMovePlace::Into -- onto it.
   *
   * A dragged row means by Into what the enum says: inside a row that holds others. A dropped
   * data-block has no such reading and means "onto this row" instead, which is the source's to
   * interpret: a paint stack takes an image dropped onto a layer as that layer's map, and one
   * dropped beside it as a new layer there. A source with only one reading of a drop can ignore
   * this.
   */
  StackMovePlace place = StackMovePlace::Above;
};

/**
 * One registered action a drop can resolve to.
 *
 * A source's drop handler holds a registry of actions, tried in priority order. Each action
 * declares what it handles (#can_handle), whether the current state accepts it (#can_accept), and
 * what it does (#execute). This is how new drop types -- a text file describing nodes, a node
 * group as an effect, a smart-material asset -- are added without editing the dispatch in
 * #StackDropHandler: an action is registered, and the handler tries it.
 *
 * Actions are polled and executed in ascending priority order: lower numbers run first. Built-in
 * actions use 90 and up; extensions and the FileHandler fallback use 900+.
 */
class StackDropAction {
 public:
  virtual ~StackDropAction() = default;

  /** Priority: actions are tried in ascending order (lower values first). */
  virtual int priority() const = 0;

  /**
   * Whether this action can handle \a payload. Checked before #can_accept; an action that cannot
   * handle the payload at all is never asked whether the current state accepts it.
   */
  virtual bool can_handle(const StackDropPayload &payload) const = 0;

  /**
   * Whether \a payload may be dropped at \a target right now. Only called when #can_handle
   * returned true. An action that declines without a word lets the next action for the same
   * payload have its say, so "an image beside a row" and "an image onto a row" can be separate
   * actions.
   *
   * \param r_disabled_hint: when refusing, a reason to show the user; left untouched to decline
   * silently (a plain "no" cursor, no tooltip).
   */
  virtual bool can_accept(const StackReadContext &ctx,
                          const ID &owner,
                          const StackDropPayload &payload,
                          const StackDropTarget &target,
                          const char **r_disabled_hint) const = 0;

  /**
   * Execute the drop. Only called when #can_accept returned true.
   *
   * \return true when the drop succeeded, false to cancel.
   */
  virtual bool execute(bContext &C,
                       const StackFocus &focus,
                       ID &owner,
                       const StackDropPayload &payload,
                       const StackDropTarget &target,
                       const wmEvent *event,
                       int *r_affected_ordinal) const = 0;

  /**
   * The tooltip for a payload this action handles, hovering where the drop would land.
   * \a item_name names the dragged data-block or file, \a row_name the row it was aimed at and is
   * empty when the drop names no row ("the top of the stack").
   */
  virtual std::string tooltip(const StackDropPayload &payload,
                              StringRef item_name,
                              StringRef row_name,
                              const StackDropTarget &target) const = 0;

  /**
   * Whether a drop landing in the middle of a row (#StackMovePlace::Into) means something for
   * this action's payload -- assigned to that row somehow -- rather than falling back to landing
   * beside it. Default: no such reading.
   */
  virtual bool supports_into(const StackDropPayload & /*payload*/) const
  {
    return false;
  }

  /**
   * Append the ID types this action takes as a dropped data-block, for the handler's aggregate
   * list. Left empty by an action that only takes files.
   */
  virtual void id_types(Vector<short> & /*r_types*/) const {}
};

/**
 * What a source does with something dropped onto its stack.
 *
 * A facade over a registry of #StackDropAction instances, tried in priority order. Actions
 * declare what they handle, whether the current state accepts it, and what they do; new drop
 * types are added by registering actions rather than editing dispatch here.
 *
 * A source with nothing to accept leaves #StackSource::drop_handler at its default of null rather
 * than constructing an empty handler.
 *
 * All of it runs on the UI thread, inside the drop operator or its poll. #can_accept is asked
 * while the drag moves and must only read; #execute resolves and mutates, and owns that edit: it
 * pushes its own undo step when it changes data, because the drop operator carries no
 * #OPTYPE_UNDO. A handler that adds or removes rows leaves the Stack Layers mode through
 * #outliner_stack_row_add or #stack_row_edit_finished, never by reimplementing the invalidation
 * and selection they do.
 *
 * Where the drop lands is recorded by the poll (#SpaceOutliner_Runtime::StackDropAim) and read
 * back by #execute: the aim is not recomputed, since the poll is the pass that asked the mouse.
 */
class StackDropHandler {
 public:
  virtual ~StackDropHandler() = default;

  /**
   * Register a drop action. Actions are tried in ascending priority order (lower values first).
   * Typically called during source construction to populate built-in actions.
   */
  void add_action(std::unique_ptr<StackDropAction> action);

  /**
   * Whether \a payload may be dropped at \a target right now. Asks each action that handles the
   * payload, in priority order, and stops at the first one that accepts it.
   *
   * \param r_disabled_hint: when refusing, a reason to show the user; left untouched to decline
   * silently (a plain "no" cursor, no tooltip).
   */
  bool can_accept(const StackReadContext &ctx,
                  const ID &owner,
                  const StackDropPayload &payload,
                  const StackDropTarget &target,
                  const char **r_disabled_hint) const;

  /**
   * Execute the drop through the first action that handles the payload and accepts it.
   */
  bool execute(bContext &C,
               const StackFocus &focus,
               ID &owner,
               const StackDropPayload &payload,
               const StackDropTarget &target,
               const wmEvent *event,
               int *r_affected_ordinal) const;

  /**
   * ID types this handler accepts as a drop of a data-block, aggregated from all registered
   * actions. Left empty when only rows or files are accepted.
   */
  void drop_id_types(Vector<short> &r_types) const;

  /**
   * Whether a drag that names no local data-block might still resolve through one of the
   * registered actions -- an image file, or a file a registered FileHandler claims.
   */
  bool drop_external_poll(const wmDrag &drag) const;

  /**
   * Whether a drop landing in the middle of a row (#StackMovePlace::Into) means something for any
   * registered action. \a id_type is 0 for a drag that will only resolve at drop time.
   */
  bool drop_supports_into(short id_type) const;

  /**
   * Resolve \a drag into a local data-block and fill in what \a payload names. A dropped image
   * file is loaded here; other files are left as a path for the actions that take one. Only ever
   * called from the drop itself, never from poll: an import or a file load is this source's own
   * side effect to own.
   */
  ID *drop_resolve(bContext &C, wmDrag &drag, StackDropPayload &payload) const;

  /**
   * The tooltip for \a payload hovering where it would land, from the action that would take it.
   * \a row_name is empty when the drop names no row ("the top of the stack").
   */
  std::string drop_tooltip(const StackReadContext &ctx,
                           const ID *owner,
                           const StackDropPayload &payload,
                           StringRef item_name,
                           StringRef row_name,
                           const StackDropTarget &target) const;

 protected:
  /**
   * The first action, in priority order, that handles \a payload and accepts \a target. When none
   * accepts, \a r_disabled_hint keeps the last refusal that had a reason.
   */
  const StackDropAction *find_action(const StackReadContext &ctx,
                                     const ID *owner,
                                     const StackDropPayload &payload,
                                     const StackDropTarget &target,
                                     const char **r_disabled_hint) const;

  /** The first action, in priority order, whose #can_handle takes \a payload. */
  const StackDropAction *find_action_handling(const StackDropPayload &payload) const;

 private:
  /** Registered actions, kept sorted by ascending priority. */
  Vector<std::unique_ptr<StackDropAction>> actions_;
};

/** Widths, in UI units, of the columns a stack row reserves at its right edge. */
struct StackColumnLayout {
  /** Zero (or negative) hides the column. Fractional values are allowed -- a width of 2.5
   * reserves two and a half UI units. */
  float value_width = 0;
  /** Zero (or negative) hides the column. Fractional values are allowed. */
  float mode_width = 0;
  /**
   * One per-row action button after the mode column, such as editing what the row is limited to.
   * Zero (or negative) hides the column.
   */
  float action_width = 0;
  /**
   * Columns for the row's own toggles: the visibility toggle. A fixed count rather than one
   * derived per row, because the columns have to line up down the whole list.
   */
  int icon_columns = 1;
};

/**
 * The grouping half of a #StackEditor's vocabulary: folders, merging, masks.
 *
 * Split out from #StackEditor because it is a genuinely optional second vocabulary, not a few
 * methods a source may or may not refine: a Grease Pencil stack has all of it, a paint stack has
 * all of it, and the next source may well have none of it -- which should read as "this editor
 * has no grouping half" rather than five more stub overrides to trip over. Queried as
 * #StackEditor::grouping; every caller already has to ask whether the verb exists.
 */
class StackGroupingEditor {
 public:
  virtual ~StackGroupingEditor() = default;

  /**
   * The section identifier the row's auxiliary content lives in -- a mask, for the sources that
   * have one -- or empty when this editor's has no section of its own. The generic UI for it --
   * the thumbnail on a row, the child rows the section holds, the section a row switches to while
   * it is being worked on -- keys off it, so the generic code never names a source's identifiers
   * itself.
   */
  virtual StringRefNull aux_section_id() const
  {
    return "";
  }

  /**
   * Give the row at \a ordinal a mask filled with \a initial_color, or take its mask away.
   *
   * The fill is a color rather than a black-or-white flag: "a mask" is a notion another source may
   * share, while what this one fills it with is the caller's choice, not part of the verb.
   */
  virtual bool row_aux_set(bContext & /*C*/,
                           const StackFocus & /*focus*/,
                           ID & /*owner*/,
                           int /*ordinal*/,
                           bool /*add*/,
                           const float /*initial_color*/[4]) const
  {
    return false;
  }

  /**
   * Give the row at \a ordinal a mask that reads \a image: a white base mask, as #row_aux_set with
   * \a add makes, and a Fill correction over it whose map is the image -- its grey and its alpha --
   * before any stroke touches it.
   *
   * The image is an existing data-block, picked by the user (see #aux_image_browse_prop), never a
   * file this editor loads: what a file's texels mean is the image's own reading, and the mask
   * shares the data-block rather than a copy of it.
   *
   * Refused (false) for a row that has a mask already, like #row_aux_set with \a add, and for
   * sources that have no mask notion.
   */
  virtual bool row_aux_image_set(bContext & /*C*/,
                                 const StackFocus & /*focus*/,
                                 ID & /*owner*/,
                                 int /*ordinal*/,
                                 Image & /*image*/) const
  {
    return false;
  }

  /**
   * The owner property an ID Browser assigns a mask image to, or null when this editor's masks take
   * no image. Assigning it makes the mask (see the property's own description): the browser can
   * only write a property of an ID, and that assignment is what a pick means.
   */
  virtual const char *aux_image_browse_prop() const
  {
    return nullptr;
  }

  /**
   * Switch the row's mask on or off, keeping it: the mask stays listed and paintable, only its
   * effect on the row's coverage goes. Refused (false) for a row with no mask to switch and for
   * sources that have no mask notion.
   */
  virtual bool row_aux_toggle(bContext & /*C*/,
                              const StackFocus & /*focus*/,
                              ID & /*owner*/,
                              int /*ordinal*/) const
  {
    return false;
  }


  /**
   * Give the row at \a target_ordinal a copy of the mask of the row at \a source_ordinal, replacing
   * the one it had. The copy is independent: painting one mask leaves the other as it was.
   *
   * \return false when the source has no mask, the two are the same row, or the source has no mask
   * notion at all.
   */
  virtual bool row_aux_copy(bContext & /*C*/,
                            const StackFocus & /*focus*/,
                            ID & /*owner*/,
                            int /*source_ordinal*/,
                            int /*target_ordinal*/) const
  {
    return false;
  }

  /**
   * Merge the row at \a ordinal into the one below it -- below in the compositing sense, the row
   * at \a ordinal - 1 -- so that the pair reads as one row from then on.
   *
   * A merge that keeps every node a user can still reach is a collapse into a folder: the two
   * rows composite exactly as they did, inside a group whose blend is the lower row's, and an
   * ungroup puts them back. Sources that cannot merge leave the default.
   *
   * \return the merged row's ordinal, or -1 when nothing merged.
   */
  virtual int row_merge_down(bContext & /*C*/,
                             const StackFocus & /*focus*/,
                             ID & /*owner*/,
                             int /*ordinal*/) const
  {
    return -1;
  }

  /**
   * What baking the rows at \a ordinals into one texture row would be: 0 when it cannot be done to
   * them, 1 for converting a single row that is not a texture yet, 2 for merging several. A shape
   * test for polls and menus; the reasons of a refusal are reported by #rows_correction_bake.
   */
  virtual int rows_correction_bake_kind(bContext & /*C*/,
                                        const StackFocus & /*focus*/,
                                        ID & /*owner*/,
                                        Span<int> /*ordinals*/) const
  {
    return 0;
  }

  /**
   * Bake the rows at \a ordinals (corrections of one row, next to each other) into one texture row
   * that lays what they laid together. One-way: the caller owns the warning and the undo history.
   *
   * \return the ordinal of the new row, or -1 when nothing was baked.
   */
  virtual int rows_correction_bake(bContext & /*C*/,
                                   const StackFocus & /*focus*/,
                                   ID & /*owner*/,
                                   Span<int> /*ordinals*/) const
  {
    return -1;
  }

  /**
   * Wrap the rows \a from_ordinal .. \a to_ordinal into one group row.
   *
   * \return the ordinal of the group row, or -1 when nothing was made.
   */
  virtual int rows_group(bContext & /*C*/,
                         const StackFocus & /*focus*/,
                         ID & /*owner*/,
                         int /*from_ordinal*/,
                         int /*to_ordinal*/) const
  {
    return -1;
  }

  /**
   * Unwrap the group row at \a ordinal back into the rows it holds.
   *
   * \return how many rows came back, or -1 when the row is not a group this source can unwrap.
   */
  virtual int row_ungroup(bContext & /*C*/,
                          const StackFocus & /*focus*/,
                          ID & /*owner*/,
                          int /*ordinal*/) const
  {
    return -1;
  }

  /**
   * Add an empty group above the row at \a ordinal, moving nothing into it.
   *
   * Distinct from #rows_group, which makes a folder out of rows that already exist. Both are worth
   * having: one collects what is there, the other makes somewhere to put what comes next.
   *
   * \return the new group's ordinal, or -1 when nothing was created.
   */
  virtual int group_add(bContext & /*C*/,
                        const StackFocus & /*focus*/,
                        ID & /*owner*/,
                        int /*ordinal*/) const
  {
    return -1;
  }

  /**
   * Set the color tag of the group row at \a ordinal.
   *
   * Color tags are a visual aid for organizing folders, the same as collections use. The mode
   * guarantees 8 colors (1-8), matching Grease Pencil layer groups; zero clears the tag. Only a
   * row that can hold children (#StackRow::can_hold_children) is a group, and a source that
   * enforces the mode's contract refuses a tag on anything else. Nothing evaluated reads the tag.
   *
   * \return true when the color was set, false when the source does not support it or the row is
   *         not a group.
   */
  virtual bool row_color_tag_set(bContext & /*C*/,
                                 const StackFocus & /*focus*/,
                                 ID & /*owner*/,
                                 int /*ordinal*/,
                                 int /*color_tag*/) const
  {
    return false;
  }
};

/**
 * An in-progress live edit of a fill row's color -- a picker drag, most likely -- kept alive
 * across several preview ticks so that undo sees the row's pristine pixels once, not once per
 * tick. Fully opaque to the generic code: what it holds and how it rolls back or folds into
 * history is #StackColorEditor's own business (a paint stack keeps its own pixel-diff record in
 * one); the seam only ever carries the pointer between that editor's own methods.
 */
struct StackColorSession;

/**
 * The color-editing half of a #StackEditor's vocabulary: re-filling a fill row's maps, live,
 * without tying the seam to whatever pixel format or undo system that takes.
 *
 * Split out from #StackEditor for the same reason #StackGroupingEditor is: only a source with
 * fill rows made of actual pixels has anything to say here, and #StackColorSession lets each
 * such source keep its own session type out of this header entirely. Queried as
 * #StackEditor::color.
 */
class StackColorEditor {
 public:
  virtual ~StackColorEditor() = default;

  /**
   * A fresh, empty session for a live edit spanning several calls to #row_color_set /
   * #row_color_preview, or null when this editor has no notion of one (every call is its
   * own one-shot). Owned by the caller from here until #color_session_free.
   */
  virtual StackColorSession *color_session_new() const
  {
    return nullptr;
  }

  /** Undo every preview tick #row_color_preview made through \a session, without freeing
   * it: Esc, or a commit the source itself refused. */
  virtual void color_session_restore(StackColorSession & /*session*/) const {}

  /** Free \a session. Whatever it held has already been folded into permanent history or
   * rolled back by the caller; this only ever releases the memory. */
  virtual void color_session_free(StackColorSession * /*session*/) const {}

  /**
   * Fold every preview tick \a session made into one undo entry named \a undo_name, the way a
   * single #row_color_set call would push its own -- so a picker drag's whole session lands
   * on one Ctrl+Z, not one per tick.
   */
  virtual void color_session_push_undo(StackColorSession & /*session*/,
                                       StringRefNull /*undo_name*/) const
  {
  }

  /**
   * Re-fill the maps of the fill row at \a ordinal with \a color, and record the color on it.
   *
   * When \a session is given, the source first captures the row's pristine pixels into it (first
   * touch wins, later calls keep the originals) before writing a byte, so a later
   * #color_session_push_undo or #color_session_restore sees the true pre-picker canvas rather
   * than an intermediate tick. Null means a one-shot call with no session around it.
   *
   * The fill is a color rather than a repaint: what the row *stands for* changes with it, which
   * is why the source records it and not just the pixels. Sources with no fill rows leave the
   * default.
   *
   * \return true when the color was applied, false when the row is not a fill this source can
   * re-fill.
   */
  virtual bool row_color_set(bContext & /*C*/,
                             const StackFocus & /*focus*/,
                             ID & /*owner*/,
                             int /*ordinal*/,
                             const float /*color*/[4],
                             StackColorSession * /*session*/) const
  {
    return false;
  }

  /**
   * Live preview for a fill-color picker: show \a color on the fill row at \a ordinal without
   * recording it and without pushing an undo step.
   *
   * Session handling is the same as #row_color_set. Unlike it, a refusal here must stay
   * silent: this runs per picker tick, and every tick reporting would spam the status bar.
   * Sources with no fill rows leave the default.
   *
   * \return true when the preview was shown, false when the row is not a fill this source can
   * preview.
   */
  virtual bool row_color_preview(bContext & /*C*/,
                                 const StackFocus & /*focus*/,
                                 ID & /*owner*/,
                                 int /*ordinal*/,
                                 const float /*color*/[4],
                                 StackColorSession * /*session*/) const
  {
    return false;
  }
};

/**
 * The mutations a #StackSource's rows support.
 *
 * Split out from #StackSource because reading a stack and writing to one are different
 * questions: every source answers the first, not every source need answer the second, and an
 * interface sized for both was a source with nothing to edit away from sixteen stub overrides of
 * methods it could never sensibly implement. A source with something to write returns one of
 * these from #StackSource::editor; one with nothing to write leaves it null.
 */
class StackEditor {
 public:
  virtual ~StackEditor() = default;

  /**
   * The section identifier a row of this stack shows by default, or empty when its rows have no
   * sections to switch between. The row verbs switch a row back to it when the section it showed
   * is gone -- after a removed mask, for one.
   */
  virtual StringRefNull default_section_id() const
  {
    return "";
  }

  /**
   * Whether the rows of \a owner can change places at all.
   *
   * Separate from #StackSource::is_editable because order is not always editable even when values
   * are: a paint stack whose chain is shared with another node can have its opacity changed and
   * not its order.
   */
  virtual bool can_reorder(const ID & /*owner*/) const
  {
    return false;
  }

  /** Move the row at \a from_ordinal so that it ends up at \a to_ordinal. */
  virtual bool row_reorder(bContext & /*C*/,
                           const StackFocus & /*focus*/,
                           ID & /*owner*/,
                           int /*from_ordinal*/,
                           int /*to_ordinal*/) const
  {
    return false;
  }

  /**
   * The kinds of rows this editor can create, in the order #row_add reads them back: the \a
   * index-th entry of this list is what #row_add's \a kind names.
   *
   * Empty by default: a source with nothing to declare gets no Add anywhere, instead of an Add
   * that always refuses -- see #can_edit for how much the rest of the editing vocabulary asks.
   */
  virtual void add_kinds(Vector<StackAddKindInfo> & /*r_kinds*/) const {}

  /**
   * The kinds an Effects menu offers, one entry per thing it can lay.
   *
   * Default: the corrections of #add_kinds, unchanged. An editor whose vocabulary repeats a
   * correction per target it can hang on overrides this to fold the repeats into one entry,
   * emitting the concrete role the current context asks for. Only the menu resolves the role;
   * #row_add creates exactly the kind it is handed.
   *
   * This is the vocabulary of `OUTLINER_OT_stack_layer_effect_add` alone -- a UI menu whose
   * identifiers follow the active target. The full operator, `stack_layer_add`, keeps the stable
   * list scripts can name.
   */
  virtual void effect_menu_kinds(bContext & /*C*/, Vector<StackEffectMenuKind> &r_kinds) const
  {
    Vector<StackAddKindInfo> kinds;
    add_kinds(kinds);
    for (const int64_t index : kinds.index_range()) {
      if (kinds[index].is_effect) {
        StackEffectMenuKind menu;
        menu.kind = int(index);
        menu.info = std::move(kinds[index]);
        r_kinds.append(std::move(menu));
      }
    }
  }

  /**
   * Create a row of \a kind -- a place in this editor's own #add_kinds list -- placed relative to
   * the row \a ordinal names: directly above it, or, when that row is a folder, inside it. -1
   * names no row and puts the new one on top of the stack.
   *
   * \a ordinal is the row the Add was invoked on, not a position to land at: a source resolves
   * "above" or "into" itself, since only it knows whether a row is a folder and where its
   * contents live.
   *
   * A source that has its own "+" elsewhere in the UI leaves this at its default rather than
   * duplicating it: shape keys are added from the Object Data properties, and a second button that
   * does the same thing in a different place is a second thing to keep in step.
   *
   * \return the ordinal of the new row, or -1 when nothing was created.
   */
  /**
   * \a args carries what the kind asked for in #StackAddKindInfo -- a color, a source
   * data-block -- and defaults to empty for a source whose kinds ask for nothing.
   */
  virtual int row_add(bContext & /*C*/,
                      const StackFocus & /*focus*/,
                      ID & /*owner*/,
                      int /*kind*/,
                      int /*ordinal*/,
                      const StackAddArgs & /*args*/ = {}) const
  {
    return -1;
  }

  /** The row's action button was pressed. Sources without an action need not implement this. */
  virtual bool row_action(bContext & /*C*/,
                          ID & /*owner*/,
                          int /*ordinal*/,
                          const StackRow & /*row*/) const
  {
    return false;
  }

  /** Turn the row at \a ordinal on or off. */
  virtual bool row_set_enabled(bContext & /*C*/,
                               const StackFocus & /*focus*/,
                               ID & /*owner*/,
                               int /*ordinal*/,
                               bool /*enable*/) const
  {
    return false;
  }

  /** Protect the row at \a ordinal from painting, or lift that protection. */
  virtual bool row_set_locked(bContext & /*C*/,
                              const StackFocus & /*focus*/,
                              ID & /*owner*/,
                              int /*ordinal*/,
                              bool /*locked*/) const
  {
    return false;
  }

  /**
   * Copy the row at \a ordinal, putting the copy directly above it.
   *
   * The Outliner selects and addresses the copy by that promise; a source that leaves its copy
   * anywhere else is wrong, and no caller here papers over the wrong position.
   *
   * \return the ordinal of the copy, or -1 when nothing was created.
   */
  virtual int row_duplicate(bContext & /*C*/,
                            const StackFocus & /*focus*/,
                            ID & /*owner*/,
                            int /*ordinal*/) const
  {
    return -1;
  }

  /** Rename the row at \a ordinal. Sources whose rows are named by something else refuse. */
  virtual bool row_rename(bContext & /*C*/,
                          const StackFocus & /*focus*/,
                          ID & /*owner*/,
                          int /*ordinal*/,
                          StringRefNull /*name*/) const
  {
    return false;
  }

  /** Take the row at \a ordinal out of the stack. */
  virtual bool row_remove(bContext & /*C*/,
                          const StackFocus & /*focus*/,
                          ID & /*owner*/,
                          int /*ordinal*/) const
  {
    return false;
  }

  /**
   * Move the row at \a from_ordinal next to the row at \a anchor_ordinal.
   *
   * What a drop expresses: a place beside a row rather than a position in the list. A source that
   * nests its rows needs this, because "into that group, at the top" is not a position any row is
   * numbered by. Sources that only ever show a flat list can leave it to #row_reorder.
   *
   * \param r_ordinal: when given, receives the ordinal the moved row has afterwards -- a move
   * renumbers rows past it, so a caller that wants to keep it selected needs this.
   */
  virtual bool row_move(bContext & /*C*/,
                        const StackFocus & /*focus*/,
                        ID & /*owner*/,
                        int /*from_ordinal*/,
                        int /*anchor_ordinal*/,
                        StackMovePlace /*place*/,
                        int * /*r_ordinal*/ = nullptr) const
  {
    return false;
  }

  /**
   * Paste a copy of the sub-row at \a source_ordinal (a correction or a mask item) onto the row
   * \a target_ordinal, which may belong to another layer than the source: the way a duplicate cannot,
   * since it stays where it was made.
   *
   * \return the ordinal of the copy; -1 when the paste was refused; #STACK_PASTE_NOT_APPLICABLE when
   * the source is an ordinary row, which the caller duplicates and moves as it always did.
   */
  virtual int row_paste_correction(bContext & /*C*/,
                                   const StackFocus & /*focus*/,
                                   ID & /*owner*/,
                                   int /*source_ordinal*/,
                                   int /*target_ordinal*/) const
  {
    return STACK_PASTE_NOT_APPLICABLE;
  }

  /**
   * Whether a copy of \a source can be pasted into the row \a target_ordinal of \a owner.
   *
   * The clipboard's copy-paste pair asks this before it asks #rows_paste_into, so a source that
   * cannot take a kind of row answers here rather than by refusing mid-paste. The default of
   * false is what a source with no paste vocabulary of its own keeps.
   */
  virtual bool can_paste_into(const StackReadContext & /*ctx*/,
                              const StackFocus & /*focus*/,
                              const ID & /*owner*/,
                              const StackItemIdentity & /*source*/,
                              int /*target_ordinal*/) const
  {
    return false;
  }

  /**
   * Paste copies of \a sources into the row \a target_ordinal, keeping their order.
   *
   * Every copy is a new row the way a duplicate makes one, and \a r_created receives the
   * identities the copies are addressed by afterwards, in the order the sources name them.
   * Sources that name rows this source has none of are left out rather than taken down with the
   * rest; what was skipped travels through \a reports, which the caller owns.
   *
   * \return true when at least one copy was made.
   */
  virtual bool rows_paste_into(bContext & /*C*/,
                               const StackFocus & /*focus*/,
                               ID & /*owner*/,
                               Span<StackItemIdentity> /*sources*/,
                               int /*target_ordinal*/,
                               Vector<StackItemIdentity> & /*r_created*/,
                               ReportList * /*reports*/) const
  {
    return false;
  }

  /**
   * The grouping half of this editor -- folders, merging, masks -- or null when this source's rows
   * have no grouping vocabulary at all. The verbs live in #StackGroupingEditor; a caller asks for
   * it the same way it asks for this editor, and treats a null the same as a verb that refuses.
   */
  virtual const StackGroupingEditor *grouping() const
  {
    return nullptr;
  }

  /**
   * The color-editing half of this editor -- re-filling a fill row's maps -- or null when this
   * source's rows have no fill vocabulary at all. The verbs live in #StackColorEditor; a caller
   * asks for it the same way it asks for #grouping, and treats a null the same as a verb that
   * refuses.
   */
  virtual const StackColorEditor *color() const
  {
    return nullptr;
  }
};

/**
 * One kind of stack the display mode can show.
 *
 * Implementations are stateless with respect to the tree: they are asked to describe the rows and
 * to act on one, never to remember which is selected. Whatever runtime state activation needs --
 * the paint source has a paint-target owner, for instance -- belongs to the implementation and is
 * dropped through #undo_reset.
 */
class StackSource {
 public:
  virtual ~StackSource() = default;

  virtual eSpaceOutliner_StackSource type() const = 0;
  virtual StringRefNull ui_name() const = 0;

  /**
   * The unique name the source is addressed by: a runtime-registered source registered under its
   * idname, a built-in named after its enum item's identifier.
   *
   * This is what a file's #SpaceOutliner::stack_source_idname names for a custom source, what
   * scripts address the source by, and what a row decorator matches against. The DNA enum only
   * says "custom"; this says which.
   */
  virtual StringRefNull idname() const
  {
    return "";
  }

  /**
   * Whether the header offers the source's sub-selection picker (the built-in stacks' material
   * chooser). A source whose stack always belongs to the object answers false, and the header
   * keeps only Pin; the built-ins all answer true.
   */
  virtual bool use_sub_selection() const
  {
    return true;
  }

  /**
   * Whether the source's own edits carry undo steps of their making: a Python source mutates
   * through its data's own operators, whose steps already record each change. The shared edit
   * dispatcher pushes its step only for a source that answers false here, so a click never costs
   * two undo presses. The built-ins mutate in place and answer false.
   */
  virtual bool pushes_own_undo_steps() const
  {
    return false;
  }

  /**
   * Whether \a object contributes a stack of this kind, for the object overview.
   */
  virtual bool object_has_stack(const StackReadContext &ctx, Object &object) const = 0;

  /**
   * A cache key for this source's #object_has_stack answer on \a object, or #std::nullopt when
   * the answer must not be cached.
   *
   * A source whose answer is a pure function of the object's identity and its data may key it
   * here; the key has to change whenever the answer can. The default names no key: a source that
   * does not opt in is called on every ask, exactly as before.
   *
   * Pure computation over the object and its data only. No Python, no bContext and no global
   * lookups belong in here -- the key is evaluated on every #object_has_stack call even on a
   * cache hit, and anything slow in it is the cache defeated. What the key covers is the
   * source's own knowledge: an answer that depends on anything the key does not read goes stale
   * silently.
   */
  virtual std::optional<uint64_t> object_stack_key(const StackReadContext & /*ctx*/,
                                                   const Object & /*object*/) const
  {
    return std::nullopt;
  }

  /**
   * The data-block whose preview the object row in the overview shows, or null.
   *
   * The overview lists the objects that have a stack of this source, and an object row reads as
   * its stack: for paint layers that is the active material. A source without such a
   * representative leaves the default, and the row keeps the plain object icon.
   */
  virtual ID *object_preview_id(const StackReadContext & /*ctx*/, Object & /*object*/) const
  {
    return nullptr;
  }

  /** The data-block whose stack \a focus resolves to, or null when there is nothing to show. */
  virtual ID *owner_get(const StackReadContext &ctx, const StackFocus &focus) const = 0;

  /**
   * The sub-selections #StackFocus::sub_index can take on \a focus's object, in index order.
   *
   * What a sub-index *means* is the source's own business -- a material slot for paint layers,
   * nothing at all for shape keys -- so this is how the UI offers the choice without knowing.
   * Leaving it empty means the object has one stack and no choice to make.
   */
  virtual void sub_selections_get(const StackReadContext & /*ctx*/,
                                  const StackFocus & /*focus*/,
                                  Vector<StackSubSelection> & /*r_items*/) const
  {
  }

  /**
   * The sub-index to focus when the caller did not name one (-1 asks for "the default").
   *
   * Lets the source pick the object's own current choice -- the active material slot for paint
   * layers -- so the generic focus code never reads it. -1, the default, keeps the unresolved
   * "active" meaning.
   *
   * It must answer the source's *current* choice, not a fixed starting value: every tree build
   * mirrors it into the focus (#outliner_stack_focus_sub_index_sync), so a source whose default
   * differs from what the user picked would have the pick overwritten.
   */
  virtual int default_sub_index(const StackReadContext & /*ctx*/,
                                const StackFocus & /*focus*/) const
  {
    return -1;
  }

  /**
   * The icon drawn, at preview size, in a preview slot that has nothing to show yet
   * (#StackRowPreview::is_blank) and for a row without any slot. Sources whose rows are not
   * textures override it with something that reads right for their data.
   */
  virtual int empty_preview_icon() const;

  /**
   * The icon of the button that opens an object's stack from the View Layer rows. Sources whose
   * stack has a recognizable tool or data icon override it.
   */
  virtual int focus_button_icon() const;

  /**
   * Whether an object that has this source's stack offers the Focus Stack button among the row's
   * inline icons even when another source is picked.
   *
   * True by default: an enabled add-on is the reason the stack exists, and the picked source must
   * not hide it. A source whose stack sits on a common enough kind of object that the button
   * would read as clutter on nearly every row -- shape keys -- opts out, and shows the button
   * only while it is the picked one.
   */
  virtual bool shows_focus_button_always() const
  {
    return true;
  }

  /**
   * The side effects of choosing a sub-selection, in the data themselves.
   *
   * Changing the material slot has to move #Object::actcol along with it, or the brush stays on
   * the material it was on. A source without such a notion -- shape keys, whose choice lives in
   * #Object.shapenr and moves with the row, not with the sub-index -- keeps the no-op default.
   */
  virtual void sub_selection_apply(bContext & /*C*/,
                                   const StackFocus & /*focus*/,
                                   Object & /*object*/) const
  {
  }

  /**
   * A value that changes whenever #rows_build would produce something different.
   *
   * Must be cheap: it is computed on every tree rebuild, and the whole point of it is to avoid
   * rebuilding a model that did not change.
   *
   * The contract has a second half, and a source that ignores it builds rows that go stale
   * silently: #notifier_invalidates must answer true for every notifier category that can reach
   * an input of this hash. The space routes an answered notifier to a full invalidation and
   * redraw; an unanswered one leaves the cached rows standing until some unrelated event triggers
   * a rebuild -- and if the hash covers the changed input, that rebuild still catches it, but only
   * by luck of the user touching something else. Say in #notifier_invalidates's own comment which
   * notifiers carry which inputs, so the next source does not have to rediscover the wiring.
   */
  virtual uint64_t state_hash(const StackReadContext &ctx, const ID &owner) const = 0;

  virtual bool rows_build(const StackReadContext &ctx,
                          const StackFocus &focus,
                          ID &owner,
                          Vector<StackRow> &r_rows) const = 0;

  /** Whether the stack may be edited at all: not linked, not an override. */
  virtual bool is_editable(const ID &owner) const = 0;

  virtual StackColumnLayout column_layout() const = 0;

  /**
   * Whether this source's rows carry a painting lock, which the Options popup can show as a column.
   * A source without it reserves no room and draws no toggle, whatever the space's flag says.
   */
  virtual bool supports_row_lock() const
  {
    return false;
  }

  /** Make the row the thing the rest of Blender acts on. */
  virtual bool row_activate(
      bContext &C, const StackFocus &focus, ID &owner, int ordinal, const StackRow &row) const = 0;

  /**
   * Whether the active row may change right now, checked BEFORE the Outliner moves its own
   * selection or mutates a row into a new active one. A source whose live tool writes into the
   * active row refuses while that tool runs and reports why; the tree-store highlight then never
   * runs ahead of the data. \a row is the row about to become active, or null when the caller is
   * about to activate a row that does not exist yet (an Add, a duplicate, a paste).
   *
   * The name asks a question, but this is not promised to be a pure check: a source may COMMIT a
   * session to let the switch through (the paint-layers source does, when the user preference
   * asks for it).
   */
  virtual bool row_switch_allowed(bContext & /*C*/,
                                  const StackFocus & /*focus*/,
                                  ID & /*owner*/,
                                  const StackRow * /*row*/) const
  {
    return true;
  }

  virtual bool row_is_active(const StackReadContext &ctx,
                             const StackFocus &focus,
                             const ID &owner,
                             const StackRow &row) const = 0;

  /**
   * The row's multiple-selection state, for a source that keeps selection in its own data.
   *
   * #nullopt means the source has no opinion and the tree store's selection stands, which is what
   * every source that leaves selection to the Outliner answers. A source that answers a value has
   * the tree store's selected and active flags rebuilt from #row_is_selected / #row_is_active on
   * every build, so a selection made in another editor reaches the rows.
   */
  virtual std::optional<bool> row_is_selected(const StackReadContext & /*ctx*/,
                                              const StackFocus & /*focus*/,
                                              const ID & /*owner*/,
                                              const StackRow & /*row*/) const
  {
    return std::nullopt;
  }

  /**
   * Write one row's selection into the source's data, for a source that answered
   * #row_is_selected. Called after the Outliner changed its tree-store selection, so the two
   * stay the same way round. \return whether the data changed.
   */
  virtual bool row_set_selected(bContext & /*C*/,
                                const StackFocus & /*focus*/,
                                ID & /*owner*/,
                                const StackRow & /*row*/,
                                bool /*select*/) const
  {
    return false;
  }

  /** Double-click on a sub-row. Sources with no sub-rows need not implement this. */
  virtual bool sub_row_activate(bContext & /*C*/,
                                const StackFocus & /*focus*/,
                                ID & /*owner*/,
                                const StackRow & /*row*/,
                                const StackSubRow & /*sub_row*/) const
  {
    return false;
  }

  /**
   * A single click landed on a preview slot naming a content section, right after #row_activate
   * already ran for the row it belongs to. Sources with nothing extra to do on a preview click
   * need not implement this.
   */
  virtual bool preview_activate(bContext & /*C*/,
                                ID & /*owner*/,
                                const StackRow & /*row*/,
                                StringRef /*section_id*/) const
  {
    return false;
  }

  /** Undo the effect of #row_activate on the rest of the file. */
  virtual bool target_clear(bContext & /*C*/) const
  {
    return false;
  }

  /**
   * Drop runtime state an undo step invalidated.
   *
   * Session UIDs survive undo but pointers do not, so anything a source remembers by address is
   * stale here even though it still looks valid.
   */
  virtual void undo_reset() const {}

  /**
   * The object mode that focusing this stack and asking to work on it right away should switch
   * to, or nothing for a source with no such notion -- editing a shape key is not a mode the way
   * painting a layer is.
   */
  virtual std::optional<eObjectMode> focus_object_mode() const
  {
    return std::nullopt;
  }

  /**
   * The tool to activate in the 3D viewport after entering #focus_object_mode, or null to keep
   * whatever tool the mode remembers.
   */
  virtual const char *focus_tool_idname() const
  {
    return nullptr;
  }

  /**
   * Subscribe to whatever this source's rows are read from but the space's own focus properties
   * do not cover, so that an edit made elsewhere -- a node editor, an image editor -- still
   * redraws the stack. Sources whose rows come entirely from \a owner need not implement this.
   */
  virtual void message_subscribe(const wmRegionMessageSubscribeParams & /*params*/) const {}

  /**
   * Whether \a notifier is reason enough to invalidate the cached rows.
   *
   * #NC_WM | #ND_UNDO invalidates regardless of what this returns; a source answers for the
   * data its rows are read from beyond that -- a node edit, an image added or removed.
   *
   * This is the second half of #state_hash's contract: every category that can reach a hash
   * input has to answer true here. Answering narrowly is fine -- a paint source refuses a stroke's
   * #NC_IMAGE | #NA_PAINTING, since pixels are not rows -- but answering false to a category that
   * edits what the rows are read from strands that input: the hash only gets asked again when
   * something else happens to trigger a rebuild. Name the inputs each answer covers, so the
   * pairing stays auditable.
   */
  virtual bool notifier_invalidates(const wmNotifier & /*notifier*/) const
  {
    return false;
  }

  /** What this source does with something dropped onto its stack, or null to accept nothing. */
  virtual const StackDropHandler *drop_handler() const
  {
    return nullptr;
  }

  /** How this source's rows may be mutated, or null when they may not be at all. */
  virtual const StackEditor *editor() const
  {
    return nullptr;
  }

  /**
   * Draw whatever this source adds to the Add dialog's own controls, after the generic ones --
   * a color, a source data-block -- are laid out.
   *
   * The seam owns the two things every Add means: a color for a kind that takes one, and whether
   * a kind that may start empty does. What \a empty means beyond that is the source's: the paint
   * source lists the channels such a row starts with, and offers its palette beside the color.
   * A source with nothing to add leaves the no-op default; it still gets the generic Add.
   *
   * \param kind: the kind being added.
   * \param op: the running operator, whose properties are the controls' storage.
   * \param layout: where to lay the extra controls out.
   * \param empty: the user chose the optional color kind's empty variant.
   */
  virtual void add_kind_draw_extra(bContext & /*C*/,
                                   const StackAddKindInfo & /*kind*/,
                                   wmOperator & /*op*/,
                                   ui::Layout & /*layout*/,
                                   bool /*empty*/) const
  {
  }

  /**
   * Append the options the Add dialog's `fill_channels` property offers, as enum flag items whose
   * values are bits of #StackAddArgs::channel_mask.
   *
   * Built here rather than in the operator file so the generic Add carries no source's channel
   * vocabulary: the operator only asks the space's source, and a source with none leaves the
   * property with no options. May filter against the owner's data, which is why it receives the
   * context rather than being a static table.
   */
  virtual void add_kind_channel_items(bContext & /*C*/,
                                      Vector<EnumPropertyItem> & /*r_items*/) const
  {
  }

  /**
   * Side effects of opening \a owner's stack for editing for the first time after a focus change.
   *
   * Some sources keep part of their model in the data itself -- identities handed out on first
   * read, a shape a legacy file needs converting into -- and those have to be written before the
   * rows can be read. This is that write, done once per focus change as its own explicit, undoable
   * step, rather than as a hidden effect of reading the rows on every redraw. A source whose stack
   * is fully readable as-is leaves the no-op default.
   *
   * The source judges editability itself: a stack that may not be written has no business being
   * fixed up here either.
   *
   * \return true when \a owner's data actually changed, so the caller knows to push an undo step.
   */
  virtual bool focus_will_open(bContext & /*C*/, ID & /*owner*/) const
  {
    return false;
  }

  /**
   * Whether \a owner has an editor at all, and data that editor may currently write to.
   *
   * The one question every one of the removed `can_add` / `can_set_enabled` / `can_mask` /
   * `can_remove` predicates reduced to: none of them ever asked anything #is_editable did not
   * already answer, once "is this implemented at all" became #editor's business instead of a
   * predicate's.
   *
   * A Frozen material, or one whose freeze job is still capturing it, is refused here, without
   * asking its source: every stack-row mutation the Outliner offers goes through this one call,
   * while view-only operations (row activation, selection, expansion) and the Frozen toggle do not.
   */
  bool can_edit(const ID &owner) const;
};

/* The built-in sources. Defined in their own files, listed by `outliner_stack_source.cc`. */
std::unique_ptr<StackSource> stack_source_paint_layers_create();
std::unique_ptr<StackSource> stack_source_shape_keys_create();

/**
 * Register a runtime-created source (a Python-defined one, today).
 *
 * The source stays registered until #stack_source_unregister names it, and is listed after the
 * built-ins everywhere sources are listed. Registration invalidates the cached rows of every
 * outliner so the next build sees it.
 */
void stack_source_register(std::unique_ptr<StackSource> source);
/** Unregister the source \a idname names. False when no such source is registered. */
bool stack_source_unregister(StringRefNull idname);

/** Marks the span of one bridge callback into any registered Python object -- a source's or a row
 * decorator's RNA dispatch. One counter serves both registries, because a guard always enters
 * both: an unregistration that arrives inside any bridge callback parks its object until the
 * outermost #stack_bridge_callback_end has swept every retired one of the two kinds. */
void stack_bridge_callback_begin();
void stack_bridge_callback_end();
/** Whether a bridge callback into a registered Python object is running: an unregistration under
 * this parks its object instead of freeing it, because a callback may still be executing against
 * it. */
bool stack_bridge_callback_active();

/** The registered (non-built-in) source \a idname names, or null. */
const StackSource *stack_source_custom_find(StringRefNull idname);
/** The source -- built-in or registered -- that named itself \a idname, or null. Unlike
 * #stack_source_custom_find this answers for the built-ins too: they carry the identifier their
 * enum item uses. */
const StackSource *stack_source_find(StringRefNull idname);
/** Drop the Python sources' per-frame object-key memos (#StackSourcePython::object_stack_key).
 * The outliner draw calls this when it starts a new tree build, so each draw pass answers the
 * key from Python once per object and the rest of the frame reads the memos. */
void stack_source_python_key_memos_frame_begin();

/** Every source built into this Blender, in the order they are listed to the user. */
Span<const StackSource *> stack_sources_get();
/** The source \a type selects, never null: an unknown type falls back to the first source. */
const StackSource *stack_source_get(eSpaceOutliner_StackSource type);
/** The source a space is currently set to: the custom source its idname names for
 * #SO_STACK_SRC_CUSTOM, the built-in its enum names otherwise. Never null. */
const StackSource *stack_source_for_space(const SpaceOutliner &space_outliner);

/** The section identifier the space's grouping editor keys its mask content by, or empty. */
inline StringRefNull stack_aux_section_id(const SpaceOutliner &space_outliner)
{
  const StackEditor *editor = stack_source_for_space(space_outliner)->editor();
  const StackGroupingEditor *grouping = (editor != nullptr) ? editor->grouping() : nullptr;
  return (grouping != nullptr) ? grouping->aux_section_id() : StringRefNull("");
}

/** The section identifier a row of the space's stack shows by default, or empty. */
inline StringRefNull stack_default_section_id(const SpaceOutliner &space_outliner)
{
  const StackEditor *editor = stack_source_for_space(space_outliner)->editor();
  return (editor != nullptr) ? editor->default_section_id() : StringRefNull("");
}

}  // namespace blender::ed::outliner
