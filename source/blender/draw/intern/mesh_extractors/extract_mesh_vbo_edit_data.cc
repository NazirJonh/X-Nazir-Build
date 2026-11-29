/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup draw
 */

#include "DNA_meshdata_types.h"

#include "BKE_attribute.hh"
#include "BKE_customdata.hh"
#include "BKE_paint.hh"

#include "extract_mesh.hh"

#include "draw_cache_impl.hh"

#include "draw_subdivision.hh"

namespace blender::draw {

static void mesh_render_data_edge_flag(const MeshRenderData &mr,
                                       const BMEdge *eed,
                                       EditLoopData &eattr)
{
  const ToolSettings *ts = mr.toolsettings;
  const bool is_vertex_select_mode = (ts != nullptr) && (ts->selectmode & SCE_SELECT_VERTEX) != 0;
  const bool is_face_only_select_mode = (ts != nullptr) && (ts->selectmode == SCE_SELECT_FACE);

  if (eed == mr.eed_act) {
    eattr.e_flag |= VFLAG_EDGE_ACTIVE;
  }
  if (!is_vertex_select_mode && BM_elem_flag_test(eed, BM_ELEM_SELECT)) {
    eattr.e_flag |= VFLAG_EDGE_SELECTED;
  }
  if (is_vertex_select_mode && BM_elem_flag_test(eed->v1, BM_ELEM_SELECT) &&
      BM_elem_flag_test(eed->v2, BM_ELEM_SELECT))
  {
    eattr.e_flag |= VFLAG_EDGE_SELECTED;
    eattr.e_flag |= VFLAG_VERT_SELECTED;
  }
  if (BM_elem_flag_test(eed, BM_ELEM_SEAM)) {
    eattr.e_flag |= VFLAG_EDGE_SEAM;
  }
  if (!BM_elem_flag_test(eed, BM_ELEM_SMOOTH)) {
    eattr.e_flag |= VFLAG_EDGE_SHARP;
  }

  /* Use active edge color for active face edges because
   * specular highlights make it hard to see #55456#510873.
   *
   * This isn't ideal since it can't be used when mixing edge/face modes
   * but it's still better than not being able to see the active face. */
  if (is_face_only_select_mode) {
    if (mr.efa_act != nullptr) {
      if (BM_edge_in_face(eed, mr.efa_act)) {
        eattr.e_flag |= VFLAG_EDGE_ACTIVE;
      }
    }
  }

  /* Use half a byte for value range */
  if (mr.edge_crease_ofs != -1) {
    float crease = BM_ELEM_CD_GET_FLOAT(eed, mr.edge_crease_ofs);
    if (crease > 0) {
      eattr.crease = uchar(ceil(crease * 15.0f));
    }
  }
  /* Use a byte for value range */
  if (mr.bweight_ofs != -1) {
    float bweight = BM_ELEM_CD_GET_FLOAT(eed, mr.bweight_ofs);
    if (bweight > 0) {
      eattr.bweight = uchar(bweight * 255.0f);
    }
  }
#ifdef WITH_FREESTYLE
  if (mr.freestyle_edge_ofs != -1) {
    if (BM_ELEM_CD_GET_BOOL(eed, mr.freestyle_edge_ofs)) {
      eattr.e_flag |= VFLAG_EDGE_FREESTYLE;
    }
  }
#endif
}

static void mesh_render_data_vert_flag(const MeshRenderData &mr,
                                       const BMVert *eve,
                                       EditLoopData &eattr)
{
  if (eve == mr.eve_act) {
    eattr.e_flag |= VFLAG_VERT_ACTIVE;
  }
  if (BM_elem_flag_test(eve, BM_ELEM_SELECT)) {
    eattr.e_flag |= VFLAG_VERT_SELECTED;
  }
  /* Use half a byte for value range */
  if (mr.vert_crease_ofs != -1) {
    float crease = BM_ELEM_CD_GET_FLOAT(eve, mr.vert_crease_ofs);
    if (crease > 0) {
      eattr.crease |= uchar(ceil(crease * 15.0f)) << 4;
    }
  }
}

/** \name Proportional editing falloff highlight
 *
 * The proportional editing falloff highlight colors edges and faces by their influence (see
 * #blender::ed::transform::get_proportional_falloff_factors). So the edge and face shaders can
 * read it through the `data` attribute they already consume, the per-vertex factor is quantized
 * into the 5 upper bits (3-7) of #EditLoopData::v_flag (the shaders decode it as
 * `float(data.x >> 3) / 31.0f`). It stays zero while no proportional transform is running, and the
 * vertex points batch keeps reading the full precision #MeshRenderData::prop_falloff through its
 * own `falloff` attribute.
 * \{ */

/** #EditLoopData::v_flag bits used by the mesh edit overlay. The bits above are reserved for the
 * proportional editing falloff highlight: #mesh_render_data_face_flag can still write the UV edit
 * flags (e.g. #VFLAG_FACE_UV_ACTIVE) into the same byte, so the face value is masked down to these
 * before the falloff is packed (the UV overlay uses the separate UV edit data VBO). */
static constexpr uchar VFLAG_MESH_EDIT_FACE_MASK = VFLAG_FACE_ACTIVE | VFLAG_FACE_SELECTED |
                                                   VFLAG_FACE_FREESTYLE;

/** Quantize the falloff \a factor into the reserved bits of #EditLoopData::v_flag (bits 3-7). */
static uchar mesh_render_data_prop_falloff_bits(float factor)
{
  if (factor <= 0.0f) {
    return 0;
  }
  if (factor > 1.0f) {
    factor = 1.0f;
  }
  return uchar(int(factor * 31.0f + 0.5f) << 3);
}

/** Falloff bits of \a eve. */
static uchar mesh_render_data_prop_falloff_vert_bits(const MeshRenderData &mr, const BMVert *eve)
{
  if ((eve == nullptr) || mr.prop_falloff.is_empty()) {
    return 0;
  }
  const int vert_index = BM_elem_index_get(eve);
  if (uint(vert_index) >= uint(mr.prop_falloff.size())) {
    return 0;
  }
  return mesh_render_data_prop_falloff_bits(mr.prop_falloff[vert_index]);
}

/** Average falloff bits of the vertices of \a eed. Used for the subdivided points along a
 * coarse edge, which are not at a coarse vertex. */
static uchar mesh_render_data_prop_falloff_edge_bits(const MeshRenderData &mr, const BMEdge *eed)
{
  if ((eed == nullptr) || mr.prop_falloff.is_empty()) {
    return 0;
  }
  float total = 0.0f;
  int counted = 0;
  for (const BMVert *eve : {eed->v1, eed->v2}) {
    const int vert_index = BM_elem_index_get(eve);
    if (uint(vert_index) < uint(mr.prop_falloff.size())) {
      total += mr.prop_falloff[vert_index];
      counted++;
    }
  }
  return (counted != 0) ? mesh_render_data_prop_falloff_bits(total / counted) : uchar(0);
}

/** Average falloff bits of the vertices of \a efa. Used for the interior points of a subdivided
 * face, which are neither at a coarse vertex nor on a coarse edge. */
static uchar mesh_render_data_prop_falloff_face_bits(const MeshRenderData &mr, const BMFace *efa)
{
  if ((efa == nullptr) || mr.prop_falloff.is_empty()) {
    return 0;
  }
  float total = 0.0f;
  const BMLoop *loop = BM_FACE_FIRST_LOOP(efa);
  for ([[maybe_unused]] const int i : IndexRange(efa->len)) {
    const int vert_index = BM_elem_index_get(loop->v);
    if (uint(vert_index) < uint(mr.prop_falloff.size())) {
      total += mr.prop_falloff[vert_index];
    }
    loop = loop->next;
  }
  return (efa->len != 0) ? mesh_render_data_prop_falloff_bits(total / efa->len) : uchar(0);
}

/** \} */

static const GPUVertFormat &get_edit_data_format()
{
  static const GPUVertFormat format = []() {
    GPUVertFormat format{};
    /* WARNING: Adjust #EditLoopData struct accordingly. */
    GPU_vertformat_attr_add(&format, "data", gpu::VertAttrType::UINT_8_8_8_8);
    GPU_vertformat_alias_add(&format, "flag");
    return format;
  }();
  return format;
}

static void extract_edit_data_mesh(const MeshRenderData &mr, MutableSpan<EditLoopData> vbo_data)
{
  MutableSpan corners_data = vbo_data.take_front(mr.corners_num);
  MutableSpan loose_edge_data = vbo_data.slice(mr.corners_num, mr.loose_edges.size() * 2);
  MutableSpan loose_vert_data = vbo_data.take_back(mr.loose_verts.size());

  const BMUVOffsets uv_offsets_none = BMUVOFFSETS_NONE;
  const OffsetIndices faces = mr.faces;
  const Span<int> corner_verts = mr.corner_verts;
  const Span<int> corner_edges = mr.corner_edges;
  threading::parallel_for(faces.index_range(), 2048, [&](const IndexRange range) {
    for (const int face : range) {
      EditLoopData face_value = {};
      if (const BMFace *bm_face = bm_original_face_get(mr, face)) {
        mesh_render_data_face_flag(mr, bm_face, uv_offsets_none, face_value);
      }
      /* Keep the falloff bits free (see #VFLAG_MESH_EDIT_FACE_MASK). */
      face_value.v_flag &= VFLAG_MESH_EDIT_FACE_MASK;
      for (const int corner : faces[face]) {
        EditLoopData &value = corners_data[corner];
        value = face_value;
        if (const BMVert *bm_vert = bm_original_vert_get(mr, corner_verts[corner])) {
          mesh_render_data_vert_flag(mr, bm_vert, value);
          value.v_flag |= mesh_render_data_prop_falloff_vert_bits(mr, bm_vert);
        }
        if (const BMEdge *bm_edge = bm_original_edge_get(mr, corner_edges[corner])) {
          mesh_render_data_edge_flag(mr, bm_edge, value);
        }
      }
    }
  });

  const Span<int2> edges = mr.edges;
  mr.loose_edges.foreach_index(
      [&](const int edge_i, const int pos) {
        EditLoopData &value_1 = loose_edge_data[pos * 2 + 0];
        EditLoopData &value_2 = loose_edge_data[pos * 2 + 1];
        if (const BMEdge *bm_edge = bm_original_edge_get(mr, edge_i)) {
          value_1 = {};
          mesh_render_data_edge_flag(mr, bm_edge, value_1);
          value_2 = value_1;
        }
        else {
          value_2 = value_1 = {};
        }
        const int2 edge = edges[edge_i];
        if (const BMVert *bm_vert = bm_original_vert_get(mr, edge[0])) {
          mesh_render_data_vert_flag(mr, bm_vert, value_1);
          value_1.v_flag |= mesh_render_data_prop_falloff_vert_bits(mr, bm_vert);
        }
        if (const BMVert *bm_vert = bm_original_vert_get(mr, edge[1])) {
          mesh_render_data_vert_flag(mr, bm_vert, value_2);
          value_2.v_flag |= mesh_render_data_prop_falloff_vert_bits(mr, bm_vert);
        }
      },
      exec_mode::grain_size(2048));

  mr.loose_verts.foreach_index(
      [&](const int vert, const int pos) {
        loose_vert_data[pos] = {};
        if (const BMVert *eve = bm_original_vert_get(mr, vert)) {
          mesh_render_data_vert_flag(mr, eve, loose_vert_data[pos]);
          loose_vert_data[pos].v_flag |= mesh_render_data_prop_falloff_vert_bits(mr, eve);
        }
      },
      exec_mode::grain_size(2048));
}

static void extract_edit_data_bm(const MeshRenderData &mr, MutableSpan<EditLoopData> vbo_data)
{
  MutableSpan corners_data = vbo_data.take_front(mr.corners_num);
  MutableSpan loose_edge_data = vbo_data.slice(mr.corners_num, mr.loose_edges.size() * 2);
  MutableSpan loose_vert_data = vbo_data.take_back(mr.loose_verts.size());

  const BMesh &bm = *mr.bm;
  const BMUVOffsets uv_offsets_none = BMUVOFFSETS_NONE;

  threading::parallel_for(IndexRange(bm.totface), 2048, [&](const IndexRange range) {
    for (const int face_index : range) {
      const BMFace &face = *BM_face_at_index(&const_cast<BMesh &>(bm), face_index);
      EditLoopData face_value = {};
      mesh_render_data_face_flag(mr, &face, uv_offsets_none, face_value);
      /* Keep the falloff bits free (see #VFLAG_MESH_EDIT_FACE_MASK). */
      face_value.v_flag &= VFLAG_MESH_EDIT_FACE_MASK;
      const BMLoop *loop = BM_FACE_FIRST_LOOP(&face);
      for ([[maybe_unused]] const int i : IndexRange(face.len)) {
        const int index = BM_elem_index_get(loop);
        EditLoopData &value = corners_data[index];
        value = face_value;
        mesh_render_data_edge_flag(mr, loop->e, value);
        mesh_render_data_vert_flag(mr, loop->v, value);
        value.v_flag |= mesh_render_data_prop_falloff_vert_bits(mr, loop->v);
        loop = loop->next;
      }
    }
  });

  mr.loose_edges.foreach_index(
      [&](const int edge_i, const int pos) {
        EditLoopData &value_1 = loose_edge_data[pos * 2 + 0];
        EditLoopData &value_2 = loose_edge_data[pos * 2 + 1];
        const BMEdge &edge = *BM_edge_at_index(&const_cast<BMesh &>(bm), edge_i);
        value_1 = {};
        mesh_render_data_edge_flag(mr, &edge, value_1);
        value_2 = value_1;
        mesh_render_data_vert_flag(mr, edge.v1, value_1);
        mesh_render_data_vert_flag(mr, edge.v2, value_2);
        value_1.v_flag |= mesh_render_data_prop_falloff_vert_bits(mr, edge.v1);
        value_2.v_flag |= mesh_render_data_prop_falloff_vert_bits(mr, edge.v2);
      },
      exec_mode::grain_size(2048));

  mr.loose_verts.foreach_index(
      [&](const int vert_i, const int pos) {
        loose_vert_data[pos] = {};
        const BMVert &vert = *BM_vert_at_index(&const_cast<BMesh &>(bm), vert_i);
        mesh_render_data_vert_flag(mr, &vert, loose_vert_data[pos]);
        loose_vert_data[pos].v_flag |= mesh_render_data_prop_falloff_vert_bits(mr, &vert);
      },
      exec_mode::grain_size(2048));
}

gpu::VertBufPtr extract_edit_data(const MeshRenderData &mr)
{
  gpu::VertBufPtr vbo = gpu::VertBufPtr(GPU_vertbuf_create_with_format(get_edit_data_format()));
  const int size = mr.corners_num + mr.loose_indices_num;
  GPU_vertbuf_data_alloc(*vbo, size);
  MutableSpan vbo_data = vbo->data<EditLoopData>();
  if (mr.extract_type == MeshExtractType::Mesh) {
    extract_edit_data_mesh(mr, vbo_data);
  }
  else {
    extract_edit_data_bm(mr, vbo_data);
  }
  return vbo;
}

static void extract_edit_subdiv_data_mesh(const MeshRenderData &mr,
                                          const DRWSubdivCache &subdiv_cache,
                                          MutableSpan<EditLoopData> vbo_data)
{
  const BMUVOffsets uv_offsets_none = BMUVOFFSETS_NONE;
  const int corners_num = subdiv_cache.num_subdiv_loops;
  const int loose_edges_num = mr.loose_edges.size();
  const int verts_per_edge = subdiv_verts_per_coarse_edge(subdiv_cache);
  const Span<int> subdiv_loop_face_index(subdiv_cache.subdiv_loop_face_index, corners_num);
  const Span<int> subdiv_loop_vert_index = subdiv_cache.verts_orig_index->data<int>();
  /* NOTE: #subdiv_loop_edge_index already has the origindex layer baked in. */
  const Span<int> subdiv_loop_edge_index = subdiv_cache.edges_orig_index->data<int>();

  MutableSpan corners_data = vbo_data.take_front(corners_num);
  MutableSpan loose_edge_data = vbo_data.slice(corners_num, loose_edges_num * verts_per_edge);
  MutableSpan loose_vert_data = vbo_data.take_back(mr.loose_verts.size());

  threading::parallel_for(IndexRange(subdiv_cache.num_subdiv_quads), 2048, [&](IndexRange range) {
    for (const int subdiv_quad : range) {
      const int coarse_face = subdiv_loop_face_index[subdiv_quad * 4];
      const BMFace *bm_face = bm_original_face_get(mr, coarse_face);

      EditLoopData face_value = {};
      if (bm_face != nullptr) {
        mesh_render_data_face_flag(mr, bm_face, uv_offsets_none, face_value);
      }
      /* Keep the falloff bits free (see #VFLAG_MESH_EDIT_FACE_MASK). */
      face_value.v_flag &= VFLAG_MESH_EDIT_FACE_MASK;
      for (const int subdiv_corner : IndexRange(subdiv_quad * 4, 4)) {
        EditLoopData &value = corners_data[subdiv_corner];
        value = face_value;

        const int vert_origindex = subdiv_loop_vert_index[subdiv_corner];
        if (vert_origindex != -1) {
          if (const BMVert *bm_vert = bm_original_vert_get(mr, vert_origindex)) {
            mesh_render_data_vert_flag(mr, bm_vert, value);
          }
        }

        const int edge_origindex = subdiv_loop_edge_index[subdiv_corner];
        if (edge_origindex != -1) {
          if (const BMEdge *bm_edge = BM_edge_at_index(mr.bm, edge_origindex)) {
            mesh_render_data_edge_flag(mr, bm_edge, value);
          }
        }

        /* Falloff highlight: the factor of the coarse vertex, or the interpolated average
         * along the coarse edge / face for subdivided points that are not at a coarse vertex
         * (so the highlight stays continuous across the subdivided surface). */
        if (!mr.prop_falloff.is_empty()) {
          if (vert_origindex != -1) {
            value.v_flag |= mesh_render_data_prop_falloff_vert_bits(
                mr, bm_original_vert_get(mr, vert_origindex));
          }
          else if (edge_origindex != -1) {
            value.v_flag |= mesh_render_data_prop_falloff_edge_bits(
                mr, BM_edge_at_index(mr.bm, edge_origindex));
          }
          else {
            value.v_flag |= mesh_render_data_prop_falloff_face_bits(mr, bm_face);
          }
        }
      }
    }
  });

  const Span<int2> edges = mr.edges;
  mr.loose_edges.foreach_index(
      [&](const int edge_i, const int pos) {
        MutableSpan<EditLoopData> data = loose_edge_data.slice(pos * verts_per_edge,
                                                               verts_per_edge);
        if (const BMEdge *edge = bm_original_edge_get(mr, edge_i)) {
          EditLoopData value{};
          mesh_render_data_edge_flag(mr, edge, value);
          data.fill(value);
        }
        else {
          data.fill({});
        }
        const int2 edge = edges[edge_i];
        if (const BMVert *bm_vert = bm_original_vert_get(mr, edge[0])) {
          mesh_render_data_vert_flag(mr, bm_vert, data.first());
          data.first().v_flag |= mesh_render_data_prop_falloff_vert_bits(mr, bm_vert);
        }
        if (const BMVert *bm_vert = bm_original_vert_get(mr, edge[1])) {
          mesh_render_data_vert_flag(mr, bm_vert, data.last());
          data.last().v_flag |= mesh_render_data_prop_falloff_vert_bits(mr, bm_vert);
        }
        /* Interior points of the strip interpolate the falloff between the endpoints (their
         * vertices carry no flags of their own). */
        if (!mr.prop_falloff.is_empty()) {
          const uchar edge_bits = mesh_render_data_prop_falloff_edge_bits(
              mr, bm_original_edge_get(mr, edge_i));
          for (const int k : IndexRange(1, verts_per_edge - 2)) {
            data[k].v_flag |= edge_bits;
          }
        }
      },
      exec_mode::grain_size(2048));

  mr.loose_verts.foreach_index(
      [&](const int vert, const int pos) {
        loose_vert_data[pos] = {};
        if (const BMVert *eve = bm_original_vert_get(mr, vert)) {
          mesh_render_data_vert_flag(mr, eve, loose_vert_data[pos]);
          loose_vert_data[pos].v_flag |= mesh_render_data_prop_falloff_vert_bits(mr, eve);
        }
      },
      exec_mode::grain_size(2048));
}

static void extract_edit_subdiv_data_bm(const MeshRenderData &mr,
                                        const DRWSubdivCache &subdiv_cache,
                                        MutableSpan<EditLoopData> vbo_data)
{
  const BMUVOffsets uv_offsets_none = BMUVOFFSETS_NONE;
  const int corners_num = subdiv_cache.num_subdiv_loops;
  const int loose_edges_num = mr.loose_edges.size();
  const int verts_per_edge = subdiv_verts_per_coarse_edge(subdiv_cache);
  const Span<int> subdiv_loop_face_index(subdiv_cache.subdiv_loop_face_index, corners_num);
  const Span<int> subdiv_loop_vert_index = subdiv_cache.verts_orig_index->data<int>();
  const Span<int> subdiv_loop_edge_index = subdiv_cache.edges_orig_index->data<int>();

  MutableSpan corners_data = vbo_data.take_front(corners_num);
  MutableSpan loose_edge_data = vbo_data.slice(corners_num, loose_edges_num * verts_per_edge);
  MutableSpan loose_vert_data = vbo_data.take_back(mr.loose_verts.size());

  BMesh &bm = *mr.bm;
  threading::parallel_for(IndexRange(subdiv_cache.num_subdiv_quads), 2048, [&](IndexRange range) {
    for (const int subdiv_quad : range) {
      const int coarse_face = subdiv_loop_face_index[subdiv_quad * 4];
      const BMFace *bm_face = BM_face_at_index(&bm, coarse_face);

      EditLoopData face_value = {};
      mesh_render_data_face_flag(mr, bm_face, uv_offsets_none, face_value);
      /* Keep the falloff bits free (see #VFLAG_MESH_EDIT_FACE_MASK). */
      face_value.v_flag &= VFLAG_MESH_EDIT_FACE_MASK;

      for (const int subdiv_corner : IndexRange(subdiv_quad * 4, 4)) {
        EditLoopData &value = corners_data[subdiv_corner];
        value = face_value;

        const int vert_origindex = subdiv_loop_vert_index[subdiv_corner];
        if (vert_origindex != -1) {
          const BMVert *bm_vert = BM_vert_at_index(mr.bm, vert_origindex);
          mesh_render_data_vert_flag(mr, bm_vert, value);
          value.v_flag |= mesh_render_data_prop_falloff_vert_bits(mr, bm_vert);
        }

        const int edge_origindex = subdiv_loop_edge_index[subdiv_corner];
        if (edge_origindex != -1) {
          const BMEdge *bm_edge = BM_edge_at_index(mr.bm, edge_origindex);
          mesh_render_data_edge_flag(mr, bm_edge, value);
          /* Subdivided points along the edge are not at a coarse vertex: interpolate. */
          if (vert_origindex == -1) {
            value.v_flag |= mesh_render_data_prop_falloff_edge_bits(mr, bm_edge);
          }
        }
        else if (vert_origindex == -1) {
          /* Interior points of the subdivided face: average of the coarse face vertices. */
          value.v_flag |= mesh_render_data_prop_falloff_face_bits(mr, bm_face);
        }
      }
    }
  });

  mr.loose_edges.foreach_index(
      [&](const int edge_i, const int pos) {
        MutableSpan<EditLoopData> data = loose_edge_data.slice(pos * verts_per_edge,
                                                               verts_per_edge);
        const BMEdge *edge = BM_edge_at_index(&bm, edge_i);
        EditLoopData value{};
        mesh_render_data_edge_flag(mr, edge, value);
        data.fill(value);
        mesh_render_data_vert_flag(mr, edge->v1, data.first());
        mesh_render_data_vert_flag(mr, edge->v2, data.last());
        data.first().v_flag |= mesh_render_data_prop_falloff_vert_bits(mr, edge->v1);
        data.last().v_flag |= mesh_render_data_prop_falloff_vert_bits(mr, edge->v2);
        /* Interior points of the strip interpolate the falloff between the endpoints. */
        const uchar edge_bits = mesh_render_data_prop_falloff_edge_bits(mr, edge);
        for (const int k : IndexRange(1, verts_per_edge - 2)) {
          data[k].v_flag |= edge_bits;
        }
      },
      exec_mode::grain_size(2048));

  mr.loose_verts.foreach_index(
      [&](const int vert_i, const int pos) {
        loose_vert_data[pos] = {};
        const BMVert *vert = BM_vert_at_index(&bm, vert_i);
        mesh_render_data_vert_flag(mr, vert, loose_vert_data[pos]);
        loose_vert_data[pos].v_flag |= mesh_render_data_prop_falloff_vert_bits(mr, vert);
      },
      exec_mode::grain_size(2048));
}

gpu::VertBufPtr extract_edit_data_subdiv(const MeshRenderData &mr,
                                         const DRWSubdivCache &subdiv_cache)
{
  gpu::VertBufPtr vbo = gpu::VertBufPtr(GPU_vertbuf_create_with_format(get_edit_data_format()));
  const int size = subdiv_full_vbo_size(mr, subdiv_cache);
  GPU_vertbuf_data_alloc(*vbo, size);
  MutableSpan vbo_data = vbo->data<EditLoopData>();
  if (mr.extract_type == MeshExtractType::Mesh) {
    extract_edit_subdiv_data_mesh(mr, subdiv_cache, vbo_data);
  }
  else {
    extract_edit_subdiv_data_bm(mr, subdiv_cache, vbo_data);
  }
  return vbo;
}

/* -------------------------------------------------------------------- */
/** \name Proportional Editing Falloff
 *
 * Per-corner copy of the per-vertex proportional editing falloff factors (see
 * #blender::ed::transform::get_proportional_falloff_factors). Only the edit vertices points
 * batch consumes this data, at full precision. The edge and face shaders read a 5-bit quantized
 * copy packed into the edit data flags instead (see #mesh_render_data_prop_falloff_bits), which
 * avoids an extra vertex buffer for them. Values are zero while no proportional transform is
 * running.
 * \{ */

static const GPUVertFormat &get_edit_falloff_format()
{
  static const GPUVertFormat format = []() {
    GPUVertFormat format{};
    GPU_vertformat_attr_add(&format, "falloff", gpu::VertAttrType::SFLOAT_32);
    return format;
  }();
  return format;
}

static void extract_edit_falloff_bm(const MeshRenderData &mr, MutableSpan<float> vbo_data)
{
  const Span<float> falloff = mr.prop_falloff;
  MutableSpan corners_data = vbo_data.take_front(mr.corners_num);
  MutableSpan loose_edge_data = vbo_data.slice(mr.corners_num, mr.loose_edges.size() * 2);
  MutableSpan loose_vert_data = vbo_data.take_back(mr.loose_verts.size());

  const BMesh &bm = *mr.bm;
  threading::parallel_for(IndexRange(bm.totface), 2048, [&](const IndexRange range) {
    for (const int face_index : range) {
      const BMFace &face = *BM_face_at_index(&const_cast<BMesh &>(bm), face_index);
      const BMLoop *loop = BM_FACE_FIRST_LOOP(&face);
      for ([[maybe_unused]] const int i : IndexRange(face.len)) {
        corners_data[BM_elem_index_get(loop)] = falloff[BM_elem_index_get(loop->v)];
        loop = loop->next;
      }
    }
  });

  mr.loose_edges.foreach_index(
      [&](const int edge_i, const int pos) {
        const BMEdge &edge = *BM_edge_at_index(&const_cast<BMesh &>(bm), edge_i);
        loose_edge_data[pos * 2 + 0] = falloff[BM_elem_index_get(edge.v1)];
        loose_edge_data[pos * 2 + 1] = falloff[BM_elem_index_get(edge.v2)];
      },
      exec_mode::grain_size(2048));

  mr.loose_verts.foreach_index(
      [&](const int vert_i, const int pos) {
        const BMVert &vert = *BM_vert_at_index(&const_cast<BMesh &>(bm), vert_i);
        loose_vert_data[pos] = falloff[BM_elem_index_get(&vert)];
      },
      exec_mode::grain_size(2048));
}

static void extract_edit_falloff_mesh(const MeshRenderData &mr, MutableSpan<float> vbo_data)
{
  const Span<float> falloff = mr.prop_falloff;
  MutableSpan corners_data = vbo_data.take_front(mr.corners_num);
  MutableSpan loose_edge_data = vbo_data.slice(mr.corners_num, mr.loose_edges.size() * 2);
  MutableSpan loose_vert_data = vbo_data.take_back(mr.loose_verts.size());

  const OffsetIndices faces = mr.faces;
  const Span<int> corner_verts = mr.corner_verts;
  const Span<int2> edges = mr.edges;
  threading::parallel_for(faces.index_range(), 2048, [&](const IndexRange range) {
    for (const int face : range) {
      for (const int corner : faces[face]) {
        if (const BMVert *bm_vert = bm_original_vert_get(mr, corner_verts[corner])) {
          corners_data[corner] = falloff[BM_elem_index_get(bm_vert)];
        }
      }
    }
  });

  mr.loose_edges.foreach_index(
      [&](const int edge_i, const int pos) {
        const int2 edge = edges[edge_i];
        if (const BMVert *bm_vert = bm_original_vert_get(mr, edge[0])) {
          loose_edge_data[pos * 2 + 0] = falloff[BM_elem_index_get(bm_vert)];
        }
        if (const BMVert *bm_vert = bm_original_vert_get(mr, edge[1])) {
          loose_edge_data[pos * 2 + 1] = falloff[BM_elem_index_get(bm_vert)];
        }
      },
      exec_mode::grain_size(2048));

  mr.loose_verts.foreach_index(
      [&](const int vert, const int pos) {
        if (const BMVert *eve = bm_original_vert_get(mr, vert)) {
          loose_vert_data[pos] = falloff[BM_elem_index_get(eve)];
        }
      },
      exec_mode::grain_size(2048));
}

gpu::VertBufPtr extract_edit_falloff(const MeshRenderData &mr)
{
  gpu::VertBufPtr vbo = gpu::VertBufPtr(GPU_vertbuf_create_with_format(get_edit_falloff_format()));
  const int size = mr.corners_num + mr.loose_indices_num;
  GPU_vertbuf_data_alloc(*vbo, size);
  MutableSpan<float> vbo_data = vbo->data<float>();
  vbo_data.fill(0.0f);
  if (mr.bm != nullptr && !mr.prop_falloff.is_empty() && mr.prop_falloff.size() == mr.bm->totvert)
  {
    if (mr.extract_type == MeshExtractType::Mesh) {
      extract_edit_falloff_mesh(mr, vbo_data);
    }
    else {
      extract_edit_falloff_bm(mr, vbo_data);
    }
  }
  return vbo;
}

static void extract_edit_falloff_subdiv_bm(const MeshRenderData &mr,
                                           const DRWSubdivCache &subdiv_cache,
                                           MutableSpan<float> vbo_data)
{
  const Span<float> falloff = mr.prop_falloff;
  const int corners_num = subdiv_cache.num_subdiv_loops;
  const int loose_edges_num = mr.loose_edges.size();
  const int verts_per_edge = subdiv_verts_per_coarse_edge(subdiv_cache);
  const Span<int> subdiv_loop_vert_index = subdiv_cache.verts_orig_index->data<int>();

  MutableSpan corners_data = vbo_data.take_front(corners_num);
  MutableSpan loose_edge_data = vbo_data.slice(corners_num, loose_edges_num * verts_per_edge);
  MutableSpan loose_vert_data = vbo_data.take_back(mr.loose_verts.size());

  BMesh &bm = *mr.bm;
  threading::parallel_for(IndexRange(subdiv_cache.num_subdiv_quads), 2048,
                          [&](const IndexRange range) {
    for (const int subdiv_quad : range) {
      for (const int subdiv_corner : IndexRange(subdiv_quad * 4, 4)) {
        const int vert_origindex = subdiv_loop_vert_index[subdiv_corner];
        if (vert_origindex != -1) {
          const BMVert *bm_vert = BM_vert_at_index(&bm, vert_origindex);
          corners_data[subdiv_corner] = falloff[BM_elem_index_get(bm_vert)];
        }
      }
    }
  });

  mr.loose_edges.foreach_index(
      [&](const int edge_i, const int pos) {
        MutableSpan<float> data = loose_edge_data.slice(pos * verts_per_edge, verts_per_edge);
        const BMEdge &edge = *BM_edge_at_index(&bm, edge_i);
        data.first() = falloff[BM_elem_index_get(edge.v1)];
        data.last() = falloff[BM_elem_index_get(edge.v2)];
      },
      exec_mode::grain_size(2048));

  mr.loose_verts.foreach_index(
      [&](const int vert_i, const int pos) {
        const BMVert &vert = *BM_vert_at_index(&bm, vert_i);
        loose_vert_data[pos] = falloff[BM_elem_index_get(&vert)];
      },
      exec_mode::grain_size(2048));
}

static void extract_edit_falloff_subdiv_mesh(const MeshRenderData &mr,
                                             const DRWSubdivCache &subdiv_cache,
                                             MutableSpan<float> vbo_data)
{
  const Span<float> falloff = mr.prop_falloff;
  const int corners_num = subdiv_cache.num_subdiv_loops;
  const int loose_edges_num = mr.loose_edges.size();
  const int verts_per_edge = subdiv_verts_per_coarse_edge(subdiv_cache);
  const Span<int> subdiv_loop_vert_index = subdiv_cache.verts_orig_index->data<int>();

  MutableSpan corners_data = vbo_data.take_front(corners_num);
  MutableSpan loose_edge_data = vbo_data.slice(corners_num, loose_edges_num * verts_per_edge);
  MutableSpan loose_vert_data = vbo_data.take_back(mr.loose_verts.size());

  threading::parallel_for(IndexRange(subdiv_cache.num_subdiv_quads), 2048,
                          [&](const IndexRange range) {
    for (const int subdiv_quad : range) {
      for (const int subdiv_corner : IndexRange(subdiv_quad * 4, 4)) {
        const int vert_origindex = subdiv_loop_vert_index[subdiv_corner];
        if (vert_origindex != -1) {
          if (const BMVert *bm_vert = bm_original_vert_get(mr, vert_origindex)) {
            corners_data[subdiv_corner] = falloff[BM_elem_index_get(bm_vert)];
          }
        }
      }
    }
  });

  const Span<int2> edges = mr.edges;
  mr.loose_edges.foreach_index(
      [&](const int edge_i, const int pos) {
        MutableSpan<float> data = loose_edge_data.slice(pos * verts_per_edge, verts_per_edge);
        const int2 edge = edges[edge_i];
        if (const BMVert *bm_vert = bm_original_vert_get(mr, edge[0])) {
          data.first() = falloff[BM_elem_index_get(bm_vert)];
        }
        if (const BMVert *bm_vert = bm_original_vert_get(mr, edge[1])) {
          data.last() = falloff[BM_elem_index_get(bm_vert)];
        }
      },
      exec_mode::grain_size(2048));

  mr.loose_verts.foreach_index(
      [&](const int vert, const int pos) {
        if (const BMVert *eve = bm_original_vert_get(mr, vert)) {
          loose_vert_data[pos] = falloff[BM_elem_index_get(eve)];
        }
      },
      exec_mode::grain_size(2048));
}

gpu::VertBufPtr extract_edit_falloff_subdiv(const MeshRenderData &mr,
                                            const DRWSubdivCache &subdiv_cache)
{
  gpu::VertBufPtr vbo = gpu::VertBufPtr(GPU_vertbuf_create_with_format(get_edit_falloff_format()));
  const int size = subdiv_full_vbo_size(mr, subdiv_cache);
  GPU_vertbuf_data_alloc(*vbo, size);
  MutableSpan<float> vbo_data = vbo->data<float>();
  vbo_data.fill(0.0f);
  if (mr.bm != nullptr && !mr.prop_falloff.is_empty() && mr.prop_falloff.size() == mr.bm->totvert)
  {
    if (mr.extract_type == MeshExtractType::Mesh) {
      extract_edit_falloff_subdiv_mesh(mr, subdiv_cache, vbo_data);
    }
    else {
      extract_edit_falloff_subdiv_bm(mr, subdiv_cache, vbo_data);
    }
  }
  return vbo;
}

/** \} */

static const GPUVertFormat &get_edit_face_set_format()
{
  static const GPUVertFormat format = []() {
    GPUVertFormat format{};
    GPU_vertformat_attr_add(&format, "face_set_color_in", gpu::VertAttrType::UNORM_8_8_8_8);
    return format;
  }();
  return format;
}

static uchar4 face_set_color_get(const int face_set_id,
                                 const int default_id,
                                 const int seed,
                                 const Map<int, uchar4> &custom_colors)
{
  if (face_set_id == default_id) {
    return uchar4(0);
  }
  uchar4 color(0);
  BKE_paint_face_set_overlay_color_get(face_set_id, seed, color, custom_colors);
  /* The shader uses a zero alpha as the "unassigned Face Set" sentinel, so an assigned Face Set
   * must always be fully opaque regardless of what the color source stored in that channel. */
  color.w = 255;
  return color;
}

gpu::VertBufPtr extract_edit_face_set(const MeshRenderData &mr)
{
  gpu::VertBufPtr vbo = gpu::VertBufPtr(GPU_vertbuf_create_with_format(get_edit_face_set_format()));
  const int size = mr.corners_num + mr.loose_indices_num;
  GPU_vertbuf_data_alloc(*vbo, size);
  MutableSpan<uchar4> data = vbo->data<uchar4>();
  const uchar4 default_color(0);
  const int default_id = mr.mesh->face_sets_color_default;
  const int seed = mr.mesh->face_sets_color_seed;
  const Map<int, uchar4> custom_colors = BKE_paint_face_set_custom_colors_map(mr.mesh);

  if (mr.extract_type == MeshExtractType::Mesh) {
    const bke::AttributeAccessor attributes = mr.mesh->attributes();
    const VArraySpan<int> face_sets = *attributes.lookup<int>(".sculpt_face_set",
                                                              bke::AttrDomain::Face);
    if (face_sets.is_empty()) {
      data.fill(default_color);
    }
    else {
      const OffsetIndices faces = mr.faces;
      threading::parallel_for(faces.index_range(), 2048, [&](const IndexRange range) {
        for (const int face : range) {
          const uchar4 color = face_set_color_get(
              face_sets[face], default_id, seed, custom_colors);
          data.slice(faces[face]).fill(color);
        }
      });
      data.slice(mr.corners_num, mr.loose_indices_num).fill(default_color);
    }
  }
  else {
    const BMesh &bm = *mr.bm;
    const int offset = CustomData_get_offset_named(&bm.pdata, CD_PROP_INT32, ".sculpt_face_set");
    if (offset == -1) {
      data.fill(default_color);
    }
    else {
      threading::parallel_for(IndexRange(bm.totface), 2048, [&](const IndexRange range) {
        for (const int face_index : range) {
          const BMFace &face = *BM_face_at_index(&const_cast<BMesh &>(bm), face_index);
          const int face_set_id = BM_ELEM_CD_GET_INT(&face, offset);
          const uchar4 color = face_set_color_get(face_set_id, default_id, seed, custom_colors);
          const BMLoop *loop = BM_FACE_FIRST_LOOP(&face);
          for ([[maybe_unused]] const int i : IndexRange(face.len)) {
            data[BM_elem_index_get(loop)] = color;
            loop = loop->next;
          }
        }
      });
      data.slice(mr.corners_num, mr.loose_indices_num).fill(default_color);
    }
  }
  return vbo;
}

gpu::VertBufPtr extract_edit_face_set_subdiv(const MeshRenderData &mr,
                                             const DRWSubdivCache &subdiv_cache)
{
  gpu::VertBufPtr vbo = gpu::VertBufPtr(GPU_vertbuf_create_with_format(get_edit_face_set_format()));
  const int size = subdiv_full_vbo_size(mr, subdiv_cache);
  GPU_vertbuf_data_alloc(*vbo, size);
  MutableSpan<uchar4> data = vbo->data<uchar4>();
  const uchar4 default_color(0);
  const int default_id = mr.mesh->face_sets_color_default;
  const int seed = mr.mesh->face_sets_color_seed;
  const Map<int, uchar4> custom_colors = BKE_paint_face_set_custom_colors_map(mr.mesh);
  const Span<int> loop_faces(subdiv_cache.subdiv_loop_face_index, subdiv_cache.num_subdiv_loops);
  const bke::AttributeAccessor attributes = mr.mesh->attributes();
  const VArraySpan<int> face_sets = *attributes.lookup<int>(".sculpt_face_set",
                                                            bke::AttrDomain::Face);
  if (face_sets.is_empty()) {
    data.fill(default_color);
  }
  else {
    threading::parallel_for(IndexRange(subdiv_cache.num_subdiv_loops), 4096,
                             [&](const IndexRange range) {
      for (const int i : range) {
        const int face_set_id = face_sets[loop_faces[i]];
        data[i] = face_set_color_get(face_set_id, default_id, seed, custom_colors);
      }
    });
    data.slice(subdiv_cache.num_subdiv_loops, size - subdiv_cache.num_subdiv_loops)
        .fill(default_color);
  }
  return vbo;
}

}  // namespace blender::draw
