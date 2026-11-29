/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * Paint Vector ID implementation. The item arrays are owned flat arrays, so the whole
 * document is written / read in one custom pass; the embedded `PaintShapeSettings` snapshot owns
 * its profiles (`CurveMapping`) and color ramps (`ColorBand`), which are handled explicitly here.
 */

#include "BKE_paint_vector.hh"

#include "MEM_guardedalloc.h"

#include "DNA_paint_vector_types.h"

#include "BLI_index_range.hh"
#include "BLI_listbase_iterator.hh"
#include "BLI_math_vector.h"
#include "BLI_resource_scope.hh"
#include "BLI_span.hh"
#include "BLI_string.h"
#include "BLI_string_ref.hh"
#include "BLI_utildefines.h"
#include "BLI_vector.hh"

#include "BKE_colortools.hh"
#include "BKE_curve_patch.hh"
#include "BKE_curves.hh"
#include "BKE_customdata.hh"
#include "BKE_idprop.hh"
#include "BKE_idtype.hh"
#include "BKE_lib_id.hh"
#include "BKE_lib_query.hh"
#include "BKE_main.hh"
#include "BKE_paint.hh"

#include "DNA_material_types.h"
#include "DNA_scene_enums.h"

#include "BLO_read_write.hh"

#include "BLT_translation.hh"

#include <algorithm>
#include <cstring>
#include <memory>
#include <type_traits>

