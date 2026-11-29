/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bke
 *
 * Assembly of every derived Curve Patch structure from a control curve and its parameters: the
 * arc-length spline, the stamp layout, and either the whole-curve ribbon LUT or the set of local
 * tangent windows that replaces it.
 *
 * The order of the calls below is load-bearing and is preserved verbatim from the editor-side
 * re-stamp this was lifted out of -- see the notes on `stamp_search_reach`.
 */

#include <algorithm>
#include <cfloat>
#include <cmath>

#include "BLI_math_base.h"
#include "BLI_math_vector.hh"
#include "BLI_utildefines.h"
/* `BKE_curves.hh` only forward-declares the virtual array types, and the tessellation below reads
 * the `radius` and `paintcurve_surface_normal` attributes through a #VArraySpan. */
#include "BLI_virtual_array.hh"

#include "BKE_attribute.hh"
#include "BKE_curve_patch.hh"

/* TEMPORARY diagnostic for the seam at a surface fold. Forces the wrap to a SINGLE window while
 * leaving the shrinkwrap, the smoothed normal field and the smoothed-binormal ribbon fully active,
 * so the window join is the only variable removed. Seam gone -> the join produces it; seam still
 * there -> it comes from the shrinkwrap or the ribbon, and the join is innocent. Set back to 0
 * once measured; grep `FORCE_SINGLE_FRAME` to remove every touch point. */
#define CURVE_PATCH_FORCE_SINGLE_FRAME 0

