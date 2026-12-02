/* SPDX-FileCopyrightText: 2008 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup spoutliner
 */

#pragma once

#include <memory>
#include <optional>
#include <string>

#include "BLI_map.hh"
#include "BLI_set.hh"
#include "BLI_vector.hh"

#include "DNA_listBase.h"
#include "DNA_vec_types.h"

#include "BLI_function_ref.hh"

#include "RNA_types.hh"

#include "stack_layer/outliner_stack_source.hh"

/* Needed for `tree_element_cast()`. */
#include "tree/tree_element.hh"

namespace blender {

/* internal exports only */

struct ARegion;
struct Collection;
struct EditBone;
struct ID;
struct LayerCollection;
struct Main;
struct Object;
struct Scene;
struct TreeStoreElem;
struct ViewLayer;
struct bContext;
struct bContextDataResult;
struct bPoseChannel;
struct View2D;
struct wmKeyConfig;
struct wmOperatorType;
struct wmDrag;
struct wmDropBox;
struct wmEvent;
struct WorkSpace;

namespace ui {
struct Block;
}  // namespace ui

namespace bke::outliner::treehash {
class TreeHash;
}

enum eTreeStoreElem_Flag : short;

namespace ed::outliner {

class AbstractTreeDisplay;
class AbstractTreeElement;

namespace treehash = bke::outliner::treehash;

struct TreeElement;

/**
 * The part of a stack row's appearance the user controls: whether the row is collapsed, selected
 * and/or active.
 *
 * Keyed by identity (#StackRow::stable_id) rather than by the row's ordinal, because an ordinal is
 * a position and every structural edit recomputes positions -- a collapsed group has to come back
 * collapsed at whatever ordinal it lands on, not hand its state to whichever row moves into its
 * old one.
 */
struct StackRowUiState {
  bool closed = false;
  bool selected = false;
  bool active = false;
  /**
   * Identifier of the currently active content section for this row.
   *
   * Empty means the default section, the first one the row declares. When a row has multiple
   * content sections, this determines which one's sub-rows are shown when the row is expanded. A
   * row switches between its sections by clicking the preview slots that name them.
   *
   * This is UI state, not file data: it persists across tree rebuilds via #StackRow::stable_id,
   * but never enters DNA or survives session restart.
   */
  std::string active_content_section;
};

enum TreeElementInsertType {
  TE_INSERT_BEFORE,
  TE_INSERT_AFTER,
  TE_INSERT_INTO,
};

struct SpaceOutliner_Runtime {
  /** Object to create and manage the tree for a specific display type (View Layers, Scenes,
   * Blender File, etc.). */
  std::unique_ptr<AbstractTreeDisplay> tree_display;

  /* Hash table for tree-store elements, using `(id, type, index)` as key. */
  std::unique_ptr<treehash::TreeHash> tree_hash;

  ListBaseT<ed::outliner::TreeElement> tree = {nullptr, nullptr};

  /* Stack Layers display mode. Transient: none of it is written to a .blend. */

  /** What the stack is pointed at. Interpreted by the space's #ed::outliner::StackSource. */
  ed::outliner::StackFocus stack_focus;
  /** Rows as the source last described them, addressed by #TreeElement through their ordinal. */
  Vector<ed::outliner::StackRow> stack_rows;
  /**
   * Ordinal to index into #stack_rows, rebuilt whenever the rows are: rows are looked up by
   * ordinal many times per redraw, and walking the whole vector for each of those is the kind of
   * cost that only shows up once the stack is large.
   */
  Map<int, int> stack_row_index;
  /**
   * The most buttons any row carries in either button group -- the ones right of the columns, and
   * the ones before the value column -- whose columns are reserved so the buttons line up down
   * the list the way the toggles do. Computed once when the rows are rebuilt: the columns are
   * measured several times a redraw, and walking every row per measure repeats work the rebuild
   * already did.
   */
  int stack_buttons_before_max = 0;
  int stack_buttons_after_max = 0;
  /**
   * The data-block #stack_rows was built from, and the source state it was built at.
   *
   * By session UID rather than by address: a UID names the same data for as long as the session
   * lasts, where a freed data-block's address can come back as a different one and make a stale
   * cache read as current. 0 is "nothing built yet".
   */
  uint32_t stack_owner_uid = 0;
  uint64_t stack_state_hash = 0;
  /**
   * The row-decorator set the rows were built with: a registration or unregistration bumps the
   * module's version, and the next read re-runs the decorators over the rows.
   */
  uint64_t stack_decorators_version = 0;
  bool stack_rows_valid = false;
  /**
   * The rows were re-read since the tree was last built -- an edit's doing -- so the tree store
   * still speaks the previous build's ordinals, and reading it against these rows would attach
   * its state to the wrong ones. #outliner_stack_row_ui_state_sync refuses while this is set;
   * the build that lists these rows clears it.
   */
  bool stack_rows_rebuilt_since_build = false;
  /**
   * Name of the data-block the displayed stack belongs to, as the source last resolved it. Kept
   * for headers and scripts, which ask for it through RNA and have no context of their own to
   * resolve the focus with.
   */
  std::string stack_focus_name;
  /**
   * Who owns the display mode with regard to following the active object's stack. Runtime only,
   * and copied with the space, so a duplicated area keeps following the same way.
   */
  enum class StackFollowState : char {
    /** The display is the follow's to switch: Stack Layers while the object has a stack. */
    Armed = 0,
    /**
     * The follow itself left Stack Layers for the View Layer because the active object has no
     * stack. Only such a visit to the View Layer is left again on its own.
     */
    LeftByFollow,
    /**
     * The user left the stack view by hand (#OUTLINER_OT_stack_layers_back), or picked another
     * mode: the follow stays off until a stack is entered explicitly again.
     */
    ReleasedByUser,
  };
  StackFollowState stack_follow_state = StackFollowState::Armed;
  /**
   * What the user did with each row, by #StackRow::stable_id: survives any renumbering.
   *
   * Clicks and collapses live in the tree store between builds. Read into this map whenever the
   * rows are about to be re-read (#outliner_stack_rows_invalidate) and whenever the tree is
   * rebuilt (#outliner_stack_row_ui_state_sync), it is what carries their state across the
   * rebuild that renumbers them. Rows without a #StackRow::stable_id are left to the tree store,
   * which is what they have always had.
   */
  Map<UUID, StackRowUiState> stack_row_ui_state;
  /**
   * The row identities the last tree build actually listed, for #stack_row_ui_state's cleanup: an
   * entry seen at neither this nor the previous build belongs to a row that is gone.
   */
  Set<UUID> stack_row_ui_state_seen;
  /**
   * A workspace switch brought this screen back with the row state of the moment it was last
   * used, and a row activated somewhere else in the meantime has left it behind. Set by the
   * space listener on the switch's own notifier, and only for a space showing the stack: any
   * other display mode has no row state of its own, and a wish left hanging on it would fire
   * long after the switch. The next Stack Layers tree build consumes it, reading the active row
   * from the source before the remembered state is applied to the rows; a build where the source
   * has no owner, or names no active row, spends the flag all the same and leaves the remembered
   * state standing.
   */
  bool stack_row_ui_needs_resync = false;
  /**
   * Which row the drop under way is pointing at, and how -- what the drag draws as a line or an
   * outline.
   *
   * The Stack Layers rows draw this instead of reading the tree store's #TSE_DRAG_ANY flags: every
   * drop poll in the Outliner clears those flags before deciding, so which of them survives to the
   * next draw depends on the order the window manager happens to poll in. This is written by the
   * stack's own polls only, and read only while a drag is live.
   *
   * By ordinal rather than by #TreeElement, so a tree rebuilt mid-drag leaves nothing dangling;
   * -1 is "no row".
   */
  struct StackDropIndicator {
    int ordinal = -1;
    TreeElementInsertType insert_type = TE_INSERT_BEFORE;
  } stack_drop_indicator;
  /**
   * Where the drop of a data-block under way would land, for the operator that commits it to read
   * back. The poll that drew the line is the pass that owns the question "where is the cursor";
   * the operator asking the tree again would be the same question in a different place, and two
   * answers to one question is how a drop lands somewhere other than where it was promised.
   * An invalid anchor is a drop that named no row.
   */
  struct StackDropAim {
    ed::outliner::StackItemIdentity anchor;
    ed::outliner::StackMovePlace place = ed::outliner::StackMovePlace::Above;
  } stack_drop_aim;

