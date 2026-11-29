/* SPDX-FileCopyrightText: 2026 Nazir Galimov
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

/** \file
 * \ingroup bke
 *
 * Curve Patch core geometry: arc-length spline, ribbon LUT, window frames, stamp layout
 * and surface snapshot. Pure geometry -- no operator, brush, PBVH or context dependency.
 */

#include <cstdint>

#include "BLI_array.hh"
#include "BLI_math_base.h"
#include "BLI_math_vector_types.hh"
#include "BLI_span.hh"
#include "BLI_vector.hh"

#include "BKE_bvhutils.hh"
#include "BKE_curves.hh"

#include "DNA_brush_enums.h"

namespace blender {
/* The two geometry data-blocks a built patch can be read back out as; see
 * #blender::bke::curve_patch_geometry_to_mesh and
 * #blender::bke::curve_patch_geometry_to_stamp_points. Both live in `namespace blender`, so
 * declaring #Mesh at global scope would name an unrelated type. */
struct Mesh;
struct PointCloud;
/* DNA types reached only through the point-texture hooks below, so the core header keeps its
 * "no DNA dependency" property for every other consumer. */
struct Brush;
struct Image;
struct Main;
struct Tex;
}  // namespace blender

namespace blender::bke {

/** Per-point float3 attribute on the control curve, set by the editor at each point's placement
 * (`paintcurve_geom_set_surface_normal()`), normalized. Shared here so the core build can read it
 * without depending on the editor module -- see #curve_patch_build_from_control_curve. */
constexpr const char *CURVE_PATCH_ATTR_SURFACE_NORMAL = "paintcurve_surface_normal";

/** Per-point opacity multiplier, in [0, 1]; default 1.0. Interpolated along the curve and applied to
 * both Ribbon and Stamps modes, on top of the curve's own `CurvePatchParams::opacity`. */
constexpr const char *CURVE_PATCH_ATTR_OPACITY = "paintcurve_opacity";

/** Per-point float: how far along the curve THIS point's opacity influence reaches, as a multiple
 * of the curve's WIDTH. Default 1.0 = one full ribbon width. Kept as a point attribute so every
 * point can have its own capture range and it survives save/load without a DNA struct change. */
constexpr const char *CURVE_PATCH_ATTR_OPACITY_FALLOFF = "paintcurve_point_opacity_falloff";

/** Per-point stamp overrides for the POINTS stamp layout, stored as point attributes on the
 * control curve. A missing attribute reads as its default, so curves authored before these
 * existed need no migration; each is created lazily on first write.
 *
 * Per-point relief strength multiplier in [0, 1]; default 1.0. */
constexpr const char *CURVE_PATCH_ATTR_STAMP_STRENGTH = "paintcurve_stamp_strength";
/** Per-point texture rotation in radians; used only when Random Rotation is off. Default 0. */
constexpr const char *CURVE_PATCH_ATTR_STAMP_ANGLE = "paintcurve_stamp_angle";
/** Per-point texture slot index into the brush's Curve Patch texture list; default -1 = Auto
 * (random pick from the weight table). */
constexpr const char *CURVE_PATCH_ATTR_STAMP_TEXTURE = "paintcurve_stamp_texture";
/** Stable per-point seed for the stamp randomization channels (jitter/size/strength/Auto texture
 * pick/depth). A missing attribute reads as the control point's current INDEX -- the pre-existing
 * behavior. Materialized lazily on the first topology edit, after which insert/delete/reverse carry
 * it along, so a point's draw does not jump when its index shifts. */
constexpr const char *CURVE_PATCH_ATTR_STAMP_SEED = "paintcurve_stamp_seed";

/**
 * Editor-provided entry points behind the RNA `point_image` virtual property and the texture-slot
 * index remap, registered once by the sculpt/paint module at operator registration. Makesrna must
 * not depend on the editors, and the live control curve exists only inside an editor session --
 * so the property's get/set forward here, and a null pointer (no editors loaded, headless) reads
 * as "nothing assigned" / "nothing to do".
 */
struct CurvePatchPointTextureHooks {
  /** The image of the slot assigned to the browse target point, or null when no session holds this
   * brush, no point is targeted, the point is set to Auto, or the slot holds no image texture. */
  Image *(*get)(const Brush &brush);
  /** Assign `image` to the browse target point: reuse the slot already holding this image, or
   * append a NEW slot wrapping it in a fresh texture (existing slots are never retargeted). False
   * when no session targets this brush. `bmain` is the main the new texture is added to. */
  bool (*set)(Main &bmain, Brush &brush, Image &image);
};
/** Set by the sculpt operator-type registration; never freed. */
extern CurvePatchPointTextureHooks *BKE_curve_patch_point_texture_hooks;

/* -------------------------------------------------------------------- */
/** \name Build Parameters
 * \{ */

/* Curve Patch parameter enums. Deliberately independent of the matching brush-texture enums in
 * DNA: the core must stay usable from a caller that has no brush texture at all (the Python API
 * of Stage 5-7). The editor layer converts, in curve_patch_params_from_brush(). */
enum class CurvePatchLengthMode : int8_t {
  Default = 0,
  Repeat = 1,
  Stretch = 2,
};

/**
 * How the control curve's per-point `radius` attribute is interpolated onto the evaluated samples
 * between two neighboring control points. The generic Bezier attribute interpolation
 * (`curves::bezier::interpolate_to_evaluated`) is linear, so every consumer downstream of the
 * tessellated radii -- the ribbon's half-width, `radius_at()`, the lateral falloff and the
 * across-strip texture coordinate -- sees a piecewise-linear width whose slope breaks exactly at
 * each control point. The non-linear profiles replace that per-segment lerp:
 * - Linear: the historical behavior, bit-for-bit (the generic path runs unchanged).
 * - Smooth: cubic smoothstep `t^2 * (3 - 2t)` per segment; C1 at the control points (the slope
 *   reaches zero at each point, so the width settles briefly instead of kinking).
 * - Spline: monotone cubic Hermite (Fritsch-Carlson-limited Catmull-Rom) through the control
 *   radii; C1 at the control points without the smoothstep's zero-slope plateaus, and the
 *   limiter guarantees the result never overshoots past the two endpoint radii.
 * - Ease: sinusoidal ease `0.5 - 0.5 * cos(pi * t)`; C1 with zero end slopes like Smooth, but
 *   with a gentler, sinusoidal middle.
 *
 * Only the BETWEEN-points transition changes: the value AT each control point is always the
 * point's own radius, and every profile stays within the range spanned by the two neighboring
 * radii (Spline's limiter exists precisely to enforce that).
 */
enum class CurvePatchRadiusInterp : int8_t {
  Linear = 0,
  Smooth = 1,
  Spline = 2,
  Ease = 3,
};

enum class CurvePatchEndFalloff : int8_t {
  None = 0,
  Smooth = 1,
};

enum class CurvePatchPointShape : int8_t {
  Square = 0,
  Round = 1,
  Triangle = 2,
};

enum class CurvePatchStampMode : int8_t {
  Ribbon = 0,
  Stamps = 1,
};

enum class CurvePatchStampLayout : int8_t {
  Fill = 0,
  Points = 1,
};

enum class CurvePatchStampProjection : int8_t {
  Curve = 0,
  Planar = 1,
};

/**
 * Everything a Curve Patch build needs to know that is not the curve itself.
 *
 * Three producers: the brush (curve_patch_params_from_brush(), editor layer), a Python caller
 * (Stage 5+), and the session's own frozen copy. Having one type for all three is what lets the
 * core be driven without a brush at all.
 *
 * Frozen at patch start (re-applied by the editor's live overlay, never overwritten from the
 * live brush except `swap_axis` when the BRUSH itself changed):
 *   `radius`, `radius_per_size`, `plane_normal`, `stamp_seed`, `swap_axis`, `final_quality`.
 * Live from the brush on every modal poll (`operator==` triggers a re-stamp):
 *   length, radius interpolation, endpoint falloff/shapes, stamps mode/projection/random, spacing,
 *   jitter, texture angles.
 * Live but not in this struct (editor watchdogs on the modal): strength, Add/Subtract, mirror
 * symmetry, textures/`MTex`, color, falloff curve.
 */
struct CurvePatchParams {
  /** World-space brush radius, frozen when the patch starts. */
  float radius = 0.0f;
  /** World-space radius per unit of the brush Size slider. Converts a live Size change and
   * pixel-space jitter into world units. */
  float radius_per_size = 0.0f;
  bool swap_axis = false;

  CurvePatchLengthMode length_mode = CurvePatchLengthMode::Default;
  int length_repeat = 1;
  /** Profile of the radius transition between control points; see #CurvePatchRadiusInterp. An
   * input to the tessellation in #curve_patch_build_from_control_curve, so changing it changes
   * the built spline's `radii` and thereby invalidates the ribbon LUT cache (which hashes them).
   */
  CurvePatchRadiusInterp radius_interp = CurvePatchRadiusInterp::Linear;

