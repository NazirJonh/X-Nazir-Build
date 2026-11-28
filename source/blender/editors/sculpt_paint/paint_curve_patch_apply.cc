/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup edsculpt
 */

#include <cmath>
#include <optional>
#include <utility>

#include "paint_curve_patch_apply.hh"

#include "DNA_brush_types.h"
#include "DNA_mesh_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"
#include "DNA_windowmanager_types.h"

#include "BKE_brush.hh"
#include "BKE_colortools.hh"
#include "BKE_context.hh"
#include "BKE_curves.hh"
#include "BKE_global.hh"
#include "BKE_lib_id.hh"
#include "BKE_main.hh"
#include "BKE_material.hh"
#include "BKE_mesh.hh"
#include "BKE_object.hh"
#include "BKE_object_types.hh"
#include "BKE_paint.hh"
#include "BKE_paint_bvh.hh"
#include "BKE_paint_layers.hh"
#include "BKE_paint_types.hh"
#include "BKE_report.hh"

#include "BLI_index_range.hh"
#include "BLI_listbase.h"
#include "BLI_math_vector.hh"
#include "BLI_rand.hh"
#include "BLI_rect.h"
#include "BLI_span.hh"
#include "BLI_vector.hh"

#include "MEM_guardedalloc.h"

#include "DEG_depsgraph.hh"
#include "DEG_depsgraph_query.hh"

#include "RNA_access.hh"
#include "RNA_define.hh"

#include "ED_paint.hh"
#include "ED_view3d.hh"
#include "ED_undo.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "paint_curve_intern.hh"
#include "paint_curve_patch_session.hh"
#include "paint_curve_patch_layer.hh"
#include "paint_intern.hh"

#include "mesh/sculpt_face_set.hh"
#include "mesh/sculpt_intern.hh"