  SpaceOutliner_Runtime() = default;
  /** Copies focus for a duplicated space, not cached tree data. */
  SpaceOutliner_Runtime(const SpaceOutliner_Runtime &);
  ~SpaceOutliner_Runtime() = default;
};

enum TreeTraversalAction {
  /** Continue traversal regularly, don't skip children. */
  TRAVERSE_CONTINUE = 0,
  /** Stop traversal. */
  TRAVERSE_BREAK,
  /** Continue traversal, but skip children of traversed element. */
  TRAVERSE_SKIP_CHILDS,
};

/* #TreeElement::flag */
enum TreeElementFlag {
  TE_ACTIVE = (1 << 0),
  /* Closed items display their children as icon within the row. TE_ICONROW is for
   * these child-items that are visible but only within the row of the closed parent. */
  TE_ICONROW = (1 << 1),
  /** Treat the element as if it had children, e.g. draw an icon to un-collapse it, even if it
   * doesn't. Used where children are lazy-built only if the parent isn't collapsed (see
   * #AbstractTreeDisplay::is_lazy_built()). */
  TE_PRETEND_HAS_CHILDREN = (1 << 2),
  TE_FREE_NAME = (1 << 3),
  TE_DRAGGING = (1 << 4),
  TE_CHILD_NOT_IN_COLLECTION = (1 << 6),
  /* Child elements of the same type in the icon-row are drawn merged as one icon.
   * This flag is set for an element that is part of these merged child icons. */
  TE_ICONROW_MERGED = (1 << 7),
};
ENUM_OPERATORS(TreeElementFlag);

using TreeTraversalFunc = TreeTraversalAction (*)(TreeElement *te, void *customdata);

struct TreeElement {
  TreeElement *next, *prev, *parent;

  /**
   * The new inheritance based representation of the element (a derived type of base
   * #AbstractTreeElement) that should eventually replace #TreeElement. Step by step, data should
   * be moved to it and operations based on the type should become virtual methods of the class
   * hierarchy.
   */
  std::unique_ptr<AbstractTreeElement> abstract_element;

  ListBaseT<TreeElement> subtree;
  int xs, ys;                /* Do selection. */
  /** Where a Stack Layers row draws its name; the rename box sits there, past the preview. */
  int name_xs = 0, name_ys = 0;
  TreeStoreElem *store_elem; /* Element in tree store. */
  TreeElementFlag flag;      /* Flag for non-saved stuff. */
  short index;               /* Index for data arrays. */
  short idcode;              /* From TreeStore id. */
  short xend;                /* Width of item display, for select. */
  const char *name;
  void *directdata; /* Armature Bones, Base, ... */
};

struct TreeElementIcon {
  ID *drag_id, *drag_parent;
  int icon;
};

#define TREESTORE_ID_TYPE(_id) \
  (ELEM(GS((_id)->name), \
        ID_SCE, \
        ID_LI, \
        ID_OB, \
        ID_ME, \
        ID_CU_LEGACY, \
        ID_MB, \
        ID_NT, \
        ID_MA, \
        ID_TE, \
        ID_IM, \
        ID_LT, \
        ID_LA, \
        ID_CA) || \
   ELEM(GS((_id)->name), \
        ID_KE, \
        ID_WO, \
        ID_SPK, \
        ID_GR, \
        ID_AR, \
        ID_AC, \
        ID_BR, \
        ID_PA, \
        ID_GD_LEGACY, \
        ID_LS, \
        ID_LP, \
        ID_CV, \
        ID_PT, \
        ID_VO, \
        ID_GP) || /* Only in blend-file mode ... :/ */ \
   ELEM(GS((_id)->name), \
        ID_SCR, \
        ID_WM, \
        ID_TXT, \
        ID_VF, \
        ID_SO, \
        ID_CF, \
        ID_PAL, \
        ID_MC, \
        ID_WS, \
        ID_MSK, \
        ID_PC, \
        ID_PV))

/* button events */
#define OL_NAMEBUTTON 1

enum eOLDrawState {
  OL_DRAWSEL_NONE = 0,   /* inactive (regular black text) */
  OL_DRAWSEL_NORMAL = 1, /* active object (draws white text) */
  OL_DRAWSEL_ACTIVE = 2, /* active obdata (draws a circle around the icon) */
};

enum eOLSetState {
  OL_SETSEL_NONE = 0,   /* don't change the selection state */
  OL_SETSEL_NORMAL = 1, /* select the item */
  OL_SETSEL_EXTEND = 2, /* select the item and extend (also toggles selection) */
};

/* get TreeStoreElem associated with a TreeElement
 * < a: (TreeElement) tree element to find stored element for
 */
#define TREESTORE(a) ((a)->store_elem)

/* size constants */
#define OL_Y_OFFSET 2

#define OL_TOG_USER_BUTS_USERS (UI_UNIT_X * 1.2f + V2D_SCROLL_WIDTH)

#define OL_RNA_COLX (UI_UNIT_X * 15)
#define OL_RNA_COL_SIZEX (UI_UNIT_X * 7.5f)
#define OL_RNA_COL_SPACEX (UI_UNIT_X * 2.5f)

/* The outliner display modes that support the filter system.
 * NOTE: keep it synced with `space_outliner.py`. */
#define SUPPORT_FILTER_OUTLINER(space_outliner_) \
  (ELEM((space_outliner_)->outlinevis, SO_VIEW_LAYER, SO_OVERRIDES_LIBRARY))

/* Outliner Searching --
 *
 * Are we looking for something in the outliner?
 * If so finding matches in child items makes it more useful
 *
 * - We want to flag parents to act as being open to filter child matches
 * - and also flag matches so we can highlight them
 * - Flags are stored in TreeStoreElem->flag
 * - Flag options defined in DNA_outliner_types.h
 * - SO_SEARCH_RECURSIVE defined in DNA_space_types.h
 *
 * - NOT in data-blocks view - searching all data-blocks takes way too long
 *   to be useful
 * - not searching into RNA items helps but isn't the complete solution
 */

#define SEARCHING_OUTLINER(sov) ((sov)->search_flags & SO_SEARCH_RECURSIVE)

/* is the current element open? if so we also show children */
#define TSELEM_OPEN(telm, sv) \
  (CHECK_TYPE_INLINE(telm, TreeStoreElem *), \
   (((telm)->flag & TSE_CLOSED) == 0 || \
    (SEARCHING_OUTLINER(sv) && ((telm)->flag & TSE_CHILDSEARCH))))

/**
 * Container to avoid passing around these variables to many functions.
 * Also so we can have one place to assign these variables.
 */
struct TreeViewContext {
  /* Workspace. */
  WorkSpace *workspace;

  Main *bmain;

  /* Scene level. */
  Scene *scene;
  ViewLayer *view_layer;
  LayerCollection *layer_collection;