  CurvePatchEndFalloff end_falloff_mode = CurvePatchEndFalloff::None;
  /** Fade length at each end, as a percentage of the curve's total arc length. */
  int end_falloff_percent = 0;
  CurvePatchPointShape start_point_shape = CurvePatchPointShape::Square;
  CurvePatchPointShape end_point_shape = CurvePatchPointShape::Square;

  CurvePatchStampMode stamp_mode = CurvePatchStampMode::Ribbon;
  /** STAMPS mode only: spaced along the arc or centered on every control point. Points makes
   * `spacing_frac` irrelevant -- the layout comes from the control points. */
  CurvePatchStampLayout stamp_layout = CurvePatchStampLayout::Fill;
  /** Whether the texture's Random Rotation switch is on. Points stamps fall back to their
   * per-point rotation attribute when it is off (the per-point angle handle is shown then), so
   * the switch itself -- not just the amount -- is part of the parameters. */
  bool stamp_use_random_angle = false;
  /** Per-stamp randomization, as fractions in [0, 1], read from #Brush::size_random /
   * #Brush::strength_random and mirrored 1:1 into the DNA #PaintVectorCurveParams. */
  float stamp_size_random = 0.0f;
  float stamp_strength_random = 0.0f;
  /** FILL layout: per-stamp position shift along the curve, as a fraction of the stamp step in
   * [0, 1] (the DNA field is a percentage). Symmetric +-draw on top of the world-space
   * #jitter_amount scatter. */
  float stamp_spacing_random = 0.0f;
  /** Per-stamp texture flip chances, as fractions in [0, 1] (the DNA fields are percentages): a
   * hash draw below the chance mirrors the stamp's texture on one axis. */
  float stamp_flip_x_random = 0.0f;
  float stamp_flip_y_random = 0.0f;
  CurvePatchStampProjection stamp_projection = CurvePatchStampProjection::Curve;
  /** Rolled once per patch; re-rolled only by the explicit Reseed action. */
  uint32_t stamp_seed = 0;

  /** Stamp spacing as a fraction of the brush DIAMETER (the brush UI stores a percentage). */
  float spacing_frac = 0.0f;
  /** World-space per-stamp positional jitter. The editor layer resolves the brush's relative or
   * absolute (pixel) jitter into world units before it gets here, since only that layer knows the
   * pixel-to-world ratio. */
  float jitter_amount = 0.0f;
  /** Which local stamp axes #jitter_amount moves the stamp on, mirroring #Brush::jitter_axis. X is
   * the lateral #CurvePatchStamp::center_u, Y the along-curve #CurvePatchStamp::center_v. */
  eBrushJitterAxis jitter_axis = BRUSH_JITTER_AXIS_BOTH;
  /** Base texture rotation inside a stamp, in radians. */
  float base_angle = 0.0f;
  /** Per-stamp random rotation amount added on top of #base_angle, in radians. */
  float random_angle = 0.0f;

  /** Projection plane, frozen at patch start from the anchor dab's sculpt normal. */
  float3 plane_normal = float3(0.0f, 0.0f, 1.0f);

  /** Per-curve look, frozen with the curve (the brush never overwrites it): a multiplier on the
   * stamp strength, and whether the curve is skipped when stamping. */
  float opacity = 1.0f;
  bool hidden = false;
  /** Mirror axes of this curve (#PAINT_SYMM_X / Y / Z bits), OR-ed with the mesh's own symmetry
   * when stamping. Per curve, so two curves of one patch set can mirror differently. */
  int symmetry_flags = 0;

  /** Commit-time build: supersampled texture reads and a higher-resolution ribbon. An input to
   * the build, not session state -- which is why it lives here and not on the session. */
  bool final_quality = false;

  friend bool operator==(const CurvePatchParams &a, const CurvePatchParams &b) = default;
};

/** \} */

/* -------------------------------------------------------------------- */
/** \name Arc-Length Spline
 *
 * Arc-length-parameterized polyline used to project a texture/displacement onto a mesh surface
 * along the static, user-edited Curve Patch control curve. Trimmed port of the `RollSpline`
 * concept (see `155072.diff`, external reference, not present in this repository): no live
 * mouse-path recording, virtual backward extension, or LUT rasterization, since this curve is
 * small and fully rebuilt from scratch on every edit rather than growing continuously through a
 * live stroke.
 * \{ */

/**
 * How far a single stamp can reach from its own center, for a patch of the given brush radius.
 *
 * A stamp is a SQUARE free to rotate by its own `angle`, so its farthest corner sits
 * `half_extent * sqrt(2)` away, and `half_extent` never exceeds the brush radius because the size
 * randomization only ever shrinks. Every consumer that has to cover a stamp's full footprint --
 * the per-vertex search window, the ribbon's end extension and the cyclic seam wrap -- must use
 * THIS one bound: they were three separate copies of the same expression, and a stamp reaching
 * past any one of them is silently clipped, which is exactly the class of defect that produced
 * two rounds of visible clipping already.
 */
inline float curve_patch_stamp_reach(const float radius)
{
  return radius * float(M_SQRT2);
}

struct CurvePatchSpline {
  Vector<float3> poly_3d;
  /** Cumulative arc length up to and including `poly_3d[i]`; `lengths_3d[0] == 0`. */
  Vector<float> lengths_3d;
  /** Normalized tangent at each `poly_3d` vertex (central difference at interior points). */
  Vector<float3> tangents_3d;
  /** Arc length of every CONTROL point of the source curve, in the same units as `lengths_3d`
   * (index = control point index). This is what the POINTS stamp layout anchors each stamp to --
   * the evaluated polyline a stamp layout walks has a different resolution. Empty when the caller
   * did not supply a control-point mapping (`curve_patch_geometry_build_with_points` takes one as
   * `control_point_eval_offsets`), so consumers must treat emptiness as "no layout anchored to
   * control points". */
  Vector<float> control_point_lengths;
  /** Per-`poly_3d`-vertex interpolated width (Curve Patch's per-point `radius` attribute,
   * tessellated to the same resolution as `poly_3d` via
   * `bke::CurvesGeometry::interpolate_to_evaluated()`). Empty unless `build_from_positions()` was
   * called with a non-empty `radii` -- `radius_at()` requires this to be populated. */
  Vector<float> radii;
  /** Per-control-point opacity values, aligned with `control_point_lengths`. Filled by
   * #opacity_field_build only when at least one point is not fully opaque, so an empty array means
   * "uniformly opaque" and keeps curves authored before the attribute existed unchanged. */
  Vector<float> control_point_opacities;
  /** World-space reach of each #control_point_opacities entry along the curve, aligned with it.
   * A zero entry makes that point contribute nothing. */
  Vector<float> control_point_falloffs;
  /** Surface normal under each `poly_3d` sample, as returned by the shrinkwrap. An empty vector
   * means "no normals" -- consumers then fall back to `plane_normal`. Sharp: it changes abruptly
   * across an edge, which is exactly what selecting a window's projection plane needs. */
  Vector<float3> normals_3d;
  /** `normals_3d` smoothed along the curve. The ribbon's binormals are built from THESE: a
   * discontinuous field would break the across-strip coordinate `u` wherever the curve crosses an
   * edge at an angle. */
  Vector<float3> normals_smooth_3d;
  /** Frozen projection normal for the whole patch (defines "left"/"right" of the curve for
   * `closest_point()`'s signed lateral offset). Caller sets this before calling `closest_point`.
   */
  float3 plane_normal = float3(0.0f, 0.0f, 1.0f);
  /** True when the polyline closes back on itself: `poly_3d.last() == poly_3d.first()` and the
   * tangents run continuously through that join. Set by #build_from_positions. Consumers that
   * treat the curve's two ends specially (end falloff, the along-length texture coordinate) must
   * skip that handling when set -- a loop has no ends. */
  bool cyclic = false;

  void clear();
  bool is_empty() const;
  float total_length() const;

  /** Rebuilds `poly_3d`/`lengths_3d`/`tangents_3d` from an already-tessellated polyline.
   * `positions.size() < 2` clears the spline (treated as empty). `radii`, when non-empty, must be
   * the same size as `positions` -- pass an empty span when the caller does not need
   * `radius_at()`.
   *
   * With `cyclic`, `positions` is taken to be a closed curve's evaluated points, which do NOT
   * repeat the first point at the end: the closing edge back to `positions[0]` is appended here,
   * and the tangents at the join are made continuous through it.
   *
   * `normals`, when non-empty, must match `positions` in size and populates `normals_3d`; the
   * closing sample of a cyclic curve repeats the first normal, so the two arrays stay
   * index-aligned with `poly_3d`. */
  void build_from_positions(Span<float3> positions,
                            Span<float> radii = {},
                            bool cyclic = false,
                            Span<float3> normals = {});

  /** Position on the spline at arc-length `s`, clamped to `[0, total_length()]`. Returns
   * `float3(0)` when `is_empty()`. */
  float3 evaluate(float s) const;

  /** Tangent at arc-length `s` (linear interpolation between the two bracketing polyline
   * tangents, re-normalized), clamped to `[0, total_length()]`. Returns `float3(1, 0, 0)` when
   * `is_empty()`. */
  float3 tangent_at(float s) const;

