/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup spoutliner
 *
 * Helpers the Stack Layers operator files of this directory share: the mode poll, the marker
 * resolver, and the wrapper every edit goes through.
 */

#pragma once

#include "ED_undo.hh"
#include "WM_api.hh"
#include "WM_types.hh"

#include "../outliner_intern.hh"
#include "outliner_stack_source.hh"

namespace blender::ed::outliner {

/** The marker resolved to no row; see #stack_operator_marker_ordinal_get. */
constexpr int STACK_MARKER_UNRESOLVED = -2;

/**
 * What a #StackAddKindInfo::color_optional Add creates: a row that lays a color, or one with no
 * channels at all. Fill first, because it is what the Add button means by "Fill".
 */
enum StackFillMode {
  STACK_FILL_MODE_FILL = 0,
  STACK_FILL_MODE_EMPTY,
};

/**
 * The kinds of rows the source can add, as enum items.
 *
 * Built from the editor's own list, so the Add UI offers the domain's vocabulary without the
 * Outliner knowing it: the item's value is the kind's place in that list, which is what
 * #StackEditor::row_add reads back, and the identifier is the stable name scripts see.
 *
 * The Effects menu asks the editor for its own folded view (#StackEditor::effect_menu_kinds), so
 * an editor whose vocabulary repeats a correction per target can offer one line per thing. Its
 * identifiers are that view's resolved role, not the stable name of the full list: the Effects
 * menu is UI, and scripts name a kind through `stack_layer_add`. The newer corrections are listed
 * by their own operator (the "Filter" submenu), so the two views never share an entry.
 */
enum class StackAddKindsView {
  /** The full, stable list of kinds. */
  All,
  /** The Effects menu's folded view, without the entries of the "Filter" submenu. */
  Effects,
  /** Only the entries of the "Filter" submenu. */
  NewEffects,
  /** Only the entries of the "Filter 2" submenu. */
  Filter2Effects,
  /** Only the entries of the "Generate Patterns" submenu. */
  PatternEffects,
  /** Only the entries of the "Generator Mask" submenu. */
  GeneratorMaskEffects,
  /** Only the entries of the "Correction" submenu. */
  CorrectionEffects,
  /** Only the entries of the "Transform" submenu. */
  TransformEffects,
  /** Only the Anchor Point entries, listed after the submenus. */
  AnchorEffects,
};

/** The list of the Effects menu that \a entry is shown in. Shared by the operator enums and the
 * Add menu's own folded lists, so the two cannot place one entry differently. */
StackAddKindsView stack_effect_menu_group(const StackEffectMenuKind &entry);

bool stack_mode_poll(bContext *C);
int stack_operator_marker_ordinal_get(bContext &C, SpaceOutliner &space_outliner, wmOperator &op);

/**
 * The identity property every operator that addresses an existing row shares: the row's marker.
 * Shared with a source's own row operators, which live outside this file.
 */
void rna_def_stack_row_marker(wmOperatorType *ot);
/** The `ordinal` property of a row operator; \a description says what -1 means for it. */
void rna_def_stack_row_ordinal(wmOperatorType *ot, const char *description);

void stack_row_ui_state_edit_select(const StackReadContext &ctx,
                                    SpaceOutliner &space_outliner,
                                    ID &owner,
                                    int select_ordinal);
/**
 * The follow of an activation from outside this space's own click: like
 * #stack_row_ui_state_edit_select, but it stands down when the map already names the row active
 * -- the selection on display is then the one the activating gesture wrote. The follow paths
 * only; an edit re-targets the selection unconditionally.
 */
void stack_row_ui_state_follow_select(const StackReadContext &ctx,
                                      SpaceOutliner &space_outliner,
                                      ID &owner,
                                      int select_ordinal);
const char *stack_enum_string_intern(StringRefNull text);

/**
 * What an edit that changed which row sits at which ordinal owes the mode: the cached rows go so
 * the next read sees the new ones, the UI state is re-targeted at \a select_ordinal (or cleared
 * for -1), and the Outliner is told to rebuild.
 *
 * \param needs_renumber: false for an edit that changed no position, such as a rename or a
 * visibility toggle; the selection then stays where it was.
 *
 * Shared by #stack_mutate and by an edit that adds or removes rows through the source itself, such
 * as a dropped image becoming a layer, so both leave the mode in the same state.
 */
void stack_row_edit_finished(bContext &C,
                             SpaceOutliner &space_outliner,
                             ID &owner,
                             int select_ordinal,
                             bool needs_renumber);

/**
 * Bring the content section the row at \a ordinal is attached to on show.
 *
 * An attached row (a correction, a mask item) is listed only while its parent's active content
 * section is the one it belongs to; a row just created under another section is in the data and
 * still unseen. The editor's Add calls this after activating the new row, and so must any other
 * path that creates one of these rows without going through that operator.
 */
void stack_row_reveal_attached(SpaceOutliner &space_outliner, int ordinal);

/**
 * The prologue and epilogue every mutating wrapper below shares: resolve the owner, get the
 * source's editor, run \a fn, invalidate the cached rows and notify on success.
 *
 * \param fn: `bool(const StackSource &source, const StackEditor &editor, const StackFocus &focus,
 * ID &owner, int &r_select_ordinal)` -- the one call that differs between callers, including
 * whichever guard it needs beyond an editor existing at all: #StackEditor::can_reorder for a
 * reorder, #StackSource::is_editable for the rest of what used to be separate `can_*` predicates,
 * or nothing at all for an edit that never had one. Returning false leaves the stack exactly as
 * this found it. \a r_select_ordinal starts at -1; a caller whose edit renumbers the stack sets it
 * to whichever row should read as selected once the tree rebuilds.
 * \param needs_renumber: whether the edit changes which row sits at which ordinal at all. A
 * rename or a visibility toggle does not, and leaves every row under the tree-store key it
 * already had -- no selection to re-target. \a r_ordinal: when given, receives \a
 * select_ordinal, for a caller that needs the row's new position for something of its own, such
 * as activating it.
 * \param undo_name: what the step a built-in's edit pushes names ("Add Stack Layer", "Rename
 * Stack Layer"): the undo log reads it, so it says the edit, not just that one happened. Unused
 * for a source that pushes its own steps.
 */
template<typename Fn>
bool stack_mutate(bContext &C,
                  SpaceOutliner &space_outliner,
                  const bool needs_renumber,
                  const char *undo_name,
                  Fn &&fn,
                  int *r_ordinal = nullptr)
{
  const StackReadContext ctx = outliner_stack_read_context(C);
  ID *owner = outliner_stack_owner_get(ctx, space_outliner);
  if (owner == nullptr) {
    return false;
  }
  const StackSource &source = *stack_source_for_space(space_outliner);
  const StackEditor *editor = source.editor();
  /* The one editability check of the middle layer: the polls grey the UI out, the source's own
   * methods guard the seam, and a check in every lambda here would only be a third copy of the
   * same question. */
  if (editor == nullptr || !source.is_editable(*owner)) {
    return false;
  }
  int select_ordinal = -1;
  if (!fn(source, *editor, space_outliner.runtime->stack_focus, *owner, select_ordinal)) {
    return false;
  }
  if (r_ordinal != nullptr) {
    *r_ordinal = select_ordinal;
  }
  /* The undo step belongs to whoever owns the mutation: a Python source mutates through its
   * data's own operators, whose steps already record the change, so a second one here would make
   * every click cost two undo presses. The built-ins mutate in place and have no step of their
   * own, so the dispatcher pushes it -- the same step the calling operator's OPTYPE_UNDO used to
   * push, just tied to the mutation that has actually happened. */
  if (!source.pushes_own_undo_steps()) {
    ED_undo_push(&C, undo_name);
  }
  stack_row_edit_finished(C, space_outliner, *owner, select_ordinal, needs_renumber);
  return true;
}

}  // namespace blender::ed::outliner