namespace blender::bke {

void CurvePatchGeometry::clear()
{
  this->spline.clear();
  this->ribbon.clear();
  this->frames.clear();
  this->surface.clear();
  this->stamps.clear();
  this->ribbon_radius = 0.0f;
  this->stamp_search_reach = 0.0f;
  this->ribbon_end_margin = 0.0f;
}

/* Width of the normal-field smoothing. It arbitrates "`u` stays continuous" against "the strip
 * hugs the edge": wider means a smoother texture on an oblique crossing and a looser fit. A
 * fraction of the radius rather than a world-space constant, so the behavior does not depend on
 * scene scale. */
static float curve_patch_smooth_length(const CurvePatchParams &params)
{
  return params.radius * (params.final_quality ? 0.5f : 0.8f);
}

/* The per-stamp randomization amplitudes of \a params, in the form both stamp layouts take. */
static CurvePatchStampRandom stamp_random_from_params(const CurvePatchParams &params)
{
  CurvePatchStampRandom random;
  random.size = params.stamp_size_random;
  random.strength = params.stamp_strength_random;
  random.spacing = params.stamp_spacing_random;
  random.flip_u = params.stamp_flip_x_random;
  random.flip_v = params.stamp_flip_y_random;
  random.jitter_axis = params.jitter_axis;
  return random;
}

/* Lay the stamps out and resolve the three bounds every consumer of them shares. Ribbon mode
 * leaves the list empty and all three bounds at zero, which is what makes it bit-for-bit what it
 * was before Stamps mode existed.
 *
 * The POINTS layout sizes every bound from the LARGEST per-point stamp, not from `params.radius`:
 * a point carrying a radius override above 1.0 grows a stamp whose reach the brush radius cannot
 * cover, and anything bounding reach too tightly silently clips it. */
static void curve_patch_build_stamps(const CurvePatchParams &params,
                                     const Span<float> stamp_texture_weights_cdf,
                                     const CurvePatchStampPointOverrides &point_overrides,
                                     CurvePatchGeometry &r_geometry)
{
  CurvePatchSpline &spline = r_geometry.spline;

  /* The radius every bound below must cover. FILL keeps the frozen brush radius; POINTS takes the
   * largest per-point stamp (an empty override span means every point stamps at the brush
   * radius). */
  float max_r = params.radius;
  if (params.stamp_layout == CurvePatchStampLayout::Points) {
    max_r = 0.0f;
    for (const float r : point_overrides.radius) {
      max_r = std::max(max_r, r);
    }
    max_r = std::max(max_r, params.radius);

    curve_patch_stamps_build_points(spline,
                                   point_overrides,
                                   params.jitter_amount,
                                   stamp_random_from_params(params),
                                   params.base_angle,
                                   params.stamp_use_random_angle,
                                   params.random_angle,
                                   params.stamp_seed,
                                   int(stamp_texture_weights_cdf.size()),
                                   stamp_texture_weights_cdf,
                                   r_geometry.stamps);
    /* Nothing anchored: the caller had no control-point mapping, so POINTS cannot place a single
     * stamp. Leaving the bounds at zero keeps the ribbon unextended and the cull tube tight. */
    if (spline.control_point_lengths.is_empty()) {
      return;
    }
  }
  else {
    curve_patch_stamps_build(spline,
                             params.radius,
                             params.spacing_frac,
                             params.jitter_amount,
                             stamp_random_from_params(params),
                             params.base_angle,
                             params.random_angle,
                             params.stamp_seed,
                             stamp_texture_weights_cdf,
                             r_geometry.stamps);
  }

  /* PLANAR tests candidate vertices against a rigid WORLD-space frame, but this reach is still an
   * ARC-LENGTH window. On a bend the chord is shorter than the arc, so a vertex inside a stamp's
   * world square can have an `s` outside this window and get silently clipped. The arc/chord ratio
   * for a circular bend of turn angle theta across the stamp's reach is `(theta/2) /
   * sin(theta/2)`; this bound is sized for turns up to a 180-degree hairpin, where the ratio
   * reaches `PI / 2 ~= 1.571`, and 1.6 rounds that up. A curve that spirals tighter than a
   * half-turn within roughly one stamp's reach exceeds what this bound was designed for and is out
   * of scope here. The bound only has to be conservative within that scope: the per-stamp test in
   * the relief's candidate loop is exact, so an over-wide window just costs a few extra
   * candidates, while a too-narrow one silently clips stamps. */
  constexpr float PLANAR_BEND_SLACK = 1.6f;
  /* Resolve the one bound every consumer below shares. On top of the bend slack above, PLANAR also
   * adds `jitter_amount`: a stamp pushed sideways off the curve keeps a rigid frame, so its square
   * spans more arc length than its own corner reach accounts for. CURVE takes neither term and
   * keeps the historical value, so that projection is unaffected. */
  r_geometry.stamp_search_reach = curve_patch_stamp_reach(max_r);
  if (params.stamp_projection == CurvePatchStampProjection::Planar) {
    r_geometry.stamp_search_reach = r_geometry.stamp_search_reach * PLANAR_BEND_SLACK +
                                    params.jitter_amount;
  }

  /* A closed curve has no ends to extend (see `ribbon_end_margin` below), so the stamp at the join
   * would lose the half that reaches into `v < 0` -- which on a loop is not outside the curve but
   * the stretch just before the join. Wrap those stamps around instead, so both halves are present
   * and meet exactly at the seam. The bound must be the same one the per-vertex search window
   * uses, hence the shared `stamp_search_reach`. */
  if (spline.cyclic) {
    curve_patch_stamps_add_cyclic_wrap(
        r_geometry.stamps, spline.total_length(), r_geometry.stamp_search_reach);
  }

  /* Stamps pushed sideways by jitter would fall outside the ribbon and be clipped by the LUT's
   * edge, so the strip has to cover the widest possible excursion. Only jitter needs this: the
   * size randomization shrinks stamps and never grows them. The widened value flows into
   * `ribbon_source_hash()` as the `brush_radius` argument, so the cached LUT invalidates correctly
   * with no extra hashing.
   *
   * The SAME bound the end margin below uses, and for the same reason: a stamp jittered out to
   * `jitter_amount` still spans its own corner reach beyond that center. Widening by
   * `jitter_amount` alone left the outermost `radius * (sqrt(2) - 1)` of every edge stamp without
   * UV, which the sampler then clipped along the strip's straight edge -- the exact defect
   * #curve_patch_stamp_reach's doc-string warns about, in the one direction that had been left out
   * of it. This is a lateral half-width, not an increment: `ribbon_radius` was set to
   * `params.radius` by the caller. */
  r_geometry.ribbon_radius = curve_patch_stamp_reach(max_r) + params.jitter_amount;

  /* The layout puts the first stamp's center exactly at `s == 0` and the last one at the last
   * whole step before `total_length`, so an end stamp reaches past the curve's end by its own
   * half-extent -- and the strip, which used to stop dead at that end, gave the overhanging half
   * no UV at all and clipped it along a hard straight edge. Extend the strip by the farthest such
   * reach instead of insetting the stamps, which would leave the ends of the curve visibly bare.
   *
   * #curve_patch_stamp_reach is a stamp's corner reach; `jitter_amount` covers a center jittered
   * further along the curve. Deliberately NOT `stamp_search_reach`: that bound also carries
   * `PLANAR_BEND_SLACK`, which exists to cover a stamp's arc/chord gap on a BEND -- but an end
   * stamp's overhang is not tested against a bend, it is rendered by the ribbon's own straight
   * extrapolation along the end tangent (see #curve_patch_stamps_build's PLANAR frame
   * extrapolation). Slack bought there would only inflate the strip, the PBVH cull tube, and the
   * whole-curve search sphere for no correctness gain, and it would force a full LUT rebuild on
   * every CURVE<->PLANAR toggle since `end_margin` feeds the ribbon's source hash. */
  r_geometry.ribbon_end_margin = curve_patch_stamp_reach(max_r) + params.jitter_amount;
}

/* -------------------------------------------------------------------- */
/** \name Per-Point Radius Interpolation Profiles
 * \{ */

/**
 * Tangents of the monotone cubic through the control radii, in per-segment parameter space
 * (every Bezier segment runs `t` from 0 to 1, so a segment's secant is simply `r1 - r0`).
 *
 * Fritsch-Carlson: start from the Catmull-Rom average of the incoming and outgoing secants,
 * zero it where they disagree in sign (a local extremum must not be overshot), then limit each
 * segment's pair so the cubic cannot leave the range spanned by that segment's two endpoint
 * radii. That limiter is what makes SPLINE safe for the ribbon: an overshooting width would
 * widen the strip past both of its anchor points and disturb the self-intersection validation
 * radius, which is sized from the control radii.
 */
static void curve_patch_radius_cubic_tangents(const Span<float> radii,
                                              const bool cyclic,
                                              MutableSpan<float> r_tangents)
{
  const int n = int(radii.size());
  BLI_assert(r_tangents.size() == n);
  const int seg_num = cyclic ? n : n - 1;
  if (n < 2 || seg_num < 1) {
    r_tangents.fill(0.0f);
    return;
  }
  /* Secant of every segment, including the wrap segment of a cyclic curve. */
  Array<float> deltas(seg_num);
  for (const int s : IndexRange(seg_num)) {
    deltas[s] = radii[(s + 1) % n] - radii[s];
  }
  const auto delta_in = [&](const int i) { return deltas[(i - 1 + seg_num) % seg_num]; };
  const auto delta_out = [&](const int i) { return deltas[i % seg_num]; };
  for (const int i : IndexRange(n)) {
    const bool has_in = cyclic || i > 0;
    const bool has_out = cyclic || i < n - 1;
    if (has_in && has_out) {
      const float d_in = delta_in(i);
      const float d_out = delta_out(i);
      r_tangents[i] = (d_in * d_out <= 0.0f) ? 0.0f : 0.5f * (d_in + d_out);
    }
    else {
      /* An open curve's two ends keep the one secant they have. */
      r_tangents[i] = has_out ? delta_out(i) : delta_in(i);
    }
  }
  /* The limiter, one pass over the segments. A shared control point can be limited by both of its
   * segments; each limit only ever shrinks the tangent, so visiting the segments in order cannot
   * un-monotonize anything the earlier pass fixed. */
  for (const int s : IndexRange(seg_num)) {
    const float d = deltas[s];
    const int i0 = s;
    const int i1 = (s + 1) % n;
    if (d == 0.0f) {
      r_tangents[i0] = 0.0f;
      r_tangents[i1] = 0.0f;
      continue;
    }
    const float alpha = r_tangents[i0] / d;
    const float beta = r_tangents[i1] / d;
    const float sq = alpha * alpha + beta * beta;
    if (sq > 9.0f) {
      const float tau = 3.0f / std::sqrt(sq);
      r_tangents[i0] = tau * alpha * d;
      r_tangents[i1] = tau * beta * d;
    }
  }
}

/** One profile evaluation at segment parameter `t` (0 at the segment's first control point, 1
 * past its last sample -- the endpoint itself belongs to the next segment's first sample, so `t`
 * never quite reaches 1 here). `m0`/`m1` are #curve_patch_radius_cubic_tangents' tangents and are
 * read only by SPLINE. */
static float curve_patch_radius_profile_value(const CurvePatchRadiusInterp mode,
                                              const float r0,
                                              const float m0,
                                              const float r1,
                                              const float m1,
                                              const float t)
{
  switch (mode) {
    case CurvePatchRadiusInterp::Linear:
      return math::interpolate(r0, r1, t);
    case CurvePatchRadiusInterp::Smooth:
      return math::interpolate(r0, r1, t * t * (3.0f - 2.0f * t));
    case CurvePatchRadiusInterp::Ease:
      return math::interpolate(r0, r1, 0.5f - 0.5f * std::cos(float(M_PI) * t));
    case CurvePatchRadiusInterp::Spline: {
      /* Cubic Hermite basis over the (already limited) tangents. */
      const float t2 = t * t;
      const float t3 = t2 * t;
      return (2.0f * t3 - 3.0f * t2 + 1.0f) * r0 + (t3 - 2.0f * t2 + t) * m0 +
             (-2.0f * t3 + 3.0f * t2) * r1 + (t3 - t2) * m1;
    }
  }
  BLI_assert_unreachable();
  return math::interpolate(r0, r1, t);
}

void curve_patch_radii_interpolate_to_evaluated(const CurvesGeometry &control_curve,
                                                const CurvePatchRadiusInterp mode,
                                                MutableSpan<float> r_evaluated_radii)
{
  BLI_assert(r_evaluated_radii.size() == control_curve.evaluated_points_num());
  /* The non-linear path below writes curve 0's samples only; a multi-spline curve would leave the
   * rest of the output untouched. An empty curve is handled by the generic fallback below, so the
   * contract is "at most one spline", which every current caller satisfies. */
  BLI_assert(control_curve.curves_num() <= 1);

  const auto interpolate_generic = [&]() {
    control_curve.ensure_can_interpolate_to_evaluated();
    control_curve.interpolate_to_evaluated(VArraySpan(control_curve.radius()), r_evaluated_radii);
  };
  if (mode == CurvePatchRadiusInterp::Linear || control_curve.curves_num() == 0 ||
      control_curve.points_num() < 2 || control_curve.curve_types()[0] != CURVE_TYPE_BEZIER)
  {
    /* LINEAR keeps the generic path bit-for-bit; the other curve types (a Python-authored
     * poly/catmull-rom/nurbs control curve) have either nothing between control points to shape
     * (poly: evaluated == control) or a basis of their own, and keep their current behavior. */
    interpolate_generic();
    return;
  }

  /* The paint-curve multiplier convention (1.0 = full brush size), the same default the per-point
   * stamp overrides read further down. The generic reader keeps its own 0.01 default for a missing
   * attribute, so the Linear path stays bit-for-bit what it was. */
  const VArray<float> radii = *control_curve.attributes().lookup_or_default<float>(
      "radius", AttrDomain::Point, 1.0f);
  const int point_num = control_curve.points_num();
  Array<float> values(point_num);
  radii.materialize(values.as_mutable_span());
  const bool cyclic = control_curve.cyclic()[0];

  /* Populates the evaluated-offsets cache `bezier_evaluated_offsets_for_curve` reads. */
  control_curve.evaluated_points_by_curve();
  const Span<int> offsets = control_curve.bezier_evaluated_offsets_for_curve(0);
  if (offsets.size() != point_num + 1) {
    /* Unexpected layout (a future evaluator change): the generic path is always correct, just
     * unshaped. */
    interpolate_generic();
    return;
  }

  const bool use_cubic = mode == CurvePatchRadiusInterp::Spline;
  Array<float> tangents;
  if (use_cubic) {
    tangents.reinitialize(point_num);
    curve_patch_radius_cubic_tangents(values.as_span(), cyclic, tangents.as_mutable_span());
  }

  /* Every segment owns `offsets[s + 1] - offsets[s]` evaluated samples at uniform parameter steps
   * `t = j / n` -- the same parameterization `curves::bezier::calculate_evaluated_positions`
   * evaluates the POSITIONS at, so the attribute and position transitions stay in step. A "vector"
   * segment carries a single sample (its `t` is 0) and the non-cyclic curve's final single sample
   * IS the last control point. On a cyclic curve the last segment wraps around to point 0. */
  const int seg_num = cyclic ? point_num : point_num - 1;
  for (const int s : IndexRange(seg_num)) {
    const IndexRange dst_range(offsets[s], offsets[s + 1] - offsets[s]);
    const float v0 = values[s];
    const float v1 = values[(s + 1) % point_num];
    const float m0 = use_cubic ? tangents[s] : 0.0f;
    const float m1 = use_cubic ? tangents[(s + 1) % point_num] : 0.0f;
    const int n = int(dst_range.size());
    for (const int j : IndexRange(n)) {
      const float t = n > 1 ? float(j) / float(n) : 0.0f;
      r_evaluated_radii[dst_range[j]] = curve_patch_radius_profile_value(mode, v0, m0, v1, m1, t);
    }
  }
  if (!cyclic) {
    r_evaluated_radii[offsets[point_num - 1]] = values[point_num - 1];
  }
}

/** \} */

void curve_patch_build_from_control_curve(const CurvesGeometry &control_curve,
                                          const CurvePatchParams &params,
                                          const Span<float> stamp_texture_weights_cdf,
                                          const CurvePatchBuildMode mode,
                                          CurvePatchGeometry &r_geometry)
{
  control_curve.ensure_can_interpolate_to_evaluated();
  Array<float> evaluated_radii(control_curve.evaluated_points_num());
  /* The generic Bezier attribute interpolation is linear; the selected profile replaces it for the
   * radius attribute. Everything downstream (the spline's radii, the ribbon's half-widths,
   * `radius_at()`, the falloff) reads the result, so no other stage needs to know the profile
   * exists. */
  curve_patch_radii_interpolate_to_evaluated(
      control_curve, params.radius_interp, evaluated_radii.as_mutable_span());
  /* Opacity is not tessellated: the local field is built from the control points after the spline
   * exists (see the `opacity_field_build` call at the end of this function). */
  const VArray<float> control_opacities = *control_curve.attributes().lookup_or_default<float>(
      CURVE_PATCH_ATTR_OPACITY, AttrDomain::Point, 1.0f);
  const VArray<float> control_falloffs = *control_curve.attributes().lookup_or_default<float>(
      CURVE_PATCH_ATTR_OPACITY_FALLOFF, AttrDomain::Point, 1.0f);
  /* A control curve is always a single spline, so curve 0 carries the whole patch's cyclic state.
   */
  const bool cyclic = control_curve.curves_num() > 0 && control_curve.cyclic()[0];

  /* The polyline is pulled onto the pristine surface BEFORE the spline is built: arc lengths and
   * tangents are computed inside the build, so shifting the points afterwards would leave them
   * describing the previous curve, the one still hovering above the mesh. */
  Array<float3> evaluated_positions(control_curve.evaluated_positions());

  /* Left empty for #CurvePatchBuildMode::PlanarSingleWindow. An empty span is what pins
   * #curve_patch_geometry_build to the single-window ribbon: #curve_patch_frames_partition needs
   * per-point normals and declines without them. On a flat canvas that is the wanted outcome --
   * there is no surface to wrap onto, and windowed frames would only introduce seams. */
  Array<float3> evaluated_normals;

  if (mode == CurvePatchBuildMode::SurfaceWindowed) {
    /* Seeded from the control curve's OWN per-point normal (set by the editor at each point's
     * placement -- works identically on Mesh and Grids/CCG, unlike the shrinkwrap below which only
     * exists for Mesh). This is what lets windowed frames build on Multires: without it,
     * `evaluated_normals` used to stay entirely empty off Mesh, `CurvePatchSpline::normals_3d`
     * followed suit, and #curve_patch_frames_partition refused to run -- silently collapsing every
     * Multires patch onto the single-window path with its one frozen `plane_normal`, which clips
     * anything more than ~72 degrees off the direction the patch happened to be drawn from. */
    const AttributeAccessor control_attrs = control_curve.attributes();
    const VArray<float3> control_normals = *control_attrs.lookup_or_default<float3>(
        CURVE_PATCH_ATTR_SURFACE_NORMAL, AttrDomain::Point, float3(0.0f, 0.0f, 1.0f));
    evaluated_normals = Array<float3>(evaluated_positions.size(), float3(0.0f));
    control_curve.interpolate_to_evaluated(VArraySpan(control_normals),
                                           evaluated_normals.as_mutable_span());
    for (float3 &normal : evaluated_normals) {
      /* Interpolation between two unit vectors is not itself unit length; renormalize, falling
       * back to the frozen plane like the shrinkwrap path already does for a degenerate result. */
      const float len = math::length(normal);
      normal = len > 1e-6f ? normal / len : params.plane_normal;
    }

    /* Mesh only: refines both position and normal against the actual surface via the BVH snapshot.
     * Grids/CCG has no snapshot (see #curve_patch_session_publish), so the curve keeps the
     * positions and normals it already has from the control points above. */
    if (r_geometry.surface.ready) {
      /* The shrinkwrap overwrites the normals, so the orientation filter (multi-object sessions)
       * reads the control curve's own normals from a copy. */
      const Array<float3> reference_normals(evaluated_normals);
      curve_patch_surface_shrinkwrap(r_geometry.surface,
                                     params.radius,
                                     evaluated_positions.as_mutable_span(),
                                     evaluated_normals.as_mutable_span(),
                                     reference_normals);
      curve_patch_surface_fill_invalid_normals(evaluated_normals.as_mutable_span(),
                                               params.plane_normal);
    }
  }

  /* The POINTS layout's inputs, resolved from the control curve itself: which evaluated sample
   * each control point owns (bezier tessellation offsets, identity for a poly curve), and the
   * per-point stamp overrides. Radii convert from the paint-curve multiplier convention (1.0 =
   * full brush size) to a world half extent here, where the frozen radius lives. */
  Vector<int> control_point_eval_offsets;
  const int control_point_num = control_curve.points_num();
  if (control_point_num > 0 && control_curve.curves_num() > 0) {
    /* Populates the evaluated-offsets cache `bezier_evaluated_offsets_for_curve` reads. */
    control_curve.evaluated_points_by_curve();
    if (control_curve.curve_types()[0] == CURVE_TYPE_BEZIER) {
      /* Offset-indices semantics: one entry per control point PLUS a final total, so the first
       * `control_point_num` entries map each control point to its first evaluated sample. */
      const Span<int> bezier_offsets = control_curve.bezier_evaluated_offsets_for_curve(0);
      if (bezier_offsets.size() == control_point_num + 1) {
        control_point_eval_offsets.extend(bezier_offsets.take_front(control_point_num));
      }
    }
    else if (control_curve.curve_types()[0] == CURVE_TYPE_POLY) {
      /* Evaluated == control points, one to one. */
      for (const int i : IndexRange(control_point_num)) {
        control_point_eval_offsets.append(i);
      }
    }
    else if (control_curve.curve_types()[0] == CURVE_TYPE_CATMULL_ROM) {
      /* Catmull-Rom tessellates a fixed `resolution` samples per segment, so control point `i`
       * owns evaluated sample `i * resolution`. Bounds-checked because the last segment's sample
       * count can differ; when it does not fit, the nearest-sample fallback below takes over. */
      const int resolution = control_curve.resolution()[0];
      if (resolution > 0 && (control_point_num - 1) * resolution < evaluated_positions.size()) {
        for (const int i : IndexRange(control_point_num)) {
          control_point_eval_offsets.append(i * resolution);
        }
      }
    }

    if (control_point_eval_offsets.size() != control_point_num) {
      /* NURBS & co. (and any Catmull-Rom the resolution mapping above could not place): no direct
       * control-point index. Fall back to the nearest evaluated sample -- the tessellation keeps the
       * control points as evaluated samples for every built-in type, so the scan finds each
       * exactly. A paint curve's control curve is always Bezier, so this path stays rare. */
      control_point_eval_offsets.clear();
      const Span<float3> evaluated = evaluated_positions.as_span();
      const Span<float3> control_positions = control_curve.positions();
      for (const int i : IndexRange(control_point_num)) {
        int best = 0;
        float best_dist_sq = FLT_MAX;
        for (const int j : evaluated.index_range()) {
          const float dist_sq = math::distance_squared(control_positions[i], evaluated[j]);
          if (dist_sq < best_dist_sq) {
            best_dist_sq = dist_sq;
            best = j;
          }
        }
        control_point_eval_offsets.append(best);
      }
    }
  }
  CurvePatchStampPointOverrides point_overrides;
  Array<float> point_radii(control_point_num);
  Array<float> point_strengths(control_point_num);
  Array<float> point_angles(control_point_num);
  Array<int> point_textures(control_point_num);
  Array<int> point_seeds(control_point_num);
  bool has_seed = false;
  {
    const AttributeAccessor control_attrs = control_curve.attributes();
    /* `radius` defaulting to 1.0, not `CurvesGeometry::radius()`'s 0.01: a paint-curve point with
     * no radius attribute means "the brush radius", not a microscopic stamp. */
    const VArray<float> control_radii = *control_attrs.lookup_or_default<float>(
        "radius", AttrDomain::Point, 1.0f);
    const VArray<float> strengths = *control_attrs.lookup_or_default<float>(
        CURVE_PATCH_ATTR_STAMP_STRENGTH, AttrDomain::Point, 1.0f);
    const VArray<float> angles = *control_attrs.lookup_or_default<float>(
        CURVE_PATCH_ATTR_STAMP_ANGLE, AttrDomain::Point, 0.0f);
    const VArray<int> textures = *control_attrs.lookup_or_default<int>(
        CURVE_PATCH_ATTR_STAMP_TEXTURE, AttrDomain::Point, -1);
    has_seed = control_attrs.contains(CURVE_PATCH_ATTR_STAMP_SEED);
    const VArray<int> seeds = *control_attrs.lookup_or_default<int>(
        CURVE_PATCH_ATTR_STAMP_SEED, AttrDomain::Point, 0);
    for (const int i : IndexRange(control_point_num)) {
      point_radii[i] = max_ff(control_radii[i], 0.0f) * params.radius;
      /* Strength is clamped in [0, 1] only by the editor's setter; a Python-written negative would
       * otherwise give a negative relief strength. */
      point_strengths[i] = std::max(strengths[i], 0.0f);
      point_angles[i] = angles[i];
      point_textures[i] = textures[i];
      if (has_seed) {
        point_seeds[i] = seeds[i];
      }
    }
  }
  point_overrides.radius = point_radii.as_span();
  point_overrides.strength = point_strengths.as_span();
  point_overrides.angle = point_angles.as_span();
  point_overrides.texture = point_textures.as_span();
  if (has_seed) {
    point_overrides.seed = point_seeds.as_span();
  }

  /* A translucent point makes the narrow opacity gradient the dominant visual, and the ordinary
   * coarse interactive table shows its texels. Boost only that case; every other patch keeps the
   * cheaper table. */
  bool opacity_boost = false;
  for (const int i : IndexRange(control_point_num)) {
    if (control_opacities[i] < 0.999f) {
      opacity_boost = true;
      break;
    }
  }

  curve_patch_geometry_build_with_points(evaluated_positions.as_span(),
                                         evaluated_radii.as_span(),
                                         evaluated_normals.as_span(),
                                         cyclic,
                                         params,
                                         stamp_texture_weights_cdf,
                                         control_point_eval_offsets.as_span(),
                                         point_overrides,
                                         opacity_boost,
                                         r_geometry);

  /* Opacity is evaluated as local, width-relative brushes around the control points, not as an
   * interpolation over the distance to their neighbors. The user-facing falloff multiplier is a
   * POINT attribute (default 1.0 = one full ribbon width); multiplying it by the ribbon's width
   * gives the physical arc-length reach of each point's own opacity. */
  if (control_point_num >= 1 && !control_point_eval_offsets.is_empty() &&
      r_geometry.spline.control_point_lengths.size() == control_point_num)
  {
    r_geometry.spline.opacity_field_build(
        VArraySpan(control_opacities), VArraySpan(control_falloffs), params.radius * 2.0f);
  }
}

/* Anchors each control point's arc length onto the built polyline: control point `i` sits at the
 * evaluated sample `offsets[i]`, whose arc length `lengths_3d` already carries. Called after the
 * spline was built, so the lengths are final (post-shrinkwrap: the tessellated polyline was
 * projected BEFORE the build, so these are surface distances, not hovering ones). */
static void spline_control_point_lengths_fill(CurvePatchSpline &spline,
                                              const Span<int> control_point_eval_offsets)
{
  spline.control_point_lengths.clear();
  if (control_point_eval_offsets.is_empty() || spline.is_empty()) {
    return;
  }
  spline.control_point_lengths.reserve(control_point_eval_offsets.size());
  /* On a closed curve the appended join sample means `lengths_3d` has one more entry than the
   * evaluated polyline; the offsets only ever name the real evaluated samples. */
  const int max_index = int(spline.lengths_3d.size()) - 1;
  for (const int offset : control_point_eval_offsets) {
    spline.control_point_lengths.append(
        spline.lengths_3d[std::clamp(offset, 0, max_index)]);
  }
}

void curve_patch_geometry_build(const Span<float3> evaluated_positions,
                                const Span<float> evaluated_radii,
                                const Span<float3> evaluated_normals,
                                const bool cyclic,
                                const CurvePatchParams &params,
                                const Span<float> stamp_texture_weights_cdf,
                                CurvePatchGeometry &r_geometry)
{
  curve_patch_geometry_build_with_points(evaluated_positions,
                                         evaluated_radii,
                                         evaluated_normals,
                                         cyclic,
                                         params,
                                         stamp_texture_weights_cdf,
                                         {},
                                         CurvePatchStampPointOverrides(),
                                         false,
                                         r_geometry);
}

void curve_patch_geometry_build_with_points(const Span<float3> evaluated_positions,
                                            const Span<float> evaluated_radii,
                                            const Span<float3> evaluated_normals,
                                            const bool cyclic,
                                            const CurvePatchParams &params,
                                            const Span<float> stamp_texture_weights_cdf,
                                            const Span<int> control_point_eval_offsets,
                                            const CurvePatchStampPointOverrides &point_overrides,
                                            const bool opacity_boost,
                                            CurvePatchGeometry &r_geometry)
{
  r_geometry.spline.plane_normal = params.plane_normal;
  r_geometry.spline.build_from_positions(
      evaluated_positions, evaluated_radii, cyclic, evaluated_normals);

  if (r_geometry.spline.is_empty()) {
    return;
  }

  spline_control_point_lengths_fill(r_geometry.spline, control_point_eval_offsets);

  const bool is_points_layout = params.stamp_mode == CurvePatchStampMode::Stamps &&
                                params.stamp_layout == CurvePatchStampLayout::Points;
  if (is_points_layout && !r_geometry.spline.radii.is_empty()) {
    /* The strip must be uniformly `ribbon_radius` wide in POINTS mode: its width has to cover the
     * LARGEST stamp everywhere (a jittered big stamp's half crosses small-stamp territory), while
     * the sampler reconstructs a world lateral offset as `u * radius_at(s) * ribbon_radius`.
     * Leaving the per-point modulation in would narrow the strip where a small radius sits and
     * clip the big stamp reaching over it, and the `radius_at(s)` rescale would skew the CURVE
     * projection. The per-point sizes are already carried by each stamp's own `half_extent`. */
    r_geometry.spline.radii.fill(1.0f);
  }

  /* Stamps mode lays its stamps out here, right after the spline: the relief's parallel per-vertex
   * walk only reads the result. Ribbon mode leaves the list empty. */
  r_geometry.stamps.clear();
  /* Set unconditionally, so Ribbon mode leaves the strip at the unwidened radius, unextended, and
   * with no stamp bound -- `stamp_mode` is re-synced per build, so without this a Stamps -> Ribbon
   * toggle mid-edit would leave stale values from the last Stamps-mode build. */
  r_geometry.ribbon_radius = params.radius;
  r_geometry.ribbon_end_margin = 0.0f;
  r_geometry.stamp_search_reach = 0.0f;

  if (params.stamp_mode == CurvePatchStampMode::Stamps) {
    curve_patch_build_stamps(params, stamp_texture_weights_cdf, point_overrides, r_geometry);
  }

  /* Round and triangle endpoints extend beyond the control curve, unlike the square endpoint. The
   * LUT has to cover that extension before the sampler can clip it to the requested cap shape. The
   * builders use one margin for both sides; the sampler rejects an extension on a square endpoint.
   */
  const bool has_extended_endpoint = ELEM(params.start_point_shape,
                                          CurvePatchPointShape::Round,
                                          CurvePatchPointShape::Triangle) ||
                                     ELEM(params.end_point_shape,
                                          CurvePatchPointShape::Round,
                                          CurvePatchPointShape::Triangle);
  if (!r_geometry.spline.cyclic && has_extended_endpoint) {
    const float endpoint_radius = math::max(r_geometry.spline.radius_at(0.0f),
                                            r_geometry.spline.radius_at(
                                                r_geometry.spline.total_length())) *
                                  params.radius;
    r_geometry.ribbon_end_margin = math::max(r_geometry.ribbon_end_margin, endpoint_radius);
  }

  /* Rebuild the ribbon UV LUT the relief action samples in place of
   * `CurvePatchSpline::closest_point()`. Gated on the spline actually carrying per-point normals
   * rather than on `surface.ready`: windowing itself only reads `spline.normals_3d` (see
   * #curve_patch_frames_build), which now comes from the control curve on every object type, Mesh
   * or Grids/CCG alike -- the Mesh-only BVH snapshot above only refines it further. */
  if (!r_geometry.spline.normals_3d.is_empty()) {
    curve_patch_spline_smooth_normals(r_geometry.spline, curve_patch_smooth_length(params));
    CurvePatchFramesParams frame_params;
    frame_params.min_window_length = 2.0f * params.radius;
    frame_params.turn_threshold_rad = params.final_quality ? float(M_PI) * 12.0f / 180.0f :
                                                             float(M_PI) * 25.0f / 180.0f;
    frame_params.break_threshold_rad = float(M_PI) * 60.0f / 180.0f;
    /* Half a brush radius of shared stretch on each side of an interior join. Enough that the
     * handover happens well inside both windows' tables rather than on their outermost rows, and
     * short enough that a window crossing a break does not rasterize a long stretch of the other
     * face nearly edge-on. */
    frame_params.overlap_length = 0.5f * params.radius;
    frame_params.opacity_boost = opacity_boost;
#if CURVE_PATCH_FORCE_SINGLE_FRAME
    /* FORCE_SINGLE_FRAME: see the note at the top of this file. */
    frame_params.max_frames = 1;
#else
    frame_params.max_frames = CURVE_PATCH_MAX_FRAMES;
#endif
    curve_patch_frames_build(r_geometry.spline,
                             r_geometry.ribbon_radius,
                             frame_params,
                             params.final_quality,
                             r_geometry.ribbon_end_margin,
                             r_geometry.frames);
  }
  else {
    curve_patch_ribbon_build(r_geometry.spline,
                             r_geometry.ribbon_radius,
                             r_geometry.ribbon,
                             params.final_quality,
                             r_geometry.ribbon_end_margin,
                             r_geometry.ribbon_end_margin,
                             {},
                             opacity_boost);
  }
}

}  // namespace blender::bke