  /** Smoothed surface normal at arc-length `s` (linear interpolation between the two bracketing
   * `normals_smooth_3d` entries, re-normalized), clamped to `[0, total_length()]`.
   *
   * Returns `plane_normal` when `normals_smooth_3d` is not populated, which is what makes every
   * consumer degrade to the pre-surface-wrap behavior on Grids and on a failed snapshot.
   *
   * This -- NOT a window's projection normal -- is what any measurement of "how far the vertex has
   * lifted off the surface" must use. A window normal is SHARP by design and jumps where the
   * winning window changes, so a depth measured against it steps discontinuously across the join
   * even though the ribbon's own `(u, s)` runs through it smoothly. */
  float3 normal_at(float s) const;

  /** Interpolated width at arc-length `s` (linear interpolation between the two bracketing
   * `radii` entries), clamped to `[0, total_length()]`. Requires `build_from_positions()` to have
   * been called with a non-empty `radii` matching `poly_3d` in size. */
  float radius_at(float s) const;

  /**
   * Build the local opacity field from per-point \a values and \a falloff_multipliers. Both spans
   * must match #control_point_lengths in size; call after the spline is built (and after
   * #control_point_lengths is filled).
   *
   * Each control point reduces the curve's opacity toward its own value with a Gaussian falloff
   * whose scale is `falloff_multipliers[i] * curve_width` world units along the curve. The
   * contributions are additive and clamped: a point at 0 in a neighborhood of 1s is exactly
   * transparent at the point and eases back to 1 with a soft tail, instead of snapping to full
   * opacity at a hard falloff edge. Unlike an interpolating spline, the transition scale is the
   * point's falloff, NOT the distance to the neighboring control points. Setting several
   * neighboring points low widens the transparent region; overlapping falloffs accumulate.
   *
   * The field stays empty (see #opacity_field_active) when every point is fully opaque, so a plain
   * curve pays nothing for it.
   */
  void opacity_field_build(Span<float> values,
                           Span<float> falloff_multipliers,
                           float curve_width);

  /** Whether any control point lowers the opacity, i.e. #opacity_at() can return less than 1. */
  bool opacity_field_active() const;

  /**
   * Arc length of the point on the polyline closest to \a query, searched only within \a window
   * of \a s_hint and never further from it than that. Meant for refining the ribbon LUT's `uv.y`,
   * which selects the right stretch of a self-overlapping curve but is quantized to the LUT's
   * texel grid: re-projecting onto the polyline removes that quantization from `s`-dependent
   * values (a narrow opacity falloff shows it as stair-steps) without letting the result leave the
   * stretch the LUT chose. Returns \a s_hint unchanged when the window crosses the seam of a
   * cyclic curve.
   */
  float closest_s_near(const float3 &query, float s_hint, float window) const;

  /** Per-point opacity at arc-length `s`, clamped to `[0, total_length()]`.
   *
   * Each control point's value reaches its own falloff distance along the curve (see
   * #opacity_field_build), so the capture range is independent of the spacing between points and
   * can differ per point. Returns 1.0 when the field is not active. */
  float opacity_at(float s) const;

  /** Minimum SQUARED Euclidean distance from `query` to the polyline (nearest point on any
   * segment). Returns 0 when `is_empty()`. Cheaper than #closest_point (no tangent/lateral/normal
   * decomposition) -- used to cull pbvh nodes whose whole bounds fall outside the curve's falloff
   * tube before the per-vertex relief walk. */
  float distance_sq_to(const float3 &query) const;

  /**
   * Closest point on the polyline to `query`.
   * \param r_s: arc-length of the closest point, normally clamped to `[0, total_length()]`.
   *   Exception: when `query` projects past one of the polyline's own ends, `r_s` extends beyond
   *   that range (negative before the start, greater than `total_length()` past the end) to
   *   report the true signed distance past the nearest end instead of silently clamping to it --
   *   callers measuring end-of-strip falloff need this to avoid treating every out-of-range
   *   vertex as sitting exactly at the end. `r_tangent`/`r_lateral`/`r_normal_dist` below are
   *   unaffected and stay anchored to the true (clamped) closest point on the curve.
   * \param r_tangent: tangent at the closest point (see #tangent_at).
   * \param r_lateral: signed lateral offset — `dot(query - closest_pos, side_axis)` where
   *   `side_axis = normalize(cross(plane_normal, r_tangent))`. Positive/negative indicates which
   *   side of the curve `query` is on; magnitude is not necessarily the true 3D distance to the
   *   curve when `query` is far from the plane defined by `plane_normal`, which is expected —
   *   Curve Patch projects along the plane, not along the full 3D closest-point distance.
   * \param r_normal_dist: optional out-param for the signed offset of `query` from the curve's
   *   plane along `plane_normal` — `dot(query - closest_pos, plane_normal)`. Together with
   *   `r_lateral` this completes the 3D decomposition of `query - closest_pos` in the
   *   (side_axis, plane_normal) frame (the tangent component is ~0 by construction of the closest
   *   point). The caller uses it to reject vertices that lie on perpendicular faces of a faceted
   *   surface (e.g. the side faces of a cube when the curve sits on the top face), whose
   *   `r_lateral` alone would wrongly admit into the strip.
   * No-op (leaves outputs unchanged) when `is_empty()`.
   */
  void closest_point(const float3 &query,
                     float &r_s,
                     float3 &r_tangent,
                     float &r_lateral,
                     float *r_normal_dist = nullptr) const;

  /** Raw closest point: arc-length `r_s` (clamped to `[0, total_length()]`), unit `r_tangent`, and
   * the true 3D Euclidean distance `r_dist`. Unlike #closest_point this does no plane
   * decomposition and no past-the-end extension -- used by #RollSpline where only (s, tangent,
   * distance) is needed. No-op (leaves outputs unchanged) when #is_empty(). */
  void closest_point_dist(const float3 &query, float &r_s, float3 &r_tangent, float &r_dist) const;
};

/**
 * Flat 2D adapter over #CurvePatchSpline for Image Editor painting (`PaintMode::Texture2D`).
 *
 * 2D positions are embedded as `(u, v, 0)` and only the geometry-only subset that is meaningful
 * on a plane is exposed: arc length, evaluation, tangent, radius and raw nearest-point queries.
 * Surface-frame methods (#normal_at, #closest_point, #curve_patch_spline_smooth_normals,
 * `plane_normal`) and the ribbon/LUT machinery are deliberately NOT wrapped -- the 2D mapping
 * path is flat by contract and never touches 3D surface data.
 *
 * Units are caller-defined (image UV space for the Image Editor); nothing here assumes a world
 * scale.
 */
struct CurvePatchSpline2D {
  /** Embedded `(u, v, 0)` spline -- the only authoritative polyline representation. */
  CurvePatchSpline core;

  /** Rebuild from a 2D polyline. Duplicate/degenerate steps (shorter than an epsilon) are
   * dropped so arc length stays strictly monotonic; `radii`, when non-empty, must match
   * `positions` in size and is filtered in lockstep. Fewer than two surviving points clears the
   * spline. */
  void build_from_positions(Span<float2> positions, Span<float> radii = {}, bool cyclic = false);