namespace blender::ed::sculpt_paint {

/* -------------------------------------------------------------------- */
/** \name Headless Apply
 * \{ */

void curve_patch_prepare_brush_for_headless(Paint &paint, Brush &brush)
{
  /* The same three lines `PaintStroke::start()` runs before its first dab (`paint_stroke.cc`). */
  bke::brush::common_pressure_curves_init(brush);
  if (paint.flags & PAINT_USE_CAVITY_MASK) {
    BKE_curvemapping_init(paint.cavity_curve);
  }
  /* Dereferenced rather than null-checked on purpose: `brush_strength()` reads `*paint.runtime`
   * unconditionally anyway, and a silent skip here is exactly the zero-amplitude patch this
   * function exists to prevent. */
  paint.runtime->overlap_factor = paint_stroke_integrate_overlap(brush, 1.0f);
}

/* Undo the piece of session state #curve_patch_apply borrows from the sculpt session. The texture
 * pool is deliberately not touched: it belongs to the session for as long as the session lives
 * (see #SculptSession::tex_pool_ensure). */
static void curve_patch_apply_release(SculptSession &ss)
{
  curve_patch_stroke_cache_free(&ss, ss.cache);
}

/* The public apply entry takes the graph by const reference (a headless caller has no mutable one
 * to hand over), while the sculpt entry points it reaches -- `BKE_sculpt_update_object_for_edit()`
 * and `BKE_sculpt_mask_layers_ensure()` -- evaluate and tag it and therefore need it mutably. The
 * single cast lives here, so the reason is stated once instead of at every call. */
static Depsgraph &curve_patch_apply_depsgraph_mutable(const Depsgraph &depsgraph)
{
  return const_cast<Depsgraph &>(depsgraph);
}

/* The refusals that depend on nothing but the call's own arguments: the control curves it was
 * handed, the undo stack it may need and the brush the stamp reads. Split out of the apply so the
 * reason for each is read in one place; the messages are the user-visible ones, unchanged. */
static std::optional<CurvePatchApplyStatus> curve_patch_apply_preconditions(
    const Span<bke::CurvesGeometry> control_curves,
    const Brush *brush,
    const bool record_undo,
    ReportList *reports)
{
  if (control_curves.is_empty()) {
    BKE_report(reports, RPT_ERROR, "Curve Patch: no control curve to stamp");
    return CurvePatchApplyStatus::Unsupported;
  }
  /* Every curve is checked, not just the first: a caller that assembled the list itself must not
   * be able to smuggle a degenerate one past the build and into an empty patch. */
  for (const bke::CurvesGeometry &curve : control_curves) {
    if (curve.points_num() < 2) {
      BKE_report(reports, RPT_ERROR, "Curve Patch: the control curve needs at least two points");
      return CurvePatchApplyStatus::Unsupported;
    }
  }
  /* `--background` leaves `wmWindowManager::undo_stack` null (`wm_files.cc`, guarded by
   * `!G.background`), and every undo push this call reaches -- the relief's position step, the
   * color attribute step, the image canvas step -- dereferences it without a check. Refusing here
   * turns what was an access violation deep inside `undosys_stack_validate()` into a message a
   * script can act on: `bpy.ops.ed.undo_push()` creates the stack on demand (`ed_undo.cc`, issue
   * #60934). The interactive paths need no such gate -- a GUI session always has a stack. A
   * `record_undo = false` apply touches no undo step at all (the image effect never opens one and
   * pushes no tiles), so it needs no stack either. */
  if (record_undo && ED_undo_stack_get() == nullptr) {
    BKE_report(reports,
               RPT_ERROR,
               "Curve Patch: no undo stack (background mode); call bpy.ops.ed.undo_push() first");
    return CurvePatchApplyStatus::Unsupported;
  }
  /* The brush the symmetry machinery reads (`do_symmetrical_brush_actions()` resolves it from
   * `sd.paint` itself), which is why it is not a parameter of this function. */
  if (brush == nullptr) {
    BKE_report(reports, RPT_ERROR, "Curve Patch: no active brush");
    return CurvePatchApplyStatus::Unsupported;
  }
  return std::nullopt;
}

/* Stand in for the `StrokeCache` an interactive patch inherits from its anchor stroke. Only the
 * fields the Curve Patch re-stamp and the symmetry machinery actually read are set; everything
 * else keeps the defaults `StrokeCache`'s own member initializers give it. */
void curve_patch_apply_cache_init(StrokeCache &cache,
                                         Object &ob,
                                         Sculpt &sd,
                                         Brush &brush,
                                         PaintModeSettings &paint_mode_settings,
                                         const bke::CurvePatchParams &params,
                                         const CurvePatchEffectType effect_type,
                                         const CurvePatchApplyInput &input)
{
  cache.paint = &sd.paint;
  cache.brush = &brush;

  /* Taken from the patch's own parameters rather than from the input, so the ribbon half-width and
   * the projection plane have exactly one source of truth. `location`/`radius` are overwritten by
   * the re-stamp with the control curve's encompassing sphere before anything is sampled; they are
   * set here only so the state is coherent for the symmetry setup that runs first. */
  cache.initial_radius = params.radius;
  cache.radius = params.radius;
  cache.radius_squared = params.radius * params.radius;
  cache.sculpt_normal = params.plane_normal;
  cache.initial_normal = params.plane_normal;

  cache.location = input.location;
  cache.initial_location = input.location;
  cache.view_normal = input.view_normal;
  cache.pressure = input.pressure;

  /* Symmetry and tiling divide by this; verbatim from `SculptPaintStroke::stroke_cache_init()`,
   * including its lack of a zero guard -- a zero object scale degenerates the stroke path the same
   * way. */
  float max_scale = 0.0f;
  for (int i = 0; i < 3; i++) {
    max_scale = math::max(max_scale, std::abs(ob.scale[i]));
  }
  cache.scale = float3(max_scale / ob.scale[0], max_scale / ob.scale[1], max_scale / ob.scale[2]);

  /* Also from `stroke_cache_init()`: a Curve Patch reads original coordinates (it is recomputed
   * from scratch on every re-stamp), except on the image canvas, which does not use the sculpt
   * undo system that serves them. */
  cache.accum = effect_type == CurvePatchEffectType::Image;
  if (effect_type == CurvePatchEffectType::Image) {
    /* `ImageColorEffect` reaches its canvas exclusively through this handle and silently does
     * nothing without it -- a blocker the headless apply's own measurement never hit, because it
     * exercised relief. */
    cache.image_paint_targets = paint::image::init_image_paint_targets(
        ob, paint_mode_settings, &brush, sd.paint.visible_material_channels);
  }
}

CurvePatchApplyStatus curve_patch_apply_with_status(
    const Scene &scene,
    const Depsgraph &depsgraph,
    Object &ob,
    Sculpt &sd,
    PaintModeSettings &paint_mode_settings,
    const Span<bke::CurvesGeometry> control_curves,
    const Span<bke::CurvePatchParams> params,
    const CurvePatchEffectType effect_type,
    const CurvePatchApplyInput &input,
    ReportList *reports,
    const bool record_undo,
    rcti *r_written_px)
{
  BLI_assert(control_curves.size() == params.size());
  /* The passive re-stamp's exact shape, and nothing else: it never opens an undo step and only
   * ever stamps the material canvas. That is what makes the two extensions below -- a temporary
   * Sculpt session on an object outside Sculpt Mode, and a swap of a live session's slots --
   * safe for the sessions they borrow state from: the swap window holds no redraws, no events
   * and no undo pushes, so nothing of the borrowed session reads the stand-in state. */
  const bool passive_image = !record_undo && effect_type == CurvePatchEffectType::Image;

  /* A temporary Sculpt session for a stamp host the passive path reaches outside Sculpt Mode:
   * the stamp reads its surface through the Paint BVH, which only a session carries (the
   * precedent is vertex paint's `init_session()`, which builds one the same way). The guard
   * frees it on every return, so a host in Object Mode keeps no sculpt state afterwards. */
  struct TempSculptSessionGuard {
    Object &ob;
    bool owns = false;
    ~TempSculptSessionGuard()
    {
      if (this->owns) {
        BKE_sculptsession_free(&this->ob);
        this->ob.runtime->sculpt_session = nullptr;
      }
    }
  } temp_ss_guard{ob};

  SculptSession *ss = ob.runtime->sculpt_session;
  if (ss == nullptr) {
    if (!passive_image || ob.type != OB_MESH || ob.data == nullptr) {
      BKE_report(reports, RPT_ERROR, "Curve Patch: the object is not in Sculpt Mode");
      return CurvePatchApplyStatus::Unsupported;
    }
    ob.runtime->sculpt_session = MEM_new<SculptSession>(__func__);
    ss = ob.runtime->sculpt_session;
    ss->mode_type = OB_MODE_SCULPT;
    temp_ss_guard.owns = true;
    /* Builds the Paint BVH and the deform coordinates the stamp reads. The canvas key is
     * recomputed with it for the Image effect, whose pixel build keys into it. */
    BKE_sculpt_update_object_for_edit(
        &curve_patch_apply_depsgraph_mutable(depsgraph),
        &ob,
        effect_type == CurvePatchEffectType::Image);
  }
  /* Both slots are taken over below, and when occupied they belong to something still running --
   * a live stroke or an interactive patch. The passive Image path is the exception: it swaps the
   * occupant out for the duration of its own synchronous stamp and puts it back before
   * returning. The occupant's cache OBJECT and session are never touched, only the two
   * `SculptSession` pointers that publish them -- every reader of `ss->cache` on the stamp path
   * (the symmetry machinery, the node mask, the effects) then finds the stand-in this call
   * built, and the live session finds its own again afterwards. */
  struct SculptSlotSwapGuard {
    SculptSession &ss;
    StrokeCache *cache = nullptr;
    CurvePatchSession *session = nullptr;
    void (*free_session)(Object &) = nullptr;
    const bool active;

    /* `active` false leaves the slots alone: there was nothing to take over. */
    SculptSlotSwapGuard(SculptSession &ss, const bool active) : ss(ss), active(active)
    {
      if (!this->active) {
        return;
      }
      this->cache = this->ss.cache;
      this->session = this->ss.curve_patch_session;
      this->free_session = this->ss.free_curve_patch_session;
      /* Nulled here rather than left pointing at the live session: the publication below
       * overwrites them anyway, and between this point and it the truthful state is "no session
       * published" (nothing in between reads the slots). */
      this->ss.curve_patch_session = nullptr;
      this->ss.free_curve_patch_session = nullptr;
    }
    ~SculptSlotSwapGuard()
    {
      if (this->active) {
        this->ss.cache = this->cache;
        this->ss.curve_patch_session = this->session;
        this->ss.free_curve_patch_session = this->free_session;
      }
    }
  };
  const bool slots_busy = (ss->cache != nullptr || ss->curve_patch_session != nullptr);
  if (slots_busy && !passive_image) {
    BKE_report(
        reports, RPT_ERROR, "Curve Patch: a stroke or another patch is already in progress");
    return CurvePatchApplyStatus::Blocked;
  }
  /* Constructed after the last check that can refuse the call without slot ownership, so every
   * later return -- including one added by a future edit -- puts the slots back. Declared after
   * #temp_ss_guard, so it is destroyed first: the borrowed slots return before a temporary sculpt
   * session of our own is freed. */
  SculptSlotSwapGuard slot_guard{*ss, slots_busy};

  const bke::pbvh::Tree *pbvh = bke::object::pbvh_get(ob);
  if (pbvh == nullptr) {
    /* A session that owns no PBVH yet: building it is what entering Sculpt Mode does, and
     * `sculpt_update_object()` reads and writes neither of the two slots above. Skipped when the
     * slots are swapped out -- the session that holds them runs on its own PBVH, and a position
     * update under it is the mid-stroke hazard `sculpt_update_object()` itself documents. */
    if (passive_image && !slots_busy) {
      BKE_sculpt_update_object_for_edit(
          &curve_patch_apply_depsgraph_mutable(depsgraph),
          &ob,
          effect_type == CurvePatchEffectType::Image);
      pbvh = bke::object::pbvh_get(ob);
    }
    if (pbvh == nullptr) {
      BKE_report(reports, RPT_ERROR, "Curve Patch: the object has no sculpt geometry");
      return CurvePatchApplyStatus::Unsupported;
    }
  }
  /* Dynamic Topology has no stable per-element index for the effect's snapshot to key into; the
   * interactive entry points refuse it the same way. */
  if (pbvh->type() == bke::pbvh::Type::BMesh) {
    BKE_report(reports, RPT_WARNING, "Curve Patch does not support Dynamic Topology");
    return CurvePatchApplyStatus::Unsupported;
  }
  /* The brush the symmetry machinery reads (`do_symmetrical_brush_actions()` resolves it from
   * `sd.paint` itself), which is why it is not a parameter of this function. */
  Brush *brush = BKE_paint_brush(&sd.paint);
  if (const std::optional<CurvePatchApplyStatus> refused = curve_patch_apply_preconditions(
          control_curves, brush, record_undo, reports))
  {
    return *refused;
  }

  curve_patch_prepare_brush_for_headless(sd.paint, *brush);

  /* `MaskEffect` writes `.sculpt_mask` on a mesh -- which it can create on demand -- but on
   * Multires it writes `SubdivCCG::masks`, which is an EMPTY span until `CD_GRID_PAINT_MASK`
   * exists and cannot be grown from there. Ensured here rather than in the operator wrapper so
   * every caller of this function is covered: the wrapper is only one of them, and
   * `curve_patch_apply()` is the public headless entry a script reaches directly. Ahead of
   * `curve_patch_session_publish()` because that is where `MaskEffect::element_num()` reads the
   * span's size, and a zero recorded there would defeat the mid-session topology check.
   *
   * `bmain` comes off the depsgraph: taking it as a parameter would change a public signature for
   * one branch. */
  if (effect_type == CurvePatchEffectType::Mask) {
    BKE_sculpt_mask_layers_ensure(&curve_patch_apply_depsgraph_mutable(depsgraph),
                                  DEG_get_bmain(&depsgraph),
                                  &ob,
                                  BKE_sculpt_multires_active(&scene, &ob));
    /* Paired with the ensure, exactly as every other mask entry point pairs them
     * (`sculpt_filter_mask.cc`, `sculpt_ops.cc`): creating the Multires layer tags
     * `ID_RECALC_GEOMETRY` and re-evaluates the scene, which leaves the sculpt session pointing at
     * a stale `SubdivCCG` and Paint BVH until this runs. */
    BKE_sculpt_update_object_for_edit(&curve_patch_apply_depsgraph_mutable(depsgraph), &ob, false);
  }

  ss->cache = MEM_new<StrokeCache>(__func__);
  /* The first patch stands for all of them here: every field this seeds is either overwritten by
   * the re-stamp with the whole session's encompassing sphere, or -- like `sculpt_normal` -- only
   * read by the symmetry setup that runs before any patch is sampled. */
  curve_patch_apply_cache_init(
      *ss->cache, ob, sd, *brush, paint_mode_settings, params[0], effect_type, input);

  auto *session = MEM_new<CurvePatchSession>(__func__);
  /* The role of the stamp target is the caller's: it knows the row it aims at, while the material's
   * active marker is UI state a script may have pointed elsewhere. */
  session->stamp_textures_disabled = input.stamp_textures_disabled;
  session->doc.patches.resize(control_curves.size());
  session->doc.active_patch = 0;
  session->use_face_set_on_commit = brush->curve_patch.face_set != 0 ||
                                    face_set::brush_texture_data_mode_is_active(*brush);
  for (const int i : control_curves.index_range()) {
    session->doc.patches[i].control_curve = control_curves[i];
    session->doc.patches[i].params = params[i];
  }
  /* One shot: there is no interactive preview for a cheaper build to serve, and the commit below
   * expects the smoothed profile a final-quality re-stamp produces. */
  curve_patch_set_final_quality(session->doc, true);

  if (!curve_patch_session_publish(ob, *session, effect_type, paint_mode_settings)) {
    BKE_report(reports, RPT_ERROR, "Curve Patch: this object cannot carry the requested effect");
    MEM_delete(session);
    curve_patch_apply_release(*ss);
    return CurvePatchApplyStatus::Unsupported;
  }
  /* Left default-constructed, so `region` stays null and the re-stamp skips the interactive
   * viewport flush -- see `session_apply()`. The cache still points at it for parity with the
   * interactive path, where `StrokeCache::vc` must outlive the spawning stroke. */
  ss->cache->vc = &session->view_context;
  /* The passive Image stamp reaches `calc_local_from_screen()` through the channel source's Area
   * Plane mapping, which dereferences `obact`, `rv3d` and `region`: the default-constructed context
   * has none of them. A copy (so the session's own context keeps `region` null and the stamp still
   * skips the viewport flush) borrows the first 3D viewport, which only supplies the view
   * direction the source projects along. */
  ViewContext passive_vc = session->view_context;
  if (passive_image) {
    passive_vc.obact = &ob;
    wmWindowManager *wm = static_cast<wmWindowManager *>(G_MAIN != nullptr ? G_MAIN->wm.first :
                                                                           nullptr);
    curve_patch_view3d_find(wm, passive_vc);
    ss->cache->vc = &passive_vc;
  }

  /* The interactive paths call this after aborting the spawning stroke's undo transaction. Nothing
   * opened a transaction here, so the hook runs before the only re-stamp instead -- which is what
   * puts the pre-patch canvas tiles into the image effect's undo step at all. A record_undo=false
   * apply skips the open: the tile pushes are gated on the step being open
   * (`ImageColorEffect::apply_pass()`), so the rebuild lands no undo data and the destructor
   * closes nothing. */
  if (record_undo) {
    session->effect().session_undo_begin();
  }

  curve_patch_restore_and_restamp(
      scene, depsgraph, sd, paint_mode_settings, *session, reports);

  /* `invalidated` means the element count changed underneath the session, which cannot happen in a
   * single synchronous call -- checked anyway, because committing in that state writes a stale
   * snapshot into an unrelated mesh. */
  const bool applied = session->has_valid_target();
  if (applied) {
    curve_patch_finish_commit(scene, depsgraph, *session);
  }

  /* The session owns the only effect that knows what its final re-stamp wrote, so read the
   * rectangle before the teardown below. An empty result is explicit rather than left untouched:
   * the caller must never act on a rectangle it did not receive. */
  if (r_written_px != nullptr) {
    if (!session->has_primary_effect() || !session->effect().written_pixel_rect(*r_written_px)) {
      *r_written_px = rcti{0, 0, 0, 0};
    }
  }

  /* Cache first, then the session -- the order #curve_patch_commit_on_session_end established, and
   * the one the image effect's destructor (which closes its undo step) was shown to survive. */
  curve_patch_apply_release(*ss);
  MEM_delete(session);
  ss->curve_patch_session = nullptr;
  ss->free_curve_patch_session = nullptr;
  /* #slot_guard puts a borrowed pair back as this function returns. */

  if (applied && effect_type != CurvePatchEffectType::Image) {
    /* No viewport flush was issued (a caller with no window manager has nothing to repaint), so
     * the ID is tagged here instead. The image canvas is excluded because it is not the mesh that
     * changed; `ImageColorEffect` marks its own image dirty as it writes. */
    curve_patch_tag_target_mesh_dirty(ob);
  }

  return applied ? CurvePatchApplyStatus::Done : CurvePatchApplyStatus::Unsupported;
}

bool curve_patch_apply(const Scene &scene,
                       const Depsgraph &depsgraph,
                       Object &ob,
                       Sculpt &sd,
                       PaintModeSettings &paint_mode_settings,
                       const Span<bke::CurvesGeometry> control_curves,
                       const Span<bke::CurvePatchParams> params,
                       const CurvePatchEffectType effect_type,
                       const CurvePatchApplyInput &input,
                       ReportList *reports,
                       const bool record_undo)
{
  return curve_patch_apply_with_status(scene,
                                       depsgraph,
                                       ob,
                                       sd,
                                       paint_mode_settings,
                                       control_curves,
                                       params,
                                       effect_type,
                                       input,
                                       reports,
                                       record_undo) == CurvePatchApplyStatus::Done;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Operator
 * \{ */

/* Plane the patch is projected onto, fitted to the control curve itself.
 * Implemented in `paint_curve_patch_params.cc` as #curve_patch_plane_normal_from_curve. */

static float3 curve_patch_curve_center(const bke::CurvesGeometry &curve)
{
  const Span<float3> positions = curve.positions();
  float3 min = positions[0];
  float3 max = positions[0];
  for (const float3 &position : positions) {
    min = math::min(min, position);
    max = math::max(max, position);
  }
  return (min + max) * 0.5f;
}

/* The paint curve this apply reads, named by the operator's `paint_curve` property or, when that
 * is empty, the active brush's own. Null with a report when neither resolves to something usable.
 */
static const PaintCurve *curve_patch_apply_resolve_paint_curve(bContext *C,
                                                               wmOperator *op,
                                                               const Brush &brush)
{
  const PaintCurve *paint_curve = brush.paint_curve;

  char name[MAX_ID_NAME - 2];
  RNA_string_get(op->ptr, "paint_curve", name);
  if (name[0] != '\0') {
    paint_curve = reinterpret_cast<const PaintCurve *>(
        BKE_libblock_find_name(CTX_data_main(C), ID_PC, name));
    if (paint_curve == nullptr) {
      BKE_reportf(op->reports, RPT_ERROR, "Paint curve '%s' not found", name);
      return nullptr;
    }
  }

  if (paint_curve == nullptr || !paintcurve_geometry_is_valid(paint_curve->geometry.wrap()) ||
      paint_curve->geometry.wrap().points_num() < 2)
  {
    BKE_report(op->reports, RPT_ERROR, "Curve Patch: no paint curve with at least two points");
    return nullptr;
  }
  /* A screen-space curve stores region pixels, which the patch build would read as object-space
   * coordinates; same rule as `curve_patch_start_from_anchor()`. */
  if (!paint_curve->use_3d_space) {
    BKE_report(op->reports, RPT_ERROR, "Curve Patch: the paint curve is not in 3D space");
    return nullptr;
  }
  /* Nothing here about the spline COUNT: a Curve Patch is one strip along one spline (see
   * `CurvePatchItem::control_curve`), and which spline that is comes from the operator's
   * `spline_index` or the curve's own active one -- see #ED_paintcurve_control_curve_for_patch.
   * The point count of the chosen spline can only be checked once it has been sliced out. */
  return paint_curve;
}

/* AUTO is -1 rather than an extra #CurvePatchEffectType value: the enumeration names what an
 * effect IS, and "work it out from the brush" is not one of those. The remaining items mirror it
 * exactly, so the cast in the exec below is the whole conversion. */
static const EnumPropertyItem curve_patch_apply_effect_items[] = {
    {-1, "AUTO", 0, "Automatic", "Choose the target the way the interactive tool does"},
    {int(CurvePatchEffectType::Relief), "RELIEF", 0, "Relief", "Displace the mesh"},
    {int(CurvePatchEffectType::Color), "COLOR", 0, "Color", "Write the mesh color attribute"},
    {int(CurvePatchEffectType::Image), "IMAGE", 0, "Image", "Write the image canvas"},
    {int(CurvePatchEffectType::Mask), "MASK", 0, "Mask", "Write the sculpt mask"},
    {0, nullptr, 0, nullptr, nullptr},
};

/* The object this apply writes to, named by the operator's `object` property or, when that is
 * empty, the active one. Null with a report when it cannot carry a patch.
 *
 * The mesh and mode checks are here rather than left to `curve_patch_apply()` so the message names
 * the object a script asked for; the deeper checks (sculpt session, PBVH type, dyntopo) stay where
 * they are and still apply. */
static Object *curve_patch_apply_resolve_object(bContext *C, wmOperator *op)
{
  Object *ob = CTX_data_active_object(C);

  char name[MAX_ID_NAME - 2];
  RNA_string_get(op->ptr, "object", name);
  if (name[0] != '\0') {
    ob = reinterpret_cast<Object *>(BKE_libblock_find_name(CTX_data_main(C), ID_OB, name));
    if (ob == nullptr) {
      BKE_reportf(op->reports, RPT_ERROR, "Object '%s' not found", name);
      return nullptr;
    }
  }

  if (ob == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "Curve Patch: no object to apply to");
    return nullptr;
  }
  if (ob->type != OB_MESH || (ob->mode & OB_MODE_SCULPT) == 0) {
    BKE_reportf(op->reports,
                RPT_ERROR,
                "Curve Patch: object '%s' is not a mesh in Sculpt Mode",
                ob->id.name + 2);
    return nullptr;
  }
  return ob;
}

static wmOperatorStatus curve_patch_apply_exec(bContext *C, wmOperator *op)
{
  Object *ob_ptr = curve_patch_apply_resolve_object(C, op);
  if (ob_ptr == nullptr) {
    return OPERATOR_CANCELLED;
  }
  Object &ob = *ob_ptr;
  ToolSettings &tool_settings = *CTX_data_tool_settings(C);
  Sculpt &sd = *tool_settings.sculpt;

  Brush *brush = BKE_paint_brush(&sd.paint);
  if (brush == nullptr) {
    BKE_report(op->reports, RPT_ERROR, "Curve Patch: no active brush");
    return OPERATOR_CANCELLED;
  }

  const PaintCurve *paint_curve = curve_patch_apply_resolve_paint_curve(C, op, *brush);
  if (paint_curve == nullptr) {
    return OPERATOR_CANCELLED;
  }

  /* The three preparation steps `brush_stroke_init()` performs before an ordinary stroke's first
   * dab. They come before the effect is chosen, not after: that choice reads the Paint BVH, which
   * `BKE_sculpt_update_object_for_edit()` is what guarantees exists. */
  const bool is_paint_brush = brush_type_is_paint(brush->sculpt_brush_type);
  if (is_paint_brush && !SCULPT_use_image_paint_brush(
                            tool_settings.paint_mode, ob, brush, sd.paint.visible_material_channels))
  {
    BKE_sculpt_color_layer_create_if_needed(&ob);
  }
  Depsgraph &depsgraph = *CTX_data_ensure_evaluated_depsgraph(C);
  BKE_sculpt_update_object_for_edit(&depsgraph, &ob, is_paint_brush);

  /* The sculpt-mask layer this operator may need is NOT ensured here: `curve_patch_apply()` does
   * it once the effect is resolved, so the headless callers that bypass this wrapper are covered
   * too -- and so that a caller asking for RELIEF while a Mask brush happens to be active does not
   * get a `CD_GRID_PAINT_MASK` layer built for nothing. */

  /* A negative value is the AUTO item: infer the target from the brush exactly as the interactive
   * tool does. Anything else is the caller stating it outright, which
   * `curve_patch_session_publish()` below still refuses if this object cannot carry it. */
  const int effect_choice = RNA_enum_get(op->ptr, "effect");
  std::optional<CurvePatchEffectType> effect_type;
  if (effect_choice < 0) {
    effect_type = curve_patch_effect_type_for_brush(
        *brush, sd.paint, ob, tool_settings.paint_mode);
    if (!effect_type) {
      BKE_report(op->reports, RPT_ERROR, "Curve Patch: this brush does not support Curve Patch");
      return OPERATOR_CANCELLED;
    }
  }
  else {
    effect_type = CurvePatchEffectType(effect_choice);
  }

  /* The point count is only meaningful once the spline is chosen: a multi-spline curve can hold
   * plenty of points in total and a single one in the spline that was asked for. */
  Vector<bke::CurvesGeometry> control_curves;
  if (RNA_boolean_get(op->ptr, "use_all_splines")) {
    /* A short spline is skipped rather than fatal here: asking for every spline of a curve must
     * not fail because one of them is a stray single point. The single-spline branch below still
     * refuses, because there the caller named exactly which spline it wanted. */
    for (const int i : IndexRange(paint_curve->geometry.wrap().curves_num())) {
      bke::CurvesGeometry curve = ED_paintcurve_control_curve_for_patch(*paint_curve, i);
      if (curve.points_num() >= 2) {
        control_curves.append(std::move(curve));
      }
    }
    if (control_curves.is_empty()) {
      BKE_report(op->reports, RPT_ERROR, "Curve Patch: no spline has at least two points");
      return OPERATOR_CANCELLED;
    }
  }
  else {
    bke::CurvesGeometry curve = ED_paintcurve_control_curve_for_patch(
        *paint_curve, RNA_int_get(op->ptr, "spline_index"));
    if (curve.points_num() < 2) {
      BKE_report(
          op->reports, RPT_ERROR, "Curve Patch: the chosen spline needs at least two points");
      return OPERATOR_CANCELLED;
    }
    control_curves.append(std::move(curve));
  }

  /* One source for every build parameter a brush implies outside a stroke -- shared with the RNA
   * functions that read a patch back out without applying it. Resolved PER CURVE: the projection
   * plane is fitted to the curve itself, so two splines lying on different faces get the plane
   * each of them actually needs. */
  Vector<bke::CurvePatchParams> params;
  params.reserve(control_curves.size());
  for (const bke::CurvesGeometry &curve : control_curves) {
    params.append(ED_curve_patch_params_from_brush(sd.paint, *brush, curve));
  }

  CurvePatchApplyInput input;
  input.location = curve_patch_curve_center(control_curves[0]);
  /* No view to read: the projection plane doubles as the view direction, which only a TUBE-falloff
   * brush's node query consults. */
  input.view_normal = params[0].plane_normal;

  if (!curve_patch_apply(*CTX_data_scene(C),
                         depsgraph,
                         ob,
                         sd,
                         tool_settings.paint_mode,
                         control_curves,
                         params,
                         *effect_type,
                         input,
                         op->reports))
  {
    return OPERATOR_CANCELLED;
  }

  /* `curve_patch_apply()` issues none of these itself -- it has no `bContext` by design. */
  switch (*effect_type) {
    case CurvePatchEffectType::Relief:
      flush_update_done(C, ob, UpdateType::Position);
      break;
    case CurvePatchEffectType::Color:
      flush_update_done(C, ob, UpdateType::Color);
      break;
    case CurvePatchEffectType::Image:
      flush_update_done(C, ob, UpdateType::Image);
      break;
    case CurvePatchEffectType::Mask:
      flush_update_done(C, ob, UpdateType::Mask);
      break;
  }

  return OPERATOR_FINISHED;
}

void SCULPT_OT_curve_patch_apply(wmOperatorType *ot)
{
  ot->name = "Apply Curve Patch";
  ot->description = "Stamp a Curve Patch along a paint curve without entering the live editor";
  ot->idname = "SCULPT_OT_curve_patch_apply";

  ot->exec = curve_patch_apply_exec;
  /* Deliberately NOT `sculpt_mode_poll_view3d()`: this operator never reads a region, and
   * requiring one would rule out the background runs it exists for. */
  ot->poll = sculpt_mode_poll;

  /* `OPTYPE_UNDO` is load-bearing, not decoration: `ReliefEffect::push_position_step()` closes the
   * patch's undo step with an unforced `push_end_ex()`, which PARKS it for the calling operator to
   * file. Without this flag the step is left hanging and the next unrelated undo push in the
   * application adopts it. */
  ot->flag = OPTYPE_REGISTER | OPTYPE_UNDO;

  RNA_def_string(ot->srna,
                 "paint_curve",
                 nullptr,
                 MAX_ID_NAME - 2,
                 "Paint Curve",
                 "Name of the paint curve to stamp along; the active brush's own when empty");

  RNA_def_string(ot->srna,
                 "object",
                 nullptr,
                 MAX_ID_NAME - 2,
                 "Object",
                 "Name of the sculpt-mode mesh to stamp onto; the active object when empty");

  RNA_def_enum(ot->srna,
               "effect",
               curve_patch_apply_effect_items,
               -1,
               "Effect",
               "What the patch writes; inferred from the brush when Automatic");

  RNA_def_int(ot->srna,
              "spline_index",
              -1,
              -1,
              INT_MAX,
              "Spline",
              "Index of the spline to stamp along; the curve's active spline when negative",
              -1,
              INT_MAX);

  /* TODO(I10): user-facing string describes the Relief average; Color/Image last-RGB is the
   * undecided policy on #curve_patch_blend_across_passes. Do not reword this as a "fix". */
  RNA_def_boolean(ot->srna,
                  "use_all_splines",
                  false,
                  "All Splines",
                  "Stamp a patch along every spline of the paint curve instead of a single one. "
                  "Overlapping patches blend through the same accumulator symmetry passes use, so "
                  "they average rather than stack");
}

/* -------------------------------------------------------------------- */
/** \name Memory Probe (diagnostic)
 *
 * Builds the production shape a Curve Patch row has when it is painted -- a tiled map with only
 * the base tile 1001, created by the same #ED_paint_layers_curve_patch_row_maps_ensure the
 * interactive entry runs -- and then runs the real crop on a synthetic written rectangle. The
 * `[DEBUG-cpatch-mem]` lines this prints are the evidence the memory test reads; without a session
 * there is no other writer to produce them in a background run.
 * \{ */

static bool curve_patch_mem_probe_poll(bContext *C)
{
  Object *ob = CTX_data_active_object(C);
  return ob != nullptr && ob->type == OB_MESH;
}

static wmOperatorStatus curve_patch_mem_probe_exec(bContext *C, wmOperator * /*op*/)
{
  Main &bmain = *CTX_data_main(C);
  Object *ob = CTX_data_active_object(C);
  if (ob == nullptr || ob->type != OB_MESH) {
    return OPERATOR_CANCELLED;
  }
  const short slot = ob->actcol > 0 ? ob->actcol : 1;
  Material *ma = BKE_object_material_get(ob, slot);
  if (ma == nullptr) {
    return OPERATOR_CANCELLED;
  }

  /* A plain Paint row owns the effect, exactly as the Outliner's Add does. */
  MaterialPaintLayer *row = BKE_paint_layers_add(
      *ma, "Memory Probe Row", nullptr, PaintLayerPlace::Above);
  if (row == nullptr) {
    return OPERATOR_CANCELLED;
  }
  MaterialPaintLayer *effect = BKE_paint_layers_curve_patch_effect_add(
      *ma, row, "Curve Patch Memory Probe", bmain);
  if (effect == nullptr) {
    return OPERATOR_CANCELLED;
  }
  if (!ED_paint_layers_curve_patch_row_maps_ensure(*C, *ma, *effect)) {
    return OPERATOR_CANCELLED;
  }

  const int map_side = ma->paint_layers_image_size > 0 ? int(ma->paint_layers_image_size) : 4096;
  rcti written;
  BLI_rcti_init(&written, map_side / 4, map_side / 2, map_side / 4, map_side / 2);
  curve_patch_layer_content_crop(*ma, *effect, written);
  return OPERATOR_FINISHED;
}

void SCULPT_OT_curve_patch_mem_probe(wmOperatorType *ot)
{
  ot->name = "Curve Patch Memory Probe";
  ot->description =
      "Diagnostic: build a Curve Patch row's production maps and crop them to a synthetic rectangle";
  ot->idname = "SCULPT_OT_curve_patch_mem_probe";

  ot->exec = curve_patch_mem_probe_exec;
  ot->poll = curve_patch_mem_probe_poll;
  ot->flag = OPTYPE_REGISTER;
}

/** \} */

}  // namespace blender::ed::sculpt_paint

namespace blender {

/* Declared in `ED_paint.hh`, which puts the `ED_*` API in `blender` rather than in this file's own
 * `blender::ed::sculpt_paint` -- hence the separate namespace block, as in `paint_curve_sync.cc`.
 */
bke::CurvePatchParams ED_curve_patch_params_from_brush(const Paint &paint,
                                                       const Brush &brush,
                                                       const bke::CurvesGeometry &control_curve)
{
  /* World-space, view-independent, and kept in sync with the Size slider by every stroke that ends
   * (`BKE_brush_unprojected_size_set()`, `mesh/sculpt.cc`). The interactive path measures the
   * radius from the anchor dab's depth instead, which needs a viewport. */
  const float radius = BKE_brush_unprojected_radius_get(&paint, &brush);
  const int brush_size = BKE_brush_size_get(&paint, &brush);
  const float radius_per_size = brush_size > 0 ? radius / float(brush_size) : 0.0f;
  /* A headless caller has no stroke and no viewport, so there is nothing measured against the
   * surface to fall back on for a curve that spans no plane; the object's own +Z is the only
   * view-independent answer available here. */
  const float3 plane_normal = ed::sculpt_paint::curve_patch_plane_normal_from_curve(
      control_curve, float3(0.0f, 0.0f, 1.0f));
  /* Rolled once here for the same reason `curve_patch_begin_editing()` rolls it once: everything
   * downstream hashes this seed rather than touching an RNG of its own. */
  const uint32_t stamp_seed = RandomNumberGenerator::from_random_seed().get_uint32();

  return ed::sculpt_paint::curve_patch_params_from_brush(
      brush, radius, radius_per_size, plane_normal, stamp_seed, brush.curve_patch.swap_axis != 0);
}

}  // namespace blender