namespace blender {

/* -------------------------------------------------------------------- */
/** \name Item helpers
 * \{ */

/* Every shallow copy of a #PaintVectorItem or #PaintShapeSettings below relies on the whole
 * struct being bitwise copyable, and on the copy sites then re-duplicating every owned pointer
 * (points / splines, stroke_profile / fill_profile / stroke_ramp). The one non-flat owned member
 * is the embedded #PaintVectorItem::curve_patch_geometry: the DNA `CurvesGeometry` is bitwise
 * copyable too, but whenever it holds curves the copy sites must re-establish it with a
 * placement-new `bke::CurvesGeometry` (as #PaintCurve does), and the free path destroys it.
 * Adding an owned field to either DNA struct requires updating all of those sites; these asserts
 * keep the bitwise assumption explicit so a non-trivial member cannot sneak in silently. */
static_assert(std::is_trivially_copyable_v<PaintVectorItem>,
              "PaintVectorItem is shallow-copied in this file; every owned pointer it gains must "
              "be re-duplicated by the copy sites below");
static_assert(std::is_trivially_copyable_v<PaintShapeSettings>,
              "PaintShapeSettings is shallow-copied in this file; every owned pointer it gains "
              "must be re-duplicated by the copy sites below");

static void paint_vector_item_points_free(PaintVectorItem &item)
{
  MEM_SAFE_DELETE(item.points);
  item.points_num = 0;
}

static void paint_vector_item_splines_free(PaintVectorItem &item)
{
  MEM_SAFE_DELETE(item.splines);
  item.splines_num = 0;
}

void BKE_paint_vector_style_free(PaintShapeSettings &style)
{
  if (style.stroke_profile != nullptr) {
    BKE_curvemapping_free(style.stroke_profile);
    style.stroke_profile = nullptr;
  }
  if (style.fill_profile != nullptr) {
    BKE_curvemapping_free(style.fill_profile);
    style.fill_profile = nullptr;
  }
  MEM_SAFE_DELETE(style.stroke_ramp);
}

void BKE_paint_vector_style_copy(PaintShapeSettings &dst, const PaintShapeSettings &src)
{
  const CurveMapping *stroke_profile = src.stroke_profile;
  const CurveMapping *fill_profile = src.fill_profile;
  const ColorBand *stroke_ramp = src.stroke_ramp;

  /* Shallow copy first, then duplicate every owned pointer so both snapshots stay independent. */
  dst = src;

  dst.stroke_profile = stroke_profile ? BKE_curvemapping_copy(stroke_profile) : nullptr;
  dst.fill_profile = fill_profile ? BKE_curvemapping_copy(fill_profile) : nullptr;
  if (stroke_ramp != nullptr) {
    dst.stroke_ramp = MEM_dupalloc(stroke_ramp);
  }
}

/** Deep copy of an embedded style snapshot, replacing whatever \a item already owned. */
void BKE_paint_vector_item_style_copy(PaintVectorItem &item, const PaintShapeSettings &src)
{
  BKE_paint_vector_style_free(item.style);
  BKE_paint_vector_style_copy(item.style, src);
}

static void paint_vector_item_free(PaintVectorItem &item)
{
  paint_vector_item_points_free(item);
  paint_vector_item_splines_free(item);
  BKE_paint_vector_style_free(item.style);
  /* The embedded geometry owns its attribute arrays; a Shape item's is an empty state, which the
   * destructor accepts. Raw file-read bytes are valid to destroy too: #blend_read fixed their
   * pointers, as for #PaintCurve::geometry. */
  item.curve_patch_geometry.wrap().~CurvesGeometry();
}

/** A properly constructed, empty embedded geometry on \a item, replacing the bitwise state. */
static void paint_vector_item_geometry_init(PaintVectorItem &item)
{
  new (&item.curve_patch_geometry) bke::CurvesGeometry();
}

bool BKE_paint_vector_item_curve_geometry_is_valid(const PaintVectorItem &item)
{
  /* Both runtimes decide readability: the geometry's own (offsets, vertex groups) and the
   * attribute storage's, which its copy constructor dereferences unconditionally. A write-time
   * view leaves them null, and every attribute read then crashes. */
  return item.type == PAINT_VECTOR_ITEM_CURVE_PATCH &&
         item.curve_patch_geometry.runtime != nullptr &&
         item.curve_patch_geometry.attribute_storage.runtime != nullptr;
}

const bke::CurvesGeometry *BKE_paint_vector_item_curve_geometry_get(const PaintVectorItem &item)
{
  if (!BKE_paint_vector_item_curve_geometry_is_valid(item)) {
    return nullptr;
  }
  return &item.curve_patch_geometry.wrap();
}

const PaintVectorItem *BKE_paint_vector_curve_patch_item_get(const PaintVector &pv)
{
  if (pv.items_num > 0 && pv.active_item >= 0 && pv.active_item < pv.items_num &&
      pv.items[pv.active_item].type == PAINT_VECTOR_ITEM_CURVE_PATCH)
  {
    return &pv.items[pv.active_item];
  }
  for (const int i : IndexRange(pv.items_num)) {
    if (pv.items[i].type == PAINT_VECTOR_ITEM_CURVE_PATCH) {
      return &pv.items[i];
    }
  }
  return nullptr;
}

void BKE_paint_vector_items_clear(PaintVector &pv)
{
  for (int i = 0; i < pv.items_num; i++) {
    paint_vector_item_free(pv.items[i]);
  }
  MEM_SAFE_DELETE(pv.items);
  pv.items_num = 0;
  pv.active_item = 0;
}

PaintVectorItem &BKE_paint_vector_item_add(PaintVector &pv)
{
  PaintVectorItem *items = MEM_new_array<PaintVectorItem>(pv.items_num + 1, __func__);
  /* Shallow move of the old array into the bigger one: the items keep their owned arrays and the
   * old array is freed without walking them, so no duplication is needed here. */
  for (int i = 0; i < pv.items_num; i++) {
    items[i] = pv.items[i];
  }
  MEM_delete(pv.items);
  pv.items = items;
  pv.items_num++;
  pv.active_item = pv.items_num - 1;
  /* The new item's embedded geometry starts properly constructed, not merely zeroed: it must be
   * destructible through the free path and copyable through the placement-new copy sites. */
  paint_vector_item_geometry_init(items[pv.items_num - 1]);
  return pv.items[pv.items_num - 1];
}

bool BKE_paint_vector_item_remove(PaintVector &pv, const int index)
{
  if (index < 0 || index >= pv.items_num) {
    return false;
  }
  paint_vector_item_free(pv.items[index]);
  const int new_num = pv.items_num - 1;
  if (new_num == 0) {
    MEM_delete(pv.items);
    pv.items = nullptr;
  }
  else {
    PaintVectorItem *items = MEM_new_array<PaintVectorItem>(new_num, __func__);
    /* Shallow move of every surviving item: the owned arrays transfer, the old block is freed
     * without walking them, exactly as #BKE_paint_vector_item_add does when it grows. */
    for (int i = 0, j = 0; i < pv.items_num; i++) {
      if (i != index) {
        items[j++] = pv.items[i];
      }
    }
    MEM_delete(pv.items);
    pv.items = items;
  }
  pv.items_num = new_num;
  /* Items after the removed one shifted down, so an active item past it follows its item. */
  if (pv.active_item > index) {
    pv.active_item--;
  }
  pv.active_item = std::min(pv.active_item, std::max(new_num - 1, 0));
  return true;
}

bool BKE_paint_vector_item_swap(PaintVector &pv, const int a, const int b)
{
  if (a < 0 || a >= pv.items_num || b < 0 || b >= pv.items_num) {
    return false;
  }
  if (a == b) {
    return true;
  }
  PaintVectorItem *items = MEM_new_array<PaintVectorItem>(pv.items_num, __func__);
  /* Shallow moves, exactly like #BKE_paint_vector_item_add / _remove: each owned array has one
   * destination, and the old block is freed without walking the items. */
  for (int i = 0; i < pv.items_num; i++) {
    items[i] = (i == a) ? pv.items[b] : (i == b) ? pv.items[a] : pv.items[i];
  }
  MEM_delete(pv.items);
  pv.items = items;
  if (pv.active_item == a) {
    pv.active_item = b;
  }
  else if (pv.active_item == b) {
    pv.active_item = a;
  }
  return true;
}

MutableSpan<PaintVectorPoint> BKE_paint_vector_item_points_alloc(PaintVectorItem &item,
                                                                const int num)
{
  paint_vector_item_points_free(item);
  if (num <= 0) {
    return {};
  }
  item.points = MEM_new_array<PaintVectorPoint>(num, __func__);
  item.points_num = num;
  return MutableSpan<PaintVectorPoint>(item.points, num);
}

MutableSpan<PaintVectorSpline> BKE_paint_vector_item_splines_alloc(PaintVectorItem &item,
                                                                  const int num)
{
  paint_vector_item_splines_free(item);
  if (num <= 0) {
    return {};
  }
  item.splines = MEM_new_array<PaintVectorSpline>(num, __func__);
  item.splines_num = num;
  return MutableSpan<PaintVectorSpline>(item.splines, num);
}

void BKE_paint_vector_item_style_init(PaintVectorItem &item)
{
  BKE_paint_shape_settings_init(&item.style);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Material link
 * \{ */

/** The ID as a PaintVector only when it really is one; custom properties can hold any ID. */
static PaintVector *paint_vector_from_id(ID *id)
{
  if (id == nullptr || GS(id->name) != PaintVector::id_type) {
    return nullptr;
  }
  return reinterpret_cast<PaintVector *>(id);
}

static IDProperty *paint_vector_material_group(const Material &ma, const bool create)
{
  if (!create) {
    IDProperty *root = IDP_GetProperties(const_cast<ID *>(&ma.id));
    if (root == nullptr) {
      return nullptr;
    }
    return IDP_GetPropertyTypeFromGroup(root, PAINT_VECTOR_MATERIAL_GROUP, IDP_GROUP);
  }
  IDProperty *root = IDP_EnsureProperties(const_cast<ID *>(&ma.id));
  IDProperty *group = IDP_GetPropertyTypeFromGroup(root, PAINT_VECTOR_MATERIAL_GROUP, IDP_GROUP);
  if (group == nullptr) {
    IDPropertyTemplate val{0};
    group = IDP_New(IDP_GROUP, &val, PAINT_VECTOR_MATERIAL_GROUP);
    IDP_AddToGroup(root, group);
  }
  return group;
}

/** The group property referencing \a pv, or null. The reference is matched by the ID pointer, so
 * renaming the PaintVector never orphans it. */
static IDProperty *paint_vector_material_prop_for_id(IDProperty *group, const PaintVector &pv)
{
  for (IDProperty &prop : group->data.group) {
    if (prop.type == IDP_ID && IDP_ID_get(&prop) == &pv.id) {
      return &prop;
    }
  }
  return nullptr;
}

void BKE_paint_vector_material_link(Material &ma, PaintVector &pv)
{
  IDProperty *group = paint_vector_material_group(ma, true);
  if (paint_vector_material_prop_for_id(group, pv) != nullptr) {
    return;
  }
  /* First unused stable key (`vector_0`, `vector_1`, ...). Deliberately not the ID name: a rename
   * must not break lookup or create a duplicate link. */
  char key[32];
  for (int n = 0;; n++) {
    SNPRINTF(key, "vector_%d", n);
    if (IDP_GetPropertyFromGroup(group, key) == nullptr) {
      break;
    }
  }
  IDPropertyTemplate val{0};
  val.id = &pv.id;
  IDProperty *prop = IDP_New(IDP_ID, &val, key);
  IDP_AddToGroup(group, prop);
}

void BKE_paint_vector_material_unlink(Material &ma, const PaintVector &pv)
{
  IDProperty *group = paint_vector_material_group(ma, false);
  if (group == nullptr) {
    return;
  }
  IDProperty *prop = paint_vector_material_prop_for_id(group, pv);
  if (prop != nullptr) {
    IDP_FreeFromGroup(group, prop);
  }
}

PaintVector *BKE_paint_vector_material_get(const Material &ma, const char *name)
{
  IDProperty *group = paint_vector_material_group(ma, false);
  if (group == nullptr) {
    return nullptr;
  }
  /* Lookup is by the PaintVector's *name*, independent of the storage key. */
  for (IDProperty &prop : group->data.group) {
    if (prop.type != IDP_ID) {
      continue;
    }
    PaintVector *pv = paint_vector_from_id(IDP_ID_get(&prop));
    if (pv != nullptr && STREQ(pv->id.name + 2, name)) {
      return pv;
    }
  }
  return nullptr;
}

int BKE_paint_vector_material_count(const Material &ma)
{
  IDProperty *group = paint_vector_material_group(ma, false);
  if (group == nullptr) {
    return 0;
  }
  int count = 0;
  for (const IDProperty &prop : group->data.group) {
    if (prop.type == IDP_ID && paint_vector_from_id(IDP_ID_get(const_cast<IDProperty *>(&prop)))) {
      count++;
    }
  }
  return count;
}

PaintVector *BKE_paint_vector_material_get_index(const Material &ma, const int index)
{
  IDProperty *group = paint_vector_material_group(ma, false);
  if (group == nullptr || index < 0) {
    return nullptr;
  }
  int i = 0;
  for (IDProperty &prop : group->data.group) {
    PaintVector *pv = (prop.type == IDP_ID) ? paint_vector_from_id(IDP_ID_get(&prop)) : nullptr;
    if (pv == nullptr) {
      continue;
    }
    if (i == index) {
      return pv;
    }
    i++;
  }
  return nullptr;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name IDType callbacks
 * \{ */

static void paint_vector_copy_data(Main * /*bmain*/,
                                   std::optional<Library *> /*owner_library*/,
                                   ID *id_dst,
                                   const ID *id_src,
                                   const int /*flag*/)
{
  PaintVector *pv_dst = id_cast<PaintVector *>(id_dst);
  const PaintVector *pv_src = id_cast<const PaintVector *>(id_src);

  /* The framework may have shallow-copied the source pointers into the copy; drop them so an
   * empty source cannot make free_data free the source's array. */
  pv_dst->items = nullptr;
  pv_dst->items_num = 0;

  if (pv_src->items_num <= 0) {
    return;
  }
  pv_dst->items = MEM_new_array<PaintVectorItem>(pv_src->items_num, __func__);
  pv_dst->items_num = pv_src->items_num;
  pv_dst->active_item = pv_src->active_item;
  pv_dst->flag = pv_src->flag;

  for (int i = 0; i < pv_src->items_num; i++) {
    const PaintVectorItem &src = pv_src->items[i];
    PaintVectorItem &dst = pv_dst->items[i];

    const int points_num = src.points_num;
    const int splines_num = src.splines_num;
    const PaintVectorPoint *points = src.points;
    const PaintVectorSpline *splines = src.splines;
    const PaintShapeSettings style = src.style;

    dst = src;
    /* Restore the source pointers the shallow copy above overwrote, then duplicate the arrays.
     * Every owned pointer must be reset here and re-duplicated below; a new owned field has to
     * be added to both of these steps (and to the static_asserts at the top of this file). */
    dst.points = nullptr;
    dst.splines = nullptr;
    dst.points_num = 0;
    dst.splines_num = 0;
    dst.style.stroke_profile = nullptr;
    dst.style.fill_profile = nullptr;
    dst.style.stroke_ramp = nullptr;

    if (points_num > 0) {
      dst.points = MEM_dupalloc(points);
      dst.points_num = points_num;
    }
    if (splines_num > 0) {
      dst.splines = MEM_dupalloc(splines);
      dst.splines_num = splines_num;
    }
    BKE_paint_vector_item_style_copy(dst, style);

    if (BKE_paint_vector_item_curve_geometry_is_valid(src)) {
      /* The shallow copy aliased the source's embedded geometry; replace it with a real deep copy.
       * The params and name are plain data the block copy already carried. */
      new (&dst.curve_patch_geometry) bke::CurvesGeometry(src.curve_patch_geometry.wrap());
    }
    else {
      /* A Shape item owns no geometry, and a corrupt Curve Patch item must never be dereferenced:
       * rebuild the empty state instead of keeping the shallow copy. */
      paint_vector_item_geometry_init(dst);
    }
  }
}

static void paint_vector_free_data(ID *id)
{
  PaintVector *pv = id_cast<PaintVector *>(id);
  BKE_paint_vector_items_clear(*pv);
}

static void paint_vector_foreach_id(ID *id, LibraryForeachIDData *data)
{
  PaintVector *pv = id_cast<PaintVector *>(id);
  for (int i = 0; i < pv->items_num; i++) {
    PaintShapeSettings &style = pv->items[i].style;
    /* A Curve Patch curve's external source: read by the effect, never owned by the document. */
    BKE_LIB_FOREACHID_PROCESS_ID(data, pv->items[i].curve_object, IDWALK_CB_NOP);
    /* The curve source and texture assignments are snapshot references used only to redraw the
     * item; they are not owned by the vector document, so keep them non-counting references. */
    BKE_LIB_FOREACHID_PROCESS_ID(data, style.curve_source_collection, IDWALK_CB_NOP);
    BKE_LIB_FOREACHID_PROCESS_ID(data, style.curve_source_object, IDWALK_CB_NOP);
    BKE_LIB_FOREACHID_PROCESS_ID(data, style.fill_texture.image, IDWALK_CB_NOP);
    BKE_LIB_FOREACHID_PROCESS_ID(data, style.fill_texture.material, IDWALK_CB_NOP);
    BKE_LIB_FOREACHID_PROCESS_ID(data, style.fill_texture.layer_owner, IDWALK_CB_NOP);
    BKE_LIB_FOREACHID_PROCESS_ID(data, style.fill_texture.tex, IDWALK_CB_NOP);
    BKE_LIB_FOREACHID_PROCESS_ID(data, style.stroke_texture.image, IDWALK_CB_NOP);
    BKE_LIB_FOREACHID_PROCESS_ID(data, style.stroke_texture.material, IDWALK_CB_NOP);
    BKE_LIB_FOREACHID_PROCESS_ID(data, style.stroke_texture.layer_owner, IDWALK_CB_NOP);
    BKE_LIB_FOREACHID_PROCESS_ID(data, style.stroke_texture.tex, IDWALK_CB_NOP);
  }
}

/**
 * One Curve Patch item's embedded geometry, prepared for the file and kept alive until both of its
 * writes have run.
 *
 * `blend_write_prepare()` is a write-time view: it drops the attribute storage's runtime pointer and
 * swaps the attribute and point-data state for the filtered DNA view. For #PaintCurve::geometry
 * (and every other `CurvesGeometry` stored inside an ID struct) only the buffer copy made by
 * `write_id_struct()` is touched, so leaving the live ID in that state is harmless. A
 * #PaintVectorItem lives behind `PaintVector::items`, which is NOT part of the ID struct: the
 * prepare would mutate the live item, and the next tool entry then dereferenced the nulled runtime
 * (a crash inside #curve_patch_document_from_vector).
 *
 * The prepared state must also be written BEFORE the items array: that block carries the prepared
 * `attribute_storage.dna_attributes` pointer, which the reader needs to rebuild the attributes. A
 * deep copy per item provides both halves; it shares the attribute arrays through implicit
 * sharing, so no pixel data is duplicated.
 */
struct CurvePatchGeometryWrite {
  bke::CurvesGeometry geometry;
  ResourceScope scope;
  bke::CurvesGeometry::BlendWriteData write_data;
  /** The copy's own runtime, nulled by the prepare and put back for the destructor to free. */
  bke::AttributeStorageRuntime *storage_runtime = nullptr;
  /** The point-data struct the prepare rewrote; restored for the destructor's free pass. */
  CustomData point_data = {};

  CurvePatchGeometryWrite(BlendWriter *writer, const bke::CurvesGeometry &source)
      : geometry(source), write_data(writer, scope)
  {
  }

  ~CurvePatchGeometryWrite()
  {
    geometry.attribute_storage.wrap().runtime = storage_runtime;
    geometry.point_data = point_data;
  }

  CurvePatchGeometryWrite(const CurvePatchGeometryWrite &) = delete;
  CurvePatchGeometryWrite &operator=(const CurvePatchGeometryWrite &) = delete;
};

static void paint_vector_blend_write(BlendWriter *writer, ID *id, const void *id_address)
{
  PaintVector *pv = id_cast<PaintVector *>(id);

  /* A geometry without a runtime cannot be read, copied or written. This only happens to data
   * corrupted by an older build's live write-time view; repair it to an empty, constructed state
   * before it reaches the file, so the saved item stays usable and keeps its counts in step with
   * the (empty) geometry record written below. */
  Vector<std::unique_ptr<CurvePatchGeometryWrite>> prepared(pv->items_num);
  for (int i = 0; i < pv->items_num; i++) {
    PaintVectorItem &item = pv->items[i];
    if (item.type != PAINT_VECTOR_ITEM_CURVE_PATCH) {
      continue;
    }
    if (!BKE_paint_vector_item_curve_geometry_is_valid(item)) {
      paint_vector_item_geometry_init(item);
    }
    auto entry = std::make_unique<CurvePatchGeometryWrite>(writer, item.curve_patch_geometry.wrap());
    entry->storage_runtime = entry->geometry.attribute_storage.wrap().runtime;
    entry->point_data = entry->geometry.point_data;
    entry->geometry.blend_write_prepare(entry->write_data, !BLO_write_is_undo(writer));
    prepared[i] = std::move(entry);
  }

  writer->write_id_struct(id_address, pv);
  BKE_id_blend_write(writer, &pv->id);

  /* The items themselves are one array block, matching the single
   * `BLO_read_array_and_validate_size` in the reader. Writing each item as its own block would
   * make the reader see an array of count 1 and drop every item but a lone one. The Curve Patch
   * slots are replaced by their prepared geometry: this block has to carry the attribute array
   * pointer the geometry's own write below refers to. */
  if (pv->items_num > 0) {
    /* `MEM_new_array`, not the uninitialized variant: `PaintVectorItem` embeds a `CurvesGeometry`
     * whose default member initializers make it non-trivially constructible. Every slot is then
     * overwritten by the item it stands for. */
    PaintVectorItem *items_write = MEM_new_array<PaintVectorItem>(pv->items_num, __func__);
    for (int i = 0; i < pv->items_num; i++) {
      items_write[i] = pv->items[i];
      if (prepared[i]) {
        memcpy(&items_write[i].curve_patch_geometry,
               static_cast<const CurvesGeometry *>(&prepared[i]->geometry),
               sizeof(CurvesGeometry));
      }
    }
    /* Written under the live array's address: the reader resolves `PaintVector::items` (stored in
     * the ID struct above) through the block's old address, which the temporary copy does not
     * have. */
    writer->write_struct_array_at_address(pv->items_num, pv->items, items_write);
    MEM_delete(items_write);
  }
  for (int i = 0; i < pv->items_num; i++) {
    PaintVectorItem &item = pv->items[i];
    if (item.points_num > 0) {
      writer->write_struct_array(item.points_num, item.points);
    }
    if (item.splines_num > 0) {
      writer->write_struct_array(item.splines_num, item.splines);
    }
    /* The reader consumes a Curve Patch item's embedded geometry BEFORE the style profiles
     * (`paint_vector_blend_read_data`), so the writer has to follow that order. */
    if (prepared[i]) {
      prepared[i]->geometry.blend_write(*writer, pv->id, prepared[i]->write_data);
    }
    if (item.style.stroke_profile != nullptr) {
      BKE_curvemapping_blend_write(writer, item.style.stroke_profile);
    }
    if (item.style.fill_profile != nullptr) {
      BKE_curvemapping_blend_write(writer, item.style.fill_profile);
    }
    if (item.style.stroke_ramp != nullptr) {
      writer->write_struct(item.style.stroke_ramp);
    }
  }
}

static void paint_vector_blend_read_data(BlendDataReader *reader, ID *id)
{
  PaintVector *pv = id_cast<PaintVector *>(id);

  BLO_read_array_and_validate_size(reader, &pv->items, &pv->items_num);
  for (int i = 0; i < pv->items_num; i++) {
    PaintVectorItem &item = pv->items[i];

    BLO_read_array_and_validate_size(reader, &item.points, &item.points_num);
    BLO_read_array_and_validate_size(reader, &item.splines, &item.splines_num);

    if (item.type == PAINT_VECTOR_ITEM_CURVE_PATCH) {
      item.curve_patch_geometry.wrap().blend_read(*reader);
      if (item.curve_patch_params.version < 1) {
        item.curve_patch_params.opacity = 1.0f;
        item.curve_patch_params.version = 1;
      }
    }
    else {
      /* A Shape item owns no geometry: the raw block read above carries whatever live pointers the
       * writer's snapshot held. Reset it to a properly constructed empty state instead of keeping
       * (or destructing) the raw bytes. */
      paint_vector_item_geometry_init(item);
    }

    BLO_read_struct(reader, CurveMapping, &item.style.stroke_profile);
    if (item.style.stroke_profile != nullptr) {
      BKE_curvemapping_blend_read(reader, item.style.stroke_profile);
      BKE_curvemapping_init(item.style.stroke_profile);
    }
    BLO_read_struct(reader, CurveMapping, &item.style.fill_profile);
    if (item.style.fill_profile != nullptr) {
      BKE_curvemapping_blend_read(reader, item.style.fill_profile);
      BKE_curvemapping_init(item.style.fill_profile);
    }
    BLO_read_struct(reader, ColorBand, &item.style.stroke_ramp);
  }
}

IDTypeInfo IDType_ID_PV = {
    .id_code = PaintVector::id_type,
    .id_filter = FILTER_ID_PV,
    /* Curve source and texture snapshot references only; the ID itself owns no images or
     * materials. */
    .dependencies_id_types = FILTER_ID_GR | FILTER_ID_OB | FILTER_ID_IM | FILTER_ID_MA |
                             FILTER_ID_TE,
    .main_listbase_index = INDEX_ID_PV,
    .struct_size = sizeof(PaintVector),
    .name = "PaintVector",
    .name_plural = N_("paint_vectors"),
    .translation_context = BLT_I18NCONTEXT_ID_PAINTVECTOR,
    /* NO_ANIMDATA: without it the anim-data code would read the member after `ID id` (here the
     * `items` pointer) as an `AnimData *`, corrupting the item array on copy / animation /
     * outliner. Same reason Brush / Palette / PaintCurve set it. */
    .flags = IDTYPE_FLAGS_APPEND_IS_REUSABLE | IDTYPE_FLAGS_NO_ANIMDATA,
    .asset_type_info = nullptr,

    .init_data = nullptr,
    .copy_data = paint_vector_copy_data,
    .free_data = paint_vector_free_data,
    .make_local = nullptr,
    .foreach_id = paint_vector_foreach_id,
    .foreach_cache = nullptr,
    .foreach_path = nullptr,
    .foreach_working_space_color = nullptr,
    .owner_pointer_get = nullptr,

    .blend_write = paint_vector_blend_write,
    .blend_read_data = paint_vector_blend_read_data,
    .blend_read_after_liblink = nullptr,

    .blend_read_undo_preserve = nullptr,

    .lib_override_apply_post = nullptr,
};

/** \} */

PaintVector *BKE_paint_vector_add(Main *bmain, const char *name)
{
  return BKE_id_new<PaintVector>(bmain, name);
}

void BKE_paint_vector_tag_changed(PaintVector &pv)
{
  pv.bake_revision++;
}

void BKE_paint_vector_tag_baked(PaintVector &pv)
{
  pv.flag |= PAINT_VECTOR_BAKED;
  pv.baked_revision = pv.bake_revision;
}

bool BKE_paint_vector_was_baked(const PaintVector &pv)
{
  return (pv.flag & PAINT_VECTOR_BAKED) != 0;
}

bool BKE_paint_vector_needs_rebake(const PaintVector &pv)
{
  return pv.bake_revision != pv.baked_revision;
}

/* -------------------------------------------------------------------- */
/** \name Curve Patch params converter
 *
 * The field-by-field mirror between the DNA #PaintVectorCurveParams and `bke::CurvePatchParams`.
 * Kept in BKE (not the editors) so the bake renderer can read the frozen parameters without
 * dragging editor types in. The DNA mirror repeats the source struct's field order one to one.
 * \{ */

bke::CurvePatchParams BKE_paint_vector_curve_params_decode(const PaintVectorCurveParams &p)
{
  bke::CurvePatchParams out;
  out.radius = p.radius;
  out.radius_per_size = p.radius_per_size;
  out.swap_axis = (p.swap_axis != 0);
  out.length_mode = bke::CurvePatchLengthMode(p.length_mode);
  out.length_repeat = p.length_repeat;
  out.radius_interp = bke::CurvePatchRadiusInterp(p.radius_interp);
  out.end_falloff_mode = bke::CurvePatchEndFalloff(p.end_falloff_mode);
  out.end_falloff_percent = p.end_falloff_percent;
  out.start_point_shape = bke::CurvePatchPointShape(p.start_point_shape);
  out.end_point_shape = bke::CurvePatchPointShape(p.end_point_shape);
  out.stamp_mode = bke::CurvePatchStampMode(p.stamp_mode);
  out.stamp_layout = bke::CurvePatchStampLayout(p.stamp_layout);
  out.stamp_projection = bke::CurvePatchStampProjection(p.stamp_projection);
  out.stamp_use_random_angle = (p.stamp_use_random_angle != 0);
  out.stamp_size_random = p.stamp_size_random;
  out.stamp_strength_random = p.stamp_strength_random;
  out.stamp_spacing_random = p.stamp_spacing_random;
  out.stamp_flip_x_random = p.stamp_flip_x_random;
  out.stamp_flip_y_random = p.stamp_flip_y_random;
  out.stamp_seed = uint32_t(p.stamp_seed);
  out.spacing_frac = p.spacing_frac;
  out.jitter_amount = p.jitter_amount;
  /* Data written before the field existed is zero-filled (both axes); clamp a malformed persisted
   * value to the enum's range so it cannot select an undefined axis. */
  out.jitter_axis = eBrushJitterAxis(std::clamp(p.jitter_axis, 0, 2));
  out.base_angle = p.base_angle;
  out.random_angle = p.random_angle;
  copy_v3_v3(out.plane_normal, p.plane_normal);
  out.final_quality = (p.final_quality != 0);
  /* Zero-filled data from before the field existed reads as fully opaque. */
  out.opacity = p.version >= 1 ? std::clamp(p.opacity, 0.0f, 1.0f) : 1.0f;
  out.hidden = (p.hidden != 0);
  /* The single normalization point for a persisted value: garbage outside the axis bits (a bad
   * write, hand-assembled Python data) must not reach revision_hash_params, operator== or the
   * stamped pass set. Zero-filled data from before the field existed already decodes as 0, so no
   * version bump is needed. */
  out.symmetry_flags = p.symmetry_flags & PAINT_SYMM_AXIS_ALL;
  return out;
}

PaintVectorCurveParams BKE_paint_vector_curve_params_encode(const bke::CurvePatchParams &p)
{
  PaintVectorCurveParams out;
  out.radius = p.radius;
  out.radius_per_size = p.radius_per_size;
  out.swap_axis = p.swap_axis ? 1 : 0;
  out.length_mode = int(p.length_mode);
  out.length_repeat = p.length_repeat;
  out.radius_interp = int(p.radius_interp);
  out.end_falloff_mode = int(p.end_falloff_mode);
  out.end_falloff_percent = p.end_falloff_percent;
  out.start_point_shape = int(p.start_point_shape);
  out.end_point_shape = int(p.end_point_shape);
  out.stamp_mode = int(p.stamp_mode);
  out.stamp_layout = int(p.stamp_layout);
  out.stamp_projection = int(p.stamp_projection);
  out.stamp_use_random_angle = p.stamp_use_random_angle ? 1 : 0;
  out.stamp_size_random = p.stamp_size_random;
  out.stamp_strength_random = p.stamp_strength_random;
  out.stamp_spacing_random = p.stamp_spacing_random;
  out.stamp_flip_x_random = p.stamp_flip_x_random;
  out.stamp_flip_y_random = p.stamp_flip_y_random;
  out.stamp_seed = int(p.stamp_seed);
  out.spacing_frac = p.spacing_frac;
  out.jitter_amount = p.jitter_amount;
  out.jitter_axis = int(p.jitter_axis);
  out.base_angle = p.base_angle;
  out.random_angle = p.random_angle;
  copy_v3_v3(out.plane_normal, p.plane_normal);
  out.final_quality = p.final_quality ? 1 : 0;
  out.opacity = p.opacity;
  out.hidden = p.hidden ? 1 : 0;
  out.symmetry_flags = p.symmetry_flags;
  out.version = 1;
  return out;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Curve Width scale
 *
 * The user-facing Width over the stored world-space `radius`: one unit is 5 px of brush size, so
 * 100 is a 500 px brush. Shared by the list slider (RNA) and the layer session's radial control so
 * both read and write the same value; `radius_per_size` is deliberately left alone here -- it is
 * the curve's world-units-per-pixel ratio, kept fixed by the layer sync, and scaling it with the
 * radius would make Width snap back to its old value on every edit.
 * \{ */

/** One Width unit is this many px of the brush size the curve was made with. */
static constexpr float CURVE_PATCH_WIDTH_PX_PER_UNIT = 5.0f;
/** The reference brush size of data written before the ratio existed: 500 px. */
static constexpr float CURVE_PATCH_WIDTH_FALLBACK_BRUSH_PX = 500.0f;

/** The curve's world-units-per-Width-unit ratio, or 0 when the scale is unusable. */
static float curve_patch_width_ratio_get(const PaintVectorCurveParams &params)
{
  if (params.radius_per_size > 0.0f) {
    return params.radius_per_size;
  }
  /* Data written before the ratio existed, or a curve whose brush had a zero Size: treat its
   * current radius as the 500 px reference, so the slider still opens on a usable value. */
  if (params.radius > 0.0f) {
    return params.radius / CURVE_PATCH_WIDTH_FALLBACK_BRUSH_PX;
  }
  return 0.0f;
}

float BKE_paint_vector_curve_width_get(const PaintVectorCurveParams &params)
{
  const float ratio = curve_patch_width_ratio_get(params);
  if (ratio <= 0.0f) {
    return 0.0f;
  }
  return params.radius / (ratio * CURVE_PATCH_WIDTH_PX_PER_UNIT);
}

void BKE_paint_vector_curve_width_set(PaintVectorCurveParams &params, float width)
{
  const float ratio = curve_patch_width_ratio_get(params);
  if (ratio <= 0.0f) {
    return;
  }
  params.radius = std::max(width, 0.0f) * ratio * CURVE_PATCH_WIDTH_PX_PER_UNIT;
}

/** \} */

}  // namespace blender