  bool is_empty() const;
  float total_length() const;
  /** Position on the spline at arc-length `s`, clamped to `[0, total_length()]`. */
  float2 evaluate(float s) const;
  /** Unit tangent at arc-length `s`; falls back to a stable `(1, 0)` when the spline is empty or
   * the segment is degenerate. */
  float2 tangent_at(float s) const;
  float radius_at(float s) const;
  /** Minimum SQUARED Euclidean distance from `query` to the polyline. */
  float distance_sq_to(float2 query) const;
  /** Raw closest point: arc-length `r_s` (clamped to `[0, total_length()]`), unit `r_tangent`,
   * and the true Euclidean distance `r_dist`. No-op (leaves outputs unchanged) when empty. */
  void closest_point_dist(float2 query, float &r_s, float2 &r_tangent, float &r_dist) const;
};

/**
 * Smooths `spline.normals_3d` with a box filter over arc length in a `+/- smooth_length / 2`
 * window and writes the normalized result into `spline.normals_smooth_3d`.
 *
 * A box rather than N Laplacian iterations: the smoothing width is then stated in world units and
 * depends neither on the tessellation density nor on an iteration count, so the result is
 * reproducible and can be pinned down by a test.
 *
 * `smooth_length <= 0` or an empty `normals_3d` copies the input through unchanged.
 */
void curve_patch_spline_smooth_normals(CurvePatchSpline &spline, float smooth_length);

/** \} */

/* -------------------------------------------------------------------- */
/** \name Texture Mapping Along the Curve
 * \{ */

/**
 * Pick a texture slot for one stamp from a cumulative weight table.
 *
 * `weights_cdf` is non-decreasing and its last entry is the total weight. `random01` is a
 * hash-derived value in `[0, 1]`. Returns the index of the first entry strictly greater than
 * `random01 * total`, or -1 when the table is empty or its total is not positive -- which is what
 * makes a list of all-zero weights degrade to the brush's own texture rather than to nothing.
 *
 * A slot with zero weight occupies no width in the table and is therefore never returned, which is
 * what lets the UI disable a slot without deleting it.
 */
int curve_patch_stamp_pick_texture(Span<float> weights_cdf, float random01);

/**
 * World-space length onto which one texture tile (`[-1, 1]`) is mapped along the control curve's
 * arc-length, selected by `length_mode` (see #CurvePatchLengthMode):
 * - Default: `min(total_length, 2 * radius_at_s)` — one tile on short curves, radius-tiled on
 * long.
 * - Repeat:  `total_length / max(1, repeat)` — a fixed integer number of tiles along the length.
 * - Stretch: `total_length` — exactly one tile across the whole curve.
 * An unrecognized `length_mode` falls back to Default. Callers still guard the degenerate
 * (near-zero) return before dividing by it.
 *
 * With `cyclic`, the resulting span is snapped so the loop holds a whole number of tiles, which is
 * what makes the pattern meet itself at the join without a seam. Repeat and Stretch already
 * satisfy that and are unaffected; DEFAULT's radius-driven tile is resized to the nearest whole
 * count.
 */
float curve_patch_texture_tile_span(CurvePatchLengthMode length_mode,
                                    int repeat,
                                    float total_length,
                                    float radius_at_s,
                                    bool cyclic = false);

/** Which of the three Ribbon CAPS stretches an arc-length position falls into. */
enum class CurvePatchTextureZone : int8_t {
  Start = 0,
  Middle = 1,
  End = 2,
};

struct CurvePatchTextureZoneSample {
  CurvePatchTextureZone zone = CurvePatchTextureZone::Middle;
  /** Texture coordinate along the curve, in the same `[-1, 1]`-per-tile domain the relief feeds
   * into the mapping's size/offset. */
  float v = 0.0f;
  /** False for a degenerate zone (a middle squeezed to zero length by two oversized caps); the
   * relief leaves such a position untouched instead of dividing by zero. */
  bool valid = true;
};

/**
 * Resolve the texture zone and along-curve texture coordinate at arc length `s`.
 *
 * With `caps_enabled == false` this returns `{Middle, <the pre-caps formula>, true}` -- including
 * the cyclic `-1` tile centering and the REPEAT sawtooth wrap -- so the original Ribbon output is
 * reproduced exactly and the caps feature cannot regress it.
 *
 * `cap_start_length` and `cap_end_length` are WORLD-space lengths; the UI stores them in brush
 * diameters and the caller resolves them. Both are clamped to `>= 0` and, when their sum exceeds
 * `total_length`, scaled by the same factor so their ratio is preserved and the middle collapses
 * rather than either cap overrunning the curve. Each cap carries exactly one tile (`v` spans
 * `[-1, 1]` across it) and never repeats.
 *
 * `radius_for_middle_tile` is used ONLY by the middle zone, and only because
 * #curve_patch_texture_tile_span's DEFAULT mode is radius-driven. The caps deliberately ignore it:
 * their extent is already fixed in world units by the caller.
 *
 * The middle applies `length_mode`/`length_repeat` over the REMAINING span, always as if the curve
 * were open -- caps sit at the seam of a cyclic curve, so the requirement that the pattern meet
 * itself across the join no longer applies. The cost is a visible seam for cyclic + REPEAT + CAPS,
 * which is an accepted trade-off.
 */
CurvePatchTextureZoneSample curve_patch_texture_zone_at(float s,
                                                        float total_length,
                                                        float radius_for_middle_tile,
                                                        bool caps_enabled,
                                                        float cap_start_length,
                                                        float cap_end_length,
                                                        CurvePatchLengthMode length_mode,
                                                        int length_repeat,
                                                        bool cyclic);

/** \} */

/* -------------------------------------------------------------------- */
/** \name Stamp Layout
 * \{ */

/** #CurvePatchStamp::flip bits: mirror the stamp's texture on one axis (random flip, drawn per
 * stamp from #CurvePatchParams::stamp_flip_x_random / stamp_flip_y_random). */
enum CurvePatchStampFlip : char {
  CurvePatchStampFlip_None = 0,
  CurvePatchStampFlip_U = (1 << 0),
  CurvePatchStampFlip_V = (1 << 1),
};

/** One texture stamp placed along the control curve in the ribbon's UV space, where `v` is arc
 * length along the curve and `u` is the signed lateral offset from it (both in world units). Used
 * by the Curve Patch Stamps mode (#CurvePatchStampMode::Stamps) in place of the single stretched
 * texture sheet Ribbon mode projects.
 *
 * `center_v`/`center_u` locate the stamp for BOTH projections; the world frame below is what the
 * PLANAR projection samples in instead of that UV space. */
struct CurvePatchStamp {
  /** Arc length of the stamp's center, after jitter. The stamp list is sorted by this. */
  float center_v = 0.0f;
  /** Lateral offset of the stamp's center from the curve, after jitter. */
  float center_u = 0.0f;
  /** Half the stamp's side length in UV space: the brush radius after the per-stamp size
   * randomization. Stamps are square, so one value covers both axes. */
  float half_extent = 0.0f;
  /** Texture rotation inside the stamp, in radians (base rotation plus the random offset). */
  float angle = 0.0f;
  /** Per-stamp relief strength multiplier in `(0, 1]`. */
  float strength = 1.0f;
  /** Per-stamp texture mirror (#CurvePatchStampFlip). Ghost copies made by
   * #curve_patch_stamps_add_cyclic_wrap inherit it by whole-struct copy, so a seam stamp shows
   * the same mirrored texture on both sides of the join. */
  char flip = CurvePatchStampFlip_None;
  /** Random stacking order in `[0, 1)`: where overlapping stamps composite, the larger `depth`
   * goes ON TOP. Drawn from its own hash channel rather than derived from the layout, so it is
   * independent of the arc-length order the list is sorted by -- stacking that followed the curve
   * would read as a directional shingle, which is the opposite of what Jitter's scatter is for.
   * Ghost copies made by #curve_patch_stamps_add_cyclic_wrap inherit it by whole-struct copy, so
   * a seam stamp keeps one consistent depth on both sides of the join. */
  float depth = 0.0f;
  /** Index into the cache's `stamp_texture_variants`, or -1 when this stamp samples the brush's
   * own texture (SINGLE mode, an empty list, or a list whose weights all sum to zero). Ghost
   * copies made by #curve_patch_stamps_add_cyclic_wrap inherit it by whole-struct copy, so a seam
   * stamp shows the same texture on both sides of the join. */
  int tex_index = -1;
  /** World-space frame of the stamp, frozen at layout time and used only by the PLANAR projection
   * (#CurvePatchStampProjection::Planar), which reads a vertex's stamp-local coordinates as
   * `dot(co - origin, axis_*)` instead of going through the ribbon's curvilinear `(s, u)`. That is
   * what keeps the texture's shape through a sharp turn: the frame is rigid, so the stamp's square
   * stays square no matter how the curve bends underneath it.
   *
   * Filled for EVERY stamp regardless of the active projection, so neither the layout nor
   * #curve_patch_stamps_add_cyclic_wrap has to branch on the mode. Derivable on the fly from
   * `center_v`/`center_u`/`angle`; cached for simplicity, not for speed. */
  float3 origin = float3(0.0f);
  /** Unit axis along the curve at `center_v`, already rotated by `angle`. */
  float3 axis_v = float3(1.0f, 0.0f, 0.0f);
  /** Unit axis across the curve, orthogonal to `axis_v` and lying in the patch's anchor plane. */
  float3 axis_u = float3(0.0f, 1.0f, 0.0f);
};

/**
 * Per-stamp randomization amplitudes and axis shared by both stamp layouts; the amplitudes are
 * fractions in [0, 1].
 *
 * Grouped in one struct because both builders would otherwise take several consecutive floats of
 * the same type: a call with two of them swapped still compiles and would silently randomize the
 * wrong quantity. `spacing` reaches the FILL layout only (POINTS centers one stamp on every control
 * point); `flip_u` / `flip_v` are the per-stamp mirror chances of both layouts; `jitter_axis`
 * selects which local axes the positional jitter scatters on.
 */
struct CurvePatchStampRandom {
  /** Shrink-only size amplitude (#Brush::size_random). */
  float size = 0.0f;
  /** Shrink-only relief strength amplitude (#Brush::strength_random). */
  float strength = 0.0f;
  /** FILL layout: shift along the curve, as a fraction of the stamp step. */
  float spacing = 0.0f;
  /** Chance that a stamp's texture mirrors on U (#CurvePatchStampFlip_U). */
  float flip_u = 0.0f;
  /** Chance that a stamp's texture mirrors on V (#CurvePatchStampFlip_V). */
  float flip_v = 0.0f;
  /** Which local stamp axes the positional jitter scatters on (#Brush::jitter_axis). */
  eBrushJitterAxis jitter_axis = BRUSH_JITTER_AXIS_BOTH;
};

/**
 * Lay stamps out along `spline`, one every `spacing_frac * 2 * radius` of arc length, and derive
 * each stamp's jittered position, size, rotation and strength.
 *
 * Every random quantity is a pure function of `(stamp index, seed, channel)` -- deliberately NOT a
 * stateful RNG. The Curve Patch relief is recomputed from scratch on every interactive event and
 * evaluated in parallel across Paint BVH nodes, so a stateful generator would both flicker between
 * re-stamps and race across threads.
 *
 * `spacing_frac` is the brush's Spacing as a fraction (Blender's percent / 100), floored so a
 * degenerate value cannot produce an unbounded stamp count. `jitter_amount` is a fraction of the
 * brush radius and the randomization amplitudes live in #CurvePatchStampRandom; size and strength
 * randomization only ever REDUCE, which is what lets the caller widen the ribbon for jitter alone.
 *
 * With `spline.cyclic`, the step is snapped so a whole number of stamps fits the loop and the
 * final stamp does not land on top of the first at the seam.
 *
 * `texture_weights_cdf` is the cumulative weight table of the brush's texture list, or empty for
 * the single-texture case. Each stamp draws its `tex_index` from it through
 * #curve_patch_stamp_pick_texture on its own hash channel, so the choice is as stable across
 * re-stamps as every other per-stamp random quantity here.
 *
 * `r_stamps` is cleared first and comes back sorted by `center_v`.
 */
void curve_patch_stamps_build(const CurvePatchSpline &spline,
                              float radius,
                              float spacing_frac,
                              float jitter_amount,
                              const CurvePatchStampRandom &random,
                              float base_angle,
                              float random_angle,
                              uint32_t seed,
                              Span<float> texture_weights_cdf,
                              Vector<CurvePatchStamp> &r_stamps);

/** Per-point stamp overrides for #curve_patch_stamps_build_points. An empty span reads as "use
 * the documented default for every point"; a non-empty one must match the control-point count.
 * `radius` is the point's WORLD half extent BEFORE size randomization (the control point's
 * `radius` attribute already multiplied by the frozen brush radius). */
struct CurvePatchStampPointOverrides {
  Span<float> radius;
  /** Relief strength multiplier in [0, 1]; default 1.0. */
  Span<float> strength;
  /** Texture rotation in radians; default 0. Only consumed while Random Rotation is off. */
  Span<float> angle;
  /** Texture slot index; -1 = Auto (random pick). */
  Span<int> texture;
  /** Stable randomization seed per point. Empty reads as the point's current index, so a curve that
   * never materialized #CURVE_PATCH_ATTR_STAMP_SEED keeps its original index-keyed draws. */
  Span<int> seed;
};

/**
 * Lay stamps out for the POINTS layout: one stamp centered on every control point, at the arc
 * length #CurvePatchSpline::control_point_lengths reports for it.
 *
 * Every per-point quantity first takes its override, then the randomized jitter/size/strength on
 * top -- the same channels #curve_patch_stamps_build hashes, keyed by the control point's index,
 * so a re-stamp keeps each point's draw stable. A point whose strength override (after
 * randomization) reaches zero contributes no stamp at all.
 *
 * `point_s` holds the control points' arc lengths and drives the layout; empty means the caller
 * had no control-point mapping and no stamps can be placed. `texture_slot_num` is the number of
 * resolved texture variants (0 in SINGLE mode), which bounds the per-point slot index -- a point
 * pointing past it, or at Auto (-1), draws from `texture_weights_cdf` like a FILL stamp.
 *
 * `r_stamps` is cleared first and comes back sorted by `center_v`, with the same rigid frames and
 * hash discipline as #curve_patch_stamps_build.
 */
void curve_patch_stamps_build_points(const CurvePatchSpline &spline,
                                     const CurvePatchStampPointOverrides &point_overrides,
                                     float jitter_amount,
                                     const CurvePatchStampRandom &random,
                                     float base_angle,
                                     bool use_random_angle,
                                     float random_angle,
                                     uint32_t seed,
                                     int texture_slot_num,
                                     Span<float> texture_weights_cdf,
                                     Vector<CurvePatchStamp> &r_stamps);

/**
 * Append wrap-around ghost copies of the stamps that straddle a closed curve's join, so the stamp
 * sitting at the seam is drawn whole.
 *
 * An open curve solves this by extending the ribbon past its ends, but a loop has no ends to
 * extend: its ribbon spans `v` in `[0, total_length]` exactly, and the half of a seam stamp that
 * reaches into `v < 0` is not outside the curve at all -- it is the stretch just before the join,
 * at `v` near `total_length`. The LUT has no negative `v`, so that half would simply be dropped.
 *
 * Every stamp whose center lies within `max_extent` of either end therefore gains a copy displaced
 * by `+total_length` (near the start) or `-total_length` (near the end), carrying the original's
 * `half_extent`, `angle`, `strength` and `center_u` unchanged -- the two are the same stamp seen
 * from the two sides of the join, which is what makes the texture meet itself exactly.
 *
 * `max_extent` must be the same conservative bound the relief's per-vertex search window uses on
 * `v`, or a ghost could sit outside every window and never be found. The ghosts are a coverage
 * device, not stamps, which is why this is separate from #curve_patch_stamps_build, whose contract
 * stays "one entry per real stamp, a whole number of them around the loop".
 *
 * `stamps` comes back re-sorted by `center_v`, since the relief binary-searches it. Call only for
 * a cyclic spline; a no-op for a degenerate `total_length` or `max_extent`.
 */
void curve_patch_stamps_add_cyclic_wrap(Vector<CurvePatchStamp> &stamps,
                                        float total_length,
                                        float max_extent);

/** \} */

/* -------------------------------------------------------------------- */
/** \name Ribbon UV Lookup Table
 *
 * Ribbon-based UV parameterization for the Curve Patch relief.
 *
 * The former parameterization (`CurvePatchSpline::closest_point()`) mapped every mesh vertex
 * through a GLOBAL nearest-segment search. On the concave side of a sharp turn several curve
 * segments are near-equidistant, so neighboring vertices snapped to different segments and got
 * discontinuous arc-length values -- the texture visibly tore and fanned there (the classic
 * medial-axis fold of a closest-point parameterization).
 *
 * This module ports the approach proven by the Roll stroke method (`paint_stroke_roll.cc`): build
 * a quad-strip "ribbon" over the whole control polyline (borders at +/-radius along the binormal),
 * collapse inner-border self-intersections at sharp turns, smooth the grid with Catmull-Clark
 * passes + Laplacian iterations, then rasterize the grid's bilinear inverse into a 2D lookup
 * table. Per-vertex evaluation becomes a plane projection + one bilinear LUT sample -- every
 * vertex gets its UV from the specific ribbon quad covering it, so the mapping stays single-valued
 * and continuous through arbitrarily sharp turns.
 *
 * Differences from Roll's implementation (deliberate, driven by Curve Patch's static whole-curve
 * nature): the ribbon covers the ENTIRE curve (no per-dab evaluation window), the half-width
 * varies per vertex with the curve's `radius` attribute (no pressure), V is raw arc length, the
 * projection plane is the patch's frozen `plane_normal`, and no tangent field is stored (the
 * relief displaces along each vertex's own normal).
 * \{ */

struct CurvePatchRibbonLut {
  /** The LUT is `res * res` pixels; 0 until built. Chosen adaptively from the curve's extent so U
   * precision stays sub-strip even for long thin curves (see #curve_patch_ribbon_build). */
  int res = 0;
  /** Per-pixel `(u, s)` of the PRIMARY branch: `u` in `[-1, 1]` across the strip (sign matches the
   * old `-lateral / radius` convention, positive toward `cross(tangent, plane_normal)`), `s` the
   * world-space arc length along the curve. `u == FLT_MAX` marks a pixel no ribbon quad covered.
   */
  Vector<float2> uv;
  /** Squared distance between the pixel center and its bilinear fit -- overlap arbitration during
   * rasterization and anchor selection during sampling. */
  Vector<float> dist_sq;
  /** Subdivided-grid row that wrote each pixel. -1 = empty. */
  Vector<int> row;