  /* Object level. */
  /** Avoid `BKE_view_layer_active_object_get` everywhere. */
  Object *obact;
  Object *ob_edit;
  /**
   * The pose object may not be the active object (when in weight paint mode).
   * Checking this in draw loops isn't efficient, so set only once. */
  Object *ob_pose;
};

enum TreeItemSelectAction {
  OL_ITEM_DESELECT = 0,           /* Deselect the item */
  OL_ITEM_SELECT = (1 << 0),      /* Select the item */
  OL_ITEM_SELECT_DATA = (1 << 1), /* Select object data */
  OL_ITEM_ACTIVATE = (1 << 2),    /* Activate the item */
  OL_ITEM_EXTEND = (1 << 3),      /* Extend the current selection */
  OL_ITEM_RECURSIVE = (1 << 4),   /* Select recursively */
};

/* `outliner_tree.cc` */

void outliner_free_tree(ListBaseT<TreeElement> *tree);
void outliner_cleanup_tree(SpaceOutliner *space_outliner);
/**
 * Free \a element and its sub-tree and remove its link in \a parent_subtree.
 *
 * \note Does not remove the #TreeStoreElem of \a element!
 * \param parent_subtree: Sub-tree of the parent element, so the list containing \a element.
 */
void outliner_free_tree_element(TreeElement *element, ListBaseT<TreeElement> *parent_subtree);

/**
 * Main entry point for building the tree data-structure that the outliner represents.
 */
void outliner_build_tree(Main *mainvar,
                         WorkSpace *workspace,
                         Scene *scene,
                         ViewLayer *view_layer,
                         SpaceOutliner *space_outliner,
                         ARegion *region);

TreeElement *outliner_add_collection_recursive(SpaceOutliner *space_outliner,
                                               Collection *collection,
                                               TreeElement *ten);

bool outliner_requires_rebuild_on_select_or_active_change(const SpaceOutliner *space_outliner);

struct IDsSelectedData {
  ListBaseT<LinkData> selected_array;
};

TreeTraversalAction outliner_collect_selected_collections(TreeElement *te, void *customdata);
TreeTraversalAction outliner_collect_selected_objects(TreeElement *te, void *customdata);

/* `outliner_draw.cc` */

/**
 * \param do_rebuild: When false, only the scroll position changed since last draw.
 */
void draw_outliner(const bContext *C, bool do_rebuild);

void outliner_tree_dimensions(SpaceOutliner *space_outliner, int *r_width, int *r_height);

TreeElementIcon tree_element_get_icon(TreeStoreElem *tselem, TreeElement *te);

void outliner_collection_isolate_flag(const Main &bmain,
                                      Scene *scene,
                                      ViewLayer *view_layer,
                                      LayerCollection *layer_collection,
                                      Collection *collection,
                                      PropertyRNA *layer_or_collection_prop,
                                      const char *propname,
                                      bool value);

/**
 * Return the index to use based on the TreeElement ID and object type
 *
 * We use a continuum of indices until we get to the object data-blocks
 * and we then make room for the object types.
 */
int tree_element_id_type_to_index(TreeElement *te);

/* `outliner_select.cc` */
/**
 * Generic call for non-id data to make active in UI
 */
void tree_element_type_active_set(bContext *C,
                                  const TreeViewContext &tvc,
                                  TreeElement *te,
                                  TreeStoreElem *tselem,
                                  eOLSetState set,
                                  bool recursive);
/**
 * Generic call for non-id data to check the active state in UI.
 */
eOLDrawState tree_element_type_active_state_get(const TreeViewContext &tvc,
                                                const TreeElement *te,
                                                const TreeStoreElem *tselem);
/**
 * Generic call for ID data check or make/check active in UI.
 */
void tree_element_activate(bContext *C,
                           const TreeViewContext &tvc,
                           TreeElement *te,
                           eOLSetState set,
                           bool handle_all_types);
eOLDrawState tree_element_active_state_get(const TreeViewContext &tvc,
                                           const TreeElement *te,
                                           const TreeStoreElem *tselem);

bPoseChannel *outliner_find_parent_bone(TreeElement *te, TreeElement **r_bone_te);

/**
 * Select the item using the set flags.
 */
void outliner_item_select(bContext *C,
                          SpaceOutliner *space_outliner,
                          TreeElement *te,
                          short select_flag);

/**
 * Find if x coordinate is over an icon or name.
 */
bool outliner_item_is_co_over_name_icons(const TreeElement *te, float view_co_x);
bool outliner_item_is_co_over_icon(const TreeElement *te, float view_co_x);
/**
 * Find if x coordinate is over element name.
 */
bool outliner_item_is_co_over_name(const TreeElement *te, float view_co_x);
/**
 * Find if x coordinate is over element disclosure toggle.
 */
bool outliner_item_is_co_within_close_toggle(const TreeElement *te, float view_co_x);
bool outliner_is_co_within_mode_column(SpaceOutliner *space_outliner, const float view_mval[2]);

/**
 * Toggle the item's interaction mode if supported.
 */
void outliner_item_mode_toggle(bContext *C,
                               const TreeViewContext &tvc,
                               TreeElement *te,
                               bool do_extend);

/* `outliner_edit.cc` */
using outliner_operation_fn = FunctionRef<void(bContext *C,
                                               ReportList *reports,
                                               Scene *scene,
                                               TreeElement *te,
                                               TreeStoreElem *tsep,
                                               TreeStoreElem *tselem)>;

/**
 * \param recurse_selected: Set to false for operations which are already
 * recursively operating on their children.
 */
void outliner_do_object_operation_ex(bContext *C,
                                     ReportList *reports,
                                     Scene *scene,
                                     SpaceOutliner *space_outliner,
                                     ListBaseT<TreeElement> *lb,
                                     outliner_operation_fn operation_fn,
                                     bool recurse_selected);
void outliner_do_object_operation(bContext *C,
                                  ReportList *reports,
                                  Scene *scene,
                                  SpaceOutliner *space_outliner,
                                  ListBaseT<TreeElement> *lb,
                                  outliner_operation_fn operation_fn);

int outliner_flag_is_any_test(ListBaseT<TreeElement> *lb, eTreeStoreElem_Flag flag, int curlevel);
/**
 * Set or unset \a flag for all outliner elements in \a lb and sub-trees.
 * \return if any flag was modified.
 */
bool outliner_flag_set(SpaceOutliner &space_outliner, eTreeStoreElem_Flag flag, short set);
bool outliner_flag_set(ListBaseT<TreeElement> &lb, eTreeStoreElem_Flag flag, short set);
bool outliner_flag_flip(SpaceOutliner &space_outliner, eTreeStoreElem_Flag flag);
bool outliner_flag_flip(ListBaseT<TreeElement> &lb, eTreeStoreElem_Flag flag);

void item_rename_fn(bContext *C,
                    ReportList *reports,
                    Scene *scene,
                    TreeElement *te,
                    TreeStoreElem *tsep,
                    TreeStoreElem *tselem);
void lib_relocate_fn(bContext *C,
                     ReportList *reports,
                     Scene *scene,
                     TreeElement *te,
                     TreeStoreElem *tsep,
                     TreeStoreElem *tselem);
void lib_reload_fn(bContext *C,
                   ReportList *reports,
                   Scene *scene,
                   TreeElement *te,
                   TreeStoreElem *tsep,
                   TreeStoreElem *tselem);

void id_delete_tag_fn(bContext *C,
                      ReportList *reports,
                      Scene *scene,
                      TreeElement *te,
                      TreeStoreElem *tsep,
                      TreeStoreElem *tselem);
void id_remap_fn(bContext *C, TreeStoreElem *tselem);

/**
 * To retrieve coordinates with redrawing the entire tree.
 */
void outliner_set_coordinates(const ARegion *region, SpaceOutliner *space_outliner);

/**
 * Open or close a tree element, optionally toggling all children recursively.
 */
void outliner_item_openclose(TreeElement *te, bool open, bool toggle_all);

void outliner_scroll_to_active(const bContext *C,
                               SpaceOutliner *space_outliner,
                               ARegion *region,
                               TreeViewContext *tvc);

/* `outliner_dragdrop.cc` */

/**
 * Region drop-box definition.
 */
void outliner_dropboxes();

void OUTLINER_OT_item_drag_drop(wmOperatorType *ot);
void OUTLINER_OT_parent_drop(wmOperatorType *ot);
void OUTLINER_OT_parent_clear(wmOperatorType *ot);
void OUTLINER_OT_scene_drop(wmOperatorType *ot);
void OUTLINER_OT_material_drop(wmOperatorType *ot);
void OUTLINER_OT_datastack_drop(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_drop(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_id_drop(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_channel_image_assign(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_specular_convert(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_channel_map_encoding(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_image_copy(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_image_paste(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_material_copy(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_material_paste(wmOperatorType *ot);
void OUTLINER_OT_collection_drop(wmOperatorType *ot);

/* ...................................................... */

void OUTLINER_OT_highlight_update(wmOperatorType *ot);

void OUTLINER_OT_item_activate(wmOperatorType *ot);
void OUTLINER_OT_item_openclose(wmOperatorType *ot);
void OUTLINER_OT_item_rename(wmOperatorType *ot);
void OUTLINER_OT_lib_relocate(wmOperatorType *ot);
void OUTLINER_OT_lib_reload(wmOperatorType *ot);

void OUTLINER_OT_id_delete(wmOperatorType *ot);
void OUTLINER_OT_id_linked_relocate(wmOperatorType *ot);

void OUTLINER_OT_show_one_level(wmOperatorType *ot);
void OUTLINER_OT_show_active(wmOperatorType *ot);
void OUTLINER_OT_show_hierarchy(wmOperatorType *ot);

void OUTLINER_OT_select_box(wmOperatorType *ot);
void OUTLINER_OT_select_walk(wmOperatorType *ot);

void OUTLINER_OT_select_all(wmOperatorType *ot);
void OUTLINER_OT_expanded_toggle(wmOperatorType *ot);
void OUTLINER_OT_start_filter(wmOperatorType *ot);
void OUTLINER_OT_clear_filter(wmOperatorType *ot);

void OUTLINER_OT_scroll_page(wmOperatorType *ot);

void OUTLINER_OT_keyingset_add_selected(wmOperatorType *ot);
void OUTLINER_OT_keyingset_remove_selected(wmOperatorType *ot);

void OUTLINER_OT_drivers_add_selected(wmOperatorType *ot);
void OUTLINER_OT_drivers_delete_selected(wmOperatorType *ot);

/* `outliner_stack_layers.cc` */

/** The subset of the context a #ed::outliner::StackSource is allowed to read. */
ed::outliner::StackReadContext outliner_stack_read_context(const bContext &C);
/** Drop the cached rows so the next rebuild asks the source again. */
void outliner_stack_rows_invalidate(SpaceOutliner &space_outliner);
/**
 * Read the tree store's per-row state back into #SpaceOutliner_Runtime::stack_row_ui_state, keyed
 * by identity, so the tree build that follows can re-attach it however the ordinals moved.
 *
 * The tree the tree store was filled by is gone by the time a build starts; its rows are not, and
 * the caller passes the owner they belong to, which is what keys the tree store entries. A build
 * whose rows were already re-read under it (an edit that just ran) must not call this: the tree
 * store still speaks the old ordinals, and the map is already up to date.
 */
void outliner_stack_row_ui_state_sync(SpaceOutliner &space_outliner, const ID &owner);
/**
 * Read the tree store's per-row state into #SpaceOutliner_Runtime::stack_row_ui_state without the
 * guards #outliner_stack_row_ui_state_sync applies.
 *
 * The click handler calls this right after the generic selection so the state an edit is about to
 * rebuild from already names the clicked row, even when the rows were re-read under it.
 */
void outliner_stack_row_ui_state_capture_now(SpaceOutliner &space_outliner, const ID &owner);
/**
 * Write the tree store's selection back into a source that keeps its own, one row at a time.
 *
 * The Outliner's tree store is what the user clicked; a source whose #row_is_selected answered the
 * build keeps selection in its data instead, so the two are made the same way round here, right
 * after the generic selection code has settled the flags. Sends the same redraw a data change does,
 * which also refreshes the Properties tree.
 *
 * \return whether the source's data changed.
 */
bool outliner_stack_row_selection_flush(bContext &C, SpaceOutliner &space_outliner, ID &owner);
/**
 * Drop the #stack_row_ui_state entries seen at neither of the last two builds -- a row removed
 * from the stack has nobody left to remember.
 *
 * \param seen: the identities the build that is just finishing listed.
 */
void outliner_stack_row_ui_state_prune(SpaceOutliner_Runtime &runtime, Set<UUID> &&seen);

/**
 * Get the active content section identifier for the given row.
 *
 * Returns the active section ID from UI state, or empty for the default section (the first one
 * the row declares). Falls back to the first available section if the stored section no longer
 * exists in the row's current data.
 *
 * The answer names a string the row's own model owns, which outlives the tree build this is read
 * in, so it is a view and not a copy.
 */
StringRef outliner_stack_row_active_section_get(const SpaceOutliner &space_outliner,
                                                const ed::outliner::StackRow &row);

/**
 * Set the active content section for the given row.
 *
 * \param section_id: Identifier of the section to activate; the source declares the identifiers
 *                   its rows use (#StackEditor::default_section_id). Must match a section in the
 *                   row's #StackRow::content_sections.
 * \return true if the section was set, false if the section does not exist in the row.
 */
bool outliner_stack_row_active_section_set(SpaceOutliner &space_outliner,
                                           const ed::outliner::StackRow &row,
                                           StringRefNull section_id);

/** Rebuild #SpaceOutliner_Runtime.stack_rows when the source says its state moved on. */
void outliner_stack_rows_ensure(const ed::outliner::StackReadContext &ctx,
                                SpaceOutliner &space_outliner,
                                ID &owner);
/** The row with this ordinal, or null. */
const ed::outliner::StackRow *outliner_stack_row_find(const SpaceOutliner &space_outliner,
                                                      int ordinal);

/**
 * The row an identity names: the row whose #StackRow::stable_id is \a row_id, else the row at the
 * \a ordinal_hint, else null.
 *
 * Ordinals shift with every edit above a row -- especially across an undo or an operator repeat --
 * while the identity does not, so a caller carrying both reads the identity as the address and
 * keeps the ordinal as the hint for a row the current model knows nothing about.
 */
const ed::outliner::StackRow *outliner_stack_row_resolve(const SpaceOutliner &space_outliner,
                                                         const bUUID &row_id,
                                                         int ordinal_hint);

/**
 * How much larger than an icon a Stack Layers preview draws: the draw paints a thumbnail this many
 * icon heights tall, and everything that aims at one -- tooltips, the hit-test -- scales by the
 * same factor.
 */
constexpr float OUTLINER_STACK_PREVIEW_SCALE = 1.5f;

/** The pixel size of one preview slot, at the current interface scale. */
float outliner_stack_preview_size();
/** The gap between two preview slots. */
float outliner_stack_preview_gap();
/** Width a slot's leading row icon takes, or zero when the first slot replaces it. */
float outliner_stack_leading_icon_width(bool leading_icon);
/** One icon/placeholder scale for a slot, derived from the slot's own height. Large slots give
 * 1.5, compact unit slots fill their square. */
float outliner_stack_slot_icon_scale(const rctf &slot_rect);
/** The size of one preview slot in the space's current row mode. */
float outliner_stack_preview_slot_size(const SpaceOutliner &space_outliner);
/** Whether the space draws its stack rows Large (the default) rather than compact. */
bool outliner_stack_rows_big(const SpaceOutliner &space_outliner);

/**
 * The exact rectangle the draw paints the row's preview slot \a slot_index into, in window
 * coordinates.
 *
 * Geometry shared by the draw that paints it, the tooltips that cover it and the hit-test that
 * reads the cursor against it: all three have to agree to the pixel, so the formula lives in
 * exactly one place. The space decides between the Large slot and the compact unit slot. When the
 * row's first slot keeps the row's own icon, every slot's rectangle sits one icon further right,
 * past that icon.
 *
 * \param row_x: where the row's own content starts, and \a content_y its one-unit content line.
 * Both are passed rather than read off \a te, because #TreeElement.xs and #TreeElement.ys are
 * written by the draw pass at the *end* of the element it is drawing: inside that pass they still
 * hold the previous layout's numbers, and nothing at all the first time a rebuilt tree is drawn.
 * The draw hands over its running position; the passes that run after it read the layout.
 */
rctf outliner_stack_row_preview_rect(const SpaceOutliner &space_outliner,
                                     const ed::outliner::StackRow &row,
                                     float row_x,
                                     float content_y,
                                     int slot_index);

/** The same slot at compact-row size: one unit square, for a row drawn without Large Rows. */
rctf outliner_stack_row_compact_preview_rect(const ed::outliner::StackRow &row,
                                             float row_x,
                                             float content_y,
                                             int slot_index);

/** The rectangle a preview-shaped placeholder -- an object row's or an empty slot's -- draws into:
 * the first slot's geometry, without a leading icon. */
rctf outliner_stack_slot_preview_rect(float row_x, float content_y, int slot_index);

/* -------------------------------------------------------------------- */
/** \name Stack Layers draw pass (outliner_stack_draw.cc)
 *
 * The stack's own drawing lives apart from the tree drawing; these are the entry points the tree
 * drawing itself reaches into, the row metrics shared with the rename field and the hit-tests,
 * and the row-selection predicates the highlight pass reads.
 * \{ */

/** How far outside the preview its frame sits, in pixels before the interface scale. */
constexpr float OUTLINER_STACK_PREVIEW_FRAME_MARGIN = 2.0f;
/** Text shrink of a compact row's column label and value/mode buttons, so they read in one unit. */
constexpr float OUTLINER_STACK_COLUMN_TEXT_SCALE = 0.84f;
/** Width of the value/mode popup, in UI units. */
constexpr float OUTLINER_STACK_COLUMN_POPUP_WIDTH = 7.0f;
/** Vertical breathing room above and below a column button, in pixels before interface scale. */
constexpr float OUTLINER_STACK_COLUMN_BUTTON_PAD_Y = 1.0f;
/** Height of each of the two stacked value/mode buttons in a Large row, in UI units. */
constexpr float OUTLINER_STACK_COLUMN_STACKED_BUTTON_HEIGHT = 0.86f;
/** The gap, in UI units, between the stacked value and mode buttons. */
constexpr float OUTLINER_STACK_COLUMN_STACKED_GAP = 3.2f;

/** Width a Stack Layers row's preview slots occupy, from the leading icon to the last frame. */
float outliner_stack_preview_row_width(bool leading_icon, int num_previews);
/** The same width for compact rows, whose slots are one unit square rather than preview sized. */
float outliner_stack_compact_preview_row_width(bool leading_icon, int num_previews);
/** The row width in the space's current row mode: Large or compact. */
float outliner_stack_preview_row_width(const SpaceOutliner &space_outliner,
                                       bool leading_icon,
                                       int num_previews);
/** Where the one-unit-tall content of a row whose bottom is \a row_bottom sits. */
int stack_row_content_offset(int row_bottom, int row_height);
/** The content line of \a te, from the layout the draw pass wrote. */
int stack_row_content_y(const SpaceOutliner &space_outliner, const TreeElement &te);
/** The x a child of a Stack Layers row is drawn at. */
int stack_child_start_x(const SpaceOutliner &space_outliner, const TreeElement &te, int startx);
/** Whether the row's visibility toggle is drawn inline in the row, rather than in a column. */
bool stack_row_has_inline_toggle(const StackRow *row);

void outliner_draw_stack_row_icons(ui::Block *block,
                                   ARegion *region,
                                   SpaceOutliner *space_outliner,
                                   const bContext &C,
                                   const TreeViewContext &tvc);
/** The width the Stack Layers value, mode, action and toggle columns take at the right edge. */
float outliner_stack_columns_width(const SpaceOutliner &space_outliner);
void outliner_draw_stack_columns(bContext *C,
                                 ui::Block *block,
                                 ARegion *region,
                                 SpaceOutliner *space_outliner,
                                 const TreeViewContext &tvc);
void outliner_draw_stack_row_bands(const ARegion *region,
                                   const SpaceOutliner *space_outliner,
                                   const int startx);

/** The empty-slot placeholder: a faint frame with  icon at preview size. */
void stack_preview_empty_draw(const rctf &preview_rect, int icon, const float alpha_fac);
/** One preview slot filled with \a color, framed like #stack_preview_empty_draw does it. */
void stack_preview_color_draw(const rctf &preview_rect,
                              const float color[4],
                              const float alpha_fac);
/**
 * Draw the rendered preview that the slot names (see #StackRowPreview::render_kind), with its tooltip,
 * through #rendered_preview_draw. Always at full alpha: the picture shows the material the row lays
 * down, and the row's dimming would change its colours. Returns false when the slot names none or
 * there is nothing to preview, leaving its other looks to answer.
 */
bool stack_preview_slot_rendered_draw(const bContext *C,
                                      ui::Block *block,
                                      const rctf &preview_rect,
                                      const StackRowPreview &slot);

/** Whether a Stack Layers row should read as selected (its own row or one of its sub-rows). */
bool stack_layer_row_selected(const TreeElement &te);
/** Whether a Stack Layers row should read as active (its own row, or a sub-row of it). */
bool stack_layer_row_active(const TreeElement &te);
/** Whether any of the tree's stack rows is the active element right now. */
bool stack_tree_has_tse_active(const SpaceOutliner &space_outliner);

/** Shared with the tree drawing: whether \a te draws faded out (its data is linked, hidden...). */
bool element_should_draw_faded(const TreeViewContext &tvc,
                               const SpaceOutliner *space_outliner,
                               const TreeElement *te,
                               const TreeStoreElem *tselem);

/** \} */

/**
 * The identity of the row \a identity names, or -1 when it can no longer be found: the owner or
 * source changed, or the row itself is gone.
 *
 * Resolution matches #StackItemIdentity::row_id first when it is not nil, falling back to
 * #StackItemIdentity::ordinal_hint otherwise -- see #StackItemIdentity.
 */
int outliner_stack_identity_resolve(const ed::outliner::StackReadContext &ctx,
                                    SpaceOutliner &space_outliner,
                                    const ed::outliner::StackItemIdentity &identity);
/** The identity of the row currently at \a ordinal, for #outliner_stack_identity_resolve. */
ed::outliner::StackItemIdentity outliner_stack_identity_of(const SpaceOutliner &space_outliner,
                                                            int ordinal);
/** Ordinals of the stack rows the user has selected, in ascending order. Empty when none are. */
void stack_selected_ordinals_get(SpaceOutliner &space_outliner, blender::Vector<int> &r_ordinals);
/**
 * Remove from \a r_ordinals every row that a folder also in the set already carries, keeping only
 * the roots of the selection. Shared by copy and drag, which both act on whole folders at once.
 */
void stack_ordinals_drop_covered_descendants(const SpaceOutliner &space_outliner,
                                             blender::Vector<int> &r_ordinals);
wmOperatorStatus stack_back_exec(bContext *C, wmOperator *op);
wmOperatorStatus stack_back_invoke(bContext *C, wmOperator *op, const wmEvent *event);
wmOperatorStatus stack_focus_exec(bContext *C, wmOperator *op);
int stack_operator_ordinal_get(bContext &C, SpaceOutliner &space_outliner, wmOperator &op);
wmOperatorStatus stack_row_activate_exec(bContext *C, wmOperator *op);
bool stack_row_activate_poll(bContext *C);
wmOperatorStatus stack_row_move_exec(bContext *C, wmOperator *op);
bool stack_row_reorder_poll(bContext *C);
wmOperatorStatus stack_row_visibility_toggle_exec(bContext *C, wmOperator *op);
bool stack_row_visibility_toggle_poll(bContext *C);
wmOperatorStatus stack_row_lock_toggle_exec(bContext *C, wmOperator *op);


wmOperatorStatus stack_row_mask_exec(bContext *C, wmOperator *op);
wmOperatorStatus stack_row_mask_image_invoke(bContext *C, wmOperator *op, const wmEvent *event);
wmOperatorStatus stack_row_mask_image_exec(bContext *C, wmOperator *op);
wmOperatorStatus stack_row_mask_toggle_exec(bContext *C, wmOperator *op);
bool stack_row_mask_poll(bContext *C);
/** As #stack_row_mask_poll, and the row's mask slot is the one showing: what Toggle and Remove Mask
 * poll with, so the menus list them only while the mask is what is being worked on. */
bool stack_row_mask_section_poll(bContext *C);
/* The Add/Remove operator bodies live in outliner_stack_layers.cc; these are the exec, invoke,
 * poll and itemf hooks the registrations in outliner_stack_layers_ops.cc hand in. */
bool stack_add_poll(bContext *C);
const EnumPropertyItem *stack_add_type_itemf(bContext *C,
                                             PointerRNA * /*ptr*/,
                                             PropertyRNA * /*prop*/,
                                             bool *r_free);
/** As #stack_add_type_itemf, listing only the corrections the main Add Effect list offers. */
const EnumPropertyItem *stack_effect_type_itemf(bContext *C,
                                                PointerRNA * /*ptr*/,
                                                PropertyRNA * /*prop*/,
                                                bool *r_free);
/** The corrections of the "New Effects" submenu: the ones #stack_effect_type_itemf leaves out. */
const EnumPropertyItem *stack_effect_new_type_itemf(bContext *C,
                                                    PointerRNA * /*ptr*/,
                                                    PropertyRNA * /*prop*/,
                                                    bool *r_free);
/** The filters of the "Filter 2" submenu: the Painter-parity set. */
const EnumPropertyItem *stack_effect_filter2_type_itemf(bContext *C,
                                                        PointerRNA * /*ptr*/,
                                                        PropertyRNA * /*prop*/,
                                                        bool *r_free);
/** The corrections of the "Generate Patterns" submenu: the procedural patterns, Gradient apart. */
const EnumPropertyItem *stack_effect_pattern_type_itemf(bContext *C,
                                                        PointerRNA * /*ptr*/,
                                                        PropertyRNA * /*prop*/,
                                                        bool *r_free);
/** The entries of the "Generator Mask" submenu: the generators that read a bake or the mesh. */
const EnumPropertyItem *stack_effect_generator_mask_type_itemf(bContext *C,
                                                               PointerRNA * /*ptr*/,
                                                               PropertyRNA * /*prop*/,
                                                               bool *r_free);
/** The corrections of the "Correction" submenu: the filters of the original list. */
const EnumPropertyItem *stack_effect_correction_type_itemf(bContext *C,
                                                           PointerRNA * /*ptr*/,
                                                           PropertyRNA * /*prop*/,
                                                           bool *r_free);
/** The effects of the "Transform" submenu: the ones that move what the row reads. */
const EnumPropertyItem *stack_effect_transform_type_itemf(bContext *C,
                                                          PointerRNA * /*ptr*/,
                                                          PropertyRNA * /*prop*/,
                                                          bool *r_free);
/** The Anchor Point entries of the Add Effect menu, listed after its submenus. */
const EnumPropertyItem *stack_effect_anchor_type_itemf(bContext *C,
                                                      PointerRNA * /*ptr*/,
                                                      PropertyRNA * /*prop*/,
                                                      bool *r_free);
wmOperatorStatus stack_row_add_exec(bContext *C, wmOperator *op);
wmOperatorStatus stack_row_add_invoke(bContext *C, wmOperator *op, const wmEvent *event);
bool stack_row_add_poll(bContext *C);
void stack_row_add_ui(bContext *C, wmOperator *op);
wmOperatorStatus stack_row_remove_exec(bContext *C, wmOperator *op);
bool stack_row_remove_poll(bContext *C);
bool stack_row_clipboard_poll(bContext *C);
wmOperatorStatus stack_row_copy_exec(bContext *C, wmOperator *op);
wmOperatorStatus stack_row_paste_exec(bContext *C, wmOperator *op);
wmOperatorStatus stack_row_mask_copy_exec(bContext *C, wmOperator *op);
bool stack_row_mask_paste_poll(bContext *C);
wmOperatorStatus stack_row_mask_paste_exec(bContext *C, wmOperator *op);
wmOperatorStatus stack_row_duplicate_exec(bContext *C, wmOperator *op);
wmOperatorStatus stack_rows_group_exec(bContext *C, wmOperator *op);
wmOperatorStatus stack_group_add_exec(bContext *C, wmOperator *op);
wmOperatorStatus stack_row_ungroup_exec(bContext *C, wmOperator *op);
wmOperatorStatus stack_row_merge_down_exec(bContext *C, wmOperator *op);
/** Bake the selected content corrections into a Paint correction texture; one-way. */
wmOperatorStatus stack_corrections_bake_exec(bContext *C, wmOperator *op);
wmOperatorStatus stack_corrections_merge_invoke(bContext *C, wmOperator *op, const wmEvent *event);
wmOperatorStatus stack_correction_texture_invoke(bContext *C,
                                                wmOperator *op,
                                                const wmEvent *event);
bool stack_corrections_merge_poll(bContext *C);
bool stack_correction_texture_poll(bContext *C);
wmOperatorStatus stack_row_rename_exec(bContext *C, wmOperator *op);
wmOperatorStatus stack_row_rename_invoke(bContext *C, wmOperator *op, const wmEvent *event);
const EnumPropertyItem *stack_sub_index_itemf(bContext *C,
                                              PointerRNA * /*ptr*/,
                                              PropertyRNA * /*prop*/,
                                              bool *r_free);
wmOperatorStatus stack_sub_index_set_exec(bContext *C, wmOperator *op);
bool stack_sub_index_set_poll(bContext *C);
void stack_layer_drop_data_init(SpaceOutliner &space_outliner,
                                wmDrag *drag,
                                const TreeStoreElem &tselem);
bool stack_layer_drop_poll(bContext *C, wmDrag *drag, const wmEvent *event);
std::string stack_layer_drop_tooltip(bContext *C, wmDrag *drag, const int xy[2], wmDropBox *drop);
bool stack_id_drop_poll(bContext *C, wmDrag *drag, const wmEvent *event);
std::string stack_id_drop_tooltip(bContext *C, wmDrag *drag, const int xy[2], wmDropBox *drop);

/** The stack's owning data-block for the current focus, or null. */
ID *outliner_stack_owner_get(const ed::outliner::StackReadContext &ctx,
                             SpaceOutliner &space_outliner);
/**
 * The object the space's focus names, resolved for this read: the active object for an empty
 * focus, the pinned one found by session UID otherwise. A focus left naming a deleted object
 * drops itself and the rows cached under it, and the space falls back to the active object.
 */
Object *outliner_stack_focus_object_resolve(const ed::outliner::StackReadContext &ctx,
                                            SpaceOutliner &space_outliner);
/**
 * Point the display at what the active object has: the stack while it has one of the source's kind,
 * and the View Layer while it has none.
 *
 * Only the automatic part of choosing the display: Pin Stack, the space's own switch, a mode the
 * user chose and a view they left by hand all keep it where it is. Returns true when the display
 * mode changed, which the caller has to follow with a tool-header sync and a redraw.
 */
bool outliner_stack_view_follow_active(SpaceOutliner &space_outliner,
                                       const ed::outliner::StackReadContext &ctx);
/**
 * Bring the focus into the shape the readers expect: drop it if its object is gone, name the
 * object of a pinned stack, and write down the sub-selection an empty one stands for.
 *
 * The one place these writes happen, called where the state changes -- the tree build, the active
 * object changing, the pin being turned on -- so the getters and the enum callbacks stay pure.
 */
void outliner_stack_focus_normalize(const ed::outliner::StackReadContext &ctx,
                                    SpaceOutliner &space_outliner);
/**
 * Mirror the focused object's own sub-selection -- its active material slot, for a paint stack --
 * into the runtime index the rows are read with.
 *
 * The object's slot is the one source of truth: the material UI List writes it and the Outliner
 * only mirrors it. Returns true when the index moved, in which case the cached rows belong to
 * another sub-selection and the caller has to let them be rebuilt.
 */
bool outliner_stack_focus_sub_index_sync(const ed::outliner::StackReadContext &ctx,
                                         SpaceOutliner &space_outliner);
/**
 * Make the focused object the active one, so the stack's rows are edited in the context they show.
 *
 * A pinned stack can point at an object the rest of Blender does not have active, and a row is then
 * another object's data: the paint target, the texture-paint slots and every mode-bound operator
 * resolve through the active object. Carrying the object with the row is what Pin ID does for its
 * panels -- the pinned data-block becomes the context its edits are made in.
 *
 * Only a pinned stack is carried: an unpinned one follows the active object already.
 * Returns false only when the change was refused (a live Paint Shape session defers it to its
 * dialog), in which case the caller must not act on the row.
 */
bool outliner_stack_focus_object_carry(bContext &C, SpaceOutliner &space_outliner);
bool outliner_stack_focus_set(bContext *C,
                              SpaceOutliner &space_outliner,
                              Object &object,
                              int sub_index,
                              bool enter_edit_mode);
bool outliner_stack_row_activate(bContext *C, SpaceOutliner &space_outliner, int ordinal);
/**
 * Whether \a ordinal may become the active row now: the source's own pre-switch check, so a live
 * tool that writes into the active row refuses before the Outliner moves its selection. The reason
 * is reported. Not promised to be a pure check: a source may commit a session to let the switch
 * through (the paint-layers source does, when the user preference asks for it).
 */
bool outliner_stack_row_switch_allowed(bContext *C, SpaceOutliner &space_outliner, int ordinal);
/**
 * The same check for an operation about to make a row that does not exist yet the active one (an
 * Add, a duplicate, a paste).
 */
bool outliner_stack_new_row_switch_allowed(bContext *C, SpaceOutliner &space_outliner);
bool outliner_stack_row_preview_activate(bContext *C,
                                         SpaceOutliner &space_outliner,
                                         int ordinal,
                                         StringRef section_id);
bool outliner_stack_sub_row_activate(bContext *C, SpaceOutliner &space_outliner, int nr);
/**
 * Height of one row in pixels.
 *
 * #UI_UNIT_Y everywhere except a Stack Layers row with `SO_SL_SMALL_ROWS` off, which is why every
 * place that steps from one row to the next has to ask rather than assume. Anything that compares
 * a mouse position against a row, walks to the next row, or measures the tree goes through here.
 */
int outliner_tree_element_height(const SpaceOutliner &space_outliner, const TreeElement &te);

/** Ordinal of the row the source reports as active, or -1 when there is none. */
int outliner_stack_active_ordinal_get(const ed::outliner::StackReadContext &ctx,
                                      SpaceOutliner &space_outliner);
bool outliner_stack_row_is_active(const ed::outliner::StackReadContext &ctx,
                                  SpaceOutliner &space_outliner,
                                  int ordinal);
bool outliner_stack_row_reorder(bContext *C,
                                SpaceOutliner &space_outliner,
                                int from_ordinal,
                                int to_ordinal);
/**
 * Move a row next to another one, above it or below it; see #StackSource::row_move.
 *
 * What a drop means, as opposed to the position #outliner_stack_row_reorder takes.
 *
 * \param r_ordinal: when given, receives the ordinal the moved row has afterwards.
 */
bool outliner_stack_row_move(bContext *C,
                             SpaceOutliner &space_outliner,
                             int from_ordinal,
                             int anchor_ordinal,
                             ed::outliner::StackMovePlace place,
                             int *r_ordinal = nullptr);
bool outliner_stack_row_set_enabled(bContext *C,
                                    SpaceOutliner &space_outliner,
                                    int ordinal,
                                    bool enable);
/** Set or clear a row's painting lock. See #StackEditor::row_set_locked. */
bool outliner_stack_row_set_locked(bContext *C,
                                   SpaceOutliner &space_outliner,
                                   int ordinal,
                                   bool locked);
/** Set a row's display color tag; zero clears it. See #StackGroupingEditor::row_color_tag_set. */
bool outliner_stack_row_color_tag_set(bContext *C,
                                      SpaceOutliner &space_outliner,
                                      int ordinal,
                                      int color_tag);
/** Remove a row and everything it carries; see #StackEditor::row_remove. */
bool outliner_stack_row_remove(bContext *C, SpaceOutliner &space_outliner, int ordinal);
/**
 * Create a row of \a kind placed relative to \a ordinal and activate it; see
 * #StackEditor::row_add.
 *
 * \return the new ordinal, or -1 when nothing was created.
 */
int outliner_stack_row_add(bContext *C,
                           SpaceOutliner &space_outliner,
                           int kind,
                           int ordinal,
                           const ed::outliner::StackAddArgs &args = {});
/**
 * The storage a rename field types into for a row, or null when the row cannot be renamed.
 *
 * See #ed::outliner::StackRow::name_buffer: it holds at least #MAX_NAME bytes and outlives the
 * rows, which is what a text button being edited across redraws needs.
 */
char *outliner_stack_row_name_buffer(const SpaceOutliner &space_outliner, int ordinal);
/** Give a row a new name, reporting to the user's status bar when the source refuses. */
bool outliner_stack_row_rename(bContext *C,
                               SpaceOutliner &space_outliner,
                               int ordinal,
                               StringRefNull name);
/** Whether the space's source lets its rows change places right now. */
bool outliner_stack_can_reorder(const bContext &C, SpaceOutliner &space_outliner);
/** Forget whatever the sources remember by address; see #StackSource::undo_reset. */
void outliner_stack_sources_undo_reset();

void OUTLINER_OT_stack_layer_focus(wmOperatorType *ot);
void OUTLINER_OT_stack_row_action(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_clear_target(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_color_tag_set(wmOperatorType *ot);
void OUTLINER_OT_stack_layers_back(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_activate(wmOperatorType *ot);
/** Double-click on a Curve Patch effect row: enter the row's curve-patch tool. */
void OUTLINER_OT_stack_layer_curve_patch_edit(wmOperatorType *ot);
void OUTLINER_OT_stack_column_popup(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_move(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_visibility_toggle(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_lock_toggle(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_mask(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_mask_image(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_mask_toggle(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_add(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_effect_add(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_effect_add_new(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_effect_add_filter2(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_effect_add_pattern(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_effect_add_generator_mask(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_effect_add_correction(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_effect_add_transform(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_effect_add_anchor(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_effect_add_anchor_reader(wmOperatorType *ot);
/** The idnames of the registry-driven Add menus (stack_layer/outliner_stack_add_menu.cc), which
 * the Python root menu (space_outliner.py) spells the same way: they live here once, and the
 * Python test over `bpy.types` fails when one of them is not registered. */
inline constexpr const char *OUTLINER_MENU_STACK_ADD_FAVORITES = "OUTLINER_MT_stack_add_favorites";
inline constexpr const char *OUTLINER_MENU_STACK_ADD_EFFECTS = "OUTLINER_MT_stack_add_effects";
inline constexpr const char *OUTLINER_MENU_STACK_ADD_EFFECT_CORRECTION =
    "OUTLINER_MT_stack_add_effect_correction";
inline constexpr const char *OUTLINER_MENU_STACK_ADD_EFFECT_TRANSFORM =
    "OUTLINER_MT_stack_add_effect_transform";
inline constexpr const char *OUTLINER_MENU_STACK_ADD_EFFECT_FILTER =
    "OUTLINER_MT_stack_add_effect_filter";
inline constexpr const char *OUTLINER_MENU_STACK_ADD_EFFECT_FILTER2 =
    "OUTLINER_MT_stack_add_effect_filter2";
inline constexpr const char *OUTLINER_MENU_STACK_ADD_EFFECT_PATTERN =
    "OUTLINER_MT_stack_add_effect_pattern";
inline constexpr const char *OUTLINER_MENU_STACK_ADD_EFFECT_GENERATOR_MASK =
    "OUTLINER_MT_stack_add_effect_generator_mask";
inline constexpr const char *OUTLINER_MENU_STACK_ADD_EFFECT_ANCHOR =
    "OUTLINER_MT_stack_add_effect_anchor";
/** The root Add menu the module's lists are inlined into. Defined by Python (space_outliner.py),
 * which owns the quick layers and the search over the whole of it; the keymap entry opens it by
 * this name. */
inline constexpr const char *OUTLINER_MENU_STACK_LAYER_ADD = "OUTLINER_MT_stack_layer_add";

/** The pin and the reorder of the Add menu's Favorites submenu
 * (stack_layer/outliner_stack_add_menu.cc). */
void OUTLINER_OT_stack_add_favorite_set(wmOperatorType *ot);
void OUTLINER_OT_stack_add_favorite_reorder(wmOperatorType *ot);
/** Shift+A entry point: opens the Add menu in the paint-material stack only. */
void OUTLINER_OT_stack_add_menu_call(wmOperatorType *ot);
/** Register the registry-driven Add menus: the Favorites and the effect lists
 * (stack_layer/outliner_stack_add_menu.cc). */
void outliner_stack_add_menus_register();
void OUTLINER_OT_stack_layer_remove(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_rename(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_duplicate(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_group(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_group_add(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_ungroup(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_merge_down(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_corrections_merge(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_correction_to_texture(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_copy(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_use_as_brush_source(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_paste(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_mask_copy(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_mask_paste(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_smart_asset_save(wmOperatorType *ot);
/** Create a node group definition and a row of a node-group kind that reads it. */
void OUTLINER_OT_stack_layer_node_group_add(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_smart_mask_apply(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_smart_asset_reload(wmOperatorType *ot);
void OUTLINER_OT_stack_layer_smart_asset_make_unique(wmOperatorType *ot);
void OUTLINER_OT_stack_focus_sub_index(wmOperatorType *ot);

void OUTLINER_OT_orphans_purge(wmOperatorType *ot);
void OUTLINER_OT_orphans_manage(wmOperatorType *ot);

/* `outliner_query.cc` */

/**
 * Iterate over the entire tree (including collapsed sub-elements),
 * probing if any of the elements has a warning to be displayed.
 */
bool outliner_shows_mode_column(const SpaceOutliner &space_outliner);
bool outliner_has_element_warnings(const SpaceOutliner &space_outliner);

/* `outliner_tools.cc` */

void merged_element_search_menu_invoke(bContext *C,
                                       TreeElement *parent_te,
                                       TreeElement *activate_te);

/* Menu only! Calls other operators */

void OUTLINER_OT_operation(wmOperatorType *ot);
void OUTLINER_OT_scene_operation(wmOperatorType *ot);
void OUTLINER_OT_object_operation(wmOperatorType *ot);
void OUTLINER_OT_lib_operation(wmOperatorType *ot);
void OUTLINER_OT_liboverride_operation(wmOperatorType *ot);
void OUTLINER_OT_liboverride_troubleshoot_operation(wmOperatorType *ot);
void OUTLINER_OT_liboverride_property_remove(wmOperatorType *ot);
void OUTLINER_OT_id_operation(wmOperatorType *ot);
void OUTLINER_OT_id_remap(wmOperatorType *ot);
void OUTLINER_OT_id_copy(wmOperatorType *ot);
void OUTLINER_OT_id_paste(wmOperatorType *ot);
void OUTLINER_OT_data_operation(wmOperatorType *ot);
void OUTLINER_OT_animdata_operation(wmOperatorType *ot);
void OUTLINER_OT_action_set(wmOperatorType *ot);
void OUTLINER_OT_constraint_operation(wmOperatorType *ot);
void OUTLINER_OT_modifier_operation(wmOperatorType *ot);
void OUTLINER_OT_delete(wmOperatorType *ot);

/* `outliner_ops.cc` */

void outliner_operatortypes();
void outliner_keymap(wmKeyConfig *keyconf);

/* `outliner_collections.cc` */

bool outliner_is_collection_tree_element(const TreeElement *te);
Collection *outliner_collection_from_tree_element(const TreeElement *te);
void outliner_collection_delete(
    bContext *C, Main *bmain, Scene *scene, ReportList *reports, bool do_hierarchy);

void OUTLINER_OT_collection_new(wmOperatorType *ot);
void OUTLINER_OT_collection_duplicate_linked(wmOperatorType *ot);
void OUTLINER_OT_collection_duplicate(wmOperatorType *ot);
void OUTLINER_OT_collection_hierarchy_delete(wmOperatorType *ot);
void OUTLINER_OT_collection_objects_select(wmOperatorType *ot);
void OUTLINER_OT_collection_objects_deselect(wmOperatorType *ot);
void OUTLINER_OT_collection_link(wmOperatorType *ot);
void OUTLINER_OT_collection_instance(wmOperatorType *ot);
void OUTLINER_OT_collection_exclude_set(wmOperatorType *ot);
void OUTLINER_OT_collection_exclude_clear(wmOperatorType *ot);
void OUTLINER_OT_collection_holdout_set(wmOperatorType *ot);
void OUTLINER_OT_collection_holdout_clear(wmOperatorType *ot);
void OUTLINER_OT_collection_indirect_only_set(wmOperatorType *ot);
void OUTLINER_OT_collection_indirect_only_clear(wmOperatorType *ot);

void OUTLINER_OT_collection_isolate(wmOperatorType *ot);
void OUTLINER_OT_collection_show(wmOperatorType *ot);
void OUTLINER_OT_collection_hide(wmOperatorType *ot);
void OUTLINER_OT_collection_show_inside(wmOperatorType *ot);
void OUTLINER_OT_collection_hide_inside(wmOperatorType *ot);
void OUTLINER_OT_collection_enable(wmOperatorType *ot);
void OUTLINER_OT_collection_disable(wmOperatorType *ot);
void OUTLINER_OT_collection_enable_render(wmOperatorType *ot);
void OUTLINER_OT_collection_disable_render(wmOperatorType *ot);
void OUTLINER_OT_hide(wmOperatorType *ot);
void OUTLINER_OT_unhide_all(wmOperatorType *ot);

void OUTLINER_OT_collection_color_tag_set(wmOperatorType *ot);

/* `outliner_utils.cc` */

void outliner_viewcontext_init(const bContext *C, TreeViewContext *tvc);

/**
 * Try to find an item under y-coordinate \a view_co_y (view-space).
 * \note Recursive
 */
TreeElement *outliner_find_item_at_y(const SpaceOutliner *space_outliner,
                                     const ListBaseT<TreeElement> *tree,
                                     float view_co_y);
/**
 * Collapsed items can show their children as click-able icons. This function tries to find
 * such an icon that represents the child item at x-coordinate \a view_co_x (view-space).
 *
 * \return a hovered child item or \a parent_te (if no hovered child found).
 */
TreeElement *outliner_find_item_at_x_in_row(const SpaceOutliner *space_outliner,
                                            TreeElement *parent_te,
                                            float view_co_x,
                                            bool *r_is_merged_icon,
                                            bool *r_is_over_icon);
/**
 * Find specific item from the trees-tore.
 */
TreeElement *outliner_find_tree_element(ListBaseT<TreeElement> *lb,
                                        const TreeStoreElem *store_elem);
/**
 * Find parent element of te.
 */
TreeElement *outliner_find_parent_element(ListBaseT<TreeElement> *lb,
                                          TreeElement *parent_te,
                                          const TreeElement *child_te);
/**
 * Find tree-store that refers to given ID.
 */
TreeElement *outliner_find_id(SpaceOutliner *space_outliner,
                              ListBaseT<TreeElement> *lb,
                              const ID *id,
                              TreeElementFlag exclude_flags);
TreeElement *outliner_find_posechannel(ListBaseT<TreeElement> *lb, const bPoseChannel *pchan);
TreeElement *outliner_find_editbone(ListBaseT<TreeElement> *lb, const EditBone *ebone);
TreeElement *outliner_search_back_te(TreeElement *te, short idcode);
ID *outliner_search_back(TreeElement *te, short idcode);
/**
 * Iterate over all tree elements (pre-order traversal), executing \a func callback for
 * each tree element matching the optional filters.
 *
 * \param filter_te_flag: If not 0, only TreeElements with this flag will be visited.
 * \param filter_tselem_flag: Same as \a filter_te_flag, but for the TreeStoreElem.
 * \param func: Custom callback to execute for each visited item.
 */
bool outliner_tree_traverse(const SpaceOutliner *space_outliner,
                            ListBaseT<TreeElement> *tree,
                            int filter_te_flag,
                            int filter_tselem_flag,
                            TreeTraversalFunc func,
                            void *customdata);
float outliner_right_columns_width(const SpaceOutliner *space_outliner);
/**
 * Find first tree element in tree with matching tree-store flag.
 */
TreeElement *outliner_find_element_with_flag(const ListBaseT<TreeElement> *lb, short flag);
/**
 * Find if element is visible in the outliner tree, i.e. if all of its parents are expanded.
 * Doesn't check if the item is in view-bounds, for that use #outliner_is_element_in_view().
 */
bool outliner_is_element_visible(const TreeElement *te);
/**
 * Check if the element is displayed within the view bounds. Doesn't check if all parents are
 * open/uncollapsed.
 */
bool outliner_is_element_in_view(const SpaceOutliner &space_outliner,
                                 const TreeElement *te,
                                 const View2D *v2d);
/**
 * Scroll view vertically while keeping within total bounds.
 */
void outliner_scroll_view(SpaceOutliner *space_outliner, ARegion *region, int delta_y);
/**
 * The outliner should generally use #ED_region_tag_redraw_no_rebuild() to avoid unnecessary tree
 * rebuilds. If elements are open or closed, we may still have to rebuild.
 * Upon changing the open/closed state, call this to avoid rebuilds if possible.
 */
void outliner_tag_redraw_avoid_rebuild_on_open_change(const SpaceOutliner *space_outliner,
                                                      ARegion *region);

/* `outliner_sync.cc` */

/**
 * If outliner is dirty sync selection from view layer and sequencer.
 * \return true if active is changed.
 */
bool outliner_sync_selection(const bContext *C,
                             const TreeViewContext &tvc,
                             SpaceOutliner *space_outliner);

/* `outliner_context.cc` */

int outliner_main_region_context(const bContext *C,
                                 const char *member,
                                 bContextDataResult *result);

/**
 * Helper to safely "cast" a #TreeElement to its new C++ #AbstractTreeElement, if possible.
 * \return nullptr if the tree-element doesn't match the requested type \a TreeElementT or the
 *         element doesn't hold a C++ #AbstractTreeElement pendant yet.
 */
template<typename TreeElementT> TreeElementT *tree_element_cast(const TreeElement *te)
{
  static_assert(std::is_base_of_v<AbstractTreeElement, TreeElementT>,
                "Requested tree-element type must be an AbstractTreeElement");
  return dynamic_cast<TreeElementT *>(te->abstract_element.get());
}

}  // namespace ed::outliner
}  // namespace blender