  /** SECONDARY branch covering the same pixel: a second, distant stretch of the curve that also
   * overlaps here (the curve running close to itself). Same encoding and empty marker as the
   * primary arrays above; empty whenever only one stretch covers the pixel.
   *
   * Keeping the runner-up rather than discarding it is what lets the relief merge two parallel
   * stretches instead of picking one and leaving a hard seam along their medial axis -- see
   * #sample and the branch loop in `curve_patch_apply_relief_action()`. */
  Vector<float2> uv2;
  Vector<float> dist_sq2;
  Vector<int> row2;
  /** 2D bounding box min of the projected grid (with margin). */
  float2 bb_min = {};
  /** `res / (bb_max - bb_min)` per axis. */
  float2 inv_extent = {};
  /** Orthonormal in-plane axes used to project queries; both perpendicular to the patch's frozen
   * `plane_normal`. */
  float3 axis_x = {};
  float3 axis_y = {};
  /** Max arc-length spread within which two sampled candidates are treated as the same stretch of
   * the curve (half a brush radius -- same rule as Roll's `spline_uv()`). */
  float v_threshold = 0.0f;
  bool ready = false;

  /** Hash of the inputs this LUT was built from (polyline, radii, plane normal, brush radius,
   * quality setting).
   * #curve_patch_ribbon_build returns immediately when it matches, so the re-stamps that do not
   * touch the curve at all -- a strength-slider drag, a Length-mode change, a re-stamp triggered
   * by an event that moved nothing -- reuse the LUT instead of rebuilding it. */
  uint64_t source_hash = 0;

  void clear();

  /**
   * Projects `co` onto the ribbon plane and bilinearly samples the LUT.
   *
   * Where the curve runs close to itself, two distinct stretches can legitimately cover `co`, and
   * committing to one of them leaves a hard seam along their medial axis (the texture's
   * along-length coordinate jumps from one stretch's arc length to the other's). Both are reported
   * instead so the caller can evaluate the relief for each and merge them.
   *
   * \param r_uv: filled with up to two `(u, s)` pairs as documented on #uv, ordered best-fitting
   * first. Entries past the return value are untouched.
   * \return the number of distinct stretches covering `co` (0, 1 or 2). 0 means the LUT is not
   * ready, `co` projects outside the rasterized ribbon, or every neighboring pixel is empty --
   * callers reject such vertices, which reproduces the "outside the strip / past the curve ends"
   * rejections by construction.
   */
  int sample(const float3 &co, float2 r_uv[2]) const;
};

/**
 * Builds the whole-curve ribbon LUT from an already-rebuilt spline. Reads `spline.poly_3d`,
 * `spline.tangents_3d`, `spline.lengths_3d`, `spline.radii` and `spline.plane_normal`. The
 * world-space half-width at vertex `i` is `spline.radii[i] * brush_radius` (`brush_radius` alone
 * when `radii` is empty). Leaves `r_lut` unusable (`ready == false`) when the spline is empty or
 * degenerate.
 *
 * \param high_quality: builds at roughly double the pixel density (and a higher cap) for the
 * one-off re-stamp taken when a patch is committed. The supersampled relief that pass uses places
 * its samples a fraction of a strip-width apart, which the interactive resolution cannot resolve.
 * Interactive re-stamps pass false and keep the cheaper table.
 *
 * \param end_margin_start, end_margin_end: world-space distances to extend the strip PAST the
 * corresponding end of a non-cyclic curve, along that end's tangent. Stamps mode needs this
 * because a stamp centered on the very first or last point reaches half its own size beyond the
 * curve, and the part outside the rasterized strip would get no UV and be clipped by a hard
 * straight edge. The extension carries the end radius, so the strip keeps its width through it,
 * and the arc length it reports runs from `-end_margin_start` to `total_length + end_margin_end`
 * -- `v` is raw arc length and is deliberately allowed outside `[0, total_length]` there. A cyclic
 * curve has no ends and is never extended. Both zero (the default) reproduces the unextended strip
 * exactly.
 *
 * The two are separate because a window of a multi-window build borders the curve's real end on
 * one side only -- extending the interior join would push the strip outside the window that serves
 * it.
 *
 * \param binormals: the across-curve direction for each `poly_3d` sample. An empty span means
 * "derive them as `cross(T, plane_normal)`" -- the default, bit-for-bit the previous behavior. A
 * non-empty span must match `spline.poly_3d` in size; it is what allows building the strip over a
 * CONTINUOUS binormal field, whereas deriving from a single `plane_normal` breaks `u` wherever the
 * curve crosses an edge at an angle.
 *
 * \param opacity_boost: builds the interactive table at a higher density for a patch whose points
 * carry a per-point opacity. A narrow opacity gradient is the dominant visual there, and the
 * ordinary coarse table shows its texels in it. Every other patch keeps the cheaper table.
 */
void curve_patch_ribbon_build(const CurvePatchSpline &spline,
                              float brush_radius,
                              CurvePatchRibbonLut &r_lut,
                              bool high_quality = false,
                              float end_margin_start = 0.0f,
                              float end_margin_end = 0.0f,
                              Span<float3> binormals = {},
                              bool opacity_boost = false);

/**
 * The polygonal strip #curve_patch_ribbon_build rasterizes its LUT from: a `rows * cols` grid of
 * world positions, each carrying `(u, v)` where `u` runs `[-1, 1]` across the strip and `v` is RAW
 * arc length along the curve -- negative inside a start extension, past the total length inside an
 * end one.
 *
 * Row-major: vertex `(r, c)` is at index `r * cols + c`. Rows run along the curve, columns across
 * it, so column 0 is the `-u` border and column `cols - 1` the `+u` one.
 */
struct CurvePatchRibbonGrid {
  Vector<float3> positions;
  Vector<float2> uv;
  int rows = 0;
  int cols = 0;
  /** In-plane projection axes, both perpendicular to the spline's `plane_normal`. */
  float3 axis_x = float3(1.0f, 0.0f, 0.0f);
  float3 axis_y = float3(0.0f, 1.0f, 0.0f);
  /** Largest world half-width over the strip. Drives the LUT resolution. */
  float max_halfwidth = 0.0f;

  void clear();
};

/**
 * Builds the strip: extends the ends, offsets the two borders by the per-sample half-width along
 * the binormals, collapses border self-intersections, then subdivides twice and smooths.
 *
 * Split out of #curve_patch_ribbon_build so that the two consumers -- the rasterizer and the mesh
 * the Python API hands out -- describe the same strip by construction. Building a second one
 * elsewhere would make the mesh a script reads diverge from what the patch actually stamps along.
 *
 * Parameters carry the meaning documented on #curve_patch_ribbon_build. Returns false, leaving
 * `r_grid` cleared, when the spline is empty or the strip would be degenerate.
 */
bool curve_patch_ribbon_grid_build(const CurvePatchSpline &spline,
                                   float brush_radius,
                                   Span<float3> binormals,
                                   float end_margin_start,
                                   float end_margin_end,
                                   CurvePatchRibbonGrid &r_grid);

/** \} */

/* -------------------------------------------------------------------- */
/** \name Local Tangent-Plane Windows
 *
 * A single frozen projection plane cannot cover a curve that runs over a sharp edge: past the edge
 * the surface turns away from the plane, the relief stretches and then breaks off entirely. The
 * curve is therefore cut into overlapping windows, each with its own projection plane taken from
 * the dominant face of that stretch.
 *
 * The role of the normal splits in two. The SMOOTHED field
 * (#CurvePatchSpline::normals_smooth_3d) supplies the binormals of ONE ribbon spanning the whole
 * curve, which is what keeps the across-strip coordinate `u` continuous and independent of where
 * the window boundaries happen to fall. The SHARP field (#CurvePatchSpline::normals_3d) picks the
 * window planes that ribbon is projected into for rasterization.
 * \{ */

/** Ceiling on the number of windows. On reaching it the tail of the curve folds into the last
 * window and #CurvePatchFrameSet::capped reports it -- silently degrading quality is not
 * acceptable. */
constexpr int CURVE_PATCH_MAX_FRAMES = 32;
/** Total LUT pixel budget across all windows (~32 MB at 32 bytes per pixel). Capping the window
 * count alone is not enough: `res` is chosen adaptively from the extent, and a short slice does
 * not shrink it proportionally. */
constexpr int64_t CURVE_PATCH_MAX_LUT_PIXELS = 1024 * 1024;

/** One window along the curve: a range of `poly_3d` indices and the SHARP normal of its dominant
 * face.
 *
 * Sharp rather than averaged over the samples: across an edge the average lands at 45 degrees --
 * the worst projection plane for both faces at once. Only the ribbon's binormals need smoothness,
 * and a separate smoothed field (#CurvePatchSpline::normals_smooth_3d) provides it. */
struct CurvePatchFrameRange {
  /** First `poly_3d` index in the window, inclusive. */
  int begin = 0;
  /** Last `poly_3d` index in the window, inclusive. */
  int end = 0;
  float3 normal = float3(0.0f, 0.0f, 1.0f);
};

struct CurvePatchFramesParams {
  /** Usually `2 * CurvePatchParams::radius`. */
  float min_window_length = 0.0f;
  /** Threshold for a gradual turn; only splits once `min_window_length` is covered. */
  float turn_threshold_rad = 0.0f;
  /** A break: tears the window open REGARDLESS of `min_window_length`. */
  float break_threshold_rad = 0.0f;
  /** Arc length by which every window is grown past each of its INTERIOR boundaries, so two
   * neighbours share a stretch to cross-fade over.
   *
   * Windows used to meet edge to edge across a break, on the argument that each face's vertices
   * are rejected by orientation in the other's window anyway. That turned out to be what produced
   * the visible seam: with no shared stretch there is nothing to blend, so the handover from one
   * window to the next is a step by construction -- and it lands exactly where BOTH LUTs sit on
   * their outermost row, the worst place either can be sampled. 0 reproduces the old edge-to-edge
   * cut. */
  float overlap_length = 0.0f;
  int max_frames = CURVE_PATCH_MAX_FRAMES;
  /** Same meaning as the flag on #curve_patch_ribbon_build, applied to every window's table. */
  bool opacity_boost = false;
};

/**
 * Cuts the polyline into overlapping windows. Returns false when there are no normals or the input
 * is degenerate -- the caller then builds a single window over the whole curve. `r_capped` reports
 * that `max_frames` was reached and the tail was folded into the last window.
 */
bool curve_patch_frames_partition(const CurvePatchSpline &spline,
                                  const CurvePatchFramesParams &params,
                                  Vector<CurvePatchFrameRange> &r_ranges,
                                  bool &r_capped);

/** One window's rasterized ribbon, plus what is needed to place its `(u, s)` back into the curve's
 * global coordinates. */
struct CurvePatchFrame {
  CurvePatchRibbonLut lut;
  /** Projection plane of this window (see #CurvePatchFrameRange::normal). */
  float3 normal = float3(0.0f, 0.0f, 1.0f);
  /** The local LUT numbers arc length from zero at its own slice; adding this offset puts `s` back
   * into the curve's global arc length, which is the same for every window. That is precisely why
   * a change of winning window does not shift the texture along the length. Also the window's
   * global start. */
  float s_offset = 0.0f;
  /** Global arc length at the window's end. */
  float s_end = 0.0f;
  /** Global arc length at the window's midpoint. */
  float s_center = 0.0f;
  /** Arc length over which this window's blend weight ramps in at its start / out at its end. Zero
   * at a REAL end of the curve: fading there would thin the relief out at the curve's own tips
   * instead of handing it over to a neighbour that does not exist. */
  float fade_start = 0.0f;
  float fade_end = 0.0f;
  float3 bb_min = float3(0.0f);
  float3 bb_max = float3(0.0f);
};

struct CurvePatchFrameSet {
  Vector<CurvePatchFrame> frames;
  bool ready = false;
  /** The window count or the LUT pixel budget was hit and wrap quality was reduced. */
  bool capped = false;

  /**
   * Up to two global `(u, s)` branches for `co`.
   *
   * Windows covering the same stretch are BLENDED, not picked between: their `(u, s)` are averaged
   * with weights that fade both with distance from the window's own span and with how far the
   * vertex normal has turned from the window's plane. Picking one winner put a step wherever the
   * winner changed -- a hard seam right across the strip at every window join -- because neither
   * the parameterization nor the rasterization of two windows agrees exactly.
   *
   * Two branches survive only when they are genuinely DIFFERENT stretches of a self-crossing curve
   * (their `s` differ by more than the LUT's `v_threshold`); those must not be merged, since the
   * caller resolves them by max `|height|`.
   *
   * The depth culling is deliberately NOT done here: it needs `falloff_radius_at_s` and is applied
   * by the caller per branch, after the relief has been evaluated -- moving it in here would
   * change how many branches survive to that merge.
   *
   * `r_frame_normal` reports the plane of the heaviest-weighted window behind each branch. It is
   * an observable for tests and diagnostics only -- feeding it into the relief's own depth
   * measurement is what produced the first version of the seam (see
   * `CurvePatchSpline::normal_at`).
   */
  int sample(const float3 &co,
             const float3 &vertex_normal,
             float2 r_uv[2],
             float3 r_frame_normal[2]) const;
  void clear();
};

/**
 * Partitions `spline` into windows and rasterizes one ribbon LUT per window.
 *
 * The ribbon is conceptually ONE strip over the whole curve: each window's binormals are taken
 * from the GLOBAL smoothed normal field and `u` is normalized by the half-width, so the pieces
 * coincide with the matching stretches of a single continuous strip.
 *
 * `end_margin` is applied only where a window borders a REAL end of the curve; interior joins are
 * never extended, since that would push the strip outside the window serving it.
 *
 * `r_frames.frames` is reused between re-stamps rather than rebuilt, so each LUT keeps its own
 * `source_hash` cache.
 */
void curve_patch_frames_build(const CurvePatchSpline &spline,
                              float brush_radius,
                              const CurvePatchFramesParams &params,
                              bool high_quality,
                              float end_margin,
                              CurvePatchFrameSet &r_frames);

/** \} */

/* -------------------------------------------------------------------- */
/** \name Surface Snapshot
 *
 * Snapshot of the surface the Curve Patch ribbon is wrapped onto.
 *
 * A snapshot rather than the live mesh: the patch displaces vertices itself, so
 * `Mesh::bvh_corner_tris()` would be invalidated on every re-stamp and the tree rebuilt from
 * scratch. Semantically it is also the only correct choice -- the ribbon has to wrap the ORIGINAL
 * geometry, otherwise it wraps the relief it just applied and a feedback loop appears.
 * \{ */

/**
 * Orientation filter a multi-object session raises on its shrinkwrap: a nearest triangle whose
 * normal dots below this with the sample's reference normal is not a candidate. Chosen as "facing
 * steeply away" rather than exactly coplanar so the wrap still follows gently curving surfaces and
 * small normal-map-like relief; tuned by hand against a curve straddling two sculpt objects, where
 * the plain nearest-point wrap folded samples down onto the first mesh's side faces. At or below
 * -1 the filter is off (the single-object behavior).
 */
constexpr float CURVE_PATCH_SHRINKWRAP_MIN_NORMAL_DOT = 0.3f;

/**
 * Fraction of #curve_patch_surface_shrinkwrap's `max_dist` a sample may sit to the SIDE of its
 * reference normal (past the oriented filter above) and still be pulled in; farther than that it
 * is left where the user put it. Half the reach keeps the pull local to the neighborhood the
 * reference normal names -- the same "dragging onto distant geometry is worse than leaving it"
 * rule the reach radius itself follows, restricted to the lateral direction.
 */
constexpr float CURVE_PATCH_SHRINKWRAP_MAX_LATERAL_FRACTION = 0.5f;

struct CurvePatchSurfaceSnapshot {
  Array<float3> positions;
  /** Vertex normals as of the snapshot. The orientation culling has to compare against THESE: the
   * live normals already carry the relief the patch applied, so the culling would end up depending
   * on its own result. */
  Array<float3> vert_normals;
  /**
   * Topology the BVH callbacks index into. Copied rather than borrowed from the live mesh: the
   * tree stores `Span`s (`BVHTreeFromMesh`), and a remesh / CustomData rebuild can free the live
   * arrays while this snapshot is still queried. Counts may stay the same, so `verts_num` alone
   * does not detect that.
   */
  Array<int> face_offsets;
  Array<int> corner_verts;
  Array<int3> corner_tris;
  BVHTreeFromMesh bvh;
  bool ready = false;

  /**
   * Orientation filter of #curve_patch_surface_shrinkwrap: a nearest triangle whose normal makes a
   * smaller dot product than this with the sample's reference normal is not a candidate, and a
   * sample whose nearest candidate lies farther to the SIDE of it than
   * #CURVE_PATCH_SHRINKWRAP_MAX_LATERAL_FRACTION of the reach is left where it is. Values at or
   * below -1 disable both (the single-object behavior). A session with MORE THAN ONE target raises
   * it to #CURVE_PATCH_SHRINKWRAP_MIN_NORMAL_DOT so that a curve running off the edge of one mesh
   * onto its neighbor is not folded down onto the first mesh's side faces; a single-object session
   * keeps it off, so the same document shrinks differently in the two modes -- deliberate, to
   * leave the single-object behavior untouched.
   */
  float min_normal_dot = -1.0f;

  void clear();
};

/**
 * Builds a snapshot from the mesh's current (pristine) positions. Returns false for an empty mesh
 * or a failed BVH build -- the caller then stays on the single-window path.
 */
bool curve_patch_surface_snapshot_build(const Mesh &mesh, CurvePatchSurfaceSnapshot &r_snapshot);

/**
 * Pulls each position onto the nearest point of the snapshot and reports the normal of the
 * triangle it hit. A sample farther away than `max_dist` is left where it is and its normal stays
 * zero -- the "no normal here" marker #curve_patch_surface_fill_invalid_normals looks for.
 */
void curve_patch_surface_shrinkwrap(const CurvePatchSurfaceSnapshot &snapshot,
                                    float max_dist,
                                    MutableSpan<float3> positions,
                                    MutableSpan<float3> r_normals,
                                    Span<float3> reference_normals = {});

/**
 * Fills the zero (invalid) normals by interpolating between the nearest valid neighbours; writes
 * `fallback` everywhere when there is no valid normal at all.
 */
void curve_patch_surface_fill_invalid_normals(MutableSpan<float3> normals, const float3 &fallback);

/** \} */

/* -------------------------------------------------------------------- */
/** \name Derived Geometry
 * \{ */

/**
 * Everything a Curve Patch build produces. Rebuilt wholesale from a control curve plus
 * #CurvePatchParams; holds no session, brush, PBVH or context state, so it can be built and read
 * without a sculpt session at all.
 */
struct CurvePatchGeometry {
  CurvePatchSpline spline;

  /** Whole-curve ribbon UV lookup table. Used when `frames` is empty. */
  CurvePatchRibbonLut ribbon;
  /** Local tangent windows replacing the single `ribbon` when the surface snapshot is ready.
   * Empty on the single-window path. */
  CurvePatchFrameSet frames;
  /** Snapshot of the pristine surface. `ready == false` selects the single-window path. */
  CurvePatchSurfaceSnapshot surface;

  /** Stamps-mode layout. Empty in Ribbon mode. */
  Vector<CurvePatchStamp> stamps;

  /** World-space radius the ribbon was actually built from. Equals `CurvePatchParams::radius`
   * in Ribbon mode; in Stamps mode WIDENED to a jittered stamp's full lateral reach
   * (#curve_patch_stamp_reach plus the jitter amount, the same bound as #ribbon_end_margin), so
   * anything reconstructing a world-space lateral offset from the ribbon's normalized `u` must
   * scale by THIS value. It is the strip's extent, NOT the brush's reach -- see
   * `CurvePatchParams::radius` for the latter. */
  float ribbon_radius = 0.0f;

  /** Conservative arc-length half-window covering one stamp's footprint, resolved once per build
   * and shared by the per-vertex search window, the cyclic seam wrap and the ribbon's end
   * extension. Their agreement is a correctness requirement, not a coincidence. 0 in Ribbon mode.
   */
  float stamp_search_reach = 0.0f;

  /** World-space distance the ribbon was extended past each end of a non-cyclic curve, so stamps
   * centered on an end point render whole. Everything bounding reach ALONG the curve must add it.
   * 0 in Ribbon mode. */
  float ribbon_end_margin = 0.0f;

  void clear();
};

/**
 * Build every derived structure from a control curve and its parameters.
 *
 * `evaluated_positions`/`evaluated_radii`/`evaluated_normals` are the tessellated, already
 * surface-projected control curve. `r_geometry.surface` must be built (or left not-ready) by the
 * caller beforehand: the snapshot outlives individual builds.
 *
 * `stamp_texture_weights_cdf` is the cumulative weight table each stamp draws its texture slot
 * from, or empty for the single-texture case. It is an argument rather than a #CurvePatchParams
 * field because the table is resolved from the brush's texture list, which lives in DNA and
 * therefore in the editor layer -- the core only ever sees the already-resolved weights.
 *
 * Returns with an empty `r_geometry.spline` when the input polyline is degenerate; callers must
 * check that, and the readiness of `frames`/`ribbon`, before consuming the result.
 */
/**
 * How #curve_patch_build_from_control_curve orients the strip.
 *
 * This is a build decision, stated rather than inferred. It used to be implicit in whether the
 * `evaluated_normals` span handed to #curve_patch_geometry_build came back empty, which made
 * "which path did this build take" a property no caller could ask about and forced a caller
 * wanting the planar path to bypass this wrapper and re-implement the tessellation.
 */
enum class CurvePatchBuildMode : int8_t {
  /**
   * Seed the normals from the control curve's own per-point normal attribute, refine both
   * positions and normals against `r_geometry.surface` when it is ready, and hand a non-empty
   * normals span to the build -- which is what lets #curve_patch_frames_partition run and produce
   * the windowed frames a curved surface needs. The path every 3D target takes.
   */
  SurfaceWindowed = 0,
  /**
   * Build no normals at all and hand the build an empty span, which pins it to the single-window
   * ribbon in the plane of `CurvePatchParams::plane_normal`. The path a flat canvas takes: there
   * is no surface to wrap onto, and windowed frames on a plane would only add seams.
   *
   * `r_geometry.surface` is ignored in this mode, ready or not.
   */
  PlanarSingleWindow = 1,
};

/**
 * Interpolate the control curve's per-point `radius` attribute onto its evaluated samples with
 * the selected profile (see #CurvePatchRadiusInterp), replacing the generic -- strictly linear --
 * Bezier attribute interpolation for this one attribute.
 *
 * Bezier is the only type with samples BETWEEN control points to interpolate, and the only one
 * handled here; any other curve type (a Python-authored poly/catmull-rom/nurbs control curve)
 * falls back to the generic `CurvesGeometry::interpolate_to_evaluated`, which is a no-op copy for
 * poly and unchanged for the rest. `Linear` likewise takes the generic path, so the historical
 * behavior stays bit-for-bit.
 *
 * `control_curve` must hold a single spline (same contract as #curve_patch_build_from_control_curve).
 * `r_evaluated_radii` must hold `control_curve.evaluated_points_num()` entries.
 */
void curve_patch_radii_interpolate_to_evaluated(const CurvesGeometry &control_curve,
                                                CurvePatchRadiusInterp mode,
                                                MutableSpan<float> r_evaluated_radii);

/**
 * Tessellate a single-spline control curve and build every derived structure from it.
 *
 * Wraps #curve_patch_geometry_build with the tessellation that every caller performed identically:
 * evaluating the curve, interpolating the per-point `radius` to the evaluated resolution, reading
 * `cyclic` off curve 0, and -- in #CurvePatchBuildMode::SurfaceWindowed, when the snapshot is
 * ready -- pulling the polyline onto it.
 *
 * `r_geometry.surface` is an INPUT for #CurvePatchBuildMode::SurfaceWindowed. When it is ready the
 * polyline is projected onto it before the spline is built; otherwise the strip stays in the
 * curve's own plane. WHICH mesh the snapshot was taken from is deliberately the caller's decision:
 * a sculpt session snapshots the original mesh, while a script reading a patch back may ask for
 * the evaluated one.
 *
 * `control_curve` must hold a single spline. Slicing one spline out of a multi-spline paint curve
 * is the editor's job, because only it knows about `PaintCurve`.
 */
void curve_patch_build_from_control_curve(const CurvesGeometry &control_curve,
                                          const CurvePatchParams &params,
                                          Span<float> stamp_texture_weights_cdf,
                                          CurvePatchBuildMode mode,
                                          CurvePatchGeometry &r_geometry);

void curve_patch_geometry_build(Span<float3> evaluated_positions,
                                Span<float> evaluated_radii,
                                Span<float3> evaluated_normals,
                                bool cyclic,
                                const CurvePatchParams &params,
                                Span<float> stamp_texture_weights_cdf,
                                CurvePatchGeometry &r_geometry);

/**
 * Per-control-point inputs for the POINTS stamp layout, shared by both build entries.
 *
 * `control_point_eval_offsets` maps control point `i` to its index in `evaluated_positions`
 * (bezier tessellation offsets, or identity for a poly curve). Empty disables POINTS anchoring:
 * `CurvePatchSpline::control_point_lengths` stays empty and the layout places no stamps.
 * `point_overrides` carries the per-point radius / strength / angle / texture / seed attributes.
 * `opacity_boost` requests the denser interactive ribbon table used while a point carries a
 * per-point opacity; without it the cheaper default table is kept.
 */
void curve_patch_geometry_build_with_points(Span<float3> evaluated_positions,
                                            Span<float> evaluated_radii,
                                            Span<float3> evaluated_normals,
                                            bool cyclic,
                                            const CurvePatchParams &params,
                                            Span<float> stamp_texture_weights_cdf,
                                            Span<int> control_point_eval_offsets,
                                            const CurvePatchStampPointOverrides &point_overrides,
                                            bool opacity_boost,
                                            CurvePatchGeometry &r_geometry);

/** \} */

/* -------------------------------------------------------------------- */
/** \name Reading a Build Back Out as Geometry
 * \{ */

/**
 * The ribbon as a mesh: one quad per cell of the strip #curve_patch_ribbon_grid_build produces,
 * with a `"UVMap"` corner layer carrying exactly the coordinates the relief samples its texture
 * at.
 *
 * The texture slot's own size/offset are NOT applied -- those are mapping settings, and the mesh
 * carries the patch's coordinates for the caller to map as they please.
 *
 * `caps_enabled`, `world_cap_start` and `world_cap_end` are the RIBBON CAPS inputs, already
 * resolved to world units by the caller (the UI stores them in brush diameters).
 *
 * Returns null for a degenerate curve or strip. The caller owns the result.
 */
Mesh *curve_patch_geometry_to_mesh(const CurvePatchGeometry &geometry,
                                   const CurvePatchParams &params,
                                   bool caps_enabled,
                                   float world_cap_start,
                                   float world_cap_end);

/**
 * The stamp layout as a point cloud: one point per stamp at its world origin, carrying `radius`
 * (the stamp's half extent), `rotation` (radians), `strength`, `texture_index` (-1 when the stamp
 * samples the brush's own texture) and the rigid frame `axis_v` / `axis_u`.
 *
 * Returns null in Ribbon mode, which lays out no stamps. The caller owns the result.
 */
PointCloud *curve_patch_geometry_to_stamp_points(const CurvePatchGeometry &geometry);

/** \} */

}  // namespace blender::bke
